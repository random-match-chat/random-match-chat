#include "client/round_vote_p2p.h"
#include "common/protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 專案裡實際送出 P2P 訊息的函式（如名稱不同請改為專案對應函式） */
extern int peer_send(const char *line);

static void apply_continue_result(struct rv_p2p_state *st, int64_t now_ms) {
    if (!st || st->result_sent) return;

    const char *wire = NULL;
    if (st->ctx.vstatus == VOTE_PASSED) {
        wire = "pass";
    } else if (st->ctx.vstatus == VOTE_REJECTED) {
        wire = "reject";
    } else if (st->ctx.vstatus == VOTE_TIMEOUT) {
        wire = "timeout";
    } else {
        return;
    }

    st->result_sent = 1;
    char buf[64];
    snprintf(buf, sizeof(buf), "%s %s", MSG_RESULT, wire);
    peer_send(buf);

    if (st->ctx.vstatus == VOTE_PASSED) {
        printf("[續聊] 雙方都同意續聊，進入下一回合！\n");
        fflush(stdout);
        st->last_action = CONTINUE_ACTION_NEXT_ROUND;
        rv_p2p_start_round(st, st->ctx.round_num + 1, st->default_round_ms, now_ms);
    } else if (st->ctx.vstatus == VOTE_REJECTED) {
        printf("[續聊] 選擇不續聊，本段對話結束。\n");
        fflush(stdout);
        st->last_action = CONTINUE_ACTION_END_CHAT;
        rv_round_end(&st->ctx);
    } else {
        printf("[續聊] 表態逾時，視為不續聊，本段對話結束。\n");
        fflush(stdout);
        st->last_action = CONTINUE_ACTION_END_CHAT;
        rv_round_end(&st->ctx);
    }
}

void rv_p2p_init(struct rv_p2p_state *st, int64_t default_round_ms, int64_t default_vote_ms) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    rv_init(&st->ctx);
    st->default_round_ms = (default_round_ms > 0) ? default_round_ms : 60000;
    st->default_vote_ms  = (default_vote_ms > 0)  ? default_vote_ms  : 15000;
    st->last_action = CONTINUE_ACTION_NONE;
}

void rv_p2p_reset(struct rv_p2p_state *st) {
    if (!st) return;
    int64_t r_ms = st->default_round_ms;
    int64_t v_ms = st->default_vote_ms;
    rv_p2p_init(st, r_ms, v_ms);
}

void rv_p2p_start_round(struct rv_p2p_state *st, int round_num, int64_t duration_ms, int64_t now_ms) {
    if (!st) return;
    if (duration_ms < 0) duration_ms = 0;

    st->active = 1;
    st->result_sent = 0;
    st->last_action = CONTINUE_ACTION_NONE;
    rv_round_start(&st->ctx, round_num, duration_ms, now_ms);

    char buf[128];
    snprintf(buf, sizeof(buf), "%s %d %lld", MSG_ROUND_START, round_num, (long long)duration_ms);
    peer_send(buf);
    printf("[回合] 第 %d 回合開始（限時 %lld ms）\n", round_num, (long long)duration_ms);
    fflush(stdout);
}

void rv_p2p_pause_round(struct rv_p2p_state *st, int64_t now_ms) {
    if (!st) return;
    if (rv_round_pause(&st->ctx, now_ms) == 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s %lld", MSG_ROUND_PAUSE, (long long)st->ctx.remaining_ms);
        peer_send(buf);
        printf("[回合] 已暫停，剩餘 %lld ms\n", (long long)st->ctx.remaining_ms);
        fflush(stdout);
    }
}

void rv_p2p_resume_round(struct rv_p2p_state *st, int64_t now_ms) {
    if (!st) return;
    if (rv_round_resume(&st->ctx, now_ms) == 0) {
        char buf[128];
        snprintf(buf, sizeof(buf), "%s %lld", MSG_ROUND_RESUME, (long long)st->ctx.remaining_ms);
        peer_send(buf);
        printf("[回合] 已恢復，剩餘 %lld ms\n", (long long)st->ctx.remaining_ms);
        fflush(stdout);
    }
}

void rv_p2p_end_round(struct rv_p2p_state *st) {
    if (!st) return;
    rv_round_end(&st->ctx);
    char buf[128];
    snprintf(buf, sizeof(buf), "%s %d", MSG_ROUND_END, st->ctx.round_num);
    peer_send(buf);
    printf("[回合] 第 %d 回合結束\n", st->ctx.round_num);
    fflush(stdout);
}

void rv_p2p_open_continue_vote(struct rv_p2p_state *st, int64_t duration_ms, int64_t now_ms) {
    if (!st) return;
    int64_t dur = (duration_ms > 0) ? duration_ms : st->default_vote_ms;
    st->active = 1;
    st->result_sent = 0;
    st->last_action = CONTINUE_ACTION_NONE;
    rv_vote_open(&st->ctx, dur, now_ms);
    printf("[續聊] 是否要續聊？請輸入 yes 或 no（限時 %lld ms）\n", (long long)dur);
    fflush(stdout);
}

void rv_p2p_cast_continue_vote(struct rv_p2p_state *st, enum vote_choice c, int64_t now_ms) {
    if (!st || st->ctx.vstatus != VOTE_OPEN) return;
    if (c != VOTE_YES && c != VOTE_NO) return;

    char buf[64];
    snprintf(buf, sizeof(buf), "%s %s", MSG_VOTE, (c == VOTE_YES) ? "yes" : "no");
    peer_send(buf);

    if (rv_vote_cast(&st->ctx, 0, c)) {
        apply_continue_result(st, now_ms);
    } else {
        printf("[續聊] 你已表態，等待對方...\n");
        fflush(stdout);
    }
}

int rv_p2p_on_peer(struct rv_p2p_state *st, const char *name, const char *args, int64_t now_ms) {
    if (!st || !name) return 0;

    if (strcmp(name, MSG_ROUND_START) == 0) {
        int rnum = 0;
        long long dur = 0;
        if (args && sscanf(args, "%d %lld", &rnum, &dur) == 2 && dur >= 0) {
            st->active = 1;
            st->result_sent = 0;
            st->last_action = CONTINUE_ACTION_NONE;
            rv_round_start(&st->ctx, rnum, (int64_t)dur, now_ms);
            printf("[回合] 對方啟動第 %d 回合（限時 %lld ms）\n", rnum, dur);
            fflush(stdout);
            return 1;
        }
    } else if (strcmp(name, MSG_ROUND_PAUSE) == 0) {
        long long rem = 0;
        if (args && sscanf(args, "%lld", &rem) == 1 && rem >= 0) {
            st->ctx.remaining_ms = (int64_t)rem;
            st->ctx.deadline_ms = -1;
            st->ctx.rstate = ROUND_PAUSED;
            printf("[回合] 對方暫停回合，剩餘 %lld ms\n", rem);
            fflush(stdout);
            return 1;
        }
    } else if (strcmp(name, MSG_ROUND_RESUME) == 0) {
        long long rem = 0;
        if (args && sscanf(args, "%lld", &rem) == 1 && rem >= 0) {
            st->ctx.remaining_ms = (int64_t)rem;
            rv_round_resume(&st->ctx, now_ms);
            printf("[回合] 對方恢復回合，剩餘 %lld ms\n", rem);
            fflush(stdout);
            return 1;
        }
    } else if (strcmp(name, MSG_ROUND_END) == 0) {
        int rnum = 0;
        if (args && sscanf(args, "%d", &rnum) == 1) {
            rv_round_end(&st->ctx);
            printf("[回合] 第 %d 回合已結束\n", rnum);
            fflush(stdout);
            if (st->ctx.vstatus != VOTE_OPEN && !st->result_sent) {
                rv_p2p_open_continue_vote(st, st->default_vote_ms, now_ms);
            }
            return 1;
        }
    } else if (strcmp(name, MSG_VOTE) == 0) {
        enum vote_choice c = VOTE_NONE;
        if (args && strcmp(args, "yes") == 0) c = VOTE_YES;
        else if (args && strcmp(args, "no") == 0) c = VOTE_NO;

        if (c != VOTE_NONE) {
            if (st->ctx.vstatus != VOTE_OPEN) {
                rv_p2p_open_continue_vote(st, st->default_vote_ms, now_ms);
            }
            printf("[續聊] 對方已表態\n");
            fflush(stdout);
            if (rv_vote_cast(&st->ctx, 1, c)) {
                apply_continue_result(st, now_ms);
            }
            return 1;
        }
    } else if (strcmp(name, MSG_RESULT) == 0 && args) {
        if (strcmp(args, "pass") == 0) {
            st->ctx.vstatus = VOTE_PASSED;
            st->ctx.vote_deadline_ms = -1;
            st->result_sent = 1;
            st->last_action = CONTINUE_ACTION_NEXT_ROUND;
            printf("[續聊] 雙方同意續聊，進入下一回合！\n");
            fflush(stdout);
            rv_p2p_start_round(st, st->ctx.round_num + 1, st->default_round_ms, now_ms);
        } else if (strcmp(args, "reject") == 0 || strcmp(args, "timeout") == 0) {
            st->ctx.vstatus = (strcmp(args, "reject") == 0) ? VOTE_REJECTED : VOTE_TIMEOUT;
            st->ctx.vote_deadline_ms = -1;
            st->result_sent = 1;
            st->last_action = CONTINUE_ACTION_END_CHAT;
            rv_round_end(&st->ctx);
            printf("[續聊] 同步結果：%s，本段對話結束。\n", args);
            fflush(stdout);
        } else {
            return 0;
        }
        return 1;
    }

    return 0;
}

int rv_p2p_on_tick(struct rv_p2p_state *st, int64_t now_ms) {
    if (!st) return 0;
    int ev = rv_tick(&st->ctx, now_ms);

    if (ev & 1) {
        printf("[回合] 第 %d 回合時間到！\n", st->ctx.round_num);
        fflush(stdout);
        if (st->ctx.vstatus != VOTE_OPEN && !st->result_sent) {
            rv_p2p_open_continue_vote(st, st->default_vote_ms, now_ms);
        }
    }

    if (ev & 2) {
        apply_continue_result(st, now_ms);
    }

    return ev;
}
