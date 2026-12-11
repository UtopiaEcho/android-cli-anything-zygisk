# Android CLI-Anything (Zygisk Edition)

**Zero-Xposed, zero-APK, self-unmapping (`dlclose`) L3 Zygisk module** that turns any scoped Android app into a millisecond-latency, screenshot-free CLI over ADB abstract Unix sockets (`@cli_anything.<package>`).

Compatible with **SukiSU-Ultra / KernelSU + Zygisk Next**, **ReZygisk**, **APatch**, and **Magisk** on Android 8.0 – Android 17 (API 26–37, `arm64-v8a`, 16 KB ELF page-aligned).

---

## Architecture Highlights

1. **Zero Xposed / Zero ART Hook / Zero Module APK**:
   - Native `zygisk/arm64-v8a.so` (~15 KB, zero `libc++_shared.so`) checks exact process allowlist `/data/adb/cli_anything/scope.txt` via the Root Companion during `preAppSpecialize` and immediately closes the companion fd.
   - Non-scoped processes and `system_server` immediately set `DLCLOSE_MODULE_LIBRARY` with zero footprint.
   - Scoped apps load `/data/adb/cli_anything/engine.dex` purely in memory via Java-owned `ByteBuffer.wrap()` + `dalvik.system.InMemoryDexClassLoader`, launch a pure-Java daemon thread waiting for `ActivityThread.currentApplication()`, and **immediately self-unmap `arm64-v8a.so` via `DLCLOSE_MODULE_LIBRARY`** — leaving zero `.so` mappings, zero disk APK/DEX paths, and zero ART bytecode hooks.
2. **3-in-1 In-Process Engines (`0.4 – 8 ms` in-process latency, 0 screenshots)**:
   - **Native Android View Engine**: `tree`, `click` (auto clickable-ancestor traversal + `performClick()`), `type` (direct UTF-8/Chinese `EditText.setText()` without IME popups), `scroll`.
   - **Flutter & Jetpack Compose Virtual Semantics Engine**: `semantics` (auto-wakes obfuscated Flutter `AccessibilityChannel` / `AccessibilityNodeProvider` without Accessibility Services or Portal), `click --ref @sN`, `type --ref @sN`.
   - **WebView Built-in Playwright JS Engine**: `web-list`, `web-dom`, `web-eval`, `web-click`, `web-type` via live `evaluateJavascript()`.
   - **Live Introspection**: `status`, `prefs`, `reflect` (fields/methods/call), `activity`, `back`.
3. **Hot-Reload After First Reboot**:
   - Only the initial Zygisk module install requires 1 reboot.
   - Adding/removing scoped packages (`/data/adb/cli_anything/scope.txt`) or upgrading `/data/adb/cli_anything/engine.dex` takes effect on the next app restart with **zero phone reboots**.

---

## Quick Start

### 1. Build (Local or GitHub Actions)

```bash
python scripts/build.py
```

Outputs:
- `dist/cli_anything_zygisk-v3.0.0.zip` — flashable in SukiSU / KernelSU / Magisk / APatch
- `dist/engine.dex` — hot-pushable DEX engine

### 2. Flash & Activate

1. Flash `cli_anything_zygisk-v3.0.0.zip` in SukiSU / KernelSU / Magisk Manager (requires Zygisk Next / ReZygisk / Magisk Zygisk enabled).
2. Reboot once.

### 3. Control Any Scoped App from PC

```bash
# Manage scope without rebooting the phone
python cli/phone.py scope list
python cli/phone.py scope add com.follow.clash --restart

# Check live sockets & auto-target foreground app (no --pkg needed!)
python cli/phone.py sockets
python cli/phone.py status
python cli/phone.py tree
python cli/phone.py semantics
python cli/phone.py click --text "配置"
python cli/phone.py web-dom

# Hot-update engine.dex without rebooting
python cli/phone.py hot-update dist/engine.dex
```

---

## Bootloop Recovery

`preServerSpecialize` unconditionally calls `DLCLOSE_MODULE_LIBRARY` and never touches `system_server`. In the unlikely event of any module issue:
- **Recovery / ADB**: create `/data/adb/modules/cli_anything_zygisk/disable` or remove `/data/adb/modules/cli_anything_zygisk/`.
- **Magisk Safe Mode**: hold Volume Down during boot animation.

---

## License

- Module & Engine: MIT (`LICENSE`)
- `native/include/zygisk.hpp`: 0BSD (John "topjohnwu" Wu)
