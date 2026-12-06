#ifndef C4_BOARD_H
#define C4_BOARD_H

#include <stddef.h>

#define C4_ROWS 6
#define C4_COLS 7
#define C4_CONNECT 4

enum c4_cell {
    C4_EMPTY = 0,
    C4_P1    = 1,
    C4_P2    = 2
};

enum c4_status {
    C4_ONGOING = 0,
    C4_WIN_P1  = 1,
    C4_WIN_P2  = 2,
    C4_DRAW    = 3
};

struct c4_board {
    int cells[C4_ROWS * C4_COLS];
    int current_player; /* C4_P1 或 C4_P2 */
    int moves_count;    /* 已落子數，最多 C4_ROWS * C4_COLS */
};

/* 初始化／重設棋盤，指定起始玩家（預設可傳 C4_P1） */
void c4_init(struct c4_board *b, int start_player);

/* 判斷欄位 col（0..C4_COLS-1）目前是否可落子：1 可落子，0 不可落子 */
int c4_can_drop(const struct c4_board *b, int col);

/* 在 col 落子：成功回傳實際落子的 row（0..C4_ROWS-1），失敗（無效欄、已滿或非合法玩家）回傳 -1 */
int c4_drop(struct c4_board *b, int col, int player);

/* 檢查目前棋盤狀態：進行中 / 玩家1勝 / 玩家2勝 / 平手 */
enum c4_status c4_check_status(const struct c4_board *b);

/* 取得指定座標棋子：合法回傳 C4_EMPTY / C4_P1 / C4_P2，越界回傳 -1 */
int c4_get(const struct c4_board *b, int row, int col);

#endif /* C4_BOARD_H */
