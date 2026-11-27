#!/usr/bin/env python3
"""server 的測試 client（假 client：不做 P2P，只講 server 協定）。

用法：python3 stress.py <scenario> [port]
  basic     兩個 client：MATCH → 兩輪失敗 → ABORT；MATCH → 成功 → CONNECTED → DONE
  cooldown  兩個 client：/skip 後 30 秒內不再配回同一人，之後會再配
  stress    幾百個 client 隨機行為（失敗、沉默、斷線、RST）＋ 協定不變式檢查
  slow      一個不讀資料又狂送垃圾的 client 不能卡住別人（SO_SNDTIMEO、鎖外送出）
  heartbeat 靜默的連線約 6 秒被關、有送 PING 的不會被關、靜默的一方讓對方收到 PEER_OFFLINE
"""
import asyncio, os, random, socket, struct, sys, time

HOST = "127.0.0.1"
PORT = 9000
HB_INTERVAL = 2.0   # 和 protocol.h 的 HB_INTERVAL_S、HB_TIMEOUT_S 對齊
HB_TIMEOUT = 6.0
TAGS = ["music", "game", "movie", "anime", "sport", "food", "travel", "tech"]

violations = []
stats = {"match": 0, "swap": 0, "connected": 0, "abort": 0, "done": 0, "rst": 0, "quit": 0,
         "peer_offline": 0, "errors": 0}
match_log = {}      # match id -> list of (client idx, role, token, peer_nick, round-1 nick)


def violation(msg):
    violations.append(msg)
    print("VIOLATION:", msg, flush=True)


def rst_close(w):
    sock = w.get_extra_info("socket")
    if sock is not None:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
    w.close()


class Client:
    def __init__(self, idx, behavior="normal", tags=None):
        self.idx = idx
        self.nick = "c%d" % idx
        self.behavior = behavior
        self.tags = tags or random.sample(TAGS, random.randint(1, 3))
        self.st = "NEW"
        self.cur = None
        self.round = 0
        self.r = self.w = None
        self.closed = False
        self.matches_seen = []     # (time, match id, peer nick)
        self.ended = []            # (time, match id, reason, peer nick)
        self.log = []
        self.next_ping = 0.0

    def send(self, line):
        if not self.closed:
            self.w.write((line + "\n").encode())

    async def connect(self):
        self.r, self.w = await asyncio.open_connection(HOST, PORT)
        self.send("LOGIN %s %d" % (self.nick, random.randint(1024, 65000)))
        self.send("TAGS %s" % ",".join(self.tags))
        self.st = "WAIT"

    def shut(self, how):
        if self.closed:
            return
        self.closed = True
        if how == "rst":
            stats["rst"] += 1
            rst_close(self.w)
        elif how == "quit":
            stats["quit"] += 1
            self.w.write(b"QUIT\n")
            self.w.close()
        else:
            self.w.close()

    # ---- 排程的動作（都先檢查狀態還沒變）----
    def send_result(self, mid, rnd, ok):
        if self.closed or self.st != "CONN" or self.cur != mid or self.round != rnd:
            return
        self.send("CONN_RESULT %d %d %s" % (mid, rnd, "ok" if ok else "fail"))

    def end_chat(self, mid, reason):
        if self.closed or self.st != "CHAT" or self.cur != mid:
            return
        self.send("DONE %d %s" % (mid, reason))
        self.ended.append((time.time(), mid, reason, self.peer))
        self.st = "WAIT"
        self.cur = None

    def abrupt(self, mid, how):
        if self.closed or self.cur != mid:
            return
        self.shut(how)

    # ---- 收到 server 訊息 ----
    def on_line(self, line):
        f = line.split(" ")
        loop = asyncio.get_event_loop()
        cmd = f[0]
        if cmd == "MATCH":
            stats["match"] += 1
            if self.st != "WAIT":
                violation("%s got MATCH in state %s" % (self.nick, self.st))
            if len(f) != 8:
                violation("bad MATCH fields: %r" % line)
                return
            mid = int(f[1])
            self.st, self.cur, self.round, self.peer = "CONN", mid, 1, f[2]
            self.matches_seen.append((time.time(), mid, f[2]))
            match_log.setdefault(mid, []).append((self.idx, f[6], f[5], f[2], self.nick))
            if len(f[5]) != 32:
                violation("bad token %r" % f[5])
            if self.behavior == "silent":
                return
            ok = random.random() > 0.3
            if random.random() < 0.03:
                loop.call_later(random.random() * 0.2, self.abrupt, mid, "rst")
                return
            loop.call_later(random.random() * 0.3, self.send_result, mid, 1, ok)
        elif cmd == "SWAP":
            stats["swap"] += 1
            mid, rnd = int(f[1]), int(f[2])
            if self.st != "CONN" or self.cur != mid or rnd != 2:
                violation("%s bad SWAP %r in state %s cur %s" % (self.nick, line, self.st, self.cur))
                return
            self.round = 2
            if self.behavior == "silent":
                return
            loop.call_later(random.random() * 0.3, self.send_result, mid, 2, random.random() > 0.3)
        elif cmd == "CONNECTED":
            stats["connected"] += 1
            mid = int(f[1])
            if self.st != "CONN" or self.cur != mid:
                violation("%s bad CONNECTED %r in state %s cur %s" % (self.nick, line, self.st, self.cur))
                return
            self.st = "CHAT"
            x = random.random()
            if x < 0.70:
                loop.call_later(0.05 + random.random() * 0.4, self.end_chat, mid, "skip")
            elif x < 0.85:
                loop.call_later(0.05 + random.random() * 0.4, self.abrupt, mid, "quit")
            else:
                loop.call_later(0.05 + random.random() * 0.4, self.abrupt, mid, "rst")
        elif cmd == "ABORT":
            stats["abort"] += 1
            mid = int(f[1])
            if self.st != "CONN" or self.cur != mid:
                violation("%s bad ABORT %r in state %s cur %s" % (self.nick, line, self.st, self.cur))
                return
            self.st, self.cur = "WAIT", None
        elif cmd == "PEER_OFFLINE":
            stats["peer_offline"] += 1
            mid = int(f[1])
            if self.st == "CHAT" and self.cur == mid:
                loop.call_later(random.random() * 0.2, self.end_chat, mid, "peer_offline")
            # 其他情況是過期通知，client 會丟棄
        elif cmd == "PONG":
            pass
        elif cmd == "ERROR":
            stats["errors"] += 1
            if not getattr(self, "expect_errors", False):
                violation("%s got %r in state %s" % (self.nick, line, self.st))
        else:
            violation("unknown server message %r" % line)

    async def run(self, until):
        try:
            await self.connect()
            while time.time() < until and not self.closed:
                if time.time() >= self.next_ping:
                    self.send("PING")
                    self.next_ping = time.time() + HB_INTERVAL
                try:
                    line = await asyncio.wait_for(self.r.readline(), timeout=1.0)
                except asyncio.TimeoutError:
                    continue
                if not line:
                    if not self.closed:
                        violation("%s: server closed the connection (state %s)" % (self.nick, self.st))
                    return
                self.on_line(line.decode().rstrip("\n"))
        except (ConnectionResetError, BrokenPipeError):
            if not self.closed:
                violation("%s: connection reset by server" % self.nick)
        finally:
            if not self.closed:
                self.shut("close")


async def probe_alive():
    """連上去、登入兩次：第二次一定是 ERROR bad_state（會碰到 g_lock）。"""
    r, w = await asyncio.open_connection(HOST, PORT)
    w.write(b"LOGIN probe 5000\nLOGIN probe 5000\n")
    line = await asyncio.wait_for(r.readline(), timeout=3)
    w.close()
    return line.decode().strip()


async def readline_t(r, t):
    """讀一行，略過 PONG；t 秒內沒有別的行就丟 asyncio.TimeoutError。"""
    end = time.time() + t
    while True:
        left = end - time.time()
        if left <= 0:
            raise asyncio.TimeoutError
        line = (await asyncio.wait_for(r.readline(), timeout=left)).decode().strip()
        if line != "PONG":
            return line


def start_pinger(w):
    """背景 task：每 HB_INTERVAL 秒送一次 PING，讓長時間閒置的連線不會被 server 關掉。"""
    async def loop():
        while True:
            await asyncio.sleep(HB_INTERVAL)
            w.write(b"PING\n")
    return asyncio.create_task(loop())


# ---------------- 場景 ----------------
async def scenario_basic():
    async def mk(nick, tags):
        r, w = await asyncio.open_connection(HOST, PORT)
        w.write(("LOGIN %s 4000\nTAGS %s\n" % (nick, tags)).encode())
        return r, w
    ra, wa = await mk("alice", "music,game")
    await asyncio.sleep(0.2)
    rb, wb = await mk("bob", "game,tech")
    la = (await readline_t(ra, 2)).split(" ")
    lb = (await readline_t(rb, 2)).split(" ")
    print("A:", la, "\nB:", lb)
    assert la[0] == "MATCH" and lb[0] == "MATCH" and la[1] == lb[1]
    assert la[5] == lb[5], "token differs"
    assert la[6] == "connect" and lb[6] == "listen", "alice waited longer, must connect"
    assert la[7] == "game" and lb[7] == "game"
    assert la[2] == "bob" and lb[2] == "alice"
    mid = la[1]
    # round 1: alice fails, bob ok  -> SWAP to both
    wa.write(("CONN_RESULT %s 1 fail\n" % mid).encode())
    wb.write(("CONN_RESULT %s 1 ok\n" % mid).encode())
    sa = (await readline_t(ra, 2)).split(" ")
    sb = (await readline_t(rb, 2)).split(" ")
    print("SWAP:", sa, sb)
    assert sa == ["SWAP", mid, "2", "listen"] and sb == ["SWAP", mid, "2", "connect"]
    # round 2: both fail -> ABORT
    wa.write(("CONN_RESULT %s 2 fail\n" % mid).encode())
    wb.write(("CONN_RESULT %s 2 fail\n" % mid).encode())
    assert (await readline_t(ra, 2)) == "ABORT " + mid
    assert (await readline_t(rb, 2)) == "ABORT " + mid
    print("ABORT ok; cooldown should block an immediate re-match")
    try:
        await readline_t(ra, 1.5)
        raise AssertionError("re-matched during cooldown")
    except asyncio.TimeoutError:
        pass
    # 兩人 /quit 掉，換新的一對測成功路徑
    wa.close(); wb.close()
    await asyncio.sleep(0.3)
    rc_, wc = await mk("carol", "anime")
    rd, wd = await mk("dave", "anime")
    lc = (await readline_t(rc_, 2)).split(" ")
    ld = (await readline_t(rd, 2)).split(" ")
    mid = lc[1]
    wc.write(("CONN_RESULT %s 1 ok\n" % mid).encode())
    wd.write(("CONN_RESULT %s 1 ok\n" % mid).encode())
    assert (await readline_t(rc_, 2)) == "CONNECTED " + mid
    assert (await readline_t(rd, 2)) == "CONNECTED " + mid
    # stale CONN_RESULT (wrong round) is dropped silently, DONE returns to waiting
    wc.write(("DONE %s skip\n" % mid).encode())
    await asyncio.sleep(0.2)
    wd.close()           # dave disconnects after carol already left: nobody should be notified
    await asyncio.sleep(0.3)
    wc.write(b"LOGIN again 1\n")   # carol is WAITING -> bad_state
    assert (await readline_t(rc_, 2)) == "ERROR bad_state"
    wc.write(b"TAGS music,music\n")
    assert (await readline_t(rc_, 2)) == "ERROR bad_tags"
    wc.write(b"HELLO\n")
    assert (await readline_t(rc_, 2)) == "ERROR bad_msg"
    wc.write(b"LOGIN  x 5\n")
    assert (await readline_t(rc_, 2)) == "ERROR bad_msg"
    print("PEER_OFFLINE: carol and dave match again? (cooldown blocks) ->")
    wc.close()
    print("basic OK")


async def scenario_peer_offline():
    async def mk(nick, tags):
        r, w = await asyncio.open_connection(HOST, PORT)
        w.write(("LOGIN %s 4000\nTAGS %s\n" % (nick, tags)).encode())
        return r, w
    ra, wa = await mk("pa", "food")
    rb, wb = await mk("pb", "food")
    la = (await readline_t(ra, 2)).split(" ")
    await readline_t(rb, 2)
    mid = la[1]
    wa.write(("CONN_RESULT %s 1 ok\n" % mid).encode())
    wb.write(("CONN_RESULT %s 1 ok\n" % mid).encode())
    assert (await readline_t(ra, 2)) == "CONNECTED " + mid
    assert (await readline_t(rb, 2)) == "CONNECTED " + mid
    rst_close(wb)                         # pb 當機
    assert (await readline_t(ra, 2)) == "PEER_OFFLINE " + mid
    wa.write(("DONE %s peer_offline\n" % mid).encode())
    await asyncio.sleep(0.2)
    wa.write(b"LOGIN x 1\n")
    assert (await readline_t(ra, 2)) == "ERROR bad_state"      # 回到等待、server 沒壞
    wa.close()
    print("peer_offline OK")


async def scenario_cooldown():
    async def mk(nick):
        r, w = await asyncio.open_connection(HOST, PORT)
        w.write(("LOGIN %s 4000\nTAGS food\n" % nick).encode())
        return r, w
    ra, wa = await mk("ca")
    rb, wb = await mk("cb")
    pingers = [start_pinger(wa), start_pinger(wb)]
    la = (await readline_t(ra, 2)).split(" ")
    await readline_t(rb, 2)
    mid = la[1]
    wa.write(("CONN_RESULT %s 1 ok\n" % mid).encode())
    wb.write(("CONN_RESULT %s 1 ok\n" % mid).encode())
    await readline_t(ra, 2); await readline_t(rb, 2)
    t0 = time.time()
    wa.write(("DONE %s skip\n" % mid).encode())
    wb.write(("DONE %s peer_bye\n" % mid).encode())
    try:
        line = await readline_t(ra, 25)
        raise AssertionError("re-matched during cooldown after %.1fs: %s" % (time.time() - t0, line))
    except asyncio.TimeoutError:
        print("no re-match for 25 s (cooldown holds)")
    line = await readline_t(ra, 15)
    dt = time.time() - t0
    print("re-matched after %.1f s: %s" % (dt, line))
    assert line.startswith("MATCH") and 29 <= dt <= 33, dt
    for p in pingers:
        p.cancel()
    print("cooldown OK")


async def scenario_heartbeat():
    async def mk(nick, tags):
        r, w = await asyncio.open_connection(HOST, PORT)
        w.write(("LOGIN %s 4000\nTAGS %s\n" % (nick, tags)).encode())
        return r, w

    async def silent_is_closed():
        r, w = await mk("hs", "tech")
        t0 = time.time()
        line = await asyncio.wait_for(r.readline(), timeout=HB_TIMEOUT + 3)
        dt = time.time() - t0
        if line != b"" or not (HB_TIMEOUT - 0.5 <= dt <= HB_TIMEOUT + 1.5):
            violation("silent client: expected close after ~%.0f s, got %r after %.1f s" % (HB_TIMEOUT, line, dt))
        else:
            print("silent client closed after %.1f s" % dt)

    async def pinging_survives():
        r, w = await mk("hp", "sport")
        pongs = 0
        for _ in range(5):
            w.write(b"PING\n")
            line = await asyncio.wait_for(r.readline(), timeout=2)
            if line.decode().strip() != "PONG":
                violation("pinging client: expected PONG, got %r" % line)
                return
            pongs += 1
            await asyncio.sleep(HB_INTERVAL)
        w.close()
        print("pinging client alive for %.0f s, %d PONG" % (5 * HB_INTERVAL, pongs))

    async def silent_partner_offline():
        ra, wa = await mk("ha", "music")
        rb, wb = await mk("hb", "music")
        la = (await readline_t(ra, 2)).split(" ")
        await readline_t(rb, 2)
        mid = la[1]
        wa.write(("CONN_RESULT %s 1 ok\n" % mid).encode())
        wb.write(("CONN_RESULT %s 1 ok\n" % mid).encode())
        t0 = time.time()                    # ha 最後一次送資料
        assert (await readline_t(ra, 2)) == "CONNECTED " + mid
        assert (await readline_t(rb, 2)) == "CONNECTED " + mid
        pinger = start_pinger(wb)           # hb 持續 PING，ha 不再送任何東西
        try:
            line = await readline_t(rb, HB_TIMEOUT + 4)
        finally:
            pinger.cancel()
        dt = time.time() - t0
        if line != "PEER_OFFLINE " + mid or not (HB_TIMEOUT - 0.5 <= dt <= HB_TIMEOUT + 1.5):
            violation("silent partner: expected PEER_OFFLINE after ~%.0f s, got %r after %.1f s" % (HB_TIMEOUT, line, dt))
        else:
            print("PEER_OFFLINE after %.1f s of silence" % dt)
        wb.close()

    await asyncio.gather(silent_is_closed(), pinging_survives(), silent_partner_offline())
    if not violations:
        print("heartbeat OK")


async def scenario_stress(n=None, secs=25):
    n = n or int(os.environ.get('N', '300'))
    until = time.time() + secs
    cl = []
    for i in range(n):
        b = "silent" if i % 12 == 0 else "normal"
        cl.append(Client(i, b))
    tasks = []
    for i, c in enumerate(cl):
        tasks.append(asyncio.create_task(c.run(until)))
        if i % 50 == 49:
            await asyncio.sleep(0.2)          # 分批連，避免 backlog
    await asyncio.gather(*tasks)
    # 檢查：同一個 match id 的兩側資料要一致
    bad = 0
    for mid, ent in match_log.items():
        if len(ent) > 2:
            violation("match %d delivered to %d clients" % (mid, len(ent)))
        if len(ent) == 2:
            (i1, r1, t1, p1, n1), (i2, r2, t2, p2, n2) = ent
            if i1 == i2 or t1 != t2 or {r1, r2} != {"connect", "listen"} or p1 != n2 or p2 != n1:
                violation("match %d inconsistent: %r" % (mid, ent))
    print("matches delivered:", len(match_log), stats)
    print("probe:", await probe_alive())


async def scenario_slow():
    # B：接收緩衝縮到最小、狂送垃圾（server 的每則 ERROR 回覆都會塞進 B 的緩衝）、從不讀。
    sb = socket.socket()
    sb.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 2048)
    sb.connect((HOST, PORT))
    sb.setblocking(False)
    t0 = time.time()
    flood = b"x\n" * 4096
    sent = 0
    sb_dead_at = None
    last_progress = time.time()
    # D：健康 client，在 B 卡住期間要能正常互動（會碰到 g_lock）
    lat = []

    async def healthy_probe():
        for _ in range(8):
            t = time.time()
            line = await probe_alive()
            lat.append(time.time() - t)
            assert line == "ERROR bad_state", line
            await asyncio.sleep(0.4)

    probe_task = asyncio.create_task(healthy_probe())
    while time.time() - t0 < 12:
        try:
            sent += sb.send(flood)
            last_progress = time.time()
        except BlockingIOError:
            await asyncio.sleep(0.05)
        except (BrokenPipeError, ConnectionResetError):
            sb_dead_at = time.time() - last_progress     # 卡住多久後被 server 斷線
            break
    await probe_task
    print("flooded %d bytes; slow client dropped by server %s s after its last progress; probe latencies max %.3f s"
          % (sent, "%.1f" % sb_dead_at if sb_dead_at else "NEVER", max(lat)))
    assert sb_dead_at is not None and 2.5 <= sb_dead_at <= 6, "slow client was not dropped (SO_SNDTIMEO)"
    assert max(lat) < 1.0, "healthy client was blocked: g_lock held during I/O?"
    print("slow OK")


async def main():
    global PORT
    sc = sys.argv[1]
    if len(sys.argv) > 2:
        PORT = int(sys.argv[2])
    random.seed(int(os.environ.get('SEED', '12345')))
    await {"basic": scenario_basic, "cooldown": scenario_cooldown, "stress": scenario_stress,
           "slow": scenario_slow, "peer_offline": scenario_peer_offline,
           "heartbeat": scenario_heartbeat}[sc]()
    if violations:
        print("FAILED: %d violations" % len(violations))
        sys.exit(1)
    print("PASS")

asyncio.run(main())
