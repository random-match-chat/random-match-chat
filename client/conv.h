/*
 * client/conv.h -- 對話層（conv）提供給 client 網路核心（core）呼叫的函式
 *
 * 介面版本：v1（2026-10-11）　實作：client/conv.c
 * 反方向（conv 呼叫 core）見 client/core.h。
 *
 * 分層：conv 管「配對連上之後，這場對話怎麼進行」：解析指令、聊天顯示、
 *   狀態表 8.3（聊天中、確認中）。conv 不知道任何 fd；所有輸出到畫面由 conv 負責
 *   （printf 之後 fflush(stdout)）；要送資料或結束對話，一律呼叫 core.h。
 *
 * 通則：
 *  - 字串參數都以 '\0' 結尾，已去掉結尾的 '\n'（以及其前一個 '\r'）。
 *    生命週期只到函式返回為止，conv 要保留（例如 peer_nick）就自己複製。
 *  - 單執行緒：這些函式都由 core 的 select 迴圈呼叫，不會同時進入兩個。
 *  - 不可阻塞：conv 不 sleep、不讀 stdin、不碰 fd；只 printf 與呼叫 core.h。
 *  - 不重入：conv 呼叫 core.h 的函式時，core 不會回呼 conv（見 core.h）。
 *  - now_ms 是 CLOCK_MONOTONIC 的毫秒數，由 core 傳入。時間由參數給而不是 conv
 *    自己呼叫 clock_gettime，這樣測試時可以直接傳 0、1999、2000，不用 sleep。
 *
 * conv 的狀態：IDLE（沒有對話）、CHATTING（聊天中）、CONFIRMING（確認中）。
 *   conv_start：IDLE → CHATTING
 *   CHATTING + peer 的 BYE            → IDLE（core_end_session(DONE_PEER_BYE)）
 *   CHATTING + /skip                  → IDLE（core_end_session(DONE_SKIP)）
 *   CHATTING + /quit                  → core_quit()
 *   CHATTING + conv_on_peer_closed    → CONFIRMING（開始等 CONFIRM_WAIT_MS）
 *   CHATTING／CONFIRMING + conv_on_peer_offline → IDLE（core_end_session(DONE_PEER_OFFLINE)）
 *   CONFIRMING + 到期（conv_on_tick） → IDLE（core_end_session(DONE_PEER_LOST)）
 *   CONFIRMING + /quit                → core_quit()；其他輸入（含 /skip）拒絕並顯示提示
 * 呼叫 core_end_session／core_quit 之前，conv 要先把自己的狀態重設，
 * 而且這個呼叫放在 handler 的最後一行（呼叫之後不可再碰任何東西，見 core.h）。
 * IDLE 時 core 不會呼叫 conv_on_stdin／conv_on_peer_*，但仍會呼叫 conv_on_tick 與
 * conv_next_timeout_ms（conv 的回應：tick 不動作、timeout 回 -1）。
 *
 * 單元測試建議（實作者自己寫 main，用假的 peer_send／core_end_session／core_quit
 * 記錄呼叫，輸入模擬事件）：
 *    /skip → 只呼叫 core_end_session(DONE_SKIP)，沒有 peer_send("BYE")；
 *    peer 的 BYE → core_end_session(DONE_PEER_BYE)；
 *    聊天文字超過 MAX_CHAT_TEXT → 顯示「太長」、不呼叫 peer_send；
 *    peer_send 回 -1 → 顯示「傳送失敗」、狀態不變；
 *    peer_closed(0)：tick(1999) 沒事、tick(2000) → DONE_PEER_LOST；
 *    peer_closed(0) 後 peer_offline → DONE_PEER_OFFLINE，之後 tick(2500) 不再呼叫第二次；
 *    確認中輸入文字或 /skip → 拒絕；確認中 /quit → core_quit()。
 */
#ifndef CONV_H
#define CONV_H

#include "core.h"
#include "conv.h'
#include <stdio.h>
#include <string.h>

typedef enum{
    CONV_IDLE = 0,
    CONV_CHATTING,
    CONV_CONFIRMING
} ConvState;

static ConvState current_state = CONV_IDLE;
static int stored_is_host = 0;
static char stored_peer_nick[256];
static int64_t confirm_expiry_ms = 0;

#ifndef CONFIRM_WAIT_MS
#define CONFIRM_WAIT_MS 2000
#endif

/* core 收到 CONNECTED 之後呼叫，一場對話開始：IDLE → CHATTING。
 * is_host：1 = 主動 connect 的一方（session host，進階的回合計時用）；0 = 被動方。
 * peer_nick：core 已用 proto_nick_valid 驗證過，1..MAX_NICK bytes。 */
void conv_start(int is_host, const char *peer_nick){
    current_state = CONV_CHATTING;
    stored_is_host = is_host;
    if (peer_nick) {
        strncpy(stored_peer_nick, peer_nick, sizeof(stored_peer_nick) - 1);
        stored_peer_nick[sizeof(stored_peer_nick) - 1] = '\0';
    } else {
        stored_peer_nick[0] = '\0';
    }
}

/* 使用者在鍵盤輸入一行。可能是空字串（conv 忽略）。
 * 過長（超過 MAX_LINE）的輸入由 core 拒絕並提示，不會傳入 conv；
 * 507..511 bytes 的文字仍會傳入，聊天文字長度（MAX_CHAT_TEXT）的檢查由 conv 負責。
 * 以 '/' 開頭是指令，其他是聊天文字（送 "CHAT %s"）。 */
void conv_on_stdin(const char *line){
    if (!line) return;

    if (current_state == CONV_CHATTING) {
        if (line[0] == '/') {
            if (strcmp(line, "/skip") == 0) {
                current_state = CONV_IDLE;
                core_end_session(DONE_SKIP);
                return;
            } else if (strcmp(line, "/quit") == 0) {
                current_state = CONV_IDLE;
                core_quit();
                return;
            } else {
                printf("未知指令\n");
                fflush(stdout);
            }
        } else {
            size_t len = strlen(line);
            #ifdef MAX_CHAT_TEXT
            if (len > MAX_CHAT_TEXT)
            #else
            if (len > 506) // 依據說明 507..511 bytes 限制
            #endif
            {
                printf("太長\n");
                fflush(stdout);
                return;
            }

            char msg[1024];
            snprintf(msg, sizeof(msg), "CHAT %s", line);
            if (peer_send(msg) == -1) {
                printf("傳送失敗\n");
                fflush(stdout);
            }
        }
    } else if (current_state == CONV_CONFIRMING) {
        if (strcmp(line, "/quit") == 0) {
            current_state = CONV_IDLE;
            core_quit();
            return;
        } else {
            printf("連線確認中，無法執行此操作\n");
            fflush(stdout);
        }
    }
}

/* peer 傳來一則完整的訊息。CHAT <text> → 顯示；BYE → 顯示「對方結束了對話」，
 * core_end_session(DONE_PEER_BYE)（不經確認中）；其他（含 v1 還沒做的進階訊息）→ 忽略。 */
void conv_on_peer_line(const char *line){
    if (!line) return;

    if (strncmp(line, "CHAT ", 5) == 0) {
        printf("%s: %s\n", stored_peer_nick, line + 5);
        fflush(stdout);
    } else if (strcmp(line, "BYE") == 0) {
        printf("對方結束了對話\n");
        fflush(stdout);
        current_state = CONV_IDLE;
        core_end_session(DONE_PEER_BYE);
    }
}

/* peer 連線 EOF 或 RST，而且之前沒有收到 BYE（收到 BYE 的情況走 conv_on_peer_line）。
 * 呼叫前 core 已關掉 peer fd（之後 peer_send 回 -1）；linebuf 回 LB_BAD 也走這裡。
 * conv 進入 CONFIRMING，到期時間 = now_ms + CONFIRM_WAIT_MS。
 * now_ms 用來記錄計時的起點。 */
void conv_on_peer_closed(int64_t now_ms){
    current_state = CONV_CONFIRMING;
    confirm_expiry_ms = now_ms + CONFIRM_WAIT_MS;
}
/* server 通知 PEER_OFFLINE，而且 match_id 與目前這場對話相符
 * （match_id 由 core 比對，不符的過期通知 core 直接丟掉，不會呼叫到這裡）。
 * CHATTING 或 CONFIRMING 都可能收到：顯示「對方已離線」，core_end_session(DONE_PEER_OFFLINE)。 */
void conv_on_peer_offline(void){
    if (current_state == CONV_CHATTING || current_state == CONV_CONFIRMING) {
        printf("對方已離線\n");
        fflush(stdout);
        current_state = CONV_IDLE;
        core_end_session(DONE_PEER_OFFLINE);
    }
}

/* core 在每一次 select 返回後都呼叫（不只在逾時的時候；否則使用者一直打字或 server
 * 一直有訊息時，select 永遠不會逾時，確認中就永遠結束不了）。
 * CONFIRMING 且 now_ms >= 到期時間 → 顯示「連線中斷」，core_end_session(DONE_PEER_LOST)；
 * 其他狀態不做事。 */
void conv_on_tick(int64_t now_ms){
    if (current_state == CONV_CONFIRMING) {
        if (now_ms >= confirm_expiry_ms) {
            printf("連線中斷\n");
            fflush(stdout);
            current_state = CONV_IDLE;
            core_end_session(DONE_PEER_LOST);
        }
    }
}

/* core 在呼叫 select 之前查詢：conv 最晚須在多少 ms 之後被喚醒。
 * CONFIRMING 回傳「到期時間 - now_ms」（已到期回 0）；沒有計時回 -1。
 * core 把 select 的 timeout 設成它自己的計時與這個值中比較小的那個。 */
int conv_next_timeout_ms(int64_t now_ms){
    if (current_state == CONV_CONFIRMING) {
        int64_t diff = confirm_expiry_ms - now_ms;
        if (diff <= 0) {
            return 0;
        }
        if (diff > 2147483647LL) {
            return 2147483647;
        }
        return (int)diff;
    }
    return -1;
}

// #endif /* CONV_H */
