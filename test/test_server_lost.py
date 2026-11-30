#!/usr/bin/env python3
"""對話中 Server 斷線：對話繼續，對話結束後程式關閉

Python 當假 Server 和假 Peer，起一支真的 ./client_app：
- 對話中 server 斷線（EOF、心跳逾時）→ 程式不關、聊天照常，/skip、/quit、對方 BYE、對方斷線後才關
- 不在對話中 server 斷線 → 立即關閉

用法: python3 test/test_server_lost.py [./client_app_asan]
"""

import os
import socket
import subprocess
import sys
import threading
import time

CLIENT_BIN = sys.argv[1] if len(sys.argv) > 1 else "./client_app"
HOST = "127.0.0.1"
HB_TIMEOUT_S = 6        # 跟 common/protocol.h 一致
CONFIRM_WAIT_S = 2      # CONFIRM_WAIT_MS / 1000
LOST_IN_CHAT = "與 Server 連線中斷，對話結束後程式會關閉"
LOST = "與 Server 連線中斷"

passed = 0
failed = 0


def recv_line(sock, timeout=3.0, pong=True):
    """讀一行；pong=True 時收到 PING 自動回 PONG 再繼續讀。"""
    sock.settimeout(timeout)
    while True:
        buf = b""
        try:
            while b"\n" not in buf:
                ch = sock.recv(1)
                if not ch:
                    break
                buf += ch
        except socket.timeout:
            return None
        if not buf:
            return None
        line = buf.decode("utf-8", errors="replace").rstrip("\r\n")
        if line == "PING" and pong:
            try:
                sock.sendall(b"PONG\n")
            except OSError:
                pass
            continue
        return line


class Client:
    """一支 client_app，另開 thread 收 stdout，可隨時查看輸出。"""

    def __init__(self, srv, nick):
        self.nick = nick
        self.proc = subprocess.Popen(
            [CLIENT_BIN, HOST, str(srv.getsockname()[1]), nick, "music"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        )
        self._out = []
        self._lock = threading.Lock()
        self._t = threading.Thread(target=self._drain, daemon=True)
        self._t.start()
        srv.settimeout(3.0)
        self.conn, _ = srv.accept()
        login = recv_line(self.conn)
        tags = recv_line(self.conn)
        assert login and login.startswith(f"LOGIN {nick} "), f"LOGIN 異常: {login}"
        assert tags == "TAGS music", f"TAGS 異常: {tags}"
        self.lport = int(login.split()[2])
        self.peer = None

    def _drain(self):
        for raw in iter(lambda: self.proc.stdout.read1(4096), b""):
            with self._lock:
                self._out.append(raw)

    def output(self):
        with self._lock:
            return b"".join(self._out).decode("utf-8", errors="replace")

    def wait_output(self, text, timeout):
        end = time.time() + timeout
        while time.time() < end:
            if text in self.output():
                return True
            time.sleep(0.02)
        return False

    def stdin(self, text):
        if self.proc.poll() is None:
            try:
                os.write(self.proc.stdin.fileno(), text.encode("utf-8"))
            except OSError:
                pass

    def alive(self):
        return self.proc.poll() is None

    def wait_exit(self, timeout):
        try:
            return self.proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            return None

    def start_session(self, mid, peer_nick="peer"):
        """client 當 listen 方，假 Peer 連進來，握手完成後送 CONNECTED。"""
        token = f"{mid:032x}"
        self.conn.sendall(f"MATCH {mid} {peer_nick} {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        self.peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.peer.settimeout(3.0)
        self.peer.connect((HOST, self.lport))
        self.peer.sendall(f"HELLO {mid} 1 {token} {peer_nick}\n".encode())
        assert recv_line(self.peer) == f"HELLO_ACK {mid} 1", "握手失敗"
        assert recv_line(self.conn) == f"CONN_RESULT {mid} 1 ok", "沒收到 CONN_RESULT ok"
        self.conn.sendall(f"CONNECTED {mid}\n".encode())
        time.sleep(0.1)

    def close(self):
        if self.alive():
            self.stdin("/quit\n")
            if self.wait_exit(1.0) is None:
                self.proc.kill()
                self.proc.wait()
        self._t.join(timeout=1.0)
        for s in (self.conn, self.peer):
            if s is not None:
                try:
                    s.close()
                except OSError:
                    pass
        for p in (self.proc.stdin, self.proc.stdout):
            try:
                p.close()
            except Exception:
                pass
        out = self.output()
        if "AddressSanitizer" in out or "runtime error:" in out or "ThreadSanitizer" in out:
            raise AssertionError(f"Sanitizer 偵測到錯誤:\n{out}")


def server_eof(c):
    c.conn.close()
    c.conn = None


def assert_chat_still_works(c, tag):
    """client 打字 → 假 Peer 收到 CHAT；假 Peer 送 CHAT → client 印出來。"""
    c.stdin(f"hi-{tag}\n")
    assert recv_line(c.peer, 2.0) == f"CHAT hi-{tag}", "斷線後送不出 CHAT"
    c.peer.sendall(f"CHAT yo-{tag}\n".encode())
    assert c.wait_output(f"yo-{tag}", 2.0), "斷線後收不到對方 CHAT"


def assert_lost_once(c, text):
    n = c.output().count(text)
    assert n == 1, f"「{text}」應該印 1 次，實際 {n} 次\n輸出:\n{c.output()}"


# ==================== 對話中 server 斷線 ====================

def case_01_eof_in_chat_then_skip(srv):
    c = Client(srv, "s01")
    try:
        c.start_session(501)
        server_eof(c)
        assert c.wait_output(LOST_IN_CHAT, 2.0), "沒印對話中斷線提示"
        time.sleep(0.3)
        assert c.alive(), "對話中 server 斷線，程式不該關"
        assert_chat_still_works(c, "a")
        c.stdin("/skip\n")
        assert recv_line(c.peer, 2.0) == "BYE", "/skip 後對方沒收到 BYE"
        assert c.wait_exit(2.0) == 0, "/skip 後程式應以 0 結束"
        assert_lost_once(c, LOST_IN_CHAT)
    finally:
        c.close()


def case_02_eof_in_chat_then_quit(srv):
    c = Client(srv, "s02")
    try:
        c.start_session(502)
        server_eof(c)
        assert c.wait_output(LOST_IN_CHAT, 2.0)
        c.stdin("/quit\n")
        assert recv_line(c.peer, 2.0) == "BYE", "/quit 後對方沒收到 BYE"
        assert c.wait_exit(2.0) == 0
    finally:
        c.close()


def case_03_eof_in_chat_then_peer_bye(srv):
    c = Client(srv, "s03")
    try:
        c.start_session(503)
        server_eof(c)
        assert c.wait_output(LOST_IN_CHAT, 2.0)
        c.peer.sendall(b"BYE\n")
        assert c.wait_exit(2.0) == 0, "對方 BYE 後程式應結束"
        assert "對方結束了對話" in c.output()
    finally:
        c.close()


def case_04_eof_in_chat_then_peer_eof(srv):
    """對方斷線 → 確認中等 PEER_OFFLINE；server 已斷所以等不到，2 秒逾時後結束。
    這也驗證 server 斷線後心跳不會把 select 的 timeout 弄成無限等待。"""
    c = Client(srv, "s04")
    try:
        c.start_session(504)
        server_eof(c)
        assert c.wait_output(LOST_IN_CHAT, 2.0)
        t0 = time.time()
        c.peer.close()
        c.peer = None
        rc = c.wait_exit(CONFIRM_WAIT_S + 2.0)
        assert rc == 0, f"對方斷線後應在約 {CONFIRM_WAIT_S}s 內結束，rc={rc}"
        assert time.time() - t0 >= CONFIRM_WAIT_S - 0.3, "應該等滿確認時間才結束"
        assert "連線中斷" in c.output().split(LOST_IN_CHAT, 1)[1]
    finally:
        c.close()


def case_05_eof_in_chat_idle_past_hb_timeout(srv):
    """server 斷線後閒置超過 HB_TIMEOUT_S：不能再判一次斷線、不能結束。"""
    c = Client(srv, "s05")
    try:
        c.start_session(505)
        server_eof(c)
        assert c.wait_output(LOST_IN_CHAT, 2.0)
        time.sleep(HB_TIMEOUT_S + 1.5)
        assert c.alive(), "閒置超過心跳逾時後程式不該關"
        assert_lost_once(c, LOST_IN_CHAT)
        assert LOST + "\n" not in c.output().replace(LOST_IN_CHAT, ""), "不該再印一般斷線訊息"
        assert_chat_still_works(c, "b")
        c.stdin("/skip\n")
        assert c.wait_exit(2.0) == 0
    finally:
        c.close()


def case_06_hb_timeout_in_chat(srv):
    """server 不回 PONG（連線沒斷）→ 心跳逾時判定斷線，對話繼續。"""
    c = Client(srv, "s06")
    try:
        c.start_session(506)
        # 從這裡開始假 server 完全不讀不回
        assert c.wait_output(LOST_IN_CHAT, HB_TIMEOUT_S + 2.0), "心跳逾時沒觸發"
        time.sleep(HB_TIMEOUT_S * 0.5)
        assert c.alive(), "心跳逾時後程式不該關"
        assert_lost_once(c, LOST_IN_CHAT)
        assert_chat_still_works(c, "c")
        c.stdin("/skip\n")
        assert recv_line(c.peer, 2.0) == "BYE"
        assert c.wait_exit(2.0) == 0
    finally:
        c.close()


def case_07_eof_while_confirming(srv):
    """對方先斷（確認中，core 仍是對話狀態），接著 server 斷 → 不立即關，確認逾時後關。"""
    c = Client(srv, "s07")
    try:
        c.start_session(507)
        c.peer.close()
        c.peer = None
        time.sleep(0.2)
        server_eof(c)
        assert c.wait_output(LOST_IN_CHAT, 2.0), "確認中 server 斷線應走對話中路徑"
        rc = c.wait_exit(CONFIRM_WAIT_S + 2.0)
        assert rc == 0, f"確認逾時後應結束，rc={rc}"
    finally:
        c.close()


# ==================== 不在對話中 server 斷線 ====================

def case_08_eof_while_waiting_match(srv):
    c = Client(srv, "s08")
    try:
        time.sleep(0.1)
        server_eof(c)
        assert c.wait_exit(2.0) == 0, "等配對時 server 斷線應立即結束"
        out = c.output()
        assert LOST in out and LOST_IN_CHAT not in out, f"訊息不對:\n{out}"
    finally:
        c.close()


def case_09_eof_after_skip(srv):
    """對話結束回到等配對後 server 才斷 → 立即結束（不是對話中）。"""
    c = Client(srv, "s09")
    try:
        c.start_session(509)
        c.stdin("/skip\n")
        assert recv_line(c.peer, 2.0) == "BYE"
        assert recv_line(c.conn, 2.0) == "DONE 509 skip"
        time.sleep(0.1)
        server_eof(c)
        assert c.wait_exit(2.0) == 0
        assert LOST_IN_CHAT not in c.output()
    finally:
        c.close()


def case_10_hb_timeout_while_waiting_match(srv):
    c = Client(srv, "s10")
    try:
        t0 = time.time()
        rc = c.wait_exit(HB_TIMEOUT_S + 2.0)
        assert rc == 0, f"等配對時心跳逾時應結束，rc={rc}"
        assert time.time() - t0 >= HB_TIMEOUT_S - 0.5
        out = c.output()
        assert LOST in out and LOST_IN_CHAT not in out
    finally:
        c.close()


def run_case(name, fn, srv):
    global passed, failed
    print(f"[TEST] {name} ... ", end="", flush=True)
    try:
        fn(srv)
        passed += 1
        print("\033[92mPASS\033[0m")
    except Exception as e:
        failed += 1
        print(f"\033[91mFAILED\033[0m ({e})")


def main():
    if not os.path.exists(CLIENT_BIN):
        print(f"找不到 {CLIENT_BIN}，請先編譯")
        sys.exit(1)
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((HOST, 0))
    srv.listen(16)
    print(f"=== 對話中 Server 斷線測試 ({CLIENT_BIN}) ===\n")
    try:
        run_case("01. 對話中 server EOF → 繼續聊天 → /skip 後結束", case_01_eof_in_chat_then_skip, srv)
        run_case("02. 對話中 server EOF → /quit 後結束", case_02_eof_in_chat_then_quit, srv)
        run_case("03. 對話中 server EOF → 對方 BYE 後結束", case_03_eof_in_chat_then_peer_bye, srv)
        run_case("04. 對話中 server EOF → 對方斷線，確認逾時後結束", case_04_eof_in_chat_then_peer_eof, srv)
        run_case("05. 對話中 server EOF 後閒置超過心跳逾時仍正常", case_05_eof_in_chat_idle_past_hb_timeout, srv)
        run_case("06. 對話中心跳逾時 → 繼續聊天 → /skip 後結束", case_06_hb_timeout_in_chat, srv)
        run_case("07. 確認中 server EOF → 確認逾時後結束", case_07_eof_while_confirming, srv)
        run_case("08. 等配對時 server EOF → 立即結束", case_08_eof_while_waiting_match, srv)
        run_case("09. /skip 回等配對後 server EOF → 立即結束", case_09_eof_after_skip, srv)
        run_case("10. 等配對時心跳逾時 → 結束", case_10_hb_timeout_while_waiting_match, srv)
    finally:
        srv.close()
    print("\n" + "=" * 48)
    print(f"測試結果總計: 通過 {passed} 項 / 失敗 {failed} 項")
    print("=" * 48)
    sys.exit(0 if failed == 0 else 1)


if __name__ == "__main__":
    main()
