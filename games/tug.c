/*
 * games/tug.c -- 拔河（Tug of War）遊戲模組
 * 介面：games/game.h（實作 extern const struct game_ops tug_ops）
 * 通則：單執行緒事件驅動、不阻塞、不碰 termios 與 fd
 */
#include "games/game.h"
#include "common/protocol.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* ===== 遊戲參數常數 ===== */
#define TUG_WIN_THRESHOLD       10      /* 繩索中心淨偏移達 ±10 格即分勝負 */
#define TUG_DURATION_MS         15000   /* 單局最長 15 秒（15000 ms） */
#define TUG_RENDER_INTERVAL_MS  200     /* 倒數計時 UI 刷新週期（200 ms） */

/* ===== 單局遊戲內部狀態 ===== */
static struct {
    int      active;        /* 1 = 進行中, 0 = 閒置 */
    uint32_t game_id;       /* 本場遊戲 id（由框架傳入） */
    int      is_host;       /* 1 = host（拉向負方向）, 0 = guest（拉向正方向） */
    int      rope_pos;      /* 繩索中心位置 [-TUG_WIN_THRESHOLD, +TUG_WIN_THRESHOLD] */
    int      my_pulls;      /* 我方累計有效拉動次數 */
    int      peer_pulls;    /* 對方累計有效拉動次數（11/30 接網路使用） */
    int64_t  start_ms;      /* 開局時間戳（CLOCK_MONOTONIC ms） */
    int64_t  deadline_ms;   /* 本局結束時間戳 */
    int64_t  next_ui_ms;    /* 下次 UI 刷新時間戳 */
} g_tug;

/* 計算「我方視角」的淨優勢格數（正值 = 我方領先，負值 = 對手領先） */
static int tug_my_advantage(void)
{
    return g_tug.is_host ? -g_tug.rope_pos : g_tug.rope_pos;
}

/* 單行刷新終端機拔河進度條（不洗版），並推進下次 UI 刷新排程 */
static void tug_render(int64_t now_ms)
{
    int64_t rem_ms = g_tug.deadline_ms - now_ms;
    if (rem_ms < 0) {
        rem_ms = 0;
    }

    int my_adv = tug_my_advantage();
    int track_len = TUG_WIN_THRESHOLD * 2 + 1; /* 21 格，索引 10 為正中央 */
    int marker = TUG_WIN_THRESHOLD - my_adv;
    if (marker < 0) {
        marker = 0;
    }
    if (marker >= track_len) {
        marker = track_len - 1;
    }

    char bar[64];
    for (int i = 0; i < track_len; i++) {
        if (i == marker) {
            bar[i] = '#';
        } else if (i == TUG_WIN_THRESHOLD) {
            bar[i] = '|';
        } else {
            bar[i] = '-';
        }
    }
    bar[track_len] = '\0';

    printf("\r[拔河] 我方 [%s] 對手 | 優勢:%+3d | 拉力:%d | 剩餘:%4.1fs (空白/Enter拉, q認輸) ",
           bar, my_adv, g_tug.my_pulls, (double)rem_ms / 1000.0);
    fflush(stdout);

    g_tug.next_ui_ms = now_ms + TUG_RENDER_INTERVAL_MS;
}

/* 正常結束結算輸出（須在呼叫 game_end() 之前呼叫） */
static void tug_print_normal_result(int my_adv, int by_timeout)
{
    printf("\n");
    if (my_adv > 0) {
        printf("[拔河結果] %s你贏了！(最終優勢 %+d，我方拉 %d 下)\n",
               by_timeout ? "時間到，" : "成功拉過終點線，",
               my_adv, g_tug.my_pulls);
    } else if (my_adv < 0) {
        printf("[拔河結果] %s你輸了！(最終優勢 %+d，我方拉 %d 下)\n",
               by_timeout ? "時間到，" : "被對手拉過終點線，",
               my_adv, g_tug.my_pulls);
    } else {
        printf("[拔河結果] 時間到，雙方平手！(我方拉 %d 下)\n", g_tug.my_pulls);
    }
    fflush(stdout);
}

/* ===== game_ops 回呼函式實作 ===== */

static void tug_on_start(const struct game_start *s)
{
    memset(&g_tug, 0, sizeof(g_tug));
    if (s == NULL) {
        return;
    }

    g_tug.active      = 1;
    g_tug.game_id     = s->game_id;
    g_tug.is_host     = s->is_host;
    g_tug.rope_pos    = 0;
    g_tug.my_pulls    = 0;
    g_tug.peer_pulls  = 0;
    g_tug.start_ms    = s->now_ms;
    g_tug.deadline_ms = s->now_ms + TUG_DURATION_MS;

    printf("\n=== 拔河開始！連按 [空白鍵] 或 [Enter] 出力，按 [q] 認輸 ===\n");
    tug_render(s->now_ms);
}

static void tug_on_stdin(const char *input, int64_t now_ms)
{
    if (!g_tug.active || input == NULL || input[0] == '\0') {
        return;
    }

    char key = input[0];

    /* raw 模式下無指令可輸入，以固定鍵 'q'/'Q' 認輸並呼叫 game_abort(GAME_ABORT_RESIGN) */
    if (key == 'q' || key == 'Q') {
        printf("\n");
        fflush(stdout);
        game_abort(GAME_ABORT_RESIGN);
        return;
    }

    /* 有效拉力鍵：空白鍵或 Enter（core 已將 '\r' 轉為 '\n'） */
    if (key == ' ' || key == '\n') {
        g_tug.my_pulls++;
        g_tug.rope_pos += (g_tug.is_host ? -1 : 1);

        int my_adv = tug_my_advantage();
        tug_render(now_ms);

        if (my_adv >= TUG_WIN_THRESHOLD) {
            tug_print_normal_result(my_adv, 0);
            game_end();
            return;
        }
    }
}

static void tug_on_peer(const char *name, const char *args, int64_t now_ms)
{
    /* 預留介面；接網路時處理 MSG_TUG_START / PULL / STATE / END */
    (void)name;
    (void)args;
    (void)now_ms;
}

static void tug_on_tick(int64_t now_ms)
{
    if (!g_tug.active) {
        return;
    }

    /* 檢查 15 秒比賽時間是否到期 */
    if (now_ms >= g_tug.deadline_ms) {
        int my_adv = tug_my_advantage();
        tug_render(g_tug.deadline_ms);
        tug_print_normal_result(my_adv, 1);
        game_end();
        return;
    }

    /* 定時刷新倒數計時顯示 */
    if (now_ms >= g_tug.next_ui_ms) {
        tug_render(now_ms);
    }
}

static int tug_next_timeout_ms(int64_t now_ms)
{
    if (!g_tug.active) {
        return -1;
    }
    if (now_ms >= g_tug.deadline_ms) {
        return 0;
    }

    int64_t next_wake = g_tug.deadline_ms;
    if (g_tug.next_ui_ms < next_wake) {
        next_wake = g_tug.next_ui_ms;
    }

    int64_t diff = next_wake - now_ms;
    if (diff <= 0) {
        return 0;
    }
    if (diff > (int64_t)INT_MAX) {
        return INT_MAX;
    }
    return (int)diff;
}

static void tug_on_end(const struct game_end *e)
{
    /* cause 為 *_ABORT 時，框架已印出勝負訊息，此處不重複輸出 */
    if (e != NULL && e->cause != GAME_END_NORMAL) {
        printf("\n");
    }
    g_tug.active = 0;
    fflush(stdout);
}

const struct game_ops tug_ops = {
    .type            = GAME_TYPE_TUG,
    .raw_input       = 1,
    .on_start        = tug_on_start,
    .on_stdin        = tug_on_stdin,
    .on_peer         = tug_on_peer,
    .on_tick         = tug_on_tick,
    .next_timeout_ms = tug_next_timeout_ms,
    .on_end          = tug_on_end,
};
