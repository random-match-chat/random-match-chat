#include "games/c4_board.h"
#include <assert.h>
#include <stdio.h>

static void test_horizontal_win(void) {
    struct c4_board b;
    c4_init(&b);
    for (int c = 0; c < 4; c++) {
        int r = c4_drop(&b, c, 1);
        assert(r == 5);
    }
    assert(c4_check_status(&b) == 1);
}

static void test_vertical_win(void) {
    struct c4_board b;
    c4_init(&b);
    for (int i = 0; i < 4; i++) {
        int r = c4_drop(&b, 2, 2);
        assert(r == 5 - i);
    }
    assert(c4_check_status(&b) == 2);
}

static void test_diagonal_win_and_full_column(void) {
    struct c4_board b;
    c4_init(&b);

    /* 建立 (5,0)-(4,1)-(3,2)-(2,3) 斜線 */
    assert(c4_drop(&b, 0, 1) == 5);

    assert(c4_drop(&b, 1, 2) == 5);
    assert(c4_drop(&b, 1, 1) == 4);

    assert(c4_drop(&b, 2, 2) == 5);
    assert(c4_drop(&b, 2, 2) == 4);
    assert(c4_drop(&b, 2, 1) == 3);

    assert(c4_drop(&b, 3, 2) == 5);
    assert(c4_drop(&b, 3, 2) == 4);
    assert(c4_drop(&b, 3, 2) == 3);
    assert(c4_drop(&b, 3, 1) == 2);

    assert(c4_check_status(&b) == 1);

    /* 測單欄塞滿後不可再落子 */
    struct c4_board full_col;
    c4_init(&full_col);
    for (int i = 0; i < 6; i++) {
        assert(c4_can_drop(&full_col, 0) == 1);
        assert(c4_drop(&full_col, 0, (i % 2) + 1) == 5 - i);
    }
    assert(c4_can_drop(&full_col, 0) == 0);
    assert(c4_drop(&full_col, 0, 1) < 0);
}

int main(void) {
    test_horizontal_win();
    test_vertical_win();
    test_diagonal_win_and_full_column();
    printf("test_c4 passed!\n");
    return 0;
}
