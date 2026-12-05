#include "client/round_vote_p2p.h"
#include "client/core.h"
#include "common/protocol.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GUEST_VOTE_GRACE_MS 1000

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
    if (st->is_host) {
        peer_send("%s %s", MSG_RESULT, wire);
    }

    if (st->ctx.vstatus == VOTE_PASSED) {
        printf("[續聊] 雙方都同意續聊，進入下一回合！\n");
        fflush(stdout);
        st->last_action = CONTINUE_ACTION_NEXT_ROUND;
        if (st->is_host) {
            rv_p2p_start_round(st, st->ctx.round_num + 1, st->default_round_ms, now_ms);
        }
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

void rv_p2p_init(struct rv_p2p_state *st, int is_host, int64_t default_round_ms, int64_t default_vote_ms) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    rv_init(&st->ctx);
    st->is_host = is_host ? 1 : 0;
    st->default_round_ms = (default_round_ms > 0) ? default_round_ms : 60000;
    st->default_vote_ms  = (default_vote_ms > 0)  ? default_vote_ms  : 15000;
    st->last_action = CONTINUE_ACTION_NONE;
}

void rv_p2p_reset(struct rv_p2p_state *st) {
    if (!st) return;
    int host = st->is_host;
    int64_t r_ms = st->default_round_ms;
    int64_t v_ms = st->default_vote_ms;
    rv_p2p_init(st, host, r_ms, v_ms);
}

void rv_p2p_start_round(struct rv_p2p_state *st, int round_num, int64_t duration_ms, int64_t now_ms) {
    if (!st) return;
    if (duration_ms < 0) duration_ms = 0;

    st->active = 1;
    st->result_sent = 0;
    st->last_action = CONTINUE_ACTION_NONE;
    st->ctx.vstatus = VOTE_CLOSED;
    st->ctx.vote_deadline_ms = -1;
    rv_round_start(&st->ctx, round_num, duration_ms, now_ms);

    peer_send("%s %d %lld", MSG_ROUND_START, round_num, (long long)duration_ms);
    printf("[回合] 第 %d 回合開始（限時 %lld ms）\n", round_num, (long long)duration_ms);
    fflush(stdout);
}

void rv_p2p_pause_round(struct rv_p2p_state *st, int64_t now_ms) {
    if (!st) return;
    if (rv_round_pause(&st->ctx, now_ms) == 0) {
        peer_send("%s %lld", MSG_ROUND_PAUSE, (long long)st->ctx.remaining_ms);
        printf("[回合] 已暫停，剩餘 %lld ms\n", (long long)st->ctx.remaining_ms);
        fflush(stdout);
    }
}

void rv_p2p_resume_round(struct rv_p2p_state *st, int64_t now_ms) {
    if (!st) return;
    if (rv_round_resume(&st->ctx, now_ms) == 0) {
        peer_send("%s %lld", MSG_ROUND_RESUME, (long long)st->ctx.remaining_ms);
        printf("[回合] 已恢復，剩餘 %lld ms\n", (long long)st->ctx.remaining_ms);
        fflush(stdout);
    }
}

void rv_p2p_end_round(struct rv_p2p_state *st) {
    if (!st) return;
    rv_round_end(&st->ctx);
    peer_send("%s %d", MSG_ROUND_END, st->ctx.round_num);
    printf("[回合] 第 %d 回合結束\n", st->ctx.round_num);
    fflush(stdout);
}

void rv_p2p_on_game_start(struct rv_p2p_state *st, int64_t now_ms) {
    if (!st || st->ctx.rstate != ROUND_RUNNING) return;
    if (rv_round_pause(&st->ctx, now_ms) == 0) {
        if (st->is_host) {
            peer_send("%s %lld", MSG_ROUND_PAUSE, (long long)st->ctx.remaining_ms);
        }
        printf("[回合] 遊戲開始，回合計時已暫停（剩餘 %lld ms）\n", (long long)st->ctx.remaining_ms);
        fflush(stdout);
    }
}

void rv_p2p_on_game_end(struct rv_p2p_state *st, int64_t now_ms) {
    if (!st || st->ctx.rstate != ROUND_PAUSED) return;
    if (rv_round_resume(&st->ctx, now_ms) == 0) {
        if (st->is_host) {
            peer_send("%s %lld", MSG_ROUND_RESUME, (long long)st->ctx.remaining_ms);
        }
        printf("[回合] 遊戲結束，回合計時已恢復（剩餘 %lld ms）\n", (long long)st->ctx.remaining_ms);
        fflush(stdout);
    }
}

void rv_p2p_open_continue_vote(struct rv_p2p_state *st, int64_t duration_ms, int64_t now_ms) {
    if (!st) return;
    int64_t base_dur = (duration_ms > 0) ? duration_ms : st->default_vote_ms;
    int64_t timer_dur = st->is_host ? base_dur : (base_dur + GUEST_VOTE_GRACE_MS);

    st->active = 1;
    st->result_sent = 0;
    st->last_action = CONTINUE_ACTION_NONE;
    rv_vote_open(&st->ctx, timer_dur, now_ms);
    printf("[續聊] 是否要續聊？請輸入 yes 或 no（限時 %lld ms）\n", (long long)base_dur);
    fflush(stdout);
}

void rv_p2p_cast_continue_vote(struct rv_p2p_state *st, enum vote_choice c, int64_t now_ms) {
    if (!st || st->ctx.vstatus != VOTE_OPEN) return;
    if (c != VOTE_YES && c != VOTE_NO) return;

    if (st->ctx.choice[0] != VOTE_NONE) {
        printf("[續聊] 你已經表態過了，請等待對方...\n");
        fflush(stdout);
        return;
    }

    peer_send("%s %s", MSG_VOTE, (c == VOTE_YES) ? "yes" : "no");

    if (rv_vote_cast(&st->ctx, 0, c)) {
        if (st->is_host) {
            apply_continue_result(st, now_ms);
        } else {
            printf("[續聊] 雙方皆已表態，等待主機同步結果...\n");
            fflush(stdout);
        }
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
        int n = 0;
        if (args && sscanf(args, "%d %lld%n", &rnum, &dur, &n) == 2 && args[n] == '\0' && rnum >= 1 && dur >= 0) {
            st->active = 1;
            st->result_sent = 0;
            st->last_action = CONTINUE_ACTION_NONE;
            st->ctx.vstatus = VOTE_CLOSED;
            st->ctx.vote_deadline_ms = -1;
            rv_round_start(&st->ctx, rnum, (int64_t)dur, now_ms);
            printf("[回合] 對方啟動第 %d 回合（限時 %lld ms）\n", rnum, dur);
            fflush(stdout);
            return 1;
        }
    } else if (strcmp(name, MSG_ROUND_PAUSE) == 0) {
        long long rem = 0;
        int n = 0;
        if (args && sscanf(args, "%lld%n", &rem, &n) == 1 && args[n] == '\0' && rem >= 0) {
            if (st->ctx.rstate == ROUND_PAUSED) {
                st->ctx.remaining_ms = (int64_t)rem;
            } else if (st->ctx.rstate == ROUND_RUNNING) {
                st->ctx.deadline_ms = now_ms + (int64_t)rem;
                rv_round_pause(&st->ctx, now_ms);
                printf("[回合] 對方暫停回合，剩餘 %lld ms\n", rem);
                fflush(stdout);
            }
            return 1;
        }
    } else if (strcmp(name, MSG_ROUND_RESUME) == 0) {
        long long rem = 0;
        int n = 0;
        if (args && sscanf(args, "%lld%n", &rem, &n) == 1 && args[n] == '\0' && rem >= 0) {
            if (st->ctx.rstate == ROUND_RUNNING) {
                st->ctx.remaining_ms = (int64_t)rem;
                st->ctx.deadline_ms = now_ms + (int64_t)rem;
            } else if (st->ctx.rstate == ROUND_PAUSED) {
                st->ctx.remaining_ms = (int64_t)rem;
                rv_round_resume(&st->ctx, now_ms);
                printf("[回合] 對方恢復回合，剩餘 %lld ms\n", rem);
                fflush(stdout);
            }
            return 1;
        }
    } else if (strcmp(name, MSG_ROUND_END) == 0) {
        int rnum = 0;
        int n = 0;
        if (args && sscanf(args, "%d%n", &rnum, &n) == 1 && args[n] == '\0' && rnum >= 1) {
            if (st->ctx.rstate != ROUND_ENDED) {
                rv_round_end(&st->ctx);
                printf("[回合] 第 %d 回合已結束\n", rnum);
                fflush(stdout);
            }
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
            if (st->result_sent) return 1;
            if (st->ctx.vstatus != VOTE_OPEN) {
                if (st->ctx.rstate != ROUND_ENDED) {
                    rv_round_end(&st->ctx);
                }
                rv_p2p_open_continue_vote(st, st->default_vote_ms, now_ms);
            }
            printf("[續聊] 對方已表態\n");
            fflush(stdout);
            if (rv_vote_cast(&st->ctx, 1, c)) {
                if (st->is_host) {
                    apply_continue_result(st, now_ms);
                } else {
                    printf("[續聊] 雙方皆已表態，等待主機同步結果...\n");
                    fflush(stdout);
                }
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
            if (st->is_host && st->ctx.rstate != ROUND_RUNNING) {
                rv_p2p_start_round(st, st->ctx.round_num + 1, st->default_round_ms, now_ms);
            }
            return 1;
        } else if (strcmp(args, "reject") == 0 || strcmp(args, "timeout") == 0) {
            st->ctx.vstatus = (strcmp(args, "reject") == 0) ? VOTE_REJECTED : VOTE_TIMEOUT;
            st->ctx.vote_deadline_ms = -1;
            st->result_sent = 1;
            st->last_action = CONTINUE_ACTION_END_CHAT;
            rv_round_end(&st->ctx);
            printf("[續聊] 同步結果：%s，本段對話結束。\n", args);
            fflush(stdout);
            return 1;
        }
    }

    return 0;
}

int rv_p2p_on_tick(struct rv_p2p_state *st, int64_t now_ms) {
    if (!st) return 0;
    int ev = rv_tick(&st->ctx, now_ms);

    if (ev & 1) {
        printf("[回合] 第 %d 回合時間到！\n", st->ctx.round_num);
        fflush(stdout);
        if (st->is_host) {
            peer_send("%s %d", MSG_ROUND_END, st->ctx.round_num);
        }
        if (st->ctx.vstatus != VOTE_OPEN && !st->result_sent) {
            rv_p2p_open_continue_vote(st, st->default_vote_ms, now_ms);
        }
    }

    if (ev & 2) {
        apply_continue_result(st, now_ms);
    }

    return ev;
}
