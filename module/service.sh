#!/system/bin/sh
# Non-blocking late_start service script — launches cli_anythingd root auto-thaw hub
MODDIR=${0%/*}
DAEMON="$MODDIR/bin/cli_anythingd"

# Wait briefly for boot completion
while [ "$(getprop sys.boot_completed)" != "1" ]; do
    sleep 1
done

if [ -x "$MODDIR/bin/cli" ]; then
    ln -sf "$MODDIR/bin/cli" /data/adb/cli_anything/cli 2>/dev/null || true
    [ -d /data/adb/ksu/bin ] && ln -sf "$MODDIR/bin/cli" /data/adb/ksu/bin/cli 2>/dev/null || true
fi

if [ -x "$DAEMON" ]; then
    # Abstract socket @cli_anything_hub guarantees singleton execution (self-daemonizes)
    "$DAEMON"
fi
