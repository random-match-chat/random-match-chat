/*
 * test/test_match.c -- match_pick 的單元測試
 *
 * 編譯與執行：make test_match
 * 只測 server/match.c（純函式），不需要 server 或網路。
 */
#include <stdio.h>
#include <string.h>
#include "server/match.h"

static int g_checks, g_fails;

#define CHECK(cond) do {                                                \
        g_checks++;                                                     \
        if (!(cond)) {                                                  \
            g_fails++;                                                  \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

/* 標籤 bit */
#define T0 (1u << 0)
#define T1 (1u << 1)
#define T2 (1u << 2)
#define T3 (1u << 3)

#define M  MATCH_MIN_COMMON

static struct match_cand C(uint32_t tags, uint64_t seq, int min_common)
{
    struct match_cand c = { .tags = tags, .seq = seq, .min_common = min_common };
    return c;
}

/* 檢查選到的是 seq 為 sa、sb 的兩人，且 first 是 seq 較小的一方 */
static void expect_pair(const struct match_cand cand[], int n,
                        match_can_pair_fn fn, void *ctx,
                        uint64_t sa, uint64_t sb)
{
    struct pair p = { -1, -1 };
    int r = match_pick(cand, n, fn, ctx, &p);
    CHECK(r == 1);
    if (r != 1)
        return;
    CHECK(p.first >= 0 && p.first < n);
    CHECK(p.second >= 0 && p.second < n);
    CHECK(p.first != p.second);
    if (p.first < 0 || p.first >= n || p.second < 0 || p.second >= n)
        return;
    uint64_t lo = sa < sb ? sa : sb, hi = sa < sb ? sb : sa;
    CHECK(cand[p.first].seq == lo);
    CHECK(cand[p.second].seq == hi);
}

static void expect_none(const struct match_cand cand[], int n,
                        match_can_pair_fn fn, void *ctx)
{
    struct pair p = { 77, 88 };
    CHECK(match_pick(cand, n, fn, ctx, &p) == 0);
    CHECK(p.first == 77 && p.second == 88);     /* 沒配到時 out 不變 */
}

/* 把 cand[] 倒過來再測一次：選到的人（以 seq 識別）要相同 */
static void expect_pair_both_orders(const struct match_cand cand[], int n,
                                    uint64_t sa, uint64_t sb)
{
    struct match_cand rev[16];
    expect_pair(cand, n, NULL, NULL, sa, sb);
    for (int i = 0; i < n; i++)
        rev[i] = cand[n - 1 - i];
    expect_pair(rev, n, NULL, NULL, sa, sb);
}

/* ---- can_pair 範例 ---- */

/* 禁止 index 0 與 1 配對 */
static int no_01(void *ctx, int i, int j)
{
    (void)ctx;
    return !((i == 0 && j == 1) || (i == 1 && j == 0));
}

/* ctx 指向一個 index：禁止它和任何人配對 */
static int block_one(void *ctx, int i, int j)
{
    int b = *(int *)ctx;
    return i != b && j != b;
}

/* ---- 原本行為（min_common 都是預設值）---- */

static void test_too_few(void)
{
    struct match_cand c[1] = { C(T0, 1, M) };
    expect_none(c, 0, NULL, NULL);
    expect_none(c, 1, NULL, NULL);
}

static void test_null_args(void)
{
    struct match_cand c[2] = { C(T0, 1, M), C(T0, 2, M) };
    struct pair p;
    CHECK(match_pick(NULL, 2, NULL, NULL, &p) == 0);
    CHECK(match_pick(c, 2, NULL, NULL, NULL) == 0);
}

static void test_two_no_common(void)
{
    struct match_cand c[2] = { C(T0, 1, M), C(T1, 2, M) };
    expect_none(c, 2, NULL, NULL);
}

static void test_two_zero_tags(void)
{
    struct match_cand c[2] = { C(0, 1, M), C(0, 2, M) };
    expect_none(c, 2, NULL, NULL);
}

static void test_two_common(void)
{
    struct match_cand c[2] = { C(T0 | T1, 5, M), C(T1, 3, M) };
    expect_pair_both_orders(c, 2, 3, 5);
}

static void test_oldest_is_A(void)
{
    /* seq 1 和 2、3 都有共同標籤；2 和 3 共同標籤更多，但 A 是等最久的 1 */
    struct match_cand c[3] = {
        C(T0 | T1, 2, M), C(T0 | T1, 3, M), C(T0, 1, M),
    };
    struct pair p;
    CHECK(match_pick(c, 3, NULL, NULL, &p) == 1);
    CHECK(c[p.first].seq == 1);
    CHECK(c[p.second].seq == 2);        /* 1 的兩個對象同分，選等比較久的 2 */
}

static void test_most_common_partner(void)
{
    /* A = seq 1；對象 seq 2 共同 1 個、seq 3 共同 2 個 → 選 3 */
    struct match_cand c[3] = {
        C(T0 | T1, 1, M), C(T0, 2, M), C(T0 | T1, 3, M),
    };
    expect_pair_both_orders(c, 3, 1, 3);
}

static void test_tie_picks_older(void)
{
    struct match_cand c[4] = {
        C(T0, 1, M), C(T0, 9, M), C(T0, 4, M), C(T0, 7, M),
    };
    expect_pair_both_orders(c, 4, 1, 4);
}

static void test_oldest_without_partner(void)
{
    /* seq 1 跟誰都沒有共同標籤 → 改由 seq 2 當 A */
    struct match_cand c[3] = { C(T3, 1, M), C(T0, 2, M), C(T0, 3, M) };
    expect_pair_both_orders(c, 3, 2, 3);
}

static void test_can_pair_blocks_best(void)
{
    /* index 0（seq 1）的最佳對象是 index 1（共同 2 個），被擋 → 改配 index 2 */
    struct match_cand c[3] = {
        C(T0 | T1, 1, M), C(T0 | T1, 2, M), C(T0, 3, M),
    };
    expect_pair(c, 3, no_01, NULL, 1, 3);
}

static void test_can_pair_blocks_all_of_A(void)
{
    /* 等最久的 index 0 被擋掉所有對象 → 由下一個人當 A */
    struct match_cand c[3] = { C(T0, 1, M), C(T0, 2, M), C(T0, 3, M) };
    int b = 0;
    expect_pair(c, 3, block_one, &b, 2, 3);
}

static void test_can_pair_blocks_everything(void)
{
    struct match_cand c[2] = { C(T0, 1, M), C(T0, 2, M) };
    expect_none(c, 2, no_01, NULL);
}

/* ---- min_common（放寬）---- */

static void test_both_relaxed_no_common(void)
{
    struct match_cand c[2] = { C(T0, 1, 0), C(T1, 2, 0) };
    expect_pair_both_orders(c, 2, 1, 2);
}

static void test_both_relaxed_zero_tags(void)
{
    struct match_cand c[2] = { C(0, 1, 0), C(0, 2, 0) };
    expect_pair_both_orders(c, 2, 1, 2);
}

static void test_one_relaxed_uses_smaller(void)
{
    /* 只有一方放寬就夠：門檻取兩人中較小的 */
    struct match_cand a[2] = { C(T0, 1, 0), C(T1, 2, M) };
    expect_pair_both_orders(a, 2, 1, 2);
    struct match_cand b[2] = { C(T0, 1, M), C(T1, 2, 0) };
    expect_pair_both_orders(b, 2, 1, 2);
}

static void test_relaxed_still_prefers_common(void)
{
    /* A（seq 1）已放寬，對象 seq 2 無共同、seq 3 共同 1 個 → 仍選 seq 3 */
    struct match_cand c[3] = { C(T0, 1, 0), C(T1, 2, M), C(T0, 3, M) };
    expect_pair_both_orders(c, 3, 1, 3);
}

static void test_relaxed_tie_picks_older(void)
{
    /* A 已放寬，兩個對象都沒有共同標籤 → 選等比較久的 */
    struct match_cand c[3] = { C(T0, 1, 0), C(T1, 5, M), C(T2, 3, M) };
    expect_pair_both_orders(c, 3, 1, 3);
}

static void test_relaxed_oldest_takes_newcomer(void)
{
    /* 已知副作用（目前的行為）：放寬的 seq 1 會配走新進者 seq 2，
     * 即使 seq 2 和 seq 3 彼此有共同標籤。 */
    struct match_cand c[3] = { C(T3, 1, 0), C(T0, 2, M), C(T0, 3, M) };
    expect_pair_both_orders(c, 3, 1, 2);
}

static void test_unrelaxed_pair_before_relaxed_younger(void)
{
    /* seq 3 已放寬，所以 seq 1 也可以配 seq 3（門檻取較小的 0）；
     * 但 seq 1 和 seq 2 有共同標籤，A 仍選共同標籤多的 seq 2 */
    struct match_cand c[3] = { C(T0, 1, M), C(T0, 2, M), C(T1, 3, 0) };
    expect_pair_both_orders(c, 3, 1, 2);
}

static void test_threshold_is_symmetric(void)
{
    /* 門檻看兩人，不只看當 A 的那一方：seq 1 沒放寬，但 seq 2、3 已放寬，
     * 所以 seq 1 有對象、仍是 A；兩個對象都沒有共同標籤 → 選等比較久的 seq 2 */
    struct match_cand c[3] = { C(T0, 1, M), C(T1, 2, 0), C(T1, 3, 0) };
    expect_pair_both_orders(c, 3, 1, 2);
}

static void test_relaxed_blocked_by_can_pair(void)
{
    /* 放寬只影響條件 (a)，can_pair 仍然要成立 */
    struct match_cand c[2] = { C(T0, 1, 0), C(T1, 2, 0) };
    expect_none(c, 2, no_01, NULL);
}

static void test_higher_threshold(void)
{
    /* min_common 不只 0／1：門檻 2 時只有 1 個共同標籤不夠 */
    struct match_cand a[2] = { C(T0 | T1, 1, 2), C(T0 | T2, 2, 2) };
    expect_none(a, 2, NULL, NULL);
    struct match_cand b[2] = { C(T0 | T1, 1, 2), C(T0 | T1, 2, 2) };
    expect_pair(b, 2, NULL, NULL, 1, 2);
}

static void test_cand_unchanged(void)
{
    struct match_cand c[3] = { C(T0, 1, 0), C(T1, 2, M), C(T0, 3, M) };
    struct match_cand copy[3];
    memcpy(copy, c, sizeof c);
    struct pair p;
    match_pick(c, 3, NULL, NULL, &p);
    CHECK(memcmp(copy, c, sizeof c) == 0);
}

int main(void)
{
    test_too_few();
    test_null_args();
    test_two_no_common();
    test_two_zero_tags();
    test_two_common();
    test_oldest_is_A();
    test_most_common_partner();
    test_tie_picks_older();
    test_oldest_without_partner();
    test_can_pair_blocks_best();
    test_can_pair_blocks_all_of_A();
    test_can_pair_blocks_everything();
    test_both_relaxed_no_common();
    test_both_relaxed_zero_tags();
    test_one_relaxed_uses_smaller();
    test_relaxed_still_prefers_common();
    test_relaxed_tie_picks_older();
    test_relaxed_oldest_takes_newcomer();
    test_unrelaxed_pair_before_relaxed_younger();
    test_threshold_is_symmetric();
    test_relaxed_blocked_by_can_pair();
    test_higher_threshold();
    test_cand_unchanged();

    printf("test_match: %d checks, %d failed\n", g_checks, g_fails);
    return g_fails ? 1 : 0;
}
