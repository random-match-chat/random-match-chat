#include "round_vote.h"
#include <string.h>

void rv_init(struct round_vote_ctx *ctx) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->rstate = ROUND_IDLE;
    ctx->vstatus = VOTE_CLOSED;
    ctx->deadline_ms = -1;
    ctx->vote_deadline_ms = -1;
}

void rv_round_start(struct round_vote_ctx *ctx, int round_num, int64_t duration_ms, int64_t now_ms) {
    if (!ctx) return;
    if (duration_ms < 0) duration_ms = 0;

    ctx->round_num = round_num;
    ctx->rstate = ROUND_RUNNING;
    ctx->remaining_ms = duration_ms;
    ctx->deadline_ms = now_ms + duration_ms;
}

int rv_round_pause(struct round_vote_ctx *ctx, int64_t now_ms) {
    if (!ctx || ctx->rstate != ROUND_RUNNING) return -1;

    int64_t rem = ctx->deadline_ms - now_ms;
    ctx->remaining_ms = (rem > 0) ? rem : 0;
    ctx->deadline_ms = -1;
    ctx->rstate = ROUND_PAUSED;
    return 0;
}

int rv_round_resume(struct round_vote_ctx *ctx, int64_t now_ms) {
    if (!ctx || ctx->rstate != ROUND_PAUSED) return -1;

    ctx->deadline_ms = now_ms + ctx->remaining_ms;
    ctx->rstate = ROUND_RUNNING;
    return 0;
}

void rv_round_end(struct round_vote_ctx *ctx) {
    if (!ctx) return;
    ctx->rstate = ROUND_ENDED;
    ctx->remaining_ms = 0;
    ctx->deadline_ms = -1;
}

void rv_vote_open(struct round_vote_ctx *ctx, int64_t duration_ms, int64_t now_ms) {
    if (!ctx) return;
    if (duration_ms < 0) duration_ms = 0;

    ctx->vstatus = VOTE_OPEN;
    ctx->choice[0] = VOTE_NONE;
    ctx->choice[1] = VOTE_NONE;
    ctx->vote_deadline_ms = now_ms + duration_ms;
}

static void settle_votes(struct round_vote_ctx *ctx) {
    if (ctx->choice[0] == VOTE_YES && ctx->choice[1] == VOTE_YES) {
        ctx->vstatus = VOTE_PASSED;
    } else {
        ctx->vstatus = VOTE_REJECTED;
    }
    ctx->vote_deadline_ms = -1;
}

int rv_vote_cast(struct round_vote_ctx *ctx, int side, enum vote_choice c) {
    if (!ctx || ctx->vstatus != VOTE_OPEN) return 0;
    if (side != 0 && side != 1) return 0;
    if (c != VOTE_YES && c != VOTE_NO) return 0;

    ctx->choice[side] = c;
    if (ctx->choice[0] != VOTE_NONE && ctx->choice[1] != VOTE_NONE) {
        settle_votes(ctx);
        return 1;
    }
    return 0;
}

int rv_tick(struct round_vote_ctx *ctx, int64_t now_ms) {
    if (!ctx) return 0;
    int events = 0;

    if (ctx->rstate == ROUND_RUNNING && ctx->deadline_ms >= 0 && now_ms >= ctx->deadline_ms) {
        rv_round_end(ctx);
        events |= 1;
    }

    if (ctx->vstatus == VOTE_OPEN && ctx->vote_deadline_ms >= 0 && now_ms >= ctx->vote_deadline_ms) {
        ctx->vstatus = VOTE_TIMEOUT;
        ctx->vote_deadline_ms = -1;
        events |= 2;
    }

    return events;
}

int64_t rv_next_timeout_ms(const struct round_vote_ctx *ctx, int64_t now_ms) {
    if (!ctx) return -1;
    int64_t best = -1;

    if (ctx->rstate == ROUND_RUNNING && ctx->deadline_ms >= 0) {
        int64_t d = ctx->deadline_ms - now_ms;
        best = (d > 0) ? d : 0;
    }

    if (ctx->vstatus == VOTE_OPEN && ctx->vote_deadline_ms >= 0) {
        int64_t d = ctx->vote_deadline_ms - now_ms;
        int64_t vd = (d > 0) ? d : 0;
        if (best < 0 || vd < best) {
            best = vd;
        }
    }

    return best;
}
