/*
 * client/conv.c -- 對話層（conv）提供給 client 網路核心（core）呼叫的函式實作
 */

#include "conv.h"
#include "core.h"
#include "games/game.h"
#include <stdio.h>
#include <string.h>

typedef enum {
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

/* core 收到 CONNECTED 之後呼叫，一場對話開始：IDLE → CHATTING。 */
void conv_start(int is_host, const char *peer_nick) {
    current_state = CONV_CHATTING;
    stored_is_host = is_host;
    if (peer_nick) {
        strncpy(stored_peer_nick, peer_nick, sizeof(stored_peer_nick) - 1);
        stored_peer_nick[sizeof(stored_peer_nick) - 1] = '\0';
    } else {
        stored_peer_nick[0] = '\0';
    }
    game_session_start(is_host);
}

/* 使用者在鍵盤輸入一行。 */
void conv_on_stdin(const char *line) {
    if (!line) return;

    if (current_state == CONV_CHATTING) {
        if (game_on_stdin(line, core_now_ms())) return;
        if (line[0] == '/') {
            if (strcmp(line, "/skip") == 0) {
                current_state = CONV_IDLE;
                game_on_local_exit();
                core_end_session(DONE_SKIP);
                return;
            } else if (strcmp(line, "/quit") == 0) {
                current_state = CONV_IDLE;
                game_on_local_exit();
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
            if (len > 506) 
            #endif
            {
                printf("太長\n");
                fflush(stdout);
                return;
            }

            if (peer_send("CHAT %s", line) == -1) {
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

/* peer 傳來一則完整的訊息。 */
void conv_on_peer_line(const char *line) {
    if (!line) return;
    if (game_on_peer_line(line, core_now_ms())) return;
    if (strncmp(line, "CHAT ", 5) == 0) {
        printf("%s: %s\n", stored_peer_nick, line + 5);
        fflush(stdout);
    } else if (strcmp(line, "BYE") == 0) {
        printf("對方結束了對話\n");
        fflush(stdout);
        current_state = CONV_IDLE;
        game_on_peer_gone();
        core_end_session(DONE_PEER_BYE);
    }
}

/* peer 連線 EOF 或 RST。 */
void conv_on_peer_closed(int64_t now_ms) {
    current_state = CONV_CONFIRMING;
    confirm_expiry_ms = now_ms + CONFIRM_WAIT_MS;
    game_on_peer_gone();
}

/* server 通知 PEER_OFFLINE。 */
void conv_on_peer_offline(void) {
    if (current_state == CONV_CHATTING || current_state == CONV_CONFIRMING) {
        printf("對方已離線\n");
        fflush(stdout);
        current_state = CONV_IDLE;
        game_on_peer_gone();
        core_end_session(DONE_PEER_OFFLINE);
    }
}

/* core 在每一次 select 返回後都呼叫。 */
void conv_on_tick(int64_t now_ms) {
    if (current_state == CONV_CHATTING) {
        game_on_tick(now_ms);
    }
    if (current_state == CONV_CONFIRMING) {
        if (now_ms >= confirm_expiry_ms) {
            printf("連線中斷\n");
            fflush(stdout);
            current_state = CONV_IDLE;
            core_end_session(DONE_PEER_LOST);
        }
    }
}

/* core 在呼叫 select 之前查詢超時時間。 */
int conv_next_timeout_ms(int64_t now_ms) {
    if (current_state == CONV_CHATTING) {
        return game_next_timeout_ms(now_ms);
    }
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
