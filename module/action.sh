#!/system/bin/sh
MODDIR=${0%/*}
SCOPE_FILE="/data/adb/cli_anything/scope.txt"
DEX_FILE="/data/adb/cli_anything/engine.dex"

SCOPE_CNT=0
if [ -f "$SCOPE_FILE" ]; then
    SCOPE_CNT=$(grep -cve '^[[:space:]]*\(#\|$\)' "$SCOPE_FILE" 2>/dev/null || echo 0)
fi

SOCK_CNT=$(grep -c '@cli_anything\.' /proc/net/unix 2>/dev/null || echo 0)
DEX_OK="missing"
[ -f "$DEX_FILE" ] && DEX_OK="ready"

echo "CLI-Anything v3: dex=$DEX_OK | scope=$SCOPE_CNT | active_sockets=$SOCK_CNT"
