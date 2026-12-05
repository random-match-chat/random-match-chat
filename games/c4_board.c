#include "games/c4_board.h"
#include <string.h>

#ifndef C4_ROWS
#define C4_ROWS 6
#endif

#ifndef C4_COLS
#define C4_COLS 7
#endif

void c4_init(struct c4_board *b) {
    if (!b) return;
    memset(b, 0, sizeof(*b));
}

int c4_can_drop(const struct c4_board *b, int col) {
    if (!b || col < 0 || col >= C4_COLS) return 0;
    return b->cells[0][col] == 0 ? 1 : 0;
}

int c4_drop(struct c4_board *b, int col, int player) {
    if (!c4_can_drop(b, col)) return -1;
    if (player != 1 && player != 2) return -1;

    for (int r = C4_ROWS - 1; r >= 0; r--) {
        if (b->cells[r][col] == 0) {
            b->cells[r][col] = player;
            return r;
        }
    }
    return -1;
}

int c4_get(const struct c4_board *b, int row, int col) {
    if (!b || row < 0 || row >= C4_ROWS || col < 0 || col >= C4_COLS) {
        return -1;
    }
    return b->cells[row][col];
}

static int has_four_from(const struct c4_board *b, int r, int c, int dr, int dc, int p) {
    for (int k = 0; k < 4; k++) {
        int nr = r + dr * k;
        int nc = c + dc * k;
        if (nr < 0 || nr >= C4_ROWS || nc < 0 || nc >= C4_COLS) return 0;
        if (b->cells[nr][nc] != p) return 0;
    }
    return 1;
}

/* 回傳值依專案狀態定義調整：0 = 進行中, 1 = 玩家1勝, 2 = 玩家2勝, 3 = 平手 */
int c4_check_status(const struct c4_board *b) {
    if (!b) return 0;

    const int dirs[4][2] = {
        {0, 1},  /* 水平 */
        {1, 0},  /* 垂直 */
        {1, 1},  /* 右下斜線 */
        {1, -1}  /* 左下斜線 */
    };

    for (int r = 0; r < C4_ROWS; r++) {
        for (int c = 0; c < C4_COLS; c++) {
            int p = b->cells[r][c];
            if (p != 1 && p != 2) continue;
            for (int d = 0; d < 4; d++) {
                if (has_four_from(b, r, c, dirs[d][0], dirs[d][1], p)) {
                    return p;
                }
            }
        }
    }

    for (int c = 0; c < C4_COLS; c++) {
        if (c4_can_drop(b, c)) {
            return 0; /* 還有可落子位置，遊戲繼續 */
        }
    }
    return 3; /* 棋盤全滿且無人連線：平手 */
}
