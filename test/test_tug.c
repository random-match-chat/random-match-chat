#define _POSIX_C_SOURCE 200809L

#include "games/game.h"
#include "client/core.h"
#include "common/linebuf.h"

#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_checks = 0;
static int g_failures = 0;

#define QA_CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_failures++; \
        fprintf(stderr, "  [FAIL] line %d: %s\n", __LINE__, #cond); \
    } \
} while (0)

#define RUN_CASE(fn, title) do { \
    int c0 = g_checks; \
    int f0 = g_failures; \
    fn(); \
    if (g_failures == f0) { \
        fprintf(stderr, "[ OK ] %-42s (%d checks)\n", title, g_checks - c0); \
    } else { \
        fprintf(stderr, "[FAIL] %-42s (%d failed)\n", title, g_failures - f0); \
    } \
} while (0)

static int g_sock_fd = -1;
static int g_raw_mode = 0;
static int g_send_fail = 0;
static char g_last_sent[LINE_BUF_SIZE];
static int g_sent_count = 0;

void core_set_stdin_raw(int on)
{
    g_raw_mode = on ? 1 : 0;
}

int peer_send(const char *fmt, ...)
{
    if (g_send_fail) {
        return -1;
    }
    char buf[LINE_BUF_SIZE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0 || n >= MAX_LINE) {
        return -1;
    }
    snprintf(g_last_sent, sizeof(g_last_sent), "%s", buf);
    g_sent_count++;

    if (g_sock_fd >= 0) {
        buf[n] = '\n';
        buf[n + 1] = '\0';
        size_t total = (size_t)(n + 1);
        size_t off = 0;
        while (off < total) {
            ssize_t w = write(g_sock_fd, buf + off, total - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                return -1;
            }
            off += (size_t)w;
        }
    }
    return 0;
}

static int recv_line(int fd, char *out, size_t cap)
{
    size_t pos = 0;
    while (pos + 1 < cap) {
        char c;
        ssize_t n = read(fd, &c, 1);
        if (n <= 0) {
            return -1;
        }
        if (c == '\n') {
            out[pos] = '\0';
            return 1;
        }
        out[pos++] = c;
    }
    out[pos] = '\0';
    return -1;
}

/* 1. 雙行程 E2E 對戰（拉過終點線 + 15s 超時結算） */
static void case_e2e_dual_process(void)
{
    int sv[2];
    QA_CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sv[1], SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    fflush(stdout);
    fflush(stderr);
    pid_t pid = fork();
    QA_CHECK(pid >= 0);

    if (pid == 0) {
        close(sv[0]);
        g_sock_fd = sv[1];
        game_session_start(0);

        char line[LINE_BUF_SIZE];
        if (recv_line(g_sock_fd, line, sizeof(line)) != 1) _exit(10);
        if (game_on_peer_line(line, 1000) != 1) _exit(11);
        if (game_on_stdin("/y", 1010) != 1 || game_active() != 1 || g_raw_mode != 1) _exit(12);

        if (recv_line(g_sock_fd, line, sizeof(line)) != 1) _exit(13);
        if (game_on_peer_line(line, 1020) != 1) _exit(14);

        for (int i = 0; i < 3; i++) {
            if (game_on_stdin(" ", 1100 + i * 40) != 1) _exit(15);
        }
        while (game_active() && recv_line(g_sock_fd, line, sizeof(line)) == 1) {
            if (game_on_peer_line(line, 1500) != 1) _exit(16);
        }
        if (game_active() != 0 || g_raw_mode != 0) _exit(17);

        if (recv_line(g_sock_fd, line, sizeof(line)) != 1) _exit(20);
        if (game_on_peer_line(line, 5000) != 1) _exit(21);
        if (game_on_stdin("/y", 5010) != 1 || game_active() != 1) _exit(22);
        if (recv_line(g_sock_fd, line, sizeof(line)) != 1) _exit(23);
        if (game_on_peer_line(line, 5020) != 1) _exit(24);

        if (game_on_stdin("\n", 5200) != 1) _exit(25);
        while (game_active() && recv_line(g_sock_fd, line, sizeof(line)) == 1) {
            if (game_on_peer_line(line, 20020) != 1) _exit(26);
        }
        if (game_active() != 0 || g_raw_mode != 0) _exit(27);

        close(g_sock_fd);
        _exit(0);
    }

    close(sv[1]);
    g_sock_fd = sv[0];
    game_session_start(1);

    QA_CHECK(game_on_stdin("/tug", 1000) == 1);
    char line[LINE_BUF_SIZE];
    QA_CHECK(recv_line(g_sock_fd, line, sizeof(line)) == 1);
    QA_CHECK(game_on_peer_line(line, 1015) == 1);
    QA_CHECK(game_active() == 1 && g_raw_mode == 1);

    for (int i = 0; i < 3; i++) {
        QA_CHECK(recv_line(g_sock_fd, line, sizeof(line)) == 1);
        QA_CHECK(game_on_peer_line(line, 1200 + i * 40) == 1);
    }
    for (int i = 0; i < 13 && game_active(); i++) {
        QA_CHECK(game_on_stdin(" ", 1400 + i * 40) == 1);
    }
    QA_CHECK(game_active() == 0 && g_raw_mode == 0);

    QA_CHECK(game_on_stdin("/tug", 5000) == 1);
    QA_CHECK(recv_line(g_sock_fd, line, sizeof(line)) == 1);
    QA_CHECK(game_on_peer_line(line, 5015) == 1);
    QA_CHECK(game_active() == 1 && g_raw_mode == 1);

    QA_CHECK(recv_line(g_sock_fd, line, sizeof(line)) == 1);
    QA_CHECK(game_on_peer_line(line, 5210) == 1);

    game_on_tick(20015);
    QA_CHECK(game_active() == 0 && g_raw_mode == 0);

    int status = 0;
    QA_CHECK(waitpid(pid, &status, 0) == pid);
    QA_CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(g_sock_fd);
    g_sock_fd = -1;
}

/* 2. TCP 黏包免疫與連點外掛洪水抓包 */
static void case_coalescing_and_anticheat(void)
{
    game_session_start(1);
    QA_CHECK(game_on_stdin("/tug", 1000) == 1);
    QA_CHECK(game_on_peer_line("GAME_ACCEPT 2", 1000) == 1);
    QA_CHECK(game_active() == 1 && g_raw_mode == 1);

    for (uint32_t seq = 1; seq <= 6; seq++) {
        char msg[64];
        snprintf(msg, sizeof(msg), "TUG_PULL 2 %u", seq);
        QA_CHECK(game_on_peer_line(msg, 1200) == 1);
        QA_CHECK(game_active() == 1);
    }

    for (uint32_t seq = 7; seq <= 25 && game_active(); seq++) {
        char msg[64];
        snprintf(msg, sizeof(msg), "TUG_PULL 2 %u", seq);
        game_on_peer_line(msg, 1210);
    }
    QA_CHECK(game_active() == 0 && g_raw_mode == 0);
    QA_CHECK(strcmp(g_last_sent, "GAME_ABORT 2 violation") == 0);
}

/* 3. Host 端嚴格欄位解析 Fuzzing 與角色隔離 */
static void case_host_protocol_fuzzing(void)
{
    const char *bad_host_msgs[] = {
        "TUG_PULL 2 1\t",
        "TUG_PULL 2 1 ",
        "TUG_PULL 2 -1",
        "TUG_PULL 2 0",
        "TUG_PULL 2 1abc",
        "TUG_START 2 15000 10",
        "TUG_STATE 2 0 0 0 10000",
        "TUG_END 2 0 0 0 0",
    };
    for (size_t i = 0; i < sizeof(bad_host_msgs) / sizeof(bad_host_msgs[0]); i++) {
        game_session_start(1);
        QA_CHECK(game_on_stdin("/tug", 3000) == 1);
        QA_CHECK(game_on_peer_line("GAME_ACCEPT 2", 3010) == 1);
        QA_CHECK(game_active() == 1);
        QA_CHECK(game_on_peer_line(bad_host_msgs[i], 3050) == 1);
        QA_CHECK(game_active() == 0 && g_raw_mode == 0);
        QA_CHECK(strcmp(g_last_sent, "GAME_ABORT 2 violation") == 0);
    }
}

/* 4. Guest 端嚴格欄位解析 Fuzzing 與邊界檢查 */
static void case_guest_protocol_fuzzing(void)
{
    const char *bad_guest_msgs[] = {
        "TUG_START 2 15000\t10",
        "TUG_START 2 9999 10",
        "TUG_START 2 15000 10 ",
        "TUG_STATE 2 99 0 0 10000",
        "TUG_STATE 2 0 -1 0 10000",
        "TUG_END 2 0 0 0 2",
    };
    for (size_t i = 0; i < sizeof(bad_guest_msgs) / sizeof(bad_guest_msgs[0]); i++) {
        game_session_start(0);
        QA_CHECK(game_on_peer_line("GAME_INVITE 2 tug", 4000) == 1);
        QA_CHECK(game_on_stdin("/y", 4010) == 1);
        QA_CHECK(game_active() == 1);
        QA_CHECK(game_on_peer_line(bad_guest_msgs[i], 4050) == 1);
        QA_CHECK(game_active() == 0 && g_raw_mode == 0);
        QA_CHECK(strcmp(g_last_sent, "GAME_ABORT 2 violation") == 0);
    }
}

/* 5. Guest 狀態校準、ESC 方向鍵防誤觸與沉默 Host 逾時 */
static void case_guest_sync_and_timeout(void)
{
    game_session_start(0);
    QA_CHECK(game_on_peer_line("GAME_INVITE 2 tug", 5000) == 1);
    QA_CHECK(game_on_stdin("/y", 5010) == 1);
    QA_CHECK(game_on_peer_line("TUG_START 2 15000 10", 5020) == 1);

    QA_CHECK(game_on_stdin("\x1b", 5030) == 1);
    QA_CHECK(game_on_stdin("[", 5031) == 1);
    QA_CHECK(game_on_stdin("A", 5032) == 1);
    QA_CHECK(game_active() == 1);

    QA_CHECK(game_on_stdin(" ", 5100) == 1);
    QA_CHECK(game_on_stdin(" ", 5140) == 1);
    QA_CHECK(game_on_stdin(" ", 5180) == 1);
    QA_CHECK(game_on_peer_line("TUG_STATE 2 -4 7 3 14000", 5200) == 1);
    QA_CHECK(game_active() == 1);

    game_on_tick(5200 + 15500);
    QA_CHECK(game_active() == 0 && g_raw_mode == 0);
    QA_CHECK(strcmp(g_last_sent, "GAME_ABORT 2 timeout host") == 0);
}

/* 6. 局中斷線 (PEER_GONE) 與本地離開 (SHUTDOWN) 清理 */
static void case_abnormal_exit_paths(void)
{
    game_session_start(1);
    QA_CHECK(game_on_stdin("/tug", 6000) == 1);
    QA_CHECK(game_on_peer_line("GAME_ACCEPT 2", 6010) == 1);
    QA_CHECK(g_raw_mode == 1);
    game_on_peer_gone();
    QA_CHECK(game_active() == 0 && g_raw_mode == 0);

    game_session_start(1);
    QA_CHECK(game_on_stdin("/tug", 7000) == 1);
    QA_CHECK(game_on_peer_line("GAME_ACCEPT 2", 7010) == 1);
    QA_CHECK(g_raw_mode == 1);
    game_on_local_exit();
    QA_CHECK(game_active() == 0 && g_raw_mode == 0);
}

/* 7. 飛行中封包交叉競態（結束後遲到封包靜默丟棄） */
static void case_in_flight_packet_crossing(void)
{
    game_session_start(1);
    QA_CHECK(game_on_stdin("/tug", 1000) == 1);
    QA_CHECK(game_on_peer_line("GAME_ACCEPT 2", 1010) == 1);
    QA_CHECK(game_active() == 1);

    for (int i = 0; i < 10 && game_active(); i++) {
        QA_CHECK(game_on_stdin(" ", 1100 + i * 40) == 1);
    }
    QA_CHECK(game_active() == 0 && g_raw_mode == 0);
    QA_CHECK(strncmp(g_last_sent, "TUG_END 2 ", 10) == 0);

    int prev_sent = g_sent_count;
    QA_CHECK(game_on_peer_line("TUG_PULL 2 1", 1600) == 1);
    QA_CHECK(g_sent_count == prev_sent);
    QA_CHECK(game_active() == 0);
}

/* 8. 真實 linebuf 1-byte 慢速拆包與多封包黏包串流 */
static void case_linebuf_fragmentation(void)
{
    struct linebuf lb;
    linebuf_init(&lb);
    game_session_start(0);
    QA_CHECK(game_on_peer_line("GAME_INVITE 2 tug", 2000) == 1);
    QA_CHECK(game_on_stdin("/y", 2010) == 1);
    QA_CHECK(game_active() == 1);

    const char *burst =
        "TUG_START 2 15000 10\n"
        "TUG_PULL 2 1\n"
        "TUG_STATE 2 -1 1 0 14800\n"
        "TUG_END 2 -10 10 0 0\n";

    size_t blen = strlen(burst);
    for (size_t i = 0; i < blen; i++) {
        size_t fed = linebuf_feed(&lb, burst + i, 1);
        QA_CHECK(fed == 1);
        char line[LINE_BUF_SIZE];
        int r;
        while ((r = linebuf_next(&lb, line, sizeof(line))) != LB_NONE) {
            QA_CHECK(r == LB_LINE);
            QA_CHECK(game_on_peer_line(line, 2100 + (int64_t)i) == 1);
        }
    }
    QA_CHECK(game_active() == 0 && g_raw_mode == 0);
}

/* 9. 連續多局主客互換與序號隔離 */
static void case_multi_round_role_swap(void)
{
    game_session_start(1);
    QA_CHECK(game_on_stdin("/tug", 3000) == 1);
    QA_CHECK(game_on_peer_line("GAME_ACCEPT 2", 3010) == 1);
    QA_CHECK(game_on_peer_line("TUG_PULL 2 1", 3100) == 1);
    QA_CHECK(game_on_peer_line("TUG_PULL 2 2", 3150) == 1);
    QA_CHECK(game_on_peer_line("TUG_PULL 2 3", 3200) == 1);
    QA_CHECK(game_on_stdin("q", 3250) == 1);
    QA_CHECK(game_active() == 0 && g_raw_mode == 0);

    game_session_start(0);
    QA_CHECK(game_on_peer_line("GAME_INVITE 3 tug", 4000) == 1);
    QA_CHECK(game_on_stdin("/y", 4010) == 1);
    QA_CHECK(game_on_peer_line("TUG_START 3 15000 10", 4020) == 1);
    QA_CHECK(game_on_peer_line("TUG_PULL 3 1", 4100) == 1);
    QA_CHECK(game_next_timeout_ms(4100) > 0 && game_next_timeout_ms(4100) <= 200);
    QA_CHECK(game_on_peer_line("TUG_END 3 -10 10 0 0", 4500) == 1);
    QA_CHECK(game_active() == 0 && game_next_timeout_ms(4500) == -1);

    game_session_start(1);
    QA_CHECK(game_on_stdin("/tug", 5000) == 1);
    QA_CHECK(game_on_peer_line("GAME_ACCEPT 2", 5010) == 1);
    QA_CHECK(game_active() == 1 && g_raw_mode == 1);
    g_send_fail = 1;
    game_on_tick(5300);
    QA_CHECK(game_active() == 0 && g_raw_mode == 0);
    g_send_fail = 0;
}

/* 10. 數學不變式 (pos == gp - hp) 與防惡意延時檢查 */
static void case_invariants_and_anti_delay(void)
{
    game_session_start(0);
    QA_CHECK(game_on_peer_line("GAME_INVITE 5 tug", 4600) == 1);
    QA_CHECK(game_on_stdin("/y", 4610) == 1);
    QA_CHECK(game_on_peer_line("TUG_START 5 15000 10", 4620) == 1);
    QA_CHECK(game_on_peer_line("TUG_STATE 5 -10 0 5 14000", 4650) == 1);
    QA_CHECK(game_active() == 0 && strcmp(g_last_sent, "GAME_ABORT 5 violation") == 0);

    QA_CHECK(game_on_peer_line("GAME_INVITE 7 tug", 4700) == 1);
    QA_CHECK(game_on_stdin("/y", 4710) == 1);
    QA_CHECK(game_on_peer_line("TUG_START 7 15000 10", 4720) == 1);
    QA_CHECK(game_on_peer_line("TUG_STATE 7 0 0 0 15000", 18000) == 1);
    QA_CHECK(game_active() == 0 && strcmp(g_last_sent, "GAME_ABORT 7 violation") == 0);
}

int main(void)
{
    FILE *devnull = fopen("/dev/null", "w");
    if (devnull) {
        dup2(fileno(devnull), STDOUT_FILENO);
        fclose(devnull);
    }

    RUN_CASE(case_e2e_dual_process,         "雙行程 E2E 對戰 (拉過終點 & 15s 超時)");
    RUN_CASE(case_coalescing_and_anticheat, "TCP 黏包免疫 & 連點外掛洪水抓包");
    RUN_CASE(case_host_protocol_fuzzing,    "Host 端協定欄位 Fuzzing & 角色隔離");
    RUN_CASE(case_guest_protocol_fuzzing,   "Guest 端協定欄位 Fuzzing & 邊界檢查");
    RUN_CASE(case_guest_sync_and_timeout,   "Guest 狀態校準 & 沉默 Host 逾時容錯");
    RUN_CASE(case_abnormal_exit_paths,      "局中斷線 (PEER_GONE) & 離開清理");
    RUN_CASE(case_in_flight_packet_crossing,"飛行中封包交叉競態 (遲到封包丟棄)");
    RUN_CASE(case_linebuf_fragmentation,    "真實 linebuf 1-byte 拆包 & 黏包串流");
    RUN_CASE(case_multi_round_role_swap,    "連續多局主客互換 & 傳送失敗中止");
    RUN_CASE(case_invariants_and_anti_delay,"數學不變式驗證 & 防惡意延長賽時");

    fprintf(stderr, "\n[QA] 11/30 拔河網路對戰全套自動化測試：%d checks, %d failures\n",
            g_checks, g_failures);
    return g_failures ? 1 : 0;
}
