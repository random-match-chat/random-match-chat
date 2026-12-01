/*
 * client/core.h -- Client 網路核心（core）提供給對話層（conv）的函式
 *
 * 介面版本：v2（2026-11-14）　實作：client/core.c
 * v2：新增 core_set_stdin_raw（遊戲框架的逐鍵讀取，見 games/game.h）。
 * 反方向（core 呼叫 conv）見 client/conv.h。
 *
 * 分層：
 *   core.c 擁有所有 fd（server 連線、peer 連線、listening socket）與 select 迴圈；
 *   conv.c 不知道任何 fd，要送資料或結束對話，一律呼叫這裡的三個函式。
 *
 * 通則（三個函式都適用）：
 *  - 只有在 conv_start 之後、這場對話結束之前才能呼叫。
 *  - conv 的 handler 裡呼叫這些函式時，core 不會在函式內部回呼 conv
 *    （避免重入：conv 的 handler 還沒跑完，狀態就被改掉）。
 *  - core 保證已經 signal(SIGPIPE, SIG_IGN)；寫入用小寫 writen 並檢查回傳值，
 *    不用 Writen（失敗時 err_sys 會 exit 整個程式）。
 *
 * v1 沒有 server_send：conv 要送給 server 的只有 DONE 和 QUIT，
 * 都由 core_end_session／core_quit 包起來；對話層不直接碰 server 連線。
 */
#ifndef CORE_H
#define CORE_H

#include "common/protocol.h"   /* 提供 conv.c 使用的 DONE_* 巨集 */

#ifdef __GNUC__
#define CORE_PRINTF(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#else
#define CORE_PRINTF(fmt_idx, arg_idx)
#endif

/* 回傳 CLOCK_MONOTONIC 的毫秒數 */
int64_t core_now_ms(void);

/* 送一則訊息給 peer。fmt 是 printf 風格；呼叫端不加結尾 '\n'，由 core 加。
 *   回傳 0：整行已寫出。
 *   回傳 -1：這則訊息沒有完整送出（寫到一半出錯時，對方可能已收到前半段，但那條連線已不可用），
 *            原因有四種，呼叫端分不出來也不需要分：
 *      (1) 目前沒有 peer 連線（已被 core 關閉，例如 peer 斷線之後）；
 *      (2) write 出錯（EPIPE、ECONNRESET ……）；
 *      (3) 格式化後的內容超過 MAX_LINE - 1 bytes（不含 '\n'）；
 *      (4) 格式化後的內容含 '\n' 或 '\0'（避免夾帶第二則訊息）。
 *  回傳 -1 時 core 不回呼 conv；conv 顯示「傳送失敗」，狀態不變。
 *  連線是否真的死了，core 會從讀取端（EOF／RST）發現，再呼叫 conv_on_peer_closed。
 *  聊天文字長度（MAX_CHAT_TEXT）的檢查由 conv 負責，不依賴 -1。 */
int peer_send(const char *fmt, ...) CORE_PRINTF(1, 2);

/* 結束這場對話，回到等待中。reason 必須是下列四個之一，其他值是呼叫端的 bug：
 *     DONE_SKIP         本端使用者 /skip
 *     DONE_PEER_BYE     對方送了 BYE
 *     DONE_PEER_OFFLINE 確認中收到 PEER_OFFLINE
 *     DONE_PEER_LOST    確認中逾時（連線中斷）
 * core 會：reason 是 DONE_SKIP 時先送 "BYE" 給 peer（其他三種情況對方已經結束或連線已斷，
 * 不送）→ 關閉 peer 連線（若還開著）→ 送 "DONE <match_id> <reason>" 給 server →
 * 丟棄這條連線在 linebuf 裡的殘留資料 → 狀態回到等待中。match_id 由 core 自己記著。
 * 因此 /skip 時 conv 只呼叫 core_end_session(DONE_SKIP)，不自行 peer_send("BYE")；
 * 收到對方的 BYE 時也不回 BYE。BYE 一律由 core 送出。
 *
 * 回傳 void，而且「呼叫之後 conv 不可再碰任何東西」：
 *   - conv 先把自己的狀態重設，再把這個呼叫放在 handler 的最後一行；
 *   - core 在這之後不會再把同一次 read 剩下的行交給 conv。
 * DONE 送不出去（server 已斷線）是 core 的事（顯示錯誤、結束程式），conv 不需要知道。 */
void core_end_session(const char *reason);

/* /quit：離開整個程式。不經過 core_end_session，也不送 DONE。
 * core 會：peer 連線還在就送 "BYE" → 送 "QUIT" 給 server → 標記「程式要結束」，
 * 由 core 的主迴圈收尾（還原終端機、關 fd）後離開。
 * 可以在任何對話狀態呼叫（聊天中、確認中）。
 * 確認中時 peer 連線已不存在，core 不送 BYE，conv 不需判斷。
 * conv 不自行 peer_send("BYE")，否則會重複送出。
 * 同樣「呼叫之後 conv 不可再碰任何東西」。 */
void core_quit(void);

/* 切換 stdin 模式，給需要逐鍵讀取的遊戲使用（只由 games/game.c 呼叫）。
 *   on = 1：存下目前的 termios，關閉 ICANON 與 ECHO。之後 core 每讀到一個 byte，
 *           就跳過 linebuf，以長度 1 的字串呼叫 conv_on_stdin（Enter 為 "\n"）。
 *   on = 0：還原進入前的 termios，stdin 回到逐行模式；已還原時不做事，可重複呼叫。
 * core 在 core_quit、程式結束（atexit）與收到 SIGINT 時自行還原，不依賴呼叫端。
 * 切換時 stdin 的 linebuf 內容丟棄。 */
void core_set_stdin_raw(int on);

#endif /* CORE_H */
