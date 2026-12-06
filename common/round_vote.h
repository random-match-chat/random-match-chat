#ifndef ROUND_VOTE_H
#define ROUND_VOTE_H

#include <stdint.h>

enum round_state {
    ROUND_IDLE = 0,
    ROUND_RUNNING,
    ROUND_PAUSED,
    ROUND_ENDED
};

enum vote_choice {
    VOTE_NONE = 0,
    VOTE_YES  = 1,
    VOTE_NO   = 2
};

enum vote_status {
    VOTE_CLOSED = 0,
    VOTE_OPEN,
    VOTE_PASSED,
    VOTE_REJECTED,
    VOTE_TIMEOUT
};

struct round_vote_ctx {
    int round_num;
    enum round_state rstate;
    int64_t remaining_ms;   /* ROUND_RUNNING 時代表距離 deadline 的剩餘毫秒；ROUND_PAUSED 時為暫停當下剩餘毫秒 */
    int64_t deadline_ms;    /* ROUND_RUNNING 時的有效截止時間（now_ms） */

    enum vote_status vstatus;
    int64_t vote_deadline_ms;
    enum vote_choice choice[2]; /* 0: 自己/A方, 1: 對方/B方 */
};

void rv_init(struct round_vote_ctx *ctx);

/* 啟動第 round_num 回合，限時 duration_ms 毫秒 */
void rv_round_start(struct round_vote_ctx *ctx, int round_num, int64_t duration_ms, int64_t now_ms);

/* 暫停／恢復回合 */
int rv_round_pause(struct round_vote_ctx *ctx, int64_t now_ms);
int rv_round_resume(struct round_vote_ctx *ctx, int64_t now_ms);

/* 主動結束回合 */
void rv_round_end(struct round_vote_ctx *ctx);

/* 開啟表態，限時 duration_ms 毫秒 */
void rv_vote_open(struct round_vote_ctx *ctx, int64_t duration_ms, int64_t now_ms);

/* 記錄某一方（side: 0 或 1）的表態；若雙方皆已表態會自動結算並回傳 1，否則回 0 */
int rv_vote_cast(struct round_vote_ctx *ctx, int side, enum vote_choice c);

/* 週期性 tick 檢查：若回合或表態逾時，更新狀態並回傳非 0（1=回合結束, 2=表態逾時, 3=兩者皆逾時） */
int rv_tick(struct round_vote_ctx *ctx, int64_t now_ms);

/* 回傳距離下一個事件（回合結束或表態截止）還剩幾毫秒；無計時器回傳 -1 */
int64_t rv_next_timeout_ms(const struct round_vote_ctx *ctx, int64_t now_ms);

#endif /* ROUND_VOTE_H */
