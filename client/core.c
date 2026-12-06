#define _POSIX_C_SOURCE 200809L

#include "client/core.h"
#include "client/conv.h"
#include "common/protocol.h"
#include "common/linebuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <fcntl.h>
#include <termios.h>
#include <sys/types.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netinet/tcp.h>

/* ===== 1. 核心狀態與全域變數 ===== */
typedef enum {
    STATE_DISCONNECTED = 0,
    STATE_WAIT_MATCH,       /* 等待 Server 配對 */
    STATE_CONNECTING_PEER,  /* 主動連線 Peer 中 */
    STATE_WAIT_INBOUND,     /* 被動等待 Peer 連入 */
    STATE_WAIT_CONNECTED,   /* 已成功握手，等待 Server 廣播 CONNECTED */
    STATE_SESSION_ACTIVE    /* P2P 對話進行中 (conv 接手) */
} CoreState;

static CoreState g_state = STATE_DISCONNECTED;
static int g_running = 1;

static int g_server_fd = -1;
static int g_listen_fd = -1;
static int g_peer_fd = -1;
static int g_tcp_connecting = 0; /* 1 = 非阻塞 connect() 尚在進行三向交握 */
static uint16_t g_my_listen_port = 0;

static char g_my_nick[NICK_BUF_SIZE];
static char g_my_tags[MAX_LINE];

/* 配對與連線狀態變數 */
static uint32_t g_match_id = 0;
static int      g_round = 1;
static char     g_peer_nick[NICK_BUF_SIZE];
static char     g_peer_ip[64];
static int      g_peer_port = 0;
static char     g_token[TOKEN_BUF_SIZE];
static int      g_is_host = 0;
static int64_t  g_conn_deadline_ms = 0;
static int64_t  g_next_ping_ms;
static int64_t  g_last_server_rx_ms;

/* 行緩衝區 */
static struct linebuf g_lb_stdin;
static struct linebuf g_lb_server;
static struct linebuf g_lb_peer;

/* 終端機 Raw Mode 狀態 */
static struct termios g_orig_termios;
static volatile sig_atomic_t g_termios_saved = 0;
static int g_stdin_raw = 0;

/* 壓力測試 Bot 模式狀態 */
static int g_bot_mode = 0;
static int g_bot_max_sec = 0;
static int64_t g_bot_start_ms = 0;
static int64_t g_bot_next_action_ms = 0;
static int g_bot_msg_sent = 0;
static int g_bot_msg_target = 3;
static uint32_t g_bot_rng = 0;
static volatile sig_atomic_t g_term_requested = 0;

/* ===== 2. 終端機 Raw Mode 還原與輔助函式 ===== */
static void restore_terminal_atexit(void)
{
    if (g_termios_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
        g_termios_saved = 0;
    }
}

static void handle_sigint(int sig)
{
    (void)sig;
    if (g_termios_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
        g_termios_saved = 0;
    }
    signal(SIGINT, SIG_DFL);
    raise(SIGINT);
}

static void handle_sigterm(int sig)
{
    (void)sig;
    g_term_requested = 1;
}

static uint32_t bot_rand(void)
{
    uint32_t x = g_bot_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_bot_rng = x ? x : 0x9e3779b9u;
    return g_bot_rng;
}

static void bot_schedule_next(int64_t now_ms, int base_ms, int jitter_ms)
{
    int offset = base_ms + (jitter_ms > 0 ? (int)(bot_rand() % (uint32_t)jitter_ms) : 0);
    g_bot_next_action_ms = now_ms + offset;
}

int64_t core_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (ts.tv_nsec / 1000000);
}

static void set_socket_sndtimeo(int fd, int sec)
{
    if (fd < 0) return;
    struct timeval tv;
    tv.tv_sec = sec;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static ssize_t write_all(int fd, const char *buf, size_t len)
{
    size_t total = 0;
    while (total < len) {
        ssize_t n = write(fd, buf + total, len - total);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            return -1;
        }
        total += (size_t)n;
    }
    return (ssize_t)total;
}

static int server_send(const char *fmt, ...)
{
    if (g_server_fd < 0) return -1;
    char buf[LINE_BUF_SIZE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (n < 0 || n > (MAX_LINE - 1)) return -1;
    buf[n] = '\n';
    buf[n + 1] = '\0';
    return (write_all(g_server_fd, buf, (size_t)n + 1) < 0) ? -1 : 0;
}

static void reset_peer_connection(void)
{
    if (g_peer_fd >= 0) {
        close(g_peer_fd);
        g_peer_fd = -1;
    }
    g_tcp_connecting = 0;
    linebuf_init(&g_lb_peer);
}

static void fail_handshake_and_wait(void)
{
    reset_peer_connection();
    g_conn_deadline_ms = 0;
    server_send("%s %u %d %s", MSG_CONN_RESULT, g_match_id, g_round, RESULT_FAIL);
    g_state = STATE_WAIT_CONNECTED;
}

static void set_peer_keepalive(int fd){
    int flag = 1;
    if(setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &flag, sizeof(flag)) < 0){
        perror("keepalive");
    }
#ifdef __linux__
    flag = P2P_KEEPIDLE_S;
    if(setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &flag, sizeof(flag)) < 0){
        perror("tcp keepidle");
    }
    flag = P2P_KEEPINTVL_S;
    if(setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &flag, sizeof(flag)) < 0){
        perror("tcp keepintvl");
    }
    flag = P2P_KEEPCNT;
    if(setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &flag, sizeof(flag)) < 0){
        perror("tcp keepcnt");
    }
#ifdef TCP_USER_TIMEOUT
    unsigned int timeout_flag = P2P_USER_TIMEOUT_MS;
    if(setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &timeout_flag, sizeof(timeout_flag)) < 0){
        perror("tcp user timeout");
    }
#endif
#elif defined(__APPLE__)
#ifdef TCP_KEEPALIVE
    flag = P2P_KEEPIDLE_S;
    if(setsockopt(fd, IPPROTO_TCP, TCP_KEEPALIVE, &flag, sizeof(flag)) < 0){
        perror("tcp keepalive");
    }
#endif
#ifdef TCP_KEEPINTVL
    flag = P2P_KEEPINTVL_S;
    if(setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &flag, sizeof(flag)) < 0){
        perror("tcp keepintvl");
    }
#endif
#ifdef TCP_KEEPCNT
    flag = P2P_KEEPCNT;
    if(setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &flag, sizeof(flag)) < 0){
        perror("tcp keepcnt");
    }
#endif
#endif
}

/* ===== 3. client/core.h API 實作 ===== */
void core_set_stdin_raw(int on)
{
    if (on) {
        if (g_stdin_raw) return;

        /* 切換模式時丟棄尚未消費的逐行緩衝內容 */
        linebuf_init(&g_lb_stdin);

        if (isatty(STDIN_FILENO)) {
            if (!g_termios_saved) {
                if (tcgetattr(STDIN_FILENO, &g_orig_termios) == 0) {
                    g_termios_saved = 1;
                    atexit(restore_terminal_atexit);
                    signal(SIGINT, handle_sigint);
                }
            }
            if (g_termios_saved) {
                struct termios raw = g_orig_termios;
                /* 關閉逐行緩衝與回顯，保留 ICRNL 讓 Enter 轉為 '\n' */
                raw.c_lflag &= ~(tcflag_t)(ICANON | ECHO);
                raw.c_cc[VMIN] = 1;
                raw.c_cc[VTIME] = 0;
                tcsetattr(STDIN_FILENO, TCSANOW, &raw);
            }
        }
        g_stdin_raw = 1;
    } else {
        if (!g_stdin_raw) return;

        linebuf_init(&g_lb_stdin);
        if (g_termios_saved && isatty(STDIN_FILENO)) {
            tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_termios);
        }
        g_stdin_raw = 0;
    }
}

int peer_send(const char *fmt, ...)
{
    if (g_peer_fd < 0 || g_tcp_connecting) return -1;
    char buf[LINE_BUF_SIZE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (n < 0 || n > (MAX_LINE - 1)) return -1;
    for (int i = 0; i < n; i++) {
        if (buf[i] == '\n' || buf[i] == '\0') return -1;
    }
    buf[n] = '\n';
    buf[n + 1] = '\0';

    if (write_all(g_peer_fd, buf, (size_t)n + 1) < 0) return -1;
    return 0;
}

void core_end_session(const char *reason)
{
    core_set_stdin_raw(0);

    if (strcmp(reason, DONE_SKIP) == 0 && g_peer_fd >= 0 && !g_tcp_connecting) {
        char bye_msg[8];
        int len = snprintf(bye_msg, sizeof(bye_msg), "%s\n", MSG_BYE);
        if (len > 0) write_all(g_peer_fd, bye_msg, (size_t)len);
    }
    reset_peer_connection();
    if(g_server_fd < 0){
        core_quit();
        return;
    }

    if (g_server_fd >= 0 && g_match_id > 0) {
        if (server_send("%s %u %s", MSG_DONE, g_match_id, reason) < 0) {
            core_quit();
            return;
        }
    }

    linebuf_init(&g_lb_stdin);
    g_match_id = 0;
    g_conn_deadline_ms = 0;
    g_state = STATE_WAIT_MATCH;
    printf("[Core] 回到等待配對...\n");
    fflush(stdout);
}

void core_quit(void)
{
    core_set_stdin_raw(0);

    if (g_peer_fd >= 0 && !g_tcp_connecting) {
        char bye_msg[8];
        int len = snprintf(bye_msg, sizeof(bye_msg), "%s\n", MSG_BYE);
        if (len > 0) write_all(g_peer_fd, bye_msg, (size_t)len);
    }
    reset_peer_connection();

    if (g_server_fd >= 0) {
        char quit_msg[8];
        int len = snprintf(quit_msg, sizeof(quit_msg), "%s\n", MSG_QUIT);
        if (len > 0) write_all(g_server_fd, quit_msg, (size_t)len);
        close(g_server_fd);
        g_server_fd = -1;
    }
    g_running = 0;
}

static void on_server_lost(void)
{
    if(g_state == STATE_SESSION_ACTIVE){
        close(g_server_fd);
        g_server_fd = -1;
        printf("與 Server 連線中斷，對話結束後程式會關閉\n");
        fflush(stdout);
    }else{
        printf("與 Server 連線中斷\n");
        core_quit();
    }
}

/* ===== 4. Socket 建立與 P2P 連線發起 ===== */
static int setup_listening_socket(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = 0;

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 5) < 0) {
        close(fd);
        return -1;
    }
    socklen_t len = sizeof(addr);
    if (getsockname(fd, (struct sockaddr *)&addr, &len) == 0) {
        g_my_listen_port = ntohs(addr.sin_port);
    }
    return fd;
}

static int connect_to_server(const char *ip, int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &serv_addr.sin_addr) <= 0) {
        close(fd);
        return -1;
    }

    if (connect(fd, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        close(fd);
        return -1;
    }
    set_socket_sndtimeo(fd, CONNECT_TIMEOUT_S);
    return fd;
}

static void on_peer_tcp_connected(void)
{
    int fl = fcntl(g_peer_fd, F_GETFL, 0);
    if (fl >= 0) fcntl(g_peer_fd, F_SETFL, fl & ~O_NONBLOCK);
    set_peer_keepalive(g_peer_fd);
    set_socket_sndtimeo(g_peer_fd, CONNECT_TIMEOUT_S);
    g_tcp_connecting = 0;
    g_state = STATE_CONNECTING_PEER;
    g_conn_deadline_ms = core_now_ms() + (HELLO_ACK_TIMEOUT_S * 1000);
    if (peer_send("%s %u %d %s %s", MSG_HELLO, g_match_id, g_round, g_token, g_my_nick) < 0) {
        fail_handshake_and_wait();
    }
}

/* 發起非阻塞主動連線 (避免黑洞 IP 凍結 select) */
static void initiate_connect_peer(void)
{
    reset_peer_connection();

    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons((uint16_t)g_peer_port);
    if (g_peer_port <= 0 || g_peer_port > 65535 ||
        inet_pton(AF_INET, g_peer_ip, &serv_addr.sin_addr) <= 0) {
        fail_handshake_and_wait();
        return;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        fail_handshake_and_wait();
        return;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    printf("[Core] 正在連線至 Peer %s:%d ...\n", g_peer_ip, g_peer_port);
    int rc = connect(fd, (struct sockaddr *)&serv_addr, sizeof(serv_addr));
    if (rc == 0) {
        g_peer_fd = fd;
        on_peer_tcp_connected();
    } else if (errno == EINPROGRESS) {
        g_peer_fd = fd;
        g_tcp_connecting = 1;
        g_state = STATE_CONNECTING_PEER;
        g_conn_deadline_ms = core_now_ms() + (CONNECT_TIMEOUT_S * 1000);
    } else {
        close(fd);
        fail_handshake_and_wait();
    }
}

static void apply_match_role(const char *role)
{
    if (strcmp(role, ROLE_CONNECT) == 0) {
        g_is_host = 1;
        initiate_connect_peer();
    } else if (strcmp(role, ROLE_LISTEN) == 0) {
        g_is_host = 0;
        reset_peer_connection();
        g_state = STATE_WAIT_INBOUND;
        g_conn_deadline_ms = core_now_ms() + (WAIT_INBOUND_TIMEOUT_S * 1000);
        printf("[Core] 等待 Peer 連入中...\n");
    } else {
        fail_handshake_and_wait();
    }
}

/* ===== 5. 訊息事件分發處理 ===== */
static void handle_server_line(const char *line)
{
    char cmd[32];
    if (sscanf(line, "%31s", cmd) != 1) return;

    if (strcmp(cmd, MSG_MATCH) == 0) {
        if (g_state != STATE_WAIT_MATCH) return;
        uint32_t mid;
        char role[16], p_ip[64], p_nick[64], p_token[64];
        int p_port;
        if (sscanf(line, "%*s %u %63s %63s %d %63s %15s",
                   &mid, p_nick, p_ip, &p_port, p_token, role) >= 6 &&
            strlen(p_nick) < sizeof(g_peer_nick) &&
            strlen(p_ip) < sizeof(g_peer_ip) &&
            strlen(p_token) < sizeof(g_token)) {
            g_match_id = mid;
            g_round = 1;
            strcpy(g_peer_nick, p_nick);
            strcpy(g_peer_ip, p_ip);
            g_peer_port = p_port;
            strcpy(g_token, p_token);
            printf("[Core] 收到 MATCH: 對象=%s, 角色=%s\n", g_peer_nick, role);
            apply_match_role(role);
        }
    } else if (strcmp(cmd, MSG_SWAP) == 0) {
        uint32_t mid;
        int r;
        char role[16], extra[2];
        if (sscanf(line, "%*s %u %d %15s %1s", &mid, &r, role, extra) == 3 &&
            mid == g_match_id && r == 2 &&
            (g_state == STATE_WAIT_CONNECTED ||
             g_state == STATE_CONNECTING_PEER ||
             g_state == STATE_WAIT_INBOUND)) {
            printf("[Core] 收到 SWAP，進入 Round %d (角色: %s)\n", r, role);
            g_round = r;
            apply_match_role(role);
        }
    } else if (strcmp(cmd, MSG_CONNECTED) == 0) {
        uint32_t mid;
        char extra[2];
        if (sscanf(line, "%*s %u %1s", &mid, extra) == 1 &&
            mid == g_match_id && g_state == STATE_WAIT_CONNECTED) {
            g_state = STATE_SESSION_ACTIVE;
            g_conn_deadline_ms = 0;
            linebuf_init(&g_lb_stdin);
            conv_start(g_is_host, g_peer_nick);

            if (g_bot_mode) {
                g_bot_msg_sent = 0;
                g_bot_msg_target = 2 + (int)(bot_rand() % 3); /* 每場發 2~4 句後 /skip */
                bot_schedule_next(core_now_ms(), 150, 250);
            }

            /* 若對方在我們收到 CONNECTED 前已先送來對話訊息，依序補交給 conv */
            char peer_line[LINE_BUF_SIZE];
            int pr;
            while (g_state == STATE_SESSION_ACTIVE &&
                   (pr = linebuf_next(&g_lb_peer, peer_line, sizeof(peer_line))) != LB_NONE) {
                if (pr == LB_BAD) {
                    reset_peer_connection();
                    conv_on_peer_closed(core_now_ms());
                    break;
                }
                conv_on_peer_line(peer_line);
            }
        }
    } else if (strcmp(cmd, MSG_PEER_OFFLINE) == 0) {
        uint32_t mid;
        if (sscanf(line, "%*s %u", &mid) == 1 &&
            mid == g_match_id && g_state == STATE_SESSION_ACTIVE) {
            conv_on_peer_offline();
        }
    } else if (strcmp(cmd, MSG_ABORT) == 0) {
        uint32_t mid;
        if (sscanf(line, "%*s %u", &mid) == 1 &&
            mid == g_match_id && g_match_id > 0 &&
            g_state != STATE_SESSION_ACTIVE) {
            core_set_stdin_raw(0);
            reset_peer_connection();
            g_match_id = 0;
            g_conn_deadline_ms = 0;
            g_state = STATE_WAIT_MATCH;
        }
    } else if (strcmp(cmd, MSG_ERROR) == 0) {
        fprintf(stderr, "[Core] Server 錯誤: %s\n", line);
    }
}

static void handle_peer_line(const char *line)
{
    char cmd[32];
    if (sscanf(line, "%31s", cmd) != 1) {
        fail_handshake_and_wait();
        return;
    }

    if (g_state == STATE_WAIT_INBOUND) {
        uint32_t mid;
        int r;
        char tk[64], p_nick[64], extra[2];
        if (strcmp(cmd, MSG_HELLO) == 0 &&
            sscanf(line, "%*s %u %d %63s %63s %1s", &mid, &r, tk, p_nick, extra) == 4 &&
            mid == g_match_id && r == g_round &&
            strcmp(tk, g_token) == 0 && strcmp(p_nick, g_peer_nick) == 0) {
            printf("[Core] 驗證對方 HELLO 成功\n");
            g_conn_deadline_ms = 0;
            if (peer_send("%s %u %d", MSG_HELLO_ACK, g_match_id, g_round) < 0) {
                fail_handshake_and_wait();
                return;
            }
            server_send("%s %u %d %s", MSG_CONN_RESULT, g_match_id, g_round, RESULT_OK);
            g_state = STATE_WAIT_CONNECTED;
        } else {
            fail_handshake_and_wait();
        }
    } else if (g_state == STATE_CONNECTING_PEER) {
        uint32_t mid;
        int r;
        char extra[2];
        if (strcmp(cmd, MSG_HELLO_ACK) == 0 &&
            sscanf(line, "%*s %u %d %1s", &mid, &r, extra) == 2 &&
            mid == g_match_id && r == g_round) {
            printf("[Core] 收到 HELLO_ACK\n");
            g_conn_deadline_ms = 0;
            server_send("%s %u %d %s", MSG_CONN_RESULT, g_match_id, g_round, RESULT_OK);
            g_state = STATE_WAIT_CONNECTED;
        } else {
            fail_handshake_and_wait();
        }
    }
}

/* ===== 6. 主程式迴圈 ===== */
int main(int argc, char *argv[])
{
    if (argc < 5) {
        fprintf(stderr, "用法: %s <server_ip> <server_port> <nick> <tags> [--bot [max_sec]]\n", argv[0]);
        fprintf(stderr, "tags 1-5 個、以逗號分隔，可用:");
        for (int i = 0; i < NUM_TAGS; i++) fprintf(stderr, " %s", TAG_NAMES[i]);
        fputc('\n', stderr);
        return 1;
    }
    if (!proto_nick_valid(argv[3])) {
        fprintf(stderr, "錯誤: 暱稱格式不合法\n");
        return 1;
    }

    if (argc >= 6 && strcmp(argv[5], "--bot") == 0) {
        g_bot_mode = 1;
        if (argc >= 7) {
            g_bot_max_sec = atoi(argv[6]);
        }
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = handle_sigterm;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0; /* 確保 select() 收到 SIGTERM/SIGINT 時立即返回 EINTR */
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGINT, &sa, NULL);
    }

    memset(g_my_nick, 0, sizeof(g_my_nick));
    strncpy(g_my_nick, argv[3], sizeof(g_my_nick) - 1);
    memset(g_my_tags, 0, sizeof(g_my_tags));
    strncpy(g_my_tags, argv[4], sizeof(g_my_tags) - 1);
    signal(SIGPIPE, SIG_IGN);

    linebuf_init(&g_lb_stdin);
    linebuf_init(&g_lb_server);
    linebuf_init(&g_lb_peer);

    g_listen_fd = setup_listening_socket();
    if (g_listen_fd < 0) {
        perror("建立 listen socket 失敗");
        return 1;
    }

    g_server_fd = connect_to_server(argv[1], atoi(argv[2]));
    if (g_server_fd < 0) {
        perror("連線至 Server 失敗");
        close(g_listen_fd);
        return 1;
    }

    server_send("%s %s %u", MSG_LOGIN, g_my_nick, g_my_listen_port);
    server_send("%s %s", MSG_TAGS, g_my_tags);
    g_state = STATE_WAIT_MATCH;
    g_next_ping_ms = core_now_ms();
    g_last_server_rx_ms = core_now_ms();

    if (g_bot_mode) {
        g_bot_start_ms = core_now_ms();
        g_bot_rng = (uint32_t)getpid() ^ (uint32_t)(g_bot_start_ms & 0xffffffffu);
        if (g_bot_rng == 0) g_bot_rng = 123456789u;
        g_bot_msg_target = 2 + (int)(bot_rand() % 3);
        bot_schedule_next(g_bot_start_ms, 200, 300);
    }

    while (g_running) {
        int64_t now_ms = core_now_ms();

        if (g_term_requested) {
            core_quit();
            break;
        }
        if (g_bot_mode && g_bot_max_sec > 0 &&
            (now_ms - g_bot_start_ms) >= (int64_t)g_bot_max_sec * 1000) {
            core_quit();
            break;
        }

        int timeout_ms = conv_next_timeout_ms(now_ms);

        /* 處理連線握手逾時 */
        if (g_conn_deadline_ms > 0) {
            if (now_ms >= g_conn_deadline_ms) {
                fail_handshake_and_wait();
            } else {
                int conn_diff = (int)(g_conn_deadline_ms - now_ms);
                if (timeout_ms < 0 || conn_diff < timeout_ms) timeout_ms = conn_diff;
            }
        }
        if(g_server_fd >= 0){
            if(now_ms - g_last_server_rx_ms >= HB_TIMEOUT_S * 1000){
                on_server_lost();
                continue;
            }
            if (now_ms >= g_next_ping_ms) {
                if(server_send("%s", MSG_PING) < 0){
                    on_server_lost();
                    continue;
                }
                g_next_ping_ms = now_ms + HB_INTERVAL_S *1000;
            }
            int ping_diff = (int)(g_next_ping_ms - now_ms);
            int hb_diff   = (int)(g_last_server_rx_ms + HB_TIMEOUT_S*1000 - now_ms);
            if (timeout_ms < 0 || ping_diff < timeout_ms) timeout_ms = ping_diff;
            if (timeout_ms < 0 || hb_diff < timeout_ms) timeout_ms = hb_diff;
        }

        if (g_bot_mode) {
            if (g_bot_max_sec > 0) {
                int64_t max_diff = (g_bot_start_ms + (int64_t)g_bot_max_sec * 1000) - now_ms;
                int md = (max_diff <= 0) ? 0 : (max_diff > 2147483647LL ? 2147483647 : (int)max_diff);
                if (timeout_ms < 0 || md < timeout_ms) timeout_ms = md;
            }
            if (g_state == STATE_SESSION_ACTIVE && g_bot_next_action_ms > 0) {
                int bot_diff = (int)(g_bot_next_action_ms - now_ms);
                if (bot_diff < 0) bot_diff = 0;
                if (timeout_ms < 0 || bot_diff < timeout_ms) timeout_ms = bot_diff;
            }
        }

        struct timeval tv;
        struct timeval *ptv = NULL;
        if (timeout_ms >= 0) {
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            ptv = &tv;
        }

        fd_set rset, wset;
        FD_ZERO(&rset);
        FD_ZERO(&wset);
        int maxfd = -1;

        if (!g_bot_mode) {
            FD_SET(STDIN_FILENO, &rset);
            if (STDIN_FILENO > maxfd) maxfd = STDIN_FILENO;
        }

        if (g_server_fd >= 0) {
            FD_SET(g_server_fd, &rset);
            if (g_server_fd > maxfd) maxfd = g_server_fd;
        }
        if (g_peer_fd >= 0) {
            if (g_state == STATE_CONNECTING_PEER && g_tcp_connecting) {
                FD_SET(g_peer_fd, &wset);
                if (g_peer_fd > maxfd) maxfd = g_peer_fd;
            } else if (g_state != STATE_WAIT_CONNECTED) {
                FD_SET(g_peer_fd, &rset);
                if (g_peer_fd > maxfd) maxfd = g_peer_fd;
            }
        }
        /* 僅在 STATE_WAIT_INBOUND 接受連入，其餘狀態保留 kernel backlog 防搶跑誤殺 */
        if (g_listen_fd >= 0 && g_state == STATE_WAIT_INBOUND) {
            FD_SET(g_listen_fd, &rset);
            if (g_listen_fd > maxfd) maxfd = g_listen_fd;
        }

        int nready = select(maxfd + 1, &rset, &wset, NULL, ptv);
        if (nready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        conv_on_tick(core_now_ms());

        /* Bot 自動聊天與 /skip 輪轉 */
        if (g_bot_mode && g_running && g_state == STATE_SESSION_ACTIVE) {
            int64_t cur_ms = core_now_ms();
            if (cur_ms >= g_bot_next_action_ms) {
                if (g_bot_msg_sent < g_bot_msg_target) {
                    char bot_line[64];
                    snprintf(bot_line, sizeof(bot_line), "ping_from_%s_%d",
                             g_my_nick, g_bot_msg_sent + 1);
                    conv_on_stdin(bot_line);
                    g_bot_msg_sent++;
                    bot_schedule_next(cur_ms, 200, 300);
                } else {
                    g_bot_msg_sent = 0;
                    conv_on_stdin("/skip");
                }
            }
        }

        if (nready == 0) continue;

        /* 1. 優先處理 Server 訊息，確保狀態機先同步再 accept Peer */
        if (g_server_fd >= 0 && FD_ISSET(g_server_fd, &rset)) {
            char tmp[MAX_LINE];
            ssize_t n = read(g_server_fd, tmp, sizeof(tmp));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) {
                } else {
                    on_server_lost();
                }
            } else {
                g_last_server_rx_ms = core_now_ms();
                for (size_t off = 0; off < (size_t)n && g_running; ) {
                    off += linebuf_feed(&g_lb_server, tmp + off, (size_t)n - off);
                    char line[LINE_BUF_SIZE];
                    int r;
                    while ((r = linebuf_next(&g_lb_server, line, sizeof(line))) != LB_NONE) {
                        if (r == LB_BAD) {
                            core_quit();
                            break;
                        }
                        handle_server_line(line);
                        if (!g_running) break;
                    }
                }
            }
        }
        if (!g_running) break;

        /* 2. 非阻塞 connect() 完成檢查 */
        if (g_peer_fd >= 0 && g_tcp_connecting && FD_ISSET(g_peer_fd, &wset)) {
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (getsockopt(g_peer_fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) < 0 || so_err != 0) {
                fail_handshake_and_wait();
            } else {
                on_peer_tcp_connected();
            }
        }

        /* 3. Accept 被動連線 */
        if (g_listen_fd >= 0 && FD_ISSET(g_listen_fd, &rset)) {
            struct sockaddr_in cli_addr;
            socklen_t cli_len = sizeof(cli_addr);
            int new_fd = accept(g_listen_fd, (struct sockaddr *)&cli_addr, &cli_len);
            if (new_fd >= 0) {
                if (g_state == STATE_WAIT_INBOUND && g_peer_fd < 0) {
                    set_socket_sndtimeo(new_fd, CONNECT_TIMEOUT_S);
                    g_peer_fd = new_fd;
                    set_peer_keepalive(new_fd);
                } else {
                    close(new_fd);
                }
            }
        }

        /* 4. 處理 STDIN（支援逐鍵 raw mode 與一般逐行模式） */
        if (!g_bot_mode && FD_ISSET(STDIN_FILENO, &rset)) {
            char tmp[MAX_LINE];
            ssize_t n = read(STDIN_FILENO, tmp, sizeof(tmp));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) {
                } else {
                    core_quit();
                    break;
                }
            } else if (g_stdin_raw) {
                /* 逐鍵模式：跳過 linebuf，逐 byte 以長度 1 字串交給 conv_on_stdin */
                for (ssize_t i = 0; i < n && g_running && g_stdin_raw; i++) {
                    char ch[2];
                    ch[0] = (tmp[i] == '\r') ? '\n' : tmp[i];
                    ch[1] = '\0';

                    if (g_state == STATE_SESSION_ACTIVE) {
                        conv_on_stdin(ch);
                    }
                    /* 一旦遊戲結束並呼叫 core_set_stdin_raw(0)，立刻丟棄同一次 read() 剩餘按鍵 */
                    if (!g_stdin_raw || g_state != STATE_SESSION_ACTIVE) {
                        break;
                    }
                }
            } else {
                /* 一般逐行模式 */
                int session_ended = 0;
                for (size_t off = 0; off < (size_t)n && g_running && !g_stdin_raw; ) {
                    off += linebuf_feed(&g_lb_stdin, tmp + off, (size_t)n - off);
                    char line[LINE_BUF_SIZE];
                    int r;
                    while ((r = linebuf_next(&g_lb_stdin, line, sizeof(line))) != LB_NONE) {
                        if (r == LB_BAD) {
                            printf("訊息過長\n");
                            fflush(stdout);
                        } else if (g_state == STATE_SESSION_ACTIVE) {
                            conv_on_stdin(line);
                            if (g_state != STATE_SESSION_ACTIVE) {
                                linebuf_init(&g_lb_stdin);
                                session_ended = 1;
                                break;
                            }
                            if (g_stdin_raw) {
                                break;
                            }
                        } else if (strcmp(line, "/quit") == 0) {
                            core_quit();
                            break;
                        }
                    }
                    if (session_ended || g_stdin_raw || !g_running) break;
                }
            }
        }

        /* 5. 處理 Peer 訊息與斷線 */
        if (g_peer_fd >= 0 && !g_tcp_connecting && FD_ISSET(g_peer_fd, &rset)) {
            char tmp[MAX_LINE];
            ssize_t n = read(g_peer_fd, tmp, sizeof(tmp));
            if (n <= 0) {
                if (n < 0 && errno == EINTR) {
                } else if (g_state == STATE_CONNECTING_PEER || g_state == STATE_WAIT_INBOUND) {
                    fail_handshake_and_wait();
                } else {
                    reset_peer_connection();
                    if (g_state == STATE_SESSION_ACTIVE) {
                        conv_on_peer_closed(core_now_ms());
                    }
                }
            } else {
                for (size_t off = 0; off < (size_t)n && g_running; ) {
                    off += linebuf_feed(&g_lb_peer, tmp + off, (size_t)n - off);
                    char line[LINE_BUF_SIZE];
                    int r;
                    while (g_state != STATE_WAIT_CONNECTED &&
                           (r = linebuf_next(&g_lb_peer, line, sizeof(line))) != LB_NONE) {
                        if (r == LB_BAD) {
                            if (g_state == STATE_CONNECTING_PEER || g_state == STATE_WAIT_INBOUND) {
                                fail_handshake_and_wait();
                            } else {
                                reset_peer_connection();
                                if (g_state == STATE_SESSION_ACTIVE) {
                                    conv_on_peer_closed(core_now_ms());
                                }
                            }
                            break;
                        }
                        if (g_state == STATE_SESSION_ACTIVE) {
                            conv_on_peer_line(line);
                            if (g_state != STATE_SESSION_ACTIVE) break;
                        } else {
                            handle_peer_line(line);
                        }
                        if (g_peer_fd < 0) break;
                    }
                    if (g_peer_fd < 0 || g_state == STATE_WAIT_CONNECTED) break;
                }
            }
        }
    }

    core_set_stdin_raw(0);
    if (g_listen_fd >= 0) close(g_listen_fd);
    if (g_peer_fd >= 0) close(g_peer_fd);
    if (g_server_fd >= 0) close(g_server_fd);
    return 0;
}
