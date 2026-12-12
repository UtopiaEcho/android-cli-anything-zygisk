#!/system/bin/sh
# Non-blocking late_start service script — launches cli_anythingd root auto-thaw hub
MODDIR=${0%/*}
DAEMON="$MODDIR/bin/cli_anythingd"

# Wait briefly for boot completion
while [ "$(getprop sys.boot_completed)" != "1" ]; do
    sleep 1
done

if [ -x "$DAEMON" ]; then
    # Abstract socket @cli_anything_hub guarantees singleton execution
    "$DAEMON" </dev/null >/dev/null 2>&1 &
fi
