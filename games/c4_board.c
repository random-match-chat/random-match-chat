#include "c4_board.h"

static int idx(int row, int col) {
    return row * C4_COLS + col;
}

static int is_valid_player(int player) {
    return player == C4_P1 || player == C4_P2;
}

static int in_bounds(int row, int col) {
    return row >= 0 && row < C4_ROWS && col >= 0 && col < C4_COLS;
}

void c4_init(struct c4_board *b, int start_player) {
    if (!b) return;
    for (int i = 0; i < C4_ROWS * C4_COLS; i++) {
        b->cells[i] = C4_EMPTY;
    }
    b->current_player = is_valid_player(start_player) ? start_player : C4_P1;
    b->moves_count = 0;
}

int c4_can_drop(const struct c4_board *b, int col) {
    if (!b) return 0;
    if (col < 0 || col >= C4_COLS) return 0;
    /* 最上方 row = 0 若為空，代表整欄還沒滿 */
    return b->cells[idx(0, col)] == C4_EMPTY;
}

int c4_drop(struct c4_board *b, int col, int player) {
    if (!b || !is_valid_player(player)) return -1;
    if (b->current_player != player) return -1;
    if (!c4_can_drop(b, col)) return -1;

    int target_row = -1;
    for (int r = C4_ROWS - 1; r >= 0; r--) {
        if (b->cells[idx(r, col)] == C4_EMPTY) {
            target_row = r;
            break;
        }
    }
    if (target_row < 0) return -1;

    b->cells[idx(target_row, col)] = player;
    b->moves_count++;
    b->current_player = (player == C4_P1) ? C4_P2 : C4_P1;
    return target_row;
}

static int check_dir_four(const struct c4_board *b, int r, int c, int dr, int dc) {
    int p = b->cells[idx(r, c)];
    if (p == C4_EMPTY) return 0;

    for (int step = 1; step < C4_CONNECT; step++) {
        int nr = r + dr * step;
        int nc = c + dc * step;
        if (!in_bounds(nr, nc)) return 0;
        if (b->cells[idx(nr, nc)] != p) return 0;
    }
    return 1;
}

enum c4_status c4_check_status(const struct c4_board *b) {
    if (!b) return C4_ONGOING;

    /* 4 個方向：右、下、右下斜、右上斜 */
    const int dirs[4][2] = {
        {0, 1},
        {1, 0},
        {1, 1},
        {-1, 1}
    };

    for (int r = 0; r < C4_ROWS; r++) {
        for (int c = 0; c < C4_COLS; c++) {
            int cell = b->cells[idx(r, c)];
            if (cell == C4_EMPTY) continue;

            for (int d = 0; d < 4; d++) {
                if (check_dir_four(b, r, c, dirs[d][0], dirs[d][1])) {
                    return (cell == C4_P1) ? C4_WIN_P1 : C4_WIN_P2;
                }
            }
        }
    }

    if (b->moves_count >= C4_ROWS * C4_COLS) {
        return C4_DRAW;
    }

    return C4_ONGOING;
}

int c4_get(const struct c4_board *b, int row, int col) {
    if (!b || !in_bounds(row, col)) return -1;
    return b->cells[idx(row, col)];
}
