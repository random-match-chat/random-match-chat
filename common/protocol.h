/*
 * common/protocol.h -- Random Match Chat 協定 v1
 *
 * 規則：
 *  - 這份 header 是 client 與 server 的共同protocol，改動要開 PR、三人確認
 *  - 只放「兩個以上的人會依賴」的東西：訊息名稱、欄位、長度限制、timeout
 *  - 一行一則訊息，以 '\n' 結尾，欄位以單一空白分隔
 *    只有「最後一個欄位」可以含空白（例如 CHAT 的 text）。
 *  - 接收端收到超過 MAX_LINE 的一行 = 協定違規：丟棄並關閉該連線
 *    （細節由 linebuf.h 定義）
 *  - 欄位格式：match_id 為十進位無號整數（最多 10 位）、round 為 1 或 2、
 *    port 為 1-65535、token 為 TOKEN_HEX_LEN 個十六進位字元、
 *    ip 為 IPv4 點分十進位（最多 15 字元）
 *  - 只支援 IPv4：server 的 listen socket 必須用 AF_INET。若用 AF_INET6
 *    （dual-stack），getpeername 會得到 "::ffff:a.b.c.d"，超過 15 字元，
 *    client 用 AF_INET 也連不上。
 *  - 使用字串巨集（MSG_*、ROLE_*、DONE_*、ERR_*）而不是在各自的 .c 裡
 *    手打字面值：打錯名字編譯期會抓到，打錯字串只會走錯分支
 */
#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PROTOCOL_VERSION 1

/* ===== 1. 長度限制 ===== */
#define MAX_LINE           512                /* 一行最多 512 bytes，含結尾 '\n' */
#define LINE_BUF_SIZE      (MAX_LINE + 1)     /* 緩衝區多 1 放 '\0' */
#define MAX_CHAT_TEXT      (MAX_LINE - 5 - 1) /* "CHAT " 5 bytes + '\n' 1 byte */

#define MAX_NICK           15                 /* bytes，不是字數（中文 3 bytes/字） */
#define NICK_BUF_SIZE      (MAX_NICK + 1)

#define MAX_TAG_NAME       12
#define MIN_TAGS_PER_USER  1
#define MAX_TAGS_PER_USER  5

#define TOKEN_BYTES        16                 /* 從 /dev/urandom 讀 */
#define TOKEN_HEX_LEN      (TOKEN_BYTES * 2)  /* 轉成十六進位文字：32 字元 */
#define TOKEN_BUF_SIZE     (TOKEN_HEX_LEN + 1)

/* 協定訊息中最長的是 MATCH，照各欄位上限算；MAX_LINE 必須放得下它。
 * 之後改 MAX_TAG_NAME 等常數，下面的 _Static_assert 會在編譯期檢查。 */
#define MATCH_MAX_LEN ( 5               /* "MATCH" */ \
                      + 10              /* match_id */ \
                      + MAX_NICK        /* peer_nick */ \
                      + 15              /* peer_ip（IPv4 文字） */ \
                      + 5               /* peer_port */ \
                      + TOKEN_HEX_LEN   /* token */ \
                      + 7               /* role："connect" */ \
                      + (MAX_TAGS_PER_USER * MAX_TAG_NAME \
                         + (MAX_TAGS_PER_USER - 1))  /* common_tags */ \
                      + 7               /* 7 個空白 */ \
                      + 1 )             /* '\n' */
_Static_assert(MATCH_MAX_LEN <= MAX_LINE, "MAX_LINE too small for the longest MATCH message");

/* ===== 2. Timeout（連線階段）=====
 * 必須滿足：
 *   connect < 等連入 < server 階段逾時
 *   connect + 等 HELLO_ACK < server 階段逾時（主動方在 server 判逾時前一定已回報）
 * 正確性不靠它（有 server 裁決與輪次），但順序錯了會讓好的連線被白白拆掉。 */
#define CONNECT_TIMEOUT_S       3      /* 主動方 connect（SO_SNDTIMEO） */
#define HELLO_ACK_TIMEOUT_S     3      /* 主動方 connect 成功、送出 HELLO 後等 HELLO_ACK；
                                          被動方可能還在等待中把連線暫存（race B #5），
                                          沒有這個上限主動方會一直等 */
#define WAIT_INBOUND_TIMEOUT_S  5      /* 被動方等連入 */
#define ROUND_DEADLINE_S        8      /* server 計時 thread 的階段期限 */
#define PENDING_CONN_MAX        8      /* 暫存連入連線上限（race B #5） */
#define PENDING_TIMEOUT_S       5      /* 暫存連線等 MATCH 的時間 */
#define CONFIRM_WAIT_MS         2000   /* 確認中：等 PEER_OFFLINE（race B #9） */
_Static_assert(CONNECT_TIMEOUT_S < WAIT_INBOUND_TIMEOUT_S
            && WAIT_INBOUND_TIMEOUT_S < ROUND_DEADLINE_S,
               "timeouts must satisfy connect < wait_inbound < round_deadline");
_Static_assert(CONNECT_TIMEOUT_S + HELLO_ACK_TIMEOUT_S < ROUND_DEADLINE_S,
               "timeouts must satisfy connect + hello_ack < round_deadline");

/* ===== client 與 server 之間的 heartbeat ===== */
#define HB_INTERVAL_S        2   /* client 每隔幾秒送一次 PING */
#define HB_TIMEOUT_S         6   /* 超過幾秒沒收到對方任何資料就判定斷線（server、client 共用） */

/* ===== P2P 連線的 TCP keepalive ===== */
#define P2P_KEEPIDLE_S       5   /* 閒置幾秒後開始送 probe */
#define P2P_KEEPINTVL_S      2   /* probe 之間隔幾秒 */
#define P2P_KEEPCNT          3   /* 連續幾個 probe 沒回應就斷線 */
#define P2P_USER_TIMEOUT_MS  11000  /* 送出的資料超過幾 ms 沒被 ACK 就斷線（TCP_USER_TIMEOUT） */

_Static_assert(HB_INTERVAL_S * 3 <= HB_TIMEOUT_S,
               "heartbeat timeout must be at least 3 ping intervals");
_Static_assert(HB_TIMEOUT_S * 1000 < P2P_KEEPINTVL_S * P2P_KEEPCNT * 1000 + CONFIRM_WAIT_MS,
               "heartbeat timeout must be shorter than p2p keepalive detection plus confirm wait");

/* 連線階段輪次：MATCH 隱含第 1 輪，SWAP 之後是第 2 輪 */
#define CONN_ROUND_1  1
#define CONN_ROUND_2  2

/* ===== 3. 訊息：Client -> Server =====
 *  LOGIN <nick> <listen_port>
 *  TAGS <t1,t2,...>                        標籤名稱以逗號分隔，無空白
 *  CONN_RESULT <match_id> <round> ok|fail
 *  DECLINE <match_id>                      （進階）
 *  DONE <match_id> <reason>                reason 見 DONE_*
 *  PING                                    （進階）
 *  QUIT
 */
#define MSG_LOGIN        "LOGIN"
#define MSG_TAGS         "TAGS"
#define MSG_CONN_RESULT  "CONN_RESULT"
#define MSG_DECLINE      "DECLINE"
#define MSG_DONE         "DONE"
#define MSG_PING         "PING"
#define MSG_QUIT         "QUIT"

#define RESULT_OK        "ok"
#define RESULT_FAIL      "fail"

/* ===== 4. 訊息：Server -> Client =====
 *  MATCH <match_id> <peer_nick> <peer_ip> <peer_port> <token> <role> <common_tags>
 *  SWAP <match_id> <round> <role>          直接帶新角色
 *  CONNECTED <match_id>
 *  ABORT <match_id>
 *  PEER_OFFLINE <match_id>                 client 要比對 match_id，不符就丟棄
 *  PONG                                    （進階）
 *  ERROR <reason>                          reason 見 ERR_*，狀態不變
 */
#define MSG_MATCH         "MATCH"
#define MSG_SWAP          "SWAP"
#define MSG_CONNECTED     "CONNECTED"
#define MSG_ABORT         "ABORT"
#define MSG_PEER_OFFLINE  "PEER_OFFLINE"
#define MSG_PONG          "PONG"
#define MSG_ERROR         "ERROR"

#define ROLE_CONNECT  "connect"
#define ROLE_LISTEN   "listen"

/* DONE 的 reason。/quit 不送 DONE（送 BYE 與 QUIT 後離開），所以沒有 quit。 */
#define DONE_SKIP          "skip"          /* 我 /skip */
#define DONE_PEER_BYE      "peer_bye"      /* 對方送了 BYE */
#define DONE_PEER_OFFLINE  "peer_offline"  /* 確認中收到 PEER_OFFLINE */
#define DONE_PEER_LOST     "peer_lost"     /* 確認中逾時：連線中斷 */

/* ERROR 的 reason */
#define ERR_BAD_MSG      "bad_msg"      /* 格式不符或不認得 */
#define ERR_BAD_STATE    "bad_state"    /* 這個狀態不該收到這則訊息 */
#define ERR_BAD_NICK     "bad_nick"
#define ERR_BAD_TAGS     "bad_tags"
#define ERR_SERVER_FULL  "server_full"

/* ===== 5. 訊息：Client <-> Client（P2P） =====
 *  HELLO <match_id> <round> <token> <nick>   主動方 -> 被動方，第一則；nick 在最後
 *  HELLO_ACK <match_id> <round>
 *  HELLO_DECLINE <match_id>                  （進階）
 *  CHAT <text>                               text 可含空白，最多 MAX_CHAT_TEXT bytes
 *  BYE                                       主動結束，之後關閉連線
 * 以下為進階，v1 只先保留名稱：
 *  ROUND_START / ROUND_PAUSE / ROUND_RESUME / ROUND_END / VOTE / RESULT
 *  GAME_INVITE <game_id> rps|c4|tug
 *  GAME_ACCEPT <game_id> / GAME_REJECT <game_id>
 *  GAME_ABORT <game_id> resign|violation|error
 *  GAME_ABORT <game_id> timeout host|guest   最後一個欄位是輸家的角色（絕對角色，不是「我」）
 *
 *  RPS_COMMIT <game_id> <round> <hash>
 *  RPS_REVEAL <game_id> <round> <move> <nonce>
 *  C4_MOVE / C4_END / TUG_START / TUG_PULL / TUG_STATE / TUG_END
 */
#define MSG_HELLO          "HELLO"
#define MSG_HELLO_ACK      "HELLO_ACK"
#define MSG_HELLO_DECLINE  "HELLO_DECLINE"
#define MSG_CHAT           "CHAT"
#define MSG_BYE            "BYE"

#define MSG_ROUND_START    "ROUND_START"
#define MSG_ROUND_PAUSE    "ROUND_PAUSE"
#define MSG_ROUND_RESUME   "ROUND_RESUME"
#define MSG_ROUND_END      "ROUND_END"
#define MSG_VOTE           "VOTE"
#define MSG_RESULT         "RESULT"

#define MSG_GAME_INVITE    "GAME_INVITE"
#define MSG_GAME_ACCEPT    "GAME_ACCEPT"
#define MSG_GAME_REJECT    "GAME_REJECT"
#define MSG_GAME_ABORT     "GAME_ABORT"
#define MSG_RPS_COMMIT     "RPS_COMMIT"
#define MSG_RPS_REVEAL     "RPS_REVEAL"
#define MSG_C4_MOVE        "C4_MOVE"
#define MSG_C4_END         "C4_END"
#define MSG_TUG_START      "TUG_START"
#define MSG_TUG_PULL       "TUG_PULL"
#define MSG_TUG_STATE      "TUG_STATE"
#define MSG_TUG_END        "TUG_END"

#define GAME_TYPE_RPS   "rps"
#define GAME_TYPE_C4    "c4"
#define GAME_TYPE_TUG   "tug"

#define GAME_ABORT_RESIGN     "resign"
#define GAME_ABORT_VIOLATION  "violation"
#define GAME_ABORT_TIMEOUT    "timeout"
#define GAME_ABORT_ERROR      "error"

/* GAME_ABORT timeout 的輸家欄位：host 為主動 connect 的一方 */
#define GAME_ROLE_HOST   "host"
#define GAME_ROLE_GUEST  "guest"

/* 猜拳的欄位：
 *   round   回合數，從 1 開始；平手時同一場遊戲 round + 1 重來
 *   move    r（石頭）、p（布）、s（剪刀）
 *   nonce   16 個隨機 byte 轉成 32 個小寫十六進位字元
 *   hash    SHA-256 轉成 64 個小寫十六進位字元，輸入字串為 "<role>:<move>:<nonce>"，
 *           role 是送出 commit 的一方的角色（GAME_ROLE_HOST 或 GAME_ROLE_GUEST）
 * 收到 RPS_REVEAL 後，用對方的角色、收到的 move 與 nonce 重算 hash，與先前收到的 commit
 * 比對；欄位格式不符或比對不符，視為違規。 */

/* ===== 6. 標籤 =====
 * 線上傳名稱（TAGS music,game）；server 轉成 uint32_t bitmask。
 * 陣列 index = bit 位置。只在尾端新增，不重排、不刪除。
 * 每個名稱：小寫 a-z、不含空白與逗號、長度 <= MAX_TAG_NAME。 */
static const char *const TAG_NAMES[] = {
    "music", "game", "movie", "anime", "sport", "food", "travel", "tech"
};
#define NUM_TAGS ((int)(sizeof TAG_NAMES / sizeof TAG_NAMES[0]))
_Static_assert(sizeof TAG_NAMES / sizeof TAG_NAMES[0] <= 32,
               "tags are a uint32_t bitmask: at most 32 tags");

/* 回傳該標籤的 bit；不認得的名稱回傳 0。 */
static inline uint32_t proto_tag_bit(const char *name)
{
    for (int i = 0; i < NUM_TAGS; i++)
        if (strcmp(name, TAG_NAMES[i]) == 0)
            return (uint32_t)1 << i;
    return 0;
}

/* ===== 7. 暱稱驗證（server 登入時、client 收到 HELLO 時都要呼叫）=====
 * 規則：1-MAX_NICK bytes；不含空白與控制字元（0x00-0x20、0x7F）；可重複。
 * 另外擋 UTF-8 編碼的 C1 控制字元（0xC2 0x80-0x9F），部分終端機會把它當 escape。
 * 限制：不驗證 UTF-8 是否合法（v1 已知限制）。s 必須以 '\0' 結尾。 */
static inline int proto_nick_valid(const char *s)
{
    size_t n = strlen(s);
    if (n < 1 || n > MAX_NICK)
        return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        unsigned char next = (unsigned char)s[i + 1];   /* 最後一個 byte 時是 '\0' */
        if (c <= 0x20 || c == 0x7f)
            return 0;
        if (c == 0xC2 && next >= 0x80 && next <= 0x9F)
            return 0;
    }
    return 1;
}

#endif /* PROTOCOL_H */
