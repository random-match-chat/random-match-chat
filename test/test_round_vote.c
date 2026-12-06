#include "client/round_vote_p2p.h"
#include "common/protocol.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#define MAX_QUEUE 32

static char outbox[2][MAX_QUEUE][MAX_LINE];
static int out_count[2] = {0, 0};
static int active_sender = 0; /* 0 = host, 1 = guest */

/* Mock core.h 介面 */
int peer_send(const char *fmt, ...) {
    if (out_count[active_sender] >= MAX_QUEUE) return -1;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(outbox[active_sender][out_count[active_sender]], MAX_LINE, fmt, ap);
    va_end(ap);
    out_count[active_sender]++;
    return 0;
}

void core_end_session(const char *reason) { (void)reason; }
void core_quit(void) {}
int64_t core_now_ms(void) { return 0; }
void core_set_stdin_raw(int raw) { (void)raw; }

static void pump_messages(struct rv_p2p_state *host, struct rv_p2p_state *guest, int64_t now_ms) {
    while (out_count[0] > 0 || out_count[1] > 0) {
        while (out_count[0] > 0) {
            char msg[MAX_LINE];
            strcpy(msg, outbox[0][0]);
            memmove(outbox[0], outbox[0] + 1, (size_t)(out_count[0] - 1) * MAX_LINE);
            out_count[0]--;

            char cmd[32] = {0};
            const char *args = NULL;
            char *sp = strchr(msg, ' ');
            if (sp) {
                *sp = '\0';
                args = sp + 1;
            }
            strncpy(cmd, msg, sizeof(cmd) - 1);
            active_sender = 1;
            assert(rv_p2p_on_peer(guest, cmd, args, now_ms) == 1);
        }
        while (out_count[1] > 0) {
            char msg[MAX_LINE];
            strcpy(msg, outbox[1][0]);
            memmove(outbox[1], outbox[1] + 1, (size_t)(out_count[1] - 1) * MAX_LINE);
            out_count[1]--;

            char cmd[32] = {0};
            const char *args = NULL;
            char *sp = strchr(msg, ' ');
            if (sp) {
                *sp = '\0';
                args = sp + 1;
            }
            strncpy(cmd, msg, sizeof(cmd) - 1);
            active_sender = 0;
            assert(rv_p2p_on_peer(host, cmd, args, now_ms) == 1);
        }
    }
}

static void test_game_pause_and_unanimous_yes(void) {
    struct rv_p2p_state host, guest;
    rv_p2p_init(&host, 1, 60000, 15000);
    rv_p2p_init(&guest, 0, 60000, 15000);

    /* 1. Host 啟動第 1 回合 (t = 1000) */
    active_sender = 0;
    rv_p2p_start_round(&host, 1, 60000, 1000);
    pump_messages(&host, &guest, 1000);
    assert(host.ctx.rstate == ROUND_RUNNING && guest.ctx.rstate == ROUND_RUNNING);
    assert(guest.ctx.round_num == 1 && guest.ctx.remaining_ms == 60000);

    /* 2. t = 21000 開始玩遊戲（剩餘 40000 ms） */
    active_sender = 1;
    rv_p2p_on_game_start(&guest, 21000);
    active_sender = 0;
    rv_p2p_on_game_start(&host, 21000);
    pump_messages(&host, &guest, 21000);
    assert(host.ctx.rstate == ROUND_PAUSED && guest.ctx.rstate == ROUND_PAUSED);
    assert(guest.ctx.remaining_ms == 40000);

    /* 3. 遊戲玩了 100 秒不應觸發回合到期 */
    active_sender = 0; rv_p2p_on_tick(&host, 121000);
    active_sender = 1; rv_p2p_on_tick(&guest, 121000);
    assert(host.ctx.rstate == ROUND_PAUSED && guest.ctx.rstate == ROUND_PAUSED);

    /* 4. t = 121000 遊戲結束，恢復計時（新到期時間為 161000） */
    active_sender = 1;
    rv_p2p_on_game_end(&guest, 121000);
    active_sender = 0;
    rv_p2p_on_game_end(&host, 121000);
    pump_messages(&host, &guest, 121000);
    assert(host.ctx.rstate == ROUND_RUNNING && guest.ctx.rstate == ROUND_RUNNING);
    assert(rv_next_timeout_ms(&host.ctx, 121000) == 40000);

    /* 5. t = 161000 回合到期，開啟續聊表態 */
    active_sender = 0; rv_p2p_on_tick(&host, 161000);
    active_sender = 1; rv_p2p_on_tick(&guest, 161000);
    pump_messages(&host, &guest, 161000);
    assert(host.ctx.vstatus == VOTE_OPEN && guest.ctx.vstatus == VOTE_OPEN);

    /* 6. Guest 重複投票應被擋下，接著 Host 也投 yes -> 進入第 2 回合 */
    active_sender = 1;
    rv_p2p_cast_continue_vote(&guest, VOTE_YES, 162000);
    rv_p2p_cast_continue_vote(&guest, VOTE_NO, 162100); /* 重複投票忽略 */
    pump_messages(&host, &guest, 162100);
    assert(host.ctx.choice[1] == VOTE_YES);

    active_sender = 0;
    rv_p2p_cast_continue_vote(&host, VOTE_YES, 163000);
    pump_messages(&host, &guest, 163000);

    assert(host.last_action == CONTINUE_ACTION_NEXT_ROUND);
    assert(guest.last_action == CONTINUE_ACTION_NEXT_ROUND);
    assert(host.ctx.round_num == 2 && guest.ctx.round_num == 2);
    assert(host.ctx.rstate == ROUND_RUNNING && guest.ctx.rstate == ROUND_RUNNING);
}

static void test_reject_and_timeout(void) {
    struct rv_p2p_state host, guest;
    rv_p2p_init(&host, 1, 10000, 5000);
    rv_p2p_init(&guest, 0, 10000, 5000);

    /* 單方拒絕 -> 結束對話 */
    active_sender = 0;
    rv_p2p_start_round(&host, 1, 10000, 0);
    pump_messages(&host, &guest, 0);

    active_sender = 0; rv_p2p_on_tick(&host, 10000);
    pump_messages(&host, &guest, 10000);

    active_sender = 1;
    rv_p2p_cast_continue_vote(&guest, VOTE_NO, 11000);
    pump_messages(&host, &guest, 11000);
    assert(host.ctx.vstatus == VOTE_OPEN); /* 等 Host 表態 */

    active_sender = 0;
    rv_p2p_cast_continue_vote(&host, VOTE_YES, 11500);
    pump_messages(&host, &guest, 11500);
    assert(host.last_action == CONTINUE_ACTION_END_CHAT);
    assert(guest.last_action == CONTINUE_ACTION_END_CHAT);

    /* 表態逾時 -> 結束對話 */
    rv_p2p_init(&host, 1, 10000, 5000);
    rv_p2p_init(&guest, 0, 10000, 5000);
    active_sender = 0;
    rv_p2p_start_round(&host, 1, 10000, 0);
    pump_messages(&host, &guest, 0);
    active_sender = 0; rv_p2p_on_tick(&host, 10000);
    pump_messages(&host, &guest, 10000);

    active_sender = 0; rv_p2p_on_tick(&host, 15000);
    pump_messages(&host, &guest, 15000);
    assert(host.last_action == CONTINUE_ACTION_END_CHAT);
    assert(guest.last_action == CONTINUE_ACTION_END_CHAT);
}

int main(void) {
    test_game_pause_and_unanimous_yes();
    test_reject_and_timeout();
    printf("ALL test_round_vote PASSED!\n");
    return 0;
}
