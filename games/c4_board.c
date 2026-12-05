#include "games/c4_board.h"
#include <string.h>

static int cell_idx(int row, int col) {
    return row * C4_COLS + col;
}

void c4_init(struct c4_board *b, int start_player) {
    if (!b) return;
    memset(b, 0, sizeof(*b));
    if (start_player != C4_P1 && start_player != C4_P2) {
        start_player = C4_P1;
    }
    b->current_player = start_player;
    b->moves_count = 0;
}

int c4_can_drop(const struct c4_board *b, int col) {
    if (!b || col < 0 || col >= C4_COLS) return 0;
    return b->cells[cell_idx(0, col)] == C4_EMPTY ? 1 : 0;
}

int c4_drop(struct c4_board *b, int col, int player) {
    if (!b || !c4_can_drop(b, col)) return -1;
    if (player != C4_P1 && player != C4_P2) return -1;

    for (int r = C4_ROWS - 1; r >= 0; r--) {
        int idx = cell_idx(r, col);
        if (b->cells[idx] == C4_EMPTY) {
            b->cells[idx] = player;
            b->moves_count++;
            if (b->current_player == C4_P1 || b->current_player == C4_P2) {
                b->current_player = (player == C4_P1) ? C4_P2 : C4_P1;
            }
            return r;
        }
    }
    return -1;
}

int c4_get(const struct c4_board *b, int row, int col) {
    if (!b || row < 0 || row >= C4_ROWS || col < 0 || col >= C4_COLS) {
        return -1;
    }
    return b->cells[cell_idx(row, col)];
}

static int has_four_from(const struct c4_board *b, int r, int c, int dr, int dc, int p) {
    for (int k = 0; k < C4_CONNECT; k++) {
        int nr = r + dr * k;
        int nc = c + dc * k;
        if (nr < 0 || nr >= C4_ROWS || nc < 0 || nc >= C4_COLS) return 0;
        if (b->cells[cell_idx(nr, nc)] != p) return 0;
    }
    return 1;
}

enum c4_status c4_check_status(const struct c4_board *b) {
    if (!b) return C4_ONGOING;

    const int dirs[4][2] = {
        {0, 1},  /* 水平 */
        {1, 0},  /* 垂直 */
        {1, 1},  /* 右下斜線 */
        {1, -1}  /* 左下斜線 */
    };

    for (int r = 0; r < C4_ROWS; r++) {
        for (int c = 0; c < C4_COLS; c++) {
            int p = b->cells[cell_idx(r, c)];
            if (p != C4_P1 && p != C4_P2) continue;
            for (int d = 0; d < 4; d++) {
                if (has_four_from(b, r, c, dirs[d][0], dirs[d][1], p)) {
                    return (p == C4_P1) ? C4_WIN_P1 : C4_WIN_P2;
                }
            }
        }
    }

    for (int c = 0; c < C4_COLS; c++) {
        if (c4_can_drop(b, c)) {
            return C4_ONGOING;
        }
    }
    return C4_DRAW;
}
