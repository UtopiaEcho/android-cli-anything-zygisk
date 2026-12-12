---
name: android-cli-anything
description: >-
  Universal agent skill for Android CLI-Anything (Zygisk v3.5.1) — stealth zero-Xposed, zero-MCP
  rooted Android automation via on-device native `cli`, auto-thaw `@cli_anything_hub`, `/dev/uinput`
  hardware touch, Chrome CDP, SMS/Notify/Clip shortcuts, zero-injection `dump`, fast RAW `cli cap
  --crop --grid` visual grounding, and an optional on-device autonomous subagent (`mobile-agent` +
  `npu_steplessd`). Use whenever controlling, inspecting, or delegating tasks on a rooted Android
  device with `cli_anything_zygisk` installed.
---

# Android CLI-Anything (Zygisk v3.5.1) — Agent Skill Manual

`android-cli-anything-zygisk` packages all Android automation primitives directly onto the rooted device under `/data/adb/modules/cli_anything_zygisk/` (with `cli`, `mobile-agent`, `npu-start`, and `npu-stop` symlinked into PATH such as `/data/adb/ksu/bin/` or `/data/adb/cli_anything/`). It requires **no Xposed**, **no Accessibility Service**, **no MCP server**, and **no `adb forward`**.

---

## 1. Capability Overview & Execution Modes

The module provides **two complementary execution modes** so an external AI agent can choose the fastest and most token-efficient path per task:

| Mode | Availability | Best For | Latency / Cost |
| :--- | :--- | :--- | :--- |
| **Direct Native `cli` / `cli batch`** | **Universal** (any rooted ARM64 Android 8.0–17 device) | Single-step commands, deterministic multi-step pipelines (`cli batch`), SMS/OTP, clipboard, notifications, Chrome CDP, `/dev/uinput` gestures, pure-canvas `--crop --grid` | `1–5 ms` per in-app RPC; zero model required |
| **Optional On-Device Subagent (`mobile-agent`)** | **Optional** (requires local GGUF model + `npu_steplessd` daemon running on-device) | Delegating open-ended multi-step UI tasks (search, browse, read messages/emails, toggle settings) autonomously on-device without cloud roundtrips | Runs locally on Hexagon HTP NPU (or CPU); 1 ADB call from host, zero cloud UI loop tokens |

### Recommended Routing Workflow
1. **Check if the optional on-device subagent is available** (for multi-step exploratory UI tasks):
   ```sh
   adb -s <SERIAL> shell 'su -c "mobile-agent status"'
   ```
   - If `RUNNING` (or startable via `npu-start`) and the task is a standard multi-step UI workflow, you can delegate it in a single call via `mobile-agent run "<goal>"` and inspect the returned summary.
   - If `mobile-agent` is not installed, not running, returns `stuck`, or the task is a 1-step atomic query / deterministic pipeline / high-risk action / CDP script / visual canvas precision tap, use **Direct Native `cli`** below.
2. **UI inspection priority**: Always prefer zero-screenshot structured engines first (`cli tree` / `cli sem` / `web-dom` / `cli cdp` / `cli dump`) before falling back to pixel capture (`cli cap`).

---

## 2. Core Native `cli` Command Reference

All commands run directly on the device over `@cli_anything_hub` (`cli_anythingd`), which automatically thaws frozen apps (**cgroup v2**, **cgroup v1 freezer**, and **`SIGSTOP`**) in `< 1 ms`, forwards the RPC, and restores the original frozen state afterward.

### Hub, Process & Scope Management
```sh
cli ping                              # Verify hub health & daemon version
cli fg                                # Detect current foreground package name
cli sockets                           # List active injected @cli_anything.<pkg> sockets
cli scope list                        # Show current Zygisk allowlist (/data/adb/cli_anything/scope.txt)
cli scope add <pkg>                   # Add package to allowlist (no phone reboot; restart target app)
cli scope remove <pkg>                # Remove package from allowlist
cli launch <pkg_or_pkg/.Activity>     # Launch via Launcher (pkg) or am start -n (pkg/.Activity)
```

### In-App Structured UI & Interaction (`0.3 – 8 ms`, 0 Screenshots)
Omitting `<pkg>` automatically targets the foreground app when supported.
```sh
cli status [pkg]                      # App process, foreground Activity, window count, engine version
cli tree [pkg] [filter]               # Multi-window native View tree (penetrates Dialog/BottomSheet/Popup)
cli sem [pkg] [filter]                # R8-proof Flutter & Jetpack Compose semantics tree (@sN refs)
cli click <pkg> <text>                # Click by text (auto async touch fallback if performClick==false)
cli click-id <pkg> <id>               # Click by short resource-id
cli click-desc <pkg> <desc>           # Click by content-description
cli click-ref <pkg> <@vN|@sN>         # Click exact ref returned by tree/sem
cli type <pkg> <text> [id]            # Input UTF-8 text into focused or target EditText
cli back [pkg]                        # Navigate back inside target app
```

### Hardware Touch (`/dev/uinput`), System Layer & Cold Fallback
```sh
cli screen                            # Returns awake, locked, width, height, fg
cli wake                              # Wake screen if asleep
cli unlock <pin>                      # Wake -> Bezier swipe up -> enter PIN -> verify unlocked
cli dump [filter]                     # Zero-injection uiautomator XML fallback (@uN + bounds + cx/cy)
cli utap <x> <y> [ms]                 # Linux /dev/uinput virtual touchscreen tap (MotionEvent.flags==0)
cli uswipe <x1> <y1> <x2> <y2> [ms]   # Cubic-Bezier ease-in-out human swipe trajectory via /dev/uinput
cli uclick <pkg> <@vN|text> [ms]      # 1 ms Zygisk exact bounds -> /dev/uinput hardware finger tap
```

### Non-UI System Shortcuts (`< 50 ms`)
```sh
cli sms [limit]                       # Read recent inbox SMS + automatic 4–8 digit OTP extraction
cli notify [limit] [filter]           # Structured notification list ({pkg, title, text})
cli clip                              # Read system clipboard (UTF-8, Android 8–17)
cli clip set <text>                   # Write system clipboard (UTF-8)
```

### Native Browser CDP Bridge (Chrome / Edge / Brave / Chromium)
Zero-dependency RFC 6455 WebSocket client over `@chrome_devtools_remote` abstract UNIX sockets:
```sh
cli cdp sockets                       # Discover active *_devtools_remote sockets
cli cdp list                          # List open browser tabs and URLs
cli cdp dom [tab_idx]                 # Extract interactive DOM elements & viewport coordinates
cli cdp eval "<js>" [tab_idx]         # Evaluate JavaScript expression (awaitPromise=true)
cli cdp nav "<url>" [tab_idx]         # Navigate tab to URL
```

### Ultra-Fast RAW Screen Capture, 1:1 Crop & Coordinate Ruler
```sh
cli cap [out.bmp] [maxDim=960] [--crop x1,y1,x2,y2] [--grid]
```
- Reads uncompressed `screencap` RAW RGBA in memory and writes a standard 24-bit bottom-up BMP (`~170–250 ms`, zero PNG/H.264 overhead).
- `--crop x1,y1,x2,y2`: Extracts an exact sub-region from the native screen buffer; preserves **1:1 native pixel resolution** by default when `maxDim` is omitted.
- `--grid`: Overlays a `0..1000` coordinate ruler (major cyan lines at `200/400/600/800`, dashed yellow lines at `100/300/500/700/900`, X labels at top, Y labels on the right edge so left-aligned text is never obscured).
- Returns JSON with `srcWidth`, `srcHeight`, `crop:[rx0,ry0,rx1,ry1]`, `width`, `height`, `grid`, `bytes`, and `capMs`.

---

## 3. Single-Call Pipelines (`cli batch`) & Raw JSON RPC (`cli run`)

Compress multi-step workflows into a **single on-device call** via stdin (`cli batch -` or `cli run -`):

```json
[
  {"hub": "launch", "target": "com.android.settings/.MainSettings"},
  {"hub": "wait-node", "pkg": "com.android.settings", "filter": "Bluetooth", "timeoutMs": 3000},
  {"pkg": "com.android.settings", "cmd": "click", "text": "Bluetooth"},
  {"hub": "sleep", "ms": 300},
  {"pkg": "com.android.settings", "cmd": "tree"}
]
```
Run via: `adb -s <SERIAL> shell 'su -c "cli batch -"' < steps.json`

### Supported Hub Orchestration Steps
- `{"hub":"launch","target":"pkg/.Activity"}`
- `{"hub":"wait-node","pkg":"...","filter":"...","mode":"tree|semantics","timeoutMs":3000}` (polls every 120 ms)
- `{"hub":"sleep","ms":400}`
- `{"hub":"tap","x":720,"y":1600}` / `{"hub":"key","code":4}`
- Any hub command (`utap`, `uswipe`, `uclick`, `cdp`, `cap`, `sms`, `notify`, `clip`, `screen`, `wake`, `unlock`, `dump`).

### Full In-App JSON RPC Command Set (`cli run`)
In addition to `status`, `tree`, `semantics`, `click`, `type`, `back`:
- `long-click`, `scroll`, `swipe` (in-process gestures)
- `web-list`, `web-dom`, `web-eval`, `web-click`, `web-type` (system WebView, Tencent X5, UC WebView; penetrates Shadow DOM & same-origin `iframe`)
- `prefs` (inspect SharedPreferences)
- `reflect` (live Java reflection on `activity`, `app`, `@vN`, or class name; e.g. jump long native lists via `setSelection` without repeated swiping)
- `activity` (current Activity details).

---

## 4. Visual Grounding Workflow (`--grid` + `--crop` Coarse-to-Fine)

When a target exists only on a pure-pixel canvas (games, custom-drawn icons, unscoped anti-cheat screens) where structured trees are unavailable:

1. **Pass 1 — Coarse Locate with Ruler**:
   ```sh
   su -c "cli cap /data/local/tmp/full.bmp 720 --grid"
   ```
   Read target's approximate `0..1000` coordinate `(x1, y1)` against the ruler and map to full-screen pixels `(cx, cy) = (x1 * srcW / 1000, y1 * srcH / 1000)`. Large buttons can be tapped directly; narrow text links or small icons proceed to Pass 2.
2. **Pass 2 — 1:1 Native Optical Zoom with Ruler**:
   Center a `480×360` or `640×480` box `[rx0, ry0, rx1, ry1]` around `(cx, cy)` (clamped to `[0, srcW] × [0, srcH]`):
   ```sh
   su -c "cli cap /data/local/tmp/zoom.bmp --crop <rx0>,<ry0>,<rx1>,<ry1> --grid"
   ```
   Read precise local coordinate `(xf, yf)` (`0..1000`) from the 1:1 zoomed ruler and map back using the returned `crop` array:
   `final_x = rx0 + round(xf * (rx1 - rx0) / 1000)`, `final_y = ry0 + round(yf * (ry1 - ry0) / 1000)`.
3. **Pass 3 — Hardware Finger Tap**:
   ```sh
   su -c "cli utap <final_x> <final_y> 45"
   ```

---

## 5. Optional On-Device Subagent (`mobile-agent` + `npu_steplessd`)

When the optional local LLM runtime and weights are installed under `/data/adb/cli_anything/npu/`, the device hosts an autonomous on-device agent backed by a zero-reload stepless dynamic FP16 KV-cache daemon (`http://127.0.0.1:8080`).

### On-Device Layout
- Binaries: `/data/adb/modules/cli_anything_zygisk/bin/{mobile-agent, npu_steplessd, npu-start, npu-stop}`
- Language model: `/data/adb/cli_anything/npu/models/qwen35-4b.gguf` (default Q4_K_XL)
- Optional vision projector: `/data/adb/cli_anything/npu/models/mmproj-qwen35-4b-f16.gguf` (lazy-loaded on first image request; `0 MB` overhead for text-only tasks)
- Runtime libraries: `/data/adb/cli_anything/npu/llama/lib/` (`libllama.so`, `libmtmd.so`, `libggml-*.so`, plus optional `libggml-vulkan.so` dynamic plugin)

### Commands
```sh
su -c "mobile-agent status"                                 # Check daemon state, ctx/KV/RSS, vision device
su -c "npu-start 2048 60"                                   # Start stepless daemon (2K init ctx, 60s idle KV release)
su -c "NPU_DEV=none npu-start 2048 60"                      # CPU-only fallback for non-Snapdragon SoCs
su -c "NPU_VISION_DEV=CPU npu-start 2048 60"                # Force CPU vision backend instead of Vulkan0
su -c 'mobile-agent run "<goal>" [--pkg <pkg>] [--max-steps 30]'
su -c "mobile-agent release"                                # Immediately release KV cache to 0 MB (weights stay hot)
su -c "mobile-agent stop"                                   # Stop daemon
```

### Local Multimodal API (`127.0.0.1:8080/v1/chat/completions`)
- Supports OpenAI-compatible `messages[].content[]` (`{"type":"image_path","path":"/path/to.bmp"}`, `{"type":"image_url","image_url":{"url":"data:image/..."}}`), top-level `"images": ["/path/to.bmp"]`, and strict GBNF `response_format` JSON Schema.
- `GET /health` and `GET /props` expose live `n_ctx`, `kv_mb`, `rss_mb`, `vision_available`, `vision_loaded`, and `vision_device`.

### Hardware Scope & Known Constraints
- **Snapdragon Hexagon HTP (`-dev HTP0`)**: Recommended 16–24 GB RAM (`offload_kqv=false` places lossless FP16 KV in system RAM, stepless `2K..128K` in `512`-token steps, auto `ubatch=256` above `64K`). Never use `q8_0` KV quantization on Qwen3.5 + HTP0.
- **Vision Backend Selection**: `npu-start` auto-selects `Vulkan0` when `libggml-vulkan.so` is present (built via `.github/workflows/build-vulkan-plugin.yml`), otherwise falls back to `CPU`. Avoid `--vision-dev GPUOpenCL` (incomplete ViT ops) and `--vision-dev HTP0` (exceeds ~4 GB 32-bit FastRPC IOVA ceiling alongside LLM weights). On `Vulkan0`, keep `image_max_tokens <= 512` (default `384`) to stay under Android `kgsl` GPU command-buffer watchdog timeouts; use `NPU_VISION_DEV=CPU` if full `1024+` token single-frame analysis is needed.

---

## 6. Operational Best Practices & Hot-Update

- **Windows UTF-8 Safety**: Avoid piping non-ASCII/CJK strings directly through Windows PowerShell into `adb shell su -c` (GBK encoding can panic `ksud`); write UTF-8 payloads to a file, `adb push` to `/data/local/tmp/`, and redirect via `<`.
- **Fast Media/File Lookup**: Query Android's `MediaStore` (`content query --uri content://media/external/file ...`) instead of slow recursive `find` across `/sdcard`.
- **Reboot-Free Hot-Update**:
  - `engine.dex`: Push updated DEX to `/data/adb/cli_anything/engine.dex` (`0644`) and restart target app.
  - Native daemons (`cli_anythingd`, `cli`, `npu_steplessd`): Stop with exact process match `pkill -x cli_anythingd` (never `pkill -f`), replace binaries in `/data/adb/modules/cli_anything_zygisk/bin/`, and relaunch.
- **Repository**: https://github.com/UtopiaEcho/android-cli-anything-zygisk
