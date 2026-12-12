#!/usr/bin/env python3
"""
Cross-platform builder for Android CLI-Anything (Zygisk v3.1.0).
Compiles:
  1. engine/src/.../CliAnythingEngine.java -> dist/engine.dex (zero Xposed deps)
  2. native/src/main.cpp -> zygisk/arm64-v8a.so + zygisk/armeabi-v7a.so (zero libc++_shared, 16KB aligned)
  3. native/src/hub_daemon.cpp -> bin/cli_anythingd (on-device auto-thaw root hub, zero libc++_shared)
  4. Packages Magisk / KernelSU / SukiSU-Ultra / APatch installable ZIP -> dist/cli_anything_zygisk-v3.1.0.zip
"""
import glob
import os
import platform
import shutil
import subprocess
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(ROOT, "build")
DIST = os.path.join(ROOT, "dist")
VERSION = "v3.5.1"
MODID = "cli_anything_zygisk"
IS_WIN = platform.system() == "Windows"


def run(cmd, **kwargs):
    print(">>", " ".join(cmd), flush=True)
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace", **kwargs)
    if p.stdout.strip():
        print(p.stdout.strip(), flush=True)
    if p.stderr.strip():
        print(p.stderr.strip(), flush=True)
    if p.returncode != 0:
        sys.exit(p.returncode)
    return p.stdout


def find_sdk_root():
    for env in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
        v = os.environ.get(env)
        if v and os.path.isdir(v):
            return v
    for cand in (r"C:\Android\sdk", os.path.expanduser("~/Android/Sdk"), "/usr/local/lib/android/sdk"):
        if os.path.isdir(cand):
            return cand
    return None


def find_android_jar(sdk_root):
    if sdk_root:
        plats = sorted(glob.glob(os.path.join(sdk_root, "platforms", "android-*", "android.jar")), reverse=True)
        if plats:
            return plats[0]
    if os.path.isfile(r"C:\apktool\android.jar"):
        return r"C:\apktool\android.jar"
    raise FileNotFoundError("android.jar not found; set ANDROID_HOME or install Android SDK platform")


def find_d8(sdk_root):
    exe = "d8.bat" if IS_WIN else "d8"
    if sdk_root:
        cands = sorted(glob.glob(os.path.join(sdk_root, "build-tools", "*", exe)), reverse=True)
        if cands:
            return cands[0]
    found = shutil.which(exe) or shutil.which("d8")
    if found:
        return found
    raise FileNotFoundError("d8 not found; install Android SDK build-tools")


def find_ndk_bin(sdk_root):
    host_tag = "windows-x86_64" if IS_WIN else ("darwin-x86_64" if platform.system() == "Darwin" else "linux-x86_64")
    roots = []
    for env in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "NDK_HOME"):
        v = os.environ.get(env)
        if v and os.path.isdir(v):
            roots.append(v)
    if sdk_root:
        roots.extend(sorted(glob.glob(os.path.join(sdk_root, "ndk", "*")), reverse=True))
    for r in roots:
        b = os.path.join(r, "toolchains", "llvm", "prebuilt", host_tag, "bin")
        if os.path.isdir(b):
            return b
    raise FileNotFoundError("Android NDK LLVM toolchain not found; set ANDROID_NDK_HOME")


def build_engine_dex(sdk_root):
    android_jar = find_android_jar(sdk_root)
    d8 = find_d8(sdk_root)
    classes_dir = os.path.join(BUILD, "classes")
    dex_dir = os.path.join(BUILD, "dex")
    os.makedirs(classes_dir, exist_ok=True)
    os.makedirs(dex_dir, exist_ok=True)

    java_src = os.path.join(ROOT, "engine", "src", "com", "deepline", "cli_anything", "CliAnythingEngine.java")
    run([
        "javac", "--release", "11", "-encoding", "UTF-8",
        "-cp", android_jar,
        "-d", classes_dir,
        java_src,
    ])

    class_files = []
    for dp, _, fns in os.walk(classes_dir):
        for fn in sorted(fns):
            if fn.endswith(".class"):
                class_files.append(os.path.join(dp, fn))

    d8_cmd = (["cmd", "/c", d8] if IS_WIN else [d8]) + ["--min-api", "26", "--output", dex_dir] + class_files
    run(d8_cmd)

    src_dex = os.path.join(dex_dir, "classes.dex")
    dst_dex = os.path.join(DIST, "engine.dex")
    shutil.copy2(src_dex, dst_dex)
    print(f"[OK] Built engine.dex: {os.path.getsize(dst_dex):,} bytes", flush=True)
    return dst_dex


def verify_elf(readelf_tool, elf_path, required_syms=()):
    if not os.path.isfile(readelf_tool):
        return
    dyn = run([readelf_tool, "-d", elf_path])
    if "libc++_shared" in dyn or "libstdc++" in dyn:
        raise RuntimeError(f"ABI violation: dynamic C++ runtime linked into {elf_path}!")
    if required_syms:
        syms = run([readelf_tool, "--dyn-syms", elf_path])
        for req_sym in required_syms:
            if req_sym not in syms:
                raise RuntimeError(f"Missing required exported symbol {req_sym} in {elf_path}")


def build_zygisk_so(ndk_bin, abi, clang_name):
    cxx = os.path.join(ndk_bin, clang_name + (".cmd" if IS_WIN else ""))
    strip_tool = os.path.join(ndk_bin, "llvm-strip.exe" if IS_WIN else "llvm-strip")
    readelf_tool = os.path.join(ndk_bin, "llvm-readelf.exe" if IS_WIN else "llvm-readelf")

    out_dir = os.path.join(BUILD, "zygisk")
    os.makedirs(out_dir, exist_ok=True)
    out_so = os.path.join(out_dir, f"{abi}.so")

    cmd = [
        cxx,
        "-std=c++20",
        "-O2",
        "-fPIC",
        "-shared",
        "-fno-exceptions",
        "-fno-rtti",
        "-fno-threadsafe-statics",
        "-nostdlib++",
        "-ffunction-sections",
        "-fdata-sections",
        "-fvisibility=hidden",
        "-fvisibility-inlines-hidden",
        "-Wall",
        "-Wextra",
        "-I", os.path.join(ROOT, "native", "include"),
        os.path.join(ROOT, "native", "src", "main.cpp"),
        "-o", out_so,
        "-Wl,--as-needed",
        "-llog",
        "-Wl,-z,max-page-size=16384",
        "-Wl,--gc-sections",
        "-Wl,--exclude-libs,ALL",
    ]
    if IS_WIN:
        cmd = ["cmd", "/c"] + cmd
    run(cmd)

    if os.path.isfile(strip_tool):
        run([strip_tool, "--strip-unneeded", out_so])
    verify_elf(readelf_tool, out_so, ("zygisk_module_entry", "zygisk_companion_entry"))

    dist_so = os.path.join(DIST, f"{abi}.so")
    shutil.copy2(out_so, dist_so)
    print(f"[OK] Built {abi}.so: {os.path.getsize(out_so):,} bytes (16KB aligned, zero libc++_shared)", flush=True)
    return out_so


def build_pie_bin(ndk_bin, src_rel, bin_name):
    cxx = os.path.join(ndk_bin, "aarch64-linux-android26-clang++" + (".cmd" if IS_WIN else ""))
    strip_tool = os.path.join(ndk_bin, "llvm-strip.exe" if IS_WIN else "llvm-strip")
    readelf_tool = os.path.join(ndk_bin, "llvm-readelf.exe" if IS_WIN else "llvm-readelf")

    out_dir = os.path.join(BUILD, "bin")
    os.makedirs(out_dir, exist_ok=True)
    out_bin = os.path.join(out_dir, bin_name)

    cmd = [
        cxx,
        "-std=c++20",
        "-O2",
        "-fPIE",
        "-pie",
        "-fno-exceptions",
        "-fno-rtti",
        "-fno-threadsafe-statics",
        "-nostdlib++",
        "-ffunction-sections",
        "-fdata-sections",
        "-Wall",
        "-Wextra",
        os.path.join(ROOT, src_rel),
        "-o", out_bin,
        "-Wl,--as-needed",
        "-lm",
        "-Wl,-z,max-page-size=16384",
        "-Wl,--gc-sections",
    ]
    if IS_WIN:
        cmd = ["cmd", "/c"] + cmd
    run(cmd)

    if os.path.isfile(strip_tool):
        run([strip_tool, "--strip-all", out_bin])
    verify_elf(readelf_tool, out_bin)

    dist_bin = os.path.join(DIST, bin_name)
    shutil.copy2(out_bin, dist_bin)
    print(f"[OK] Built {bin_name}: {os.path.getsize(out_bin):,} bytes (PIE, zero libc++_shared)", flush=True)
    return out_bin


def find_llama_sdk():
    cands = []
    env_sdk = os.environ.get("LLAMA_SDK_DIR")
    if env_sdk:
        cands.append(env_sdk)
    cands.extend([
        os.path.join(ROOT, "third_party", "llama-sdk"),
        r"F:\llm_models\llama-b13171-sdk\llama-b13171",
    ])
    for c in cands:
        if c and os.path.isfile(os.path.join(c, "include", "llama.h")) and os.path.isfile(os.path.join(c, "lib", "libllama.so")):
            return c
    return None


def build_mobile_agent(ndk_bin):
    cxx = os.path.join(ndk_bin, "aarch64-linux-android28-clang++" + (".cmd" if IS_WIN else ""))
    strip_tool = os.path.join(ndk_bin, "llvm-strip.exe" if IS_WIN else "llvm-strip")
    readelf_tool = os.path.join(ndk_bin, "llvm-readelf.exe" if IS_WIN else "llvm-readelf")

    out_dir = os.path.join(BUILD, "bin")
    os.makedirs(out_dir, exist_ok=True)
    out_bin = os.path.join(out_dir, "mobile-agent")

    cmd = [
        cxx, "-O2", "-std=c++17", "-Wall",
        os.path.join(ROOT, "native", "src", "mobile_agent.cpp"),
        "-static-libstdc++",
        "-Wl,-z,max-page-size=16384",
        "-o", out_bin,
    ]
    if IS_WIN:
        cmd = ["cmd", "/c"] + cmd
    run(cmd)
    if os.path.isfile(strip_tool):
        run([strip_tool, "--strip-all", out_bin])
    verify_elf(readelf_tool, out_bin)
    dist_bin = os.path.join(DIST, "mobile-agent")
    shutil.copy2(out_bin, dist_bin)
    print(f"[OK] Built mobile-agent: {os.path.getsize(out_bin):,} bytes (PIE, zero libc++_shared)", flush=True)
    return out_bin


def build_npu_steplessd(ndk_bin, llama_sdk):
    if not llama_sdk:
        print("[SKIP] LLAMA_SDK_DIR not found; skipping npu_steplessd (set LLAMA_SDK_DIR to bundle Hexagon NPU daemon)", flush=True)
        return None
    cxx = os.path.join(ndk_bin, "aarch64-linux-android31-clang++" + (".cmd" if IS_WIN else ""))
    strip_tool = os.path.join(ndk_bin, "llvm-strip.exe" if IS_WIN else "llvm-strip")
    readelf_tool = os.path.join(ndk_bin, "llvm-readelf.exe" if IS_WIN else "llvm-readelf")

    out_dir = os.path.join(BUILD, "bin")
    os.makedirs(out_dir, exist_ok=True)
    out_bin = os.path.join(out_dir, "npu_steplessd")

    cmd = [
        cxx, "-O2", "-std=c++17", "-Wall", "-Wextra",
        "-I", os.path.join(llama_sdk, "include"),
        os.path.join(ROOT, "native", "src", "npu_steplessd.cpp"),
        "-L", os.path.join(llama_sdk, "lib"),
        "-lllama", "-lmtmd", "-lggml", "-lggml-base", "-lggml-cpu",
        "-static-libstdc++", "-pthread",
        "-Wl,-z,max-page-size=16384",
        "-Wl,-rpath,/data/adb/cli_anything/npu/llama/lib",
        "-o", out_bin,
    ]
    if IS_WIN:
        cmd = ["cmd", "/c"] + cmd
    run(cmd)
    if os.path.isfile(strip_tool):
        run([strip_tool, "--strip-all", out_bin])
    verify_elf(readelf_tool, out_bin)
    dist_bin = os.path.join(DIST, "npu_steplessd")
    shutil.copy2(out_bin, dist_bin)
    print(f"[OK] Built npu_steplessd: {os.path.getsize(out_bin):,} bytes (Hexagon NPU stepless KV daemon)", flush=True)
    return out_bin


def zip_add_file(zf, src_path, arcname, mode=0o644, force_lf=False):
    with open(src_path, "rb") as f:
        data = f.read()
    if force_lf:
        data = data.replace(b"\r\n", b"\n")
    zi = zipfile.ZipInfo(arcname)
    zi.compress_type = zipfile.ZIP_DEFLATED
    zi.create_system = 3  # Unix
    zi.external_attr = (mode & 0xFFFF) << 16
    zf.writestr(zi, data)


def package_zip(dex_path, so64_path, so32_path, daemon_path, cli_path, agent_path, npu_path=None):
    mod_root = os.path.join(ROOT, "module")
    out_zip = os.path.join(DIST, f"{MODID}-{VERSION}.zip")
    text_lf_files = {
        "module.prop",
        "customize.sh",
        "service.sh",
        "action.sh",
        "uninstall.sh",
        "bin/npu-start",
        "bin/npu-stop",
        "META-INF/com/google/android/update-binary",
        "META-INF/com/google/android/updater-script",
    }
    exec_files = {
        "service.sh",
        "action.sh",
        "uninstall.sh",
        "bin/npu-start",
        "bin/npu-stop",
        "META-INF/com/google/android/update-binary",
    }

    with zipfile.ZipFile(out_zip, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for dp, _, fns in os.walk(mod_root):
            for fn in sorted(fns):
                full = os.path.join(dp, fn)
                rel = os.path.relpath(full, mod_root).replace("\\", "/")
                mode = 0o755 if rel in exec_files else 0o644
                zip_add_file(zf, full, rel, mode=mode, force_lf=(rel in text_lf_files))
        zip_add_file(zf, so64_path, "zygisk/arm64-v8a.so", mode=0o755, force_lf=False)
        zip_add_file(zf, so32_path, "zygisk/armeabi-v7a.so", mode=0o755, force_lf=False)
        zip_add_file(zf, daemon_path, "bin/cli_anythingd", mode=0o755, force_lf=False)
        zip_add_file(zf, cli_path, "bin/cli", mode=0o755, force_lf=False)
        zip_add_file(zf, agent_path, "bin/mobile-agent", mode=0o755, force_lf=False)
        if npu_path and os.path.isfile(npu_path):
            zip_add_file(zf, npu_path, "bin/npu_steplessd", mode=0o755, force_lf=False)
        zip_add_file(zf, dex_path, "engine.dex", mode=0o644, force_lf=False)

    print(f"[SUCCESS] Packaged {out_zip} ({os.path.getsize(out_zip):,} bytes)", flush=True)
    return out_zip


def main():
    if os.path.exists(BUILD):
        shutil.rmtree(BUILD)
    os.makedirs(BUILD, exist_ok=True)
    os.makedirs(DIST, exist_ok=True)

    sdk_root = find_sdk_root()
    ndk_bin = find_ndk_bin(sdk_root)
    dex_path = build_engine_dex(sdk_root)
    so64_path = build_zygisk_so(ndk_bin, "arm64-v8a", "aarch64-linux-android26-clang++")
    so32_path = build_zygisk_so(ndk_bin, "armeabi-v7a", "armv7a-linux-androideabi26-clang++")
    daemon_path = build_pie_bin(ndk_bin, os.path.join("native", "src", "hub_daemon.cpp"), "cli_anythingd")
    cli_path = build_pie_bin(ndk_bin, os.path.join("native", "src", "cli_client.cpp"), "cli")
    agent_path = build_mobile_agent(ndk_bin)
    npu_path = build_npu_steplessd(ndk_bin, find_llama_sdk())
    package_zip(dex_path, so64_path, so32_path, daemon_path, cli_path, agent_path, npu_path)


if __name__ == "__main__":
    main()
