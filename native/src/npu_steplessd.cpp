// npu_steplessd.cpp — Zero-Reload Stepless Dynamic KV Cache NPU Daemon for llama.cpp b13171
// Keeps Qwen3.5-4B weights permanently hot on Qualcomm Hexagon HTP v75 NPU (HTP0)
// while dynamically resizing FP16 KV cache in CPU RAM (offload_kqv = false) in ~0.2-0.3s
// in 512-token (16 MB) stepless increments, with automatic idle release to 0 MB KV.
//
// Exposes OpenAI-compatible HTTP API on 127.0.0.1:8080:
//   GET  /health
//   GET  /props
//   POST /v1/chat/completions
//   POST /v1/kv/release  (and GET /v1/kv/release)

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "ggml-backend.h"
#include "ggml-cpu.h"
#include "llama.h"
#include "mtmd.h"
#include "mtmd-helper.h"

namespace {

constexpr uint32_t kMinCtx      = 2048;
constexpr uint32_t kMaxCtx      = 131072; // Lossless FP16 Hexagon HTP v75 ceiling
constexpr uint32_t kStepTokens  = 512;    // 512 tokens = 16 MB FP16 KV on Qwen3.5-4B
constexpr uint32_t kShrinkGap   = 8192;   // Hysteresis shrink gap (256 MB)
constexpr int      kShrinkHits  = 2;      // Consecutive small requests before shrinking

std::atomic<bool> g_running{true};

void on_signal(int) {
    g_running.store(false);
}

int64_t now_ms() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

double now_us() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) * 1e6 + static_cast<double>(ts.tv_nsec) / 1e3;
}

uint32_t align512(uint32_t v) {
    return ((v + kStepTokens - 1) / kStepTokens) * kStepTokens;
}

uint32_t clamp_ctx(uint32_t v) {
    uint32_t a = align512(v);
    if (a < kMinCtx) a = kMinCtx;
    if (a > kMaxCtx) a = kMaxCtx;
    return a;
}

double read_rss_mb() {
    FILE *fp = fopen("/proc/self/status", "r");
    if (!fp) return 0.0;
    char line[256];
    double kb = 0.0;
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            sscanf(line + 6, "%lf", &kb);
            break;
        }
    }
    fclose(fp);
    return kb / 1024.0;
}

// ============================================================================
// Minimal JSON Value + Recursive Descent Parser + Escaper
// ============================================================================
struct JVal {
    enum Type { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } type = J_NULL;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JVal> arr;
    std::map<std::string, JVal> obj;

    const JVal *get(const std::string &k) const {
        if (type != J_OBJ) return nullptr;
        auto it = obj.find(k);
        return it == obj.end() ? nullptr : &it->second;
    }
    std::string get_str(const std::string &k, const std::string &def = "") const {
        const JVal *v = get(k);
        return (v && v->type == J_STR) ? v->str : def;
    }
    bool get_bool(const std::string &k, bool def = false) const {
        const JVal *v = get(k);
        return (v && v->type == J_BOOL) ? v->b : def;
    }
    double get_num(const std::string &k, double def = 0.0) const {
        const JVal *v = get(k);
        return (v && v->type == J_NUM) ? v->num : def;
    }
};

std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 16);
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    out.push_back('"');
    return out;
}

struct JParser {
    const std::string &s;
    size_t i = 0;

    void skip_ws() {
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    }

    static void append_utf8(std::string &out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_hex4(uint32_t &v) {
        if (i + 4 > s.size()) return false;
        v = 0;
        for (int k = 0; k < 4; ++k) {
            char c = s[i++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= (c - '0');
            else if (c >= 'a' && c <= 'f') v |= (c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= (c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool parse_string(std::string &out) {
        if (i >= s.size() || s[i] != '"') return false;
        ++i;
        out.clear();
        while (i < s.size()) {
            char c = s[i++];
            if (c == '"') return true;
            if (c == '\\') {
                if (i >= s.size()) return false;
                char e = s[i++];
                switch (e) {
                    case '"':  out.push_back('"');  break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/');  break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() &&
                            s[i] == '\\' && s[i + 1] == 'u') {
                            i += 2;
                            uint32_t lo = 0;
                            if (!parse_hex4(lo)) return false;
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_value(JVal &val) {
        skip_ws();
        if (i >= s.size()) return false;
        char c = s[i];
        if (c == '"') {
            val.type = JVal::J_STR;
            return parse_string(val.str);
        }
        if (c == '{') {
            ++i;
            val.type = JVal::J_OBJ;
            skip_ws();
            if (i < s.size() && s[i] == '}') { ++i; return true; }
            for (;;) {
                skip_ws();
                std::string k;
                if (!parse_string(k)) return false;
                skip_ws();
                if (i >= s.size() || s[i] != ':') return false;
                ++i;
                JVal v;
                if (!parse_value(v)) return false;
                val.obj[std::move(k)] = std::move(v);
                skip_ws();
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                if (i < s.size() && s[i] == '}') { ++i; return true; }
                return false;
            }
        }
        if (c == '[') {
            ++i;
            val.type = JVal::J_ARR;
            skip_ws();
            if (i < s.size() && s[i] == ']') { ++i; return true; }
            for (;;) {
                JVal v;
                if (!parse_value(v)) return false;
                val.arr.push_back(std::move(v));
                skip_ws();
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                if (i < s.size() && s[i] == ']') { ++i; return true; }
                return false;
            }
        }
        if (s.compare(i, 4, "true")  == 0) { i += 4; val.type = JVal::J_BOOL; val.b = true;  return true; }
        if (s.compare(i, 5, "false") == 0) { i += 5; val.type = JVal::J_BOOL; val.b = false; return true; }
        if (s.compare(i, 4, "null")  == 0) { i += 4; val.type = JVal::J_NULL; return true; }
        size_t start = i;
        if (s[i] == '-') ++i;
        while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' ||
               s[i] == 'e' || s[i] == 'E' || s[i] == '+' || s[i] == '-')) ++i;
        if (i == start) return false;
        val.type = JVal::J_NUM;
        val.num = strtod(s.substr(start, i - start).c_str(), nullptr);
        return true;
    }
};

bool parse_json(const std::string &s, JVal &out) {
    JParser p{s, 0};
    return p.parse_value(out);
}

// ============================================================================
// Compact JSON Schema -> GBNF Grammar Converter
// Supports strict objects (properties, required, enum, string, number, integer,
// boolean, array) and generic JSON objects.
// ============================================================================
std::string gbnf_literal(const std::string &s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else out.push_back(static_cast<char>(c));
    }
    out.push_back('"');
    return out;
}

const char *kGbnfPrimitives =
    "ws ::= ([ \\t\\n] ws)?\n"
    "sp ::= \" \"?\n"
    "string ::= \"\\\"\" char* \"\\\"\"\n"
    "char ::= [^\"\\\\\\n\\r] | \"\\\\\" ([\"\\\\/bfnrt] | \"u\" [0-9a-fA-F] [0-9a-fA-F] [0-9a-fA-F] [0-9a-fA-F])\n"
    "integer ::= \"-\"? ([0-9] | [1-9] [0-9]*)\n"
    "number ::= \"-\"? ([0-9] | [1-9] [0-9]*) (\".\" [0-9]+)? ([eE] [-+]? [0-9]+)?\n"
    "boolean ::= \"true\" | \"false\"\n"
    "null ::= \"null\"\n"
    "value ::= object | array | string | number | boolean | null\n"
    "array ::= \"[\" sp (value (\",\" sp value)*)? \"]\"\n"
    "object ::= \"{\" sp (pair (\",\" sp pair)*)? \"}\"\n"
    "pair ::= string \":\" sp value\n";

struct GbnfBuilder {
    int counter = 0;
    std::string rules;

    std::string next_rule(const std::string &prefix) {
        return prefix + "-" + std::to_string(++counter);
    }

    std::string emit(const JVal &schema, const std::string &name_hint) {
        if (const JVal *en = schema.get("enum"); en && en->type == JVal::J_ARR && !en->arr.empty()) {
            std::string r = next_rule(name_hint);
            std::string expr;
            for (size_t i = 0; i < en->arr.size(); ++i) {
                if (i > 0) expr += " | ";
                const JVal &v = en->arr[i];
                if (v.type == JVal::J_STR) {
                    expr += gbnf_literal(json_escape(v.str));
                } else if (v.type == JVal::J_NUM) {
                    char buf[64];
                    snprintf(buf, sizeof(buf), "%g", v.num);
                    expr += gbnf_literal(buf);
                } else if (v.type == JVal::J_BOOL) {
                    expr += gbnf_literal(v.b ? "true" : "false");
                } else {
                    expr += gbnf_literal("null");
                }
            }
            rules += r + " ::= (" + expr + ")\n";
            return r;
        }

        std::string tp = schema.get_str("type");
        if (tp == "string")  return "string";
        if (tp == "integer") return "integer";
        if (tp == "number")  return "number";
        if (tp == "boolean") return "boolean";
        if (tp == "null")    return "null";
        if (tp == "array") {
            const JVal *items = schema.get("items");
            if (!items || items->type != JVal::J_OBJ) return "array";
            std::string item_rule = emit(*items, "item");
            std::string r = next_rule(name_hint);
            rules += r + " ::= \"[\" sp (" + item_rule + " (\",\" sp " + item_rule + ")*)? \"]\"\n";
            return r;
        }
        if (tp == "object") {
            const JVal *props = schema.get("properties");
            if (!props || props->type != JVal::J_OBJ || props->obj.empty()) return "object";

            std::vector<std::string> req_order;
            std::set<std::string> req_set;
            if (const JVal *req = schema.get("required"); req && req->type == JVal::J_ARR) {
                for (const auto &rv : req->arr) {
                    if (rv.type == JVal::J_STR && props->obj.count(rv.str)) {
                        req_order.push_back(rv.str);
                        req_set.insert(rv.str);
                    }
                }
            }
            std::vector<std::string> opt_order;
            for (const auto &kv : props->obj) {
                if (!req_set.count(kv.first)) opt_order.push_back(kv.first);
            }

            std::string r = next_rule(name_hint);
            std::string seq = "\"{\" sp";
            bool first = true;
            for (const auto &k : req_order) {
                std::string vr = emit(props->obj.at(k), "prop");
                if (!first) seq += " \",\" sp";
                seq += " " + gbnf_literal(json_escape(k)) + " \":\" sp " + vr;
                first = false;
            }
            for (const auto &k : opt_order) {
                std::string vr = emit(props->obj.at(k), "prop");
                if (!first) {
                    seq += " (\",\" sp " + gbnf_literal(json_escape(k)) + " \":\" sp " + vr + ")?";
                } else {
                    seq += " (" + gbnf_literal(json_escape(k)) + " \":\" sp " + vr + ")?";
                    first = false;
                }
            }
            seq += " \"}\"";
            rules += r + " ::= " + seq + "\n";
            return r;
        }
        return "value";
    }
};

std::string build_gbnf_from_response_format(const JVal *rf) {
    if (!rf || rf->type != JVal::J_OBJ) return "";
    std::string tp = rf->get_str("type");
    if (tp == "json_object") {
        return std::string("root ::= object\n") + kGbnfPrimitives;
    }
    if (tp == "json_schema") {
        const JVal *js = rf->get("json_schema");
        const JVal *schema = js ? js->get("schema") : rf->get("schema");
        if (!schema || schema->type != JVal::J_OBJ) {
            return std::string("root ::= object\n") + kGbnfPrimitives;
        }
        GbnfBuilder b;
        std::string top = b.emit(*schema, "top");
        return "root ::= " + top + "\n" + b.rules + kGbnfPrimitives;
    }
    return "";
}

// ============================================================================
// Stepless Dynamic KV + On-Demand Multimodal Vision Engine (HTP0 + libmtmd)
// ============================================================================
struct ImageInput {
    std::string path;
    std::vector<uint8_t> bytes;
};

static std::vector<uint8_t> base64_decode(const std::string &in) {
    static const int8_t T[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };
    std::vector<uint8_t> out;
    out.reserve((in.size() * 3) / 4);
    int val = 0, valb = -8;
    for (unsigned char c : in) {
        int8_t d = T[c];
        if (d == -1) continue;
        val = (val << 6) + d;
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

struct InferResult {
    bool ok = false;
    std::string error;
    std::string content;
    std::string finish_reason = "stop";
    int prompt_tokens = 0;
    int image_count = 0;
    int completion_tokens = 0;
    int prefix_reused = 0;
    double prompt_ms = 0.0;
    double predict_ms = 0.0;
    double resize_ms = 0.0;
    uint32_t n_ctx = 0;
    int expansions_in_gen = 0;
};

struct SteplessEngine {
    std::string model_path;
    std::string mmproj_path;
    std::string backend_dir;
    std::string device_name = "HTP0";
    std::string vision_device = "CPU"; // "CPU", "GPUOpenCL", "HTP0", or "auto"
    int n_threads = 6;
    int n_gpu_layers = 99;
    int idle_release_sec = 60;
    int image_min_tokens = -1;
    int image_max_tokens = 384;

    llama_model   *model = nullptr;
    const llama_vocab *vocab = nullptr;
    llama_context *ctx = nullptr;
    llama_batch_ext *batch = nullptr;
    ggml_threadpool_t threadpool = nullptr;
    mtmd_context *mctx = nullptr;

    std::mutex mu;
    std::vector<llama_token> cached_tokens;

    // Telemetry (atomics for lock-free /health & /props)
    std::atomic<bool>     ready{false};
    std::atomic<bool>     busy{false};
    std::atomic<bool>     vision_loaded{false};
    std::atomic<uint32_t> cur_ctx{0};
    std::atomic<uint64_t> total_requests{0};
    std::atomic<uint64_t> total_resizes{0};
    std::atomic<uint64_t> total_idle_releases{0};
    std::atomic<int64_t>  last_activity_ms{0};
    std::atomic<int64_t>  last_resize_us{0};
    double model_load_ms = 0.0;
    int small_req_streak = 0;

    static void mtmd_timing_log_cb(enum ggml_log_level level, const char * text, void *) {
        if (level >= GGML_LOG_LEVEL_WARN ||
            (text && (strstr(text, "encoded in") || strstr(text, "decoded") || strstr(text, "mtmd") || strstr(text, "Vulkan")))) {
            fputs(text, stderr);
        }
    }

    static void quiet_log_cb(enum ggml_log_level level, const char * text, void *) {
        if (level >= GGML_LOG_LEVEL_WARN) {
            fputs(text, stderr);
        }
    }

    bool init_model(uint32_t init_ctx) {
        double t0 = now_us();
        llama_log_set(quiet_log_cb, nullptr);
        llama_backend_init();
        if (!backend_dir.empty()) {
            ggml_backend_load_all_from_path(backend_dir.c_str());
            // Explicitly load optional libggml-vulkan.so DL plugin (libggml.so built with GGML_BACKEND_DL=OFF skips dir scan)
            std::string vk_so = backend_dir + "/libggml-vulkan.so";
            if (access(vk_so.c_str(), R_OK) == 0) {
                ggml_backend_reg_t vreg = ggml_backend_load(vk_so.c_str());
                if (vreg) {
                    fprintf(stderr, "[steplessd] Loaded optional Vulkan backend plugin: %s\n", vk_so.c_str());
                } else {
                    fprintf(stderr, "[steplessd] WARN: ggml_backend_load(%s) returned null\n", vk_so.c_str());
                }
            }
        } else {
            ggml_backend_load_all();
        }

        // Create persistent CPU threadpool once (eliminates per-split pthread overhead on 172 HTP0/CPU splits!)
        struct ggml_threadpool_params tpp = ggml_threadpool_params_default(n_threads);
        tpp.paused = true; // 0.0% CPU when idle; resumed strictly during active inference
        threadpool = ggml_threadpool_new(&tpp);
        fprintf(stderr, "[steplessd] Persistent ggml_threadpool created (n_threads=%d, idle-paused)\n", n_threads);

        size_t ndev = ggml_backend_dev_count();
        fprintf(stderr, "[steplessd] Loaded backends, device count=%zu:\n", ndev);
        for (size_t i = 0; i < ndev; ++i) {
            ggml_backend_dev_t d = ggml_backend_dev_get(i);
            fprintf(stderr, "  [%zu] %s (%s)\n", i, ggml_backend_dev_name(d), ggml_backend_dev_description(d));
        }

        llama_model_params mparams = llama_model_default_params();
        mparams.n_gpu_layers = n_gpu_layers;
        mparams.no_host = true;

        ggml_backend_dev_t devs[2] = { nullptr, nullptr };
        if (device_name != "none" && !device_name.empty()) {
            ggml_backend_dev_t target = ggml_backend_dev_by_name(device_name.c_str());
            if (!target) {
                fprintf(stderr, "[steplessd] ERROR: device '%s' not found!\n", device_name.c_str());
                return false;
            }
            devs[0] = target;
            mparams.devices = devs;
            fprintf(stderr, "[steplessd] Pinning weights to device: %s (ngl=%d, no_host=true)\n",
                    device_name.c_str(), n_gpu_layers);
        } else {
            mparams.n_gpu_layers = 0;
        }

        model = llama_model_load_from_file(model_path.c_str(), mparams);
        if (!model) {
            fprintf(stderr, "[steplessd] ERROR: failed to load model %s\n", model_path.c_str());
            return false;
        }
        vocab = llama_model_get_vocab(model);
        model_load_ms = (now_us() - t0) / 1000.0;
        fprintf(stderr, "[steplessd] Model loaded into %s in %.1f ms (RSS=%.1f MB)\n",
                device_name.c_str(), model_load_ms, read_rss_mb());

        if (init_ctx > 0) {
            double rms = 0.0;
            if (!rebuild_ctx_locked(clamp_ctx(init_ctx), rms)) {
                fprintf(stderr, "[steplessd] ERROR: initial context alloc (%u) failed\n", init_ctx);
                return false;
            }
            fprintf(stderr, "[steplessd] Initial FP16 KV ctx=%u allocated in %.1f ms (RSS=%.1f MB)\n",
                    cur_ctx.load(), rms, read_rss_mb());
        }

        last_activity_ms.store(now_ms());
        ready.store(true);
        return true;
    }

    void free_ctx_locked() {
        if (batch) {
            llama_batch_ext_free(batch);
            batch = nullptr;
        }
        if (ctx) {
            if (threadpool) llama_detach_threadpool(ctx);
            llama_free(ctx);
            ctx = nullptr;
        }
        cached_tokens.clear();
        cur_ctx.store(0);
    }

    bool rebuild_ctx_locked(uint32_t target_ctx, double &resize_ms_out) {
        double t0 = now_us();
        free_ctx_locked();

        llama_context_params cparams = llama_context_default_params();
        cparams.n_ctx           = target_ctx;
        // For >64K FP16 KV, halve ubatch to 256 so HTP0 compute scratch fits cleanly inside 4GB FastRPC IOVA
        uint32_t ub             = (target_ctx > 65536) ? 256 : 512;
        cparams.n_batch         = ub;
        cparams.n_ubatch        = ub;
        cparams.n_seq_max       = 1;
        cparams.n_threads       = n_threads;
        cparams.n_threads_batch = n_threads;
        cparams.offload_kqv     = false;         // Keep FP16 KV cache in 24GB CPU RAM!
        cparams.type_k          = GGML_TYPE_F16; // Lossless FP16 (q8_0 breaks Qwen3.5+HTP0)
        cparams.type_v          = GGML_TYPE_F16;
        cparams.flash_attn_type = LLAMA_FLASH_ATTN_TYPE_AUTO;
        cparams.no_perf         = false;

        try {
            ctx = llama_init_from_model(model, cparams);
        } catch (const std::exception &e) {
            fprintf(stderr, "[steplessd] ERROR: llama_init_from_model(%u) threw: %s\n", target_ctx, e.what());
            fflush(stderr);
            ctx = nullptr;
        } catch (...) {
            ctx = nullptr;
        }
        if (!ctx) {
            resize_ms_out = (now_us() - t0) / 1000.0;
            return false;
        }
        if (threadpool) {
            llama_attach_threadpool(ctx, threadpool, threadpool);
        }
        batch = llama_batch_ext_init(ctx);
        uint32_t actual = llama_n_ctx(ctx);
        cur_ctx.store(actual);
        double elapsed_us = now_us() - t0;
        resize_ms_out = elapsed_us / 1000.0;
        last_resize_us.store(static_cast<int64_t>(elapsed_us));
        total_resizes.fetch_add(1);
        fprintf(stderr, "[steplessd] KV ctx -> %u (~%.0f MB FP16) in %.1f ms | RSS=%.1f MB\n",
                actual, actual * 32.0 / 1024.0, resize_ms_out, read_rss_mb());
        fflush(stderr);
        return true;
    }

    bool release_kv(bool is_idle) {
        std::lock_guard<std::mutex> lk(mu);
        if (!ctx) return false;
        uint32_t old_c = cur_ctx.load();
        double rss_before = read_rss_mb();
        free_ctx_locked();
        double rss_after = read_rss_mb();
        if (is_idle) total_idle_releases.fetch_add(1);
        fprintf(stderr, "[steplessd] Released KV ctx=%u -> 0 MB (%s) | RSS %.1f -> %.1f MB\n",
                old_c, is_idle ? "idle" : "manual", rss_before, rss_after);
        return true;
    }

    void idle_monitor_loop() {
        while (g_running.load()) {
            sleep(1);
            if (!ready.load() || idle_release_sec <= 0) continue;
            if (busy.load() || cur_ctx.load() == 0) continue;
            int64_t idle_ms = now_ms() - last_activity_ms.load();
            if (idle_ms >= static_cast<int64_t>(idle_release_sec) * 1000) {
                release_kv(true);
            }
        }
    }

    std::vector<llama_token> tokenize(const std::string &text) const {
        int32_t n = -llama_tokenize(vocab, text.c_str(), static_cast<int32_t>(text.size()),
                                    nullptr, 0, false, true);
        if (n <= 0) return {};
        std::vector<llama_token> toks(static_cast<size_t>(n));
        int32_t got = llama_tokenize(vocab, text.c_str(), static_cast<int32_t>(text.size()),
                                     toks.data(), n, false, true);
        if (got < 0) return {};
        toks.resize(static_cast<size_t>(got));
        return toks;
    }

    bool eval_tokens_locked(const std::vector<llama_token> &tokens, size_t start_pos, bool want_last_logits) {
        const size_t n_batch = std::max<size_t>(1, llama_n_batch(ctx));
        size_t n = tokens.size();
        for (size_t i = start_pos; i < n; i += n_batch) {
            size_t chunk = std::min(n_batch, n - i);
            llama_batch_ext_clear(batch);
            for (size_t j = 0; j < chunk; ++j) {
                int32_t idx = llama_batch_ext_add_token(batch, 0, tokens[i + j]);
                if (idx < 0) return false;
                llama_pos pos = static_cast<llama_pos>(i + j);
                llama_batch_ext_set_pos(batch, idx, &pos);
                bool is_last = (i + j + 1 == n);
                llama_batch_ext_set_output_logits(batch, idx, want_last_logits && is_last);
            }
            int32_t rc = -1;
            try {
                rc = llama_process(ctx, LLAMA_PROCESS_TYPE_DECODE, batch);
            } catch (const std::exception &e) {
                fprintf(stderr, "[steplessd] llama_process threw: %s\n", e.what());
                fflush(stderr);
                return false;
            }
            if (rc != 0) {
                fprintf(stderr, "[steplessd] llama_process failed rc=%d at pos=%zu/%zu\n", rc, i, n);
                fflush(stderr);
                return false;
            }
        }
        return true;
    }

    bool ensure_mmproj_locked(std::string &err_out) {
        if (mctx) return true;
        if (mmproj_path.empty() || access(mmproj_path.c_str(), R_OK) != 0) {
            err_out = "mmproj not found at " + mmproj_path;
            return false;
        }
        double t0 = now_us();
        mtmd_helper_log_set(mtmd_timing_log_cb, nullptr);
        mtmd_context_params mp = mtmd_context_params_default();
        if (vision_device == "CPU" || vision_device == "cpu" || vision_device == "none") {
            mp.use_gpu = false;
            mp.device  = nullptr;
        } else if (vision_device == "auto") {
            mp.use_gpu = true;
            mp.device  = nullptr;
        } else {
            ggml_backend_dev_t vdev = ggml_backend_dev_by_name(vision_device.c_str());
            if (vdev) {
                mp.use_gpu = true;
                mp.device  = vdev;
            } else {
                fprintf(stderr, "[steplessd] WARN: vision device '%s' not found, falling back to CPU\n",
                        vision_device.c_str());
                mp.use_gpu = false;
                mp.device  = nullptr;
            }
        }
        mp.n_threads        = n_threads;
        if (image_min_tokens > 0) mp.image_min_tokens = image_min_tokens;
        mp.image_max_tokens = image_max_tokens;
        mp.warmup           = false;
        mp.print_timings    = false;
        mctx = mtmd_init_from_file(mmproj_path.c_str(), model, mp);
        if (!mctx || !mtmd_support_vision(mctx)) {
            if (mctx) { mtmd_free(mctx); mctx = nullptr; }
            err_out = "failed to initialize vision projector from " + mmproj_path;
            return false;
        }
        vision_loaded.store(true);
        fprintf(stderr, "[steplessd] Vision mmproj loaded on %s (%dT, img_tok=%d..%d) in %.1f ms | RSS=%.1f MB\n",
                mp.use_gpu ? (mp.device ? ggml_backend_dev_name(mp.device) : "AUTO_GPU") : "CPU",
                n_threads, image_min_tokens, image_max_tokens, (now_us() - t0) / 1000.0, read_rss_mb());
        fflush(stderr);
        return true;
    }

    InferResult infer_chat(const std::string &prompt_text,
                           const std::vector<ImageInput> &images,
                           const std::string &gbnf_grammar,
                           float temperature,
                           int max_tokens,         // <= 0 means unlimited
                           uint32_t min_ctx_hint,  // optional explicit floor
                           bool structured_output) {
        InferResult res;
        std::lock_guard<std::mutex> lk(mu);
        busy.store(true);
        last_activity_ms.store(now_ms());
        total_requests.fetch_add(1);

        const bool has_vision = !images.empty();
        res.image_count = static_cast<int>(images.size());

        std::vector<llama_token> prompt_tokens;
        std::vector<mtmd_bitmap *> bitmaps;
        mtmd_input_chunks *chunks = nullptr;
        auto cleanup_vision = [&]() {
            if (chunks) { mtmd_input_chunks_free(chunks); chunks = nullptr; }
            for (auto *b : bitmaps) if (b) mtmd_bitmap_free(b);
            bitmaps.clear();
        };

        uint32_t n_in = 0;
        if (has_vision) {
            if (!ensure_mmproj_locked(res.error)) {
                busy.store(false);
                return res;
            }
            mtmd_helper_init_opt opt = mtmd_helper_init_opt_default();
            for (const auto &img : images) {
                mtmd_helper_bitmap_wrapper bw{nullptr, nullptr};
                if (!img.path.empty()) {
                    bw = mtmd_helper_bitmap_init_from_file(mctx, img.path.c_str(), false, opt);
                } else if (!img.bytes.empty()) {
                    bw = mtmd_helper_bitmap_init_from_buf(mctx, img.bytes.data(), img.bytes.size(), false, opt);
                }
                if (!bw.bitmap) {
                    cleanup_vision();
                    res.error = "failed to decode image input " + img.path;
                    busy.store(false);
                    return res;
                }
                bitmaps.push_back(bw.bitmap);
            }

            chunks = mtmd_input_chunks_init();
            mtmd_input_text inp_txt{prompt_text.c_str(), prompt_text.size(), false, true};
            std::vector<const mtmd_bitmap *> cbmps(bitmaps.begin(), bitmaps.end());
            int32_t trc = mtmd_tokenize(mctx, chunks, &inp_txt, cbmps.data(), cbmps.size());
            if (trc != 0) {
                cleanup_vision();
                res.error = "mtmd_tokenize failed rc=" + std::to_string(trc);
                busy.store(false);
                return res;
            }
            n_in = static_cast<uint32_t>(mtmd_helper_get_n_tokens(chunks));
        } else {
            // 1. Exact real-time tokenization (< 0.5 ms)
            prompt_tokens = tokenize(prompt_text);
            if (prompt_tokens.empty()) {
                res.error = "empty prompt tokens";
                busy.store(false);
                return res;
            }
            n_in = static_cast<uint32_t>(prompt_tokens.size());
        }

        res.prompt_tokens = static_cast<int>(n_in);
        if (n_in + 64 > kMaxCtx) {
            cleanup_vision();
            res.error = "prompt exceeds 128K Hexagon NPU lossless FP16 ceiling (" + std::to_string(n_in) + " tokens)";
            busy.store(false);
            return res;
        }

        // 2. Three-layer exact stepless KV sizing
        uint32_t out_reserve = 512;
        if (max_tokens > 0) {
            out_reserve = static_cast<uint32_t>(std::min(max_tokens, 8192));
        } else if (structured_output) {
            out_reserve = 512;
        } else {
            out_reserve = std::max<uint32_t>(1024, std::min<uint32_t>(4096, n_in / 4));
        }
        uint32_t need_ctx = clamp_ctx(n_in + out_reserve + 256);
        if (min_ctx_hint > 0) {
            need_ctx = std::max(need_ctx, clamp_ctx(min_ctx_hint));
        }

        uint32_t current = cur_ctx.load();
        double resize_ms = 0.0;
        bool need_rebuild = false;
        uint32_t target_ctx = current;

        if (!ctx || current == 0) {
            need_rebuild = true;
            target_ctx = need_ctx;
            small_req_streak = 0;
        } else if (need_ctx > current) {
            need_rebuild = true;
            uint32_t grown = (min_ctx_hint > 0 && need_ctx == clamp_ctx(min_ctx_hint))
                                 ? need_ctx
                                 : clamp_ctx(need_ctx + need_ctx / 4);
            target_ctx = std::max(need_ctx, grown);
            small_req_streak = 0;
        } else if (current > need_ctx + kShrinkGap) {
            ++small_req_streak;
            if (small_req_streak >= kShrinkHits) {
                need_rebuild = true;
                target_ctx = need_ctx;
                small_req_streak = 0;
            }
        } else {
            small_req_streak = 0;
        }

        if (need_rebuild) {
            if (!rebuild_ctx_locked(target_ctx, resize_ms)) {
                cleanup_vision();
                res.error = "failed to allocate llama_context n_ctx=" + std::to_string(target_ctx);
                busy.store(false);
                return res;
            }
        }
        res.resize_ms = resize_ms;
        res.n_ctx = cur_ctx.load();

        // 3. Prefix KV reuse (text-only fast path; vision clears KV cleanly)
        llama_memory_t mem = llama_get_memory(ctx);
        size_t start_pos = 0;
        if (!has_vision && !need_rebuild && !cached_tokens.empty()) {
            size_t lcp = 0;
            size_t lim = std::min(cached_tokens.size(), prompt_tokens.size());
            while (lcp < lim && cached_tokens[lcp] == prompt_tokens[lcp]) ++lcp;
            if (lcp == prompt_tokens.size() && lcp > 0) --lcp;
            if (lcp > 0 && llama_memory_seq_rm(mem, 0, static_cast<llama_pos>(lcp), -1)) {
                start_pos = lcp;
                cached_tokens.resize(lcp);
            } else {
                llama_memory_clear(mem, false);
                cached_tokens.clear();
            }
        } else {
            llama_memory_clear(mem, false);
            cached_tokens.clear();
        }
        res.prefix_reused = static_cast<int>(start_pos);

        struct ThreadpoolGuard {
            ggml_threadpool_t tp;
            explicit ThreadpoolGuard(ggml_threadpool_t p) : tp(p) { if (tp) ggml_threadpool_resume(tp); }
            ~ThreadpoolGuard() { if (tp) ggml_threadpool_pause(tp); }
        } tp_guard(threadpool);

        // 4. Prefill prompt (text or multimodal ViT + M-RoPE chunks)
        fprintf(stderr, "[steplessd] PREFILL start in=%u imgs=%d reused=%d ctx=%u gbnf_len=%zu\n",
                n_in, res.image_count, res.prefix_reused, res.n_ctx, gbnf_grammar.size());
        fflush(stderr);
        double t_pp0 = now_us();
        llama_pos n_past = 0;
        if (has_vision) {
            int32_t erc = -1;
            try {
                erc = mtmd_helper_eval_chunks(mctx, ctx, chunks, 0, 0,
                                              static_cast<int32_t>(llama_n_batch(ctx)),
                                              true, &n_past);
            } catch (const std::exception &e) {
                fprintf(stderr, "[steplessd] mtmd_helper_eval_chunks threw: %s\n", e.what());
                fflush(stderr);
                erc = -1;
            }
            cleanup_vision();
            if (erc != 0) {
                llama_memory_clear(mem, false);
                res.error = "multimodal prefill failed rc=" + std::to_string(erc);
                busy.store(false);
                return res;
            }
        } else {
            if (!eval_tokens_locked(prompt_tokens, start_pos, true)) {
                llama_memory_clear(mem, false);
                cached_tokens.clear();
                res.error = "prompt prefill failed";
                busy.store(false);
                return res;
            }
            n_past = static_cast<llama_pos>(prompt_tokens.size());
        }
        res.prompt_ms = (now_us() - t_pp0) / 1000.0;
        std::vector<llama_token> all_tokens = prompt_tokens;

        // 5. Build fast sampler chain + separate GBNF grammar for rejection sampling!
        // (On Qwen3.5's 248,320 vocab, rejection sampling checks the top sampled token in 0.01ms
        //  and only falls back to full-vocab grammar masking on the <1% grammar-violating steps.)
        auto sparams = llama_sampler_chain_default_params();
        llama_sampler *smpl = llama_sampler_chain_init(sparams);
        if (temperature <= 0.05f) {
            llama_sampler_chain_add(smpl, llama_sampler_init_greedy());
        } else {
            llama_sampler_chain_add(smpl, llama_sampler_init_top_k(40));
            llama_sampler_chain_add(smpl, llama_sampler_init_top_p(0.95f, 1));
            llama_sampler_chain_add(smpl, llama_sampler_init_temp(temperature));
            llama_sampler_chain_add(smpl, llama_sampler_init_dist(LLAMA_DEFAULT_SEED));
        }

        llama_sampler *grmr = nullptr;
        if (!gbnf_grammar.empty()) {
            double tg0 = now_us();
            grmr = llama_sampler_init_grammar(vocab, gbnf_grammar.c_str(), "root");
            if (grmr) {
                fprintf(stderr, "[steplessd] GBNF grammar ready in %.1f ms (rejection-sampling mode)\n",
                        (now_us() - tg0) / 1000.0);
            } else {
                fprintf(stderr, "[steplessd] WARN: GBNF parse failed, continuing unconstrained\n");
            }
            fflush(stderr);
        }

        const int32_t n_vocab = llama_vocab_n_tokens(vocab);
        std::vector<llama_token_data> cur_data;
        auto sample_next_token = [&]() -> llama_token {
            // Fast path: sample without scanning 248K vocab through GBNF
            llama_token tok = llama_sampler_sample(smpl, ctx, -1);
            if (!grmr) return tok;

            // Test single candidate against GBNF in ~0.01ms
            llama_token_data one_td{tok, 0.0f, 0.0f};
            llama_token_data_array one_arr{&one_td, 1, -1, false};
            llama_sampler_apply(grmr, &one_arr);
            if (one_td.logit != -INFINITY) {
                llama_sampler_accept(grmr, tok);
                return tok;
            }

            // Rare fallback: mask full vocab with GBNF then apply fast sampler
            const float *logits = llama_get_logits_ith(ctx, -1);
            cur_data.resize(static_cast<size_t>(n_vocab));
            for (int32_t id = 0; id < n_vocab; ++id) {
                cur_data[static_cast<size_t>(id)] = {id, logits[id], 0.0f};
            }
            llama_token_data_array cur_p{cur_data.data(), cur_data.size(), -1, false};
            llama_sampler_apply(grmr, &cur_p);
            llama_sampler_apply(smpl, &cur_p);
            llama_token chosen = (cur_p.selected >= 0 && static_cast<size_t>(cur_p.selected) < cur_p.size)
                                     ? cur_p.data[cur_p.selected].id
                                     : llama_vocab_eos(vocab);
            llama_sampler_accept(grmr, chosen);
            llama_sampler_accept(smpl, chosen);
            return chosen;
        };

        // 6. Autoregressive decode with automatic mid-generation ctx expansion fuse!
        double t_gen0 = now_us();
        std::string output;
        int n_gen = 0;
        int hard_cap = (max_tokens > 0) ? max_tokens : static_cast<int>(kMaxCtx);
        fprintf(stderr, "[steplessd] REQ in=%u reused=%d ctx=%u resize=%.1fms pp=%.1fms gbnf=%s\n",
                n_in, res.prefix_reused, res.n_ctx, res.resize_ms, res.prompt_ms,
                grmr ? "yes" : "no");
        fflush(stderr);

        while (n_gen < hard_cap) {
            llama_token tok = sample_next_token();
            if (llama_vocab_is_eog(vocab, tok)) {
                res.finish_reason = "stop";
                break;
            }

            char piece[256];
            int32_t plen = llama_token_to_piece(vocab, tok, piece, sizeof(piece), 0, false);
            if (plen > 0) {
                output.append(piece, static_cast<size_t>(plen));
            }
            all_tokens.push_back(tok);
            ++n_gen;

            // Check mid-generation expansion fuse (text-only; vision keeps fixed n_ctx)
            uint32_t live_ctx = cur_ctx.load();
            if (!has_vision && all_tokens.size() + 16 >= live_ctx) {
                if (live_ctx >= kMaxCtx) {
                    res.finish_reason = "length";
                    break;
                }
                uint32_t expanded = clamp_ctx(std::min<uint32_t>(kMaxCtx, live_ctx * 2));
                double exp_ms = 0.0;
                fprintf(stderr, "[steplessd] Mid-generation fuse triggered (%zu/%u) -> expanding to %u\n",
                        all_tokens.size(), live_ctx, expanded);
                if (!rebuild_ctx_locked(expanded, exp_ms)) {
                    res.finish_reason = "length";
                    break;
                }
                res.resize_ms += exp_ms;
                res.n_ctx = cur_ctx.load();
                ++res.expansions_in_gen;
                if (!eval_tokens_locked(all_tokens, 0, true)) {
                    res.error = "replay after expansion failed";
                    if (grmr) llama_sampler_free(grmr);
                    llama_sampler_free(smpl);
                    busy.store(false);
                    return res;
                }
                n_past = static_cast<llama_pos>(all_tokens.size());
                continue;
            }
            if (has_vision && static_cast<uint32_t>(n_in + n_gen + 8) >= live_ctx) {
                res.finish_reason = "length";
                break;
            }

            // Normal single-token decode step (uses exact M-RoPE n_past cursor!)
            llama_batch_ext_clear(batch);
            int32_t idx = llama_batch_ext_add_token(batch, 0, tok);
            llama_pos pos = n_past++;
            llama_batch_ext_set_pos(batch, idx, &pos);
            llama_batch_ext_set_output_logits(batch, idx, true);
            int32_t drc = -1;
            try {
                drc = llama_process(ctx, LLAMA_PROCESS_TYPE_DECODE, batch);
            } catch (const std::exception &e) {
                fprintf(stderr, "[steplessd] decode threw: %s\n", e.what());
                fflush(stderr);
                res.finish_reason = "error";
                break;
            }
            if (drc != 0) {
                res.finish_reason = "length";
                break;
            }
        }

        if (n_gen >= hard_cap && max_tokens > 0) {
            res.finish_reason = "length";
        }

        res.predict_ms = (now_us() - t_gen0) / 1000.0;
        res.completion_tokens = n_gen;
        res.content = std::move(output);
        res.ok = true;
        if (!has_vision) cached_tokens = std::move(all_tokens);
        else cached_tokens.clear();

        fprintf(stderr, "[steplessd] DONE out=%d tg=%.1f t/s (%.1f ms)\n",
                n_gen, res.predict_ms > 0.01 ? (n_gen * 1000.0 / res.predict_ms) : 0.0, res.predict_ms);
        fflush(stderr);

        if (grmr) llama_sampler_free(grmr);
        llama_sampler_free(smpl);
        last_activity_ms.store(now_ms());
        busy.store(false);
        return res;
    }

    ~SteplessEngine() {
        free_ctx_locked();
        if (mctx) {
            mtmd_free(mctx);
            mctx = nullptr;
        }
        if (threadpool) {
            ggml_threadpool_free(threadpool);
            threadpool = nullptr;
        }
        if (model) {
            llama_model_free(model);
            model = nullptr;
        }
        llama_backend_free();
    }
};

// ============================================================================
// ChatML Prompt Formatter (Qwen3.5 + Multimodal OpenAI content[] / images[])
// ============================================================================
std::string format_qwen35_chatml(const std::vector<JVal> &messages,
                                 const JVal *top_images,
                                 bool enable_thinking,
                                 std::vector<ImageInput> &images_out) {
    const std::string marker = mtmd_default_marker();
    std::string out;
    out.reserve(4096);

    int last_user_idx = -1;
    for (int i = 0; i < static_cast<int>(messages.size()); ++i) {
        if (messages[i].get_str("role", "user") == "user") last_user_idx = i;
    }

    for (int i = 0; i < static_cast<int>(messages.size()); ++i) {
        const auto &m = messages[i];
        std::string role = m.get_str("role", "user");
        std::string content_str;

        if (i == last_user_idx && top_images && top_images->type == JVal::J_ARR) {
            for (const auto &iv : top_images->arr) {
                if (iv.type == JVal::J_STR && !iv.str.empty()) {
                    ImageInput inp;
                    if (iv.str.rfind("data:", 0) == 0) {
                        size_t comma = iv.str.find(',');
                        if (comma != std::string::npos) inp.bytes = base64_decode(iv.str.substr(comma + 1));
                    } else {
                        inp.path = iv.str;
                    }
                    images_out.push_back(std::move(inp));
                    content_str += marker + "\n";
                }
            }
        }

        const JVal *cval = m.get("content");
        if (cval && cval->type == JVal::J_STR) {
            content_str += cval->str;
        } else if (cval && cval->type == JVal::J_ARR) {
            for (const auto &part : cval->arr) {
                std::string ptype = part.get_str("type");
                if (ptype == "text") {
                    content_str += part.get_str("text");
                } else if (ptype == "image_path") {
                    std::string p = part.get_str("path");
                    if (p.empty()) p = part.get_str("image_path");
                    if (!p.empty()) {
                        ImageInput inp;
                        inp.path = p;
                        images_out.push_back(std::move(inp));
                        content_str += marker;
                    }
                } else if (ptype == "image_url") {
                    std::string url;
                    if (const JVal *iu = part.get("image_url")) {
                        if (iu->type == JVal::J_STR) url = iu->str;
                        else url = iu->get_str("url");
                    }
                    if (!url.empty()) {
                        ImageInput inp;
                        if (url.rfind("data:", 0) == 0) {
                            size_t comma = url.find(',');
                            if (comma != std::string::npos) inp.bytes = base64_decode(url.substr(comma + 1));
                        } else if (url.rfind("file://", 0) == 0) {
                            inp.path = url.substr(7);
                        } else {
                            inp.path = url;
                        }
                        images_out.push_back(std::move(inp));
                        content_str += marker;
                    }
                }
            }
        }
        out += "<|im_start|>" + role + "\n" + content_str + "<|im_end|>\n";
    }
    if (enable_thinking) {
        out += "<|im_start|>assistant\n";
    } else {
        out += "<|im_start|>assistant\n<think>\n\n</think>\n";
    }
    return out;
}

// ============================================================================
// Minimal HTTP/1.1 Server Helpers
// ============================================================================
bool send_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

void send_http_json(int fd, int status, const char *status_text, const std::string &body) {
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: application/json; charset=utf-8\r\n"
                     "Content-Length: %zu\r\n"
                     "Connection: close\r\n\r\n",
                     status, status_text, body.size());
    send_all(fd, hdr, static_cast<size_t>(n));
    send_all(fd, body.data(), body.size());
}

bool read_http_request(int fd, std::string &method, std::string &path, std::string &body) {
    std::string raw;
    char buf[8192];
    size_t hdr_end = std::string::npos;
    size_t content_len = 0;

    while (hdr_end == std::string::npos) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        raw.append(buf, static_cast<size_t>(n));
        hdr_end = raw.find("\r\n\r\n");
        if (raw.size() > 65536 && hdr_end == std::string::npos) return false;
    }

    std::string hdr = raw.substr(0, hdr_end);
    size_t line_end = hdr.find("\r\n");
    std::string req_line = (line_end == std::string::npos) ? hdr : hdr.substr(0, line_end);
    size_t sp1 = req_line.find(' ');
    size_t sp2 = (sp1 == std::string::npos) ? std::string::npos : req_line.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    method = req_line.substr(0, sp1);
    path   = req_line.substr(sp1 + 1, sp2 - sp1 - 1);
    size_t qm = path.find('?');
    if (qm != std::string::npos) path = path.substr(0, qm);

    // Case-insensitive search for Content-Length
    std::string lower_hdr = hdr;
    for (char &c : lower_hdr) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    size_t cl_pos = lower_hdr.find("content-length:");
    if (cl_pos != std::string::npos) {
        content_len = static_cast<size_t>(strtoull(hdr.c_str() + cl_pos + 15, nullptr, 10));
    }
    if (content_len > 32 * 1024 * 1024) return false; // 32 MB safety limit

    body = raw.substr(hdr_end + 4);
    while (body.size() < content_len) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        body.append(buf, static_cast<size_t>(n));
    }
    if (body.size() > content_len && content_len > 0) {
        body.resize(content_len);
    }
    return true;
}

void handle_client(int cfd, SteplessEngine &eng) {
    double tc0 = now_us();
    struct timeval tv {};
    tv.tv_sec = 180;
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    std::string method, path, body;
    if (!read_http_request(cfd, method, path, body)) {
        close(cfd);
        return;
    }
    double tc_read = (now_us() - tc0) / 1000.0;
    if (path == "/v1/chat/completions") {
        fprintf(stderr, "[steplessd] HTTP read %.1fms len=%zu\n", tc_read, body.size());
        fflush(stderr);
    }

    if (method == "GET" && path == "/health") {
        char out[512];
        uint32_t c = eng.cur_ctx.load();
        snprintf(out, sizeof(out),
                 "{\"status\":\"%s\",\"stepless\":true,\"n_ctx\":%u,\"kv_mb\":%.1f,"
                 "\"rss_mb\":%.1f,\"busy\":%s}",
                 eng.ready.load() ? "ok" : "loading",
                 c, c * 32.0 / 1024.0, read_rss_mb(),
                 eng.busy.load() ? "true" : "false");
        send_http_json(cfd, eng.ready.load() ? 200 : 503,
                       eng.ready.load() ? "OK" : "Service Unavailable", out);
        close(cfd);
        return;
    }

    if (method == "GET" && path == "/props") {
        char out[1280];
        uint32_t c = eng.cur_ctx.load();
        int64_t idle_s = (now_ms() - eng.last_activity_ms.load()) / 1000;
        bool vis_avail = (!eng.mmproj_path.empty() && access(eng.mmproj_path.c_str(), R_OK) == 0);
        snprintf(out, sizeof(out),
                 "{\"default_generation_settings\":{\"n_ctx\":%u,\"max_ctx\":%u},"
                 "\"stepless\":{\"enabled\":true,\"device\":\"%s\",\"weights_loaded\":%s,"
                 "\"vision_available\":%s,\"vision_loaded\":%s,\"vision_device\":\"%s\",\"image_max_tokens\":%d,"
                 "\"model_load_ms\":%.1f,\"cur_ctx\":%u,\"min_ctx\":%u,\"max_ctx\":%u,"
                 "\"step_tokens\":%u,\"kv_mb\":%.1f,\"rss_mb\":%.1f,"
                 "\"resizes\":%llu,\"last_resize_ms\":%.1f,\"requests\":%llu,"
                 "\"idle_releases\":%llu,\"idle_sec\":%lld,\"idle_release_sec\":%d}}",
                 c > 0 ? c : kMaxCtx, kMaxCtx,
                 eng.device_name.c_str(), eng.ready.load() ? "true" : "false",
                 vis_avail ? "true" : "false", eng.vision_loaded.load() ? "true" : "false",
                 eng.vision_device.c_str(), eng.image_max_tokens,
                 eng.model_load_ms, c, kMinCtx, kMaxCtx, kStepTokens,
                 c * 32.0 / 1024.0, read_rss_mb(),
                 static_cast<unsigned long long>(eng.total_resizes.load()),
                 eng.last_resize_us.load() / 1000.0,
                 static_cast<unsigned long long>(eng.total_requests.load()),
                 static_cast<unsigned long long>(eng.total_idle_releases.load()),
                 static_cast<long long>(idle_s), eng.idle_release_sec);
        send_http_json(cfd, 200, "OK", out);
        close(cfd);
        return;
    }

    if (path == "/v1/kv/release") {
        bool freed = eng.release_kv(false);
        char out[256];
        snprintf(out, sizeof(out), "{\"ok\":true,\"released\":%s,\"n_ctx\":0,\"kv_mb\":0.0,\"rss_mb\":%.1f}",
                 freed ? "true" : "false", read_rss_mb());
        send_http_json(cfd, 200, "OK", out);
        close(cfd);
        return;
    }

    if (method == "POST" && path == "/v1/chat/completions") {
        JVal req;
        if (!parse_json(body, req) || req.type != JVal::J_OBJ) {
            send_http_json(cfd, 400, "Bad Request", "{\"error\":\"invalid json\"}");
            close(cfd);
            return;
        }
        const JVal *msgs = req.get("messages");
        if (!msgs || msgs->type != JVal::J_ARR || msgs->arr.empty()) {
            send_http_json(cfd, 400, "Bad Request", "{\"error\":\"missing messages\"}");
            close(cfd);
            return;
        }

        float temp = static_cast<float>(req.get_num("temperature", 0.1));
        int max_tokens = static_cast<int>(req.get_num("max_tokens", 0));
        uint32_t min_ctx_hint = static_cast<uint32_t>(std::max(0.0, req.get_num("min_ctx", 0.0)));
        bool enable_thinking = req.get_bool("enable_thinking", false);

        std::string gbnf = req.get_str("grammar", "");
        bool structured = !gbnf.empty();
        if (gbnf.empty()) {
            if (const JVal *rf = req.get("response_format")) {
                gbnf = build_gbnf_from_response_format(rf);
                structured = !gbnf.empty();
            }
        }

        std::vector<ImageInput> images;
        std::string prompt = format_qwen35_chatml(msgs->arr, req.get("images"), enable_thinking, images);
        InferResult r = eng.infer_chat(prompt, images, gbnf, temp, max_tokens, min_ctx_hint, structured);
        if (!r.ok) {
            std::string err = "{\"error\":" + json_escape(r.error) + "}";
            send_http_json(cfd, 500, "Internal Server Error", err);
            close(cfd);
            return;
        }

        int pp_eval_n = std::max(0, r.prompt_tokens - r.prefix_reused);
        double pp_tps = (r.prompt_ms > 0.01 && pp_eval_n > 0) ? (pp_eval_n * 1000.0 / r.prompt_ms) : 0.0;
        double tg_tps = (r.predict_ms > 0.01 && r.completion_tokens > 0) ? (r.completion_tokens * 1000.0 / r.predict_ms) : 0.0;

        char meta[1024];
        snprintf(meta, sizeof(meta),
                 "\"usage\":{\"prompt_tokens\":%d,\"completion_tokens\":%d,\"total_tokens\":%d},"
                 "\"timings\":{\"prompt_n\":%d,\"prompt_eval_n\":%d,\"image_n\":%d,\"prefix_reused\":%d,"
                 "\"prompt_ms\":%.2f,\"prompt_per_second\":%.2f,"
                 "\"predicted_n\":%d,\"predicted_ms\":%.2f,\"predicted_per_second\":%.2f,"
                 "\"resize_ms\":%.2f,\"n_ctx\":%u,\"kv_mb\":%.1f,\"rss_mb\":%.1f,"
                 "\"mid_gen_expansions\":%d}",
                 r.prompt_tokens, r.completion_tokens, r.prompt_tokens + r.completion_tokens,
                 r.prompt_tokens, pp_eval_n, r.image_count, r.prefix_reused,
                 r.prompt_ms, pp_tps,
                 r.completion_tokens, r.predict_ms, tg_tps,
                 r.resize_ms, r.n_ctx, r.n_ctx * 32.0 / 1024.0, read_rss_mb(),
                 r.expansions_in_gen);

        std::string resp =
            "{\"id\":\"chatcmpl-stepless\",\"object\":\"chat.completion\",\"model\":\"qwen35-4b\","
            "\"choices\":[{\"index\":0,\"message\":{\"role\":\"assistant\",\"content\":" +
            json_escape(r.content) + "},\"finish_reason\":" + json_escape(r.finish_reason) + "}]," +
            meta + "}";

        send_http_json(cfd, 200, "OK", resp);
        fprintf(stderr, "[steplessd] HTTP sent total=%.1fms\n", (now_us() - tc0) / 1000.0);
        fflush(stderr);
        close(cfd);
        return;
    }

    send_http_json(cfd, 404, "Not Found", "{\"error\":\"not found\"}");
    close(cfd);
}

}  // namespace

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT,  on_signal);
    signal(SIGTERM, on_signal);

    SteplessEngine eng;
    eng.model_path  = "/data/adb/cli_anything/npu/models/qwen35-4b.gguf";
    eng.mmproj_path = "/data/adb/cli_anything/npu/models/mmproj-qwen35-4b-f16.gguf";
    eng.backend_dir = "/data/adb/cli_anything/npu/llama/lib";
    eng.device_name = "HTP0";
    std::string host = "127.0.0.1";
    int port = 8080;
    uint32_t init_ctx = 2048;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if ((a == "-m" || a == "--model") && i + 1 < argc) eng.model_path = argv[++i];
        else if (a == "--mmproj" && i + 1 < argc) eng.mmproj_path = argv[++i];
        else if (a == "--vision-dev" && i + 1 < argc) eng.vision_device = argv[++i];
        else if (a == "--image-min-tokens" && i + 1 < argc) eng.image_min_tokens = atoi(argv[++i]);
        else if (a == "--image-max-tokens" && i + 1 < argc) eng.image_max_tokens = atoi(argv[++i]);
        else if (a == "--backend-dir" && i + 1 < argc) eng.backend_dir = argv[++i];
        else if ((a == "-dev" || a == "--device") && i + 1 < argc) eng.device_name = argv[++i];
        else if ((a == "-t" || a == "--threads") && i + 1 < argc) eng.n_threads = atoi(argv[++i]);
        else if ((a == "-ngl" || a == "--n-gpu-layers") && i + 1 < argc) eng.n_gpu_layers = atoi(argv[++i]);
        else if (a == "--init-ctx" && i + 1 < argc) init_ctx = static_cast<uint32_t>(atoi(argv[++i]));
        else if (a == "--idle-sec" && i + 1 < argc) eng.idle_release_sec = atoi(argv[++i]);
        else if (a == "--host" && i + 1 < argc) host = argv[++i];
        else if (a == "--port" && i + 1 < argc) port = atoi(argv[++i]);
    }

    if (!eng.init_model(init_ctx)) {
        return 1;
    }

    int sfd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (sfd < 0) {
        perror("socket");
        return 1;
    }
    int opt = 1;
    setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, host.c_str(), &addr.sin_addr);

    if (bind(sfd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        perror("bind");
        close(sfd);
        return 1;
    }
    if (listen(sfd, 16) != 0) {
        perror("listen");
        close(sfd);
        return 1;
    }

    std::thread idle_thr(&SteplessEngine::idle_monitor_loop, &eng);
    fprintf(stderr, "[steplessd] Listening on http://%s:%d (stepless FP16 KV: 2K..128K step=512, idle_release=%ds)\n",
            host.c_str(), port, eng.idle_release_sec);
    fflush(stderr);

    while (g_running.load()) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sfd, &rfds);
        struct timeval tv {};
        tv.tv_sec = 1;
        int sr = select(sfd + 1, &rfds, nullptr, nullptr, &tv);
        if (sr <= 0) continue;

        int cfd = accept(sfd, nullptr, nullptr);
        if (cfd < 0) continue;

        // Dispatch per connection so /health and /props never block behind active inference
        std::thread([cfd, &eng]() { handle_client(cfd, eng); }).detach();
    }

    close(sfd);
    if (idle_thr.joinable()) idle_thr.join();
    fprintf(stderr, "[steplessd] Clean shutdown.\n");
    return 0;
}
