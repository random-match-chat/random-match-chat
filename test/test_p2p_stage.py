#!/usr/bin/env python3
"""11/2 Client P2P 連線階段（含換方向）完整 QA + Fuzzing + Chaos Stress 測試套件
對標 server.c 測試等級：
- 22 項單元與邊界狀態機測試
- 非對稱 MATCH 派發時序（connect 搶先 listen 150ms）
- TCP RST (SO_LINGER)、Half-Close、1-Byte 慢速滲透、慢速接收視窗 (SO_SNDTIMEO)
- 畸形封包 Fuzzing（空白、溢位、0x00 注入）與過期狀態機攻擊
- /proc/<pid>/fd 描述符洩漏審計
- 20 支真實 ./client_app 高併發混亂配對壓測

用法: python3 test/test_p2p_stage.py [./client_app_asan]
"""

import asyncio
import os
import random
import socket
import struct
import subprocess
import sys
import time

CLIENT_BIN = sys.argv[1] if len(sys.argv) > 1 else "./client_app"
HOST = "127.0.0.1"

passed = 0
failed = 0


def rst_close(sock):
    if sock is None:
        return
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    except Exception:
        pass
    try:
        sock.close()
    except Exception:
        pass


def recv_line(sock, timeout=3.0):
    """讀一行；client 送來的 PING 當成 heartbeat，回 PONG 後繼續讀（P2P 連線不會有 PING）。"""
    while True:
        line = recv_raw_line(sock, timeout)
        if line != "PING":
            return line
        try:
            sock.sendall(b"PONG\n")
        except OSError:
            pass


def recv_raw_line(sock, timeout=3.0):
    sock.settimeout(timeout)
    buf = b""
    try:
        while b"\n" not in buf:
            chunk = sock.recv(1)
            if not chunk:
                break
            buf += chunk
    except socket.timeout:
        return None
    if not buf:
        return None
    return buf.decode("utf-8", errors="replace").rstrip("\r\n")


def expect_no_line(sock, wait_sec=1.0):
    """wait_sec 秒內不能收到任何訊息；PING 不算，會回 PONG。"""
    end = time.time() + wait_sec
    while True:
        left = end - time.time()
        if left <= 0:
            return
        sock.settimeout(left)
        try:
            data = sock.recv(1024)
        except socket.timeout:
            return
        if not data:
            return
        pings = data.count(b"PING\n")
        for _ in range(pings):
            try:
                sock.sendall(b"PONG\n")
            except OSError:
                pass
        rest = data.replace(b"PING\n", b"")
        if rest:
            raise AssertionError(f"預期無訊息，卻收到: {rest!r}")


def send_stdin(proc, text):
    if proc and proc.poll() is None and proc.stdin:
        try:
            os.write(proc.stdin.fileno(), text.encode("utf-8"))
        except OSError:
            pass


def get_open_fd_count(pid):
    fd_dir = f"/proc/{pid}/fd"
    if os.path.isdir(fd_dir):
        return len(os.listdir(fd_dir))
    return -1


class TestHarness:
    def __init__(self):
        self.srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.srv.bind((HOST, 0))
        self.srv.listen(64)
        self.port = self.srv.getsockname()[1]

    def spawn_client(self, nick, tags="music"):
        proc = subprocess.Popen(
            [CLIENT_BIN, HOST, str(self.port), nick, tags],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
        )
        self.srv.settimeout(3.0)
        conn, _ = self.srv.accept()
        login = recv_line(conn, 3.0)
        tags_line = recv_line(conn, 3.0)
        assert login and login.startswith(f"LOGIN {nick} "), f"LOGIN 異常: {login}"
        assert tags_line == f"TAGS {tags}", f"TAGS 異常: {tags_line}"
        listen_port = int(login.split()[2])
        return proc, conn, listen_port

    def close(self):
        self.srv.close()


def cleanup(proc, conn=None, extra_socks=None):
    if proc is not None and proc.poll() is None:
        send_stdin(proc, "/quit\n")
        try:
            proc.wait(timeout=1.0)
        except Exception:
            proc.kill()
            proc.wait()
    if proc is not None:
        if proc.stdout:
            try:
                out = proc.stdout.read().decode("utf-8", errors="replace")
                if "AddressSanitizer" in out or "runtime error:" in out:
                    raise AssertionError(f"Sanitizer 偵測到錯誤:\n{out}")
            except AssertionError:
                raise
            except Exception:
                pass
        for pipe in (proc.stdin, proc.stdout):
            if pipe:
                try:
                    pipe.close()
                except Exception:
                    pass
    if extra_socks:
        for s in extra_socks:
            if s is not None:
                try:
                    s.close()
                except Exception:
                    pass
    if conn is not None:
        try:
            conn.close()
        except Exception:
            pass


def run_case(name, fn, harness):
    global passed, failed
    print(f"[TEST] {name} ... ", end="", flush=True)
    try:
        fn(harness)
        passed += 1
        print("\033[92mPASS\033[0m")
    except Exception as e:
        failed += 1
        print(f"\033[91mFAILED\033[0m ({e})")


# ==================== 1~22: 基礎與狀態機邊界 ====================

def case_01_connect_ok(h):
    proc, conn, _ = h.spawn_client("c01")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    pconn = None
    try:
        fake_peer.bind((HOST, 0))
        fake_peer.listen(1)
        pport = fake_peer.getsockname()[1]
        token = "a" * 32
        conn.sendall(f"MATCH 101 peer1 {HOST} {pport} {token} connect music\n".encode())
        fake_peer.settimeout(3.0)
        pconn, _ = fake_peer.accept()
        assert recv_line(pconn, 3.0) == f"HELLO 101 1 {token} c01"
        pconn.sendall(b"HELLO_ACK 101 1\n")
        assert recv_line(conn, 3.0) == "CONN_RESULT 101 1 ok"
        conn.sendall(b"CONNECTED 101\n")
        assert recv_line(pconn, 2.0).startswith("ROUND_START 1 ")
        time.sleep(0.05)
        send_stdin(proc, "/quit\n")
        assert recv_line(pconn, 2.0) == "BYE"
        assert recv_line(conn, 2.0) == "QUIT"
    finally:
        cleanup(proc, conn, [fake_peer, pconn])


def case_02_listen_ok(h):
    proc, conn, lport = h.spawn_client("c02")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        token = "b" * 32
        conn.sendall(f"MATCH 102 peer2 {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        fake_peer.settimeout(3.0)
        fake_peer.connect((HOST, lport))
        fake_peer.sendall(f"HELLO 102 1 {token} peer2\n".encode())
        assert recv_line(fake_peer, 3.0) == "HELLO_ACK 102 1"
        assert recv_line(conn, 3.0) == "CONN_RESULT 102 1 ok"
        conn.sendall(b"CONNECTED 102\n")
        time.sleep(0.05)
        send_stdin(proc, "/quit\n")
        assert recv_line(conn, 2.0) == "QUIT"
    finally:
        cleanup(proc, conn, [fake_peer])


def case_03_swap_connect_to_listen(h):
    proc, conn, lport = h.spawn_client("c03")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        tmp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        tmp.bind((HOST, 0))
        dead_port = tmp.getsockname()[1]
        tmp.close()
        token = "c" * 32
        conn.sendall(f"MATCH 103 peer3 {HOST} {dead_port} {token} connect music\n".encode())
        assert recv_line(conn, 5.0) == "CONN_RESULT 103 1 fail"
        conn.sendall(b"SWAP 103 2 listen\n")
        time.sleep(0.05)
        fake_peer.settimeout(3.0)
        fake_peer.connect((HOST, lport))
        fake_peer.sendall(f"HELLO 103 2 {token} peer3\n".encode())
        assert recv_line(fake_peer, 3.0) == "HELLO_ACK 103 2"
        assert recv_line(conn, 3.0) == "CONN_RESULT 103 2 ok"
    finally:
        cleanup(proc, conn, [fake_peer])


def case_04_swap_listen_to_connect(h):
    proc, conn, _ = h.spawn_client("c04")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    pconn = None
    try:
        fake_peer.bind((HOST, 0))
        fake_peer.listen(1)
        pport = fake_peer.getsockname()[1]
        token = "d" * 32
        conn.sendall(f"MATCH 104 peer4 {HOST} {pport} {token} listen music\n".encode())
        assert recv_line(conn, 8.0) == "CONN_RESULT 104 1 fail"
        conn.sendall(b"SWAP 104 2 connect\n")
        fake_peer.settimeout(3.0)
        pconn, _ = fake_peer.accept()
        assert recv_line(pconn, 3.0) == f"HELLO 104 2 {token} c04"
        pconn.sendall(b"HELLO_ACK 104 2\n")
        assert recv_line(conn, 3.0) == "CONN_RESULT 104 2 ok"
    finally:
        cleanup(proc, conn, [fake_peer, pconn])


def case_05_two_rounds_fail_abort_no_ghost_timer(h):
    proc, conn, _ = h.spawn_client("c05")
    try:
        tmp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        tmp.bind((HOST, 0))
        dead_port = tmp.getsockname()[1]
        tmp.close()
        token = "e" * 32
        conn.sendall(f"MATCH 105 peer5 {HOST} {dead_port} {token} connect music\n".encode())
        assert recv_line(conn, 5.0) == "CONN_RESULT 105 1 fail"
        conn.sendall(b"SWAP 105 2 listen\n")
        assert recv_line(conn, 8.0) == "CONN_RESULT 105 2 fail"
        conn.sendall(b"ABORT 105\n")
        expect_no_line(conn, wait_sec=5.5)
        send_stdin(proc, "/quit\n")
        assert recv_line(conn, 2.0) == "QUIT"
    finally:
        cleanup(proc, conn)


def case_06_silent_peer_no_hello_ack(h):
    proc, conn, _ = h.spawn_client("c06")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    pconn = None
    try:
        fake_peer.bind((HOST, 0))
        fake_peer.listen(1)
        pport = fake_peer.getsockname()[1]
        token = "f" * 32
        conn.sendall(f"MATCH 106 peer6 {HOST} {pport} {token} connect music\n".encode())
        fake_peer.settimeout(3.0)
        pconn, _ = fake_peer.accept()
        assert recv_line(pconn, 3.0) == f"HELLO 106 1 {token} c06"
        assert recv_line(conn, 8.0) == "CONN_RESULT 106 1 fail"
    finally:
        cleanup(proc, conn, [fake_peer, pconn])


def case_07_peer_eof_before_hello_ack(h):
    proc, conn, _ = h.spawn_client("c07")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    pconn = None
    try:
        fake_peer.bind((HOST, 0))
        fake_peer.listen(1)
        pport = fake_peer.getsockname()[1]
        token = "1" * 32
        conn.sendall(f"MATCH 107 peer7 {HOST} {pport} {token} connect music\n".encode())
        fake_peer.settimeout(3.0)
        pconn, _ = fake_peer.accept()
        recv_line(pconn, 3.0)
        t0 = time.time()
        pconn.close()
        res = recv_line(conn, 2.0)
        assert res == "CONN_RESULT 107 1 fail" and (time.time() - t0) < 1.5
    finally:
        cleanup(proc, conn, [fake_peer])


def case_08_inbound_silent_peer_no_hello(h):
    proc, conn, lport = h.spawn_client("c08")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        token = "2" * 32
        conn.sendall(f"MATCH 108 peer8 {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        fake_peer.settimeout(3.0)
        fake_peer.connect((HOST, lport))
        assert recv_line(conn, 8.0) == "CONN_RESULT 108 1 fail"
    finally:
        cleanup(proc, conn, [fake_peer])


def case_09_wrong_token_rejected(h):
    proc, conn, lport = h.spawn_client("c09")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        token = "3" * 32
        conn.sendall(f"MATCH 109 peer9 {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        fake_peer.settimeout(3.0)
        fake_peer.connect((HOST, lport))
        fake_peer.sendall(f"HELLO 109 1 {'9'*32} peer9\n".encode())
        assert recv_line(fake_peer, 2.0) is None
        assert recv_line(conn, 2.0) == "CONN_RESULT 109 1 fail"
    finally:
        cleanup(proc, conn, [fake_peer])


def case_10_wrong_nick_rejected(h):
    proc, conn, lport = h.spawn_client("c10")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        token = "4" * 32
        conn.sendall(f"MATCH 110 real_peer {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        fake_peer.settimeout(3.0)
        fake_peer.connect((HOST, lport))
        fake_peer.sendall(f"HELLO 110 1 {token} imposter\n".encode())
        assert recv_line(fake_peer, 2.0) is None
        assert recv_line(conn, 2.0) == "CONN_RESULT 110 1 fail"
    finally:
        cleanup(proc, conn, [fake_peer])


def case_11_wrong_mid_round_or_malformed_hello(h):
    proc, conn, lport = h.spawn_client("c11")
    fp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        token = "5" * 32
        conn.sendall(f"MATCH 111 peer11 {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        fp.settimeout(3.0)
        fp.connect((HOST, lport))
        fp.sendall(f"HELLO 111 2 {token} peer11 extra_field\n".encode())
        assert recv_line(fp, 2.0) is None
        assert recv_line(conn, 2.0) == "CONN_RESULT 111 1 fail"
    finally:
        cleanup(proc, conn, [fp])


def case_12_bogus_hello_ack_rejected(h):
    proc, conn, _ = h.spawn_client("c12")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    pconn = None
    try:
        fake_peer.bind((HOST, 0))
        fake_peer.listen(1)
        pport = fake_peer.getsockname()[1]
        token = "6" * 32
        conn.sendall(f"MATCH 112 peer12 {HOST} {pport} {token} connect music\n".encode())
        fake_peer.settimeout(3.0)
        pconn, _ = fake_peer.accept()
        recv_line(pconn, 3.0)
        pconn.sendall(b"HELLO_ACK 999 1\n")
        assert recv_line(conn, 2.0) == "CONN_RESULT 112 1 fail"
    finally:
        cleanup(proc, conn, [fake_peer, pconn])


def case_13_tcp_fragment_and_coalesce(h):
    proc, conn, _ = h.spawn_client("c13")
    fp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    pconn = None
    try:
        fp.bind((HOST, 0))
        fp.listen(1)
        pport = fp.getsockname()[1]
        token = "8" * 32
        conn.sendall(f"MATCH 113 peer13 {HOST} {pport} {token} connect music\n".encode())
        fp.settimeout(3.0)
        pconn, _ = fp.accept()
        recv_line(pconn, 3.0)
        pconn.sendall(b"HELLO_ACK 113 1\nCHAT early_hello\n")
        assert recv_line(conn, 3.0) == "CONN_RESULT 113 1 ok"
        conn.sendall(b"CONNECTED 113\n")
        assert recv_line(pconn, 2.0).startswith("ROUND_START 1 ")
        time.sleep(0.05)
        send_stdin(proc, "/quit\n")
        assert recv_line(pconn, 2.0) == "BYE"
        assert recv_line(conn, 2.0) == "QUIT"
    finally:
        cleanup(proc, conn, [fp, pconn])


def case_14_delayed_connected_no_ghost_timeout(h):
    proc, conn, lport = h.spawn_client("c14")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        token = "a1" * 16
        conn.sendall(f"MATCH 114 peer14 {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        fake_peer.settimeout(3.0)
        fake_peer.connect((HOST, lport))
        fake_peer.sendall(f"HELLO 114 1 {token} peer14\n".encode())
        assert recv_line(fake_peer, 3.0) == "HELLO_ACK 114 1"
        assert recv_line(conn, 3.0) == "CONN_RESULT 114 1 ok"
        expect_no_line(conn, wait_sec=5.5)
        conn.sendall(b"CONNECTED 114\n")
        time.sleep(0.05)
        send_stdin(proc, "/skip\n")
        assert recv_line(fake_peer, 2.0) == "BYE"
        assert recv_line(conn, 2.0) == "DONE 114 skip"
    finally:
        cleanup(proc, conn, [fake_peer])


def case_15_mid_handshake_abort(h):
    proc, conn, lport = h.spawn_client("c15")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        token = "d4" * 16
        conn.sendall(f"MATCH 115 peer15 {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        conn.sendall(b"ABORT 999\nABORT 115\n")
        time.sleep(0.05)
        conn.sendall(f"MATCH 116 peer15b {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        fake_peer.settimeout(3.0)
        fake_peer.connect((HOST, lport))
        fake_peer.sendall(f"HELLO 116 1 {token} peer15b\n".encode())
        assert recv_line(fake_peer, 3.0) == "HELLO_ACK 116 1"
        assert recv_line(conn, 3.0) == "CONN_RESULT 116 1 ok"
    finally:
        cleanup(proc, conn, [fake_peer])


def case_16_multi_match_lifecycle(h):
    proc, conn, lport = h.spawn_client("c16")
    fp1 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    fp2 = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    pconn1 = None
    try:
        fp1.bind((HOST, 0))
        fp1.listen(1)
        pport1 = fp1.getsockname()[1]
        tok1 = "b1" * 16
        conn.sendall(f"MATCH 1161 peerA {HOST} {pport1} {tok1} connect music\n".encode())
        fp1.settimeout(3.0)
        pconn1, _ = fp1.accept()
        assert recv_line(pconn1, 3.0) == f"HELLO 1161 1 {tok1} c16"
        pconn1.sendall(b"HELLO_ACK 1161 1\n")
        assert recv_line(conn, 3.0) == "CONN_RESULT 1161 1 ok"
        conn.sendall(b"CONNECTED 1161\n")
        assert recv_line(pconn1, 2.0).startswith("ROUND_START 1 ")
        time.sleep(0.05)
        send_stdin(proc, "/skip\n")
        assert recv_line(pconn1, 2.0) == "BYE"
        assert recv_line(conn, 2.0) == "DONE 1161 skip"
        pconn1.close()

        tok2 = "c2" * 16
        conn.sendall(f"MATCH 1162 peerB {HOST} 9999 {tok2} listen music\n".encode())
        time.sleep(0.05)
        fp2.settimeout(3.0)
        fp2.connect((HOST, lport))
        fp2.sendall(f"HELLO 1162 1 {tok2} peerB\n".encode())
        assert recv_line(fp2, 3.0) == "HELLO_ACK 1162 1"
        assert recv_line(conn, 3.0) == "CONN_RESULT 1162 1 ok"
        conn.sendall(b"CONNECTED 1162\n")
        time.sleep(0.05)
        send_stdin(proc, "/quit\n")
        assert recv_line(fp2, 2.0) == "BYE"
        assert recv_line(conn, 2.0) == "QUIT"
    finally:
        cleanup(proc, conn, [fp1, fp2, pconn1])


def case_17_nonblocking_einprogress_timeout(h):
    proc, conn, _ = h.spawn_client("c17")
    blackhole = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    fillers = []
    try:
        blackhole.bind((HOST, 0))
        blackhole.listen(0)
        bport = blackhole.getsockname()[1]
        for _ in range(3):
            s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            s.setblocking(False)
            try:
                s.connect((HOST, bport))
            except BlockingIOError:
                pass
            fillers.append(s)
        token = "e7" * 16
        conn.sendall(f"MATCH 117 peer17 {HOST} {bport} {token} connect music\n".encode())
        assert recv_line(conn, 6.0) == "CONN_RESULT 117 1 fail"
    finally:
        cleanup(proc, conn, [blackhole] + fillers)


def case_18_real_two_clients_p2p_handshake(h):
    proc_a, conn_a, lport_a = h.spawn_client("alice")
    proc_b, conn_b, lport_b = h.spawn_client("bob")
    try:
        token = "f8" * 16
        conn_b.sendall(f"MATCH 201 alice {HOST} {lport_a} {token} listen music\n".encode())
        conn_a.sendall(f"MATCH 201 bob {HOST} {lport_b} {token} connect music\n".encode())
        assert recv_line(conn_a, 3.0) == "CONN_RESULT 201 1 ok"
        assert recv_line(conn_b, 3.0) == "CONN_RESULT 201 1 ok"
        conn_a.sendall(b"CONNECTED 201\n")
        conn_b.sendall(b"CONNECTED 201\n")
        time.sleep(0.05)
        send_stdin(proc_a, "/skip\n")
        assert recv_line(conn_a, 2.0) == "DONE 201 skip"
    finally:
        cleanup(proc_a, conn_a)
        cleanup(proc_b, conn_b)


def case_19_real_two_clients_mid_wait_cross_swap(h):
    proc_a, conn_a, lport_a = h.spawn_client("alice2")
    proc_b, conn_b, _ = h.spawn_client("bob2")
    try:
        tmp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        tmp.bind((HOST, 0))
        dead_port = tmp.getsockname()[1]
        tmp.close()
        token = "9a" * 16
        conn_b.sendall(f"MATCH 202 alice2 {HOST} {lport_a} {token} listen music\n".encode())
        conn_a.sendall(f"MATCH 202 bob2 {HOST} {dead_port} {token} connect music\n".encode())
        assert recv_line(conn_a, 3.0) == "CONN_RESULT 202 1 fail"
        conn_a.sendall(b"SWAP 202 2 listen\n")
        conn_b.sendall(b"SWAP 202 2 connect\n")
        assert recv_line(conn_a, 3.0) == "CONN_RESULT 202 2 ok"
        assert recv_line(conn_b, 3.0) == "CONN_RESULT 202 2 ok"
    finally:
        cleanup(proc_a, conn_a)
        cleanup(proc_b, conn_b)


def case_20_oversized_line_lb_bad_during_handshake(h):
    proc, conn, lport = h.spawn_client("c20")
    fake_peer = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        token = "1b" * 16
        conn.sendall(f"MATCH 120 peer20 {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        fake_peer.settimeout(3.0)
        fake_peer.connect((HOST, lport))
        fake_peer.sendall(b"A" * 2500)
        assert recv_line(conn, 2.0) == "CONN_RESULT 120 1 fail"
    finally:
        cleanup(proc, conn, [fake_peer])


def case_21_server_eof_mid_handshake_clean_exit(h):
    proc, conn, _ = h.spawn_client("c21")
    try:
        token = "2c" * 16
        conn.sendall(f"MATCH 121 peer21 {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        conn.close()
        assert proc.wait(timeout=2.0) == 0
    finally:
        cleanup(proc, None)


def case_22_cli_args_and_nick_validation(_h):
    for cmd in [
        [CLIENT_BIN, HOST, "8888", "only3args"],
        [CLIENT_BIN, HOST, "8888", "this_nick_is_over_15_chars", "music"],
        [CLIENT_BIN, HOST, "8888", "bad nick", "music"],
        [CLIENT_BIN, HOST, "1", "validnick", "music"],
    ]:
        res = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=2.0)
        assert res.returncode != 0


# ==================== 23~30: 對標 server.c 的進階混沌與防禦測試 ====================

def case_23_asymmetric_match_connect_arrives_before_listen(h):
    """模擬 server.c 實際派發順序：connect 方比 listen 方早 150ms 收到 MATCH 並發起連線"""
    proc_conn, conn_c, lport_c = h.spawn_client("early_conn")
    proc_list, conn_l, lport_l = h.spawn_client("late_list")
    try:
        token = "3d" * 16
        # 先只送給 connect 方，讓它立刻 connect() 到 listen 方的 kernel backlog
        conn_c.sendall(f"MATCH 230 late_list {HOST} {lport_l} {token} connect music\n".encode())
        time.sleep(0.15)
        # 150ms 後才送給 listen 方，驗證它不會在 WAIT_MATCH 誤殺對手的連線！
        conn_l.sendall(f"MATCH 230 early_conn {HOST} {lport_c} {token} listen music\n".encode())

        assert recv_line(conn_c, 3.0) == "CONN_RESULT 230 1 ok", "搶先連線被誤殺！"
        assert recv_line(conn_l, 3.0) == "CONN_RESULT 230 1 ok", "被動方未從 backlog 接手！"
    finally:
        cleanup(proc_conn, conn_c)
        cleanup(proc_list, conn_l)


def case_24_tcp_rst_during_handshake(h):
    """對標 server.c rst_close：握手中途對手發送 TCP RST (SO_LINGER=0)"""
    proc, conn, _ = h.spawn_client("c24")
    fp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    pconn = None
    try:
        fp.bind((HOST, 0))
        fp.listen(1)
        pport = fp.getsockname()[1]
        token = "4e" * 16
        conn.sendall(f"MATCH 240 peer24 {HOST} {pport} {token} connect music\n".encode())
        fp.settimeout(3.0)
        pconn, _ = fp.accept()
        recv_line(pconn, 3.0)
        rst_close(pconn)
        pconn = None
        assert recv_line(conn, 2.0) == "CONN_RESULT 240 1 fail"
    finally:
        cleanup(proc, conn, [fp, pconn])


def case_25_slow_1byte_drip_and_half_close(h):
    """對標 server.c 1-byte 慢速滲透與 TCP Half-Close (SHUT_WR)"""
    proc, conn, lport = h.spawn_client("c25")
    fp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        token = "5f" * 16
        conn.sendall(f"MATCH 250 peer25 {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        fp.settimeout(3.0)
        fp.connect((HOST, lport))
        msg = f"HELLO 250 1 {token} peer25\n".encode()
        for b in msg:
            fp.sendall(bytes([b]))
            time.sleep(0.01)
        fp.shutdown(socket.SHUT_WR)
        assert recv_line(fp, 3.0) == "HELLO_ACK 250 1"
        assert recv_line(conn, 3.0) == "CONN_RESULT 250 1 ok"
    finally:
        cleanup(proc, conn, [fp])


def case_26_frozen_peer_sndtimeo_protection(h):
    """對標 server.c scenario_slow：對手不讀資料且接收視窗塞滿時，SO_SNDTIMEO 必須阻斷卡死"""
    proc, conn, _ = h.spawn_client("c26")
    fp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    pconn = None
    try:
        fp.bind((HOST, 0))
        fp.listen(1)
        pport = fp.getsockname()[1]
        token = "6a" * 16
        conn.sendall(f"MATCH 260 peer26 {HOST} {pport} {token} connect music\n".encode())
        fp.settimeout(3.0)
        pconn, _ = fp.accept()
        # 縮小接收緩衝並刻意不讀取，測試 Client 仍能正常超時並回應 Server ABORT
        pconn.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024)
        assert recv_line(conn, 8.0) == "CONN_RESULT 260 1 fail"
        conn.sendall(b"ABORT 260\n")
        time.sleep(0.05)
        send_stdin(proc, "/quit\n")
        assert recv_line(conn, 2.0) == "QUIT"
    finally:
        cleanup(proc, conn, [fp, pconn])


def case_27_malformed_fuzzing_and_null_byte_injection(h):
    """對標 server.c test_edge.py：畸形 MATCH 欄位、溢位 Port、無效 IP 與 \\0 空字元注入"""
    proc, conn, lport = h.spawn_client("c27")
    fp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        token = "7b" * 16
        # 1. 畸形/溢位 MATCH
        conn.sendall(b"MATCH   270\n")
        conn.sendall(f"MATCH 271 peer27 999.999.999.999 8080 {token} connect music\n".encode())
        assert recv_line(conn, 2.0) == "CONN_RESULT 271 1 fail"
        conn.sendall(b"ABORT 271\n")

        conn.sendall(f"MATCH 272 peer27 {HOST} 999999 {token} connect music\n".encode())
        assert recv_line(conn, 2.0) == "CONN_RESULT 272 1 fail"
        conn.sendall(b"ABORT 272\n")

        # 2. 合法 MATCH 後，Peer 注入內含 \0 的惡意 HELLO（觸發 linebuf LB_BAD）
        conn.sendall(f"MATCH 273 peer27 {HOST} 9999 {token} listen music\n".encode())
        time.sleep(0.05)
        fp.settimeout(3.0)
        fp.connect((HOST, lport))
        fp.sendall(f"HELLO 273 1 {token}\x00 peer27\n".encode())
        assert recv_line(conn, 2.0) == "CONN_RESULT 273 1 fail"
    finally:
        cleanup(proc, conn, [fp])


def case_28_stale_and_out_of_order_state_attacks(h):
    """對標 server.c 狀態機時序違規防禦：未握手先送 CONNECTED、CHAT 中途收到過期 ABORT/SWAP"""
    proc, conn, _ = h.spawn_client("c28")
    fp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    pconn = None
    try:
        fp.bind((HOST, 0))
        fp.listen(1)
        pport = fp.getsockname()[1]
        token = "8c" * 16

        # 在 WAIT_MATCH 收到過期 CONNECTED / SWAP / ABORT 應全部忽略
        conn.sendall(b"CONNECTED 999\nSWAP 999 2 listen\nABORT 999\n")
        time.sleep(0.05)

        conn.sendall(f"MATCH 280 peer28 {HOST} {pport} {token} connect music\n".encode())
        fp.settimeout(3.0)
        pconn, _ = fp.accept()
        recv_line(pconn, 3.0)

        # 尚未回報 CONN_RESULT ok 前，提前送 CONNECTED 280 必須被忽略（不可繞過握手）
        conn.sendall(b"CONNECTED 280\n")
        time.sleep(0.05)

        # 完成正常握手並進入 CHAT
        pconn.sendall(b"HELLO_ACK 280 1\n")
        assert recv_line(conn, 3.0) == "CONN_RESULT 280 1 ok"
        conn.sendall(b"CONNECTED 280\n")
        assert recv_line(pconn, 2.0).startswith("ROUND_START 1 ")
        time.sleep(0.05)

        # 進入 CHAT 後收到過期 ABORT 280 或 SWAP 280 2 listen 必須被忽略，不可拆散對話
        conn.sendall(b"ABORT 280\nSWAP 280 2 listen\n")
        time.sleep(0.05)
        send_stdin(proc, "/skip\n")
        assert recv_line(pconn, 2.0) == "BYE"
        assert recv_line(conn, 2.0) == "DONE 280 skip"
    finally:
        cleanup(proc, conn, [fp, pconn])


def case_29_fd_leak_audit_across_10_cycles(h):
    """對標 server.c /proc/<pid>/fd 檢查：連續 10 輪成功/失敗配對後開啟 FD 數量必須 0 洩漏"""
    proc, conn, lport = h.spawn_client("c29")
    try:
        time.sleep(0.05)
        baseline_fds = get_open_fd_count(proc.pid)

        tmp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        tmp.bind((HOST, 0))
        dead_port = tmp.getsockname()[1]
        tmp.close()

        for i in range(10):
            mid = 300 + i
            tok = f"{i:032x}"
            if i % 2 == 0:
                # 失敗 + ABORT 輪迴
                conn.sendall(f"MATCH {mid} p {HOST} {dead_port} {tok} connect music\n".encode())
                assert recv_line(conn, 3.0) == f"CONN_RESULT {mid} 1 fail"
                conn.sendall(f"ABORT {mid}\n".encode())
            else:
                # 成功 + /skip 輪迴
                fp = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                conn.sendall(f"MATCH {mid} p {HOST} 9999 {tok} listen music\n".encode())
                time.sleep(0.02)
                fp.settimeout(2.0)
                fp.connect((HOST, lport))
                fp.sendall(f"HELLO {mid} 1 {tok} p\n".encode())
                assert recv_line(fp, 2.0) == f"HELLO_ACK {mid} 1"
                assert recv_line(conn, 2.0) == f"CONN_RESULT {mid} 1 ok"
                conn.sendall(f"CONNECTED {mid}\n".encode())
                time.sleep(0.02)
                send_stdin(proc, "/skip\n")
                assert recv_line(fp, 2.0) == "BYE"
                assert recv_line(conn, 2.0) == f"DONE {mid} skip"
                fp.close()

        time.sleep(0.05)
        final_fds = get_open_fd_count(proc.pid)
        if baseline_fds > 0:
            assert final_fds == baseline_fds, f"FD 洩漏！初始={baseline_fds}, 結束={final_fds}"
    finally:
        cleanup(proc, conn)


def case_30_concurrent_20_clients_chaos_stress(_h):
    """對標 server.c stress.py：20 支真實 ./client_app 同時隨機配對、不對稱延遲、SWAP 與 /skip 混亂壓測"""
    async def run_chaos():
        N = 20
        clients = {}
        matches = {}
        violations = []
        next_mid = 1000
        waiting = []

        def schedule_skip(p):
            if p.returncode is None and p.stdin is not None and not p.stdin.is_closing():
                try:
                    p.stdin.write(b"/skip\n")
                except Exception:
                    pass

        async def handle_client(r, w):
            nonlocal next_mid
            try:
                login = (await asyncio.wait_for(r.readline(), timeout=3.0)).decode().strip()
                tags = (await asyncio.wait_for(r.readline(), timeout=3.0)).decode().strip()
                parts = login.split()
                nick, lport = parts[1], int(parts[2])
                c = clients[nick]
                c["r"], c["w"], c["lport"], c["state"] = r, w, lport, "WAIT"
                waiting.append(nick)
                await try_match()

                while True:
                    line_b = await r.readline()
                    if not line_b:
                        break
                    line = line_b.decode().strip()
                    f = line.split()
                    if not f:
                        continue
                    if f[0] == "QUIT":
                        break
                    elif f[0] == "CONN_RESULT":
                        mid, rnd, ok = int(f[1]), int(f[2]), f[3]
                        m = matches.get(mid)
                        if not m or m["round"] != rnd:
                            violations.append(f"{nick} 送出過期或無效 CONN_RESULT: {line}")
                            continue
                        if m["a"] == nick:
                            m["res_a"] = ok
                        elif m["b"] == nick:
                            m["res_b"] = ok
                        if m["res_a"] is not None and m["res_b"] is not None:
                            if m["res_a"] == "ok" and m["res_b"] == "ok":
                                clients[m["a"]]["state"] = "CHAT"
                                clients[m["b"]]["state"] = "CHAT"
                                clients[m["a"]]["w"].write(f"CONNECTED {mid}\n".encode())
                                clients[m["b"]]["w"].write(f"CONNECTED {mid}\n".encode())
                                victim = random.choice([m["a"], m["b"]])
                                asyncio.get_running_loop().call_later(
                                    0.08, schedule_skip, clients[victim]["proc"]
                                )
                            elif m["round"] == 1:
                                m["round"] = 2
                                m["res_a"] = m["res_b"] = None
                                clients[m["a"]]["w"].write(f"SWAP {mid} 2 listen\n".encode())
                                await asyncio.sleep(0.02)
                                clients[m["b"]]["w"].write(f"SWAP {mid} 2 connect\n".encode())
                            else:
                                clients[m["a"]]["w"].write(f"ABORT {mid}\n".encode())
                                clients[m["b"]]["w"].write(f"ABORT {mid}\n".encode())
                                for u in (m["a"], m["b"]):
                                    clients[u]["state"] = "WAIT"
                                    waiting.append(u)
                                await try_match()
                    elif f[0] == "DONE":
                        mid = int(f[1])
                        m = matches.get(mid)
                        if m:
                            other = m["b"] if m["a"] == nick else m["a"]
                            if clients[other]["state"] == "CHAT":
                                clients[other]["w"].write(f"PEER_OFFLINE {mid}\n".encode())
                        c["state"] = "WAIT"
                        waiting.append(nick)
                        await try_match()
            except Exception as ex:
                violations.append(f"handler 例外: {ex}")
            finally:
                try:
                    w.close()
                    await w.wait_closed()
                except Exception:
                    pass

        async def try_match():
            nonlocal next_mid
            while len(waiting) >= 2:
                a = waiting.pop(0)
                b = waiting.pop(0)
                if clients[a]["state"] != "WAIT" or clients[b]["state"] != "WAIT":
                    continue
                mid = next_mid
                next_mid += 1
                tok = f"{mid:032x}"
                clients[a]["state"] = "CONN"
                clients[b]["state"] = "CONN"
                matches[mid] = {"a": a, "b": b, "round": 1, "res_a": None, "res_b": None}
                if random.random() < 0.5:
                    clients[a]["w"].write(
                        f"MATCH {mid} {b} {HOST} {clients[b]['lport']} {tok} connect music\n".encode()
                    )
                    await asyncio.sleep(random.uniform(0.0, 0.04))
                    clients[b]["w"].write(
                        f"MATCH {mid} {a} {HOST} {clients[a]['lport']} {tok} listen music\n".encode()
                    )
                else:
                    clients[b]["w"].write(
                        f"MATCH {mid} {a} {HOST} {clients[a]['lport']} {tok} listen music\n".encode()
                    )
                    await asyncio.sleep(random.uniform(0.0, 0.04))
                    clients[a]["w"].write(
                        f"MATCH {mid} {b} {HOST} {clients[b]['lport']} {tok} connect music\n".encode()
                    )

        server = await asyncio.start_server(handle_client, HOST, 0)
        port = server.sockets[0].getsockname()[1]
        procs = []
        drain_tasks = []
        outputs = {}

        async def drain_stdout(nick, stream):
            chunks = []
            while True:
                data = await stream.read(4096)
                if not data:
                    break
                chunks.append(data)
            outputs[nick] = b"".join(chunks).decode("utf-8", errors="replace")

        for i in range(N):
            nick = f"stress{i:02d}"
            p = await asyncio.create_subprocess_exec(
                CLIENT_BIN, HOST, str(port), nick, "music",
                stdin=asyncio.subprocess.PIPE,
                stdout=asyncio.subprocess.PIPE,
                stderr=asyncio.subprocess.STDOUT,
            )
            clients[nick] = {"proc": p, "state": "NEW"}
            procs.append((nick, p))
            drain_tasks.append(asyncio.create_task(drain_stdout(nick, p.stdout)))
            await asyncio.sleep(0.02)

        await asyncio.sleep(4.0)

        for _, p in procs:
            if p.returncode is None and p.stdin and not p.stdin.is_closing():
                try:
                    p.stdin.write(b"/quit\n")
                    await p.stdin.drain()
                except Exception:
                    pass

        for nick, p in procs:
            rc = await asyncio.wait_for(p.wait(), timeout=3.0)
            if p.stdin:
                p.stdin.close()
            if rc != 0:
                violations.append(f"{nick} 異常退出 rc={rc}")

        await asyncio.gather(*drain_tasks, return_exceptions=True)
        for nick, out in outputs.items():
            if "AddressSanitizer" in out or "runtime error:" in out:
                violations.append(f"{nick} Sanitizer 錯誤:\n{out}")

        server.close()
        await asyncio.wait_for(server.wait_closed(), timeout=3.0)
        assert len(matches) >= 15, f"完成配對場次過少: {len(matches)}"
        assert not violations, f"壓測違規: {violations}"

    asyncio.run(asyncio.wait_for(run_chaos(), timeout=15.0))


def main():
    if not os.path.exists(CLIENT_BIN):
        print(f"找不到 {CLIENT_BIN}，請先編譯")
        sys.exit(1)

    h = TestHarness()
    print(f"=== 開始執行 11/2 P2P 連線階段 30 項 QA + Chaos Stress 測試 ({CLIENT_BIN}) ===\n")
    try:
        run_case("01. 主動連線成功 (connect -> HELLO -> HELLO_ACK -> ok)", case_01_connect_ok, h)
        run_case("02. 被動監聽成功 (listen -> accept -> HELLO -> ok)", case_02_listen_ok, h)
        run_case("03. 換方向 (Round 1 connect 失敗 -> SWAP 2 listen 成功)", case_03_swap_connect_to_listen, h)
        run_case("04. 反向換方向 (Round 1 listen 逾時 -> SWAP 2 connect 成功)", case_04_swap_listen_to_connect, h)
        run_case("05. 兩輪皆失敗後 ABORT (計時器歸零、無幽靈 fail)", case_05_two_rounds_fail_abort_no_ghost_timer, h)
        run_case("06. 主動連上 TCP 後對方沉默 (HELLO_ACK 逾時回報 fail)", case_06_silent_peer_no_hello_ack, h)
        run_case("07. 主動連上 TCP 後對方秒斷線 (EOF 即時回報 fail)", case_07_peer_eof_before_hello_ack, h)
        run_case("08. 被動連入 TCP 後對方沉默 (無 HELLO 逾時回報 fail)", case_08_inbound_silent_peer_no_hello, h)
        run_case("09. 身分驗證防禦: 錯誤 Token 拒絕握手", case_09_wrong_token_rejected, h)
        run_case("10. 身分驗證防禦: 錯誤暱稱拒絕握手", case_10_wrong_nick_rejected, h)
        run_case("11. 身分驗證防禦: 錯誤輪次/多餘欄位 HELLO 立即失敗", case_11_wrong_mid_round_or_malformed_hello, h)
        run_case("12. 偽造/過期 HELLO_ACK 立即拒絕", case_12_bogus_hello_ack_rejected, h)
        run_case("13. TCP 黏包順序保護 (HELLO_ACK + early CHAT)", case_13_tcp_fragment_and_coalesce, h)
        run_case("14. 握手後 CONNECTED 延遲到達 (計時器歸零驗證)", case_14_delayed_connected_no_ghost_timeout, h)
        run_case("15. 握手中途 ABORT 與後續配對恢復", case_15_mid_handshake_abort, h)
        run_case("16. 多場連續配對與角色切換生命週期 (/skip -> 下一場)", case_16_multi_match_lifecycle, h)
        run_case("17. 非阻塞 connect() EINPROGRESS 與 CONNECT_TIMEOUT_S", case_17_nonblocking_einprogress_timeout, h)
        run_case("18. 真實雙 Client 端對端直連握手 (無 Python 假 Peer)", case_18_real_two_clients_p2p_handshake, h)
        run_case("19. 真實雙 Client 跨狀態中途 SWAP 角色互換", case_19_real_two_clients_mid_wait_cross_swap, h)
        run_case("20. 握手期間超長行溢位 (LB_BAD) 立即拒絕", case_20_oversized_line_lb_bad_during_handshake, h)
        run_case("21. 握手中途 Server 斷線 (EOF) 乾淨退出防禦", case_21_server_eof_mid_handshake_clean_exit, h)
        run_case("22. 啟動參數與暱稱格式驗證 (proto_nick_valid)", case_22_cli_args_and_nick_validation, h)
        run_case("23. [Chaos] 非對稱派發: connect 早於 listen 150ms 抵達", case_23_asymmetric_match_connect_arrives_before_listen, h)
        run_case("24. [Fault] 握手中途對手發送 TCP RST (SO_LINGER=0)", case_24_tcp_rst_during_handshake, h)
        run_case("25. [Fault] 1-Byte 慢速滲透與 TCP Half-Close (SHUT_WR)", case_25_slow_1byte_drip_and_half_close, h)
        run_case("26. [Fault] 對手接收視窗凍結防禦 (SO_SNDTIMEO)", case_26_frozen_peer_sndtimeo_protection, h)
        run_case("27. [Fuzz] 畸形 MATCH/溢位 Port/無效 IP 與 \\0 位元組注入", case_27_malformed_fuzzing_and_null_byte_injection, h)
        run_case("28. [State] 未交握先收 CONNECTED 與 CHAT 中途過期 ABORT/SWAP", case_28_stale_and_out_of_order_state_attacks, h)
        run_case("29. [Leak] /proc/<pid>/fd 連續 10 輪配對 FD 洩漏審計", case_29_fd_leak_audit_across_10_cycles, h)
        run_case("30. [Stress] 20 支真實 Client 高併發混亂配對與 SWAP 壓測", case_30_concurrent_20_clients_chaos_stress, h)
    finally:
        h.close()

    print("\n" + "=" * 64)
    print(f"測試結果總計: 通過 {passed} 項 / 失敗 {failed} 項")
    print("=" * 64)
    sys.exit(0 if failed == 0 else 1)


if __name__ == "__main__":
    main()
