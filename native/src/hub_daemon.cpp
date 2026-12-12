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
constexpr const char *kVersion = "3.1.0";
constexpr size_t kMaxReqBytes = 256 * 1024;
constexpr size_t kMaxRespBytes = 2 * 1024 * 1024;

struct FreezeGuard {
    pid_t pid = -1;
    bool thawed_any = false;
    const char *mode = "none";
    // Up to 2 cgroup v2 freeze files (process cgroup + parent UID cgroup)
    char v2_paths[2][384]{};
    int v2_count = 0;
    // cgroup v1 freezer path
    char v1_path[384]{};
    bool v1_thawed = false;
    // SIGSTOP state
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

// Read one newline-terminated line into heap buffer; returns length or -1 on error.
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

// Lightweight JSON string extractor for top-level `"key":"value"`.
bool json_get_string(const char *json, const char *key, char *out, size_t out_cap) {
    out[0] = '\0';
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p != ':') return false;
    ++p;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p != '"') return false;
    ++p;
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_cap) {
        if (*p == '\\' && p[1]) ++p;
        out[i++] = *p++;
    }
    out[i] = '\0';
    return i > 0;
}

// Find PID whose /proc/<pid>/cmdline exact-matches pkg.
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

    // 1. Parse /proc/<pid>/cgroup for cgroup v2 (0::<rel>) and cgroup v1 (freezer:<rel>)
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
                // Check exact process cgroup first
                try_thaw_v2_path(g, dir_full);
                // Also check parent UID cgroup (some third-party freezers freeze uid_<N>)
                char *slash = strrchr(dir_full, '/');
                if (slash && slash > dir_full + 14) {
                    *slash = '\0';
                    try_thaw_v2_path(g, dir_full);
                }
                // Wait briefly for kernel cgroup.events frozen=0 (usually < 0.3 ms)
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

    // 2. Also check SIGSTOP (State: T (stopped)) used by older/hybrid tombstones
    char st_path[64];
    snprintf(st_path, sizeof(st_path), "/proc/%d/status", static_cast<int>(pid));
    char st_buf[1024];
    if (read_file_small(st_path, st_buf, sizeof(st_buf))) {
        const char *sp = strstr(st_buf, "\nState:\tT");
        if (!sp && strncmp(st_buf, "State:\tT", 8) == 0) sp = st_buf;
        if (sp) {
            if (kill(pid, SIGCONT) == 0) {
                g->sigstop_thawed = true;
                g->thawed_any = true;
                if (strcmp(g->mode, "none") == 0) g->mode = "sigstop";
                usleep(1000);
            }
        }
    }
}

void refreeze_process(const FreezeGuard *g) {
    if (!g->thawed_any) return;
    if (g->sigstop_thawed && g->pid > 1) {
        kill(g->pid, SIGSTOP);
    }
    if (g->v1_thawed && g->v1_path[0]) {
        write_file_str(g->v1_path, "FROZEN");
    }
    // Restore in reverse order (parent first if both were frozen, then child)
    for (int i = g->v2_count - 1; i >= 0; --i) {
        write_file_str(g->v2_paths[i], "1");
    }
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

void send_json_error(int client_fd, const char *msg) {
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "{\"ok\":false,\"_hub\":true,\"error\":\"%s\"}\n", msg);
    if (n > 0) write_all(client_fd, buf, static_cast<size_t>(n));
}

void handle_hub_sockets(int client_fd) {
    FILE *fp = fopen("/proc/net/unix", "r");
    if (!fp) {
        send_json_error(client_fd, "Cannot read /proc/net/unix");
        return;
    }
    char out[16384];
    size_t pos = static_cast<size_t>(snprintf(out, sizeof(out), "{\"ok\":true,\"_hub\":true,\"sockets\":["));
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
            if (strcmp(seen[i], at) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        snprintf(seen[seen_cnt], sizeof(seen[0]), "%s", at);
        if (seen_cnt > 0 && pos + 2 < sizeof(out)) out[pos++] = ',';
        pos += static_cast<size_t>(snprintf(out + pos, sizeof(out) - pos, "\"%s\"", at));
        seen_cnt++;
    }
    fclose(fp);
    pos += static_cast<size_t>(snprintf(out + pos, sizeof(out) - pos, "]}\n"));
    write_all(client_fd, out, pos);
}

void handle_client(int client_fd) {
    struct timeval tv {};
    tv.tv_sec = 8;
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char *req = nullptr;
    ssize_t rlen = read_line_alloc(client_fd, &req, kMaxReqBytes);
    if (rlen <= 0 || !req) {
        if (req) free(req);
        return;
    }

    char hub_cmd[64];
    if (json_get_string(req, "hub", hub_cmd, sizeof(hub_cmd))) {
        if (strcmp(hub_cmd, "ping") == 0) {
            char buf[256];
            int n = snprintf(buf, sizeof(buf),
                             "{\"ok\":true,\"_hub\":true,\"hub\":\"cli_anythingd\",\"version\":\"%s\",\"pid\":%d}\n",
                             kVersion, static_cast<int>(getpid()));
            write_all(client_fd, buf, static_cast<size_t>(n));
        } else if (strcmp(hub_cmd, "sockets") == 0) {
            handle_hub_sockets(client_fd);
        } else {
            send_json_error(client_fd, "Unknown hub command");
        }
        free(req);
        return;
    }

    char pkg[256];
    if (!json_get_string(req, "pkg", pkg, sizeof(pkg))) {
        send_json_error(client_fd, "Missing pkg field in hub request");
        free(req);
        return;
    }

    // 1. Locate PID & auto-thaw if frozen by Android 17 / HyperOS / third-party freezer module
    pid_t pid = find_pid_by_pkg(pkg);
    FreezeGuard guard {};
    if (pid > 1) {
        thaw_process(pid, &guard);
    }

    // 2. Forward exact JSON line to target app's @cli_anything.<pkg>
    char target_sock[300];
    snprintf(target_sock, sizeof(target_sock), "cli_anything.%s", pkg);
    int app_fd = connect_abstract(target_sock, 8);
    if (app_fd < 0) {
        refreeze_process(&guard);
        char err[360];
        snprintf(err, sizeof(err), "Cannot connect to @%s (pid=%d, ensure pkg is in scope.txt & restarted)",
                 target_sock, static_cast<int>(pid));
        send_json_error(client_fd, err);
        free(req);
        return;
    }

    // Ensure request ends with '\n'
    bool sent = write_all(app_fd, req, static_cast<size_t>(rlen));
    if (sent && req[rlen - 1] != '\n') {
        sent = write_all(app_fd, "\n", 1);
    }
    free(req);

    char *resp = nullptr;
    ssize_t resp_len = sent ? read_line_alloc(app_fd, &resp, kMaxRespBytes) : -1;
    close(app_fd);

    // 3. Immediately restore original frozen state so battery / tombstone is untouched!
    refreeze_process(&guard);

    if (resp_len <= 0 || !resp) {
        if (resp) free(resp);
        send_json_error(client_fd, "Target app closed connection or timed out");
        return;
    }

    // Inject "_hub":true,"_thawed":true/false,"_thawMode":"..." cleanly before trailing '}'
    while (resp_len > 0 && (resp[resp_len - 1] == '\n' || resp[resp_len - 1] == '\r' || resp[resp_len - 1] == ' ')) {
        resp[--resp_len] = '\0';
    }
    if (resp_len > 2 && resp[resp_len - 1] == '}') {
        char suffix[128];
        int sn = snprintf(suffix, sizeof(suffix), ",\"_hub\":true,\"_thawed\":%s,\"_thawMode\":\"%s\"}\n",
                          guard.thawed_any ? "true" : "false", guard.mode);
        write_all(client_fd, resp, static_cast<size_t>(resp_len - 1));
        write_all(client_fd, suffix, static_cast<size_t>(sn));
    } else {
        write_all(client_fd, resp, static_cast<size_t>(resp_len));
        write_all(client_fd, "\n", 1);
    }
    free(resp);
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
        // Already running (singleton lock via abstract socket namespace)
        close(srv);
        return 0;
    }
    if (listen(srv, 16) != 0) {
        close(srv);
        return 1;
    }

    if (!foreground) {
        // Detach cleanly from parent session & stdio so service.sh / action.sh / adb su return immediately
        if (daemon(0, 0) != 0) {
            close(srv);
            return 1;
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
