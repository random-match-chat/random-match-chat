#ifndef ROUND_VOTE_P2P_H
#define ROUND_VOTE_P2P_H

#include "common/round_vote.h"
#include <stdint.h>

enum continue_action {
    CONTINUE_ACTION_NONE = 0,
    CONTINUE_ACTION_NEXT_ROUND, /* 雙方同意續聊，已啟動下一回合 */
    CONTINUE_ACTION_END_CHAT    /* 不續聊或逾時，應結束本段聊天 */
};

struct rv_p2p_state {
    int active;
    int is_host;
    struct round_vote_ctx ctx;
    int64_t default_round_ms;
    int64_t default_vote_ms;
    int result_sent;
    enum continue_action last_action;
};

void rv_p2p_init(struct rv_p2p_state *st, int is_host, int64_t default_round_ms, int64_t default_vote_ms);
void rv_p2p_reset(struct rv_p2p_state *st);

void rv_p2p_start_round(struct rv_p2p_state *st, int round_num, int64_t duration_ms, int64_t now_ms);
void rv_p2p_pause_round(struct rv_p2p_state *st, int64_t now_ms);
void rv_p2p_resume_round(struct rv_p2p_state *st, int64_t now_ms);
void rv_p2p_end_round(struct rv_p2p_state *st);

/* 遊戲開始／結束時自動暫停與恢復回合計時 */
void rv_p2p_on_game_start(struct rv_p2p_state *st, int64_t now_ms);
void rv_p2p_on_game_end(struct rv_p2p_state *st, int64_t now_ms);

void rv_p2p_open_continue_vote(struct rv_p2p_state *st, int64_t duration_ms, int64_t now_ms);
void rv_p2p_cast_continue_vote(struct rv_p2p_state *st, enum vote_choice c, int64_t now_ms);

/* 處理對方 P2P 訊息；回傳 1 表示已處理，0 表示非本模組訊息 */
int rv_p2p_on_peer(struct rv_p2p_state *st, const char *name, const char *args, int64_t now_ms);

/* 週期性 tick；回合結束會自動開啟續聊表態，表態結算後會設定 last_action */
int rv_p2p_on_tick(struct rv_p2p_state *st, int64_t now_ms);

#endif /* ROUND_VOTE_P2P_H */
