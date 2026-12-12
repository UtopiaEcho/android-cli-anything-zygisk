#!/system/bin/sh
# Non-blocking late_start service script — launches cli_anythingd root auto-thaw hub
# and exposes cli / mobile-agent / npu-start / npu-stop on PATH.
MODDIR=${0%/*}
DAEMON="$MODDIR/bin/cli_anythingd"

# Wait briefly for boot completion
while [ "$(getprop sys.boot_completed)" != "1" ]; do
    sleep 1
done

mkdir -p /data/adb/cli_anything/npu/models 2>/dev/null || true

for tool in cli mobile-agent npu-start npu-stop; do
    if [ -x "$MODDIR/bin/$tool" ]; then
        ln -sf "$MODDIR/bin/$tool" "/data/adb/cli_anything/$tool" 2>/dev/null || true
        [ -d /data/adb/ksu/bin ] && ln -sf "$MODDIR/bin/$tool" "/data/adb/ksu/bin/$tool" 2>/dev/null || true
    fi
done

if [ -x "$DAEMON" ]; then
    # Abstract socket @cli_anything_hub guarantees singleton execution (self-daemonizes)
    "$DAEMON"
fi
