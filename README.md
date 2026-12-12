# Android CLI-Anything (Zygisk Edition · v3.5.1)

**Zero-Xposed, zero-MCP, zero-APK, self-unmapping (`dlclose`) L3 Zygisk module + On-Device Native `cli` & Auto-Thaw Hub (`/dev/uinput` Hardware Touch · Fast RAW Cap · Chrome CDP · SMS/Notify/Clip · Cold UI Fallback) + Optional Stepless Dynamic KV & Offline Multimodal Vision Hexagon NPU Agent.**

Compatible with **SukiSU-Ultra / KernelSU + Zygisk Next**, **ReZygisk**, **APatch**, and **Magisk** on Android 8.0 – Android 17 (API 26–37, `arm64-v8a` + `armeabi-v7a`, 16 KB ELF page-aligned).

---

## Architecture Highlights (v3.5.1)

1. **Zero Xposed / Zero ART Hook / Zero Module APK / Instant Self-`dlclose`**:
   - Native `zygisk/arm64-v8a.so` (11.5 KB) & `zygisk/armeabi-v7a.so` (8.9 KB) — zero `libc++_shared.so`, 16 KB aligned.
   - Checks exact process allowlist `/data/adb/cli_anything/scope.txt` via Root Companion during `preAppSpecialize`, loads `/data/adb/cli_anything/engine.dex` purely in memory via Java-owned `ByteBuffer.wrap()` + `InMemoryDexClassLoader`, and **immediately self-unmaps via `DLCLOSE_MODULE_LIBRARY`** (`CLEAN_MAPS | CLEAN_FD | CLEAN_THREADS`).
2. **100% On-Device Auto-Thaw Orchestration Hub (`bin/cli_anythingd`) + Native Client (`bin/cli`)**:
   - `bin/cli_anythingd` (~24 KB pure C++, `libc.so` only, started by `service.sh`, self-daemonizing) listens on a single abstract socket `@cli_anything_hub`.
   - **Multi-Freezer Auto-Thaw**: transparently handles **cgroup v2** (`cgroup.freeze`, process & parent UID), **cgroup v1 freezer**, and **`SIGSTOP`** tombstones — instantly thaws in `< 1 ms`, forwards the RPC, and restores the exact original frozen state right after (0% extra battery drain, 0 screen disturbance!).
   - **Single-Call Multi-Step `batch` & `wait-node`**: execute `launch` → `wait-node` → `click` → `type` → `tree` pipelines directly inside the phone via `bin/cli` (11 KB) with zero PC Python and zero `adb forward`!
   - **Zero-Boundary Complementary Channels (v3.4.0 – v3.5.0, all native inside `cli_anythingd`, ~65 KB, zero `libc++_shared`)**:
     - **Linux `/dev/uinput` Hardware Virtual Touchscreen (`utap` / `uswipe` / `uclick`)**: registers a real `INPUT_PROP_DIRECT` multi-touch device (`cli-anything-touch`, `MotionEvent.flags == 0`) with cubic-Bezier ease-in-out human swipe curves and `1 ms` Zygisk-bounds → hardware-finger `uclick` combo.
     - **Ultra-Fast RAW Screen Capture + 1:1 Native Crop & Ruler Grid (`cap`)**: reads uncompressed `screencap` RGBA directly in C++ memory (`~200 ms`, zero PNG/H.264 overhead), supports **`--crop x1,y1,x2,y2`** (1:1 native pixel zoom for Coarse-to-Fine `< 5 px` VLM precision) and **`--grid`** (embedded 5×7 bitmap font 0–1000 coordinate ruler overlay, zero external libs).
     - **Native Chrome / Edge / Brave CDP Bridge (`cdp`)**: zero-dependency RFC 6455 WebSocket client over `@chrome_devtools_remote` abstract sockets (`cdp sockets | list | dom | eval | nav`).
     - **Non-UI System Shortcuts (`sms` / `notify` / `clip`)**: `< 50 ms` SMS + automatic 4–8 digit OTP extraction, structured notification dump, and Android 8–17 UTF-8 clipboard read/write.
     - **System Layer & Zero-Install Cold Fallback (`screen` / `wake` / `unlock` / `dump`)**: screen/lockstate check, Bezier PIN unlock, and zero-injection `uiautomator` XML parser (`@u1..@uN` with `cx/cy`) for unscoped or non-restartable apps.
3. **3-in-1 In-Process Engines (`0.3 – 8 ms`, 0 screenshots)**:
   - **Multi-Window Native View Engine**: reverse Z-order `WindowManagerGlobal.mViews` (penetrates `Dialog` / `BottomSheet` / `PopupWindow`), `click` (with automatic async `ACTION_DOWN -> UP` touch fallback when `performClick()` returns `false`), `long-click`, `type`, `scroll`, `swipe`.
   - **R8-Proof Flutter & Jetpack Compose Semantics Engine**: zero-Hidden-API `flutterSemanticsTree` + `AndroidComposeView.semanticsOwner` traversal (zero Accessibility Service / Portal required).
   - **Universal WebView JS Engine**: supports system `WebView`, Tencent X5 (`com.tencent.smtt.sdk.WebView` via `Proxy.newProxyInstance`), UC WebView, plus recursive **Shadow DOM & same-origin `iframe`** penetration (`web-list`, `web-dom`, `web-eval`, `web-click`, `web-type`).
   - **Live Introspection**: `status`, `prefs`, `reflect` (`activity` / `app` / `@vN` / class name), `activity`, `back`.
4. **Optional On-Device Stepless Dynamic KV & Offline Multimodal Vision NPU Agent (`bin/npu_steplessd` + `bin/mobile-agent`)**:
   - **Zero-Reload Stepless FP16 KV Cache (`2K .. 128K`, `512`-token / `16 MB` steps)**: keeps `Qwen3.5-4B` weights permanently hot on Qualcomm Hexagon HTP NPU (`HTP0`, `no_host=true`) while dynamically resizing lossless FP16 KV cache in CPU RAM (`offload_kqv=false`) in **`59 ms – 1.5 s`** — zero model reload!
   - **Offline Multimodal Vision (`libmtmd.so` + `mmproj-qwen35-4b-f16.gguf` + Optional `Vulkan0` GPU)**: lazy-loads the FP16 ViT projector in **`~0.53 s`** on optional Adreno **`Vulkan0`** GPU (`libggml-vulkan.so` dynamic plugin, `~8.4 s` ViT encode) or 6-core CPU fallback (`~10.9 s`) — zero Hexagon 4 GB IOVA conflict, `0 MB` overhead if text-only. Combined with **`cli cap --crop --grid`** Coarse-to-Fine zoom, achieves **`< 5 px`** target accuracy in `~24 s` total on-device.
   - **3-Layer Exact Sizing**: real-time `< 0.5 ms` `llama_tokenize()` / `mtmd_helper_get_n_tokens()` count + hysteresis hold/shrink window + automatic 60s idle release back to **`0 MB`** KV (and `59 ms` instant wake-up), plus mid-generation auto-expansion fuse for unlimited output.
   - **248K-Vocab Rejection-Sampling GBNF**: `0.01 ms/token` strict JSON Schema grammar enforcement + persistent idle-paused `ggml_threadpool` (0.0% idle CPU).

---

## Compatibility & Hardware Scope (Important)

This repository has **two separate layers** with very different device requirements:

| Component | Universal? | Requirements & Limits |
| :--- | :---: | :--- |
| **Core Zygisk CLI Bridge**<br>(`zygisk/*.so`, `engine.dex`, `bin/cli_anythingd`, `bin/cli`) | **✅ Universal** | Any rooted `arm64-v8a` Android 8.0–17 device (Snapdragon / MediaTek / Exynos / Tensor / Kirin) with Magisk / KernelSU / SukiSU / APatch + Zygisk. Works out-of-the-box with zero external files. |
| **Optional NPU Mobile-Agent**<br>(`bin/npu_steplessd`, `bin/mobile-agent`, `bin/npu-start`) | **⚠️ Hardware-Specific (Optional)** | **NOT universal — targeted at high-RAM Qualcomm Snapdragon flagships:**<br>• **SoC / NPU**: Requires **Qualcomm Hexagon HTP v73–v85** (`libcdsprpc.so`, tested on **Snapdragon 8 Gen 3 / HTP v75**). Non-Snapdragon SoCs (MediaTek / Kirin / Exynos / Tensor) do **not** have Hexagon HTP and can only run CPU fallback (`-dev none`).<br>• **RAM**: Recommended **16 GB – 24 GB RAM** (`offload_kqv=false` places up to 4 GiB FP16 KV cache in system RAM).<br>• **Model Size & Architecture**: Tuned for **`Qwen3.5-4B` (`Q4_K_XL`, ~2.70 GiB)** so weights fit inside Hexagon's ~4 GiB 32-bit FastRPC IOVA ceiling; `9B+` models exceed single-HTP IOVA. ChatML prompt format (`<\|im_start\|>` + `<think>\n\n</think>\n`) assumes Qwen3 / Qwen3.5.<br>• **Bring Your Own Runtime & Weights**: The module ZIP does **not** bundle GGUF weights or Snapdragon `llama.cpp` shared libraries (`libllama.so`, `libmtmd.so`, `libggml-hexagon.so`, `libggml-htp-v*.so`). Place them under `/data/adb/cli_anything/npu/models/qwen35-4b.gguf` (plus optional `mmproj-qwen35-4b-f16.gguf` for offline vision) and `/data/adb/cli_anything/npu/llama/lib/` if you want the local NPU agent; skipping them does **not** affect the core Zygisk CLI.<br>• **Known Upstream Constraints**: Do **not** use `GPUOpenCL` or `q8_0` KV quantization on Qwen3.5 + Hexagon HTP (causes corrupted outputs); lossless FP16 KV ceiling on HTP0 is **`128K`** (`131,072`, auto `ubatch=256` above 64K). |

---

## Quick Start

### 1. Build (Local or GitHub Actions)

```bash
python scripts/build.py
# Optional: set LLAMA_SDK_DIR=<path/to/llama-b13171> to also compile & bundle bin/npu_steplessd
```

### 2. Flash & Activate

Flash `dist/cli_anything_zygisk-v3.5.1.zip` in SukiSU / KernelSU / Magisk / APatch Manager and reboot once. After first reboot, editing `scope.txt` or hot-pushing `engine.dex` needs **zero phone reboots**.

### 3. Control Directly On-Device (No PC Python / No MCP Required!)

```bash
# Direct native on-phone CLI (symlinked to /data/adb/ksu/bin/cli & /data/adb/cli_anything/cli)
adb shell 'su -c "cli ping"'
adb shell 'su -c "cli sockets"'
adb shell 'su -c "cli scope add com.follow.clash"'
adb shell 'su -c "cli sem com.follow.clash"'
adb shell 'su -c "cli click com.follow.clash 启动"'

# Execute a complete multi-step workflow in ONE call on-device:
adb shell 'su -c "cli batch -"' <<'EOF'
[
  {"hub":"launch","target":"com.android.settings/.MainSettings"},
  {"hub":"wait-node","pkg":"com.android.settings","filter":"蓝牙","timeoutMs":3000},
  {"pkg":"com.android.settings","cmd":"click","hint":"搜索"},
  {"hub":"sleep","ms":300},
  {"pkg":"com.android.settings","cmd":"type","value":"蓝牙"}
]
EOF
# v3.4.0 Hardware Touch (/dev/uinput), Chrome CDP, Non-UI Shortcuts & Cold Fallback
adb shell 'su -c "cli sms 5"'                                  # Latest SMS + auto OTP extraction
adb shell 'su -c "cli notify 10"'                              # Structured notification records
adb shell 'su -c "cli clip"'                                   # Read/write system clipboard (UTF-8)
adb shell 'su -c "cli screen"'                                 # Screen awake/locked/size/foreground
adb shell 'su -c "cli dump"'                                   # Zero-injection uiautomator fallback (@u1..@uN)
adb shell 'su -c "cli utap 720 1600 45"'                       # /dev/uinput hardware finger tap (flags==0)
adb shell 'su -c "cli uswipe 300 1500 900 1500 380"'           # Cubic-Bezier human drag trajectory
adb shell 'su -c "cli uclick com.android.settings 蓝牙"'        # Zygisk 1ms bounds -> /dev/uinput finger tap
adb shell 'su -c "cli cdp list"'                               # Native Chrome/Edge/Brave CDP tabs
adb shell 'su -c "cli cdp eval \"document.title\""'            # Execute JS over @chrome_devtools_remote
adb shell 'su -c "cli cdp dom"'                                # Extract interactive DOM nodes & coords
adb shell 'su -c "cli cap /data/local/tmp/cap.bmp 720 --grid"' # Fast RAW -> BMP + 0..1000 coordinate ruler
adb shell 'su -c "cli cap /data/local/tmp/z.bmp --crop 0,940,480,1300 --grid"' # 1:1 native optical zoom + ruler

# On-device offline Hexagon NPU Mobile-Agent & Multimodal Vision
# (models at /data/adb/cli_anything/npu/models/{qwen35-4b.gguf, mmproj-qwen35-4b-f16.gguf})
adb shell 'su -c "mobile-agent status"'
adb shell 'su -c "mobile-agent run \"打开设置查看蓝牙状态\" --pkg com.android.settings"'
adb shell 'su -c "mobile-agent release"'  # Release KV cache to 0 MB while keeping NPU weights hot
adb shell 'su -c "mobile-agent stop"'
```

PC Python client (`cli/phone.py`) is also included for optional desktop workflows.

### 4. Ready-to-Use AI Agent Skill

A universal, self-contained Agent Skill manual covering all `cli` commands, `cli batch` pipelines, `--crop --grid` visual grounding, and optional on-device `mobile-agent` delegation is included at [`skills/android-cli-anything/SKILL.md`](skills/android-cli-anything/SKILL.md).

---

## Bootloop Recovery

`preServerSpecialize` unconditionally calls `DLCLOSE_MODULE_LIBRARY` and never touches `system_server`. To disable: create `/data/adb/modules/cli_anything_zygisk/disable` or remove `/data/adb/modules/cli_anything_zygisk/`.

## License

- Module, Hub & Engine: MIT (`LICENSE`)
- `native/include/zygisk.hpp`: 0BSD (John "topjohnwu" Wu)
