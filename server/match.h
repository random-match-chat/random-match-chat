/*
 * server/match.h -- 配對邏輯（純函式）
 *
 * 介面版本：v1（2026-10-11）　實作：server/match.c
 *
 * 與 division-of-labor-v2 第 5 節的差異：參數從 struct user *waiting[] 改成
 * struct match_cand cand[]。match_pick 是純函式，不該依賴 server 的 struct user
 * （有 fd、mutex）；這樣 match.c 可以單獨編譯、用自己的 main 測試。
 *
 * 契約：
 *  - 純函式：不碰鎖、不碰 socket、不 malloc、不印東西。呼叫者持有 g_lock。
 *  - cand[] 只放狀態是「等待」的使用者，順序不拘；server 自己用平行陣列
 *    記住 cand[i] 對應哪個 struct user *。
 *  - 配對條件：共同標籤數 >= MATCH_MIN_COMMON（兩人 tags 的 AND 有幾個 bit）。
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
 *    對稱性：把 cand[] 順序倒過來，選到的「人」不變。
 *
 * 進階（冷卻、放寬條件）會再加參數；呼叫端只有 server 一處，改動範圍小。
 */
#ifndef MATCH_H
#define MATCH_H

#include <stdint.h>

#define MATCH_MIN_COMMON 1

struct match_cand {
    uint32_t tags;   /* 標籤 bitmask（見 protocol.h 的 TAG_NAMES） */
    uint64_t seq;    /* 進入等待的序號，越小等越久；必須互不相同。
                        server 在 g_lock 內遞增發號；/skip 後重新進入等待要拿新序號 */
};

struct pair {
    int first;       /* 主動方（等比較久） */
    int second;
};

int match_pick(const struct match_cand cand[], int n, struct pair *out);

#endif /* MATCH_H */
