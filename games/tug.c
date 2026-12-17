/*
 * games/tug.c -- 拔河（Tug of War）P2P 網路對戰完整版
 * 介面：games/game.h（實作 extern const struct game_ops tug_ops）
 * 通則：單執行緒事件驅動、不阻塞、不碰 termios 與 fd
 */
#include "games/game.h"
#include "client/core.h"
#include "common/protocol.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ===== 遊戲參數與保護常數 ===== */
#define TUG_WIN_THRESHOLD           10      /* 繩索中心淨偏移達 ±10 格即分勝負 */
#define TUG_DURATION_MS             15000   /* 單局最長 15 秒（15000 ms） */
#define TUG_RENDER_INTERVAL_MS      200     /* 倒數計時 UI 刷新與狀態同步週期 */
#define TUG_MIN_PULL_INTERVAL_MS    40      /* 最小有效拉動間隔 40ms（每秒上限 25 下） */
#define TUG_MAX_BURST_PULLS         4       /* 允許的網路抖動/初始突發寬限次數 */
#define TUG_CLOCK_DRIFT_MS          1000    /* 雙端允許的最大時鐘/傳輸偏差 */
#define TUG_GUEST_GRACE_MS          1500    /* Guest 等待 Host 結算的寬限緩衝時間 */

/* ===== 單局遊戲內部狀態 ===== */
static struct {
    int      active;            /* 1 = 進行中, 0 = 閒置 */
    uint32_t game_id;           /* 本場遊戲 id（由框架傳入） */
    int      is_host;           /* 1 = host（拉向負方向）, 0 = guest（拉向正方向） */
    int      started_synced;    /* Guest 是否已收到 TUG_START */
    int      rope_pos;          /* 繩索位置 [-TUG_WIN_THRESHOLD, +TUG_WIN_THRESHOLD] */
    int      host_pulls;        /* Host 累計有效拉動次數 */
    int      guest_pulls;       /* Guest 累計有效拉動次數 */
    uint32_t local_seq;         /* 本地已發出的 TUG_PULL 序號 */
    uint32_t peer_seq;          /* 已接收的對方最後一筆 TUG_PULL 序號 */
    int64_t  last_local_pull_ms;/* 本地前一次有效拉動時間戳 */
    int64_t  start_ms;          /* 開局時間戳（CLOCK_MONOTONIC ms） */
    int64_t  deadline_ms;       /* 本局結束時間戳 */
    int64_t  next_ui_ms;        /* 下次 UI 刷新時間戳 */
} g_tug;

/* 計算「我方視角」的淨優勢格數（正值 = 我方領先，負值 = 對手領先） */
static int tug_my_advantage(void)
{
    return g_tug.is_host ? -g_tug.rope_pos : g_tug.rope_pos;
}

static int tug_my_pulls(void)
{
    return g_tug.is_host ? g_tug.host_pulls : g_tug.guest_pulls;
}

static int tug_peer_pulls(void)
{
    return g_tug.is_host ? g_tug.guest_pulls : g_tug.host_pulls;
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

    printf("\r[拔河] 我方 [%s] 對手 | 優勢:%+3d | 我:%d 對:%d | 剩餘:%4.1fs (空白/Enter拉, q認輸) ",
           bar, my_adv, tug_my_pulls(), tug_peer_pulls(), (double)rem_ms / 1000.0);
    fflush(stdout);

    g_tug.next_ui_ms = now_ms + TUG_RENDER_INTERVAL_MS;
}

/* 中止遊戲前先換行，避免框架印出的中止訊息接在進度條同一行 */
static void tug_abort_clean(const char *reason)
{
    printf("\n");
    fflush(stdout);
    game_abort(reason);
}

static void tug_timeout_clean(int loser_is_host)
{
    printf("\n");
    fflush(stdout);
    game_timeout(loser_is_host);
}

/* 正常結束結算輸出（須在呼叫 game_end() 之前呼叫） */
static void tug_print_normal_result(int my_adv, int by_timeout)
{
    printf("\n");
    if (my_adv > 0) {
        printf("[拔河結果] %s你贏了！(最終優勢 %+d，我方 %d 下 vs 對手 %d 下)\n",
               by_timeout ? "時間到，" : "成功拉過終點線，",
               my_adv, tug_my_pulls(), tug_peer_pulls());
    } else if (my_adv < 0) {
        printf("[拔河結果] %s你輸了！(最終優勢 %+d，我方 %d 下 vs 對手 %d 下)\n",
               by_timeout ? "時間到，" : "被對手拉過終點線，",
               my_adv, tug_my_pulls(), tug_peer_pulls());
    } else {
        printf("[拔河結果] 時間到，雙方平手！(我方 %d 下 vs 對手 %d 下)\n",
               tug_my_pulls(), tug_peer_pulls());
    }
    fflush(stdout);
}

/* Host 廣播目前權威狀態給 Guest */
static int tug_host_send_state(int64_t now_ms)
{
    int64_t rem_ms = g_tug.deadline_ms - now_ms;
    if (rem_ms < 0) {
        rem_ms = 0;
    }
    return peer_send("%s %u %d %d %d %lld",
                     MSG_TUG_STATE, g_tug.game_id,
                     g_tug.rope_pos, g_tug.host_pulls, g_tug.guest_pulls,
                     (long long)rem_ms);
}

/* Host 判定並廣播最終正常結束 */
static void tug_host_finish_normal(int by_timeout)
{
    int my_adv = tug_my_advantage();
    if (peer_send("%s %u %d %d %d %d",
                  MSG_TUG_END, g_tug.game_id,
                  g_tug.rope_pos, g_tug.host_pulls, g_tug.guest_pulls,
                  by_timeout ? 1 : 0) < 0) {
        tug_abort_clean(GAME_ABORT_ERROR);
        return;
    }
    tug_print_normal_result(my_adv, by_timeout);
    game_end();
}

/* ===== 嚴格單一空白欄位解析工具（拒絕 Tab, 多重空白與前後空白） ===== */
static int read_token(const char **p, char *buf, size_t cap)
{
    if (p == NULL || *p == NULL || cap == 0) {
        return 0;
    }
    const char *s = *p;
    size_t len = 0;
    while (s[len] != '\0' && s[len] != ' ') {
        unsigned char c = (unsigned char)s[len];
        if (c <= 0x20 || c == 0x7f || len + 1 >= cap) {
            return 0;
        }
        buf[len] = s[len];
        len++;
    }
    if (len == 0) {
        return 0;
    }
    buf[len] = '\0';
    *p = s + len;
    return 1;
}

static int expect_space(const char **p)
{
    if (p == NULL || *p == NULL || **p != ' ') {
        return 0;
    }
    (*p)++;
    return 1;
}

static int parse_strict_int(const char *tok, int min_v, int max_v, int *out)
{
    if (tok == NULL || tok[0] == '\0') {
        return 0;
    }
    char *end = NULL;
    long v = strtol(tok, &end, 10);
    if (*end != '\0' || v < (long)min_v || v > (long)max_v) {
        return 0;
    }
    *out = (int)v;
    return 1;
}

static int parse_strict_u32(const char *tok, uint32_t min_v, uint32_t max_v, uint32_t *out)
{
    if (tok == NULL || tok[0] == '\0' || tok[0] == '-') {
        return 0;
    }
    char *end = NULL;
    unsigned long v = strtoul(tok, &end, 10);
    if (*end != '\0' || v < (unsigned long)min_v || v > (unsigned long)max_v) {
        return 0;
    }
    *out = (uint32_t)v;
    return 1;
}

/* ===== game_ops 回呼函式實作 ===== */

static void tug_on_start(const struct game_start *s)
{
    memset(&g_tug, 0, sizeof(g_tug));
    if (s == NULL) {
        return;
    }

    g_tug.active             = 1;
    g_tug.game_id            = s->game_id;
    g_tug.is_host            = s->is_host;
    g_tug.started_synced     = s->is_host ? 1 : 0;
    g_tug.rope_pos           = 0;
    g_tug.host_pulls         = 0;
    g_tug.guest_pulls        = 0;
    g_tug.local_seq          = 0;
    g_tug.peer_seq           = 0;
    g_tug.last_local_pull_ms = s->now_ms - TUG_MIN_PULL_INTERVAL_MS;
    g_tug.start_ms           = s->now_ms;
    g_tug.deadline_ms        = s->now_ms + TUG_DURATION_MS;
    g_tug.next_ui_ms         = s->now_ms + TUG_RENDER_INTERVAL_MS;

    printf("\n=== 拔河開始！連按 [空白鍵] 或 [Enter] 出力，按 [q] 認輸 ===\n");
    //tug_render(s->now_ms);
    fflush(stdout);

    /* 由 Host 端發送開局同步封包 TUG_START */
    if (g_tug.is_host) {
        if (peer_send("%s %u %d %d", MSG_TUG_START, g_tug.game_id,
                      TUG_DURATION_MS, TUG_WIN_THRESHOLD) < 0) {
            tug_abort_clean(GAME_ABORT_ERROR);
            return;
        }
    }
}

static void tug_on_stdin(const char *input, int64_t now_ms)
{
    if (!g_tug.active || input == NULL || input[0] == '\0') {
        return;
    }

    char key = input[0];

    /* raw 模式下無指令可輸入，以固定鍵 'q'/'Q' 認輸並呼叫 game_abort(GAME_ABORT_RESIGN) */
    if (key == 'q' || key == 'Q') {
        tug_abort_clean(GAME_ABORT_RESIGN);
        return;
    }

    /* 有效拉力鍵：空白鍵或 Enter（core 已將 '\r' 轉為 '\n'） */
    if (key == ' ' || key == '\n') {
        /* 最小間隔節流，防止非正常連點器灌爆網路 */
        if (now_ms - g_tug.last_local_pull_ms < TUG_MIN_PULL_INTERVAL_MS) {
            return;
        }
        g_tug.last_local_pull_ms = now_ms;
        g_tug.local_seq++;

        if (g_tug.is_host) {
            g_tug.host_pulls++;
            g_tug.rope_pos--;
        } else {
            /* Guest 樂觀本地更新，並送出 TUG_PULL 由 Host 權威裁決 */
            g_tug.guest_pulls++;
            if (g_tug.rope_pos < TUG_WIN_THRESHOLD) {
                g_tug.rope_pos++;
            }
        }

        if (peer_send("%s %u %u", MSG_TUG_PULL, g_tug.game_id, g_tug.local_seq) < 0) {
            tug_abort_clean(GAME_ABORT_ERROR);
            return;
        }

        tug_render(now_ms);

        /* Host 端檢查是否拉過終點線，否則同步最新狀態給 Guest */
        if (g_tug.is_host) {
            if (g_tug.rope_pos <= -TUG_WIN_THRESHOLD) {
                tug_host_finish_normal(0);
                return;
            }
            if (tug_host_send_state(now_ms) < 0) {
                tug_abort_clean(GAME_ABORT_ERROR);
                return;
            }
        }
    }
}

static void tug_on_peer(const char *name, const char *args, int64_t now_ms)
{
    if (!g_tug.active || name == NULL || args == NULL) {
        return;
    }

    const char *p = args;

    if (strcmp(name, MSG_TUG_START) == 0) {
        /* 只有 Guest 應收到 TUG_START，且一場僅允許一次 */
        if (g_tug.is_host || g_tug.started_synced) {
            tug_abort_clean(GAME_ABORT_VIOLATION);
            return;
        }
        char f1[32], f2[32];
        int dur = 0, thresh = 0;
        if (!read_token(&p, f1, sizeof(f1)) ||
            !expect_space(&p) ||
            !read_token(&p, f2, sizeof(f2)) ||
            *p != '\0' ||
            !parse_strict_int(f1, 1000, 120000, &dur) ||
            !parse_strict_int(f2, 1, 100, &thresh) ||
            dur != TUG_DURATION_MS || thresh != TUG_WIN_THRESHOLD) {
            tug_abort_clean(GAME_ABORT_VIOLATION);
            return;
        }
        g_tug.started_synced = 1;
        g_tug.start_ms       = now_ms;
        g_tug.deadline_ms    = now_ms + dur;
        tug_render(now_ms);
        return;
    }

    if (strcmp(name, MSG_TUG_PULL) == 0) {
        if (!g_tug.is_host && !g_tug.started_synced) { tug_abort_clean(GAME_ABORT_VIOLATION); return; }
        char f1[32];
        uint32_t seq = 0;
        if (!read_token(&p, f1, sizeof(f1)) ||
            *p != '\0' ||
            !parse_strict_u32(f1, 1, UINT32_MAX, &seq)) {
            tug_abort_clean(GAME_ABORT_VIOLATION);
            return;
        }
        /* 序號必須嚴格遞增（防重放與亂序） */
        if (seq <= g_tug.peer_seq) {
            tug_abort_clean(GAME_ABORT_VIOLATION);
            return;
        }
        /* 基於開局時間窗口的累積上限檢查（免疫 TCP 黏包，仍可抓出連點外掛） */
        int64_t elapsed_ms = now_ms - g_tug.start_ms;
        if (elapsed_ms < 0) {
            elapsed_ms = 0;
        }
        int64_t max_allowed = (elapsed_ms / TUG_MIN_PULL_INTERVAL_MS) + TUG_MAX_BURST_PULLS;
        if ((int64_t)tug_peer_pulls() >= max_allowed) {
            tug_abort_clean(GAME_ABORT_VIOLATION);
            return;
        }
        g_tug.peer_seq = seq;

        if (g_tug.is_host) {
            /* Host 權威計入 Guest 拉力並更新繩索位置 */
            g_tug.guest_pulls++;
            g_tug.rope_pos++;
            tug_render(now_ms);

            if (g_tug.rope_pos >= TUG_WIN_THRESHOLD) {
                tug_host_finish_normal(0);
                return;
            }
            if (tug_host_send_state(now_ms) < 0) {
                tug_abort_clean(GAME_ABORT_ERROR);
                return;
            }
        } else {
            /* Guest 收到 Host 拉力提示即時更新畫面（後續會被 TUG_STATE 校準） */
            g_tug.host_pulls++;
            if (g_tug.rope_pos > -TUG_WIN_THRESHOLD) {
                g_tug.rope_pos--;
            }
            tug_render(now_ms);
        }
        return;
    }

    if (strcmp(name, MSG_TUG_STATE) == 0) {
        if (!g_tug.is_host && !g_tug.started_synced) { tug_abort_clean(GAME_ABORT_VIOLATION); return; }
        /* 只有 Guest 應接收 Host 廣播的 TUG_STATE */
        if (g_tug.is_host) {
            tug_abort_clean(GAME_ABORT_VIOLATION);
            return;
        }
        char f1[32], f2[32], f3[32], f4[32];
        int pos = 0, hp = 0, gp = 0, rem = 0;
        if (!read_token(&p, f1, sizeof(f1)) || !expect_space(&p) ||
            !read_token(&p, f2, sizeof(f2)) || !expect_space(&p) ||
            !read_token(&p, f3, sizeof(f3)) || !expect_space(&p) ||
            !read_token(&p, f4, sizeof(f4)) || *p != '\0' ||
            !parse_strict_int(f1, -TUG_WIN_THRESHOLD, TUG_WIN_THRESHOLD, &pos) ||
            !parse_strict_int(f2, 0, 100000, &hp) ||
            !parse_strict_int(f3, 0, 100000, &gp) ||
            !parse_strict_int(f4, 0, TUG_DURATION_MS, &rem) ||
            pos != (gp - hp)) {
            tug_abort_clean(GAME_ABORT_VIOLATION);
            return;
        }
        /* 防惡意 Host 透過偽造 rem 無限延長比賽時間 */
        int64_t new_deadline = now_ms + rem;
        int64_t max_deadline = g_tug.start_ms + TUG_DURATION_MS + TUG_CLOCK_DRIFT_MS;
        if (new_deadline > max_deadline) {
            tug_abort_clean(GAME_ABORT_VIOLATION);
            return;
        }
        g_tug.rope_pos    = pos;
        g_tug.host_pulls  = hp;
        g_tug.guest_pulls = gp;
        g_tug.deadline_ms = new_deadline;
        tug_render(now_ms);
        return;
    }

    if (strcmp(name, MSG_TUG_END) == 0) {
        if (!g_tug.is_host && !g_tug.started_synced) { tug_abort_clean(GAME_ABORT_VIOLATION); return; }
        /* 只有 Guest 應接收 Host 廣播的 TUG_END */
        if (g_tug.is_host) {
            tug_abort_clean(GAME_ABORT_VIOLATION);
            return;
        }
        char f1[32], f2[32], f3[32], f4[32];
        int pos = 0, hp = 0, gp = 0, by_to = 0;
        if (!read_token(&p, f1, sizeof(f1)) || !expect_space(&p) ||
            !read_token(&p, f2, sizeof(f2)) || !expect_space(&p) ||
            !read_token(&p, f3, sizeof(f3)) || !expect_space(&p) ||
            !read_token(&p, f4, sizeof(f4)) || *p != '\0' ||
            !parse_strict_int(f1, -TUG_WIN_THRESHOLD, TUG_WIN_THRESHOLD, &pos) ||
            !parse_strict_int(f2, 0, 100000, &hp) ||
            !parse_strict_int(f3, 0, 100000, &gp) ||
            !parse_strict_int(f4, 0, 1, &by_to) ||
            pos != (gp - hp) ||
            (!by_to && pos != -TUG_WIN_THRESHOLD && pos != TUG_WIN_THRESHOLD)) {
            tug_abort_clean(GAME_ABORT_VIOLATION);
            return;
        }
        g_tug.rope_pos    = pos;
        g_tug.host_pulls  = hp;
        g_tug.guest_pulls = gp;
        tug_render(g_tug.deadline_ms);
        tug_print_normal_result(tug_my_advantage(), by_to);
        game_end();
        return;
    }

    /* 未知的 TUG_* 訊息名稱 */
    tug_abort_clean(GAME_ABORT_VIOLATION);
}

static void tug_on_tick(int64_t now_ms)
{
    if (!g_tug.active) {
        return;
    }

    if (g_tug.is_host) {
        /* Host 端：15 秒到期由 Host 權威判定勝負並發送 TUG_END */
        if (now_ms >= g_tug.deadline_ms) {
            tug_render(g_tug.deadline_ms);
            tug_host_finish_normal(1);
            return;
        }
        /* 定時刷新倒數畫面並定期同步狀態給 Guest */
        if (now_ms >= g_tug.next_ui_ms) {
            tug_render(now_ms);
            if (tug_host_send_state(now_ms) < 0) {
                tug_abort_clean(GAME_ABORT_ERROR);
                return;
            }
        }
    } else {
        /* Guest 端：若超過 deadline + 1500ms 仍未收到 Host 的 TUG_END，判定 Host 逾時 */
        if (now_ms >= g_tug.deadline_ms + TUG_GUEST_GRACE_MS) {
            tug_timeout_clean(1); /* 1 = loser_is_host */
            return;
        }
        if (now_ms >= g_tug.next_ui_ms) {
            tug_render(now_ms);
        }
    }
}

static int tug_next_timeout_ms(int64_t now_ms)
{
    if (!g_tug.active) {
        return -1;
    }

    int64_t hard_deadline = g_tug.is_host
        ? g_tug.deadline_ms
        : (g_tug.deadline_ms + TUG_GUEST_GRACE_MS);

    if (now_ms >= hard_deadline) {
        return 0;
    }

    int64_t next_wake = hard_deadline;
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
