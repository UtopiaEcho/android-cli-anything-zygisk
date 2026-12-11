# Sourced by Magisk / KernelSU / SukiSU-Ultra / APatch installer — never call exit
SKIPUNZIP=0

ui_print "========================================="
ui_print "  Android CLI-Anything (Zygisk v3.0.0)"
ui_print "  Zero-Xposed · In-Memory DEX · Self-dlclose"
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
    abort "! Currently only arm64-v8a devices are supported (detected: $ARCH)"
fi

# Deploy hot-reloadable runtime directory (/data/adb/cli_anything)
DATA_DIR="/data/adb/cli_anything"
mkdir -p "$DATA_DIR"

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
if [ -f "$MODPATH/zygisk/arm64-v8a.so" ]; then
    set_perm "$MODPATH/zygisk/arm64-v8a.so" 0 0 0755
fi
if [ -f "$MODPATH/action.sh" ]; then
    set_perm "$MODPATH/action.sh" 0 0 0755
fi
if [ -f "$MODPATH/uninstall.sh" ]; then
    set_perm "$MODPATH/uninstall.sh" 0 0 0755
fi

ui_print "- Done! Reboot once to activate Zygisk module."
ui_print "- After first reboot, editing scope.txt or engine.dex requires NO reboot."
