#!/usr/bin/env python3
"""
Android CLI-Anything Unified PC Client (v3.1.0 · Zygisk + Auto-Thaw Hub Edition)

Highlights:
  - Single-port @cli_anything_hub routing with on-device cgroup v2/v1/SIGSTOP instant auto-thaw & refreeze
  - Transparent fallback to direct @cli_anything.<pkg> if hub daemon is not running
  - Auto-detects ADB device (-s optional) & active foreground app package (-p optional)
  - 3-in-1 Engines: Multi-Window Native View + R8 Flutter/Compose Semantics + X5/ShadowDOM WebView JS
  - Hot-reload Zygisk scope & engine.dex management without rebooting the phone
"""
import argparse
import hashlib
import json
import os
import re
import socket
import subprocess
import time

SCOPE_PATH = "/data/adb/cli_anything/scope.txt"
DEX_PATH = "/data/adb/cli_anything/engine.dex"
HUB_PORT = 19099


def run_adb(serial, args, check=True):
    cmd = ["adb"]
    if serial:
        cmd += ["-s", serial]
    cmd += args
    p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if check and p.returncode != 0:
        raise RuntimeError(f"adb failed ({p.returncode}): {p.stderr.strip() or p.stdout.strip()}")
    return p.stdout


def resolve_serial(serial):
    if serial:
        return serial
    out = run_adb(None, ["devices"])
    devs = []
    for line in out.splitlines()[1:]:
        parts = line.strip().split()
        if len(parts) >= 2 and parts[1] == "device":
            devs.append(parts[0])
    if not devs:
        raise RuntimeError("No online ADB device detected")
    return devs[0]


def detect_foreground_pkg(serial):
    out = run_adb(serial, ["shell", "dumpsys window"], check=False)
    for pat in (
        r"mCurrentFocus=Window\{[^\s]+ u\d+ ([a-zA-Z0-9._]+)/",
        r"mFocusedApp=ActivityRecord\{[^\s]+ u\d+ ([a-zA-Z0-9._]+)/",
    ):
        m = re.search(pat, out)
        if m:
            return m.group(1)
    out2 = run_adb(serial, ["shell", "dumpsys activity activities"], check=False)
    m = re.search(r"topResumedActivity=ActivityRecord\{[^\s]+ u\d+ ([a-zA-Z0-9._]+)/", out2)
    if m:
        return m.group(1)
    raise RuntimeError("Could not detect foreground package; pass --pkg explicitly")


def port_for_pkg(pkg: str) -> int:
    h = int(hashlib.md5(pkg.encode("utf-8")).hexdigest()[:4], 16)
    return 19100 + (h % 800)


def raw_socket_rpc(port: int, payload: dict) -> dict:
    t0 = time.perf_counter()
    with socket.create_connection(("127.0.0.1", port), timeout=8.0) as s:
        s.settimeout(8.0)
        s.sendall((json.dumps(payload, ensure_ascii=False) + "\n").encode("utf-8"))
        buf = b""
        while not buf.endswith(b"\n"):
            chunk = s.recv(65536)
            if not chunk:
                break
            buf += chunk
    rtt_ms = round((time.perf_counter() - t0) * 1000.0, 1)
    if not buf:
        raise ConnectionError("Empty response from socket")
    resp = json.loads(buf.decode("utf-8"))
    resp["_rttMs"] = rtt_ms
    return resp


def send_hub_raw(serial: str, payload: dict) -> dict:
    run_adb(serial, ["forward", f"tcp:{HUB_PORT}", "localabstract:cli_anything_hub"])
    return raw_socket_rpc(HUB_PORT, payload)


def send_rpc(serial: str, pkg: str, payload: dict, direct: bool = False) -> dict:
    if not direct:
        hub_req = dict(payload)
        hub_req["pkg"] = pkg
        try:
            return send_hub_raw(serial, hub_req)
        except (OSError, ConnectionError, RuntimeError):
            pass

    port = port_for_pkg(pkg)
    run_adb(serial, ["forward", f"tcp:{port}", f"localabstract:cli_anything.{pkg}"])
    try:
        return raw_socket_rpc(port, payload)
    except Exception as e:
        raise RuntimeError(
            f"RPC to @cli_anything.{pkg} failed ({e}). "
            f"Ensure `{pkg}` is in {SCOPE_PATH} and has been restarted."
        ) from e


def su_shell(serial: str, cmd: str) -> str:
    return run_adb(serial, ["shell", f"su -c '{cmd}'"])


def handle_scope(serial: str, args):
    if args.action == "list":
        out = su_shell(serial, f"cat {SCOPE_PATH} 2>/dev/null || true")
        pkgs = [ln.strip() for ln in out.splitlines() if ln.strip() and not ln.strip().startswith("#")]
        print(json.dumps({"ok": True, "scopePath": SCOPE_PATH, "packages": pkgs}, ensure_ascii=False, indent=2))
        return
    if not args.target_pkg:
        raise RuntimeError("Missing package name for scope add/remove")
    target = args.target_pkg.strip()
    out = su_shell(serial, f"cat {SCOPE_PATH} 2>/dev/null || true")
    lines = [ln.rstrip("\r") for ln in out.splitlines()]
    existing = [ln.strip() for ln in lines if ln.strip() and not ln.strip().startswith("#")]
    if args.action == "add":
        if target not in existing:
            lines.append(target)
    elif args.action == "remove":
        lines = [ln for ln in lines if ln.strip() != target]
    content = "\n".join(lines).rstrip("\n") + "\n"
    tmp_local = os.path.join(os.path.dirname(os.path.abspath(__file__)), ".scope_tmp")
    with open(tmp_local, "w", encoding="utf-8", newline="\n") as f:
        f.write(content)
    try:
        run_adb(serial, ["push", tmp_local, "/data/local/tmp/cli_scope.txt"])
        su_shell(serial, f"mkdir -p /data/adb/cli_anything && cp /data/local/tmp/cli_scope.txt {SCOPE_PATH} && chmod 0644 {SCOPE_PATH} && rm -f /data/local/tmp/cli_scope.txt")
    finally:
        if os.path.exists(tmp_local):
            os.remove(tmp_local)
    restarted = False
    if args.action == "add" and args.restart:
        run_adb(serial, ["shell", f"am force-stop {target}"], check=False)
        run_adb(serial, ["shell", f"monkey -p {target} -c android.intent.category.LAUNCHER 1"], check=False)
        restarted = True
    print(json.dumps({"ok": True, "action": args.action, "pkg": target, "restarted": restarted}, ensure_ascii=False, indent=2))


def handle_sockets(serial: str, direct: bool = False):
    if not direct:
        try:
            resp = send_hub_raw(serial, {"hub": "sockets"})
            print(json.dumps(resp, ensure_ascii=False, indent=2))
            return
        except Exception:
            pass
    out = su_shell(serial, "grep @cli_anything. /proc/net/unix 2>/dev/null || true")
    socks = sorted(set(re.findall(r"@cli_anything\.[a-zA-Z0-9._:]+", out)))
    print(json.dumps({"ok": True, "sockets": socks}, ensure_ascii=False, indent=2))


def handle_hot_update(serial: str, dex_file: str):
    if not os.path.isfile(dex_file):
        raise FileNotFoundError(dex_file)
    run_adb(serial, ["push", dex_file, "/data/local/tmp/cli_engine.dex"])
    su_shell(serial, f"mkdir -p /data/adb/cli_anything && cp /data/local/tmp/cli_engine.dex {DEX_PATH} && chmod 0644 {DEX_PATH} && rm -f /data/local/tmp/cli_engine.dex")
    print(json.dumps({"ok": True, "updated": DEX_PATH, "bytes": os.path.getsize(dex_file)}, ensure_ascii=False, indent=2))


def main():
    p = argparse.ArgumentParser(description="Android CLI-Anything Unified PC Client v3.1.0 (Zygisk + Auto-Thaw Hub)")
    p.add_argument("-s", "--serial", default=None, help="ADB device serial (auto-detected if omitted)")
    p.add_argument("-p", "--pkg", default=None, help="Target package name (auto-detects foreground app if omitted)")
    p.add_argument("--direct", action="store_true", help="Bypass @cli_anything_hub and connect directly to @cli_anything.<pkg>")
    sub = p.add_subparsers(dest="cmd", required=True)

    # Hub & Zygisk management subcommands (zero phone reboot!)
    sub.add_parser("hub-ping", help="Ping on-device cli_anythingd auto-thaw root hub")

    pscope = sub.add_parser("scope", help="Hot-manage /data/adb/cli_anything/scope.txt (no reboot)")
    pscope.add_argument("action", choices=["list", "add", "remove"])
    pscope.add_argument("target_pkg", nargs="?", default="")
    pscope.add_argument("--restart", action="store_true", help="Force-stop & relaunch target app after adding")

    sub.add_parser("sockets", help="List live @cli_anything.* abstract sockets")

    phu = sub.add_parser("hot-update", help="Hot-push a new engine.dex without rebooting")
    phu.add_argument("dex_file")

    # In-process 3-in-1 RPC commands
    sub.add_parser("status")
    sub.add_parser("back")

    pt = sub.add_parser("tree")
    pt.add_argument("--all", action="store_true")
    pt.add_argument("--filter", default="")

    ps = sub.add_parser("semantics", help="Dump Flutter / Jetpack Compose virtual semantics tree")
    ps.add_argument("--filter", default="")
    ps.add_argument("--no-wake", action="store_true")

    pc = sub.add_parser("click")
    pc.add_argument("--ref", default="")
    pc.add_argument("--id", default="")
    pc.add_argument("--text", default="")
    pc.add_argument("--hint", default="")
    pc.add_argument("--desc", default="")

    plc = sub.add_parser("long-click")
    plc.add_argument("--ref", default="")
    plc.add_argument("--id", default="")
    plc.add_argument("--text", default="")
    plc.add_argument("--hint", default="")
    plc.add_argument("--desc", default="")

    py = sub.add_parser("type")
    py.add_argument("value")
    py.add_argument("--ref", default="")
    py.add_argument("--id", default="")
    py.add_argument("--hint", default="")
    py.add_argument("--append", action="store_true")

    psc = sub.add_parser("scroll")
    psc.add_argument("direction", choices=["forward", "backward", "down", "up", "left", "right"], default="forward", nargs="?")
    psc.add_argument("--ref", default="")

    psw = sub.add_parser("swipe", help="Dispatch synthetic touch drag inside top window")
    psw.add_argument("x1", type=float)
    psw.add_argument("y1", type=float)
    psw.add_argument("x2", type=float)
    psw.add_argument("y2", type=float)
    psw.add_argument("--steps", type=int, default=12)
    psw.add_argument("--duration", type=int, default=220)

    sub.add_parser("web-list")

    pwd = sub.add_parser("web-dom")
    pwd.add_argument("--index", type=int, default=0)
    pwd.add_argument("--filter", default="")

    pwe = sub.add_parser("web-eval")
    pwe.add_argument("js")
    pwe.add_argument("--index", type=int, default=0)

    pwc = sub.add_parser("web-click")
    pwc.add_argument("--selector", default="")
    pwc.add_argument("--text", default="")
    pwc.add_argument("--index", type=int, default=0)

    pwt = sub.add_parser("web-type")
    pwt.add_argument("value")
    pwt.add_argument("--selector", default="")
    pwt.add_argument("--placeholder", default="")
    pwt.add_argument("--index", type=int, default=0)
    pwt.add_argument("--append", action="store_true")

    pp = sub.add_parser("prefs")
    pp.add_argument("action", choices=["list", "get"])
    pp.add_argument("name", nargs="?", default="")

    pr = sub.add_parser("reflect")
    pr.add_argument("target")
    pr.add_argument("action", choices=["fields", "methods", "call"])
    pr.add_argument("--filter", default="")
    pr.add_argument("--member", default="")
    pr.add_argument("--args", nargs="*", default=[])

    pa = sub.add_parser("activity")
    pa.add_argument("action", choices=["start", "finish"])
    pa.add_argument("--class", dest="className", default="")
    pa.add_argument("--intent-action", dest="intentAction", default="")
    pa.add_argument("--uri", default="")

    args = p.parse_args()
    serial = resolve_serial(args.serial)

    if args.cmd == "hub-ping":
        print(json.dumps(send_hub_raw(serial, {"hub": "ping"}), ensure_ascii=False, indent=2))
        return
    if args.cmd == "scope":
        handle_scope(serial, args)
        return
    if args.cmd == "sockets":
        handle_sockets(serial, direct=args.direct)
        return
    if args.cmd == "hot-update":
        handle_hot_update(serial, args.dex_file)
        return

    pkg = args.pkg or detect_foreground_pkg(serial)
    req = {"cmd": args.cmd}
    if args.cmd == "tree":
        req.update({"all": args.all, "filter": args.filter})
    elif args.cmd == "semantics":
        req.update({"filter": args.filter, "wake": not args.no_wake})
    elif args.cmd in ("click", "long-click"):
        req.update({"ref": args.ref, "id": args.id, "text": args.text, "hint": args.hint, "desc": args.desc})
    elif args.cmd == "type":
        req.update({"ref": args.ref, "id": args.id, "hint": args.hint, "value": args.value, "clear": not args.append})
    elif args.cmd == "scroll":
        req.update({"direction": args.direction, "ref": args.ref})
    elif args.cmd == "swipe":
        req.update({"x1": args.x1, "y1": args.y1, "x2": args.x2, "y2": args.y2, "steps": args.steps, "durationMs": args.duration})
    elif args.cmd == "web-dom":
        req.update({"index": args.index, "filter": args.filter})
    elif args.cmd == "web-eval":
        req.update({"index": args.index, "js": args.js})
    elif args.cmd == "web-click":
        req.update({"index": args.index, "selector": args.selector, "text": args.text})
    elif args.cmd == "web-type":
        req.update({"index": args.index, "selector": args.selector, "placeholder": args.placeholder, "value": args.value, "clear": not args.append})
    elif args.cmd == "prefs":
        req.update({"action": args.action, "name": args.name})
    elif args.cmd == "reflect":
        req.update({"target": args.target, "action": args.action, "filter": args.filter, "member": args.member, "args": args.args})
    elif args.cmd == "activity":
        req.update({"action": args.action, "className": args.className, "intentAction": args.intentAction, "uri": args.uri})

    resp = send_rpc(serial, pkg, req, direct=args.direct)
    print(json.dumps(resp, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
