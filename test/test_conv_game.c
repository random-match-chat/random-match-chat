/* client/conv.c 對遊戲框架（game_*）的掛鉤測試。
 * 只連結 conv.c：core.h 與 game.h 的函式都用假的取代，記錄「呼叫了什麼、順序如何」。
 * 編譯與執行：make test_conv_game */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "client/conv.h"
#include "client/core.h"
#include "games/game.h"

/* ---------- 測試框架 ---------- */
static int checks, failures;

#define CHECK(c) do { \
    checks++; \
    if (!(c)) { failures++; fprintf(stderr, "    FAIL line %d: %s\n", __LINE__, #c); } \
} while (0)

/* 呼叫紀錄：依順序存字串 */
static char logbuf[64][128];
static int  nlog;

static void L(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logbuf[nlog < 64 ? nlog : 63], sizeof logbuf[0], fmt, ap);
    va_end(ap);
    nlog++;
}

#define LOG(i, s)  CHECK((i) < nlog && strcmp(logbuf[i], (s)) == 0)

static int count_prefix(const char *prefix)
{
    int n = 0;
    for (int i = 0; i < nlog && i < 64; i++)
        if (strncmp(logbuf[i], prefix, strlen(prefix)) == 0) n++;
    return n;
}

/* ---------- 假的 core ---------- */
static int64_t fake_now;

int peer_send(const char *fmt, ...)
{
    char buf[128];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    L("peer_send:%s", buf);
    return 0;
}
void core_end_session(const char *reason) { L("core_end_session:%s", reason); }
void core_quit(void)                      { L("core_quit"); }
void core_set_stdin_raw(int on)           { (void)on; }
int64_t core_now_ms(void)                 { return fake_now; }

/* ---------- 假的 game ---------- */
static int game_stdin_ret;      /* game_on_stdin 的回傳值 */
static int game_peer_ret;       /* game_on_peer_line 的回傳值 */
static int game_timeout_ret;    /* game_next_timeout_ms 的回傳值 */

void game_session_start(int is_host)  { L("game_session_start:%d", is_host); }
int  game_on_stdin(const char *line, int64_t now_ms)
{ L("game_on_stdin:%s@%lld", line, (long long)now_ms); return game_stdin_ret; }
int  game_on_peer_line(const char *line, int64_t now_ms)
{ L("game_on_peer_line:%s@%lld", line, (long long)now_ms); return game_peer_ret; }
void game_on_peer_gone(void)          { L("game_on_peer_gone"); }
void game_on_local_exit(void)         { L("game_on_local_exit"); }
void game_on_tick(int64_t now_ms)     { L("game_on_tick:%lld", (long long)now_ms); }
int  game_next_timeout_ms(int64_t now_ms)
{ (void)now_ms; L("game_next_timeout_ms"); return game_timeout_ret; }
int  game_active(void)                { return 0; }
void game_end(void)                   {}
void game_abort(const char *reason)   { (void)reason; }
void game_timeout(int loser_is_host)  { (void)loser_is_host; }

/* ---------- 共用準備 ---------- */
static void reset(void)
{
    nlog = 0;
    memset(logbuf, 0, sizeof logbuf);
    fake_now = 0;
    game_stdin_ret = game_peer_ret = 0;
    game_timeout_ret = -1;
}

/* 開始一場對話（CHATTING），並清掉 conv_start 本身的紀錄 */
static void chatting(int is_host)
{
    reset();
    conv_start(is_host, "bob");
    nlog = 0;
}

/* ---------- 測試 ---------- */
static void t_start(void)
{
    reset();
    conv_start(1, "bob");
    LOG(0, "game_session_start:1");
    reset();
    conv_start(0, "bob");
    LOG(0, "game_session_start:0");
}

static void t_stdin_chat(void)
{
    chatting(1);
    fake_now = 777;
    conv_on_stdin("hello");
    LOG(0, "game_on_stdin:hello@777");       /* 先問遊戲，且時間來自 core_now_ms */
    LOG(1, "peer_send:CHAT hello");          /* 遊戲不處理 → 照原本當聊天送出 */
    CHECK(nlog == 2);
}

static void t_stdin_taken_by_game(void)
{
    chatting(1);
    game_stdin_ret = 1;
    conv_on_stdin("/rps");
    CHECK(nlog == 1);                        /* 只問遊戲，不送聊天、不結束對話 */
    LOG(0, "game_on_stdin:/rps@0");
    conv_on_stdin("hi");
    CHECK(count_prefix("peer_send") == 0);
}

static void t_skip_quit(void)
{
    chatting(1);
    conv_on_stdin("/skip");
    LOG(0, "game_on_stdin:/skip@0");
    LOG(1, "game_on_local_exit");            /* 先通知遊戲 */
    LOG(2, "core_end_session:" DONE_SKIP);   /* 再結束對話 */
    CHECK(nlog == 3);
    nlog = 0;
    conv_on_tick(100);                       /* 對話已結束：不再 tick 遊戲 */
    CHECK(count_prefix("game_on_tick") == 0);

    chatting(1);
    conv_on_stdin("/quit");
    LOG(1, "game_on_local_exit");
    LOG(2, "core_quit");
    CHECK(nlog == 3);
}

static void t_peer_line(void)
{
    chatting(1);
    fake_now = 888;
    game_peer_ret = 1;
    conv_on_peer_line("RPS_COMMIT 2 abc");
    CHECK(nlog == 1);
    LOG(0, "game_on_peer_line:RPS_COMMIT 2 abc@888");

    chatting(1);
    conv_on_peer_line("CHAT hi");            /* 遊戲不處理 → conv 自己印聊天 */
    CHECK(nlog == 1);
    CHECK(count_prefix("game_on_peer_gone") == 0);
}

static void t_peer_bye(void)
{
    chatting(1);
    conv_on_peer_line("BYE");
    LOG(0, "game_on_peer_line:BYE@0");
    LOG(1, "game_on_peer_gone");             /* 先通知遊戲，再結束對話 */
    LOG(2, "core_end_session:" DONE_PEER_BYE);
    CHECK(nlog == 3);
}

static void t_peer_closed_and_confirm(void)
{
    chatting(1);
    conv_on_peer_closed(0);
    LOG(0, "game_on_peer_gone");
    CHECK(nlog == 1);
    nlog = 0;
    /* CONFIRMING：用 conv 自己的計時，不問遊戲 */
    CHECK(conv_next_timeout_ms(500) == 1500);
    CHECK(count_prefix("game_next_timeout_ms") == 0);
    conv_on_tick(1999);
    CHECK(count_prefix("core_end_session") == 0);
    CHECK(count_prefix("game_on_tick") == 0);
    conv_on_tick(2000);
    LOG(0, "core_end_session:" DONE_PEER_LOST);
    CHECK(nlog == 1);
    CHECK(conv_next_timeout_ms(2500) == -1);
}

static void t_peer_offline(void)
{
    chatting(1);
    conv_on_peer_offline();
    LOG(0, "game_on_peer_gone");
    LOG(1, "core_end_session:" DONE_PEER_OFFLINE);
    CHECK(nlog == 2);

    chatting(1);                             /* 確認中收到 PEER_OFFLINE */
    conv_on_peer_closed(0);
    nlog = 0;
    conv_on_peer_offline();
    LOG(0, "game_on_peer_gone");
    LOG(1, "core_end_session:" DONE_PEER_OFFLINE);
    nlog = 0;
    conv_on_tick(2500);
    CHECK(nlog == 0);                        /* 之後不再有任何呼叫 */
}

static void t_tick_and_timeout(void)
{
    chatting(1);
    conv_on_tick(1234);
    LOG(0, "game_on_tick:1234");
    CHECK(nlog == 1);

    game_timeout_ret = 4321;                 /* CHATTING：直接用遊戲給的值 */
    nlog = 0;
    CHECK(conv_next_timeout_ms(1000) == 4321);
    LOG(0, "game_next_timeout_ms");
    game_timeout_ret = 0;
    CHECK(conv_next_timeout_ms(1000) == 0);
    game_timeout_ret = -1;
    CHECK(conv_next_timeout_ms(1000) == 179000);
}

static void t_idle(void)
{
    chatting(1);
    conv_on_stdin("/skip");                  /* 對話結束 → IDLE */
    nlog = 0;
    CHECK(conv_next_timeout_ms(1000) == -1);
    conv_on_tick(1000);
    conv_on_peer_offline();                  /* IDLE：不做事 */
    CHECK(nlog == 0);
}

/* ---------- main ---------- */
#define RUN(fn) do { \
    int f0 = failures; \
    fn(); \
    fprintf(stderr, "%s  %s\n", failures == f0 ? "PASS" : "FAIL", #fn); \
} while (0)

int main(void)
{
    if (!freopen("/dev/null", "w", stdout)) return 2;

    RUN(t_start);
    RUN(t_stdin_chat);
    RUN(t_stdin_taken_by_game);
    RUN(t_skip_quit);
    RUN(t_peer_line);
    RUN(t_peer_bye);
    RUN(t_peer_closed_and_confirm);
    RUN(t_peer_offline);
    RUN(t_tick_and_timeout);
    RUN(t_idle);

    fprintf(stderr, "\n%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
