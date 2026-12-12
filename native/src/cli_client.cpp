#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

namespace {

constexpr const char *kHubSocketName = "cli_anything_hub";

void append_escaped(FILE *fp, const char *s) {
    fputc('"', fp);
    for (const char *p = s; *p; ++p) {
        if (*p == '"' || *p == '\\') fputc('\\', fp);
        else if (*p == '\n') { fputs("\\n", fp); continue; }
        else if (*p == '\r') { fputs("\\r", fp); continue; }
        fputc(*p, fp);
    }
    fputc('"', fp);
}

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

char *read_stdin_all(size_t *out_len) {
    size_t cap = 4096, len = 0;
    char *buf = static_cast<char *>(malloc(cap));
    if (!buf) return nullptr;
    char tmp[4096];
    for (;;) {
        ssize_t n = read(STDIN_FILENO, tmp, sizeof(tmp));
        if (n <= 0) break;
        if (len + static_cast<size_t>(n) + 2 > cap) {
            while (len + static_cast<size_t>(n) + 2 > cap) cap *= 2;
            char *nb = static_cast<char *>(realloc(buf, cap));
            if (!nb) { free(buf); return nullptr; }
            buf = nb;
        }
        memcpy(buf + len, tmp, static_cast<size_t>(n));
        len += static_cast<size_t>(n);
    }
    // Strip trailing newlines
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) --len;
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

int send_hub_json(const char *json, size_t len) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        fprintf(stderr, "{\"ok\":false,\"error\":\"socket failed\"}\n");
        return 1;
    }
    struct timeval tv {};
    tv.tv_sec = 30;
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
        fprintf(stderr, "{\"ok\":false,\"error\":\"Cannot connect to @cli_anything_hub (start cli_anythingd first)\"}\n");
        return 1;
    }

    if (!write_all(fd, json, len) || (len == 0 || json[len - 1] != '\n')) {
        if (!write_all(fd, "\n", 1)) {
            close(fd);
            return 1;
        }
    }

    char buf[8192];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        fwrite(buf, 1, static_cast<size_t>(n), stdout);
        if (memchr(buf, '\n', static_cast<size_t>(n)) != nullptr) break;
    }
    close(fd);
    return 0;
}

void usage() {
    fprintf(stderr,
            "Android CLI-Anything Native On-Phone Client (v3.5.1)\n"
            "Usage:\n"
            "  cli ping | fg | sockets | screen | wake | unlock <pin>\n"
            "  cli scope list | add <pkg> | remove <pkg>\n"
            "  cli launch <pkg_or_pkg/.Activity>\n"
            "  cli status [pkg] | back [pkg]\n"
            "  cli tree [pkg] [filter] | sem [pkg] [filter] | dump [filter]\n"
            "  cli cap [out.bmp] [maxDim=960] [--crop x1,y1,x2,y2] [--grid]\n"
            "  cli click <pkg> <text> | click-id <pkg> <id> | click-desc <pkg> <desc> | click-ref <pkg> <@vN/@sN>\n"
            "  cli utap <x> <y> [ms] | uswipe <x1> <y1> <x2> <y2> [ms] | uclick <pkg> <@vN|text>\n"
            "  cli sms [limit] | notify [limit] [filter] | clip [set <text>]\n"
            "  cli cdp sockets | list | dom [tab] | eval <js> [tab] | nav <url> [tab]\n"
            "  cli type <pkg> <value> [id]\n"
            "  cli run <json | ->\n"
            "  cli batch <json-array | ->\n");
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 1;
    }

    const char *cmd = argv[1];
    if (strcmp(cmd, "run") == 0) {
        if (argc < 3) { usage(); return 1; }
        if (strcmp(argv[2], "-") == 0) {
            size_t len = 0;
            char *s = read_stdin_all(&len);
            if (!s) return 1;
            int rc = send_hub_json(s, len);
            free(s);
            return rc;
        }
        return send_hub_json(argv[2], strlen(argv[2]));
    }

    if (strcmp(cmd, "batch") == 0) {
        if (argc < 3) { usage(); return 1; }
        char *body = nullptr;
        size_t blen = 0;
        bool owned = false;
        if (strcmp(argv[2], "-") == 0) {
            body = read_stdin_all(&blen);
            owned = true;
            if (!body) return 1;
        } else {
            body = argv[2];
            blen = strlen(body);
        }
        size_t full_cap = blen + 64;
        char *full = static_cast<char *>(malloc(full_cap));
        if (!full) { if (owned) free(body); return 1; }
        int n = snprintf(full, full_cap, "{\"hub\":\"batch\",\"steps\":%s}\n", body);
        int rc = send_hub_json(full, static_cast<size_t>(n));
        free(full);
        if (owned) free(body);
        return rc;
    }

    char *mem = nullptr;
    size_t mlen = 0;
    FILE *fp = open_memstream(&mem, &mlen);
    if (!fp) return 1;

    if (strcmp(cmd, "ping") == 0 || strcmp(cmd, "fg") == 0 || strcmp(cmd, "sockets") == 0 ||
        strcmp(cmd, "screen") == 0 || strcmp(cmd, "wake") == 0) {
        fprintf(fp, "{\"hub\":\"%s\"}\n", cmd);
    } else if (strcmp(cmd, "unlock") == 0) {
        fputs("{\"hub\":\"unlock\"", fp);
        if (argc >= 3) { fputs(",\"pin\":", fp); append_escaped(fp, argv[2]); }
        fputs("}\n", fp);
    } else if (strcmp(cmd, "dump") == 0) {
        fputs("{\"hub\":\"dump\"", fp);
        if (argc >= 3) { fputs(",\"filter\":", fp); append_escaped(fp, argv[2]); }
        fputs("}\n", fp);
    } else if (strcmp(cmd, "cap") == 0) {
        fputs("{\"hub\":\"cap\"", fp);
        bool got_path = false;
        bool got_dim = false;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--grid") == 0) {
                fputs(",\"grid\":true", fp);
            } else if (strcmp(argv[i], "--crop") == 0 && i + 1 < argc) {
                fputs(",\"crop\":", fp);
                append_escaped(fp, argv[++i]);
            } else if (strncmp(argv[i], "--crop=", 7) == 0) {
                fputs(",\"crop\":", fp);
                append_escaped(fp, argv[i] + 7);
            } else if (!got_path) {
                fputs(",\"path\":", fp);
                append_escaped(fp, argv[i]);
                got_path = true;
            } else if (!got_dim) {
                fprintf(fp, ",\"maxDim\":%d", atoi(argv[i]));
                got_dim = true;
            }
        }
        fputs("}\n", fp);
    } else if (strcmp(cmd, "sms") == 0) {
        fputs("{\"hub\":\"sms\"", fp);
        if (argc >= 3) fprintf(fp, ",\"limit\":%d", atoi(argv[2]));
        fputs("}\n", fp);
    } else if (strcmp(cmd, "notify") == 0) {
        fputs("{\"hub\":\"notify\"", fp);
        if (argc >= 3) fprintf(fp, ",\"limit\":%d", atoi(argv[2]));
        if (argc >= 4) { fputs(",\"filter\":", fp); append_escaped(fp, argv[3]); }
        fputs("}\n", fp);
    } else if (strcmp(cmd, "clip") == 0) {
        if (argc >= 4 && strcmp(argv[2], "set") == 0) {
            fputs("{\"hub\":\"clip\",\"action\":\"set\",\"text\":", fp);
            append_escaped(fp, argv[3]);
            fputs("}\n", fp);
        } else {
            fputs("{\"hub\":\"clip\",\"action\":\"get\"}\n", fp);
        }
    } else if (strcmp(cmd, "utap") == 0 && argc >= 4) {
        fprintf(fp, "{\"hub\":\"utap\",\"x\":%d,\"y\":%d", atoi(argv[2]), atoi(argv[3]));
        if (argc >= 5) fprintf(fp, ",\"ms\":%d", atoi(argv[4]));
        fputs("}\n", fp);
    } else if (strcmp(cmd, "uswipe") == 0 && argc >= 6) {
        fprintf(fp, "{\"hub\":\"uswipe\",\"x1\":%d,\"y1\":%d,\"x2\":%d,\"y2\":%d",
                atoi(argv[2]), atoi(argv[3]), atoi(argv[4]), atoi(argv[5]));
        if (argc >= 7) fprintf(fp, ",\"ms\":%d", atoi(argv[6]));
        fputs("}\n", fp);
    } else if (strcmp(cmd, "uclick") == 0 && argc >= 4) {
        fputs("{\"hub\":\"uclick\",\"pkg\":", fp); append_escaped(fp, argv[2]);
        if (argv[3][0] == '@') { fputs(",\"ref\":", fp); append_escaped(fp, argv[3]); }
        else { fputs(",\"text\":", fp); append_escaped(fp, argv[3]); }
        if (argc >= 5) fprintf(fp, ",\"ms\":%d", atoi(argv[4]));
        fputs("}\n", fp);
    } else if (strcmp(cmd, "cdp") == 0 && argc >= 3) {
        const char *act = argv[2];
        fputs("{\"hub\":\"cdp\",\"action\":", fp); append_escaped(fp, act);
        if ((strcmp(act, "eval") == 0) && argc >= 4) {
            fputs(",\"js\":", fp); append_escaped(fp, argv[3]);
            if (argc >= 5) fprintf(fp, ",\"tab\":%d", atoi(argv[4]));
        } else if ((strcmp(act, "nav") == 0) && argc >= 4) {
            fputs(",\"url\":", fp); append_escaped(fp, argv[3]);
            if (argc >= 5) fprintf(fp, ",\"tab\":%d", atoi(argv[4]));
        } else if ((strcmp(act, "dom") == 0) && argc >= 4) {
            fprintf(fp, ",\"tab\":%d", atoi(argv[3]));
        }
        fputs("}\n", fp);
    } else if (strcmp(cmd, "scope") == 0 && argc >= 3) {
        fputs("{\"hub\":\"scope\",\"action\":", fp);
        append_escaped(fp, argv[2]);
        if (argc >= 4) {
            fputs(",\"pkg\":", fp);
            append_escaped(fp, argv[3]);
        }
        fputs("}\n", fp);
    } else if (strcmp(cmd, "launch") == 0 && argc >= 3) {
        fputs("{\"hub\":\"launch\",\"target\":", fp);
        append_escaped(fp, argv[2]);
        fputs("}\n", fp);
    } else if (strcmp(cmd, "status") == 0 || strcmp(cmd, "back") == 0) {
        fprintf(fp, "{\"cmd\":\"%s\"", cmd);
        if (argc >= 3) { fputs(",\"pkg\":", fp); append_escaped(fp, argv[2]); }
        fputs("}\n", fp);
    } else if (strcmp(cmd, "tree") == 0 || strcmp(cmd, "sem") == 0 || strcmp(cmd, "semantics") == 0) {
        const char *rcmd = (strcmp(cmd, "tree") == 0) ? "tree" : "semantics";
        fprintf(fp, "{\"cmd\":\"%s\"", rcmd);
        if (argc >= 3 && argv[2][0] != '\0') { fputs(",\"pkg\":", fp); append_escaped(fp, argv[2]); }
        if (argc >= 4) { fputs(",\"filter\":", fp); append_escaped(fp, argv[3]); }
        fputs("}\n", fp);
    } else if (strcmp(cmd, "click") == 0 && argc >= 4) {
        fputs("{\"cmd\":\"click\",\"pkg\":", fp); append_escaped(fp, argv[2]);
        fputs(",\"text\":", fp); append_escaped(fp, argv[3]);
        fputs("}\n", fp);
    } else if (strcmp(cmd, "click-id") == 0 && argc >= 4) {
        fputs("{\"cmd\":\"click\",\"pkg\":", fp); append_escaped(fp, argv[2]);
        fputs(",\"id\":", fp); append_escaped(fp, argv[3]);
        fputs("}\n", fp);
    } else if (strcmp(cmd, "click-desc") == 0 && argc >= 4) {
        fputs("{\"cmd\":\"click\",\"pkg\":", fp); append_escaped(fp, argv[2]);
        fputs(",\"desc\":", fp); append_escaped(fp, argv[3]);
        fputs("}\n", fp);
    } else if (strcmp(cmd, "click-ref") == 0 && argc >= 4) {
        fputs("{\"cmd\":\"click\",\"pkg\":", fp); append_escaped(fp, argv[2]);
        fputs(",\"ref\":", fp); append_escaped(fp, argv[3]);
        fputs("}\n", fp);
    } else if (strcmp(cmd, "type") == 0 && argc >= 4) {
        fputs("{\"cmd\":\"type\",\"pkg\":", fp); append_escaped(fp, argv[2]);
        fputs(",\"value\":", fp); append_escaped(fp, argv[3]);
        if (argc >= 5) { fputs(",\"id\":", fp); append_escaped(fp, argv[4]); }
        fputs("}\n", fp);
    } else {
        fclose(fp);
        free(mem);
        usage();
        return 1;
    }

    fclose(fp);
    int rc = send_hub_json(mem, mlen);
    free(mem);
    return rc;
}
