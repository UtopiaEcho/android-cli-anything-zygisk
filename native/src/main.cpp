#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "zygisk.hpp"

#define LOG_TAG "CliAnythingZygisk"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace {

constexpr const char *kScopePath = "/data/adb/cli_anything/scope.txt";
constexpr const char *kDexPath = "/data/adb/cli_anything/engine.dex";
constexpr const char *kEntryClass = "com.deepline.cli_anything.CliAnythingEngine";
constexpr uint32_t kMaxPkgLen = 255;
constexpr uint32_t kMaxDexBytes = 4u * 1024u * 1024u;

bool read_exact(int fd, void *buf, size_t len) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    size_t done = 0;
    while (done < len) {
        ssize_t n = read(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
}

bool write_exact(int fd, const void *buf, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(buf);
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        done += static_cast<size_t>(n);
    }
    return true;
}

bool read_file_all(const char *path, uint8_t **out_buf, uint32_t *out_len, uint32_t max_bytes) {
    *out_buf = nullptr;
    *out_len = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    struct stat st {};
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || static_cast<uint64_t>(st.st_size) > max_bytes) {
        close(fd);
        return false;
    }

    uint32_t sz = static_cast<uint32_t>(st.st_size);
    uint8_t *buf = static_cast<uint8_t *>(malloc(sz + 1));
    if (!buf) {
        close(fd);
        return false;
    }

    if (!read_exact(fd, buf, sz)) {
        free(buf);
        close(fd);
        return false;
    }
    buf[sz] = 0;
    close(fd);
    *out_buf = buf;
    *out_len = sz;
    return true;
}

bool is_pkg_in_scope(const char *pkg) {
    uint8_t *raw = nullptr;
    uint32_t sz = 0;
    if (!read_file_all(kScopePath, &raw, &sz, 256u * 1024u)) {
        return false;
    }

    bool matched = false;
    char *p = reinterpret_cast<char *>(raw);
    char *end = p + sz;
    while (p < end) {
        char *nl = static_cast<char *>(memchr(p, '\n', static_cast<size_t>(end - p)));
        char *line_end = nl ? nl : end;

        // Trim leading whitespace
        while (p < line_end && (*p == ' ' || *p == '\t' || *p == '\r')) ++p;
        // Trim trailing whitespace
        char *t = line_end;
        while (t > p && (t[-1] == ' ' || t[-1] == '\t' || t[-1] == '\r')) --t;

        size_t line_len = static_cast<size_t>(t - p);
        if (line_len > 0 && p[0] != '#') {
            if (strlen(pkg) == line_len && memcmp(p, pkg, line_len) == 0) {
                matched = true;
                break;
            }
        }
        if (!nl) break;
        p = nl + 1;
    }

    free(raw);
    return matched;
}

void companion_handler(int client_fd) {
    uint32_t pkg_len = 0;
    if (!read_exact(client_fd, &pkg_len, sizeof(pkg_len)) || pkg_len == 0 || pkg_len > kMaxPkgLen) {
        uint32_t zero = 0;
        write_exact(client_fd, &zero, sizeof(zero));
        return;
    }

    char pkg[kMaxPkgLen + 1];
    if (!read_exact(client_fd, pkg, pkg_len)) {
        return;
    }
    pkg[pkg_len] = '\0';

    if (!is_pkg_in_scope(pkg)) {
        uint32_t zero = 0;
        write_exact(client_fd, &zero, sizeof(zero));
        return;
    }

    uint8_t *dex_buf = nullptr;
    uint32_t dex_len = 0;
    if (!read_file_all(kDexPath, &dex_buf, &dex_len, kMaxDexBytes)) {
        LOGE("Companion failed to read %s for %s", kDexPath, pkg);
        uint32_t zero = 0;
        write_exact(client_fd, &zero, sizeof(zero));
        return;
    }

    if (write_exact(client_fd, &dex_len, sizeof(dex_len))) {
        write_exact(client_fd, dex_buf, dex_len);
    }
    free(dex_buf);
}

bool check_and_clear_jni_exc(JNIEnv *env, const char *step) {
    if (env->ExceptionCheck()) {
        LOGE("JNI exception at step: %s", step);
        env->ExceptionClear();
        return true;
    }
    return false;
}

class CliAnythingZygisk final : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api *api, JNIEnv *env) override {
        api_ = api;
        env_ = env;
        pkg_[0] = '\0';
        dex_buf_ = nullptr;
        dex_len_ = 0;
    }

    void preServerSpecialize(zygisk::ServerSpecializeArgs *) override {
        // Never touch system_server; unload immediately to eliminate bootloop risk.
        api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
    }

    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        if (!args || !args->nice_name) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        if (args->is_child_zygote && *args->is_child_zygote) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        const char *nice = env_->GetStringUTFChars(args->nice_name, nullptr);
        if (!nice) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        size_t nlen = strlen(nice);
        if (nlen == 0 || nlen > kMaxPkgLen) {
            env_->ReleaseStringUTFChars(args->nice_name, nice);
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }
        memcpy(pkg_, nice, nlen + 1);
        env_->ReleaseStringUTFChars(args->nice_name, nice);

        // connectCompanion() is ONLY permitted in preAppSpecialize (SELinux blocks it afterwards).
        int fd = api_->connectCompanion();
        if (fd < 0) {
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        uint32_t send_len = static_cast<uint32_t>(nlen);
        uint32_t resp_dex_len = 0;
        bool ok = write_exact(fd, &send_len, sizeof(send_len)) &&
                  write_exact(fd, pkg_, send_len) &&
                  read_exact(fd, &resp_dex_len, sizeof(resp_dex_len));

        if (!ok || resp_dex_len == 0 || resp_dex_len > kMaxDexBytes) {
            close(fd);
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        uint8_t *buf = static_cast<uint8_t *>(malloc(resp_dex_len));
        if (!buf) {
            close(fd);
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        bool dex_ok = read_exact(fd, buf, resp_dex_len);
        // Always close companion fd immediately so /proc/self/fd has zero leakage.
        close(fd);

        if (!dex_ok) {
            free(buf);
            api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);
            return;
        }

        dex_buf_ = buf;
        dex_len_ = resp_dex_len;
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs *) override {
        // Zero native threads & zero native hooks => safe to self-dlclose EVEN in target apps!
        api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY);

        if (!dex_buf_ || dex_len_ == 0) {
            return;
        }

        // 1. Transfer DEX bytes into a Java-managed byte[] (never dangling NewDirectByteBuffer).
        jbyteArray jbytes = env_->NewByteArray(static_cast<jsize>(dex_len_));
        if (!jbytes || check_and_clear_jni_exc(env_, "NewByteArray")) {
            release_dex_buf();
            return;
        }
        env_->SetByteArrayRegion(jbytes, 0, static_cast<jsize>(dex_len_), reinterpret_cast<const jbyte *>(dex_buf_));
        release_dex_buf();
        if (check_and_clear_jni_exc(env_, "SetByteArrayRegion")) {
            env_->DeleteLocalRef(jbytes);
            return;
        }

        // 2. Wrap into java.nio.ByteBuffer via ByteBuffer.wrap(byte[]).
        jclass bb_cls = env_->FindClass("java/nio/ByteBuffer");
        jmethodID bb_wrap = bb_cls ? env_->GetStaticMethodID(bb_cls, "wrap", "([B)Ljava/nio/ByteBuffer;") : nullptr;
        jobject jbuf = (bb_cls && bb_wrap) ? env_->CallStaticObjectMethod(bb_cls, bb_wrap, jbytes) : nullptr;
        env_->DeleteLocalRef(jbytes);
        if (bb_cls) env_->DeleteLocalRef(bb_cls);
        if (!jbuf || check_and_clear_jni_exc(env_, "ByteBuffer.wrap")) {
            if (jbuf) env_->DeleteLocalRef(jbuf);
            return;
        }

        // 3. Obtain parent ClassLoader (ClassLoader.getSystemClassLoader()).
        jclass cl_cls = env_->FindClass("java/lang/ClassLoader");
        jmethodID get_sys_cl = cl_cls ? env_->GetStaticMethodID(cl_cls, "getSystemClassLoader", "()Ljava/lang/ClassLoader;") : nullptr;
        jobject parent_cl = (cl_cls && get_sys_cl) ? env_->CallStaticObjectMethod(cl_cls, get_sys_cl) : nullptr;
        if (cl_cls) env_->DeleteLocalRef(cl_cls);
        if (check_and_clear_jni_exc(env_, "getSystemClassLoader")) {
            env_->DeleteLocalRef(jbuf);
            if (parent_cl) env_->DeleteLocalRef(parent_cl);
            return;
        }

        // 4. Load DEX purely in memory via public API InMemoryDexClassLoader(ByteBuffer, ClassLoader).
        jclass mem_cl_cls = env_->FindClass("dalvik/system/InMemoryDexClassLoader");
        jmethodID mem_cl_ctor = mem_cl_cls ? env_->GetMethodID(mem_cl_cls, "<init>", "(Ljava/nio/ByteBuffer;Ljava/lang/ClassLoader;)V") : nullptr;
        jobject mem_cl = (mem_cl_cls && mem_cl_ctor) ? env_->NewObject(mem_cl_cls, mem_cl_ctor, jbuf, parent_cl) : nullptr;
        env_->DeleteLocalRef(jbuf);
        if (parent_cl) env_->DeleteLocalRef(parent_cl);
        if (!mem_cl || check_and_clear_jni_exc(env_, "InMemoryDexClassLoader.<init>")) {
            if (mem_cl_cls) env_->DeleteLocalRef(mem_cl_cls);
            if (mem_cl) env_->DeleteLocalRef(mem_cl);
            return;
        }

        // 5. Load CliAnythingEngine and arm its pure-Java ActivityThread watcher.
        jmethodID load_cls = env_->GetMethodID(mem_cl_cls, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
        env_->DeleteLocalRef(mem_cl_cls);
        jstring jcls_name = env_->NewStringUTF(kEntryClass);
        jclass engine_cls = (load_cls && jcls_name)
                                ? static_cast<jclass>(env_->CallObjectMethod(mem_cl, load_cls, jcls_name))
                                : nullptr;
        if (jcls_name) env_->DeleteLocalRef(jcls_name);
        env_->DeleteLocalRef(mem_cl);
        if (!engine_cls || check_and_clear_jni_exc(env_, "loadClass")) {
            if (engine_cls) env_->DeleteLocalRef(engine_cls);
            return;
        }

        jmethodID arm_mid = env_->GetStaticMethodID(engine_cls, "arm", "(Ljava/lang/String;)V");
        jstring jpkg = env_->NewStringUTF(pkg_);
        if (arm_mid && jpkg) {
            env_->CallStaticVoidMethod(engine_cls, arm_mid, jpkg);
        }
        if (jpkg) env_->DeleteLocalRef(jpkg);
        env_->DeleteLocalRef(engine_cls);
        if (!check_and_clear_jni_exc(env_, "CliAnythingEngine.arm")) {
            LOGI("Armed in-memory CLI-Anything v3 engine for %s; self-unmapping .so", pkg_);
        }
    }

private:
    void release_dex_buf() {
        if (dex_buf_) {
            free(dex_buf_);
            dex_buf_ = nullptr;
            dex_len_ = 0;
        }
    }

    zygisk::Api *api_ = nullptr;
    JNIEnv *env_ = nullptr;
    char pkg_[kMaxPkgLen + 1]{};
    uint8_t *dex_buf_ = nullptr;
    uint32_t dex_len_ = 0;
};

}  // namespace

REGISTER_ZYGISK_MODULE(CliAnythingZygisk)
REGISTER_ZYGISK_COMPANION(companion_handler)
