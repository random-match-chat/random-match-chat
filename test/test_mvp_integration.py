#!/usr/bin/env python3
"""
11/9 MVP 整合與 Race Condition 完整自動化聯調測試 (12 項)
用法:
  python3 test/test_mvp_integration.py [./server_app] [./client_app]
"""
import asyncio
import os
import subprocess
import sys

SERVER_BIN = sys.argv[1] if len(sys.argv) > 1 else "./server_app"
CLIENT_BIN = sys.argv[2] if len(sys.argv) > 2 else "./client_app"
HOST = "127.0.0.1"
BASE_PORT = 9200


async def read_until(stream, target, timeout=3.0):
    try:
        while True:
            line = await asyncio.wait_for(stream.readline(), timeout=timeout)
            if not line:
                return None
            decoded = line.decode("utf-8", errors="replace").strip()
            if target in decoded:
                return decoded
    except asyncio.TimeoutError:
        return None


async def stop_proc(proc):
    if proc is None:
        return
    if proc.returncode is None:
        try:
            if proc.stdin and not proc.stdin.is_closing():
                proc.stdin.write(b"/quit\n")
                await proc.stdin.drain()
                await asyncio.wait_for(proc.wait(), timeout=1.5)
                return
        except Exception:
            pass
        try:
            proc.kill()
        except ProcessLookupError:
            pass
    await proc.wait()


async def start_server(port, env=None, stderr_dest=subprocess.DEVNULL):
    srv = await asyncio.create_subprocess_exec(
        SERVER_BIN,
        str(port),
        stdout=subprocess.DEVNULL,
        stderr=stderr_dest,
        env=env,
    )
    await asyncio.sleep(0.3)
    return srv


async def stop_server(srv):
    if srv is None:
        return
    if srv.returncode is None:
        srv.terminate()
        try:
            await asyncio.wait_for(srv.wait(), timeout=2.0)
        except asyncio.TimeoutError:
            srv.kill()
            await srv.wait()
    assert srv.returncode in (0, -15), f"Server 異常退出碼 (可能觸發 Sanitizer/Abort): {srv.returncode}"


async def spawn_client(port, nick, tags):
    return await asyncio.create_subprocess_exec(
        CLIENT_BIN,
        HOST,
        str(port),
        nick,
        tags,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )


async def test_1_e2e_chat_skip_and_rematch():
    print("[TEST] 01. 真實 Server 雙人聊天、/skip 歸隊與第三方補位配對")
    port = BASE_PORT
    server = await start_server(port)
    c1 = c2 = c3 = None
    try:
        c1 = await spawn_client(port, "alice", "music")
        c2 = await spawn_client(port, "bob", "music")
        await asyncio.sleep(0.4)

        c1.stdin.write(b"Hello Bob\n")
        await c1.stdin.drain()
        assert await read_until(c2.stdout, "alice: Hello Bob") is not None

        c2.stdin.write(b"Hi Alice\n")
        await c2.stdin.drain()
        assert await read_until(c1.stdout, "bob: Hi Alice") is not None

        c1.stdin.write(b"/skip\n")
        await c1.stdin.drain()
        await asyncio.sleep(0.3)
        assert c1.returncode is None and c2.returncode is None

        c3 = await spawn_client(port, "charlie", "music")
        await asyncio.sleep(0.4)
        c3.stdin.write(b"Hey from Charlie\n")
        await c3.stdin.drain()

        t1 = asyncio.create_task(read_until(c1.stdout, "charlie: Hey from Charlie", timeout=2.0))
        t2 = asyncio.create_task(read_until(c2.stdout, "charlie: Hey from Charlie", timeout=2.0))
        done, pending = await asyncio.wait([t1, t2], return_when=asyncio.FIRST_COMPLETED)
        for p in pending:
            p.cancel()
        assert any(t.result() is not None for t in done)
        print(" -> PASS")
    finally:
        await asyncio.gather(stop_proc(c1), stop_proc(c2), stop_proc(c3))
        await stop_server(server)


async def test_2_race_simultaneous_skip():
    print("[TEST] 02. Race: 雙方同時輸入 /skip (狀態機與 Server 裁決驗證)")
    port = BASE_PORT + 1
    server = await start_server(port)
    c1 = c2 = c3 = None
    try:
        c1 = await spawn_client(port, "r1_a", "game")
        c2 = await spawn_client(port, "r1_b", "game")
        await asyncio.sleep(0.4)

        c1.stdin.write(b"ping\n")
        await c1.stdin.drain()
        assert await read_until(c2.stdout, "r1_a: ping") is not None

        c1.stdin.write(b"/skip\n")
        c2.stdin.write(b"/skip\n")
        await asyncio.gather(c1.stdin.drain(), c2.stdin.drain())
        await asyncio.sleep(0.3)
        assert c1.returncode is None and c2.returncode is None

        c3 = await spawn_client(port, "r1_c", "game")
        await asyncio.sleep(0.4)
        c3.stdin.write(b"after simultaneous skip\n")
        await c3.stdin.drain()
        t1 = asyncio.create_task(read_until(c1.stdout, "r1_c: after simultaneous skip", timeout=2.0))
        t2 = asyncio.create_task(read_until(c2.stdout, "r1_c: after simultaneous skip", timeout=2.0))
        done, pending = await asyncio.wait([t1, t2], return_when=asyncio.FIRST_COMPLETED)
        for p in pending:
            p.cancel()
        assert any(t.result() is not None for t in done)
        print(" -> PASS")
    finally:
        await asyncio.gather(stop_proc(c1), stop_proc(c2), stop_proc(c3))
        await stop_server(server)


async def test_3_race_sudden_crash_and_peer_offline():
    print("[TEST] 03. Race: 突發崩潰 (SIGKILL) 與 PEER_OFFLINE 歸隊處理")
    port = BASE_PORT + 2
    server = await start_server(port)
    c1 = c2 = c3 = None
    try:
        c1 = await spawn_client(port, "r2_a", "movie")
        c2 = await spawn_client(port, "r2_b", "movie")
        await asyncio.sleep(0.4)

        c1.stdin.write(b"before crash\n")
        await c1.stdin.drain()
        assert await read_until(c2.stdout, "r2_a: before crash") is not None

        c1.kill()
        await c1.wait()
        await asyncio.sleep(0.3)
        assert c2.returncode is None

        c3 = await spawn_client(port, "r2_c", "movie")
        await asyncio.sleep(0.4)
        c3.stdin.write(b"recovered!\n")
        await c3.stdin.drain()
        assert await read_until(c2.stdout, "r2_c: recovered!", timeout=2.0) is not None
        print(" -> PASS")
    finally:
        await asyncio.gather(stop_proc(c1), stop_proc(c2), stop_proc(c3))
        await stop_server(server)


async def test_4_graceful_quit_during_chat():
    print("[TEST] 04. 對話中輸入 /quit 優雅退場與對手自動歸隊")
    port = BASE_PORT + 3
    server = await start_server(port)
    c1 = c2 = c3 = None
    try:
        c1 = await spawn_client(port, "r3_a", "tech")
        c2 = await spawn_client(port, "r3_b", "tech")
        await asyncio.sleep(0.4)

        c1.stdin.write(b"hello\n")
        await c1.stdin.drain()
        assert await read_until(c2.stdout, "r3_a: hello") is not None

        c1.stdin.write(b"/quit\n")
        await c1.stdin.drain()
        rc = await asyncio.wait_for(c1.wait(), timeout=2.0)
        assert rc == 0

        await asyncio.sleep(0.3)
        c3 = await spawn_client(port, "r3_c", "tech")
        await asyncio.sleep(0.4)
        c3.stdin.write(b"new partner\n")
        await c3.stdin.drain()
        assert await read_until(c2.stdout, "r3_c: new partner", timeout=2.0) is not None
        print(" -> PASS")
    finally:
        await asyncio.gather(stop_proc(c1), stop_proc(c2), stop_proc(c3))
        await stop_server(server)


async def test_5_confirming_2s_timeout_peer_lost():
    print("[TEST] 05. CONV_CONFIRMING 2000ms 逾時降級 (DONE peer_lost) 與冷卻驗證")
    port = BASE_PORT + 4
    server = await start_server(port)
    c1 = c3 = None
    sr = sw = pw = None
    p2p_srv = None
    try:
        loop = asyncio.get_running_loop()
        peer_conn_fut = loop.create_future()

        def on_peer_accept(r, w):
            if not peer_conn_fut.done():
                peer_conn_fut.set_result((r, w))

        p2p_srv = await asyncio.start_server(on_peer_accept, HOST, 0)
        fake_p2p_port = p2p_srv.sockets[0].getsockname()[1]

        c1 = await spawn_client(port, "victim", "sport")
        await asyncio.sleep(0.15)

        sr, sw = await asyncio.open_connection(HOST, port)
        sw.write(f"LOGIN halfdead {fake_p2p_port}\nTAGS sport\n".encode())
        await sw.drain()

        match_line = (await asyncio.wait_for(sr.readline(), timeout=2.0)).decode().strip()
        parts = match_line.split()
        assert parts[0] == "MATCH" and parts[6] == "listen", f"非預期 MATCH: {match_line}"
        mid, token = parts[1], parts[5]

        pr, pw = await asyncio.wait_for(peer_conn_fut, timeout=2.0)
        hello_line = (await asyncio.wait_for(pr.readline(), timeout=2.0)).decode().strip()
        assert hello_line == f"HELLO {mid} 1 {token} victim"

        pw.write(f"HELLO_ACK {mid} 1\n".encode())
        await pw.drain()

        sw.write(f"CONN_RESULT {mid} 1 ok\n".encode())
        await sw.drain()
        conn_msg = (await asyncio.wait_for(sr.readline(), timeout=2.0)).decode().strip()
        assert conn_msg == f"CONNECTED {mid}"

        pw.close()
        await pw.wait_closed()
        pw = None

        await asyncio.sleep(0.4)
        c1.stdin.write(b"ignored during confirming\n")
        await c1.stdin.drain()

        await asyncio.sleep(2.0)
        assert c1.returncode is None

        c3 = await spawn_client(port, "rescuer", "sport")
        await asyncio.sleep(0.4)
        c3.stdin.write(b"rescued after peer_lost!\n")
        await c3.stdin.drain()
        assert await read_until(c1.stdout, "rescuer: rescued after peer_lost!", timeout=2.0) is not None
        print(" -> PASS")
    finally:
        for w in (pw, sw):
            if w is not None:
                try:
                    w.close()
                except Exception:
                    pass
        if p2p_srv is not None:
            p2p_srv.close()
            await p2p_srv.wait_closed()
        await asyncio.gather(stop_proc(c1), stop_proc(c3))
        await stop_server(server)


async def test_6_race_peer_offline_before_peer_eof():
    print("[TEST] 06. Race: Server PEER_OFFLINE 比 Peer EOF 早到 (立即結束不誤入 2s 等待)")
    port = BASE_PORT + 5
    server = await start_server(port)
    c1 = c3 = None
    sr = sw = pw = None
    p2p_srv = None
    try:
        loop = asyncio.get_running_loop()
        peer_conn_fut = loop.create_future()

        def on_peer_accept(r, w):
            if not peer_conn_fut.done():
                peer_conn_fut.set_result((r, w))

        p2p_srv = await asyncio.start_server(on_peer_accept, HOST, 0)
        fake_p2p_port = p2p_srv.sockets[0].getsockname()[1]

        c1 = await spawn_client(port, "fast_off", "food")
        await asyncio.sleep(0.15)

        sr, sw = await asyncio.open_connection(HOST, port)
        sw.write(f"LOGIN ghost {fake_p2p_port}\nTAGS food\n".encode())
        await sw.drain()

        match_line = (await asyncio.wait_for(sr.readline(), timeout=2.0)).decode().strip()
        parts = match_line.split()
        mid = parts[1]

        pr, pw = await asyncio.wait_for(peer_conn_fut, timeout=2.0)
        await asyncio.wait_for(pr.readline(), timeout=2.0)
        pw.write(f"HELLO_ACK {mid} 1\n".encode())
        await pw.drain()

        sw.write(f"CONN_RESULT {mid} 1 ok\n".encode())
        await sw.drain()
        await asyncio.wait_for(sr.readline(), timeout=2.0)

        sw.close()
        await sw.wait_closed()
        sw = None

        await asyncio.sleep(0.3)
        c3 = await spawn_client(port, "next_peer", "food")
        await asyncio.sleep(0.4)
        c3.stdin.write(b"instant rematch works!\n")
        await c3.stdin.drain()
        assert await read_until(c1.stdout, "next_peer: instant rematch works!", timeout=1.5) is not None
        print(" -> PASS")
    finally:
        for w in (pw, sw):
            if w is not None:
                try:
                    w.close()
                except Exception:
                    pass
        if p2p_srv is not None:
            p2p_srv.close()
            await p2p_srv.wait_closed()
        await asyncio.gather(stop_proc(c1), stop_proc(c3))
        await stop_server(server)


async def test_7_rapid_skip_and_delayed_previous_peer_disconnect():
    print("[TEST] 07. 連續快速 /skip 換人後舊對手遲到斷線 (不汙染新對話)")
    port = BASE_PORT + 6
    server = await start_server(port)
    c1 = c2 = c3 = None
    try:
        c1 = await spawn_client(port, "hopper", "travel")
        c2 = await spawn_client(port, "old_peer", "travel")
        await asyncio.sleep(0.4)

        c1.stdin.write(b"/skip\n")
        await c1.stdin.drain()
        await asyncio.sleep(0.2)

        c3 = await spawn_client(port, "new_peer", "travel")
        await asyncio.sleep(0.4)

        c2.kill()
        await c2.wait()
        await asyncio.sleep(0.3)

        c3.stdin.write(b"still connected?\n")
        await c3.stdin.drain()
        assert await read_until(c1.stdout, "new_peer: still connected?", timeout=2.0) is not None
        print(" -> PASS")
    finally:
        await asyncio.gather(stop_proc(c1), stop_proc(c2), stop_proc(c3))
        await stop_server(server)


async def test_8_chat_length_boundary_and_burst():
    print("[TEST] 08. 聊天訊息長度邊界 (506 vs 507 bytes) 與高頻連發黏包")
    port = BASE_PORT + 7
    server = await start_server(port)
    c1 = c2 = None
    try:
        c1 = await spawn_client(port, "sender", "anime")
        c2 = await spawn_client(port, "receiver", "anime")
        await asyncio.sleep(0.4)

        oversized = "X" * 507 + "\n"
        c1.stdin.write(oversized.encode())
        await c1.stdin.drain()

        exact_max = "M" * 506
        c1.stdin.write((exact_max + "\n").encode())
        await c1.stdin.drain()
        got = await read_until(c2.stdout, f"sender: {exact_max}", timeout=2.0)
        assert got is not None and "X" * 507 not in got

        for i in range(20):
            c1.stdin.write(f"burst_{i}\n".encode())
        await c1.stdin.drain()
        assert await read_until(c2.stdout, "sender: burst_19", timeout=3.0) is not None
        print(" -> PASS")
    finally:
        await asyncio.gather(stop_proc(c1), stop_proc(c2))
        await stop_server(server)


async def test_9_cooldown_isolation_when_alone():
    print("[TEST] 09. /skip 後無第三人時冷卻隔離 (不立即重配原對象，新用戶上線才配)")
    port = BASE_PORT + 8
    server = await start_server(port)
    c1 = c2 = c3 = None
    try:
        c1 = await spawn_client(port, "cd_a", "music")
        c2 = await spawn_client(port, "cd_b", "music")
        await asyncio.sleep(0.4)

        c1.stdin.write(b"/skip\n")
        await c1.stdin.drain()

        await asyncio.sleep(1.0)
        assert c1.returncode is None and c2.returncode is None
        c1.stdin.write(b"should_not_deliver\n")
        await c1.stdin.drain()
        assert await read_until(c2.stdout, "cd_a: should_not_deliver", timeout=0.5) is None

        c3 = await spawn_client(port, "cd_c", "music")
        await asyncio.sleep(0.4)
        c3.stdin.write(b"cooldown_broken_by_third\n")
        await c3.stdin.drain()
        t1 = asyncio.create_task(read_until(c1.stdout, "cd_c: cooldown_broken_by_third", timeout=2.0))
        t2 = asyncio.create_task(read_until(c2.stdout, "cd_c: cooldown_broken_by_third", timeout=2.0))
        done, pending = await asyncio.wait([t1, t2], return_when=asyncio.FIRST_COMPLETED)
        for p in pending:
            p.cancel()
        assert any(t.result() is not None for t in done)
        print(" -> PASS")
    finally:
        await asyncio.gather(stop_proc(c1), stop_proc(c2), stop_proc(c3))
        await stop_server(server)


async def test_10_race_simultaneous_skip_and_quit():
    print("[TEST] 10. Race: 一方 /skip 與另一方 /quit 同毫秒交錯執行")
    port = BASE_PORT + 9
    server = await start_server(port)
    c1 = c2 = c3 = None
    try:
        c1 = await spawn_client(port, "skipper", "game")
        c2 = await spawn_client(port, "quitter", "game")
        await asyncio.sleep(0.4)

        c1.stdin.write(b"hi\n")
        await c1.stdin.drain()
        assert await read_until(c2.stdout, "skipper: hi") is not None

        c1.stdin.write(b"/skip\n")
        c2.stdin.write(b"/quit\n")
        await asyncio.gather(c1.stdin.drain(), c2.stdin.drain())

        rc2 = await asyncio.wait_for(c2.wait(), timeout=2.0)
        assert rc2 == 0
        await asyncio.sleep(0.2)
        assert c1.returncode is None

        c3 = await spawn_client(port, "comer", "game")
        await asyncio.sleep(0.4)
        c3.stdin.write(b"after_skip_quit_race\n")
        await c3.stdin.drain()
        assert await read_until(c1.stdout, "comer: after_skip_quit_race", timeout=2.0) is not None
        print(" -> PASS")
    finally:
        await asyncio.gather(stop_proc(c1), stop_proc(c2), stop_proc(c3))
        await stop_server(server)


async def test_11_race_mid_handshake_abort_recovery():
    print("[TEST] 11. Race: 真實 Server 握手中途對手斷線觸發 ABORT 後立即重配")
    port = BASE_PORT + 10
    server = await start_server(port)
    c1 = c3 = None
    sw = None
    try:
        c1 = await spawn_client(port, "survivor", "movie")
        await asyncio.sleep(0.15)

        sr, sw = await asyncio.open_connection(HOST, port)
        sw.write(b"LOGIN flaky 45010\nTAGS movie\n")
        await sw.drain()

        match_line = (await asyncio.wait_for(sr.readline(), timeout=2.0)).decode().strip()
        assert match_line.startswith("MATCH ")

        sw.close()
        await sw.wait_closed()
        sw = None

        await asyncio.sleep(0.2)
        c3 = await spawn_client(port, "steady", "movie")
        await asyncio.sleep(0.4)
        c3.stdin.write(b"recovered_from_abort\n")
        await c3.stdin.drain()
        assert await read_until(c1.stdout, "steady: recovered_from_abort", timeout=2.0) is not None
        print(" -> PASS")
    finally:
        if sw is not None:
            try:
                sw.close()
            except Exception:
                pass
        await asyncio.gather(stop_proc(c1), stop_proc(c3))
        await stop_server(server)


async def test_12_multi_client_concurrent_mvp_churn():
    print("[TEST] 12. 20 支真實 Client 高併發聊天、/skip 輪轉、突斷與 /quit 壓測")
    port = BASE_PORT + 11
    server = await start_server(port)
    clients = []
    try:
        for i in range(20):
            p = await spawn_client(port, f"churn{i:02d}", "tech")
            clients.append(p)
            await asyncio.sleep(0.02)

        await asyncio.sleep(0.5)
        for i, p in enumerate(clients):
            if p.returncode is None:
                p.stdin.write(f"msg_from_{i}\n".encode())
                await p.stdin.drain()

        await asyncio.sleep(0.3)
        for i in (0, 1):
            if clients[i].returncode is None:
                clients[i].kill()
                await clients[i].wait()

        for i in range(2, 20, 2):
            if clients[i].returncode is None:
                clients[i].stdin.write(b"/skip\n")
                await clients[i].stdin.drain()

        await asyncio.sleep(0.8)
        for i in range(2, 20):
            p = clients[i]
            if p.returncode is None:
                p.stdin.write(f"round2_from_{i}\n".encode())
                await p.stdin.drain()

        await asyncio.sleep(0.4)
        for i in range(2, 20):
            p = clients[i]
            if p.returncode is None:
                p.stdin.write(b"/quit\n")
                await p.stdin.drain()

        for i in range(2, 20):
            p = clients[i]
            rc = await asyncio.wait_for(p.wait(), timeout=3.0)
            out = (await p.stdout.read()).decode("utf-8", errors="replace")
            assert "AddressSanitizer" not in out and "runtime error:" not in out, f"Sanitizer 錯誤:\n{out}"
            assert rc == 0, f"churn{i:02d} 非正常退出碼: {rc}"
        print(" -> PASS")
    finally:
        await asyncio.gather(*(stop_proc(p) for p in clients))
        await stop_server(server)


async def main():
    if not os.path.exists(SERVER_BIN) or not os.path.exists(CLIENT_BIN):
        print(f"錯誤: 找不到執行檔 ({SERVER_BIN} / {CLIENT_BIN})")
        sys.exit(1)

    print(f"=== 執行 11/9 MVP 全方位聯調與 Race 測試 ({SERVER_BIN} + {CLIENT_BIN}) ===\n")
    await test_1_e2e_chat_skip_and_rematch()
    await test_2_race_simultaneous_skip()
    await test_3_race_sudden_crash_and_peer_offline()
    await test_4_graceful_quit_during_chat()
    await test_5_confirming_2s_timeout_peer_lost()
    await test_6_race_peer_offline_before_peer_eof()
    await test_7_rapid_skip_and_delayed_previous_peer_disconnect()
    await test_8_chat_length_boundary_and_burst()
    await test_9_cooldown_isolation_when_alone()
    await test_10_race_simultaneous_skip_and_quit()
    await test_11_race_mid_handshake_abort_recovery()
    await test_12_multi_client_concurrent_mvp_churn()
    print("\n=== 11/9 MVP 12 項全方位聯調與 Race 測試全數 PASS ===")


if __name__ == "__main__":
    asyncio.run(main())
