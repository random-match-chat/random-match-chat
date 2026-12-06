/*
 * client/conv.c -- 對話層（conv）提供給 client 網路核心（core）呼叫的函式實作
 */

#include "conv.h"
#include "core.h"
#include "client/round_vote_p2p.h"
#include "common/protocol.h"
#include "games/game.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    CONV_IDLE = 0,
    CONV_CHATTING,
    CONV_CONFIRMING
} ConvState;

static ConvState current_state = CONV_IDLE;
static int stored_is_host = 0;
static int was_game_active = 0;
static char stored_peer_nick[NICK_BUF_SIZE];
static int64_t confirm_expiry_ms = 0;
static struct rv_p2p_state rv_state;

#ifndef DEFAULT_ROUND_MS
#define DEFAULT_ROUND_MS 180000
#endif

static int64_t resolve_round_ms(void) {
    const char *val = getenv("ROUND_DURATION_S");
    if (val && val[0] != '\0') {
        char *end = NULL;
        long sec = strtol(val, &end, 10);
        if (end != val && *end == '\0' && sec > 0 && sec <= 86400) {
            return (int64_t)sec * 1000;
        }
    }
    return DEFAULT_ROUND_MS;
}

#ifndef DEFAULT_VOTE_MS
#define DEFAULT_VOTE_MS 15000
#endif

static void sync_game_pause_state(int64_t now_ms) {
    int active = game_active();
    if (active && !was_game_active) {
        was_game_active = 1;
        rv_p2p_on_game_start(&rv_state, now_ms);
    } else if (!active && was_game_active) {
        was_game_active = 0;
        rv_p2p_on_game_end(&rv_state, now_ms);
    }
}

/* core 收到 CONNECTED 之後呼叫，一場對話開始：IDLE → CHATTING。 */
void conv_start(int is_host, const char *peer_nick) {
    current_state = CONV_CHATTING;
    stored_is_host = is_host ? 1 : 0;
    was_game_active = 0;
    if (peer_nick) {
        strncpy(stored_peer_nick, peer_nick, sizeof(stored_peer_nick) - 1);
        stored_peer_nick[sizeof(stored_peer_nick) - 1] = '\0';
    } else {
        stored_peer_nick[0] = '\0';
    }

    game_session_start(stored_is_host);

    int64_t now_ms = core_now_ms();
    rv_p2p_init(&rv_state, stored_is_host, resolve_round_ms(), DEFAULT_VOTE_MS);
    if (stored_is_host) {
        rv_p2p_start_round(&rv_state, 1, rv_state.default_round_ms, now_ms);
    }
}

/* 使用者在鍵盤輸入一行。 */
void conv_on_stdin(const char *line) {
    if (!line) return;

    if (current_state == CONV_CHATTING) {
        int64_t now_ms = core_now_ms();
        if (game_on_stdin(line, now_ms)) {
            sync_game_pause_state(now_ms);
            return;
        }
        sync_game_pause_state(now_ms);

        /* 續聊表態開啟時，支援輸入 yes / /yes 或 no / /no 完成表態 */
        if (rv_state.ctx.vstatus == VOTE_OPEN) {
            if (strcmp(line, "yes") == 0 || strcmp(line, "/yes") == 0) {
                rv_p2p_cast_continue_vote(&rv_state, VOTE_YES, now_ms);
                if (rv_state.last_action == CONTINUE_ACTION_END_CHAT) {
                    rv_state.last_action = CONTINUE_ACTION_NONE;
                    current_state = CONV_IDLE;
                    was_game_active = 0;
                    rv_p2p_reset(&rv_state);
                    game_on_local_exit();
                    core_end_session(DONE_SKIP);
                }
                return;
            } else if (strcmp(line, "no") == 0 || strcmp(line, "/no") == 0) {
                rv_p2p_cast_continue_vote(&rv_state, VOTE_NO, now_ms);
                if (rv_state.last_action == CONTINUE_ACTION_END_CHAT) {
                    rv_state.last_action = CONTINUE_ACTION_NONE;
                    current_state = CONV_IDLE;
                    was_game_active = 0;
                    rv_p2p_reset(&rv_state);
                    game_on_local_exit();
                    core_end_session(DONE_SKIP);
                }
                return;
            }
        }

        if (line[0] == '/') {
            if (strcmp(line, "/skip") == 0) {
                current_state = CONV_IDLE;
                was_game_active = 0;
                rv_p2p_reset(&rv_state);
                game_on_local_exit();
                core_end_session(DONE_SKIP);
                return;
            } else if (strcmp(line, "/quit") == 0) {
                current_state = CONV_IDLE;
                was_game_active = 0;
                rv_p2p_reset(&rv_state);
                game_on_local_exit();
                core_quit();
                return;
            } else if (strcmp(line, "/pause") == 0) {
                rv_p2p_pause_round(&rv_state, now_ms);
                return;
            } else if (strcmp(line, "/resume") == 0) {
                rv_p2p_resume_round(&rv_state, now_ms);
                return;
            } else if (strcmp(line, "/endround") == 0) {
                rv_p2p_end_round(&rv_state);
                rv_p2p_open_continue_vote(&rv_state, rv_state.default_vote_ms, now_ms);
                return;
            } else {
                printf("未知指令\n");
                fflush(stdout);
            }
        } else {
            size_t len = strlen(line);
            if (len > MAX_CHAT_TEXT) {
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
            was_game_active = 0;
            rv_p2p_reset(&rv_state);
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
    int64_t now_ms = core_now_ms();
    if (game_on_peer_line(line, now_ms)) {
        sync_game_pause_state(now_ms);
        return;
    }
    sync_game_pause_state(now_ms);

    /* 拆分指令名稱與參數交給限時回合／續聊表態模組 */
    char cmd[32];
    const char *args = NULL;
    const char *sp = strchr(line, ' ');
    if (sp) {
        size_t cmd_len = (size_t)(sp - line);
        if (cmd_len < sizeof(cmd)) {
            memcpy(cmd, line, cmd_len);
            cmd[cmd_len] = '\0';
            args = sp + 1;
        } else {
            cmd[0] = '\0';
        }
    } else {
        strncpy(cmd, line, sizeof(cmd) - 1);
        cmd[sizeof(cmd) - 1] = '\0';
    }

    if (cmd[0] != '\0' && rv_p2p_on_peer(&rv_state, cmd, args, now_ms)) {
        if (rv_state.last_action == CONTINUE_ACTION_END_CHAT) {
            rv_state.last_action = CONTINUE_ACTION_NONE;
            current_state = CONV_IDLE;
            was_game_active = 0;
            rv_p2p_reset(&rv_state);
            game_on_local_exit();
            core_end_session(DONE_SKIP);
        }
        return;
    }

    if (strncmp(line, "CHAT ", 5) == 0) {
        printf("%s: %s\n", stored_peer_nick, line + 5);
        fflush(stdout);
    } else if (strcmp(line, "BYE") == 0) {
        printf("對方結束了對話\n");
        fflush(stdout);
        current_state = CONV_IDLE;
        was_game_active = 0;
        rv_p2p_reset(&rv_state);
        game_on_peer_gone();
        core_end_session(DONE_PEER_BYE);
    }
}

/* peer 連線 EOF 或 RST。 */
void conv_on_peer_closed(int64_t now_ms) {
    current_state = CONV_CONFIRMING;
    confirm_expiry_ms = now_ms + CONFIRM_WAIT_MS;
    was_game_active = 0;
    rv_p2p_reset(&rv_state);
    game_on_peer_gone();
}

/* server 通知 PEER_OFFLINE。 */
void conv_on_peer_offline(void) {
    if (current_state == CONV_CHATTING || current_state == CONV_CONFIRMING) {
        printf("對方已離線\n");
        fflush(stdout);
        current_state = CONV_IDLE;
        was_game_active = 0;
        rv_p2p_reset(&rv_state);
        game_on_peer_gone();
        core_end_session(DONE_PEER_OFFLINE);
    }
}

/* core 在每一次 select 返回後都呼叫。 */
void conv_on_tick(int64_t now_ms) {
    if (current_state == CONV_CHATTING) {
        game_on_tick(now_ms);
        sync_game_pause_state(now_ms);
        rv_p2p_on_tick(&rv_state, now_ms);
        if (rv_state.last_action == CONTINUE_ACTION_END_CHAT) {
            rv_state.last_action = CONTINUE_ACTION_NONE;
            current_state = CONV_IDLE;
            was_game_active = 0;
            rv_p2p_reset(&rv_state);
            game_on_local_exit();
            core_end_session(DONE_SKIP);
            return;
        }
    }
    if (current_state == CONV_CONFIRMING) {
        if (now_ms >= confirm_expiry_ms) {
            printf("連線中斷\n");
            fflush(stdout);
            current_state = CONV_IDLE;
            was_game_active = 0;
            rv_p2p_reset(&rv_state);
            core_end_session(DONE_PEER_LOST);
        }
    }
}

/* core 在呼叫 select 之前查詢超時時間。 */
int conv_next_timeout_ms(int64_t now_ms) {
    if (current_state == CONV_CHATTING) {
        int game_to = game_next_timeout_ms(now_ms);
        int64_t rv_to64 = rv_next_timeout_ms(&rv_state.ctx, now_ms);
        int rv_to = -1;
        if (rv_to64 >= 0) {
            rv_to = (rv_to64 > 2147483647LL) ? 2147483647 : (int)rv_to64;
        }
        if (game_to < 0) return rv_to;
        if (rv_to < 0) return game_to;
        return (game_to < rv_to) ? game_to : rv_to;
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
