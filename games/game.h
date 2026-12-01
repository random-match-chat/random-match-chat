/*
 * games/game.h -- 遊戲框架（framework）與各遊戲模組的介面
 *
 * 介面版本：v1（2026-11-14）
 * 實作：games/game.c（框架）、games/rps.c、games/c4.c、games/tug.c（三個遊戲各一組 game_ops）
 *
 * 分層：
 *   core.c --> conv.c --> game.c（框架）--> struct game_ops（各遊戲）
 *   core 與 conv 只呼叫第 3 節的 game_*；ops 只由框架呼叫。
 *   遊戲對外只有兩條路：peer_send（client/core.h）送訊息、
 *   第 4 節的 game_end／game_abort／game_timeout 結束遊戲。
 *
 * 通則：
 *  - 單執行緒：所有函式都由 core 的 select 迴圈呼叫，不會同時進入兩個。
 *  - 不可阻塞：不 sleep、不讀 stdin、不碰 fd；只 printf 與呼叫 peer_send／game_*。
 *  - 字串參數以 '\0' 結尾，已去掉結尾的 '\n'；生命週期只到函式返回為止，要保留就複製。
 *  - now_ms 是 CLOCK_MONOTONIC 的毫秒數，由呼叫端傳入（測試時可直接傳 0、1999）。
 *  - game_end／game_abort／game_timeout 要放在 handler 的最後一行：呼叫之後不可再碰
 *    遊戲自己的狀態（同 core.h 的規則）。這三個函式會在返回前同步呼叫 on_end。
 *  - on_end 裡不呼叫 game_*：進入 on_end 之前框架已把狀態設為閒置，呼叫不會有作用。
 *  - 訊息一律用 protocol.h 的 MSG_*、GAME_* 巨集，不手打字面值。
 */
#ifndef GAME_H
#define GAME_H

#include <stdint.h>
#include "common/protocol.h"

/* ===== 1. 常數 ===== */
#define GAME_INVITE_TIMEOUT_MS  10000   /* 邀請後對方沒回覆，視為拒絕 */

/* ===== 2. 遊戲模組介面 ===== */

/* 遊戲開始時框架傳給 on_start 的資料。 */
struct game_start {
    uint32_t game_id;   /* 這場遊戲的 id；host 為偶數、guest 為奇數（邀請方產生） */
    int      is_host;   /* 1 = session host（主動 connect 的一方） */
    int      i_invited; /* 1 = 這一端送出邀請；0 = 這一端接受邀請。
                           先手等需要區分雙方的規則由遊戲自己決定 */
    int64_t  now_ms;
};

/* 遊戲結束的原因。 */
enum game_end_cause {
    GAME_END_NORMAL,        /* 遊戲自己呼叫了 game_end() */
    GAME_END_LOCAL_ABORT,   /* 這一端中止：/resign，或遊戲呼叫 game_abort／game_timeout */
    GAME_END_PEER_ABORT,    /* 收到對方的 GAME_ABORT */
    GAME_END_PEER_GONE,     /* 對方的 BYE、EOF／RST，或 PEER_OFFLINE（遊戲作廢） */
    GAME_END_SHUTDOWN       /* 這一端 /skip 或 /quit 離開對話 */
};

/* 中止時這一端的勝負。 */
enum game_outcome {
    GAME_OUTCOME_NONE,      /* 沒有勝負：NORMAL、error、PEER_GONE、SHUTDOWN */
    GAME_OUTCOME_WIN,
    GAME_OUTCOME_LOSE
};

/* 勝負的決定（只在 cause 為 LOCAL_ABORT／PEER_ABORT 時有意義）：
 *   resign     送出的一方輸
 *   violation  送出的一方贏（送出的人是抓到對方違規的人）
 *   timeout    GAME_ABORT 最後一個欄位 host|guest 是輸家，不看誰送出
 *   error      沒有勝負 */
struct game_end {
    enum game_end_cause cause;
    enum game_outcome   outcome;
    const char         *reason;  /* GAME_ABORT_*；cause 不是 *_ABORT 時為 NULL */
};

struct game_ops {
    const char *type;        /* GAME_TYPE_RPS／GAME_TYPE_C4／GAME_TYPE_TUG */

    /* 1 = 遊戲期間需要逐鍵讀取（拔河）。框架在 on_start 之前呼叫 core_set_stdin_raw(1)，
     * 並在所有出口、on_end 之前呼叫 core_set_stdin_raw(0)。遊戲自己不碰 termios。 */
    int raw_input;

    /* 雙方都接受邀請後呼叫，每場遊戲一次。 */
    void (*on_start)(const struct game_start *s);

    /* 使用者輸入。raw_input 為 0：一行（不含 "/resign"，框架先處理）；
     * raw_input 為 1：一個按鍵，長度 1 的字串（Enter 為 "\n"）。raw 模式下沒有指令可輸入，
     * 認輸要自己處理一個固定鍵並呼叫 game_abort(GAME_ABORT_RESIGN)。 */
    void (*on_stdin)(const char *input, int64_t now_ms);

    /* 對方傳來這個遊戲自己的訊息。框架已確認訊息名稱屬於這個遊戲、game id 與目前這場相符
     * （不符的已丟棄）。name 例如 "RPS_COMMIT"；args 是 game id 之後其餘的欄位，
     * 沒有欄位時為 ""。格式錯誤的處理由遊戲決定（通常 game_abort(GAME_ABORT_VIOLATION)）。 */
    void (*on_peer)(const char *name, const char *args, int64_t now_ms);

    /* 每一次 select 返回都呼叫（不只在逾時的時候）。遊戲的計時都在這裡判斷。 */
    void (*on_tick)(int64_t now_ms);

    /* select 最晚須在多少 ms 之後喚醒遊戲；已到期回 0；沒有計時回 -1。
     * 框架把它與邀請計時取較小值，再交給 conv。 */
    int  (*next_timeout_ms)(int64_t now_ms);

    /* 這場遊戲的所有出口都會呼叫恰好一次（包含 game_end 之後）：清理遊戲狀態、
     * 印除錯資訊。此時 raw 模式已還原。cause 為 *_ABORT 時，框架已印出勝負訊息，
     * 遊戲不重複印；NORMAL 的結果訊息由遊戲在呼叫 game_end 之前自己印。 */
    void (*on_end)(const struct game_end *e);
};

/* ===== 3. 框架提供給 conv 的函式 =====
 * conv 在對話進行中（CHATTING）呼叫。框架狀態：IDLE、INVITING、INVITED、PLAYING。 */

/* conv_start 時呼叫：重設框架狀態，記下自己是不是 host（game id 奇偶由此決定）。 */
void game_session_start(int is_host);

/* 使用者輸入一行（raw 模式下為一個按鍵）。回傳 1：框架已處理，conv 不再處理；
 * 回傳 0：不是遊戲的事，conv 照原本流程處理（聊天、/skip、/quit）。
 *   IDLE      /rps、/c4、/tug：送 GAME_INVITE → INVITING，回傳 1；其他回傳 0
 *   INVITING  再輸入遊戲指令：提示已邀請，回傳 1；其他（聊天）回傳 0
 *   INVITED   /y：送 GAME_ACCEPT → PLAYING；/n：送 GAME_REJECT → IDLE（回傳 1）；其他回傳 0
 *   PLAYING   raw 模式：全部回傳 1，交給 on_stdin。
 *             行模式："/resign" 送 GAME_ABORT resign；"/skip"、"/quit" 回傳 0；
 *             其他交給 on_stdin，回傳 1 */
int game_on_stdin(const char *line, int64_t now_ms);

/* peer 傳來一則訊息。名稱屬於 GAME_*、RPS_*、C4_*、TUG_* 時回傳 1（包含被丟棄的），
 * 其他（CHAT、BYE…）回傳 0，conv 照原本流程處理。
 *   GAME_INVITE   IDLE → INVITED。glare（我已在 INVITING）：自己是 host → 忽略對方的；
 *                 自己是 guest → 放棄自己的邀請，改成回覆對方的。PLAYING 中回 GAME_REJECT。
 *                 不認得的遊戲種類回 GAME_REJECT。
 *   GAME_ACCEPT   INVITING → PLAYING；GAME_REJECT：INVITING → IDLE
 *                 （兩者的 game id 要與自己送出的邀請相符，不符就忽略）
 *                 邀請已逾時（IDLE）才收到 GAME_ACCEPT：回 "GAME_ABORT <game_id> error"，
 *                 讓對方結束這場；IDLE 時收到 GAME_REJECT 則忽略。
 *   GAME_ABORT    PLAYING 且 game id 相符：依第 2 節決定勝負，印訊息，呼叫 on_end → IDLE。
 *                 timeout 缺少或不是 host|guest 的欄位視為格式錯誤，當作 error 處理。
 *   遊戲訊息      PLAYING 且名稱屬於這個遊戲、game id 相符 → on_peer；否則丟棄 */
int game_on_peer_line(const char *line, int64_t now_ms);

/* 對方結束對話或連線已斷：BYE、EOF／RST、PEER_OFFLINE。conv 在處理這些事件時呼叫。
 * PLAYING 時 on_end(PEER_GONE)；INVITING／INVITED 靜默取消。IDLE 時不做事。可重複呼叫。 */
void game_on_peer_gone(void);

/* 這一端離開對話：/skip、/quit。conv 在呼叫 core_end_session／core_quit 之前呼叫。
 * PLAYING 時 on_end(SHUTDOWN)；其他狀態靜默取消。IDLE 時不做事。可重複呼叫。 */
void game_on_local_exit(void);

/* 每一次 select 返回都呼叫：判斷邀請逾時（INVITING／INVITED 到期 → 視為拒絕，回 IDLE；
 * INVITED 到期時送 GAME_REJECT），PLAYING 時轉給 on_tick。 */
void game_on_tick(int64_t now_ms);

/* 框架與遊戲計時中最小的等待時間；沒有計時回 -1，已到期回 0。conv 與自己的計時取較小值。 */
int  game_next_timeout_ms(int64_t now_ms);

/* 1 = 正在 PLAYING。進階的回合計時（round.c）用它判斷是否暫停。 */
int  game_active(void);

/* ===== 4. 遊戲模組呼叫框架的函式 =====
 * 只能在該遊戲的 on_* 之中呼叫，而且是 handler 的最後一行。 */

/* 正常結束（遊戲已自行判定勝負並印出結果）。送不出訊息，只更新本地狀態。 */
void game_end(void);

/* 中止。reason 為 GAME_ABORT_RESIGN、GAME_ABORT_VIOLATION、GAME_ABORT_ERROR 其中之一：
 * 送 "GAME_ABORT <game_id> <reason>"，勝負依第 2 節（resign 輸、violation 贏、error 無），
 * 框架印訊息，呼叫 on_end(LOCAL_ABORT)。reason 為 GAME_ABORT_TIMEOUT 是呼叫端的 bug，
 * 請改用 game_timeout。 */
void game_abort(const char *reason);

/* 逾時中止。loser_is_host：1 = 輸家是 host，0 = 輸家是 guest（不一定是自己）。
 * 送 "GAME_ABORT <game_id> timeout host|guest"。 */
void game_timeout(int loser_is_host);

/* ===== 5. 三個遊戲的 ops（各自的 .c 定義，框架用它們建立 type → ops 的對照表）===== */
extern const struct game_ops rps_ops;
extern const struct game_ops c4_ops;
extern const struct game_ops tug_ops;

#endif /* GAME_H */
