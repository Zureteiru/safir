#!/usr/bin/env python3
"""Unattended Switch console harness for Safir (FTP :5001 + sys-botbase :6000).

Set SAFIR_HOST or put the Switch address in ~/.safir/host. Store the password
for the safir FTP account in ~/.safir/ftp_pass.
"""
import argparse
import ftplib
import io
import os
import socket
import struct
import subprocess
import sys
import time

def console_host():
    host = os.environ.get("SAFIR_HOST", "").strip()
    if not host:
        try:
            with open(os.path.expanduser("~/.safir/host"), encoding="utf-8") as f:
                host = f.read().strip()
        except FileNotFoundError:
            pass
    if not host:
        raise SystemExit("Set SAFIR_HOST or write the Switch address to ~/.safir/host")
    return host


FTP_PORT = 5001
FTP_USER = "safir"
BOT_PORT = 6000
REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def ftp_pass():
    p = os.path.expanduser("~/.safir/ftp_pass")
    return open(p, "r", encoding="utf-8").read().strip()


def ftp_connect():
    f = ftplib.FTP()
    f.connect(console_host(), FTP_PORT, timeout=15)
    f.login(FTP_USER, ftp_pass())
    return f


def ftp_get_bytes(ftp, path):
    buf = io.BytesIO()
    ftp.retrbinary(f"RETR {path}", buf.write)
    return buf.getvalue()


def ftp_put_bytes(ftp, path, data):
    ftp.storbinary(f"STOR {path}", io.BytesIO(data))


def ftp_list_names(ftp, folder):
    lines = []
    ftp.retrlines(f"LIST {folder}", lines.append)
    out = []
    for ln in lines:
        parts = ln.split()
        if parts:
            name = parts[-1]
            if name not in (".", ".."):
                out.append((ln[0] == "d", name, ln))
    return out


def bot_send(cmds):
    s = socket.create_connection((console_host(), BOT_PORT), timeout=8)
    try:
        for cmd in cmds:
            if cmd.startswith("sleep "):
                time.sleep(int(cmd.split()[1]) / 1000.0)
                continue
            payload = "\r\n".join(cmd.split("|")) + "\r\n"
            s.sendall(payload.encode("ascii"))
            time.sleep(0.05)
    finally:
        s.close()


def bot_query(cmd):
    s = socket.create_connection((console_host(), BOT_PORT), timeout=10)
    s.settimeout(8.0)
    try:
        s.sendall((cmd + "\r\n").encode("ascii"))
        chunks = []
        while True:
            b = s.recv(65536)
            if not b:
                break
            chunks.append(b)
            if b"\n" in b:
                break
        return b"".join(chunks).strip()
    finally:
        s.close()


def send_cmd(ftp, text, wait_sec=4.0):
    data = (text.strip() + "\n").encode("utf-8")
    for attempt in range(3):
        try:
            ftp_put_bytes(ftp, "/sdmc:/switch/safir/cmd.tmp", data)
            ftp.rename("/sdmc:/switch/safir/cmd.tmp", "/sdmc:/switch/safir/cmd")
            break
        except ftplib.error_perm:
            if attempt == 2:
                raise
            time.sleep(0.2)
    deadline = time.time() + wait_sec
    while time.time() < deadline:
        names = [n for _, n, _ in ftp_list_names(ftp, "/sdmc:/switch/safir")]
        if "cmd" not in names:
            return True
        time.sleep(0.15)
    return False


def newest_album_dir_and_files(ftp):
    years = sorted(n for is_dir, n, _ in ftp_list_names(ftp, "/album_sd:") if is_dir and n.isdigit())
    if not years:
        return None, []
    ydir = f"/album_sd:/{years[-1]}"
    months = sorted(n for is_dir, n, _ in ftp_list_names(ftp, ydir) if is_dir and n.isdigit())
    if not months:
        return None, []
    mdir = f"{ydir}/{months[-1]}"
    days = sorted(n for is_dir, n, _ in ftp_list_names(ftp, mdir) if is_dir and n.isdigit())
    if not days:
        return None, []
    ddir = f"{mdir}/{days[-1]}"
    jpgs = sorted(n for is_dir, n, _ in ftp_list_names(ftp, ddir) if not is_dir and n.lower().endswith(".jpg"))
    return ddir, jpgs


def cmd_deploy(args):
    ovl = args.ovl or os.path.join(REPO_ROOT, "dist", "safir.ovl")
    data = open(ovl, "rb").read()
    ftp = ftp_connect()
    try:
        old_ev = ""
        try:
            old_ev = ftp_get_bytes(ftp, "/sdmc:/switch/safir/events.log").decode("utf-8", "replace")
        except ftplib.error_perm:
            pass
        old_hdr = next((l for l in old_ev.splitlines() if "overlay loaded" in l), "")
        ftp_put_bytes(ftp, "/sdmc:/switch/.overlays/safir.ovl", data)
        print(f"uploaded {len(data)} B -> safir.ovl")
        consumed = send_cmd(ftp, "restart", wait_sec=5.0)
        if not consumed:
            print("WARNING: cmd restart not consumed (Safir probably unloaded on console)")
            return 2
        deadline = time.time() + 12.0
        while time.time() < deadline:
            time.sleep(0.4)
            try:
                ev = ftp_get_bytes(ftp, "/sdmc:/switch/safir/events.log").decode("utf-8", "replace")
            except ftplib.error_perm:
                continue
            hdr = next((l for l in ev.splitlines() if "overlay loaded" in l), "")
            if hdr and hdr != old_hdr:
                print(f"restarted: {hdr.strip()}")
                return 0
            if hdr and len(ev.splitlines()) <= 8 and ev != old_ev:
                print(f"restarted: {hdr.strip()}")
                return 0
        print("ERROR: timed out waiting for new events.log after restart")
        return 1
    finally:
        ftp.quit()


def cmd_cmd(args):
    ftp = ftp_connect()
    try:
        ok = send_cmd(ftp, "\n".join(args.text), wait_sec=args.wait)
        print("consumed" if ok else "timeout")
        return 0 if ok else 1
    finally:
        ftp.quit()


def cmd_state(args):
    ftp = ftp_connect()
    try:
        # The UI thread sleeps while hidden. Only the hook thread answers then.
        root = "/sdmc:/switch/safir/"
        snapshots = {"hook_state.txt", "state.txt"}
        for _, name, _ in ftp_list_names(ftp, root.rstrip("/")):
            if name in snapshots:
                ftp.delete(root + name)
        if any(name in snapshots for _, name, _ in ftp_list_names(ftp, root.rstrip("/"))):
            print("ERROR: old state snapshot still present")
            return 1
        if not send_cmd(ftp, "state", wait_sec=3.0):
            print("ERROR: state command timed out")
            return 1
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            time.sleep(0.1)
            try:
                hook = ftp_get_bytes(ftp, root + "hook_state.txt").decode("utf-8", "replace")
                if "status=" not in hook or not hook.endswith("\n"):
                    continue
                if hook.startswith("open=0\n"):
                    print("overlay_open=0")
                elif hook.startswith("open=1\n"):
                    ui = ftp_get_bytes(ftp, root + "state.txt").decode("utf-8", "replace")
                    if ("overlay_open=1" not in ui.splitlines() or not ui.endswith("\n")
                            or not ui.splitlines()[-1].startswith("sel_box=")):
                        continue
                    print("=== state.txt ===")
                    print(ui.strip())
                else:
                    continue
                print("=== hook_state.txt ===")
                print(hook.strip())
                return 0
            except ftplib.error_perm:
                continue
        print("ERROR: no fresh state snapshot")
        return 1
    finally:
        ftp.quit()


def cmd_logs(args):
    os.makedirs(args.out, exist_ok=True)
    ftp = ftp_connect()
    try:
        for fn in ("events.log", "events.prev.log", "hooks.log", "memory.log", "state.txt", "hook_state.txt"):
            try:
                b = ftp_get_bytes(ftp, f"/sdmc:/switch/safir/{fn}")
                open(os.path.join(args.out, fn), "wb").write(b)
                print(f"pulled {fn} ({len(b)} B)")
            except ftplib.error_perm:
                pass
    finally:
        ftp.quit()


def cmd_capture(args):
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    ftp = ftp_connect()
    try:
        ddir, before = newest_album_dir_and_files(ftp)
        bot_send(["click CAPTURE"])
        deadline = time.time() + 6.0
        new_file = None
        new_dir = ddir
        while time.time() < deadline:
            time.sleep(0.35)
            d2, after = newest_album_dir_and_files(ftp)
            if d2 and after:
                if d2 != ddir or after[-1] not in before:
                    new_dir, new_file = d2, after[-1]
                    break
        if not new_file:
            print("ERROR: no new album capture appeared")
            return 1
        data = b""
        for attempt in range(6):
            try:
                data = ftp_get_bytes(ftp, f"{new_dir}/{new_file}")
                break
            except ftplib.error_perm:
                if attempt == 5:
                    raise
                time.sleep(0.25)
        open(args.out, "wb").write(data)
        print(f"captured {new_dir}/{new_file} ({len(data)} B) -> {args.out}")
        return 0
    finally:
        ftp.quit()


def cmd_shot(args):
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    ftp = ftp_connect()
    try:
        try:
            ftp.delete("/sdmc:/switch/safir/shot.fb")
        except ftplib.error_perm:
            pass
        if not send_cmd(ftp, "shot", wait_sec=3.0):
            print("ERROR: cmd shot not consumed")
            return 1
        deadline = time.time() + 4.0
        fb_bytes = b""
        while time.time() < deadline:
            time.sleep(0.25)
            try:
                fb_bytes = ftp_get_bytes(ftp, "/sdmc:/switch/safir/shot.fb")
            except ftplib.error_perm:
                continue
            if len(fb_bytes) >= 16 and fb_bytes[:4] == b"SFB1":
                fw, fh = struct.unpack_from("<2H", fb_bytes, 4)
                if len(fb_bytes) >= 16 + fw * fh * 2:
                    break
        if len(fb_bytes) < 16:
            print("ERROR: shot.fb not written (is Safir open?)")
            return 1
        fb_path = os.path.splitext(args.out)[0] + ".fb"
        open(fb_path, "wb").write(fb_bytes)
        compose = os.path.join(REPO_ROOT, "tools", "compose_shot.py")
        subprocess.check_call([sys.executable, compose, fb_path, args.bg, args.out])
        return 0
    finally:
        ftp.quit()


def cmd_pixelpeek(args):
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    raw = bot_query("pixelPeek")
    if not raw or raw == b"0":
        print(f"ERROR: pixelPeek empty ({len(raw)} B) - is Safir holding caps:sc?")
        return 1
    if raw.startswith(b"\xff\xd8"):
        jpg = raw
    else:
        jpg = bytes.fromhex(raw.decode("ascii"))
    if not jpg.startswith(b"\xff\xd8"):
        print(f"ERROR: pixelPeek did not return JPEG (head={jpg[:8].hex()})")
        return 1
    open(args.out, "wb").write(jpg)
    print(f"pixelPeek {len(jpg)} B -> {args.out}")
    return 0


def cmd_screen(args):
    bot_send(["screenOn" if args.mode == "on" else "screenOff"])
    print(f"screen {args.mode}")


def cmd_btn(args):
    bot_send(args.cmds)
    print("sent:", " ".join(args.cmds))


def cmd_crashes(args):
    ftp = ftp_connect()
    try:
        for folder in ("/sdmc:/atmosphere/crash_reports", "/sdmc:/atmosphere/fatal_reports"):
            try:
                items = ftp_list_names(ftp, folder)
            except ftplib.error_perm:
                items = []
            print(f"=== {folder} ({len(items)}) ===")
            for _, n, ln in items[-10:]:
                print(" ", ln)
    finally:
        ftp.quit()


def main():
    ap = argparse.ArgumentParser()
    sub = ap.add_subparsers(dest="sub", required=True)
    p = sub.add_parser("deploy"); p.add_argument("--ovl", default=""); p.set_defaults(fn=cmd_deploy)
    p = sub.add_parser("cmd"); p.add_argument("--wait", type=float, default=4.0); p.add_argument("text", nargs="+"); p.set_defaults(fn=cmd_cmd)
    p = sub.add_parser("state"); p.set_defaults(fn=cmd_state)
    p = sub.add_parser("logs"); p.add_argument("--out", default=os.path.join(REPO_ROOT, "diag", "live")); p.set_defaults(fn=cmd_logs)
    p = sub.add_parser("capture"); p.add_argument("out"); p.set_defaults(fn=cmd_capture)
    p = sub.add_parser("shot"); p.add_argument("bg"); p.add_argument("out"); p.set_defaults(fn=cmd_shot)
    p = sub.add_parser("pixelpeek"); p.add_argument("out"); p.set_defaults(fn=cmd_pixelpeek)
    p = sub.add_parser("screen"); p.add_argument("mode", choices=("on", "off")); p.set_defaults(fn=cmd_screen)
    p = sub.add_parser("btn"); p.add_argument("cmds", nargs="+"); p.set_defaults(fn=cmd_btn)
    p = sub.add_parser("crashes"); p.set_defaults(fn=cmd_crashes)
    args = ap.parse_args()
    sys.exit(args.fn(args) or 0)


if __name__ == "__main__":
    main()
