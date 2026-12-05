#include "games/c4_board.h"
#include "games/game.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct c4_board g_board;
static int g_is_host = 0;
static int g_my_side = 1;      /* 1 = 先手/Host, 2 = 後手/Guest */
static int g_turn = 1;         /* 目前輪到哪一方落子 (1 或 2) */
static int g_active = 0;

static void print_board(const struct c4_board *b) {
    printf("\n  0 1 2 3 4 5 6\n");
    for (int r = 0; r < 6; r++) {
        printf("|");
        for (int c = 0; c < 7; c++) {
            int v = c4_get(b, r, c);
            char ch = (v == 1) ? 'X' : (v == 2) ? 'O' : '.';
            printf("%c|", ch);
        }
        printf("\n");
    }
    fflush(stdout);
}

static void c4_session_start(int is_host) {
    g_is_host = is_host;
    g_my_side = is_host ? 1 : 2;
    g_turn = 1; /* 邀請方先手 */
    g_active = 1;
    c4_init(&g_board);
    print_board(&g_board);
    printf("[C4] 遊戲開始，你是 %c（%s）\n",
           g_my_side == 1 ? 'X' : 'O',
           g_turn == g_my_side ? "輪到你落子" : "等待對方落子");
    fflush(stdout);
}

static int c4_handle_stdin(const char *line, int64_t now_ms) {
    (void)now_ms;
    if (!g_active || !line) return 0;

    /* 僅攔截落子指令（例如 "0"~"6" 或 "/drop 3"），一般聊天放行 */
    int col = -1;
    if (strncmp(line, "/drop ", 6) == 0) {
        char *endp = NULL;
        long v = strtol(line + 6, &endp, 10);
        if (endp == line + 6 || *endp != '\0' || v < 0 || v >= 7) {
            g_active = 0;
            game_end(GAME_ABORT_VIOLATION);
            return 1;
        }
        col = (int)v;
    } else if (strlen(line) == 1 && line[0] >= '0' && line[0] <= '6') {
        col = line[0] - '0';
    } else {
        return 0;
    }

    if (g_turn != g_my_side || !c4_can_drop(&g_board, col)) {
        g_active = 0;
        game_end(GAME_ABORT_VIOLATION);
        return 1;
    }

    if (c4_drop(&g_board, col, g_my_side) < 0) {
        g_active = 0;
        game_end(GAME_ABORT_VIOLATION);
        return 1;
    }

    game_send("C4_MOVE %d", col);
    print_board(&g_board);

    int st = c4_check_status(&g_board);
    if (st == g_my_side) {
        g_active = 0;
        game_end(GAME_END_WIN);
        return 1;
    } else if (st == 3) {
        g_active = 0;
        game_end(GAME_END_DRAW);
        return 1;
    }

    g_turn = (g_my_side == 1) ? 2 : 1;
    return 1;
}

static int c4_handle_peer_line(const char *line, int64_t now_ms) {
    (void)now_ms;
    if (!g_active || !line) return 0;
    if (strncmp(line, "C4_MOVE ", 8) != 0) return 0;

    int peer_side = (g_my_side == 1) ? 2 : 1;
    char *endp = NULL;
    long col = strtol(line + 8, &endp, 10);
    if (g_turn != peer_side || endp == line + 8 || *endp != '\0' ||
        col < 0 || col >= 7 || !c4_can_drop(&g_board, (int)col)) {
        g_active = 0;
        game_end(GAME_ABORT_VIOLATION);
        return 1;
    }

    if (c4_drop(&g_board, (int)col, peer_side) < 0) {
        g_active = 0;
        game_end(GAME_ABORT_VIOLATION);
        return 1;
    }

    print_board(&g_board);

    int st = c4_check_status(&g_board);
    if (st == peer_side) {
        g_active = 0;
        game_end(GAME_END_LOSE);
        return 1;
    } else if (st == 3) {
        g_active = 0;
        game_end(GAME_END_DRAW);
        return 1;
    }

    g_turn = g_my_side;
    printf("[C4] 輪到你落子（輸入 0~6）\n");
    fflush(stdout);
    return 1;
}

static void c4_handle_tick(int64_t now_ms) {
    (void)now_ms;
}

static int c4_next_timeout(int64_t now_ms) {
    (void)now_ms;
    return -1;
}

static void c4_handle_local_exit(void) {
    g_active = 0;
    game_end(GAME_ABORT_LOCAL);
}

static void c4_handle_peer_gone(void) {
    g_active = 0;
    game_end(GAME_ABORT_PEER);
}

const struct game_ops c4_ops = {
    .name = "c4",
    .on_start = c4_session_start,
    .on_stdin = c4_handle_stdin,
    .on_peer_line = c4_handle_peer_line,
    .on_tick = c4_handle_tick,
    .next_timeout_ms = c4_next_timeout,
    .on_local_exit = c4_handle_local_exit,
    .on_peer_gone = c4_handle_peer_gone,
};
