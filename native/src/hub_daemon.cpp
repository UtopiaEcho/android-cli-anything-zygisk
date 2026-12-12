#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

constexpr const char *kHubSocketName = "cli_anything_hub";
constexpr const char *kScopePath = "/data/adb/cli_anything/scope.txt";
constexpr const char *kVersion = "3.5.1";
constexpr size_t kMaxReqBytes = 256 * 1024;
constexpr size_t kMaxRespBytes = 2 * 1024 * 1024;

struct StrBuf {
    char *data = nullptr;
    size_t len = 0;
    size_t cap = 0;

    void init(size_t initial = 512) {
        cap = initial;
        len = 0;
        data = static_cast<char *>(malloc(cap));
        if (data) data[0] = '\0';
    }
    void free_buf() {
        if (data) free(data);
        data = nullptr;
        len = cap = 0;
    }
    bool append(const char *s, size_t n) {
        if (!data) init(n + 256);
        if (!data) return false;
        if (len + n + 1 > cap) {
            size_t nc = cap ? cap * 2 : 512;
            while (nc < len + n + 1) nc *= 2;
            char *nd = static_cast<char *>(realloc(data, nc));
            if (!nd) return false;
            data = nd;
            cap = nc;
        }
        memcpy(data + len, s, n);
        len += n;
        data[len] = '\0';
        return true;
    }
    bool append_str(const char *s) { return append(s, strlen(s)); }
    bool append_ch(char c) { return append(&c, 1); }
};

struct FreezeGuard {
    pid_t pid = -1;
    bool thawed_any = false;
    const char *mode = "none";
    char v2_paths[2][384]{};
    int v2_count = 0;
    char v1_path[384]{};
    bool v1_thawed = false;
    bool sigstop_thawed = false;
};

bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool read_file_small(const char *path, char *out, size_t cap) {
    out[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n < 0) return false;
    out[n] = '\0';
    return true;
}

bool write_file_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t len = strlen(val);
    ssize_t n = write(fd, val, len);
    close(fd);
    return n == static_cast<ssize_t>(len);
}

ssize_t read_line_alloc(int fd, char **out_buf, size_t max_bytes) {
    size_t cap = 4096;
    size_t len = 0;
    char *buf = static_cast<char *>(malloc(cap));
    if (!buf) return -1;

    char tmp[4096];
    while (len < max_bytes) {
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            return -1;
        }
        if (n == 0) break;
        if (len + static_cast<size_t>(n) + 1 > cap) {
            while (len + static_cast<size_t>(n) + 1 > cap) cap *= 2;
            if (cap > max_bytes + 1) cap = max_bytes + 1;
            char *nb = static_cast<char *>(realloc(buf, cap));
            if (!nb) {
                free(buf);
                return -1;
            }
            buf = nb;
        }
        size_t take = static_cast<size_t>(n);
        if (len + take > max_bytes) take = max_bytes - len;
        memcpy(buf + len, tmp, take);
        len += take;
        if (memchr(tmp, '\n', take) != nullptr) break;
    }
    buf[len] = '\0';
    *out_buf = buf;
    return static_cast<ssize_t>(len);
}

// Find top-level JSON key value pointer (skips nested {...} and [...] so batch steps don't collide).
const char *json_find_top_key(const char *json, const char *key) {
    const char *p = json;
    while (*p && isspace(static_cast<unsigned char>(*p))) ++p;
    if (*p != '{') return nullptr;
    ++p;
    int depth = 1;
    size_t klen = strlen(key);
    while (*p && depth > 0) {
        while (*p && (isspace(static_cast<unsigned char>(*p)) || *p == ',')) ++p;
        if (*p == '}') return nullptr;
        if (*p == '"') {
            const char *ks = ++p;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) ++p;
                ++p;
            }
            size_t cur_len = static_cast<size_t>(p - ks);
            if (*p == '"') ++p;
            while (*p && isspace(static_cast<unsigned char>(*p))) ++p;
            if (*p == ':') {
                ++p;
                while (*p && isspace(static_cast<unsigned char>(*p))) ++p;
                if (depth == 1 && cur_len == klen && memcmp(ks, key, klen) == 0) {
                    return p;
                }
            }
            // Skip value
            if (*p == '"') {
                ++p;
                while (*p && *p != '"') {
                    if (*p == '\\' && p[1]) ++p;
                    ++p;
                }
                if (*p == '"') ++p;
            } else if (*p == '{' || *p == '[') {
                int d = 1;
                ++p;
                bool in_str = false;
                while (*p && d > 0) {
                    if (in_str) {
                        if (*p == '\\' && p[1]) ++p;
                        else if (*p == '"') in_str = false;
                    } else {
                        if (*p == '"') in_str = true;
                        else if (*p == '{' || *p == '[') ++d;
                        else if (*p == '}' || *p == ']') --d;
                    }
                    ++p;
                }
            } else {
                while (*p && *p != ',' && *p != '}') ++p;
            }
        } else {
            ++p;
        }
    }
    return nullptr;
}

bool json_get_string(const char *json, const char *key, char *out, size_t out_cap) {
    out[0] = '\0';
    const char *p = json_find_top_key(json, key);
    if (!p || *p != '"') return false;
    ++p;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_cap) {
        if (*p == '\\' && p[1]) ++p;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i > 0;
}

bool json_get_int(const char *json, const char *key, int *out_val) {
    const char *p = json_find_top_key(json, key);
    if (!p) return false;
    if (*p != '-' && !isdigit(static_cast<unsigned char>(*p))) return false;
    *out_val = atoi(p);
    return true;
}

bool json_get_bool(const char *json, const char *key, bool def_val) {
    const char *p = json_find_top_key(json, key);
    if (!p) return def_val;
    if (strncmp(p, "true", 4) == 0) return true;
    if (strncmp(p, "false", 5) == 0) return false;
    return def_val;
}

bool is_safe_token(const char *s) {
    if (!s || !*s) return false;
    for (const char *p = s; *p; ++p) {
        unsigned char c = static_cast<unsigned char>(*p);
        if (!(isalnum(c) || c == '.' || c == '_' || c == '-' || c == '/' || c == ':' || c == '$')) {
            return false;
        }
    }
    return true;
}

pid_t find_pid_by_pkg(const char *pkg) {
    DIR *dir = opendir("/proc");
    if (!dir) return -1;
    pid_t found = -1;
    size_t target_len = strlen(pkg);
    struct dirent *ent;
    while ((ent = readdir(dir)) != nullptr) {
        if (!isdigit(static_cast<unsigned char>(ent->d_name[0]))) continue;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%s/cmdline", ent->d_name);
        char cmd[300];
        if (!read_file_small(path, cmd, sizeof(cmd))) continue;
        if (strlen(cmd) == target_len && memcmp(cmd, pkg, target_len) == 0) {
            found = static_cast<pid_t>(atoi(ent->d_name));
            break;
        }
    }
    closedir(dir);
    return found;
}

bool detect_foreground_pkg(char *out, size_t cap) {
    out[0] = '\0';
    FILE *fp = popen("dumpsys window 2>/dev/null | grep -E 'mCurrentFocus|mFocusedApp'", "r");
    if (!fp) return false;
    char line[512];
    bool ok = false;
    while (fgets(line, sizeof(line), fp)) {
        const char *u = strstr(line, " u0 ");
        if (!u) u = strstr(line, " u");
        if (!u) continue;
        const char *p = strchr(u + 2, ' ');
        if (!p) continue;
        ++p;
        const char *slash = strchr(p, '/');
        if (!slash) continue;
        size_t len = static_cast<size_t>(slash - p);
        if (len > 2 && len < cap && strchr(p, '.') != nullptr && strchr(p, '.') < slash) {
            memcpy(out, p, len);
            out[len] = '\0';
            if (strcmp(out, "NotificationShade") != 0 && strcmp(out, "com.android.systemui") != 0) {
                ok = true;
                break;
            }
        }
    }
    pclose(fp);
    return ok;
}

void try_thaw_v2_path(FreezeGuard *g, const char *cg_dir) {
    if (g->v2_count >= 2) return;
    char freeze_path[384];
    snprintf(freeze_path, sizeof(freeze_path), "%s/cgroup.freeze", cg_dir);
    char val[32];
    if (!read_file_small(freeze_path, val, sizeof(val))) return;
    if (val[0] == '1') {
        if (write_file_str(freeze_path, "0")) {
            snprintf(g->v2_paths[g->v2_count], sizeof(g->v2_paths[0]), "%s", freeze_path);
            g->v2_count++;
            g->thawed_any = true;
            g->mode = "cgroupv2";
        }
    }
}

void thaw_process(pid_t pid, FreezeGuard *g) {
    g->pid = pid;
    if (pid <= 1) return;

    char cg_path[64];
    snprintf(cg_path, sizeof(cg_path), "/proc/%d/cgroup", static_cast<int>(pid));
    char cg_buf[2048];
    if (read_file_small(cg_path, cg_buf, sizeof(cg_buf))) {
        char *line = cg_buf;
        while (line && *line) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = '\0';

            if (strncmp(line, "0::", 3) == 0) {
                const char *rel = line + 3;
                char dir_full[360];
                snprintf(dir_full, sizeof(dir_full), "/sys/fs/cgroup%s", rel);
                try_thaw_v2_path(g, dir_full);
                char *slash = strrchr(dir_full, '/');
                if (slash && slash > dir_full + 14) {
                    *slash = '\0';
                    try_thaw_v2_path(g, dir_full);
                }
                if (g->v2_count > 0) {
                    char ev_path[384];
                    snprintf(ev_path, sizeof(ev_path), "/sys/fs/cgroup%s/cgroup.events", rel);
                    for (int i = 0; i < 40; ++i) {
                        char ev[256];
                        if (!read_file_small(ev_path, ev, sizeof(ev))) break;
                        if (strstr(ev, "frozen 0") != nullptr) break;
                        usleep(1000);
                    }
                }
            } else {
                const char *fz = strstr(line, "freezer:");
                if (fz) {
                    const char *rel = fz + 8;
                    char state_path[384];
                    snprintf(state_path, sizeof(state_path), "/sys/fs/cgroup/freezer%s/freezer.state", rel);
                    char st[64];
                    if (read_file_small(state_path, st, sizeof(st)) &&
                        (strncmp(st, "FROZEN", 6) == 0 || strncmp(st, "FREEZING", 8) == 0)) {
                        if (write_file_str(state_path, "THAWED")) {
                            snprintf(g->v1_path, sizeof(g->v1_path), "%s", state_path);
                            g->v1_thawed = true;
                            g->thawed_any = true;
                            g->mode = "cgroupv1";
                            usleep(1000);
                        }
                    }
                }
            }
            line = nl ? (nl + 1) : nullptr;
        }
    }

    char st_path[64];
    snprintf(st_path, sizeof(st_path), "/proc/%d/status", static_cast<int>(pid));
    char st_buf[1024];
    if (read_file_small(st_path, st_buf, sizeof(st_buf))) {
        const char *sp = strstr(st_buf, "\nState:\tT");
        if (!sp && strncmp(st_buf, "State:\tT", 8) == 0) sp = st_buf;
        if (sp && kill(pid, SIGCONT) == 0) {
            g->sigstop_thawed = true;
            g->thawed_any = true;
            if (strcmp(g->mode, "none") == 0) g->mode = "sigstop";
            usleep(1000);
        }
    }
}

void refreeze_process(const FreezeGuard *g) {
    if (!g->thawed_any) return;
    if (g->sigstop_thawed && g->pid > 1) kill(g->pid, SIGSTOP);
    if (g->v1_thawed && g->v1_path[0]) write_file_str(g->v1_path, "FROZEN");
    for (int i = g->v2_count - 1; i >= 0; --i) write_file_str(g->v2_paths[i], "1");
}

int connect_abstract(const char *name, int timeout_sec) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct timeval tv {};
    tv.tv_sec = timeout_sec;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    size_t nlen = strlen(name);
    if (nlen >= sizeof(addr.sun_path) - 1) {
        close(fd);
        return -1;
    }
    memcpy(addr.sun_path + 1, name, nlen);
    socklen_t slen = static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);
    if (connect(fd, reinterpret_cast<struct sockaddr *>(&addr), slen) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

void format_error(StrBuf *out, const char *msg) {
    out->append_str("{\"ok\":false,\"_hub\":true,\"error\":\"");
    for (const char *p = msg; *p; ++p) {
        if (*p == '"' || *p == '\\') out->append_ch('\\');
        out->append_ch(*p);
    }
    out->append_str("\"}");
}

void forward_to_app(const char *pkg, const char *req, size_t rlen, StrBuf *out) {
    pid_t pid = find_pid_by_pkg(pkg);
    FreezeGuard guard {};
    if (pid > 1) thaw_process(pid, &guard);

    char target_sock[300];
    snprintf(target_sock, sizeof(target_sock), "cli_anything.%s", pkg);
    int app_fd = connect_abstract(target_sock, 8);
    if (app_fd < 0) {
        refreeze_process(&guard);
        char err[360];
        snprintf(err, sizeof(err), "Cannot connect to @%s (pid=%d, ensure pkg is in scope.txt & restarted)",
                 target_sock, static_cast<int>(pid));
        format_error(out, err);
        return;
    }

    bool sent = write_all(app_fd, req, rlen);
    if (sent && rlen > 0 && req[rlen - 1] != '\n') sent = write_all(app_fd, "\n", 1);

    char *resp = nullptr;
    ssize_t resp_len = sent ? read_line_alloc(app_fd, &resp, kMaxRespBytes) : -1;
    close(app_fd);
    refreeze_process(&guard);

    if (resp_len <= 0 || !resp) {
        if (resp) free(resp);
        format_error(out, "Target app closed connection or timed out");
        return;
    }

    while (resp_len > 0 && (resp[resp_len - 1] == '\n' || resp[resp_len - 1] == '\r' || resp[resp_len - 1] == ' ')) {
        resp[--resp_len] = '\0';
    }
    if (resp_len > 2 && resp[resp_len - 1] == '}') {
        char suffix[128];
        snprintf(suffix, sizeof(suffix), ",\"_hub\":true,\"_thawed\":%s,\"_thawMode\":\"%s\"}",
                 guard.thawed_any ? "true" : "false", guard.mode);
        out->append(resp, static_cast<size_t>(resp_len - 1));
        out->append_str(suffix);
    } else {
        out->append(resp, static_cast<size_t>(resp_len));
    }
    free(resp);
}

void handle_hub_sockets(StrBuf *out) {
    FILE *fp = fopen("/proc/net/unix", "r");
    if (!fp) {
        format_error(out, "Cannot read /proc/net/unix");
        return;
    }
    out->append_str("{\"ok\":true,\"_hub\":true,\"sockets\":[");
    char seen[64][128];
    int seen_cnt = 0;
    char line[512];
    while (fgets(line, sizeof(line), fp) && seen_cnt < 64) {
        char *at = strstr(line, "@cli_anything.");
        if (!at) continue;
        char *end = at;
        while (*end && !isspace(static_cast<unsigned char>(*end))) ++end;
        *end = '\0';
        bool dup = false;
        for (int i = 0; i < seen_cnt; ++i) {
            if (strcmp(seen[i], at) == 0) { dup = true; break; }
        }
        if (dup) continue;
        snprintf(seen[seen_cnt], sizeof(seen[0]), "%s", at);
        if (seen_cnt > 0) out->append_ch(',');
        out->append_ch('"');
        out->append_str(at);
        out->append_ch('"');
        seen_cnt++;
    }
    fclose(fp);
    out->append_str("]}");
}

void handle_hub_scope(const char *req, StrBuf *out) {
    char action[32];
    if (!json_get_string(req, "action", action, sizeof(action))) {
        snprintf(action, sizeof(action), "list");
    }
    char target[256];
    json_get_string(req, "pkg", target, sizeof(target));

    char buf[32768];
    buf[0] = '\0';
    read_file_small(kScopePath, buf, sizeof(buf));

    if (strcmp(action, "list") == 0) {
        out->append_str("{\"ok\":true,\"_hub\":true,\"scopePath\":\"/data/adb/cli_anything/scope.txt\",\"packages\":[");
        int cnt = 0;
        char *p = buf;
        while (*p) {
            char *nl = strchr(p, '\n');
            if (nl) *nl = '\0';
            while (*p == ' ' || *p == '\t' || *p == '\r') ++p;
            char *e = p + strlen(p);
            while (e > p && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = '\0';
            if (*p && *p != '#') {
                if (cnt++ > 0) out->append_ch(',');
                out->append_ch('"');
                out->append_str(p);
                out->append_ch('"');
            }
            if (!nl) break;
            p = nl + 1;
        }
        out->append_str("]}");
        return;
    }

    if (!is_safe_token(target)) {
        format_error(out, "Invalid or missing pkg for scope add/remove");
        return;
    }

    StrBuf next;
    next.init(4096);
    bool exists = false;
    char *p = buf;
    while (*p) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = '\0';
        char raw_line[300];
        snprintf(raw_line, sizeof(raw_line), "%s", p);
        // Trim copy for matching
        char *t = raw_line;
        while (*t == ' ' || *t == '\t' || *t == '\r') ++t;
        char *e = t + strlen(t);
        while (e > t && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) *--e = '\0';

        bool is_match = (*t && *t != '#' && strcmp(t, target) == 0);
        if (is_match) exists = true;
        if (!(strcmp(action, "remove") == 0 && is_match)) {
            if (*p || nl) {
                next.append_str(p);
                next.append_ch('\n');
            }
        }
        if (!nl) break;
        p = nl + 1;
    }
    if (strcmp(action, "add") == 0 && !exists) {
        next.append_str(target);
        next.append_ch('\n');
    }

    mkdir("/data/adb/cli_anything", 0755);
    int fd = open(kScopePath, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        next.free_buf();
        format_error(out, "Failed to open scope.txt for write");
        return;
    }
    write_all(fd, next.data, next.len);
    close(fd);
    next.free_buf();

    char resp[384];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"_hub\":true,\"action\":\"%s\",\"pkg\":\"%s\"}", action, target);
    out->append_str(resp);
}

void handle_hub_wait_node(const char *req, StrBuf *out) {
    char pkg[256];
    if (!json_get_string(req, "pkg", pkg, sizeof(pkg))) {
        if (!detect_foreground_pkg(pkg, sizeof(pkg))) {
            format_error(out, "wait-node: cannot detect pkg");
            return;
        }
    }
    char filter[256];
    json_get_string(req, "filter", filter, sizeof(filter));
    int timeout_ms = 3000;
    json_get_int(req, "timeoutMs", &timeout_ms);
    if (timeout_ms < 100) timeout_ms = 100;
    if (timeout_ms > 15000) timeout_ms = 15000;

    char mode[32];
    if (!json_get_string(req, "mode", mode, sizeof(mode))) snprintf(mode, sizeof(mode), "tree");

    char sub_req[512];
    snprintf(sub_req, sizeof(sub_req), "{\"cmd\":\"%s\",\"filter\":\"%s\"}\n",
             strcmp(mode, "semantics") == 0 ? "semantics" : "tree", filter);

    struct timeval t0 {}, now {};
    gettimeofday(&t0, nullptr);
    int attempts = 0;

    for (;;) {
        attempts++;
        StrBuf cur;
        cur.init(1024);
        forward_to_app(pkg, sub_req, strlen(sub_req), &cur);
        int cnt = 0;
        bool ok = json_get_bool(cur.data, "ok", false);
        json_get_int(cur.data, "count", &cnt);
        if (ok && cnt > 0) {
            out->append(cur.data, cur.len);
            cur.free_buf();
            return;
        }
        cur.free_buf();

        gettimeofday(&now, nullptr);
        long elapsed_ms = (now.tv_sec - t0.tv_sec) * 1000L + (now.tv_usec - t0.tv_usec) / 1000L;
        if (elapsed_ms >= timeout_ms) {
            char msg[256];
            snprintf(msg, sizeof(msg), "wait-node timed out after %ldms (%d attempts) for filter='%s'",
                     elapsed_ms, attempts, filter);
            format_error(out, msg);
            return;
        }
        usleep(120000);
    }
}

void dispatch_json(const char *req, size_t rlen, StrBuf *out, int depth);

#include "hub_extras.hpp"

void handle_hub_batch(const char *req, StrBuf *out, int depth) {
    if (depth > 2) {
        format_error(out, "Nested batch depth exceeded");
        return;
    }
    const char *p = json_find_top_key(req, "steps");
    if (!p || *p != '[') {
        format_error(out, "batch requires a JSON array 'steps'");
        return;
    }
    bool stop_on_err = json_get_bool(req, "stopOnError", true);
    ++p;

    StrBuf results;
    results.init(2048);
    int total = 0;
    int completed = 0;
    bool all_ok = true;

    while (*p) {
        while (*p && (isspace(static_cast<unsigned char>(*p)) || *p == ',')) ++p;
        if (*p == ']' || !*p) break;
        if (*p != '{') {
            all_ok = false;
            break;
        }
        const char *start = p;
        int d = 1;
        ++p;
        bool in_str = false;
        while (*p && d > 0) {
            if (in_str) {
                if (*p == '\\' && p[1]) ++p;
                else if (*p == '"') in_str = false;
            } else {
                if (*p == '"') in_str = true;
                else if (*p == '{') ++d;
                else if (*p == '}') --d;
            }
            ++p;
        }
        size_t slen = static_cast<size_t>(p - start);
        total++;

        if (all_ok || !stop_on_err) {
            char *step_copy = static_cast<char *>(malloc(slen + 2));
            if (!step_copy) break;
            memcpy(step_copy, start, slen);
            step_copy[slen] = '\n';
            step_copy[slen + 1] = '\0';

            StrBuf sres;
            sres.init(512);
            dispatch_json(step_copy, slen + 1, &sres, depth + 1);
            free(step_copy);

            bool step_ok = json_get_bool(sres.data, "ok", false);
            if (!step_ok) all_ok = false;
            if (completed > 0) results.append_ch(',');
            results.append(sres.data, sres.len);
            sres.free_buf();
            completed++;
        }
    }

    char head[160];
    snprintf(head, sizeof(head), "{\"ok\":%s,\"_hub\":true,\"completed\":%d,\"total\":%d,\"results\":[",
             all_ok ? "true" : "false", completed, total);
    out->append_str(head);
    if (results.len > 0) out->append(results.data, results.len);
    out->append_str("]}");
    results.free_buf();
}

void dispatch_json(const char *req, size_t rlen, StrBuf *out, int depth) {
    char hub_cmd[64];
    if (json_get_string(req, "hub", hub_cmd, sizeof(hub_cmd))) {
        if (strcmp(hub_cmd, "ping") == 0) {
            char buf[256];
            snprintf(buf, sizeof(buf),
                     "{\"ok\":true,\"_hub\":true,\"hub\":\"cli_anythingd\",\"version\":\"%s\",\"pid\":%d}",
                     kVersion, static_cast<int>(getpid()));
            out->append_str(buf);
        } else if (strcmp(hub_cmd, "sockets") == 0) {
            handle_hub_sockets(out);
        } else if (strcmp(hub_cmd, "scope") == 0) {
            handle_hub_scope(req, out);
        } else if (strcmp(hub_cmd, "fg") == 0) {
            char fg[256];
            if (detect_foreground_pkg(fg, sizeof(fg))) {
                char buf[320];
                snprintf(buf, sizeof(buf), "{\"ok\":true,\"_hub\":true,\"pkg\":\"%s\"}", fg);
                out->append_str(buf);
            } else {
                format_error(out, "Could not detect foreground package");
            }
        } else if (strcmp(hub_cmd, "sleep") == 0) {
            int ms = 300;
            json_get_int(req, "ms", &ms);
            if (ms < 0) ms = 0;
            if (ms > 10000) ms = 10000;
            usleep(static_cast<useconds_t>(ms) * 1000u);
            char buf[128];
            snprintf(buf, sizeof(buf), "{\"ok\":true,\"_hub\":true,\"sleptMs\":%d}", ms);
            out->append_str(buf);
        } else if (strcmp(hub_cmd, "launch") == 0) {
            char target[256];
            if (!json_get_string(req, "target", target, sizeof(target)) || !is_safe_token(target)) {
                format_error(out, "Invalid or missing target for launch");
                return;
            }
            char cmd[384];
            if (strchr(target, '/') != nullptr) {
                snprintf(cmd, sizeof(cmd), "am start -n %s >/dev/null 2>&1", target);
            } else {
                snprintf(cmd, sizeof(cmd), "monkey -p %s -c android.intent.category.LAUNCHER 1 >/dev/null 2>&1", target);
            }
            int rc = system(cmd);
            char buf[360];
            snprintf(buf, sizeof(buf), "{\"ok\":%s,\"_hub\":true,\"launched\":\"%s\",\"rc\":%d}",
                     rc == 0 ? "true" : "false", target, rc);
            out->append_str(buf);
        } else if (strcmp(hub_cmd, "tap") == 0) {
            int x = 0, y = 0;
            if (!json_get_int(req, "x", &x) || !json_get_int(req, "y", &y)) {
                format_error(out, "tap requires integer x and y");
                return;
            }
            char cmd[128];
            snprintf(cmd, sizeof(cmd), "input tap %d %d >/dev/null 2>&1", x, y);
            int rc = system(cmd);
            char buf[160];
            snprintf(buf, sizeof(buf), "{\"ok\":%s,\"_hub\":true,\"tap\":[%d,%d]}", rc == 0 ? "true" : "false", x, y);
            out->append_str(buf);
        } else if (strcmp(hub_cmd, "key") == 0) {
            int code = 0;
            if (!json_get_int(req, "code", &code)) {
                format_error(out, "key requires integer code");
                return;
            }
            char cmd[128];
            snprintf(cmd, sizeof(cmd), "input keyevent %d >/dev/null 2>&1", code);
            int rc = system(cmd);
            char buf[128];
            snprintf(buf, sizeof(buf), "{\"ok\":%s,\"_hub\":true,\"key\":%d}", rc == 0 ? "true" : "false", code);
            out->append_str(buf);
        } else if (strcmp(hub_cmd, "wait-node") == 0) {
            handle_hub_wait_node(req, out);
        } else if (strcmp(hub_cmd, "batch") == 0) {
            handle_hub_batch(req, out, depth);
        } else if (strcmp(hub_cmd, "sms") == 0) {
            handle_hub_sms(req, out);
        } else if (strcmp(hub_cmd, "notify") == 0) {
            handle_hub_notify(req, out);
        } else if (strcmp(hub_cmd, "clip") == 0) {
            handle_hub_clip(req, out);
        } else if (strcmp(hub_cmd, "screen") == 0) {
            handle_hub_screen(out);
        } else if (strcmp(hub_cmd, "wake") == 0) {
            handle_hub_wake(out);
        } else if (strcmp(hub_cmd, "unlock") == 0) {
            handle_hub_unlock(req, out);
        } else if (strcmp(hub_cmd, "dump") == 0) {
            handle_hub_dump(req, out);
        } else if (strcmp(hub_cmd, "utap") == 0) {
            handle_hub_utap(req, out);
        } else if (strcmp(hub_cmd, "uswipe") == 0) {
            handle_hub_uswipe(req, out);
        } else if (strcmp(hub_cmd, "uclick") == 0) {
            handle_hub_uclick(req, out);
        } else if (strcmp(hub_cmd, "cdp") == 0) {
            handle_hub_cdp(req, out);
        } else if (strcmp(hub_cmd, "cap") == 0) {
            handle_hub_cap(req, out);
        } else {
            format_error(out, "Unknown hub command");
        }
        return;
    }

    char pkg[256];
    if (!json_get_string(req, "pkg", pkg, sizeof(pkg))) {
        if (!detect_foreground_pkg(pkg, sizeof(pkg))) {
            format_error(out, "Missing pkg and could not detect foreground package");
            return;
        }
    }
    forward_to_app(pkg, req, rlen, out);
}

void handle_client(int client_fd) {
    struct timeval tv {};
    tv.tv_sec = 30;
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char *req = nullptr;
    ssize_t rlen = read_line_alloc(client_fd, &req, kMaxReqBytes);
    if (rlen <= 0 || !req) {
        if (req) free(req);
        return;
    }

    StrBuf out;
    out.init(1024);
    dispatch_json(req, static_cast<size_t>(rlen), &out, 0);
    free(req);

    out.append_ch('\n');
    write_all(client_fd, out.data, out.len);
    out.free_buf();
}

}  // namespace

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);

    bool foreground = false;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--fg") == 0) foreground = true;
    }

    int srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) return 1;

    struct sockaddr_un addr {};
    addr.sun_family = AF_UNIX;
    addr.sun_path[0] = '\0';
    size_t nlen = strlen(kHubSocketName);
    memcpy(addr.sun_path + 1, kHubSocketName, nlen);
    socklen_t slen = static_cast<socklen_t>(offsetof(struct sockaddr_un, sun_path) + 1 + nlen);

    if (bind(srv, reinterpret_cast<struct sockaddr *>(&addr), slen) != 0) {
        close(srv);
        return 0;
    }
    if (listen(srv, 16) != 0) {
        close(srv);
        return 1;
    }

    if (!foreground) {
        if (daemon(0, 0) != 0) {
            close(srv);
            return 1;
        }
        // Close any inherited fds (e.g. ksud su pipes) so callers never block waiting for EOF
        for (int fd = 3; fd < 64; ++fd) {
            if (fd != srv) close(fd);
        }
    }

    for (;;) {
        int cli = accept4(srv, nullptr, nullptr, SOCK_CLOEXEC);
        if (cli < 0) {
            if (errno == EINTR) continue;
            usleep(10000);
            continue;
        }
        handle_client(cli);
        close(cli);
    }
}
