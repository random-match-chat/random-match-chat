#define _POSIX_C_SOURCE 200809L

#include "games/game.h"
#include "client/core.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ===== Mock 框架與 Core 介面 ===== */
static int g_raw_state = 0;
static int g_raw_calls = 0;
static int g_game_active = 0;
static int g_end_count = 0;
static enum game_end_cause g_last_cause;
static enum game_outcome g_last_outcome;
static const char *g_last_reason = NULL;

void core_set_stdin_raw(int on)
{
    g_raw_state = on ? 1 : 0;
    g_raw_calls++;
}

int peer_send(const char *fmt, ...)
{
    (void)fmt;
    return 0;
}

static void finish_mock(enum game_end_cause cause, enum game_outcome out, const char *reason)
{
    assert(g_game_active == 1);
    g_game_active = 0;
    g_last_cause = cause;
    g_last_outcome = out;
    g_last_reason = reason;
    core_set_stdin_raw(0);
    struct game_end e = { .cause = cause, .outcome = out, .reason = reason };
    tug_ops.on_end(&e);
    g_end_count++;
}

void game_end(void)
{
    finish_mock(GAME_END_NORMAL, GAME_OUTCOME_NONE, NULL);
}

void game_abort(const char *reason)
{
    assert(reason != NULL);
    enum game_outcome out = GAME_OUTCOME_NONE;
    if (strcmp(reason, GAME_ABORT_RESIGN) == 0) out = GAME_OUTCOME_LOSE;
    else if (strcmp(reason, GAME_ABORT_VIOLATION) == 0) out = GAME_OUTCOME_WIN;
    finish_mock(GAME_END_LOCAL_ABORT, out, reason);
}

void game_timeout(int loser_is_host)
{
    (void)loser_is_host;
    finish_mock(GAME_END_LOCAL_ABORT, GAME_OUTCOME_LOSE, GAME_ABORT_TIMEOUT);
}

static void start_mock_tug(uint32_t gid, int is_host, int64_t t0)
{
    g_game_active = 1;
    g_end_count = 0;
    g_last_reason = NULL;
    assert(tug_ops.raw_input == 1);
    assert(strcmp(tug_ops.type, GAME_TYPE_TUG) == 0);
    core_set_stdin_raw(1);
    struct game_start s = {
        .game_id = gid,
        .is_host = is_host,
        .i_invited = is_host,
        .now_ms = t0
    };
    tug_ops.on_start(&s);
}

int main(void)
{
    int checks = 0;

    /* 1. 未開局時狀態檢查 */
    assert(tug_ops.next_timeout_ms(0) == -1); checks++;
    tug_ops.on_stdin(" ", 0);
    tug_ops.on_tick(100);
    assert(g_game_active == 0); checks++;

    /* 2. Host 角色連拉 10 下獲勝 + raw mode 自動還原 */
    start_mock_tug(2, 1, 1000);
    assert(g_raw_state == 1); checks++;
    assert(tug_ops.next_timeout_ms(1000) == 200); checks++;

    for (int i = 0; i < 9; i++) {
        tug_ops.on_stdin(" ", 1000 + i * 10);
        assert(g_game_active == 1); checks++;
    }
    /* 第 10 下拉過終點線 */
    tug_ops.on_stdin("\n", 1100);
    assert(g_game_active == 0); checks++;
    assert(g_end_count == 1); checks++;
    assert(g_last_cause == GAME_END_NORMAL); checks++;
    assert(g_raw_state == 0); checks++;
    assert(tug_ops.next_timeout_ms(1200) == -1); checks++;

    /* 3. Guest 角色與無關按鍵 / 方向鍵 ESC sequence 防誤觸 */
    start_mock_tug(3, 0, 5000);
    tug_ops.on_stdin("a", 5010);
    tug_ops.on_stdin("1", 5020);
    tug_ops.on_stdin("\x1b", 5030);
    tug_ops.on_stdin("[", 5031);
    tug_ops.on_stdin("A", 5032);
    assert(g_game_active == 1); checks++;

    /* 按 'Q' 認輸 */
    tug_ops.on_stdin("Q", 5100);
    assert(g_game_active == 0); checks++;
    assert(g_end_count == 1); checks++;
    assert(g_last_cause == GAME_END_LOCAL_ABORT); checks++;
    assert(g_last_outcome == GAME_OUTCOME_LOSE); checks++;
    assert(strcmp(g_last_reason, GAME_ABORT_RESIGN) == 0); checks++;
    assert(g_raw_state == 0); checks++;

    /* 4. 15 秒比賽時間到期結算（領先獲勝 & 0 下平手） */
    start_mock_tug(4, 1, 10000);
    tug_ops.on_stdin(" ", 10500);
    tug_ops.on_tick(24900);
    assert(tug_ops.next_timeout_ms(24950) == 50); checks++;
    assert(tug_ops.next_timeout_ms(25000) == 0); checks++;
    tug_ops.on_tick(25000);
    assert(g_game_active == 0); checks++;
    assert(g_end_count == 1); checks++;
    assert(g_last_cause == GAME_END_NORMAL); checks++;

    /* 0 下平手測試 */
    start_mock_tug(6, 0, 30000);
    tug_ops.on_tick(45000);
    assert(g_game_active == 0 && g_end_count == 1); checks++;

    /* 5. 外部強制出口（PEER_GONE / SHUTDOWN）狀態清理驗證 */
    start_mock_tug(8, 1, 50000);
    finish_mock(GAME_END_PEER_GONE, GAME_OUTCOME_NONE, NULL);
    assert(g_game_active == 0 && g_end_count == 1 && g_raw_state == 0); checks++;

    printf("\n[PASS] test_tug_qa 完成 %d 項檢查，0 失敗！\n", checks);
    return 0;
}
