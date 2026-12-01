/*
 * server/match.c -- 配對邏輯實作
 */

#include "match.h"
#include <stddef.h>

/* 計算兩個 32-bit bitmask 的共同 bit 數（Popcount） */
static int count_common_tags(uint32_t tags1, uint32_t tags2) {
    uint32_t common = tags1 & tags2;
    int count = 0;
    while (common) {
        count += common & 1;
        common >>= 1;
    }
    return count;
}

int match_pick(const struct match_cand cand[], int n,
               match_can_pair_fn can_pair, void *ctx, struct pair *out) {
    if (!cand || n < 2 || !out) {
        return 0;
    }

    int best_A = -1;
    int best_B = -1;
    uint64_t min_A_seq = (uint64_t)-1;

    // 1. 在「至少有一個可配對對象」的人當中，選 seq 最小（等最久）的當 A
    for (int i = 0; i < n; i++) {
        
        int has_valid_partner = 0;
        int local_best_B = -1;
        int local_max_common = -1;

        for (int j = 0; j < n; j++) {
            if (i == j) continue;

            // 檢查 (a) 共同標籤數 >= 兩人 min_common 中較小的
            int common = count_common_tags(cand[i].tags, cand[j].tags);
            int need = cand[i].min_common < cand[j].min_common
                        ? cand[i].min_common : cand[j].min_common;
            if (common < need) {
                continue;
            }

            // 檢查 (b) can_pair 條件
            if (can_pair != NULL && !can_pair(ctx, i, j)) {
                continue;
            }

            has_valid_partner = 1;

            // 2. A 的對象選共同標籤最多的；同分選 seq 較小的（j 的 seq 較小代表等比較久）
            if (common > local_max_common) {
                local_max_common = common;
                local_best_B = j;
            } else if (common == local_max_common) {
                if (local_best_B == -1 || cand[j].seq < cand[local_best_B].seq) {
                    local_best_B = j;
                }
            }
        }

        if (has_valid_partner) {
            if (cand[i].seq < min_A_seq) {
                min_A_seq = cand[i].seq;
                best_A = i;
                best_B = local_best_B;
            }
        }
    }

    if (best_A == -1 || best_B == -1) {
        return 0;
    }

    // 規定：out->first 是 seq 較小（等比較久）的一方，也就是 MATCH 的主動方（connect）
    if (cand[best_A].seq < cand[best_B].seq) {
        out->first = best_A;
        out->second = best_B;
    } else {
        out->first = best_B;
        out->second = best_A;
    }

    return 1;
}
