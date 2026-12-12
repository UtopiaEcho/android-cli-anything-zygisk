// mobile_agent.cpp (v2 Long-Task Edition) — 100% On-Device Offline Mobile Use Agent
// Connects Qualcomm Hexagon NPU llama-server (127.0.0.1:8080) directly to
// Android CLI-Anything Zygisk v3.2.0 Hub (@cli_anything_hub).
// Features:
//   - Persistent cross-app working memory (memo notepad)
//   - Automatic WebView body text summary when a WebView is present
//   - 64-bit FNV-1a screen-hash anti-stuck / anti-loop sentinel
//   - Free cross-app switching (launch + dynamic foreground tracking)
//   - Strict JSON schema grammar lock with unlimited max_tokens
//   - Zero external deps (-static-libstdc++, libc.so only)

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr const char *kHubSocketName = "cli_anything_hub";
constexpr const char *kNpuHost = "127.0.0.1";
constexpr int kNpuPort = 8080;

int64_t now_ms() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

uint64_t fnv1a_64(const std::string &s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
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
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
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
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) return false;
                        if (cp >= 0xD800 && cp <= 0xDBFF && i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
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
        if (s.compare(i, 4, "true") == 0) { i += 4; val.type = JVal::J_BOOL; val.b = true; return true; }
        if (s.compare(i, 5, "false") == 0) { i += 5; val.type = JVal::J_BOOL; val.b = false; return true; }
        if (s.compare(i, 4, "null") == 0) { i += 4; val.type = JVal::J_NULL; return true; }
        size_t start = i;
        if (s[i] == '-') ++i;
        while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' || s[i] == 'e' || s[i] == 'E' || s[i] == '+' || s[i] == '-')) ++i;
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
// Socket Helpers (@cli_anything_hub & HTTP 127.0.0.1:8080)
// ============================================================================
bool write_all(int fd, const char *buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

std::string hub_call_raw(const std::string &json_line) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return "{\"ok\":false,\"error\":\"socket\"}";
    struct timeval tv {};
    tv.tv_sec = 20;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    size_t nlen = strlen(kHubSocketName);
    memcpy(addr.sun_path + 1, kHubSocketName, nlen);
    socklen_t slen = static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);

    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), slen) != 0) {
        close(fd);
        return "{\"ok\":false,\"error\":\"connect hub failed\"}";
    }
    std::string req = json_line;
    if (req.empty() || req.back() != '\n') req.push_back('\n');
    if (!write_all(fd, req.data(), req.size())) {
        close(fd);
        return "{\"ok\":false,\"error\":\"write hub failed\"}";
    }
    std::string resp;
    char buf[8192];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        resp.append(buf, static_cast<size_t>(n));
        if (resp.find('\n') != std::string::npos) break;
    }
    close(fd);
    while (!resp.empty() && (resp.back() == '\n' || resp.back() == '\r')) resp.pop_back();
    return resp;
}

bool http_request(const std::string &method, const std::string &path, const std::string &body,
                  int &status_out, std::string &body_out, int timeout_sec = 90) {
    status_out = 0;
    body_out.clear();
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    struct timeval tv {};
    tv.tv_sec = timeout_sec;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kNpuPort);
    inet_pton(AF_INET, kNpuHost, &addr.sin_addr);

    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) != 0) {
        close(fd);
        return false;
    }

    std::string req = method + " " + path + " HTTP/1.1\r\n"
                      "Host: 127.0.0.1:8080\r\n"
                      "Connection: close\r\n";
    if (!body.empty()) {
        req += "Content-Type: application/json\r\n";
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    req += "\r\n" + body;

    if (!write_all(fd, req.data(), req.size())) {
        close(fd);
        return false;
    }

    std::string raw;
    char buf[8192];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        raw.append(buf, static_cast<size_t>(n));
    }
    close(fd);

    size_t hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) return false;
    std::string hdr = raw.substr(0, hdr_end);
    size_t sp1 = hdr.find(' ');
    if (sp1 != std::string::npos) status_out = atoi(hdr.c_str() + sp1 + 1);
    std::string payload = raw.substr(hdr_end + 4);

    if (hdr.find("Transfer-Encoding: chunked") != std::string::npos ||
        hdr.find("transfer-encoding: chunked") != std::string::npos) {
        std::string decoded;
        size_t pos = 0;
        while (pos < payload.size()) {
            size_t crlf = payload.find("\r\n", pos);
            if (crlf == std::string::npos) break;
            size_t chunk_len = static_cast<size_t>(strtoul(payload.substr(pos, crlf - pos).c_str(), nullptr, 16));
            pos = crlf + 2;
            if (chunk_len == 0) break;
            if (pos + chunk_len > payload.size()) chunk_len = payload.size() - pos;
            decoded.append(payload, pos, chunk_len);
            pos += chunk_len + 2;
        }
        body_out = std::move(decoded);
    } else {
        body_out = std::move(payload);
    }
    return true;
}

bool npu_healthy() {
    int st = 0;
    std::string body;
    return http_request("GET", "/health", "", st, body, 2) && st == 200 && body.find("\"ok\"") != std::string::npos;
}

int get_running_ctx() {
    int st = 0;
    std::string body;
    if (!http_request("GET", "/props", "", st, body, 2) || st != 200) return 0;
    JVal root;
    if (parse_json(body, root)) {
        if (const JVal *dgs = root.get("default_generation_settings")) {
            return static_cast<int>(dgs->get_num("n_ctx", 0));
        }
    }
    FILE *fp = fopen("/data/adb/cli_anything/npu/server.ctx", "r");
    int c = 0;
    if (fp) { if (fscanf(fp, "%d", &c) != 1) c = 0; fclose(fp); }
    return c;
}

int pick_auto_ctx(const std::string &goal, int max_steps, int explicit_ctx) {
    if (explicit_ctx > 0) return explicit_ctx;
    if (goal.size() > 2400 || max_steps > 35) return 131072;   // 128K ultra-long tier
    if (max_steps > 10 || goal.size() > 260) return 32768;     // 32K long/cross-app tier
    return 8192;                                               // 8K lightweight fast tier
}

bool is_stepless_daemon() {
    int st = 0;
    std::string body;
    if (!http_request("GET", "/props", "", st, body, 2) || st != 200) return false;
    JVal root;
    if (parse_json(body, root)) {
        if (const JVal *sl = root.get("stepless")) {
            return sl->get_bool("enabled", false);
        }
    }
    return false;
}

bool ensure_npu_started(int req_ctx = 2048) {
    if (npu_healthy()) {
        if (is_stepless_daemon()) {
            return true; // Stepless engine resizes KV in ~0.2s per request without restart!
        }
        int cur = get_running_ctx();
        if (cur >= req_ctx) {
            return true;
        }
        printf("[NPU] Auto-scaling KV cache: %d -> %d ...\n", cur, req_ctx);
        fflush(stdout);
    } else {
        printf("[NPU] Starting Stepless Hexagon NPU daemon (Qwen3.5-4B, 2K..128K FP16 KV)...\n");
        fflush(stdout);
    }
    std::string cmd = "/data/adb/modules/cli_anything_zygisk/bin/npu-start " + std::to_string(req_ctx) + " >/dev/null 2>&1";
    int rc = system(cmd.c_str());
    (void)rc;
    for (int i = 0; i < 35; ++i) {
        if (npu_healthy()) {
            printf("[NPU] Ready in %ds (127.0.0.1:8080, stepless=%s, ctx=%d)\n",
                   i + 1, is_stepless_daemon() ? "on" : "off", get_running_ctx());
            fflush(stdout);
            return true;
        }
        sleep(1);
    }
    fprintf(stderr, "[ERR] NPU server failed to become healthy within 35s\n");
    return false;
}

std::string utf8_trunc(const std::string &s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n) + "...";
}

std::string clean_inline(const std::string &s) {
    std::string out;
    out.reserve(s.size());
    bool prev_sp = false;
    for (char c : s) {
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
            if (!prev_sp) { out.push_back(' '); prev_sp = true; }
        } else {
            out.push_back(c);
            prev_sp = false;
        }
    }
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string get_fg_pkg() {
    std::string raw = hub_call_raw("{\"hub\":\"fg\"}");
    JVal root;
    if (parse_json(raw, root) && root.get_bool("ok")) {
        return root.get_str("pkg");
    }
    return "";
}

// Compress UI tree + optional WebView body snippet into compact prompt text
std::string fetch_compact_screen(const std::string &pkg, std::string &activity_out, int &node_count_out) {
    node_count_out = 0;
    activity_out.clear();

    std::string raw = hub_call_raw("{\"pkg\":" + json_escape(pkg) + ",\"cmd\":\"tree\"}");
    JVal root;
    bool use_sem = false;
    bool has_webview_node = false;
    std::vector<JVal> nodes;
    if (parse_json(raw, root) && root.get_bool("ok")) {
        activity_out = root.get_str("activity");
        const JVal *arr = root.get("nodes");
        if (arr && arr->type == JVal::J_ARR) nodes = arr->arr;
    }

    for (const auto &n : nodes) {
        std::string cls = n.get_str("cls");
        if (cls.find("WebView") != std::string::npos || cls.find("webview") != std::string::npos) {
            has_webview_node = true;
            break;
        }
    }

    auto build_lines = [&](const std::vector<JVal> &src) {
        std::vector<std::string> lines;
        for (const auto &n : src) {
            std::string ref = n.get_str("ref");
            std::string cls = n.get_str("cls");
            std::string text = clean_inline(n.get_str("text"));
            std::string desc = clean_inline(n.get_str("desc"));
            std::string hint = clean_inline(n.get_str("hint"));
            std::string id = n.get_str("id");
            bool clickable = n.get_bool("clickable");
            bool editable = n.get_bool("editable");
            int win = static_cast<int>(n.get_num("win", 0));

            if (text.empty() && desc.empty() && hint.empty() && !editable) {
                if (!clickable || id.empty()) continue;
            }
            if (ref.empty()) continue;

            std::string line = ref;
            if (win > 0) line += " [弹窗" + std::to_string(win) + "]";
            if (!cls.empty()) line += " " + cls;
            if (!text.empty()) line += " \"" + utf8_trunc(text, 72) + "\"";
            if (!desc.empty() && desc != text) line += " desc=\"" + utf8_trunc(desc, 72) + "\"";
            if (!hint.empty() && hint != text) line += " hint=\"" + utf8_trunc(hint, 40) + "\"";
            if (!id.empty()) line += " id=" + id;
            if (editable) line += " [可输入]";
            else if (clickable) line += " [可点]";
            lines.push_back(std::move(line));
            if (lines.size() >= 52) break;
        }
        return lines;
    };

    std::vector<std::string> lines = build_lines(nodes);
    if (lines.size() < 3) {
        std::string sraw = hub_call_raw("{\"pkg\":" + json_escape(pkg) + ",\"cmd\":\"semantics\"}");
        JVal sroot;
        if (parse_json(sraw, sroot) && sroot.get_bool("ok")) {
            const JVal *sarr = sroot.get("nodes");
            if (sarr && sarr->type == JVal::J_ARR && !sarr->arr.empty()) {
                std::vector<std::string> slines = build_lines(sarr->arr);
                if (slines.size() > lines.size()) {
                    lines = std::move(slines);
                    use_sem = true;
                }
            }
        }
    }

    // Auto-extract WebView text snippet when on a WebView detail page (e.g. email body)
    std::string web_snippet;
    if (has_webview_node || activity_out.find("Conversation") != std::string::npos ||
        activity_out.find("WebView") != std::string::npos) {
        std::string wraw = hub_call_raw(
            "{\"pkg\":" + json_escape(pkg) +
            ",\"cmd\":\"web-eval\",\"js\":\"document.body ? document.body.innerText.slice(0,450) : ''\"}");
        JVal wroot;
        if (parse_json(wraw, wroot) && wroot.get_bool("ok")) {
            std::string wr = clean_inline(wroot.get_str("result"));
            if (wr.size() >= 6) {
                web_snippet = utf8_trunc(wr, 360);
            }
        }
    }

    node_count_out = static_cast<int>(lines.size());
    std::string out = "当前App: " + pkg;
    if (!activity_out.empty()) out += " | 页面: " + activity_out;
    if (use_sem) out += " (语义树)";
    out += "\n";
    if (!web_snippet.empty()) {
        out += "[网页正文摘要]: " + web_snippet + "\n";
    }
    if (lines.empty()) {
        out += "(未检测到控件，请使用 launch 切换目标App或 wait 等待加载)\n";
    } else {
        for (const auto &l : lines) {
            out += l;
            out.push_back('\n');
        }
    }
    return out;
}

int cmd_status() {
    bool up = npu_healthy();
    printf("Hexagon NPU Server (127.0.0.1:8080): %s", up ? "RUNNING (HTP0)" : "STOPPED");
    if (up) {
        int st = 0;
        std::string pbody;
        if (http_request("GET", "/props", "", st, pbody, 2) && st == 200) {
            JVal pr;
            if (parse_json(pbody, pr)) {
                if (const JVal *sl = pr.get("stepless"); sl && sl->get_bool("enabled")) {
                    printf(" | STEPLESS ctx=%d (%.0fMB KV) | RSS=%.1fMB | resizes=%d (last=%.0fms) | idle_rel=%d",
                           static_cast<int>(sl->get_num("cur_ctx", 0)),
                           sl->get_num("kv_mb", 0),
                           sl->get_num("rss_mb", 0),
                           static_cast<int>(sl->get_num("resizes", 0)),
                           sl->get_num("last_resize_ms", 0),
                           static_cast<int>(sl->get_num("idle_releases", 0)));
                } else {
                    printf(" | ctx=%d", get_running_ctx());
                }
            }
        }
    }
    printf("\n");
    if (up) {
        FILE *fp = fopen("/data/adb/cli_anything/npu/server.pid", "r");
        if (fp) {
            int pid = 0;
            if (fscanf(fp, "%d", &pid) == 1 && pid > 0) {
                char spath[64];
                snprintf(spath, sizeof(spath), "/proc/%d/status", pid);
                FILE *sf = fopen(spath, "r");
                if (sf) {
                    char line[256];
                    while (fgets(line, sizeof(line), sf)) {
                        if (strncmp(line, "VmRSS:", 6) == 0 || strncmp(line, "VmHWM:", 6) == 0) {
                            printf("  %s", line);
                        }
                    }
                    fclose(sf);
                }
            }
            fclose(fp);
        }
    }
    printf("Zygisk Hub (@cli_anything_hub): %s\n", hub_call_raw("{\"hub\":\"ping\"}").c_str());
    printf("Foreground App: %s\n", hub_call_raw("{\"hub\":\"fg\"}").c_str());
    printf("Active Sockets: %s\n", hub_call_raw("{\"hub\":\"sockets\"}").c_str());
    return 0;
}

int cmd_run(const std::string &goal, const std::string &initial_pkg, int max_steps, int explicit_ctx) {
    int target_ctx = pick_auto_ctx(goal, max_steps, explicit_ctx);
    if (!ensure_npu_started(target_ctx)) return 1;

    int64_t t_total0 = now_ms();
    std::string active_pkg = initial_pkg;
    if (!active_pkg.empty()) {
        std::string cur = get_fg_pkg();
        if (cur != active_pkg) {
            hub_call_raw("{\"hub\":\"launch\",\"target\":" + json_escape(active_pkg) + "}");
            usleep(1400000);
        }
    }

    const std::string sys_prompt =
        "你是运行在手机本地Hexagon NPU上的跨App长任务Android自动化Agent（v2）。\n"
        "每次根据总目标、你的持久记事本(memo)、已完成步骤、以及当前屏幕控件树/网页正文，决定下一步唯一操作，严格输出JSON：\n"
        "- action=\"click\": 点击控件，ref填控件编号(如\"@v6\")，text留空\n"
        "- action=\"type\": 在输入框输入文字，ref填输入框编号(或留空)，text填内容\n"
        "- action=\"key_enter\": 按回车/搜索键提交输入，ref和text留空\n"
        "- action=\"launch\": 切换到另一个App，text填包名（网易邮箱大师=com.netease.mail，哔哩哔哩=tv.danmaku.bili，QQ=com.tencent.mobileqq，设置=com.android.settings），ref留空\n"
        "- action=\"back\": 返回上一页，ref和text留空\n"
        "- action=\"scroll_down\" / \"scroll_up\": 上下滚动，ref和text留空\n"
        "- action=\"wait\": 等待页面加载1秒，ref和text留空\n"
        "- action=\"done\": 全部子目标彻底达成后才返回done，ref和text留空\n"
        "- memo: 持久记事本！当你看到后续步骤需要记住的关键信息（如邮件主题/额度、视频UP主/标题）时，把它们简洁记进memo（无新信息时留空字符串\"\"）\n"
        "- reason: 极简中文说明（不超过12字）\n"
        "铁律：\n"
        "1. 多阶段任务必须按顺序完成所有阶段后才能done；完成一个App信息提取并记入memo后，立刻用launch切往下一个App！\n"
        "2. 不要重复点同一无效控件；发QQ消息前务必核对顶栏群名再点发送按钮。";

    const std::string schema_json =
        "{\"type\":\"json_schema\",\"json_schema\":{\"name\":\"mobile_action_v2\",\"strict\":true,\"schema\":{"
        "\"type\":\"object\","
        "\"properties\":{"
        "\"action\":{\"type\":\"string\",\"enum\":[\"click\",\"type\",\"key_enter\",\"launch\",\"back\",\"scroll_down\",\"scroll_up\",\"wait\",\"done\"]},"
        "\"ref\":{\"type\":\"string\"},"
        "\"text\":{\"type\":\"string\"},"
        "\"memo\":{\"type\":\"string\"},"
        "\"reason\":{\"type\":\"string\"}"
        "},"
        "\"required\":[\"action\",\"ref\",\"text\",\"memo\",\"reason\"],"
        "\"additionalProperties\":false"
        "}}}";

    std::vector<std::string> history;
    std::vector<std::string> memo_notes;
    uint64_t last_hash = 0;
    int stuck_streak = 0;

    printf("=== Mobile-Agent v2 (Long-Task Hexagon NPU + Zygisk CLI) ===\n");
    printf("Goal: %s\nMaxSteps: %d\n", goal.c_str(), max_steps);
    fflush(stdout);

    for (int step = 1; step <= max_steps; ++step) {
        std::string fg = get_fg_pkg();
        if (!fg.empty() && fg != "com.miui.home" && fg != "com.android.systemui") {
            active_pkg = fg;
        }
        std::string pkg = active_pkg.empty() ? fg : active_pkg;

        int64_t t_tree0 = now_ms();
        std::string act;
        int ncount = 0;
        std::string screen = fetch_compact_screen(pkg, act, ncount);
        int64_t tree_ms = now_ms() - t_tree0;

        uint64_t h = fnv1a_64(screen);
        if (step > 1 && h == last_hash) {
            ++stuck_streak;
        } else {
            stuck_streak = 0;
        }
        last_hash = h;

        std::string user_msg = "总目标：" + goal + "\n";
        user_msg += "当前进度：第" + std::to_string(step) + "/" + std::to_string(max_steps) + "步\n";
        if (!memo_notes.empty()) {
            user_msg += "持久记事本(memo)：\n";
            for (const auto &m : memo_notes) user_msg += "* " + m + "\n";
        }
        if (!history.empty()) {
            user_msg += "最近步骤：\n";
            for (const auto &hi : history) user_msg += "- " + hi + "\n";
        }
        if (stuck_streak >= 2) {
            user_msg += "⚠️警告：屏幕已连续" + std::to_string(stuck_streak) +
                        "步无变化！严禁再重复相同操作，请换控件、用key_enter、back、scroll_down或launch切App！\n";
        }
        user_msg += "当前屏幕（共" + std::to_string(ncount) + "项）：\n" + screen;

        std::string req_body =
            "{\"model\":\"qwen35-4b\",\"temperature\":0.1,"
            "\"response_format\":" + schema_json + ","
            "\"messages\":["
            "{\"role\":\"system\",\"content\":" + json_escape(sys_prompt) + "},"
            "{\"role\":\"user\",\"content\":" + json_escape(user_msg) + "}"
            "]}";

        int64_t t_llm0 = now_ms();
        int http_st = 0;
        std::string http_body;
        if (!http_request("POST", "/v1/chat/completions", req_body, http_st, http_body, 90) || http_st != 200) {
            fprintf(stderr, "[Step %d] NPU HTTP error status=%d body=%s\n", step, http_st, http_body.substr(0, 200).c_str());
            return 2;
        }
        int64_t llm_ms = now_ms() - t_llm0;

        JVal resp;
        if (!parse_json(http_body, resp)) {
            fprintf(stderr, "[Step %d] Failed to parse NPU JSON\n", step);
            return 2;
        }
        double pp_tps = 0.0, tg_tps = 0.0, resize_ms = 0.0;
        int used_ctx = 0;
        if (const JVal *tim = resp.get("timings")) {
            pp_tps = tim->get_num("prompt_per_second");
            tg_tps = tim->get_num("predicted_per_second");
            resize_ms = tim->get_num("resize_ms");
            used_ctx = static_cast<int>(tim->get_num("n_ctx", 0));
        }
        std::string content;
        if (const JVal *choices = resp.get("choices"); choices && choices->type == JVal::J_ARR && !choices->arr.empty()) {
            if (const JVal *msg = choices->arr[0].get("message")) {
                content = msg->get_str("content");
            }
        }

        JVal act_json;
        if (!parse_json(content, act_json)) {
            fprintf(stderr, "[Step %d] Model emitted non-JSON (retrying once): %s\n", step, utf8_trunc(content, 120).c_str());
            usleep(300000);
            continue;
        }

        std::string action = act_json.get_str("action");
        std::string ref = act_json.get_str("ref");
        std::string text = act_json.get_str("text");
        std::string memo = clean_inline(act_json.get_str("memo"));
        std::string reason = clean_inline(act_json.get_str("reason"));

        if (!memo.empty()) {
            // Avoid exact duplicate memo lines
            if (std::find(memo_notes.begin(), memo_notes.end(), memo) == memo_notes.end()) {
                memo_notes.push_back(utf8_trunc(memo, 180));
                if (memo_notes.size() > 8) memo_notes.erase(memo_notes.begin());
            }
        }

        char ctx_tag[64] = "";
        if (used_ctx > 0) {
            if (resize_ms > 0.5) snprintf(ctx_tag, sizeof(ctx_tag), " ctx=%d(%.0fms)", used_ctx, resize_ms);
            else snprintf(ctx_tag, sizeof(ctx_tag), " ctx=%d", used_ctx);
        }
        printf("[Step %2d/%d] pkg=%s | tree=%lldms(%d) | NPU=%lldms(pp=%.1f tg=%.1f%s) | %s ref=%s text=\"%s\" | %s%s\n",
               step, max_steps, pkg.c_str(), (long long)tree_ms, ncount, (long long)llm_ms, pp_tps, tg_tps, ctx_tag,
               action.c_str(), ref.c_str(), utf8_trunc(text, 60).c_str(), reason.c_str(),
               memo.empty() ? "" : (" | MEMO+=" + utf8_trunc(memo, 80)).c_str());
        fflush(stdout);

        if (action == "done") {
            printf("=== DONE in %d steps, total %.2fs ===\n", step, (now_ms() - t_total0) / 1000.0);
            if (!memo_notes.empty()) {
                printf("=== FINAL MEMO ===\n");
                for (const auto &m : memo_notes) printf("  * %s\n", m.c_str());
            }
            return 0;
        }

        int64_t t_exec0 = now_ms();
        std::string exec_resp;
        if (action == "click") {
            if (!ref.empty() && ref[0] == '@') {
                exec_resp = hub_call_raw("{\"pkg\":" + json_escape(pkg) + ",\"cmd\":\"click\",\"ref\":" + json_escape(ref) + "}");
            } else {
                exec_resp = hub_call_raw("{\"pkg\":" + json_escape(pkg) + ",\"cmd\":\"click\",\"hint\":" + json_escape(text.empty() ? ref : text) + "}");
            }
        } else if (action == "type") {
            std::string req = "{\"pkg\":" + json_escape(pkg) + ",\"cmd\":\"type\",\"value\":" + json_escape(text);
            if (!ref.empty() && ref[0] == '@') req += ",\"ref\":" + json_escape(ref);
            req += "}";
            exec_resp = hub_call_raw(req);
        } else if (action == "key_enter") {
            exec_resp = hub_call_raw("{\"hub\":\"key\",\"code\":66}");
        } else if (action == "back") {
            exec_resp = hub_call_raw("{\"pkg\":" + json_escape(pkg) + ",\"cmd\":\"back\"}");
        } else if (action == "launch") {
            if (!text.empty()) {
                exec_resp = hub_call_raw("{\"hub\":\"launch\",\"target\":" + json_escape(text) + "}");
                size_t slash = text.find('/');
                active_pkg = (slash == std::string::npos) ? text : text.substr(0, slash);
                usleep(1400000);
            }
        } else if (action == "scroll_down" || action == "scroll_up") {
            std::string dir = (action == "scroll_down") ? "down" : "up";
            exec_resp = hub_call_raw("{\"pkg\":" + json_escape(pkg) + ",\"cmd\":\"scroll\",\"dir\":" + json_escape(dir) + "}");
        } else if (action == "wait") {
            usleep(1200000);
            exec_resp = "{\"ok\":true}";
        }
        int64_t exec_ms = now_ms() - t_exec0;

        JVal er;
        bool ok = parse_json(exec_resp, er) && er.get_bool("ok");
        printf("            -> CLI %lldms ok=%s\n", (long long)exec_ms, ok ? "true" : "false");
        fflush(stdout);

        history.push_back("S" + std::to_string(step) + "(" + pkg + ") " + action + " " + ref +
                          (text.empty() ? "" : (" \"" + utf8_trunc(text, 30) + "\"")) +
                          " [" + (ok ? "ok" : "fail") + " " + reason + "]");
        if (history.size() > 6) history.erase(history.begin());

        usleep(650000);
    }

    printf("=== REACHED MAX STEPS (%d), total %.2fs ===\n", max_steps, (now_ms() - t_total0) / 1000.0);
    if (!memo_notes.empty()) {
        printf("=== FINAL MEMO ===\n");
        for (const auto &m : memo_notes) printf("  * %s\n", m.c_str());
    }
    return 0;
}

void usage() {
    fprintf(stderr,
            "On-Device Offline Mobile-Agent v2 (Dynamic KV Cache + Qwen3.5-4B Hexagon NPU + Zygisk CLI)\n"
            "Usage:\n"
            "  mobile-agent start [ctx] | stop | status\n"
            "  mobile-agent run \"<goal>\" [--pkg <initial_pkg>] [--max-steps 30] [--ctx <8192|32768|131072|262144>]\n"
            "  mobile-agent run -f <utf8_goal_file> [--pkg <initial_pkg>] [--max-steps 30] [--ctx <N>]\n");
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 1;
    }
    std::string sub = argv[1];
    if (sub == "start") {
        int req_ctx = (argc >= 3) ? atoi(argv[2]) : 2048;
        if (req_ctx < 2048) req_ctx = 2048;
        return ensure_npu_started(req_ctx) ? 0 : 1;
    }
    if (sub == "stop") return system("/data/adb/modules/cli_anything_zygisk/bin/npu-stop") == 0 ? 0 : 1;
    if (sub == "release") {
        int st = 0;
        std::string b;
        if (http_request("POST", "/v1/kv/release", "", st, b, 5) && st == 200) {
            printf("KV cache released: %s\n", b.c_str());
            return 0;
        }
        fprintf(stderr, "Failed to release KV (status=%d)\n", st);
        return 1;
    }
    if (sub == "status") return cmd_status();
    if (sub == "run") {
        std::string goal;
        std::string pkg;
        int max_steps = 30;
        int explicit_ctx = 0;
        for (int i = 2; i < argc; ++i) {
            std::string a = argv[i];
            if (a == "--pkg" && i + 1 < argc) {
                pkg = argv[++i];
            } else if (a == "--max-steps" && i + 1 < argc) {
                max_steps = std::max(1, std::min(50, atoi(argv[++i])));
            } else if (a == "--ctx" && i + 1 < argc) {
                explicit_ctx = std::max(4096, std::min(262144, atoi(argv[++i])));
            } else if (a == "-f" && i + 1 < argc) {
                FILE *fp = fopen(argv[++i], "rb");
                if (!fp) { fprintf(stderr, "Cannot open goal file\n"); return 1; }
                char buf[8192];
                size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
                fclose(fp);
                buf[n] = '\0';
                goal = buf;
                while (!goal.empty() && (goal.back() == '\n' || goal.back() == '\r')) goal.pop_back();
            } else if (goal.empty()) {
                goal = a;
            }
        }
        if (goal.empty()) { usage(); return 1; }
        return cmd_run(goal, pkg, max_steps, explicit_ctx);
    }
    usage();
    return 1;
}
