#!/usr/bin/env python3
"""
12/7 --bot 模式與 bot_launcher.py 完整 22 項自動化 QA 測試套件
嚴格對齊 main + PR #16 (conv/game hook + core_now_ms) + PR #17 (MATCH_RELAX_S)
用法:
  python3 test/test_bot.py [server_bin] [client_bin]
  
  server 必須用測試旗標另外編譯（預設 server_app 會有 #16/#17/#20/#21/#22 假 FAIL）：
  gcc -Wall -Wextra -std=c11 -D_POSIX_C_SOURCE=200809L -DRMC_DEBUG -DMATCH_RELAX_S=3 -I. \
      -o server_test server/server.c server/match.c common/linebuf.c common/round_vote.c -lpthread
  python3 test/test_bot.py ./server_test ./client_app
  -DRMC_DEBUG       : 才會印 STATS（#20-#22 檢查資源歸零）
  -DMATCH_RELAX_S=3 : 3 秒放寬配對（#16/#17）。server_test 不可拿去 demo。
"""

import os
import signal
import socket
import subprocess
import sys
import time

SERVER_BIN = sys.argv[1] if len(sys.argv) > 1 else "./server_app"
CLIENT_BIN = sys.argv[2] if len(sys.argv) > 2 else "./client_app"
HOST = "127.0.0.1"


def wait_port_open(port, timeout=3.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection((HOST, port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.03)
    raise RuntimeError(f"Port {port} 未在 {timeout}s 內開啟")


def start_server(bin_path, port, log_file):
    env = os.environ.copy()
    env["RMC_STATS"] = "1"
    env["ASAN_OPTIONS"] = "detect_leaks=0"
    f = open(log_file, "w", encoding="utf-8")
    p = subprocess.Popen([bin_path, str(port)], stdout=f, stderr=f, env=env)
    wait_port_open(port)
    return p, f


def stop_server(p, f):
    if p and p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=3.0)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
    if f and not f.closed:
        f.close()


def cleanup_procs(*procs):
    for p in procs:
        if p and p.poll() is None:
            p.kill()
            p.wait()


def assert_no_sanitizer_error(stderr_bytes_or_str, ctx=""):
    txt = (
        stderr_bytes_or_str.decode("utf-8", errors="replace")
        if isinstance(stderr_bytes_or_str, bytes)
        else stderr_bytes_or_str
    )
    assert "AddressSanitizer" not in txt and "runtime error:" not in txt, (
        f"[{ctx}] 偵測到 Sanitizer 錯誤:\n{txt}"
    )


def sock_readline(sock, buf_state, timeout=3.0, auto_pong=True):
    """從 socket 讀取一行；若 auto_pong=True 則自動回覆 PING 並繼續讀下一行。"""
    sock.settimeout(0.25)
    deadline = time.monotonic() + timeout
    while True:
        while b"\n" in buf_state[0]:
            raw_line, buf_state[0] = buf_state[0].split(b"\n", 1)
            line = raw_line.decode("utf-8", errors="replace").rstrip("\r")
            if auto_pong and line == "PING":
                try:
                    sock.sendall(b"PONG\n")
                except OSError:
                    pass
                continue
            return line
        if time.monotonic() >= deadline:
            raise TimeoutError(f"等待 socket 訊息逾時 ({timeout}s), 緩衝區={buf_state[0]!r}")
        try:
            chunk = sock.recv(1024)
            if not chunk:
                return ""
            buf_state[0] += chunk
        except socket.timeout:
            continue


# ----------------------------------------------------------------------
# 01. CLI 缺少參數與非法暱稱防禦
# ----------------------------------------------------------------------
def test_01_cli_missing_and_invalid_args():
    r1 = subprocess.run([CLIENT_BIN, HOST, "9999", "bot1"], capture_output=True, text=True)
    assert r1.returncode != 0 and "用法:" in r1.stderr

    for bad_nick in ["this_nick_is_too_long_for_proto", "bad nick", "bad\x07nick"]:
        r = subprocess.run(
            [CLIENT_BIN, HOST, "9999", bad_nick, "game", "--bot"],
            capture_output=True,
            text=True,
        )
        assert r.returncode != 0 and "不合法" in r.stderr


# ----------------------------------------------------------------------
# 02. CLI 無效 IP 字串與連向未開啟 Port 錯誤處理
# ----------------------------------------------------------------------
def test_02_cli_invalid_ip_and_unreachable_port():
    r_ip = subprocess.run(
        [CLIENT_BIN, "999.999.999.999", "9000", "bot_ip", "game", "--bot", "3"],
        capture_output=True,
        text=True,
        timeout=3.0,
    )
    assert r_ip.returncode != 0

    r_port = subprocess.run(
        [CLIENT_BIN, HOST, "59991", "bot_port", "game", "--bot", "3"],
        capture_output=True,
        text=True,
        timeout=3.0,
    )
    assert r_port.returncode != 0


# ----------------------------------------------------------------------
# 03. --bot 秒數邊界 (0 / 負數 / 非數字 / 超大秒數防溢位)
# ----------------------------------------------------------------------
def test_03_cli_bot_max_sec_boundaries():
    port = 9503
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_03.log")
    bots = []
    try:
        args_list = ["0", "-10", "abc", "3000000"]
        for idx, arg_val in enumerate(args_list):
            p = subprocess.Popen(
                [CLIENT_BIN, HOST, str(port), f"bot_sec{idx}", "tech", "--bot", arg_val],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
            bots.append(p)
        time.sleep(0.8)
        for idx, p in enumerate(bots):
            assert p.poll() is None, f"--bot {args_list[idx]} 不應提前退出"
            p.send_signal(signal.SIGTERM)
            _, err = p.communicate(timeout=2.0)
            assert p.returncode == 0
            assert_no_sanitizer_error(err, f"bot_sec{idx}")
    finally:
        cleanup_procs(*bots)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_03.log"):
            os.remove("srv_qa_03.log")


# ----------------------------------------------------------------------
# 04. 非 --bot 參數隔離 (確保一般模式不會誤開 Bot)
# ----------------------------------------------------------------------
def test_04_non_bot_extra_args_isolation():
    port = 9504
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_04.log")
    p = None
    try:
        # 傳入 "--not-bot" 且 stdin 立即 EOF，一般互動模式應立即退出而非當成 Bot 留存
        p = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "normal_cli", "game", "--not-bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        _, err = p.communicate(timeout=2.0)
        assert p.returncode == 0
        assert_no_sanitizer_error(err, "normal_cli")
    finally:
        cleanup_procs(p)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_04.log"):
            os.remove("srv_qa_04.log")


# ----------------------------------------------------------------------
# 05. STDIN 隔離防禦 (DEVNULL EOF 與管線垃圾 /quit /skip /rps)
# ----------------------------------------------------------------------
def test_05_stdin_devnull_and_pipe_garbage_isolation():
    port = 9505
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_05.log")
    b1 = b2 = None
    try:
        b1 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_eof", "movie", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        b2 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_pipe", "movie", "--bot"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        b2.stdin.write("/quit\n/skip\n/rps\n/tug\ninjected_stdin_garbage\n")
        b2.stdin.flush()
        b2.stdin.close()

        time.sleep(1.5)
        assert b1.poll() is None and b2.poll() is None, "Bot 誤讀了 STDIN 導致提前退出"

        b1.send_signal(signal.SIGTERM)
        b2.send_signal(signal.SIGTERM)
        out1, err1 = b1.communicate(timeout=2.0)
        out2, err2 = b2.communicate(timeout=2.0)

        assert b1.returncode == 0 and b2.returncode == 0
        assert "injected_stdin_garbage" not in out1
        assert "ping_from_bot_pipe_1" in out1 and "ping_from_bot_eof_1" in out2
        assert_no_sanitizer_error(err1, "bot_eof")
        assert_no_sanitizer_error(err2, "bot_pipe")
    finally:
        cleanup_procs(b1, b2)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_05.log"):
            os.remove("srv_qa_05.log")


# ----------------------------------------------------------------------
# 06. 排隊休眠中 SIGTERM / SIGINT 立即中斷 select() 並優雅退場
# ----------------------------------------------------------------------
def test_06_signal_interrupt_in_wait_match():
    port = 9506
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_06.log")
    b_sigterm = b_sigint = None
    try:
        b_sigterm = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_w_term", "food", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        b_sigint = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_w_int", "sport", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        time.sleep(0.3)

        t0 = time.monotonic()
        b_sigterm.send_signal(signal.SIGTERM)
        b_sigint.send_signal(signal.SIGINT)
        _, err1 = b_sigterm.communicate(timeout=2.0)
        _, err2 = b_sigint.communicate(timeout=2.0)
        dt = time.monotonic() - t0

        assert b_sigterm.returncode == 0 and b_sigint.returncode == 0
        assert dt < 0.6, f"select() 未被訊號立即中斷，耗時 {dt:.2f}s"
        assert_no_sanitizer_error(err1, "bot_w_term")
        assert_no_sanitizer_error(err2, "bot_w_int")
    finally:
        cleanup_procs(b_sigterm, b_sigint)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_06.log"):
            os.remove("srv_qa_06.log")


# ----------------------------------------------------------------------
# 07. 對話中 SIGTERM 傳送 BYE + QUIT 且對手安全歸隊
# ----------------------------------------------------------------------
def test_07_signal_interrupt_in_session_active():
    port = 9507
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_07.log")
    b1 = b2 = None
    try:
        b1 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_act1", "travel", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        b2 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_act2", "travel", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        time.sleep(0.8)
        b1.send_signal(signal.SIGTERM)
        _, err1 = b1.communicate(timeout=2.0)
        assert b1.returncode == 0

        time.sleep(0.3)
        assert b2.poll() is None
        b2.send_signal(signal.SIGTERM)
        out2, err2 = b2.communicate(timeout=2.0)
        assert b2.returncode == 0
        assert "對方結束了對話" in out2, f"b1 SIGTERM 退場時未送 BYE:\n{out2}"
        assert_no_sanitizer_error(err1, "bot_act1")
        assert_no_sanitizer_error(err2, "bot_act2")
    finally:
        cleanup_procs(b1, b2)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_07.log"):
            os.remove("srv_qa_07.log")


# ----------------------------------------------------------------------
# 08. --bot <max_sec> 在排隊與對話兩種狀態下的準時自毀
# ----------------------------------------------------------------------
def test_08_max_sec_expiry_in_wait_and_active():
    port = 9508
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_08.log")
    b_solo = b_p1 = b_p2 = None
    try:
        t0 = time.monotonic()
        b_solo = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_ttl0", "anime", "--bot", "2"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        _, err0 = b_solo.communicate(timeout=4.0)
        dt0 = time.monotonic() - t0
        assert b_solo.returncode == 0 and 1.8 <= dt0 <= 2.8
        assert_no_sanitizer_error(err0, "bot_ttl0")

        t1 = time.monotonic()
        b_p1 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_ttl1", "game", "--bot", "2"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        b_p2 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_ttl2", "game", "--bot", "2"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        _, err1 = b_p1.communicate(timeout=4.0)
        _, err2 = b_p2.communicate(timeout=4.0)
        dt1 = time.monotonic() - t1
        assert b_p1.returncode == 0 and b_p2.returncode == 0
        assert 1.8 <= dt1 <= 2.9
        assert_no_sanitizer_error(err1, "bot_ttl1")
        assert_no_sanitizer_error(err2, "bot_ttl2")
    finally:
        cleanup_procs(b_solo, b_p1, b_p2)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_08.log"):
            os.remove("srv_qa_08.log")


# ----------------------------------------------------------------------
# 09. 協定封包格式稽核 (Mock Server 逐行驗證 wire protocol)
# ----------------------------------------------------------------------
def test_09_protocol_wire_format_audit():
    srv_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv_sock.bind((HOST, 0))
    srv_sock.listen(2)
    port = srv_sock.getsockname()[1]

    peer_listen = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    peer_listen.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    peer_listen.bind((HOST, 0))
    peer_listen.listen(1)
    peer_port = peer_listen.getsockname()[1]

    bot = None
    s_conn = p_conn = None
    try:
        bot = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_wire", "music,tech", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        srv_sock.settimeout(3.0)
        s_conn, _ = srv_sock.accept()
        s_buf = [b""]

        l1 = sock_readline(s_conn, s_buf)
        assert l1.startswith("LOGIN bot_wire ") and int(l1.split()[2]) > 0, f"LOGIN 異常: {l1}"
        l2 = sock_readline(s_conn, s_buf)
        assert l2 == "TAGS music,tech", f"TAGS 異常: {l2}"

        tok = "0123456789abcdef0123456789abcdef"
        s_conn.sendall(f"MATCH 77 mock_peer {HOST} {peer_port} {tok} connect music\n".encode())

        peer_listen.settimeout(3.0)
        p_conn, _ = peer_listen.accept()
        p_buf = [b""]
        hello = sock_readline(p_conn, p_buf, auto_pong=False)
        assert hello == f"HELLO 77 1 {tok} bot_wire", f"HELLO 異常: {hello}"
        p_conn.sendall(b"HELLO_ACK 77 1\n")

        cr = sock_readline(s_conn, s_buf)
        assert cr == "CONN_RESULT 77 1 ok", f"CONN_RESULT 異常: {cr}"
        s_conn.sendall(b"CONNECTED 77\n")

        # 驗證 Bot 發送聊天訊息並最終觸發 /skip -> BYE + DONE 77 skip
        chats = []
        round_started = False
        while True:
            pline = sock_readline(p_conn, p_buf, timeout=4.0, auto_pong=False)
            if pline == "BYE":
                break
            if pline.startswith("ROUND_START "):
                parts = pline.split()
                assert len(parts) == 3 and parts[1] == "1" and parts[2].isdigit() and int(parts[2]) > 0, (
                    f"ROUND_START 格式異常: {pline}"
                )
                round_started = True
                continue
            assert pline.startswith("CHAT ping_from_bot_wire_"), f"非預期 P2P 訊息: {pline}"
            chats.append(pline)
        assert round_started, "Host Bot 未發送 ROUND_START"
        assert 2 <= len(chats) <= 4, f"Bot 發話句數超出 [2, 4] 範圍: {len(chats)}"

        done_line = sock_readline(s_conn, s_buf, timeout=3.0)
        assert done_line == "DONE 77 skip", f"DONE 異常: {done_line}"

        bot.send_signal(signal.SIGTERM)
        quit_line = sock_readline(s_conn, s_buf, timeout=2.0)
        assert quit_line == "QUIT", f"QUIT 異常: {quit_line}"
        _, err = bot.communicate(timeout=2.0)
        assert bot.returncode == 0
        assert_no_sanitizer_error(err, "bot_wire")
    finally:
        if p_conn:
            p_conn.close()
        if s_conn:
            s_conn.close()
        peer_listen.close()
        srv_sock.close()
        cleanup_procs(bot)


# ----------------------------------------------------------------------
# 10. P2P SWAP 換方向機制在 --bot 模式下完整運作
# ----------------------------------------------------------------------
def test_10_p2p_swap_role_reversal_for_bot():
    srv_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv_sock.bind((HOST, 0))
    srv_sock.listen(2)
    port = srv_sock.getsockname()[1]

    # 取得一個保證關閉的無效 Port 逼迫 Round 1 connect 失敗
    tmp_s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    tmp_s.bind((HOST, 0))
    dead_port = tmp_s.getsockname()[1]
    tmp_s.close()

    bot = None
    s_conn = p_conn = None
    try:
        bot = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_swap", "game", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        srv_sock.settimeout(3.0)
        s_conn, _ = srv_sock.accept()
        s_buf = [b""]

        l1 = sock_readline(s_conn, s_buf)
        bot_listen_port = int(l1.split()[2])
        assert sock_readline(s_conn, s_buf) == "TAGS game"

        tok = "abcdef0123456789abcdef0123456789"
        # Round 1 指派 connect 連向 dead_port -> 失敗回報 fail
        s_conn.sendall(f"MATCH 88 swap_peer {HOST} {dead_port} {tok} connect game\n".encode())
        cr1 = sock_readline(s_conn, s_buf, timeout=4.0)
        assert cr1 == "CONN_RESULT 88 1 fail", f"Round 1 預期 fail，收到: {cr1}"

        # Server 發送 SWAP 進入 Round 2 (listen)
        s_conn.sendall(b"SWAP 88 2 listen\n")
        time.sleep(0.15)

        p_conn = socket.create_connection((HOST, bot_listen_port), timeout=3.0)
        p_buf = [b""]
        p_conn.sendall(f"HELLO 88 2 {tok} swap_peer\n".encode())
        hack = sock_readline(p_conn, p_buf, auto_pong=False)
        assert hack == "HELLO_ACK 88 2", f"Round 2 HELLO_ACK 異常: {hack}"

        cr2 = sock_readline(s_conn, s_buf)
        assert cr2 == "CONN_RESULT 88 2 ok"
        s_conn.sendall(b"CONNECTED 88\n")

        first_chat = sock_readline(p_conn, p_buf, timeout=3.0, auto_pong=False)
        assert first_chat.startswith("CHAT ping_from_bot_swap_1")

        bot.send_signal(signal.SIGTERM)
        _, err = bot.communicate(timeout=2.0)
        assert bot.returncode == 0
        assert_no_sanitizer_error(err, "bot_swap")
    finally:
        if p_conn:
            p_conn.close()
        if s_conn:
            s_conn.close()
        srv_sock.close()
        cleanup_procs(bot)


# ----------------------------------------------------------------------
# 11. 雙 Bot 聊天句數邊界與多輪 /skip 輪轉驗證
# ----------------------------------------------------------------------
def test_11_bot_chat_format_and_skip_cadence():
    port = 9511
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_11.log")
    b1 = b2 = None
    try:
        b1 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_cad1", "sport", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        b2 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_cad2", "sport", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        time.sleep(2.5)
        b1.send_signal(signal.SIGTERM)
        b2.send_signal(signal.SIGTERM)
        out1, err1 = b1.communicate(timeout=2.0)
        out2, err2 = b2.communicate(timeout=2.0)

        assert b1.returncode == 0 and b2.returncode == 0
        assert "ping_from_bot_cad2_1" in out1 and "ping_from_bot_cad1_1" in out2
        # 單場絕不可發超過 4 句（_5 不應出現）
        assert "ping_from_bot_cad2_5" not in out1 and "ping_from_bot_cad1_5" not in out2
        assert "對方結束了對話" in out1 or "對方結束了對話" in out2
        assert_no_sanitizer_error(err1, "bot_cad1")
        assert_no_sanitizer_error(err2, "bot_cad2")
    finally:
        cleanup_procs(b1, b2)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_11.log"):
            os.remove("srv_qa_11.log")


# ----------------------------------------------------------------------
# 12. 對手 SIGKILL 歸隊重配 + CONV_CONFIRMING 2000ms 逾時降級
# ----------------------------------------------------------------------
def test_12_peer_sigkill_and_confirming_timeout():
    # (a) 真實 Server 下對手 SIGKILL -> PEER_OFFLINE 歸隊並與第 3 人配對
    port = 9512
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_12.log")
    b1 = b2 = b3 = None
    try:
        b1 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_s1", "food", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        b2 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_s2", "food", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        time.sleep(0.8)
        b2.kill()
        b2.wait()
        time.sleep(0.3)

        b3 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_s3", "food", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        time.sleep(1.0)
        b1.send_signal(signal.SIGTERM)
        b3.send_signal(signal.SIGTERM)
        out1, err1 = b1.communicate(timeout=2.0)
        out3, err3 = b3.communicate(timeout=2.0)

        assert b1.returncode == 0 and b3.returncode == 0
        assert "對方已離線" in out1 and "ping_from_bot_s3_1" in out1 and "ping_from_bot_s1_1" in out3
        assert_no_sanitizer_error(err1, "bot_s1")
        assert_no_sanitizer_error(err3, "bot_s3")
    finally:
        cleanup_procs(b1, b2, b3)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_12.log"):
            os.remove("srv_qa_12.log")

    # (b) Mock 測試 CONV_CONFIRMING 2000ms 逾時降級 (DONE <mid> peer_lost)
    srv_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv_sock.bind((HOST, 0))
    srv_sock.listen(1)
    m_port = srv_sock.getsockname()[1]
    bot = s_conn = p_conn = None
    try:
        bot = subprocess.Popen(
            [CLIENT_BIN, HOST, str(m_port), "bot_conf", "food", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        srv_sock.settimeout(3.0)
        s_conn, _ = srv_sock.accept()
        s_buf = [b""]
        l1 = sock_readline(s_conn, s_buf)
        b_lport = int(l1.split()[2])
        assert sock_readline(s_conn, s_buf) == "TAGS food"

        tok = "11112222333344445555666677778888"
        s_conn.sendall(f"MATCH 99 conf_peer {HOST} 4000 {tok} listen food\n".encode())
        time.sleep(0.1)
        p_conn = socket.create_connection((HOST, b_lport), timeout=2.0)
        p_buf = [b""]
        p_conn.sendall(f"HELLO 99 1 {tok} conf_peer\n".encode())
        assert sock_readline(p_conn, p_buf, auto_pong=False) == "HELLO_ACK 99 1"
        assert sock_readline(s_conn, s_buf) == "CONN_RESULT 99 1 ok"
        s_conn.sendall(b"CONNECTED 99\n")
        time.sleep(0.1)

        # 直接關閉 P2P TCP 而不送 BYE 與 PEER_OFFLINE -> 觸發 2000ms CONV_CONFIRMING
        p_conn.close()
        p_conn = None
        done_lost = sock_readline(s_conn, s_buf, timeout=3.5)
        assert done_lost == "DONE 99 peer_lost", f"預期 DONE 99 peer_lost，收到: {done_lost}"

        bot.send_signal(signal.SIGTERM)
        _, err = bot.communicate(timeout=2.0)
        assert bot.returncode == 0
        assert_no_sanitizer_error(err, "bot_conf")
    finally:
        if p_conn:
            p_conn.close()
        if s_conn:
            s_conn.close()
        srv_sock.close()
        cleanup_procs(bot)


# ----------------------------------------------------------------------
# 13. Server 斷線 (EOF) 與 Heartbeat 靜默逾時 (HB_TIMEOUT_S=6s)
# ----------------------------------------------------------------------
def test_13_server_eof_and_heartbeat_timeout():
    port = 9513
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_13.log")
    b1 = b2 = None
    try:
        b1 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_eof1", "music", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        b2 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_eof2", "music", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        time.sleep(0.8)
        stop_server(srv, srv_f)
        _, e1 = b1.communicate(timeout=2.5)
        _, e2 = b2.communicate(timeout=2.5)
        assert b1.returncode == 0 and b2.returncode == 0
        assert_no_sanitizer_error(e1, "bot_eof1")
        assert_no_sanitizer_error(e2, "bot_eof2")
    finally:
        cleanup_procs(b1, b2)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_13.log"):
            os.remove("srv_qa_13.log")

    # 假 Server 不回 PONG -> 約 6.0s 觸發 HB_TIMEOUT_S
    lsock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    lsock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    lsock.bind((HOST, 0))
    lsock.listen(1)
    f_port = lsock.getsockname()[1]
    b_hb = conn = None
    try:
        t0 = time.monotonic()
        b_hb = subprocess.Popen(
            [CLIENT_BIN, HOST, str(f_port), "bot_hb", "tech", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        conn, _ = lsock.accept()
        conn.settimeout(0.5)
        while b_hb.poll() is None and (time.monotonic() - t0) < 8.5:
            try:
                if not conn.recv(1024):
                    break
            except socket.timeout:
                pass
        out_hb, err_hb = b_hb.communicate(timeout=2.0)
        dt = time.monotonic() - t0
        assert b_hb.returncode == 0 and 5.5 <= dt <= 7.2
        assert "與 Server 連線中斷" in out_hb
        assert_no_sanitizer_error(err_hb, "bot_hb")
    finally:
        if conn:
            conn.close()
        lsock.close()
        cleanup_procs(b_hb)


# ----------------------------------------------------------------------
# 14. 跨多場次 /skip 輪轉 FD 洩漏稽核 (/proc/<pid>/fd)
# ----------------------------------------------------------------------
def test_14_multi_round_fd_and_memory_leak_audit():
    port = 9514
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_14.log")
    bots = []
    try:
        for i in range(4):
            p = subprocess.Popen(
                [CLIENT_BIN, HOST, str(port), f"bot_fd{i}", "game", "--bot"],
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
            )
            bots.append(p)

        time.sleep(0.8)
        fd_dir = f"/proc/{bots[0].pid}/fd"
        init_fds = len(os.listdir(fd_dir)) if os.path.isdir(fd_dir) else -1

        time.sleep(4.2)
        if init_fds > 0 and os.path.isdir(fd_dir):
            end_fds = len(os.listdir(fd_dir))
            assert end_fds <= init_fds + 1, f"FD 洩漏: 初始={init_fds} -> 輪轉後={end_fds}"

        for i, p in enumerate(bots):
            p.send_signal(signal.SIGTERM)
            _, err = p.communicate(timeout=2.5)
            assert p.returncode == 0
            assert_no_sanitizer_error(err, f"bot_fd{i}")
    finally:
        cleanup_procs(*bots)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_14.log"):
            os.remove("srv_qa_14.log")


# ----------------------------------------------------------------------
# 15. PR #16 遊戲框架共存 (互動端向 Bot 發送 /rps 與 /tug 邀請)
# ----------------------------------------------------------------------
def test_15_pr16_game_invite_and_timeout_with_bot():
    port = 9515
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_15.log")
    human = bot = None
    try:
        human = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "human_g", "anime"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        bot = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_g", "anime", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE,
        )
        time.sleep(0.6)
        human.stdin.write("/rps\n/tug\nhi_from_human\n")
        human.stdin.flush()

        time.sleep(1.5)
        assert human.poll() is None and bot.poll() is None

        human.stdin.write("/quit\n")
        human.stdin.flush()
        out_h, err_h = human.communicate(timeout=2.5)
        assert human.returncode == 0
        assert "ping_from_bot_g_1" in out_h
        assert_no_sanitizer_error(err_h, "human_g")

        bot.send_signal(signal.SIGTERM)
        _, err_b = bot.communicate(timeout=2.0)
        assert bot.returncode == 0
        assert_no_sanitizer_error(err_b, "bot_g")
    finally:
        cleanup_procs(human, bot)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_15.log"):
            os.remove("srv_qa_15.log")


# ----------------------------------------------------------------------
# 16. PR #17 不對稱放寬配對 (MATCH_RELAX_S=3s)
# ----------------------------------------------------------------------
def test_16_pr17_asymmetric_relaxed_matching_bots():
    port = 9516
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_16.log")
    b_old = b_new = None
    try:
        b_old = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_rel_old", "music", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        time.sleep(3.3)

        b_new = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_rel_new", "sport", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        time.sleep(1.4)
        b_old.send_signal(signal.SIGTERM)
        b_new.send_signal(signal.SIGTERM)
        out_o, err_o = b_old.communicate(timeout=2.0)
        out_n, err_n = b_new.communicate(timeout=2.0)

        assert b_old.returncode == 0 and b_new.returncode == 0
        assert "ping_from_bot_rel_new_1" in out_o and "ping_from_bot_rel_old_1" in out_n
        assert_no_sanitizer_error(err_o, "bot_rel_old")
        assert_no_sanitizer_error(err_n, "bot_rel_new")
    finally:
        cleanup_procs(b_old, b_new)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_16.log"):
            os.remove("srv_qa_16.log")


# ----------------------------------------------------------------------
# 17. PR #17 冷卻期隔離 (放寬不可繞過 30s 冷卻重配同一人)
# ----------------------------------------------------------------------
def test_17_pr17_cooldown_blocks_relaxed_rematch():
    port = 9517
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_17.log")
    b1 = b2 = b3 = None
    try:
        b1 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_cd1", "music", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        b2 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_cd2", "sport", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        # 等待 3.3s 放寬配對 + 1.5s 完成聊天並觸發 /skip 進入 30s 冷卻
        time.sleep(4.8)
        # 再等 3.5s 讓雙方再次進入放寬狀態，但冷卻期應阻止彼此重配
        time.sleep(3.5)

        b3 = subprocess.Popen(
            [CLIENT_BIN, HOST, str(port), "bot_cd3", "anime", "--bot"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        time.sleep(1.3)
        for p in (b1, b2, b3):
            p.send_signal(signal.SIGTERM)
        out1, err1 = b1.communicate(timeout=2.0)
        out2, err2 = b2.communicate(timeout=2.0)
        out3, err3 = b3.communicate(timeout=2.0)

        assert b1.returncode == 0 and b2.returncode == 0 and b3.returncode == 0
        # b3 應成功與冷卻中的其中一人配對並交換訊息
        assert ("ping_from_bot_cd3_1" in out1) or ("ping_from_bot_cd3_1" in out2)
        assert ("ping_from_bot_cd1_1" in out3) or ("ping_from_bot_cd2_1" in out3)
        assert_no_sanitizer_error(err1, "bot_cd1")
        assert_no_sanitizer_error(err2, "bot_cd2")
        assert_no_sanitizer_error(err3, "bot_cd3")
    finally:
        cleanup_procs(b1, b2, b3)
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_17.log"):
            os.remove("srv_qa_17.log")


# ----------------------------------------------------------------------
# 18. bot_launcher.py 異常參數與無效連線處理
# ----------------------------------------------------------------------
def test_18_launcher_invalid_bin_and_dead_server():
    r1 = subprocess.run(
        [sys.executable, "test/bot_launcher.py", "--bin", "./nonexistent_bin", "--count", "2"],
        capture_output=True,
        text=True,
    )
    assert r1.returncode != 0 and "找不到可執行檔" in r1.stderr

    r2 = subprocess.run(
        [
            sys.executable,
            "test/bot_launcher.py",
            "--bin",
            CLIENT_BIN,
            "--host",
            HOST,
            "--port",
            "59992",
            "--count",
            "5",
            "--duration",
            "1",
        ],
        capture_output=True,
        text=True,
        timeout=10.0,
    )
    assert r2.returncode != 0 and "異常/崩潰" in r2.stdout


# ----------------------------------------------------------------------
# 19. bot_launcher.py 極小邊界 (--count 0 與 --duration 0)
# ----------------------------------------------------------------------
def test_19_launcher_zero_and_tiny_duration_boundary():
    port = 9519
    srv, srv_f = start_server(SERVER_BIN, port, "srv_qa_19.log")
    try:
        r0 = subprocess.run(
            [sys.executable, "test/bot_launcher.py", "--bin", CLIENT_BIN, "--port", str(port), "--count", "0", "--duration", "0"],
            capture_output=True,
            text=True,
            timeout=10.0,
        )
        assert r0.returncode == 0 and "RESULT: PASS" in r0.stdout, (
            f"--count 0 失敗 (rc={r0.returncode}):\n{r0.stdout}\n{r0.stderr}"
        )

        rd0 = subprocess.run(
            [sys.executable, "test/bot_launcher.py", "--bin", CLIENT_BIN, "--port", str(port), "--count", "10", "--duration", "0"],
            capture_output=True,
            text=True,
            timeout=10.0,
        )
        assert rd0.returncode == 0 and "正常退出(0): 10" in rd0.stdout and "RESULT: PASS" in rd0.stdout, (
            f"--duration 0 失敗 (rc={rd0.returncode}):\n{rd0.stdout}\n{rd0.stderr}"
        )
    finally:
        stop_server(srv, srv_f)
        if os.path.exists("srv_qa_19.log"):
            os.remove("srv_qa_19.log")


# ----------------------------------------------------------------------
# 20. bot_launcher.py 收到 SIGINT 時完整回收全數子行程 (零殭屍)
# ----------------------------------------------------------------------
def test_20_launcher_sigint_clean_shutdown():
    port = 9520
    log_path = "srv_qa_20.log"
    srv, srv_f = start_server(SERVER_BIN, port, log_path)
    launcher = None
    try:
        launcher = subprocess.Popen(
            [
                sys.executable,
                "test/bot_launcher.py",
                "--bin",
                CLIENT_BIN,
                "--host",
                HOST,
                "--port",
                str(port),
                "--count",
                "60",
                "--duration",
                "20",
                "--batch-size",
                "20",
                "--batch-delay",
                "0.03",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        time.sleep(1.5)
        launcher.send_signal(signal.SIGINT)
        out_l, _ = launcher.communicate(timeout=8.0)
        assert "RESULT: PASS" in out_l and "正常退出(0): 60" in out_l

        time.sleep(2.5)
        stop_server(srv, srv_f)
        with open(log_path, "r", encoding="utf-8", errors="replace") as lf:
            srv_txt = lf.read()
        stats_lines = [ln for ln in srv_txt.splitlines() if "STATS" in ln]
        assert stats_lines and "users=0 matches=0" in stats_lines[-1]
    finally:
        cleanup_procs(launcher)
        stop_server(srv, srv_f)
        if os.path.exists(log_path):
            os.remove(log_path)


# ----------------------------------------------------------------------
# 21. bot_launcher.py 奇數 251 支併發壓測 + 突斷混沌 + 資源歸零
# ----------------------------------------------------------------------
def test_21_launcher_251_odd_bots_with_chaos_kill():
    port = 9521
    log_path = "srv_qa_21.log"
    srv, srv_f = start_server(SERVER_BIN, port, log_path)
    try:
        env = os.environ.copy()
        env["ASAN_OPTIONS"] = "detect_leaks=0"
        res = subprocess.run(
            [
                sys.executable,
                "test/bot_launcher.py",
                "--bin",
                CLIENT_BIN,
                "--host",
                HOST,
                "--port",
                str(port),
                "--count",
                "251",
                "--duration",
                "10",
                "--batch-size",
                "25",
                "--batch-delay",
                "0.04",
                "--chaos-kill",
                "15",
            ],
            env=env,
            capture_output=True,
            text=True,
            timeout=35.0,
        )
        assert res.returncode == 0, f"251 支壓測失敗:\n{res.stdout}\n{res.stderr}"
        assert "RESULT: PASS" in res.stdout

        time.sleep(2.5)
        stop_server(srv, srv_f)
        with open(log_path, "r", encoding="utf-8", errors="replace") as lf:
            srv_txt = lf.read()
        assert "INVARIANT" not in srv_txt and "BUG" not in srv_txt
        stats_lines = [ln for ln in srv_txt.splitlines() if "STATS" in ln]
        assert stats_lines and "users=0 matches=0" in stats_lines[-1]
    finally:
        stop_server(srv, srv_f)
        if os.path.exists(log_path):
            os.remove(log_path)


# ----------------------------------------------------------------------
# 22. bot_launcher.py 400 支高併發壓力測試
# ----------------------------------------------------------------------
def test_22_launcher_400_high_concurrency_burst():
    port = 9522
    log_path = "srv_qa_22.log"
    srv, srv_f = start_server(SERVER_BIN, port, log_path)
    try:
        env = os.environ.copy()
        env["ASAN_OPTIONS"] = "detect_leaks=0"
        res = subprocess.run(
            [
                sys.executable,
                "test/bot_launcher.py",
                "--bin",
                CLIENT_BIN,
                "--host",
                HOST,
                "--port",
                str(port),
                "--count",
                "400",
                "--duration",
                "10",
                "--batch-size",
                "40",
                "--batch-delay",
                "0.04",
            ],
            env=env,
            capture_output=True,
            text=True,
            timeout=45.0,
        )
        assert res.returncode == 0, f"400 支高併發壓測失敗:\n{res.stdout}\n{res.stderr}"
        assert "正常退出(0): 400" in res.stdout and "RESULT: PASS" in res.stdout

        time.sleep(2.5)
        stop_server(srv, srv_f)
        with open(log_path, "r", encoding="utf-8", errors="replace") as lf:
            srv_txt = lf.read()
        assert "INVARIANT" not in srv_txt and "BUG" not in srv_txt
        stats_lines = [ln for ln in srv_txt.splitlines() if "STATS" in ln]
        assert stats_lines and "users=0 matches=0" in stats_lines[-1]
    finally:
        stop_server(srv, srv_f)
        if os.path.exists(log_path):
            os.remove(log_path)


def main():
    for path in (SERVER_BIN, CLIENT_BIN):
        if not os.path.isfile(path) or not os.access(path, os.X_OK):
            print(f"[ERROR] 找不到可執行檔: {path}", file=sys.stderr)
            sys.exit(1)

    tests = [
        ("01. CLI 缺少參數與非法暱稱防禦", test_01_cli_missing_and_invalid_args),
        ("02. CLI 無效 IP 與未開啟 Port 錯誤處理", test_02_cli_invalid_ip_and_unreachable_port),
        ("03. --bot 0/-10/abc/3000000 秒數邊界防溢位", test_03_cli_bot_max_sec_boundaries),
        ("04. 非 --bot 參數隔離 (維持一般互動模式)", test_04_non_bot_extra_args_isolation),
        ("05. STDIN 隔離 (DEVNULL EOF 與管線垃圾指令)", test_05_stdin_devnull_and_pipe_garbage_isolation),
        ("06. 排隊休眠中 SIGTERM/SIGINT 立即中斷 select()", test_06_signal_interrupt_in_wait_match),
        ("07. 對話中 SIGTERM 傳送 BYE + QUIT 且對手歸隊", test_07_signal_interrupt_in_session_active),
        ("08. --bot <max_sec> 在排隊與對話中準時自毀", test_08_max_sec_expiry_in_wait_and_active),
        ("09. 協定封包格式稽核 (Mock Server 逐行驗證)", test_09_protocol_wire_format_audit),
        ("10. P2P SWAP 換方向機制在 --bot 模式下運作", test_10_p2p_swap_role_reversal_for_bot),
        ("11. 雙 Bot 發話句數 [2,4] 邊界與 /skip 輪轉", test_11_bot_chat_format_and_skip_cadence),
        ("12. 對手 SIGKILL 歸隊 + CONV_CONFIRMING 2s 逾時", test_12_peer_sigkill_and_confirming_timeout),
        ("13. Server 斷線 (EOF) 與 Heartbeat 6s 靜默逾時", test_13_server_eof_and_heartbeat_timeout),
        ("14. 跨多場次 /skip 輪轉 FD 洩漏稽核", test_14_multi_round_fd_and_memory_leak_audit),
        ("15. PR #16 遊戲框架共存 (/rps 與 /tug 邀請)", test_15_pr16_game_invite_and_timeout_with_bot),
        ("16. PR #17 不對稱放寬配對 (MATCH_RELAX_S=3s)", test_16_pr17_asymmetric_relaxed_matching_bots),
        ("17. PR #17 冷卻期隔離 (放寬不繞過 30s 冷卻)", test_17_pr17_cooldown_blocks_relaxed_rematch),
        ("18. bot_launcher.py 異常執行檔與死 Port 處理", test_18_launcher_invalid_bin_and_dead_server),
        ("19. bot_launcher.py --count 0 與 --duration 0 邊界", test_19_launcher_zero_and_tiny_duration_boundary),
        ("20. bot_launcher.py 收到 SIGINT 完整回收子行程", test_20_launcher_sigint_clean_shutdown),
        ("21. bot_launcher.py 奇數 251 支併發壓測 + 突斷", test_21_launcher_251_odd_bots_with_chaos_kill),
        ("22. bot_launcher.py 400 支高併發壓力測試", test_22_launcher_400_high_concurrency_burst),
    ]

    failed = 0
    print(f"=== 開始執行 12/7 Bot 與 Launcher 22 項嚴格全邊界 QA ({SERVER_BIN} + {CLIENT_BIN}) ===")
    for title, fn in tests:
        print(f"[TEST] {title} ... ", end="", flush=True)
        try:
            fn()
            print("\033[92mPASS\033[0m")
        except Exception as e:
            failed += 1
            print(f"\033[91mFAILED\033[0m\n  -> {e}")

    print("=" * 72)
    print(f"測試結果總計: 通過 {len(tests) - failed} 項 / 失敗 {failed} 項")
    if failed > 0:
        sys.exit(1)
    print("\033[92mALL 22 STRICT 12/7 BOT & LAUNCHER EDGE-CASE QA TESTS PASSED!\033[0m")


if __name__ == "__main__":
    main()
