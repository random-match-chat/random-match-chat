/* games/game.c 的單元測試。
 * 不需要網路、也不連結 core.c／conv.c：peer_send 與 core_set_stdin_raw 用假的取代，
 * rps_ops／c4_ops 用假遊戲取代，tug_ops 刻意不定義（驗證 weak symbol 為 NULL 時的行為）。
 * 編譯與執行：make test_game */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "games/game.h"
#include "client/core.h"

/* ---------- 測試框架 ---------- */
static int checks, failures;

#define CHECK(c) do { \
    checks++; \
    if (!(c)) { failures++; fprintf(stderr, "    FAIL line %d: %s\n", __LINE__, #c); } \
} while (0)

#define PEER(s, t) game_on_peer_line((s), (t))
#define SENT(i, s) CHECK((i) < nsent && strcmp(sent[i], (s)) == 0)

/* ---------- 假的 core ---------- */
static char sent[32][160];
static int  nsent;
static int  send_fail;
static int  raw_state;

int peer_send(const char *fmt, ...)
{
    va_list ap;
    if (send_fail) return -1;
    va_start(ap, fmt);
    vsnprintf(sent[nsent < 32 ? nsent : 31], sizeof sent[0], fmt, ap);
    va_end(ap);
    nsent++;
    return 0;
}

void core_set_stdin_raw(int on) { raw_state = on; }

/* ---------- 假遊戲：記錄框架對它做了什麼 ---------- */
struct fake {
    int start_n;  struct game_start start;  int raw_at_start;
    int stdin_n;  char stdin_last[64];
    int peer_n;   char peer_name[32], peer_args[64];
    int tick_n;
    int next_to;
    int end_n;    enum game_end_cause cause;  enum game_outcome outcome;
    char reason[16];  int has_reason;
    int active_at_end, raw_at_end;
};
static struct fake rf, cf;
static int hook_invite;   /* 1 = on_end 裡立刻再邀請一場（驗證 on_end 時狀態已是 IDLE） */

#define DEFINE_FAKE(NAME, F, TYPE, RAW) \
static void NAME##_start(const struct game_start *s) \
{ F.start_n++; F.start = *s; F.raw_at_start = raw_state; } \
static void NAME##_stdin(const char *in, int64_t now) \
{ (void)now; F.stdin_n++; snprintf(F.stdin_last, sizeof F.stdin_last, "%s", in); } \
static void NAME##_peer(const char *name, const char *args, int64_t now) \
{ (void)now; F.peer_n++; \
  snprintf(F.peer_name, sizeof F.peer_name, "%s", name); \
  snprintf(F.peer_args, sizeof F.peer_args, "%s", args); } \
static void NAME##_tick(int64_t now) { (void)now; F.tick_n++; } \
static int  NAME##_next(int64_t now) { (void)now; return F.next_to; } \
static void NAME##_end(const struct game_end *e) \
{ F.end_n++; F.cause = e->cause; F.outcome = e->outcome; \
  F.has_reason = (e->reason != NULL); \
  snprintf(F.reason, sizeof F.reason, "%s", e->reason ? e->reason : ""); \
  F.active_at_end = game_active(); F.raw_at_end = raw_state; \
  if (hook_invite) game_on_stdin("/c4", 5000); } \
const struct game_ops NAME##_ops = { TYPE, RAW, NAME##_start, NAME##_stdin, \
    NAME##_peer, NAME##_tick, NAME##_next, NAME##_end };

DEFINE_FAKE(rps, rf, GAME_TYPE_RPS, 0)   /* 行模式 */
DEFINE_FAKE(c4,  cf, GAME_TYPE_C4,  1)   /* 這裡用 raw 模式，測框架的 raw 切換 */

/* ---------- 共用準備動作 ---------- */
static void reset(int is_host)
{
    memset(&rf, 0, sizeof rf);
    memset(&cf, 0, sizeof cf);
    rf.next_to = cf.next_to = -1;
    memset(sent, 0, sizeof sent);
    nsent = 0;
    send_fail = 0;
    raw_state = 0;
    hook_invite = 0;
    game_session_start(is_host);
}

/* host 邀請（id 2）並被接受，進入 PLAYING；sent[0] 是邀請 */
static void host_playing(void)
{
    reset(1);
    game_on_stdin("/rps", 1000);
    PEER("GAME_ACCEPT 2", 1100);
    CHECK(game_active());
}

static void host_playing_c4(void)
{
    reset(1);
    game_on_stdin("/c4", 1000);
    PEER("GAME_ACCEPT 2", 1100);
    CHECK(game_active());
}

/* guest 被邀請（id 2）並輸入 /y，進入 PLAYING；sent[0] 是 ACCEPT */
static void guest_playing(void)
{
    reset(0);
    PEER("GAME_INVITE 2 rps", 1000);
    game_on_stdin("/y", 1100);
    CHECK(game_active());
}

/* ---------- 邀請 ---------- */
static void t_invite_basic(void)
{
    reset(1);
    CHECK(game_on_stdin("hello", 0) == 0);
    CHECK(nsent == 0);
    CHECK(game_on_stdin("/rps", 1000) == 1);
    CHECK(nsent == 1);
    SENT(0, "GAME_INVITE 2 rps");
    CHECK(game_next_timeout_ms(1000) == GAME_INVITE_TIMEOUT_MS);
    CHECK(game_next_timeout_ms(4000) == GAME_INVITE_TIMEOUT_MS - 3000);
    CHECK(!game_active());
    /* INVITING：再輸入遊戲指令只提示；聊天不處理 */
    CHECK(game_on_stdin("/c4", 1500) == 1);
    CHECK(nsent == 1);
    CHECK(game_on_stdin("hi", 1500) == 0);
}

static void t_invite_ids(void)
{
    reset(0);
    game_on_stdin("/rps", 0);
    SENT(0, "GAME_INVITE 3 rps");            /* guest 為奇數 */
    reset(1);
    game_on_stdin("/rps", 0);
    game_on_tick(GAME_INVITE_TIMEOUT_MS);
    game_on_stdin("/rps", 20000);
    SENT(1, "GAME_INVITE 4 rps");            /* 第二場：seq 2 */
}

static void t_unknown_game(void)
{
    reset(1);
    CHECK(game_on_stdin("/tug", 1000) == 1); /* tug_ops 未定義 → 尚未提供 */
    CHECK(nsent == 0);
    CHECK(game_next_timeout_ms(1000) == -1);
}

static void t_accept_reject(void)
{
    reset(1);
    game_on_stdin("/rps", 1000);
    PEER("GAME_ACCEPT 9", 1100);             /* id 不符：忽略 */
    CHECK(!game_active());
    CHECK(rf.start_n == 0);
    PEER("GAME_REJECT 9", 1100);
    CHECK(game_next_timeout_ms(1100) > 0);   /* 仍在 INVITING */
    PEER("GAME_ACCEPT 2", 1200);
    CHECK(game_active());
    CHECK(rf.start_n == 1);
    CHECK(rf.start.game_id == 2);
    CHECK(rf.start.is_host == 1);
    CHECK(rf.start.i_invited == 1);
    CHECK(rf.start.now_ms == 1200);
    CHECK(rf.raw_at_start == 0);

    reset(1);
    game_on_stdin("/rps", 1000);
    PEER("GAME_REJECT 2", 1100);
    CHECK(!game_active());
    CHECK(game_next_timeout_ms(1100) == -1);
    CHECK(game_on_stdin("/rps", 1200) == 1); /* 可以再邀請 */
    SENT(1, "GAME_INVITE 4 rps");
}

static void t_invite_timeout(void)
{
    reset(1);
    game_on_stdin("/rps", 1000);
    game_on_tick(10999);
    CHECK(game_next_timeout_ms(10999) == 1); /* 差 1 ms，還沒逾時 */
    game_on_tick(11000);
    CHECK(game_next_timeout_ms(11000) == -1);
    CHECK(nsent == 1);                       /* 邀請方逾時不送任何訊息 */
}

static void t_invited(void)
{
    reset(0);
    PEER("GAME_INVITE 2 rps", 5000);
    CHECK(nsent == 0);
    CHECK(game_next_timeout_ms(5000) == GAME_INVITE_TIMEOUT_MS);
    CHECK(game_on_stdin("hello", 5100) == 0);
    CHECK(game_on_stdin("/rps", 5100) == 0);
    CHECK(game_on_stdin("/y", 5200) == 1);
    SENT(0, "GAME_ACCEPT 2");
    CHECK(game_active());
    CHECK(rf.start.game_id == 2);
    CHECK(rf.start.is_host == 0);
    CHECK(rf.start.i_invited == 0);

    reset(0);
    PEER("GAME_INVITE 2 rps", 5000);
    CHECK(game_on_stdin("/n", 5100) == 1);
    SENT(0, "GAME_REJECT 2");
    CHECK(!game_active());
    CHECK(game_next_timeout_ms(5100) == -1);
}

static void t_invited_timeout(void)
{
    reset(0);
    PEER("GAME_INVITE 2 rps", 5000);
    game_on_tick(14999);
    CHECK(nsent == 0);
    game_on_tick(15000);
    SENT(0, "GAME_REJECT 2");                /* 被邀請方逾時要通知對方 */
    CHECK(game_next_timeout_ms(15000) == -1);
}

static void t_invited_second_invite(void)
{
    reset(0);
    PEER("GAME_INVITE 2 rps", 5000);
    PEER("GAME_INVITE 4 c4", 5100);
    SENT(0, "GAME_REJECT 4");
    game_on_stdin("/y", 5200);
    SENT(1, "GAME_ACCEPT 2");                /* 保留第一個邀請 */
    CHECK(rf.start_n == 1);
    CHECK(cf.start_n == 0);
}

static void t_invite_unknown_type(void)
{
    reset(0);
    PEER("GAME_INVITE 2 tug", 1000);
    SENT(0, "GAME_REJECT 2");
    CHECK(game_next_timeout_ms(1000) == -1);
    PEER("GAME_INVITE 4 xyz", 1000);
    SENT(1, "GAME_REJECT 4");
}

static void t_glare_host(void)
{
    reset(1);
    game_on_stdin("/rps", 1000);             /* id 2 */
    PEER("GAME_INVITE 3 c4", 1050);          /* guest 同時邀請：host 忽略 */
    CHECK(nsent == 1);
    PEER("GAME_ACCEPT 2", 1100);
    CHECK(game_active());
    CHECK(rf.start_n == 1);
    CHECK(cf.start_n == 0);
}

static void t_glare_guest(void)
{
    reset(0);
    game_on_stdin("/rps", 1000);             /* id 3 */
    PEER("GAME_INVITE 2 c4", 1050);          /* guest 放棄自己的，改接受 host 的 */
    CHECK(nsent == 1);
    game_on_stdin("/y", 1100);
    SENT(1, "GAME_ACCEPT 2");
    CHECK(game_active());
    CHECK(cf.start_n == 1);
    CHECK(rf.start_n == 0);
    CHECK(cf.start.game_id == 2);
    CHECK(cf.start.i_invited == 0);
    CHECK(cf.raw_at_start == 1);             /* raw 模式在 on_start 之前已開 */
    PEER("GAME_ACCEPT 3", 1200);             /* 自己放棄的邀請的回覆：忽略 */
    CHECK(cf.start_n == 1);
}

static void t_idle_accept(void)
{
    reset(1);
    PEER("GAME_ACCEPT 7", 1000);             /* 邀請方已逾時 → 通知對方中止 */
    SENT(0, "GAME_ABORT 7 error");
}

static void t_malformed(void)
{
    reset(1);
    CHECK(PEER("hello", 0) == 0);
    CHECK(PEER("GAME_INVITE", 0) == 1);
    PEER("GAME_INVITE 2", 0);
    PEER("GAME_ACCEPT abc", 0);
    PEER("GAME_REJECT", 0);
    PEER("GAME_ABORT", 0);
    CHECK(nsent == 0);
    CHECK(!game_active());
    CHECK(PEER("RPS_COMMIT 2 x", 0) == 1);   /* IDLE 收到遊戲訊息：丟棄，不可當機 */
    CHECK(rf.peer_n == 0);
}

/* ---------- PLAYING ---------- */
static void t_playing_stdin_line(void)
{
    host_playing();
    CHECK(game_on_stdin("hello", 2000) == 1);
    CHECK(rf.stdin_n == 1);
    CHECK(strcmp(rf.stdin_last, "hello") == 0);
    CHECK(game_on_stdin("/skip", 2000) == 0);
    CHECK(game_on_stdin("/quit", 2000) == 0);
    CHECK(rf.stdin_n == 1);
    CHECK(game_active());
    CHECK(game_on_stdin("/resign", 2000) == 1);
    SENT(1, "GAME_ABORT 2 resign");
    CHECK(rf.end_n == 1);
    CHECK(rf.cause == GAME_END_LOCAL_ABORT);
    CHECK(rf.outcome == GAME_OUTCOME_LOSE);
    CHECK(strcmp(rf.reason, "resign") == 0);
    CHECK(rf.active_at_end == 0);
    CHECK(!game_active());
    CHECK(game_on_stdin("/rps", 3000) == 1); /* 結束後可再邀請 */
    SENT(2, "GAME_INVITE 4 rps");
}

static void t_playing_stdin_raw(void)
{
    host_playing_c4();
    CHECK(raw_state == 1);
    CHECK(cf.raw_at_start == 1);
    CHECK(game_on_stdin("x", 2000) == 1);
    CHECK(strcmp(cf.stdin_last, "x") == 0);
    CHECK(game_on_stdin("\n", 2000) == 1);
    CHECK(cf.stdin_n == 2);
    game_end();
    CHECK(raw_state == 0);
    CHECK(cf.raw_at_end == 0);               /* on_end 時 raw 已還原 */
    CHECK(cf.end_n == 1);
    CHECK(cf.cause == GAME_END_NORMAL);
}

static void t_peer_msgs(void)
{
    host_playing();
    CHECK(PEER("RPS_COMMIT 2 abc def", 2000) == 1);
    CHECK(rf.peer_n == 1);
    CHECK(strcmp(rf.peer_name, "RPS_COMMIT") == 0);
    CHECK(strcmp(rf.peer_args, "abc def") == 0);
    PEER("RPS_COMMIT 2", 2000);
    CHECK(rf.peer_n == 2);
    CHECK(strcmp(rf.peer_args, "") == 0);
    PEER("RPS_COMMIT 4 x", 2000);            /* id 不符 */
    PEER("C4_MOVE 2 3", 2000);               /* 不是這個遊戲 */
    PEER("TUG_PRESS 2", 2000);
    CHECK(rf.peer_n == 2);
    CHECK(cf.peer_n == 0);
}

static void t_tick_next(void)
{
    host_playing();
    rf.next_to = 1234;
    CHECK(game_next_timeout_ms(2000) == 1234);
    rf.next_to = 0;
    CHECK(game_next_timeout_ms(2000) == 0);
    rf.next_to = -1;
    CHECK(game_next_timeout_ms(2000) == -1);
    game_on_tick(2000);
    game_on_tick(2100);
    CHECK(rf.tick_n == 2);

    reset(1);
    game_on_stdin("/rps", 1000);
    game_on_tick(2000);
    CHECK(rf.tick_n == 0);                   /* 還沒開始，不轉給遊戲 */
}

/* ---------- 結束 ---------- */
static void t_game_end_once(void)
{
    host_playing();
    game_end();
    CHECK(rf.end_n == 1);
    CHECK(rf.cause == GAME_END_NORMAL);
    CHECK(rf.outcome == GAME_OUTCOME_NONE);
    CHECK(rf.has_reason == 0);
    CHECK(rf.active_at_end == 0);
    game_end();
    game_abort(GAME_ABORT_RESIGN);
    game_timeout(1);
    game_on_peer_gone();
    game_on_local_exit();
    PEER("GAME_ABORT 2 resign", 3000);
    CHECK(rf.end_n == 1);                    /* 恰好一次 */
    CHECK(nsent == 1);                       /* 結束後不再送任何訊息 */
}

static void t_abort_reasons(void)
{
    static const struct { const char *in, *wire; enum game_outcome out; const char *rsn; } c[] = {
        { "resign",    "GAME_ABORT 2 resign",    GAME_OUTCOME_LOSE, "resign"    },
        { "violation", "GAME_ABORT 2 violation", GAME_OUTCOME_WIN,  "violation" },
        { "error",     "GAME_ABORT 2 error",     GAME_OUTCOME_NONE, "error"     },
        { "timeout",   "GAME_ABORT 2 error",     GAME_OUTCOME_NONE, "error"     },
        { "bogus",     "GAME_ABORT 2 error",     GAME_OUTCOME_NONE, "error"     },
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        host_playing();
        game_abort(c[i].in);
        SENT(1, c[i].wire);
        CHECK(rf.end_n == 1);
        CHECK(rf.cause == GAME_END_LOCAL_ABORT);
        CHECK(rf.outcome == c[i].out);
        CHECK(strcmp(rf.reason, c[i].rsn) == 0);
        CHECK(!game_active());
    }
}

static void t_timeout_local(void)
{
    host_playing();
    game_timeout(1);                         /* 輸家是 host = 自己 */
    SENT(1, "GAME_ABORT 2 timeout host");
    CHECK(rf.outcome == GAME_OUTCOME_LOSE);
    CHECK(rf.cause == GAME_END_LOCAL_ABORT);
    CHECK(strcmp(rf.reason, "timeout") == 0);

    host_playing();
    game_timeout(0);                         /* 輸家是 guest */
    SENT(1, "GAME_ABORT 2 timeout guest");
    CHECK(rf.outcome == GAME_OUTCOME_WIN);

    guest_playing();
    game_timeout(1);                         /* guest 這一端判定 host 逾時 */
    SENT(1, "GAME_ABORT 2 timeout host");
    CHECK(rf.outcome == GAME_OUTCOME_WIN);
}

static void t_peer_abort(void)
{
    static const struct { const char *line; enum game_outcome out; const char *rsn; } c[] = {
        { "GAME_ABORT 2 resign",         GAME_OUTCOME_WIN,  "resign"    },
        { "GAME_ABORT 2 violation",      GAME_OUTCOME_LOSE, "violation" },
        { "GAME_ABORT 2 timeout host",   GAME_OUTCOME_LOSE, "timeout"   },
        { "GAME_ABORT 2 timeout guest",  GAME_OUTCOME_WIN,  "timeout"   },
        { "GAME_ABORT 2 timeout",        GAME_OUTCOME_NONE, "error"     },
        { "GAME_ABORT 2 timeout bogus",  GAME_OUTCOME_NONE, "error"     },
        { "GAME_ABORT 2 weird",          GAME_OUTCOME_NONE, "error"     },
        { "GAME_ABORT 2 error",          GAME_OUTCOME_NONE, "error"     },
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        host_playing();
        int before = nsent;
        PEER(c[i].line, 2000);
        CHECK(rf.end_n == 1);
        CHECK(rf.cause == GAME_END_PEER_ABORT);
        CHECK(rf.outcome == c[i].out);
        CHECK(strcmp(rf.reason, c[i].rsn) == 0);
        CHECK(nsent == before);              /* 不回送 GAME_ABORT */
    }

    guest_playing();
    PEER("GAME_ABORT 2 timeout host", 2000); /* 站在 guest：host 是輸家 → 我贏 */
    CHECK(rf.outcome == GAME_OUTCOME_WIN);

    host_playing();
    PEER("GAME_ABORT 9 resign", 2000);       /* id 不符 */
    CHECK(rf.end_n == 0);
    CHECK(game_active());
}

static void t_gone_exit(void)
{
    host_playing();
    game_on_peer_gone();
    CHECK(rf.end_n == 1);
    CHECK(rf.cause == GAME_END_PEER_GONE);
    CHECK(rf.outcome == GAME_OUTCOME_NONE);
    CHECK(rf.has_reason == 0);
    game_on_peer_gone();
    CHECK(rf.end_n == 1);

    host_playing();
    game_on_local_exit();
    CHECK(rf.end_n == 1);
    CHECK(rf.cause == GAME_END_SHUTDOWN);

    reset(1);                                /* INVITING：靜默取消 */
    game_on_stdin("/rps", 1000);
    game_on_peer_gone();
    CHECK(!game_active());
    CHECK(game_next_timeout_ms(1000) == -1);
    CHECK(rf.end_n == 0);
    CHECK(nsent == 1);

    reset(0);                                /* INVITED：靜默取消 */
    PEER("GAME_INVITE 2 rps", 1000);
    game_on_local_exit();
    CHECK(game_next_timeout_ms(1000) == -1);
    CHECK(rf.end_n == 0);
    CHECK(nsent == 0);

    reset(1);                                /* IDLE：不做事 */
    game_on_peer_gone();
    game_on_local_exit();
    CHECK(rf.end_n == 0);
    CHECK(nsent == 0);
}

static void t_send_fail(void)
{
    reset(1);
    send_fail = 1;
    CHECK(game_on_stdin("/rps", 1000) == 1);
    CHECK(game_next_timeout_ms(1000) == -1); /* 送不出去：維持 IDLE */
    send_fail = 0;
    game_on_stdin("/rps", 1000);
    CHECK(nsent == 1);

    reset(0);
    PEER("GAME_INVITE 2 rps", 1000);
    send_fail = 1;
    CHECK(game_on_stdin("/y", 1100) == 1);
    CHECK(!game_active());                   /* ACCEPT 沒送出，不能進入 PLAYING */
    CHECK(rf.start_n == 0);
    send_fail = 0;
    CHECK(game_next_timeout_ms(1100) > 0);   /* 仍是 INVITED */
    game_on_stdin("/y", 1200);
    CHECK(game_active());

    host_playing();
    send_fail = 1;
    game_abort(GAME_ABORT_RESIGN);
    CHECK(rf.end_n == 1);                    /* 送失敗也要結束，不能卡在 PLAYING */
    CHECK(!game_active());
}

static void t_end_hook(void)
{
    host_playing();
    hook_invite = 1;                         /* on_end 裡立刻邀請新的一場 */
    game_end();
    CHECK(rf.end_n == 1);
    CHECK(nsent == 2);
    SENT(1, "GAME_INVITE 4 c4");
    CHECK(game_next_timeout_ms(5000) > 0);   /* 新邀請成立：狀態在 on_end 前已是 IDLE */
}

static void t_raw_exit_paths(void)
{
    host_playing_c4();
    game_abort(GAME_ABORT_ERROR);
    CHECK(raw_state == 0 && cf.raw_at_end == 0);

    host_playing_c4();
    PEER("GAME_ABORT 2 resign", 2000);
    CHECK(raw_state == 0 && cf.raw_at_end == 0);

    host_playing_c4();
    game_on_peer_gone();
    CHECK(raw_state == 0 && cf.raw_at_end == 0);

    host_playing_c4();
    game_on_local_exit();
    CHECK(raw_state == 0 && cf.raw_at_end == 0);

    host_playing_c4();
    game_timeout(0);
    CHECK(raw_state == 0 && cf.raw_at_end == 0);
}

/* ---------- main ---------- */
#define RUN(fn) do { \
    int f0 = failures; \
    fn(); \
    fprintf(stderr, "%s  %s\n", failures == f0 ? "PASS" : "FAIL", #fn); \
} while (0)

int main(void)
{
    if (!freopen("/dev/null", "w", stdout)) return 2;   /* 框架印給使用者的訊息不顯示 */

    RUN(t_invite_basic);
    RUN(t_invite_ids);
    RUN(t_unknown_game);
    RUN(t_accept_reject);
    RUN(t_invite_timeout);
    RUN(t_invited);
    RUN(t_invited_timeout);
    RUN(t_invited_second_invite);
    RUN(t_invite_unknown_type);
    RUN(t_glare_host);
    RUN(t_glare_guest);
    RUN(t_idle_accept);
    RUN(t_malformed);
    RUN(t_playing_stdin_line);
    RUN(t_playing_stdin_raw);
    RUN(t_peer_msgs);
    RUN(t_tick_next);
    RUN(t_game_end_once);
    RUN(t_abort_reasons);
    RUN(t_timeout_local);
    RUN(t_peer_abort);
    RUN(t_gone_exit);
    RUN(t_send_fail);
    RUN(t_end_hook);
    RUN(t_raw_exit_paths);

    fprintf(stderr, "\n%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
