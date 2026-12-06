#include "games/c4_board.h"
#include <assert.h>
#include <stdio.h>

static void test_horizontal_win(void) {
    struct c4_board b;
    c4_init(&b, C4_P1);
    for (int c = 0; c < 4; c++) {
        int r = c4_drop(&b, c, C4_P1);
        assert(r == C4_ROWS - 1);
    }
    assert(c4_check_status(&b) == C4_WIN_P1);
}

static void test_vertical_win(void) {
    struct c4_board b;
    c4_init(&b, C4_P2);
    for (int i = 0; i < 4; i++) {
        int r = c4_drop(&b, 2, C4_P2);
        assert(r == C4_ROWS - 1 - i);
    }
    assert(c4_check_status(&b) == C4_WIN_P2);
}

static void test_diagonal_win_and_full_column(void) {
    struct c4_board b;
    c4_init(&b, C4_P1);

    assert(c4_drop(&b, 0, C4_P1) == 5);

    assert(c4_drop(&b, 1, C4_P2) == 5);
    assert(c4_drop(&b, 1, C4_P1) == 4);

    assert(c4_drop(&b, 2, C4_P2) == 5);
    assert(c4_drop(&b, 2, C4_P2) == 4);
    assert(c4_drop(&b, 2, C4_P1) == 3);

    assert(c4_drop(&b, 3, C4_P2) == 5);
    assert(c4_drop(&b, 3, C4_P2) == 4);
    assert(c4_drop(&b, 3, C4_P2) == 3);
    assert(c4_drop(&b, 3, C4_P1) == 2);

    assert(c4_check_status(&b) == C4_WIN_P1);

    struct c4_board full_col;
    c4_init(&full_col, C4_P1);
    for (int i = 0; i < C4_ROWS; i++) {
        assert(c4_can_drop(&full_col, 0) == 1);
        int p = (i % 2 == 0) ? C4_P1 : C4_P2;
        assert(c4_drop(&full_col, 0, p) == C4_ROWS - 1 - i);
    }
    assert(c4_can_drop(&full_col, 0) == 0);
    assert(c4_drop(&full_col, 0, C4_P1) < 0);
}

int main(void) {
    test_horizontal_win();
    test_vertical_win();
    test_diagonal_win_and_full_column();
    printf("test_c4 passed!\n");
    return 0;
}
