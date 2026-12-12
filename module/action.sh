#!/system/bin/sh
MODDIR=${0%/*}
SCOPE_FILE="/data/adb/cli_anything/scope.txt"
DEX_FILE="/data/adb/cli_anything/engine.dex"

SCOPE_CNT=0
if [ -f "$SCOPE_FILE" ]; then
    SCOPE_CNT=$(grep -Evc '^[[:space:]]*(#|$)' "$SCOPE_FILE" 2>/dev/null || echo 0)
fi

SOCK_CNT=$(grep -c '@cli_anything\.' /proc/net/unix 2>/dev/null || echo 0)
HUB_OK="stopped"
if grep -q '@cli_anything_hub' /proc/net/unix 2>/dev/null; then
    HUB_OK="running"
elif [ -x "$MODDIR/bin/cli_anythingd" ]; then
    "$MODDIR/bin/cli_anythingd" </dev/null >/dev/null 2>&1 &
    HUB_OK="restarted"
fi

DEX_OK="missing"
[ -f "$DEX_FILE" ] && DEX_OK="ready"

echo "CLI-Anything v3.1: hub=$HUB_OK | dex=$DEX_OK | scope=$SCOPE_CNT | sockets=$SOCK_CNT"
