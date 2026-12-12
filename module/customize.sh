# Sourced by Magisk / KernelSU / SukiSU-Ultra / APatch installer — never call exit
SKIPUNZIP=0

ui_print "========================================="
ui_print "  Android CLI-Anything (Zygisk v3.4.0)"
ui_print "  Zero-Xposed · uinput Touch · Chrome CDP · Auto-Thaw Hub"
ui_print "========================================="

if [ "$KSU" = "true" ]; then
    ui_print "- Root manager: KernelSU / SukiSU ($KSU_VER)"
elif [ "$APATCH" = "true" ]; then
    ui_print "- Root manager: APatch"
else
    ui_print "- Root manager: Magisk ($MAGISK_VER)"
fi

ui_print "- Architecture: $ARCH (API $API)"

if [ "$API" -lt 26 ]; then
    abort "! Android 8.0 (API 26) or higher required (InMemoryDexClassLoader)"
fi

if [ "$ARCH" != "arm64" ]; then
    abort "! Currently only arm64 devices (with optional 32-bit app support) are supported (detected: $ARCH)"
fi

# Deploy hot-reloadable runtime directory (/data/adb/cli_anything)
DATA_DIR="/data/adb/cli_anything"
mkdir -p "$DATA_DIR/npu/models"

if [ -f "$MODPATH/engine.dex" ]; then
    cp -f "$MODPATH/engine.dex" "$DATA_DIR/engine.dex"
    chmod 0644 "$DATA_DIR/engine.dex"
    ui_print "- Deployed hot-reload engine -> $DATA_DIR/engine.dex"
else
    abort "! Missing engine.dex inside module archive"
fi

if [ ! -f "$DATA_DIR/scope.txt" ]; then
    cat <<'EOF' > "$DATA_DIR/scope.txt"
# Android CLI-Anything Zygisk Scope (exact process/package name, one per line)
# Edit anytime without rebooting the phone; restart target app to apply.
com.android.settings
com.follow.clash
mark.via
EOF
    chmod 0644 "$DATA_DIR/scope.txt"
    ui_print "- Created default scope -> $DATA_DIR/scope.txt"
else
    ui_print "- Preserved existing scope -> $DATA_DIR/scope.txt"
fi

set_perm_recursive "$MODPATH" 0 0 0755 0644
for binf in \
    "$MODPATH/zygisk/arm64-v8a.so" \
    "$MODPATH/zygisk/armeabi-v7a.so" \
    "$MODPATH/bin/cli_anythingd" \
    "$MODPATH/bin/cli" \
    "$MODPATH/bin/mobile-agent" \
    "$MODPATH/bin/npu_steplessd" \
    "$MODPATH/bin/npu-start" \
    "$MODPATH/bin/npu-stop" \
    "$MODPATH/service.sh" \
    "$MODPATH/action.sh" \
    "$MODPATH/uninstall.sh"; do
    if [ -f "$binf" ]; then
        set_perm "$binf" 0 0 0755
    fi
done

ui_print "- Done! Reboot once to activate Zygisk module & auto-thaw hub."
ui_print "- After first reboot, editing scope.txt or engine.dex requires NO reboot."
