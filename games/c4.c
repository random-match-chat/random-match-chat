#include "games/c4_board.h"
#include "games/game.h"
#include "client/core.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct {
    int active;
    uint32_t game_id;
    int self_piece;
    int peer_piece;
    struct c4_board board;
} g_c4;

static void print_board(const struct c4_board *b) {
    printf("\n");
    for (int r = 0; r < C4_ROWS; r++) {
        printf("|");
        for (int c = 0; c < C4_COLS; c++) {
            int v = c4_get(b, r, c);
            char ch = '.';
            if (v == C4_P1) ch = 'X';
            else if (v == C4_P2) ch = 'O';
            printf(" %c", ch);
        }
        printf(" |\n");
    }
    printf("  0 1 2 3 4 5 6\n");
    fflush(stdout);
}

static int parse_col(const char *s, int *out_col) {
    if (!s || !out_col) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '\0') return 0;

    errno = 0;
    char *end = NULL;
    long val = strtol(s, &end, 10);
    if (errno != 0 || end == s) return 0;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end != '\0') return 0;
    if (val < 0 || val >= C4_COLS) return 0;

    *out_col = (int)val;
    return 1;
}

static int check_and_finish_if_over(void) {
    enum c4_status st = c4_check_status(&g_c4.board);
    if (st == C4_ONGOING) {
        return 0;
    }

    if (st == C4_DRAW) {
        printf("四子棋平手！\n");
    } else if ((st == C4_WIN_P1 && g_c4.self_piece == C4_P1) ||
               (st == C4_WIN_P2 && g_c4.self_piece == C4_P2)) {
        printf("你贏了四子棋！\n");
    } else {
        printf("對方贏了四子棋！\n");
    }
    fflush(stdout);
    g_c4.active = 0;
    game_end();
    return 1;
}

static void c4_op_on_start(const struct game_start *s) {
    memset(&g_c4, 0, sizeof(g_c4));
    if (!s) return;

    g_c4.active = 1;
    g_c4.game_id = s->game_id;
    if (!s->i_invited) {
        g_c4.self_piece = C4_P1;
        g_c4.peer_piece = C4_P2;
    } else {
        g_c4.self_piece = C4_P2;
        g_c4.peer_piece = C4_P1;
    }

    c4_init(&g_c4.board, C4_P1);
    printf("四子棋開始！你是 %s（%c），輸入 0-%d 落子，輸入 /resign 認輸\n",
           (g_c4.self_piece == C4_P1) ? "先手" : "後手",
           (g_c4.self_piece == C4_P1) ? 'X' : 'O',
           C4_COLS - 1);
    print_board(&g_c4.board);
}

static void c4_op_on_stdin(const char *input, int64_t now_ms) {
    (void)now_ms;
    if (!g_c4.active || !input) return;

    const char *p_in = input;
    while (*p_in == ' ' || *p_in == '\t') p_in++;
    if (strncmp(p_in, "/resign", 7) == 0 &&
        (p_in[7] == '\0' || p_in[7] == ' ' || p_in[7] == '\t' || p_in[7] == '\r' || p_in[7] == '\n')) {
        game_abort(GAME_ABORT_RESIGN);
        return;
    }

    if (g_c4.board.current_player != g_c4.self_piece) {
        printf("還沒輪到你，請等對方落子\n");
        fflush(stdout);
        return;
    }

    int col = -1;
    if (!parse_col(input, &col)) {
        printf("請輸入有效的欄位編號（0-%d）\n", C4_COLS - 1);
        fflush(stdout);
        return;
    }

    if (c4_drop(&g_c4.board, col, g_c4.self_piece) < 0) {
        printf("第 %d 欄已滿或無法落子，請選其他欄\n", col);
        fflush(stdout);
        return;
    }

    char buf[128];
    snprintf(buf, sizeof(buf), "%s %u %d", MSG_C4_MOVE, g_c4.game_id, col);
    if (peer_send("%s", buf) == -1) {
        printf("傳送落子訊息失敗\n");
        fflush(stdout);
        return;
    }

    print_board(&g_c4.board);
    if (check_and_finish_if_over()) {
        return;
    }
}

static void c4_op_on_peer(const char *name, const char *args, int64_t now_ms) {
    (void)now_ms;
    if (!g_c4.active || !name) return;

    if (strcmp(name, MSG_C4_MOVE) != 0) {
        game_abort(GAME_ABORT_VIOLATION);
        return;
    }

    if (g_c4.board.current_player != g_c4.peer_piece) {
        game_abort(GAME_ABORT_VIOLATION);
        return;
    }

    int col = -1;
    if (!parse_col(args, &col)) {
        game_abort(GAME_ABORT_VIOLATION);
        return;
    }

    if (c4_drop(&g_c4.board, col, g_c4.peer_piece) < 0) {
        game_abort(GAME_ABORT_VIOLATION);
        return;
    }

    printf("對方在第 %d 欄落子\n", col);
    print_board(&g_c4.board);
    if (check_and_finish_if_over()) {
        return;
    }
}

static void c4_op_on_tick(int64_t now_ms) {
    (void)now_ms;
}

static int c4_op_next_timeout_ms(int64_t now_ms) {
    (void)now_ms;
    return -1;
}

static void c4_op_on_end(const struct game_end *e) {
    (void)e;
    g_c4.active = 0;
}

const struct game_ops c4_ops = {
    .type            = GAME_TYPE_C4,
    .raw_input       = 0,
    .on_start        = c4_op_on_start,
    .on_stdin        = c4_op_on_stdin,
    .on_peer         = c4_op_on_peer,
    .on_tick         = c4_op_on_tick,
    .next_timeout_ms = c4_op_next_timeout_ms,
    .on_end          = c4_op_on_end
};
