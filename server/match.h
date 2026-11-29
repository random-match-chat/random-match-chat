/*
 * server/match.h -- 配對邏輯（純函式）
 *
 * 介面版本：v3（2026-11-29，加 min_common）　實作：server/match.c
 *
 * 參數使用 struct match_cand cand[]，不使用 struct user *：match_pick 是純函式，
 * 不依賴 server 的 struct user（含 fd、mutex），match.c 可單獨編譯並以自己的 main 測試。
 *
 * 契約：
 *  - 純函式：不碰鎖、不碰 socket、不 malloc、不印東西。呼叫者持有 g_lock。
 *  - cand[] 只放狀態是「等待」的使用者，順序不拘；server 自己用平行陣列
 *    記住 cand[i] 對應哪個 struct user *。
 *  - 配對條件（兩個都要成立）：
 *      (a) 共同標籤數 >= 兩人 min_common 中較小的（兩人 tags 的 AND 有幾個 bit）；
 *          server 讓等比較久的人先放寬，所以較小的就是等比較久那一方的門檻。
 *      (b) can_pair(ctx, i, j) 回傳非 0。
 *  - 「誰不能跟誰配」由 server 決定，match.c 不知道原因，只問 can_pair：
 *      MVP：剛結束對話的兩人在 N 秒內不能再配（skip、peer_bye、peer_lost、ABORT）；
 *      進階：冷卻表、封鎖。改這些只改 server 的 can_pair，match.c 不用動。
 *    can_pair 傳 NULL = 不限制（方便單元測試）。
 *  - 挑法：
 *      1. 在「至少有一個可配對對象」的人當中，選 seq 最小（等最久）的當 A；
 *      2. A 的對象選共同標籤最多的；同分選 seq 較小的。
 *  - out->first 是 seq 較小（等比較久）的一方，也就是 MATCH 的主動方（connect）。
 *  - 只回傳 index（0 <= first, second < n，first != second），不改 cand[]。
 *  - 回傳 1 = 找到並填好 out；0 = 沒有可配對的（out 不變）。
 *
 * 單元測試建議（實作者自己寫 main + assert）：
 *    n = 0 或 1；兩人無共同標籤；兩人有共同標籤；三人時選等最久的當 A；
 *    A 的兩個候選同分時選等較久的；等最久的人沒有任何對象時改選下一個；
 *    對稱性：把 cand[] 順序倒過來，選到的「人」不變；
 *    can_pair 擋住 A 的最佳對象時，A 改配次佳；擋住 A 的所有對象時，改由下一個人當 A。
 *  測試用的 can_pair 範例（禁止 0 號與 1 號配對）：
 *      static int no_01(void *ctx, int i, int j)
 *      {
 *          (void)ctx;
 *          return !((i == 0 && j == 1) || (i == 1 && j == 0));
 *      }
 *      ... match_pick(cand, 3, no_01, NULL, &out) ...
 */
#ifndef MATCH_H
#define MATCH_H

#include <stdint.h>

#define MATCH_MIN_COMMON 1   /* 沒放寬時的門檻；server 填 min_common 時用 */

struct match_cand {
    uint32_t tags;   /* 標籤 bitmask（見 protocol.h 的 TAG_NAMES） */
    uint64_t seq;    /* 進入等待的序號，越小等越久；必須互不相同。
                        server 在 g_lock 內遞增發號；/skip 後重新進入等待要拿新序號 */
    int min_common;  /* 這個人目前要求的最少共同標籤數（0 = 不要求），由 server 填 */
};

struct pair {
    int first;       /* 主動方（等比較久） */
    int second;
};

/* 回傳非 0 = cand[i] 與 cand[j] 可以配對。
 * 契約：can_pair(ctx, i, j) 與 can_pair(ctx, j, i) 結果相同；只做判斷，不改任何狀態、
 * 不上鎖（呼叫者已持有 g_lock）。ctx 原封不動傳回，server 用它帶自己的資料
 * （例如 cand[] 對應的 struct user * 平行陣列、目前時間）。 */
typedef int (*match_can_pair_fn)(void *ctx, int i, int j);

int match_pick(const struct match_cand cand[], int n,
               match_can_pair_fn can_pair, void *ctx, struct pair *out);

#endif /* MATCH_H */
