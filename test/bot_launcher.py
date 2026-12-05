#!/usr/bin/env python3
"""
12/7 壓力測試 Launcher：一次啟動數百個真實 C 語言 client_app (--bot 模式)
用法:
  python3 test/bot_launcher.py --host 127.0.0.1 --port 9000 --count 250 --duration 15
"""

import argparse
import os
import random
import signal
import subprocess
import sys
import time

# 與 common/protocol.h TAG_NAMES 完全對齊
TAGS_POOL = [
    "music", "game", "movie", "anime",
    "sport", "food", "travel", "tech",
]


def parse_args():
    p = argparse.ArgumentParser(description="Launch multiple real client_app bots")
    p.add_argument("--bin", default="./client_app", help="client_app 執行檔路徑")
    p.add_argument("--host", default="127.0.0.1", help="Server IP")
    p.add_argument("--port", type=int, default=9000, help="Server Port")
    p.add_argument("--count", type=int, default=250, help="啟動的 Bot 數量 (建議 200~500)")
    p.add_argument("--duration", type=int, default=15, help="壓測持續秒數")
    p.add_argument("--batch-size", type=int, default=25, help="每批啟動數量 (避免瞬間打爆 listen backlog)")
    p.add_argument("--batch-delay", type=float, default=0.05, help="每批啟動間隔秒數")
    p.add_argument("--chaos-kill", type=int, default=0, help="壓測中途隨機 SIGKILL 的 Bot 數量 (模擬斷線)")
    return p.parse_args()


def main():
    args = parse_args()
    if not os.path.isfile(args.bin) or not os.access(args.bin, os.X_OK):
        print(f"[ERROR] 找不到可執行檔: {args.bin}，請先執行 make", file=sys.stderr)
        sys.exit(1)

    procs = []
    err_logs = []
    start_t = time.monotonic()

    print(f"=== [Bot Launcher] 準備啟動 {args.count} 支真實 {args.bin} -> {args.host}:{args.port} ===")

    try:
        for i in range(args.count):
            nick = f"bot{i:04d}"
            tags = ",".join(random.sample(TAGS_POOL, random.randint(1, 3)))
            cmd = [args.bin, args.host, str(args.port), nick, tags, "--bot", str(args.duration + 5)]

            p = subprocess.Popen(
                cmd,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
            procs.append((nick, p))

            if (i + 1) % args.batch_size == 0:
                time.sleep(args.batch_delay)

        spawn_elapsed = time.monotonic() - start_t
        print(f"[Bot Launcher] 全數 {len(procs)} 支 Bot 啟動完成 (耗時 {spawn_elapsed:.2f}s)，壓測進行 {args.duration}s...")

        if args.chaos_kill > 0:
            time.sleep(args.duration / 2.0)
            victims = random.sample(procs, min(args.chaos_kill, len(procs)))
            for nick, p in victims:
                if p.poll() is None:
                    p.kill()
            print(f"[Bot Launcher] 已對 {len(victims)} 支 Bot 執行 SIGKILL 模擬網路突斷")
            rem = args.duration - (args.duration / 2.0)
            if rem > 0:
                time.sleep(rem)
        else:
            time.sleep(args.duration)

    finally:
        print("[Bot Launcher] 壓測時間到，發送 SIGTERM 通知所有 Bot 優雅離線...")
        term_sent_pids = set()
        for _, p in procs:
            if p.poll() is None:
                try:
                    p.send_signal(signal.SIGTERM)
                    term_sent_pids.add(p.pid)
                except ProcessLookupError:
                    pass

        clean_exit = 0
        killed_exit = 0
        crash_exit = 0

        for nick, p in procs:
            try:
                _, stderr_bytes = p.communicate(timeout=5.0)
            except subprocess.TimeoutExpired:
                p.kill()
                _, stderr_bytes = p.communicate()

            rc = p.returncode
            stderr_txt = stderr_bytes.decode("utf-8", errors="replace").strip()

            if "AddressSanitizer" in stderr_txt or "runtime error:" in stderr_txt:
                crash_exit += 1
                err_logs.append((nick, rc, stderr_txt))
            elif rc == 0 or (p.pid in term_sent_pids and rc == -signal.SIGTERM):
                clean_exit += 1
            elif rc == -signal.SIGKILL and args.chaos_kill > 0:
                killed_exit += 1
            else:
                crash_exit += 1
                err_logs.append((nick, rc, stderr_txt))

        total_elapsed = time.monotonic() - start_t
        print("\n=== [Bot Launcher] 壓測報告 ===")
        print(f"總啟動數   : {len(procs)}")
        print(f"正常退出(0): {clean_exit}")
        if args.chaos_kill > 0:
            print(f"模擬突斷   : {killed_exit}")
        print(f"異常/崩潰  : {crash_exit}")
        print(f"總耗時     : {total_elapsed:.2f}s")

        if err_logs:
            print("\n[異常詳情 (前 5 筆)]:", file=sys.stderr)
            for nick, rc, msg in err_logs[:5]:
                print(f"  - {nick} (rc={rc}): {msg}", file=sys.stderr)
            sys.exit(1)

        print("RESULT: PASS (所有 Bot 皆正常運行並乾淨回收，無殭屍行程)")


if __name__ == "__main__":
    main()
