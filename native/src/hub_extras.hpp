#pragma once
// hub_extras.hpp — Native on-device extensions for cli_anythingd (v3.4.0)
// Pure C++20 with zero libc++_shared / zero STL exceptions / zero external deps:
//   #1 Chrome/Edge/Brave/Chromium native CDP over abstract UNIX socket + RFC 6455 WebSocket
//   #4 System layer (screen / wake / unlock) + zero-install uiautomator XML cold fallback (dump)
//   #5 Non-UI system shortcuts (sms + OTP extraction / notify / clip)
//   #6 Linux kernel /dev/uinput hardware virtual touchscreen (utap / uswipe Bezier / uclick)

#include <linux/input.h>
#include <linux/uinput.h>
#include <math.h>
#include <sys/ioctl.h>
#include <time.h>

// Forward declarations from hub_daemon.cpp anonymous namespace
// (Included directly inside hub_daemon.cpp's anonymous namespace)

static void append_json_escaped(StrBuf *out, const char *s, size_t n) {
    out->append_ch('"');
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        switch (c) {
            case '"':  out->append_str("\\\""); break;
            case '\\': out->append_str("\\\\"); break;
            case '\b': out->append_str("\\b");  break;
            case '\f': out->append_str("\\f");  break;
            case '\n': out->append_str("\\n");  break;
            case '\r': out->append_str("\\r");  break;
            case '\t': out->append_str("\\t");  break;
            default:
                if (c < 0x20) {
                    char tmp[8];
                    snprintf(tmp, sizeof(tmp), "\\u%04x", c);
                    out->append_str(tmp);
                } else {
                    out->append_ch(static_cast<char>(c));
                }
        }
    }
    out->append_ch('"');
}

static void append_json_escaped_cstr(StrBuf *out, const char *s) {
    append_json_escaped(out, s ? s : "", s ? strlen(s) : 0);
}

static bool popen_read_all(const char *cmd, StrBuf *out, size_t max_bytes = 512 * 1024) {
    FILE *fp = popen(cmd, "r");
    if (!fp) return false;
    char buf[4096];
    while (out->len < max_bytes) {
        size_t n = fread(buf, 1, sizeof(buf), fp);
        if (n == 0) break;
        if (out->len + n > max_bytes) n = max_bytes - out->len;
        out->append(buf, n);
    }
    pclose(fp);
    return true;
}

static bool contains_ci(const char *hay, const char *needle) {
    if (!needle || !*needle) return true;
    if (!hay || !*hay) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; ++p) {
        size_t k = 0;
        while (k < nlen && p[k]) {
            unsigned char a = static_cast<unsigned char>(p[k]);
            unsigned char b = static_cast<unsigned char>(needle[k]);
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b - 'A' + 'a');
            if (a != b) break;
            ++k;
        }
        if (k == nlen) return true;
    }
    return false;
}

static uint32_t g_prng_state = 0x9E3779B9u;
static uint32_t fast_rand() {
    if (g_prng_state == 0x9E3779B9u) {
        struct timespec ts {};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        g_prng_state ^= static_cast<uint32_t>(ts.tv_nsec ^ (ts.tv_sec << 13) ^ getpid());
        if (g_prng_state == 0) g_prng_state = 0xA5A5A5A5u;
    }
    uint32_t x = g_prng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_prng_state = x;
    return x;
}

static int rand_range(int lo, int hi) {
    if (hi <= lo) return lo;
    return lo + static_cast<int>(fast_rand() % static_cast<uint32_t>(hi - lo + 1));
}

// ============================================================================
// #6: Linux Kernel /dev/uinput Hardware Virtual Touchscreen (MotionEvent.flags==0)
// ============================================================================
struct UInputTouch {
    int fd = -1;
    int width = 1440;
    int height = 3200;
    int32_t track_id = 1;
    bool size_loaded = false;

    void query_screen_size() {
        if (size_loaded) return;
        StrBuf sb;
        sb.init(256);
        if (popen_read_all("wm size 2>/dev/null", &sb, 2048) && sb.len > 0) {
            // Prefer Override size if present, otherwise Physical size
            const char *p = strstr(sb.data, "Override size:");
            if (!p) p = strstr(sb.data, "Physical size:");
            if (p) {
                int w = 0, h = 0;
                const char *col = strchr(p, ':');
                if (col && sscanf(col + 1, " %dx%d", &w, &h) == 2 && w >= 200 && h >= 200) {
                    width = w;
                    height = h;
                }
            }
        }
        sb.free_buf();
        size_loaded = true;
    }

    bool emit(uint16_t type, uint16_t code, int32_t val) {
        struct input_event ev {};
        ev.type = type;
        ev.code = code;
        ev.value = val;
        return write(fd, &ev, sizeof(ev)) == static_cast<ssize_t>(sizeof(ev));
    }

    bool ensure_ready() {
        query_screen_size();
        if (fd >= 0) return true;

        int ufd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (ufd < 0) return false;

        ioctl(ufd, UI_SET_EVBIT, EV_KEY);
        ioctl(ufd, UI_SET_KEYBIT, BTN_TOUCH);
        ioctl(ufd, UI_SET_EVBIT, EV_ABS);
        ioctl(ufd, UI_SET_PROPBIT, INPUT_PROP_DIRECT);

        auto setup_abs = [ufd](uint16_t code, int32_t mn, int32_t mx) {
            ioctl(ufd, UI_SET_ABSBIT, code);
            struct uinput_abs_setup abs {};
            abs.code = code;
            abs.absinfo.minimum = mn;
            abs.absinfo.maximum = mx;
            ioctl(ufd, UI_ABS_SETUP, &abs);
        };

        setup_abs(ABS_MT_SLOT, 0, 9);
        setup_abs(ABS_MT_TRACKING_ID, 0, 65535);
        setup_abs(ABS_MT_POSITION_X, 0, width - 1);
        setup_abs(ABS_MT_POSITION_Y, 0, height - 1);
        setup_abs(ABS_MT_TOUCH_MAJOR, 0, 100);
        setup_abs(ABS_MT_PRESSURE, 0, 255);

        struct uinput_setup usetup {};
        usetup.id.bustype = BUS_VIRTUAL;
        usetup.id.vendor  = 0x18D1;
        usetup.id.product = 0x4EE7;
        usetup.id.version = 1;
        snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "cli-anything-touch");

        if (ioctl(ufd, UI_DEV_SETUP, &usetup) < 0 || ioctl(ufd, UI_DEV_CREATE) < 0) {
            close(ufd);
            return false;
        }
        fd = ufd;
        // Let Android InputReader register the new virtual touchscreen once
        usleep(180000);
        return true;
    }

    int clamp_x(int x) const { return x < 0 ? 0 : (x >= width ? width - 1 : x); }
    int clamp_y(int y) const { return y < 0 ? 0 : (y >= height ? height - 1 : y); }

    bool tap(int x, int y, int duration_ms, bool jitter) {
        if (!ensure_ready()) return false;
        if (jitter) {
            x += rand_range(-2, 2);
            y += rand_range(-2, 2);
        }
        x = clamp_x(x);
        y = clamp_y(y);
        if (duration_ms < 15) duration_ms = 15;
        if (duration_ms > 2000) duration_ms = 2000;

        int32_t tid = track_id++;
        if (track_id > 60000) track_id = 1;
        int major = rand_range(18, 28);
        int press = rand_range(65, 110);

        emit(EV_ABS, ABS_MT_SLOT, 0);
        emit(EV_ABS, ABS_MT_TRACKING_ID, tid);
        emit(EV_ABS, ABS_MT_POSITION_X, x);
        emit(EV_ABS, ABS_MT_POSITION_Y, y);
        emit(EV_ABS, ABS_MT_TOUCH_MAJOR, major);
        emit(EV_ABS, ABS_MT_PRESSURE, press);
        emit(EV_KEY, BTN_TOUCH, 1);
        emit(EV_SYN, SYN_REPORT, 0);

        // Micro pressure settling mid-hold for natural fingerprint
        usleep(static_cast<useconds_t>(duration_ms * 500));
        emit(EV_ABS, ABS_MT_POSITION_X, clamp_x(x + rand_range(-1, 1)));
        emit(EV_ABS, ABS_MT_POSITION_Y, clamp_y(y + rand_range(-1, 1)));
        emit(EV_ABS, ABS_MT_PRESSURE, press + rand_range(-8, 12));
        emit(EV_SYN, SYN_REPORT, 0);
        usleep(static_cast<useconds_t>(duration_ms * 500));

        emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
        emit(EV_KEY, BTN_TOUCH, 0);
        emit(EV_SYN, SYN_REPORT, 0);
        return true;
    }

    // Human-like cubic Bezier swipe with ease-in-out velocity profile & subtle perpendicular arc
    bool swipe_bezier(int x1, int y1, int x2, int y2, int duration_ms) {
        if (!ensure_ready()) return false;
        if (duration_ms < 80) duration_ms = 80;
        if (duration_ms > 5000) duration_ms = 5000;

        double dx = static_cast<double>(x2 - x1);
        double dy = static_cast<double>(y2 - y1);
        double dist = sqrt(dx * dx + dy * dy);
        double nx = (dist > 1.0) ? (-dy / dist) : 0.0;
        double ny = (dist > 1.0) ? ( dx / dist) : 0.0;

        double arc_amp = (dist * 0.04);
        if (arc_amp > 32.0) arc_amp = 32.0;
        if (arc_amp < 3.0) arc_amp = 3.0;
        double sign = (fast_rand() & 1u) ? 1.0 : -1.0;

        double cx1 = x1 + dx * 0.30 + nx * arc_amp * sign;
        double cy1 = y1 + dy * 0.30 + ny * arc_amp * sign;
        double cx2 = x1 + dx * 0.72 + nx * arc_amp * 0.45 * sign;
        double cy2 = y1 + dy * 0.72 + ny * arc_amp * 0.45 * sign;

        int steps = duration_ms / 10;
        if (steps < 12) steps = 12;
        if (steps > 160) steps = 160;
        useconds_t step_us = static_cast<useconds_t>((duration_ms * 1000) / steps);

        int32_t tid = track_id++;
        if (track_id > 60000) track_id = 1;
        int major = rand_range(20, 30);

        emit(EV_ABS, ABS_MT_SLOT, 0);
        emit(EV_ABS, ABS_MT_TRACKING_ID, tid);
        emit(EV_ABS, ABS_MT_POSITION_X, clamp_x(x1));
        emit(EV_ABS, ABS_MT_POSITION_Y, clamp_y(y1));
        emit(EV_ABS, ABS_MT_TOUCH_MAJOR, major);
        emit(EV_ABS, ABS_MT_PRESSURE, rand_range(70, 100));
        emit(EV_KEY, BTN_TOUCH, 1);
        emit(EV_SYN, SYN_REPORT, 0);

        for (int i = 1; i <= steps; ++i) {
            usleep(step_us);
            double u = static_cast<double>(i) / static_cast<double>(steps);
            // Smoothstep + slight tail deceleration (human drag curve)
            double t = u * u * (3.0 - 2.0 * u);
            double mt = 1.0 - t;
            double px = mt * mt * mt * x1 + 3.0 * mt * mt * t * cx1 +
                        3.0 * mt * t * t * cx2 + t * t * t * x2;
            double py = mt * mt * mt * y1 + 3.0 * mt * mt * t * cy1 +
                        3.0 * mt * t * t * cy2 + t * t * t * y2;
            if (i < steps) {
                px += static_cast<double>(rand_range(-1, 1));
                py += static_cast<double>(rand_range(-1, 1));
            }
            emit(EV_ABS, ABS_MT_POSITION_X, clamp_x(static_cast<int>(px + 0.5)));
            emit(EV_ABS, ABS_MT_POSITION_Y, clamp_y(static_cast<int>(py + 0.5)));
            emit(EV_ABS, ABS_MT_PRESSURE, rand_range(75, 115));
            emit(EV_SYN, SYN_REPORT, 0);
        }

        // Brief settle pause before finger lift (defeats instant-lift slider anti-bot)
        usleep(28000);
        emit(EV_ABS, ABS_MT_TRACKING_ID, -1);
        emit(EV_KEY, BTN_TOUCH, 0);
        emit(EV_SYN, SYN_REPORT, 0);
        return true;
    }
};

static UInputTouch g_uinput;

static void handle_hub_utap(const char *req, StrBuf *out) {
    int x = 0, y = 0, ms = 48;
    if (!json_get_int(req, "x", &x) || !json_get_int(req, "y", &y)) {
        format_error(out, "utap requires integer x and y");
        return;
    }
    json_get_int(req, "ms", &ms);
    bool jitter = json_get_bool(req, "jitter", true);
    if (!g_uinput.tap(x, y, ms, jitter)) {
        format_error(out, "uinput tap failed (cannot open /dev/uinput)");
        return;
    }
    char buf[192];
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"_hub\":true,\"driver\":\"uinput\",\"utap\":[%d,%d],\"ms\":%d}",
             x, y, ms);
    out->append_str(buf);
}

static void handle_hub_uswipe(const char *req, StrBuf *out) {
    int x1 = 0, y1 = 0, x2 = 0, y2 = 0, ms = 380;
    if (!json_get_int(req, "x1", &x1) || !json_get_int(req, "y1", &y1) ||
        !json_get_int(req, "x2", &x2) || !json_get_int(req, "y2", &y2)) {
        format_error(out, "uswipe requires integer x1, y1, x2, y2");
        return;
    }
    json_get_int(req, "ms", &ms);
    if (!g_uinput.swipe_bezier(x1, y1, x2, y2, ms)) {
        format_error(out, "uinput swipe failed (cannot open /dev/uinput)");
        return;
    }
    char buf[224];
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"_hub\":true,\"driver\":\"uinput\",\"uswipe\":[%d,%d,%d,%d],\"ms\":%d}",
             x1, y1, x2, y2, ms);
    out->append_str(buf);
}

// Parse bounds:[l,t,r,b] from a tree/semantics node JSON matching ref or text/desc/id
static bool find_node_center_in_json(const char *json, const char *want_ref, const char *want_text,
                                     int *cx_out, int *cy_out, char *matched_ref, size_t mref_cap) {
    const char *p = strstr(json, "\"nodes\":[");
    if (!p) return false;
    p += 9;
    while (*p) {
        while (*p && *p != '{' && *p != ']') ++p;
        if (*p != '{') break;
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
        size_t len = static_cast<size_t>(p - start);
        char *obj = static_cast<char *>(malloc(len + 1));
        if (!obj) return false;
        memcpy(obj, start, len);
        obj[len] = '\0';

        char ref[32]{}, text[256]{}, desc[256]{}, id[128]{};
        json_get_string(obj, "ref", ref, sizeof(ref));
        json_get_string(obj, "text", text, sizeof(text));
        json_get_string(obj, "desc", desc, sizeof(desc));
        json_get_string(obj, "id", id, sizeof(id));

        bool hit = false;
        if (want_ref && *want_ref) {
            hit = (strcmp(ref, want_ref) == 0);
        } else if (want_text && *want_text) {
            hit = contains_ci(text, want_text) || contains_ci(desc, want_text) || contains_ci(id, want_text);
        }

        if (hit) {
            const char *bp = json_find_top_key(obj, "bounds");
            int l = 0, t = 0, r = 0, b = 0;
            if (bp && sscanf(bp, "[%d,%d,%d,%d]", &l, &t, &r, &b) == 4 && r > l && b > t) {
                *cx_out = (l + r) / 2;
                *cy_out = (t + b) / 2;
                snprintf(matched_ref, mref_cap, "%s", ref);
                free(obj);
                return true;
            }
        }
        free(obj);
    }
    return false;
}

// Combo: Zygisk 1ms exact bounds lookup -> /dev/uinput hardware finger tap
static void handle_hub_uclick(const char *req, StrBuf *out) {
    char pkg[256]{};
    if (!json_get_string(req, "pkg", pkg, sizeof(pkg))) {
        if (!detect_foreground_pkg(pkg, sizeof(pkg))) {
            format_error(out, "uclick: missing pkg and cannot detect foreground");
            return;
        }
    }
    char ref[64]{}, text[256]{};
    json_get_string(req, "ref", ref, sizeof(ref));
    json_get_string(req, "text", text, sizeof(text));
    if (!ref[0] && !text[0]) {
        format_error(out, "uclick requires 'ref' or 'text'");
        return;
    }

    int cx = 0, cy = 0;
    char matched_ref[32]{};
    const char *modes[2] = {"tree", "semantics"};
    bool found = false;
    for (int m = 0; m < 2 && !found; ++m) {
        char sub[256];
        snprintf(sub, sizeof(sub), "{\"cmd\":\"%s\"}\n", modes[m]);
        StrBuf resp;
        resp.init(4096);
        forward_to_app(pkg, sub, strlen(sub), &resp);
        if (resp.len > 0 && find_node_center_in_json(resp.data, ref, text, &cx, &cy, matched_ref, sizeof(matched_ref))) {
            found = true;
        }
        resp.free_buf();
    }
    if (!found) {
        format_error(out, "uclick: target node not found in tree/semantics");
        return;
    }

    int ms = 52;
    json_get_int(req, "ms", &ms);
    if (!g_uinput.tap(cx, cy, ms, true)) {
        format_error(out, "uclick: /dev/uinput tap failed");
        return;
    }
    char buf[256];
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"_hub\":true,\"driver\":\"uinput\",\"pkg\":\"%s\",\"ref\":\"%s\",\"utap\":[%d,%d]}",
             pkg, matched_ref, cx, cy);
    out->append_str(buf);
}

// ============================================================================
// #5: Non-UI System Shortcuts (sms + OTP extractor, notify, clip)
// ============================================================================
static void extract_otp_codes(const char *body, StrBuf *codes_json, int *code_cnt) {
    if (!body) return;
    bool has_hint = (strstr(body, "验证码") != nullptr || strstr(body, "校验码") != nullptr ||
                     strstr(body, "动态码") != nullptr || strstr(body, "确认码") != nullptr ||
                     contains_ci(body, "code") || contains_ci(body, "otp") || contains_ci(body, "verify"));
    if (!has_hint) return;

    const char *p = body;
    while (*p) {
        if (isdigit(static_cast<unsigned char>(*p))) {
            const char *s = p;
            while (isdigit(static_cast<unsigned char>(*p))) ++p;
            size_t len = static_cast<size_t>(p - s);
            if (len >= 4 && len <= 8) {
                // Skip obvious calendar years like 2025/2026 when standalone
                if (len == 4 && (memcmp(s, "202", 3) == 0 || memcmp(s, "199", 3) == 0)) continue;
                if (*code_cnt > 0) codes_json->append_ch(',');
                append_json_escaped(codes_json, s, len);
                (*code_cnt)++;
                if (*code_cnt >= 6) break;
            }
        } else {
            ++p;
        }
    }
}

static void handle_hub_sms(const char *req, StrBuf *out) {
    int limit = 5;
    json_get_int(req, "limit", &limit);
    if (limit < 1) limit = 1;
    if (limit > 30) limit = 30;

    StrBuf raw;
    raw.init(8192);
    popen_read_all("content query --uri content://sms/inbox --projection _id:address:date:body --sort \"date DESC\" 2>/dev/null",
                   &raw, 256 * 1024);

    StrBuf items, codes;
    items.init(4096);
    codes.init(256);
    int count = 0;
    int code_cnt = 0;

    // Split on "\nRow: " or start "Row: " so multi-line SMS bodies stay intact
    const char *p = raw.data;
    while (p && *p && count < limit) {
        const char *row = (strncmp(p, "Row: ", 5) == 0) ? p : strstr(p, "\nRow: ");
        if (!row) break;
        if (*row == '\n') ++row;
        const char *next = strstr(row + 5, "\nRow: ");
        size_t rlen = next ? static_cast<size_t>(next - row) : strlen(row);

        char *rec = static_cast<char *>(malloc(rlen + 1));
        if (!rec) break;
        memcpy(rec, row, rlen);
        rec[rlen] = '\0';
        while (rlen > 0 && (rec[rlen - 1] == '\n' || rec[rlen - 1] == '\r')) rec[--rlen] = '\0';

        const char *p_id   = strstr(rec, "_id=");
        const char *p_addr = strstr(rec, ", address=");
        const char *p_date = strstr(rec, ", date=");
        const char *p_body = strstr(rec, ", body=");

        if (p_addr && p_date && p_body) {
            const char *id_s = p_id ? (p_id + 4) : "";
            size_t id_l = p_id ? static_cast<size_t>(p_addr - id_s) : 0;
            const char *addr_s = p_addr + 10;
            size_t addr_l = static_cast<size_t>(p_date - addr_s);
            const char *date_s = p_date + 7;
            size_t date_l = static_cast<size_t>(p_body - date_s);
            const char *body_s = p_body + 7;

            if (count > 0) items.append_ch(',');
            items.append_str("{\"id\":");
            append_json_escaped(&items, id_s, id_l);
            items.append_str(",\"address\":");
            append_json_escaped(&items, addr_s, addr_l);
            items.append_str(",\"date\":");
            append_json_escaped(&items, date_s, date_l);
            items.append_str(",\"body\":");
            append_json_escaped_cstr(&items, body_s);
            items.append_ch('}');
            extract_otp_codes(body_s, &codes, &code_cnt);
            count++;
        }
        free(rec);
        p = next;
    }

    char head[128];
    snprintf(head, sizeof(head), "{\"ok\":true,\"_hub\":true,\"count\":%d,\"codes\":[", count);
    out->append_str(head);
    if (codes.len > 0) out->append(codes.data, codes.len);
    out->append_str("],\"messages\":[");
    if (items.len > 0) out->append(items.data, items.len);
    out->append_str("]}");

    raw.free_buf();
    items.free_buf();
    codes.free_buf();
}

static void extract_paren_str(const char *line, const char *prefix, char *out, size_t cap) {
    const char *p = strstr(line, prefix);
    if (!p) return;
    p += strlen(prefix);
    const char *s = strchr(p, '(');
    if (!s) return;
    ++s;
    const char *e = strrchr(s, ')');
    if (!e || e <= s) return;
    size_t len = static_cast<size_t>(e - s);
    if (len >= cap) len = cap - 1;
    memcpy(out, s, len);
    out[len] = '\0';
}

static void handle_hub_notify(const char *req, StrBuf *out) {
    int limit = 15;
    json_get_int(req, "limit", &limit);
    if (limit < 1) limit = 1;
    if (limit > 50) limit = 50;
    bool include_empty = json_get_bool(req, "all", false);
    char filter[128]{};
    json_get_string(req, "filter", filter, sizeof(filter));

    StrBuf raw;
    raw.init(16384);
    popen_read_all("dumpsys notification --noredact 2>/dev/null | grep -E 'NotificationRecord\\(|android\\.title=|android\\.text=|android\\.subText='",
                   &raw, 256 * 1024);

    StrBuf items;
    items.init(4096);
    int count = 0;

    char cur_pkg[192]{}, cur_title[256]{}, cur_text[512]{}, cur_sub[256]{};
    auto flush_rec = [&]() {
        if (!cur_pkg[0] || count >= limit) return;
        if (!include_empty && !cur_title[0] && !cur_text[0]) return;
        if (filter[0] && !contains_ci(cur_pkg, filter) && !contains_ci(cur_title, filter) && !contains_ci(cur_text, filter)) {
            return;
        }
        if (count > 0) items.append_ch(',');
        items.append_str("{\"pkg\":");
        append_json_escaped_cstr(&items, cur_pkg);
        items.append_str(",\"title\":");
        append_json_escaped_cstr(&items, cur_title);
        items.append_str(",\"text\":");
        append_json_escaped_cstr(&items, cur_text);
        if (cur_sub[0]) {
            items.append_str(",\"subText\":");
            append_json_escaped_cstr(&items, cur_sub);
        }
        items.append_ch('}');
        count++;
    };

    char *line = raw.data;
    while (line && *line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';
        if (strstr(line, "NotificationRecord(") != nullptr) {
            flush_rec();
            cur_pkg[0] = cur_title[0] = cur_text[0] = cur_sub[0] = '\0';
            const char *pp = strstr(line, "pkg=");
            if (pp) {
                pp += 4;
                size_t k = 0;
                while (pp[k] && pp[k] != ' ' && pp[k] != ')' && k + 1 < sizeof(cur_pkg)) {
                    cur_pkg[k] = pp[k];
                    ++k;
                }
                cur_pkg[k] = '\0';
            }
        } else if (strstr(line, "android.title=") != nullptr) {
            extract_paren_str(line, "android.title=", cur_title, sizeof(cur_title));
        } else if (strstr(line, "android.text=") != nullptr) {
            extract_paren_str(line, "android.text=", cur_text, sizeof(cur_text));
        } else if (strstr(line, "android.subText=") != nullptr) {
            extract_paren_str(line, "android.subText=", cur_sub, sizeof(cur_sub));
        }
        line = nl ? (nl + 1) : nullptr;
    }
    flush_rec();

    char head[128];
    snprintf(head, sizeof(head), "{\"ok\":true,\"_hub\":true,\"count\":%d,\"notifications\":[", count);
    out->append_str(head);
    if (items.len > 0) out->append(items.data, items.len);
    out->append_str("]}");

    raw.free_buf();
    items.free_buf();
}

static void handle_hub_clip(const char *req, StrBuf *out) {
    char action[16]{};
    if (!json_get_string(req, "action", action, sizeof(action))) snprintf(action, sizeof(action), "get");
    bool is_set = (strcmp(action, "set") == 0);

    // Extract text (can be up to 64KB)
    StrBuf text_val;
    text_val.init(256);
    if (is_set) {
        const char *tp = json_find_top_key(req, "text");
        if (!tp || *tp != '"') {
            text_val.free_buf();
            format_error(out, "clip set requires 'text'");
            return;
        }
        ++tp;
        while (*tp && *tp != '"') {
            if (*tp == '\\' && tp[1]) {
                ++tp;
                if (*tp == 'n') text_val.append_ch('\n');
                else if (*tp == 'r') text_val.append_ch('\r');
                else if (*tp == 't') text_val.append_ch('\t');
                else text_val.append_ch(*tp);
                ++tp;
            } else {
                text_val.append_ch(*tp++);
            }
        }
    }

    // Fast path (1 ms): if foreground app has an active Zygisk CLI socket, call in-process ClipboardManager!
    char fg[256]{};
    if (detect_foreground_pkg(fg, sizeof(fg))) {
        char sock_name[300];
        snprintf(sock_name, sizeof(sock_name), "cli_anything.%s", fg);
        int probe = connect_abstract(sock_name, 1);
        if (probe >= 0) {
            close(probe);
            StrBuf sub;
            sub.init(256);
            sub.append_str("{\"cmd\":\"clip\",\"action\":");
            append_json_escaped_cstr(&sub, is_set ? "set" : "get");
            if (is_set) {
                sub.append_str(",\"text\":");
                append_json_escaped(&sub, text_val.data, text_val.len);
            }
            sub.append_str("}\n");
            StrBuf resp;
            resp.init(512);
            forward_to_app(fg, sub.data, sub.len, &resp);
            sub.free_buf();
            if (resp.len > 0 && json_get_bool(resp.data, "ok", false)) {
                out->append(resp.data, resp.len);
                resp.free_buf();
                text_val.free_buf();
                return;
            }
            resp.free_buf();
        }
    }

    // Fallback: standalone app_process as shell uid (2000) calling IClipboard via engine.dex (Android 8-17)
    // Copy engine.dex to /data/local/tmp/.cli_engine.dex (world-readable) since /data/adb is 0700 root-only.
    {
        struct stat st_src {}, st_dst {};
        const char *src_dex = "/data/adb/cli_anything/engine.dex";
        const char *dst_dex = "/data/local/tmp/.cli_engine.dex";
        if (stat(src_dex, &st_src) == 0 &&
            (stat(dst_dex, &st_dst) != 0 || st_src.st_mtime != st_dst.st_mtime || st_src.st_size != st_dst.st_size)) {
            int rc = system("cp -f /data/adb/cli_anything/engine.dex /data/local/tmp/.cli_engine.dex && chmod 0644 /data/local/tmp/.cli_engine.dex");
            (void)rc;
        }
    }
    StrBuf resp;
    resp.init(512);
    if (is_set) {
        const char *tmpf = "/data/local/tmp/_cli_clip_in.txt";
        int tfd = open(tmpf, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (tfd >= 0) {
            write_all(tfd, text_val.data, text_val.len);
            close(tfd);
        }
        popen_read_all("su 2000 sh -c 'CLASSPATH=/data/local/tmp/.cli_engine.dex app_process / com.deepline.cli_anything.CliAnythingEngine clip set < /data/local/tmp/_cli_clip_in.txt' 2>/dev/null",
                       &resp, 64 * 1024);
        unlink(tmpf);
    } else {
        popen_read_all("su 2000 sh -c 'CLASSPATH=/data/local/tmp/.cli_engine.dex app_process / com.deepline.cli_anything.CliAnythingEngine clip get' 2>/dev/null",
                       &resp, 64 * 1024);
    }
    text_val.free_buf();

    while (resp.len > 0 && (resp.data[resp.len - 1] == '\n' || resp.data[resp.len - 1] == '\r')) {
        resp.data[--resp.len] = '\0';
    }
    if (resp.len > 0 && resp.data[0] == '{') {
        out->append(resp.data, resp.len);
    } else {
        format_error(out, "clipboard bridge failed (ensure /data/adb/cli_anything/engine.dex is up to date)");
    }
    resp.free_buf();
}

// ============================================================================
// #4: System Layer (screen / wake / unlock) + Zero-Install uiautomator Cold Fallback (dump)
// ============================================================================
static void get_screen_flags(bool *awake_out, bool *locked_out) {
    *awake_out = false;
    *locked_out = false;
    StrBuf sb;
    sb.init(2048);
    popen_read_all("dumpsys power 2>/dev/null | grep -E 'mWakefulness=|Display Power: state='; dumpsys window 2>/dev/null | grep -E 'mShowingLockscreen=|isStatusBarKeyguard=|mDreamingLockscreen='",
                   &sb, 16384);
    if (sb.len > 0) {
        if (strstr(sb.data, "mWakefulness=Awake") != nullptr || strstr(sb.data, "state=ON") != nullptr) {
            *awake_out = true;
        }
        if (strstr(sb.data, "mShowingLockscreen=true") != nullptr ||
            strstr(sb.data, "isStatusBarKeyguard=true") != nullptr ||
            strstr(sb.data, "mDreamingLockscreen=true") != nullptr) {
            *locked_out = true;
        }
    }
    sb.free_buf();
}

static void handle_hub_screen(StrBuf *out) {
    bool awake = false, locked = false;
    get_screen_flags(&awake, &locked);
    g_uinput.query_screen_size();
    char fg[256]{};
    detect_foreground_pkg(fg, sizeof(fg));
    char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"ok\":true,\"_hub\":true,\"awake\":%s,\"locked\":%s,\"width\":%d,\"height\":%d,\"fg\":\"%s\"}",
             awake ? "true" : "false", locked ? "true" : "false", g_uinput.width, g_uinput.height, fg);
    out->append_str(buf);
}

static void handle_hub_wake(StrBuf *out) {
    bool awake = false, locked = false;
    get_screen_flags(&awake, &locked);
    if (!awake) {
        int rc = system("input keyevent 224 >/dev/null 2>&1");
        (void)rc;
        usleep(350000);
        get_screen_flags(&awake, &locked);
    }
    char buf[192];
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"_hub\":true,\"awake\":%s,\"locked\":%s}",
             awake ? "true" : "false", locked ? "true" : "false");
    out->append_str(buf);
}

static void handle_hub_unlock(const char *req, StrBuf *out) {
    char pin[64]{};
    json_get_string(req, "pin", pin, sizeof(pin));
    if (pin[0] && !is_safe_token(pin)) {
        format_error(out, "unlock: invalid characters in pin");
        return;
    }

    bool awake = false, locked = false;
    get_screen_flags(&awake, &locked);
    if (!awake) {
        int rc = system("input keyevent 224 >/dev/null 2>&1");
        (void)rc;
        usleep(450000);
        get_screen_flags(&awake, &locked);
    }

    if (locked) {
        g_uinput.query_screen_size();
        int sx = g_uinput.width / 2;
        int y1 = (g_uinput.height * 78) / 100;
        int y2 = (g_uinput.height * 22) / 100;
        if (!g_uinput.swipe_bezier(sx, y1, sx, y2, 240)) {
            char scmd[128];
            snprintf(scmd, sizeof(scmd), "input swipe %d %d %d %d 220 >/dev/null 2>&1", sx, y1, sx, y2);
            int rc = system(scmd);
            (void)rc;
        }
        usleep(450000);

        if (pin[0]) {
            char pcmd[160];
            snprintf(pcmd, sizeof(pcmd), "input text %s >/dev/null 2>&1; input keyevent 66 >/dev/null 2>&1", pin);
            int rc = system(pcmd);
            (void)rc;
            usleep(600000);
        }
        get_screen_flags(&awake, &locked);
    }

    char buf[192];
    snprintf(buf, sizeof(buf), "{\"ok\":%s,\"_hub\":true,\"awake\":%s,\"locked\":%s}",
             !locked ? "true" : "false", awake ? "true" : "false", locked ? "true" : "false");
    out->append_str(buf);
}

static bool xml_get_attr(const char *tag_start, const char *tag_end, const char *attr, char *out, size_t cap) {
    out[0] = '\0';
    char pat[64];
    snprintf(pat, sizeof(pat), " %s=\"", attr);
    size_t plen = strlen(pat);
    const char *p = tag_start;
    while (p + plen < tag_end) {
        if (memcmp(p, pat, plen) == 0) {
            p += plen;
            size_t i = 0;
            while (p < tag_end && *p != '"' && i + 1 < cap) {
                if (*p == '&') {
                    if (strncmp(p, "&quot;", 6) == 0)      { out[i++] = '"';  p += 6; continue; }
                    if (strncmp(p, "&amp;", 5) == 0)       { out[i++] = '&';  p += 5; continue; }
                    if (strncmp(p, "&lt;", 4) == 0)        { out[i++] = '<';  p += 4; continue; }
                    if (strncmp(p, "&gt;", 4) == 0)        { out[i++] = '>';  p += 4; continue; }
                    if (strncmp(p, "&apos;", 6) == 0)      { out[i++] = '\''; p += 6; continue; }
                    if (strncmp(p, "&#10;", 5) == 0)       { out[i++] = ' ';  p += 5; continue; }
                }
                out[i++] = *p++;
            }
            out[i] = '\0';
            return true;
        }
        ++p;
    }
    return false;
}

// Zero-install, zero-injection cold fallback for unscoped/non-restartable apps & system UI
static void handle_hub_dump(const char *req, StrBuf *out) {
    char filter[128]{};
    json_get_string(req, "filter", filter, sizeof(filter));
    bool include_all = json_get_bool(req, "all", false);

    const char *xml_path = "/data/local/tmp/_cli_ui_dump.xml";
    unlink(xml_path);
    int rc = system("uiautomator dump /data/local/tmp/_cli_ui_dump.xml >/dev/null 2>&1");
    (void)rc;

    int fd = open(xml_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        format_error(out, "uiautomator dump failed (screen may be off or idle timeout)");
        return;
    }
    StrBuf xml;
    xml.init(32768);
    char buf[4096];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        if (xml.len + static_cast<size_t>(n) > 1024 * 1024) break;
        xml.append(buf, static_cast<size_t>(n));
    }
    close(fd);
    unlink(xml_path);

    StrBuf nodes;
    nodes.init(8192);
    int count = 0;
    char top_pkg[192]{};

    const char *p = xml.data;
    while (p && *p && count < 180) {
        const char *ns = strstr(p, "<node ");
        if (!ns) break;
        const char *ne = strchr(ns, '>');
        if (!ne) break;
        p = ne + 1;

        char text[256]{}, desc[256]{}, rid[160]{}, cls[160]{}, pkg[160]{}, bounds[64]{};
        char clickable[16]{}, editable[16]{}, scrollable[16]{};
        xml_get_attr(ns, ne, "text", text, sizeof(text));
        xml_get_attr(ns, ne, "content-desc", desc, sizeof(desc));
        xml_get_attr(ns, ne, "resource-id", rid, sizeof(rid));
        xml_get_attr(ns, ne, "class", cls, sizeof(cls));
        xml_get_attr(ns, ne, "package", pkg, sizeof(pkg));
        xml_get_attr(ns, ne, "bounds", bounds, sizeof(bounds));
        xml_get_attr(ns, ne, "clickable", clickable, sizeof(clickable));
        xml_get_attr(ns, ne, "scrollable", scrollable, sizeof(scrollable));
        if (!top_pkg[0] && pkg[0]) snprintf(top_pkg, sizeof(top_pkg), "%s", pkg);

        int x1 = 0, y1 = 0, x2 = 0, y2 = 0;
        if (sscanf(bounds, "[%d,%d][%d,%d]", &x1, &y1, &x2, &y2) != 4 || x2 <= x1 || y2 <= y1) continue;

        bool is_click = (strcmp(clickable, "true") == 0);
        bool is_edit = (strstr(cls, "EditText") != nullptr);
        bool is_scroll = (strcmp(scrollable, "true") == 0);
        (void)editable;

        if (!include_all && !text[0] && !desc[0] && !is_edit && !(is_click && rid[0])) continue;
        if (filter[0] && !contains_ci(text, filter) && !contains_ci(desc, filter) && !contains_ci(rid, filter)) continue;

        // Shorten class and resource-id like CliAnythingEngine
        const char *short_cls = strrchr(cls, '.');
        short_cls = short_cls ? (short_cls + 1) : cls;
        const char *short_id = strstr(rid, ":id/");
        short_id = short_id ? (short_id + 4) : rid;

        count++;
        if (count > 1) nodes.append_ch(',');
        char head[128];
        snprintf(head, sizeof(head), "{\"ref\":\"@u%d\",\"cls\":", count);
        nodes.append_str(head);
        append_json_escaped_cstr(&nodes, short_cls);
        if (text[0]) { nodes.append_str(",\"text\":"); append_json_escaped_cstr(&nodes, text); }
        if (desc[0]) { nodes.append_str(",\"desc\":"); append_json_escaped_cstr(&nodes, desc); }
        if (short_id[0]) { nodes.append_str(",\"id\":"); append_json_escaped_cstr(&nodes, short_id); }
        if (is_click) nodes.append_str(",\"clickable\":true");
        if (is_edit) nodes.append_str(",\"editable\":true");
        if (is_scroll) nodes.append_str(",\"scrollable\":true");
        char bbuf[128];
        snprintf(bbuf, sizeof(bbuf), ",\"bounds\":[%d,%d,%d,%d],\"cx\":%d,\"cy\":%d}",
                 x1, y1, x2, y2, (x1 + x2) / 2, (y1 + y2) / 2);
        nodes.append_str(bbuf);
    }

    char head[320];
    snprintf(head, sizeof(head),
             "{\"ok\":true,\"_hub\":true,\"backend\":\"uiautomator-fallback\",\"pkg\":\"%s\",\"count\":%d,\"nodes\":[",
             top_pkg, count);
    out->append_str(head);
    if (nodes.len > 0) out->append(nodes.data, nodes.len);
    out->append_str("]}");

    xml.free_buf();
    nodes.free_buf();
}

// ============================================================================
// #1: Independent Browser CDP Direct Bridge (Chrome / Edge / Brave / Chromium)
// Abstract UNIX Socket + Native RFC 6455 WebSocket Client (zero external deps!)
// ============================================================================
static int list_devtools_sockets(char names[][128], int max_n) {
    FILE *fp = fopen("/proc/net/unix", "r");
    if (!fp) return 0;
    char line[512];
    int count = 0;
    while (fgets(line, sizeof(line), fp) && count < max_n) {
        const char *at = strchr(line, '@');
        if (!at) continue;
        const char *name = at + 1;
        if (strstr(name, "devtools_remote") == nullptr) continue;
        size_t len = strlen(name);
        while (len > 0 && (name[len - 1] == '\n' || name[len - 1] == '\r' || name[len - 1] == ' ')) --len;
        if (len == 0 || len >= 127) continue;
        bool dup = false;
        for (int i = 0; i < count; ++i) {
            if (strlen(names[i]) == len && memcmp(names[i], name, len) == 0) { dup = true; break; }
        }
        if (dup) continue;
        memcpy(names[count], name, len);
        names[count][len] = '\0';
        count++;
    }
    fclose(fp);
    return count;
}

static bool pick_devtools_socket(const char *preferred, char *out, size_t cap) {
    if (preferred && *preferred) {
        snprintf(out, cap, "%s", preferred[0] == '@' ? (preferred + 1) : preferred);
        return true;
    }
    char names[16][128]{};
    int n = list_devtools_sockets(names, 16);
    if (n <= 0) return false;
    // Prioritize standalone browsers over generic webview sockets
    const char *prios[] = {"chrome_devtools_remote", "emmx", "brave", "chrome"};
    for (int p = 0; p < 4; ++p) {
        for (int i = 0; i < n; ++i) {
            if (strstr(names[i], prios[p]) != nullptr) {
                snprintf(out, cap, "%s", names[i]);
                return true;
            }
        }
    }
    snprintf(out, cap, "%s", names[0]);
    return true;
}

static bool cdp_http_get(const char *sock_name, const char *path, StrBuf *body_out) {
    int fd = connect_abstract(sock_name, 4);
    if (fd < 0) return false;
    char req[512];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", path);
    if (!write_all(fd, req, static_cast<size_t>(n))) {
        close(fd);
        return false;
    }
    StrBuf raw;
    raw.init(4096);
    char buf[4096];
    for (;;) {
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) break;
        if (raw.len + static_cast<size_t>(r) > 512 * 1024) break;
        raw.append(buf, static_cast<size_t>(r));
    }
    close(fd);
    const char *sep = strstr(raw.data, "\r\n\r\n");
    if (!sep) {
        raw.free_buf();
        return false;
    }
    body_out->append_str(sep + 4);
    raw.free_buf();
    return true;
}

static bool ws_read_exact(int fd, uint8_t *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        ssize_t r = read(fd, buf + off, n - off);
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (r == 0) return false;
        off += static_cast<size_t>(r);
    }
    return true;
}

static bool ws_send_text(int fd, const char *payload, size_t len) {
    uint8_t hdr[14];
    size_t hlen = 0;
    hdr[hlen++] = 0x81; // FIN | text
    if (len < 126) {
        hdr[hlen++] = static_cast<uint8_t>(0x80 | len);
    } else if (len <= 65535) {
        hdr[hlen++] = static_cast<uint8_t>(0x80 | 126);
        hdr[hlen++] = static_cast<uint8_t>((len >> 8) & 0xFF);
        hdr[hlen++] = static_cast<uint8_t>(len & 0xFF);
    } else {
        hdr[hlen++] = static_cast<uint8_t>(0x80 | 127);
        for (int b = 7; b >= 0; --b) {
            hdr[hlen++] = static_cast<uint8_t>((static_cast<uint64_t>(len) >> (b * 8)) & 0xFF);
        }
    }
    uint32_t m = fast_rand();
    uint8_t mask[4] = {
        static_cast<uint8_t>(m & 0xFF),
        static_cast<uint8_t>((m >> 8) & 0xFF),
        static_cast<uint8_t>((m >> 16) & 0xFF),
        static_cast<uint8_t>((m >> 24) & 0xFF),
    };
    memcpy(hdr + hlen, mask, 4);
    hlen += 4;
    if (!write_all(fd, hdr, hlen)) return false;

    uint8_t *masked = static_cast<uint8_t *>(malloc(len));
    if (!masked) return false;
    for (size_t i = 0; i < len; ++i) {
        masked[i] = static_cast<uint8_t>(payload[i]) ^ mask[i & 3];
    }
    bool ok = write_all(fd, masked, len);
    free(masked);
    return ok;
}

static bool ws_recv_text(int fd, StrBuf *out) {
    for (;;) {
        uint8_t h2[2];
        if (!ws_read_exact(fd, h2, 2)) return false;
        bool fin = (h2[0] & 0x80) != 0;
        uint8_t opcode = h2[0] & 0x0F;
        bool masked = (h2[1] & 0x80) != 0;
        uint64_t plen = h2[1] & 0x7F;
        if (plen == 126) {
            uint8_t e2[2];
            if (!ws_read_exact(fd, e2, 2)) return false;
            plen = (static_cast<uint64_t>(e2[0]) << 8) | e2[1];
        } else if (plen == 127) {
            uint8_t e8[8];
            if (!ws_read_exact(fd, e8, 8)) return false;
            plen = 0;
            for (int i = 0; i < 8; ++i) plen = (plen << 8) | e8[i];
        }
        uint8_t mask[4]{};
        if (masked && !ws_read_exact(fd, mask, 4)) return false;
        if (plen > 2 * 1024 * 1024) return false;

        char *buf = static_cast<char *>(malloc(static_cast<size_t>(plen) + 1));
        if (!buf) return false;
        if (plen > 0 && !ws_read_exact(fd, reinterpret_cast<uint8_t *>(buf), static_cast<size_t>(plen))) {
            free(buf);
            return false;
        }
        if (masked) {
            for (size_t i = 0; i < plen; ++i) buf[i] ^= static_cast<char>(mask[i & 3]);
        }
        buf[plen] = '\0';

        if (opcode == 0x8) { free(buf); return false; } // Close
        if (opcode == 0x9) { free(buf); continue; }      // Ping (ignore)
        if (opcode == 0xA) { free(buf); continue; }      // Pong
        out->append(buf, static_cast<size_t>(plen));
        free(buf);
        if (fin) return true;
    }
}

static bool cdp_ws_call(const char *sock_name, const char *ws_path, const char *cdp_json, StrBuf *resp_out) {
    int fd = connect_abstract(sock_name, 8);
    if (fd < 0) return false;

    char req[768];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\n"
                     "Host: localhost\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                     "Sec-WebSocket-Version: 13\r\n\r\n",
                     ws_path);
    if (!write_all(fd, req, static_cast<size_t>(n))) {
        close(fd);
        return false;
    }

    // Read HTTP 101 Switching Protocols response header byte-by-byte so we don't over-read WS frame bytes
    char hdr[1024];
    size_t hlen = 0;
    bool got_end = false;
    while (hlen + 1 < sizeof(hdr)) {
        char c = 0;
        ssize_t r = read(fd, &c, 1);
        if (r <= 0) break;
        hdr[hlen++] = c;
        hdr[hlen] = '\0';
        if (hlen >= 4 && memcmp(hdr + hlen - 4, "\r\n\r\n", 4) == 0) {
            got_end = true;
            break;
        }
    }
    if (!got_end || strstr(hdr, " 101 ") == nullptr) {
        close(fd);
        return false;
    }

    if (!ws_send_text(fd, cdp_json, strlen(cdp_json))) {
        close(fd);
        return false;
    }

    // Read frames until we see our command response {"id":1,...}
    for (int tries = 0; tries < 24; ++tries) {
        StrBuf msg;
        msg.init(1024);
        if (!ws_recv_text(fd, &msg)) {
            msg.free_buf();
            break;
        }
        int id = 0;
        if (json_get_int(msg.data, "id", &id) && id == 1) {
            resp_out->append(msg.data, msg.len);
            msg.free_buf();
            close(fd);
            return true;
        }
        msg.free_buf();
    }
    close(fd);
    return false;
}

static bool extract_tab_ws_path(const char *tabs_json, int tab_idx, char *ws_path_out, size_t cap,
                                char *url_out, size_t url_cap) {
    ws_path_out[0] = '\0';
    if (url_out) url_out[0] = '\0';
    const char *p = tabs_json;
    int page_idx = 0;
    while (*p) {
        while (*p && *p != '{') ++p;
        if (*p != '{') break;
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
        size_t len = static_cast<size_t>(p - start);
        char *obj = static_cast<char *>(malloc(len + 1));
        if (!obj) return false;
        memcpy(obj, start, len);
        obj[len] = '\0';

        char tp[32]{}, ws_url[256]{}, pg_url[256]{};
        json_get_string(obj, "type", tp, sizeof(tp));
        json_get_string(obj, "webSocketDebuggerUrl", ws_url, sizeof(ws_url));
        json_get_string(obj, "url", pg_url, sizeof(pg_url));
        free(obj);

        if (strcmp(tp, "page") == 0 && ws_url[0]) {
            if (page_idx == tab_idx) {
                const char *slash = strstr(ws_url, "/devtools/");
                snprintf(ws_path_out, cap, "%s", slash ? slash : ws_url);
                if (url_out) snprintf(url_out, url_cap, "%s", pg_url);
                return true;
            }
            page_idx++;
        }
    }
    return false;
}

static void handle_hub_cdp(const char *req, StrBuf *out) {
    char action[32]{};
    if (!json_get_string(req, "action", action, sizeof(action))) snprintf(action, sizeof(action), "list");

    if (strcmp(action, "sockets") == 0) {
        char names[16][128]{};
        int n = list_devtools_sockets(names, 16);
        out->append_str("{\"ok\":true,\"_hub\":true,\"sockets\":[");
        for (int i = 0; i < n; ++i) {
            if (i > 0) out->append_ch(',');
            char full[140];
            snprintf(full, sizeof(full), "@%s", names[i]);
            append_json_escaped_cstr(out, full);
        }
        out->append_str("]}");
        return;
    }

    char pref_sock[128]{}, sock[128]{};
    json_get_string(req, "socket", pref_sock, sizeof(pref_sock));
    if (!pick_devtools_socket(pref_sock, sock, sizeof(sock))) {
        format_error(out, "No active *_devtools_remote* browser socket found (open Chrome/Edge/Brave first)");
        return;
    }

    StrBuf tabs;
    tabs.init(4096);
    if (!cdp_http_get(sock, "/json", &tabs) || tabs.len == 0) {
        tabs.free_buf();
        format_error(out, "Failed to query /json from browser DevTools socket");
        return;
    }

    if (strcmp(action, "list") == 0) {
        out->append_str("{\"ok\":true,\"_hub\":true,\"socket\":\"@");
        out->append_str(sock);
        out->append_str("\",\"tabs\":");
        out->append(tabs.data, tabs.len);
        out->append_ch('}');
        tabs.free_buf();
        return;
    }

    int tab_idx = 0;
    json_get_int(req, "tab", &tab_idx);
    char ws_path[256]{}, pg_url[256]{};
    if (!extract_tab_ws_path(tabs.data, tab_idx, ws_path, sizeof(ws_path), pg_url, sizeof(pg_url))) {
        tabs.free_buf();
        format_error(out, "Requested browser tab index not found");
        return;
    }
    tabs.free_buf();

    StrBuf cdp_req;
    cdp_req.init(1024);

    if (strcmp(action, "nav") == 0) {
        char url[512]{};
        if (!json_get_string(req, "url", url, sizeof(url))) {
            cdp_req.free_buf();
            format_error(out, "cdp nav requires 'url'");
            return;
        }
        cdp_req.append_str("{\"id\":1,\"method\":\"Page.navigate\",\"params\":{\"url\":");
        append_json_escaped_cstr(&cdp_req, url);
        cdp_req.append_str("}}");
    } else {
        StrBuf js_expr;
        js_expr.init(1024);
        if (strcmp(action, "dom") == 0) {
            js_expr.append_str(
                "JSON.stringify(Array.from(document.querySelectorAll('a,button,input,textarea,select,[role=button]'))"
                ".map((e,i)=>{const r=e.getBoundingClientRect();return {i,tag:e.tagName.toLowerCase(),"
                "text:(e.innerText||e.value||e.placeholder||e.getAttribute('aria-label')||'').trim().slice(0,60),"
                "id:e.id||'',x:Math.round(r.left+r.width/2),y:Math.round(r.top+r.height/2),w:Math.round(r.width),h:Math.round(r.height)};})"
                ".filter(o=>o.w>0&&o.h>0&&(o.text||o.id||o.tag==='input')).slice(0,80))");
        } else {
            const char *jp = json_find_top_key(req, "js");
            if (!jp || *jp != '"') {
                js_expr.free_buf();
                cdp_req.free_buf();
                format_error(out, "cdp eval requires 'js'");
                return;
            }
            ++jp;
            while (*jp && *jp != '"') {
                if (*jp == '\\' && jp[1]) {
                    ++jp;
                    if (*jp == 'n') js_expr.append_ch('\n');
                    else if (*jp == 'r') js_expr.append_ch('\r');
                    else if (*jp == 't') js_expr.append_ch('\t');
                    else js_expr.append_ch(*jp);
                    ++jp;
                } else {
                    js_expr.append_ch(*jp++);
                }
            }
        }
        cdp_req.append_str("{\"id\":1,\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":");
        append_json_escaped(&cdp_req, js_expr.data, js_expr.len);
        cdp_req.append_str(",\"returnByValue\":true,\"awaitPromise\":true}}");
        js_expr.free_buf();
    }

    StrBuf ws_resp;
    ws_resp.init(2048);
    bool ok = cdp_ws_call(sock, ws_path, cdp_req.data, &ws_resp);
    cdp_req.free_buf();
    if (!ok) {
        ws_resp.free_buf();
        format_error(out, "CDP WebSocket call failed or timed out");
        return;
    }

    out->append_str("{\"ok\":true,\"_hub\":true,\"socket\":\"@");
    out->append_str(sock);
    out->append_str("\",\"url\":");
    append_json_escaped_cstr(out, pg_url);
    out->append_str(",\"cdp\":");
    out->append(ws_resp.data, ws_resp.len);
    out->append_ch('}');
    ws_resp.free_buf();
}

// ============================================================================
// #3: Ultra-Fast RAW Screen Capture -> Downsampled / 1:1 Cropped 24-bit BMP
// Optional --crop x1,y1,x2,y2 (1:1 native optical zoom) + --grid (0..1000 ruler)
// Zero PNG/H.264 compression overhead; directly readable by libmtmd/stb_image.
// ============================================================================
static inline void bmp_blend_px(uint8_t *buf, uint32_t dw, uint32_t dh, uint32_t stride,
                                int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t alpha) {
    if (x < 0 || y < 0 || static_cast<uint32_t>(x) >= dw || static_cast<uint32_t>(y) >= dh) return;
    uint8_t *p = buf + static_cast<size_t>(dh - 1u - static_cast<uint32_t>(y)) * stride + static_cast<size_t>(x) * 3u;
    uint32_t a = alpha;
    uint32_t inv = 255u - a;
    p[0] = static_cast<uint8_t>((p[0] * inv + b * a) / 255u);
    p[1] = static_cast<uint8_t>((p[1] * inv + g * a) / 255u);
    p[2] = static_cast<uint8_t>((p[2] * inv + r * a) / 255u);
}

static void bmp_draw_digit_5x7(uint8_t *buf, uint32_t dw, uint32_t dh, uint32_t stride,
                               int x0, int y0, int digit, int scale,
                               uint8_t r, uint8_t g, uint8_t b) {
    static const uint8_t kFont[10][7] = {
        {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, // 0
        {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, // 1
        {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}, // 2
        {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}, // 3
        {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, // 4
        {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}, // 5
        {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, // 6
        {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, // 7
        {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, // 8
        {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}, // 9
    };
    if (digit < 0 || digit > 9) return;
    for (int row = 0; row < 7; ++row) {
        uint8_t bits = kFont[digit][row];
        for (int col = 0; col < 5; ++col) {
            if (bits & (1u << (4 - col))) {
                for (int sy = 0; sy < scale; ++sy) {
                    for (int sx = 0; sx < scale; ++sx) {
                        bmp_blend_px(buf, dw, dh, stride, x0 + col * scale + sx, y0 + row * scale + sy, r, g, b, 255);
                    }
                }
            }
        }
    }
}

static void bmp_draw_label_num(uint8_t *buf, uint32_t dw, uint32_t dh, uint32_t stride,
                               int x0, int y0, int val, int scale,
                               uint8_t r, uint8_t g, uint8_t b) {
    char s[12];
    int len = snprintf(s, sizeof(s), "%d", val);
    if (len <= 0) return;
    int pad = scale + 1;
    int tw = len * 6 * scale - scale;
    int th = 7 * scale;
    int bx0 = x0 - pad, by0 = y0 - pad;
    int bx1 = x0 + tw + pad, by1 = y0 + th + pad;
    for (int y = by0; y <= by1; ++y) {
        for (int x = bx0; x <= bx1; ++x) {
            bmp_blend_px(buf, dw, dh, stride, x, y, 0, 0, 0, 190);
        }
    }
    for (int i = 0; i < len; ++i) {
        if (s[i] >= '0' && s[i] <= '9') {
            bmp_draw_digit_5x7(buf, dw, dh, stride, x0 + i * 6 * scale, y0, s[i] - '0', scale, r, g, b);
        }
    }
}

static void bmp_draw_coord_grid(uint8_t *buf, uint32_t dw, uint32_t dh, uint32_t stride) {
    int scale = (dw >= 500 || dh >= 900) ? 2 : 1;
    // Draw horizontal lines (Y = 100..900) & right-edge labels (avoids covering left-aligned text)
    for (int v = 100; v <= 900; v += 100) {
        int y = static_cast<int>((static_cast<uint64_t>(v) * dh) / 1000u);
        bool major = (v % 200 == 0);
        for (uint32_t x = 0; x < dw; ++x) {
            if (!major && ((x / 3u) & 1u)) continue; // dashed minor line
            bmp_blend_px(buf, dw, dh, stride, static_cast<int>(x), y,
                         major ? 0 : 255, major ? 255 : 220, major ? 255 : 0, major ? 120 : 75);
        }
        int lbl_w = 3 * 6 * scale + 2 * (scale + 1);
        int lx = static_cast<int>(dw) - lbl_w - 2;
        int ly = y - (7 * scale) / 2;
        if (ly < 2) ly = 2;
        if (ly + 7 * scale + 2 >= static_cast<int>(dh)) ly = static_cast<int>(dh) - 7 * scale - 3;
        bmp_draw_label_num(buf, dw, dh, stride, lx, ly, v, scale,
                           major ? 0 : 255, major ? 255 : 230, major ? 255 : 40);
    }
    // Draw vertical lines (X = 100..900) & top-edge labels at 200/400/600/800
    for (int v = 100; v <= 900; v += 100) {
        int x = static_cast<int>((static_cast<uint64_t>(v) * dw) / 1000u);
        bool major = (v % 200 == 0);
        for (uint32_t y = 0; y < dh; ++y) {
            if (!major && ((y / 3u) & 1u)) continue;
            bmp_blend_px(buf, dw, dh, stride, x, static_cast<int>(y),
                         major ? 0 : 255, major ? 255 : 220, major ? 255 : 0, major ? 120 : 75);
        }
        if (major) {
            int tw = 3 * 6 * scale - scale;
            int lx = x - tw / 2;
            if (lx < 3) lx = 3;
            if (lx + tw + 3 >= static_cast<int>(dw)) lx = static_cast<int>(dw) - tw - 4;
            bmp_draw_label_num(buf, dw, dh, stride, lx, 4, v, scale, 0, 255, 255);
        }
    }
}

static void handle_hub_cap(const char *req, StrBuf *out) {
    char out_path[256]{};
    if (!json_get_string(req, "path", out_path, sizeof(out_path))) {
        snprintf(out_path, sizeof(out_path), "/data/local/tmp/cli_cap.bmp");
    }
    int max_dim = 0;
    bool has_max_dim = json_get_int(req, "maxDim", &max_dim);
    bool draw_grid = json_get_bool(req, "grid", false);

    // Optional crop: "x1,y1,x2,y2"
    char crop_str[96]{};
    bool has_crop = false;
    int cx1 = 0, cy1 = 0, cx2 = 0, cy2 = 0;
    if (json_get_string(req, "crop", crop_str, sizeof(crop_str)) && crop_str[0]) {
        if (sscanf(crop_str, "%d,%d,%d,%d", &cx1, &cy1, &cx2, &cy2) == 4) {
            has_crop = true;
        }
    }

    struct timeval t0 {}, t1 {};
    gettimeofday(&t0, nullptr);

    FILE *fp = popen("screencap 2>/dev/null", "r");
    if (!fp) {
        format_error(out, "cap: failed to invoke screencap");
        return;
    }

    uint32_t hdr[4]{};
    if (fread(hdr, 4, 3, fp) != 3) {
        pclose(fp);
        format_error(out, "cap: failed to read screencap RAW header");
        return;
    }
    uint32_t w = hdr[0];
    uint32_t h = hdr[1];
    uint32_t fmt = hdr[2];
    if (w < 64 || w > 8192 || h < 64 || h > 8192) {
        pclose(fp);
        format_error(out, "cap: invalid screencap RAW dimensions");
        return;
    }

    // Android 10+ screencap writes a 4th uint32 (colorspace); detect by peeking/reading remaining bytes
    size_t pixel_bytes = static_cast<size_t>(w) * static_cast<size_t>(h) * 4u;
    uint8_t *raw_buf = static_cast<uint8_t *>(malloc(pixel_bytes + 16));
    if (!raw_buf) {
        pclose(fp);
        format_error(out, "cap: OOM allocating RAW buffer");
        return;
    }
    size_t got = 0;
    while (got < pixel_bytes + 4) {
        size_t n = fread(raw_buf + got, 1, (pixel_bytes + 4) - got, fp);
        if (n == 0) break;
        got += n;
    }
    pclose(fp);

    if (got < pixel_bytes) {
        free(raw_buf);
        format_error(out, "cap: truncated screencap RAW stream");
        return;
    }
    const uint8_t *rgba = (got >= pixel_bytes + 4) ? (raw_buf + 4) : raw_buf;

    // Resolve source ROI (full screen or clamped 1:1 native crop)
    uint32_t rx0 = 0, ry0 = 0, rw = w, rh = h;
    if (has_crop) {
        if (cx1 < 0) cx1 = 0;
        if (cy1 < 0) cy1 = 0;
        if (cx2 > static_cast<int>(w)) cx2 = static_cast<int>(w);
        if (cy2 > static_cast<int>(h)) cy2 = static_cast<int>(h);
        if (cx2 - cx1 >= 16 && cy2 - cy1 >= 16) {
            rx0 = static_cast<uint32_t>(cx1);
            ry0 = static_cast<uint32_t>(cy1);
            rw  = static_cast<uint32_t>(cx2 - cx1);
            rh  = static_cast<uint32_t>(cy2 - cy1);
        } else {
            has_crop = false;
        }
    }

    // When --crop is set without explicit maxDim, preserve 1:1 native resolution!
    if (!has_max_dim) {
        max_dim = has_crop ? static_cast<int>((rw > rh) ? rw : rh) : 960;
    }
    if (max_dim < 160) max_dim = 160;
    if (max_dim > 3200) max_dim = 3200;

    uint32_t long_edge = (rw > rh) ? rw : rh;
    uint32_t dw = rw, dh = rh;
    if (long_edge > static_cast<uint32_t>(max_dim)) {
        dw = (rw * static_cast<uint32_t>(max_dim)) / long_edge;
        dh = (rh * static_cast<uint32_t>(max_dim)) / long_edge;
        if (dw < 16) dw = 16;
        if (dh < 16) dh = 16;
    }

    // Write standard 24-bit bottom-up BMP (universally supported by stb_image/libmtmd/PIL/Android)
    uint32_t row_stride = ((dw * 3u) + 3u) & ~3u;
    uint32_t img_size = row_stride * dh;
    uint32_t file_size = 54u + img_size;

    uint8_t bmp_hdr[54]{};
    bmp_hdr[0] = 'B'; bmp_hdr[1] = 'M';
    memcpy(bmp_hdr + 2, &file_size, 4);
    uint32_t px_off = 54;
    memcpy(bmp_hdr + 10, &px_off, 4);
    uint32_t dib_sz = 40;
    memcpy(bmp_hdr + 14, &dib_sz, 4);
    int32_t bw = static_cast<int32_t>(dw);
    int32_t bh = static_cast<int32_t>(dh); // positive biHeight = standard bottom-up BMP
    uint16_t planes = 1, bpp = 24;
    memcpy(bmp_hdr + 18, &bw, 4);
    memcpy(bmp_hdr + 22, &bh, 4);
    memcpy(bmp_hdr + 26, &planes, 2);
    memcpy(bmp_hdr + 28, &bpp, 2);
    memcpy(bmp_hdr + 34, &img_size, 4);

    uint8_t *out_pixels = static_cast<uint8_t *>(malloc(img_size));
    if (!out_pixels) {
        free(raw_buf);
        format_error(out, "cap: OOM allocating BMP buffer");
        return;
    }
    memset(out_pixels, 0, img_size);

    for (uint32_t y = 0; y < dh; ++y) {
        uint32_t sy = ry0 + (y * rh) / dh;
        const uint8_t *src_row = rgba + static_cast<size_t>(sy) * w * 4u;
        uint8_t *dst_row = out_pixels + static_cast<size_t>(dh - 1u - y) * row_stride;
        for (uint32_t x = 0; x < dw; ++x) {
            uint32_t sx = rx0 + (x * rw) / dw;
            const uint8_t *px = src_row + sx * 4u;
            // BMP stores BGR
            dst_row[x * 3 + 0] = px[2];
            dst_row[x * 3 + 1] = px[1];
            dst_row[x * 3 + 2] = px[0];
        }
    }
    free(raw_buf);

    if (draw_grid) {
        bmp_draw_coord_grid(out_pixels, dw, dh, row_stride);
    }

    int ofd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (ofd < 0) {
        free(out_pixels);
        format_error(out, "cap: cannot open output path for writing");
        return;
    }
    bool w_ok = write_all(ofd, bmp_hdr, 54) && write_all(ofd, out_pixels, img_size);
    close(ofd);
    free(out_pixels);
    if (!w_ok) {
        format_error(out, "cap: failed writing BMP output");
        return;
    }

    gettimeofday(&t1, nullptr);
    long elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_usec - t0.tv_usec) / 1000L;

    char resp[512];
    snprintf(resp, sizeof(resp), "{\"ok\":true,\"_hub\":true,\"path\":");
    out->append_str(resp);
    append_json_escaped_cstr(out, out_path);
    snprintf(resp, sizeof(resp),
             ",\"srcWidth\":%u,\"srcHeight\":%u,\"crop\":[%u,%u,%u,%u],\"width\":%u,\"height\":%u,"
             "\"grid\":%s,\"format\":%u,\"bytes\":%u,\"capMs\":%ld}",
             w, h, rx0, ry0, rx0 + rw, ry0 + rh, dw, dh,
             draw_grid ? "true" : "false", fmt, file_size, elapsed_ms);
    out->append_str(resp);
}
