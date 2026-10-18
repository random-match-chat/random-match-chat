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
#include <sys/types.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ===== 1. 核心狀態與全域變數 ===== */
typedef enum {
    STATE_DISCONNECTED = 0,
    STATE_WAIT_MATCH,       /* 等待 Server 配對 */
    STATE_SESSION_ACTIVE    /* P2P 對話進行中 (conv 接手) */
} CoreState;

static CoreState g_state = STATE_DISCONNECTED;
static int g_running = 1;

static int g_server_fd = -1;
static int g_listen_fd = -1;
static int g_peer_fd = -1;
static uint16_t g_my_listen_port = 0;

static char g_my_nick[NICK_BUF_SIZE];
static char g_my_tags[MAX_LINE];
static uint32_t g_match_id = 0;

/* 行緩衝區 */
static struct linebuf g_lb_stdin;
static struct linebuf g_lb_server;
static struct linebuf g_lb_peer;

/* ===== 2. 時間與網路寫入輔助函式 ===== */
static int64_t get_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (ts.tv_nsec / 1000000);
}

/* 完整寫入，處理 EINTR */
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

/* 傳送一行訊息給 Server */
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

/* ===== 3. client/core.h 規定的三大 API 實作 ===== */

int peer_send(const char *fmt, ...)
{
    if (g_peer_fd < 0) return -1; /* 無 peer 連線 */

    char buf[LINE_BUF_SIZE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    /* 長度檢查與防範格式錯誤 */
    if (n < 0 || n > (MAX_LINE - 1)) return -1;

    /* 防禦：不可含 '\n' 或 '\0'，避免夾帶第二則訊息 */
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
    /* 依合約：只有 /skip 時主動送 BYE 給對方 */
    if (strcmp(reason, DONE_SKIP) == 0 && g_peer_fd >= 0) {
        char bye_msg[8];
        int len = snprintf(bye_msg, sizeof(bye_msg), "%s\n", MSG_BYE);
        if (len > 0) write_all(g_peer_fd, bye_msg, (size_t)len);
    }

    /* 關閉 peer 連線 */
    if (g_peer_fd >= 0) {
        close(g_peer_fd);
        g_peer_fd = -1;
    }

    /* 通知 Server 本場對話結束原因 */
    if (g_server_fd >= 0 && g_match_id > 0) {
	if (server_send("%s %u %s", MSG_DONE, g_match_id, reason) < 0) {
            fprintf(stderr, "[Core] DONE 送出失敗，結束程式\n");
            core_quit();
            return;
        }
    }

    /* 重設 peer 緩衝與狀態，回到等待佇列 */
    linebuf_init(&g_lb_peer);
    linebuf_init(&g_lb_stdin);
    g_match_id = 0;
    g_state = STATE_WAIT_MATCH;
}

void core_quit(void)
{
    /* 離開程式：peer 在就送 BYE，送 QUIT 給 server 後標記結束 */
    if (g_peer_fd >= 0) {
        char bye_msg[8];
        int len = snprintf(bye_msg, sizeof(bye_msg), "%s\n", MSG_BYE);
        if (len > 0) write_all(g_peer_fd, bye_msg, (size_t)len);
        close(g_peer_fd);
        g_peer_fd = -1;
    }

    if (g_server_fd >= 0) {
        char quit_msg[8];
        int len = snprintf(quit_msg, sizeof(quit_msg), "%s\n", MSG_QUIT);
        if (len > 0) write_all(g_server_fd, quit_msg, (size_t)len);
        close(g_server_fd);
        g_server_fd = -1;
    }

    g_running = 0;
}

/* ===== 4. 基礎 Socket 建立 ===== */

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
    addr.sin_port = 0; /* 作業系統自動指派可用 Port */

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
    inet_pton(AF_INET, ip, &serv_addr.sin_addr);

    if (connect(fd, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* ===== 5. 訊息事件分發處理 ===== */

static void handle_server_line(const char *line)
{
    char cmd[32];
    if (sscanf(line, "%31s", cmd) != 1) return;

    if (strcmp(cmd, MSG_CONNECTED) == 0) {
        uint32_t mid;
        if (sscanf(line, "%*s %u", &mid) == 1) {
            g_match_id = mid;
            g_state = STATE_SESSION_ACTIVE;
            linebuf_init(&g_lb_stdin);
	    conv_start(1, "peer"); /* v0 骨架先觸發 conv 對話建立 */
        }
    } else if (strcmp(cmd, MSG_PEER_OFFLINE) == 0) {
        uint32_t mid;
        if (sscanf(line, "%*s %u", &mid) == 1 && mid == g_match_id) {
            conv_on_peer_offline();
        }
    } else if (strcmp(cmd, MSG_ABORT) == 0) {
        if (g_peer_fd >= 0) {
            close(g_peer_fd);
            g_peer_fd = -1;
        }
        g_match_id = 0;
        g_state = STATE_WAIT_MATCH;
    }
}

/* ===== 6. 主程式進入點與 Select 迴圈 ===== */

int main(int argc, char *argv[])
{
    if (argc < 5) {
        fprintf(stderr, "用法: %s <server_ip> <server_port> <nick> <tags>\n", argv[0]);
        return 1;
    }

    const char *server_ip = argv[1];
    int server_port = atoi(argv[2]);

    if (!proto_nick_valid(argv[3])) {
        fprintf(stderr, "錯誤: 暱稱格式不合法\n");
        return 1;
    }

    memset(g_my_nick, 0, sizeof(g_my_nick));
    strncpy(g_my_nick, argv[3], sizeof(g_my_nick) - 1);

    memset(g_my_tags, 0, sizeof(g_my_tags));
    strncpy(g_my_tags, argv[4], sizeof(g_my_tags) - 1);

    /* 忽略 SIGPIPE，防止斷線寫入 crash */
    signal(SIGPIPE, SIG_IGN);

    linebuf_init(&g_lb_stdin);
    linebuf_init(&g_lb_server);
    linebuf_init(&g_lb_peer);

    /* 1. 建立自身監聽 socket (取得 listen_port) */
    g_listen_fd = setup_listening_socket();
    if (g_listen_fd < 0) {
        perror("建立 listen socket 失敗");
        return 1;
    }

    /* 2. 連線至 Server 並登入 */
    g_server_fd = connect_to_server(server_ip, server_port);
    if (g_server_fd < 0) {
        perror("連線至 Server 失敗");
        close(g_listen_fd);
        return 1;
    }

    server_send("%s %s %u", MSG_LOGIN, g_my_nick, g_my_listen_port);
    server_send("%s %s", MSG_TAGS, g_my_tags);
    g_state = STATE_WAIT_MATCH;

    /* 3. 事件多工主迴圈 */
    while (g_running) {
        int64_t now_ms = get_now_ms();

        /* 由 conv 提供之逾時需求計算 select 等待時間 */
        int timeout_ms = conv_next_timeout_ms(now_ms);
        struct timeval tv;
        struct timeval *ptv = NULL;
        if (timeout_ms >= 0) {
            tv.tv_sec = timeout_ms / 1000;
            tv.tv_usec = (timeout_ms % 1000) * 1000;
            ptv = &tv;
        }

        fd_set rset;
        FD_ZERO(&rset);
        int maxfd = -1;

        /* 全時監聽 stdin */
	FD_SET(STDIN_FILENO, &rset);
	if (STDIN_FILENO > maxfd) maxfd = STDIN_FILENO;

        /* 監聽 Server 連線 */
        if (g_server_fd >= 0) {
            FD_SET(g_server_fd, &rset);
            if (g_server_fd > maxfd) maxfd = g_server_fd;
        }
        /* 監聽 Peer 連線 */
        if (g_peer_fd >= 0) {
            FD_SET(g_peer_fd, &rset);
            if (g_peer_fd > maxfd) maxfd = g_peer_fd;
        }

        int nready = select(maxfd + 1, &rset, NULL, NULL, ptv);

        /* 每次 select 返回必定呼叫 conv_on_tick 驅動狀態機計時 */
        conv_on_tick(get_now_ms());

        if (nready <= 0) continue;

        /* 處理 STDIN 輸入 */
        if (FD_ISSET(STDIN_FILENO, &rset)) {
            char tmp[MAX_LINE];
            ssize_t n = read(STDIN_FILENO, tmp, sizeof(tmp));
            if (n <= 0) {
		if (n < 0 && errno == EINTR) {} /* 被信號中斷，不視為 EOF */
		else {
		    core_quit();
		    break;
		}
	    } else {
		int session_ended = 0;
                for (size_t off = 0; off < (size_t)n; ) {
                    off += linebuf_feed(&g_lb_stdin, tmp + off, (size_t)n - off);
                    char line[LINE_BUF_SIZE];
                    int r;
                    while ((r = linebuf_next(&g_lb_stdin, line, sizeof(line))) != LB_NONE) {
                        if (r == LB_BAD) {
                            printf("訊息過長\n");
			    fflush(stdout);
                        } else if (r == LB_LINE) {
			    if (g_state == STATE_SESSION_ACTIVE) {
                                conv_on_stdin(line);
                                if (g_state != STATE_SESSION_ACTIVE) {
                                    linebuf_init(&g_lb_stdin);
				    session_ended = 1;
				    break;
                                }
                            } else if (g_state == STATE_WAIT_MATCH) {
                                if (strcmp(line, "/quit") == 0) {
                                    core_quit();
                                    break;
                                } 
                            }
                        }
                    }
		    
		    if (session_ended || !g_running) {
                        break;
                    }
                }
            }
        }

        /* 處理 Server 訊息 */
        if (g_server_fd >= 0 && FD_ISSET(g_server_fd, &rset)) {
            char tmp[MAX_LINE];
            ssize_t n = read(g_server_fd, tmp, sizeof(tmp));
            if (n <= 0) {
		if (n < 0 && errno == EINTR) {
                } else {
                    printf("與 Server 連線中斷\n");
                    core_quit();
                    break;
                }
            }
            for (size_t off = 0; off < (size_t)n; ) {
                off += linebuf_feed(&g_lb_server, tmp + off, (size_t)n - off);
                char line[LINE_BUF_SIZE];
                int r;
                while ((r = linebuf_next(&g_lb_server, line, sizeof(line))) != LB_NONE) {
		    if (r == LB_BAD) {
                        core_quit();
                        break;
                    } else if (r == LB_LINE) handle_server_line(line);

		    if (!g_running) break;
                }
            }
        }

        /* 處理 Peer 訊息與斷線 */
        if (g_peer_fd >= 0 && FD_ISSET(g_peer_fd, &rset)) {
            char tmp[MAX_LINE];
            ssize_t n = read(g_peer_fd, tmp, sizeof(tmp));
            if (n <= 0) {
		if (n < 0 && errno == EINTR) {
                } else {
                    close(g_peer_fd);
                    g_peer_fd = -1;
                    linebuf_init(&g_lb_peer);
                    if (g_state == STATE_SESSION_ACTIVE) {
                        conv_on_peer_closed(get_now_ms());
                    }
                }
            } else {
                for (size_t off = 0; off < (size_t)n; ) {
                    off += linebuf_feed(&g_lb_peer, tmp + off, (size_t)n - off);
                    char line[LINE_BUF_SIZE];
                    int r;
                    while ((r = linebuf_next(&g_lb_peer, line, sizeof(line))) != LB_NONE) {
			if (r == LB_BAD) {
		            close(g_peer_fd);
		            g_peer_fd = -1;
		            linebuf_init(&g_lb_peer);
		            if (g_state == STATE_SESSION_ACTIVE) {
		                conv_on_peer_closed(get_now_ms());
		            }
		            break;
		        } else if (r == LB_LINE){ 
			    conv_on_peer_line(line);
			    if (g_state != STATE_SESSION_ACTIVE) {
                                break;
                            }
			}
                    }

		    if (g_peer_fd < 0 || g_state != STATE_SESSION_ACTIVE) {
                        break;
                    }
                }
            }
        }
    }

    if (g_listen_fd >= 0) close(g_listen_fd);
    if (g_peer_fd >= 0)   close(g_peer_fd);
    if (g_server_fd >= 0) close(g_server_fd);
    return 0;
}
