/*
 * server/server.c -- Random Match Chat 的 server（thread-per-client）
 *
 * 設計說明：final-project/server-design.md
 *
 * 五條規則：
 *   R1 兩把鎖：g_lock 保護共享資料（users[]／matches[] 的「資料欄位」），
 *      每個 user 一把 wlock 保護「這條連線的寫出」（fd、wgen）。
 *   R2 上鎖順序：先 g_lock 再 wlock；持有 wlock 時絕不要 g_lock。
 *      實際上大部分地方一次只拿一把。
 *   R3 持有 g_lock 時不做 I/O：鎖內只改資料、把「要送什麼」放進 outbox，
 *      放鎖之後才 send_outbox()。（唯一例外：鎖內讀 16 bytes /dev/urandom 產生 token，
 *      它不會被任何 client 的行為卡住。）
 *   R4 slot 只由 owner thread 釋放；別的 thread 一律用 handle（slot＋uid）找人，
 *      拿到 wlock 後確認 fd >= 0 且 wgen == uid 才寫；寫失敗只 shutdown、不 close。
 *   R5 同一個人收到的訊息順序 = 決定順序：決定的當下（持 g_lock）先把訊息放進該使用者
 *      自己的佇列，放鎖後再由各 thread flush（持 wlock、依序寫）。佇列有自己的葉子鎖 qlock。
 *      （否則 thread X 的 ABORT 可能比 thread Y 的 MATCH 晚送到。）
 *
 * 編譯：make server_app（需要 common/linebuf.c、server/match.c）
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <limits.h>

#include "common/protocol.h"
#include "common/linebuf.h"
#include "server/match.h"

/* ===== 常數 ===== */
#define SERVER_PORT        9000
#define MAX_USERS          1024
#define MAX_MATCHES        MAX_USERS      /* 一個人最多在一個 match，所以不會比人數多 */
#define SEND_TIMEOUT_S     3              /* SO_SNDTIMEO；必須 < ROUND_DEADLINE_S */
#define PAIR_COOLDOWN_S    30             /* /skip 後不配回同一人的時間 */
#define THREAD_STACK_SIZE  (256 * 1024)   /* 每個 thread 的 stack */
#define OUT_MAX            4              /* 一個臨界區最多要送幾則（ABORT×2、SWAP×2…）*/
#define QMAX               16             /* 每個人的出訊息佇列長度（正常時只會有 0–2 則）*/
#define QLINE_SIZE         200            /* 最長的 server 訊息是 MATCH（< 170 bytes）*/
#ifndef MATCH_RELAX_S
#define MATCH_RELAX_S      60             /* 等待超過這個秒數，共同標籤門檻降為 0 */
#endif
_Static_assert(MATCH_MAX_LEN < QLINE_SIZE, "QLINE_SIZE too small for MATCH");
_Static_assert(SEND_TIMEOUT_S < ROUND_DEADLINE_S,
               "SO_SNDTIMEO must be shorter than the round deadline");
_Static_assert(THREAD_STACK_SIZE >= 16 * 1024, "stack must be >= PTHREAD_STACK_MIN");

/* ===== 資料結構 ===== */
enum ustate { U_FREE, U_NEW, U_LOGGED, U_WAITING, U_CONNECTING, U_CHATTING, U_CLOSING };
enum mstate { M_FREE, M_CONNECTING, M_CONNECTED };
enum { RES_NONE, RES_OK, RES_FAIL };

/* 「某個人」的身分證：slot 會重用，所以要連 uid 一起帶 */
struct handle {
    struct user *u;
    uint32_t     uid;
};

/* 出訊息佇列的一格（R5）*/
struct qmsg {
    uint32_t uid;                /* 這則是給哪一位使用者（slot 重用時用來丟掉過期的）*/
    size_t   len;
    char     line[QLINE_SIZE];   /* 含結尾 '\n' */
};

struct user {
    pthread_mutex_t wlock;       /* 啟動時 init 一次，永不 destroy */
    /* ---- 受 wlock 保護 ---- */
    int      fd;                 /* -1 = 沒有連線 */
    uint32_t wgen;               /* 這個 fd 屬於哪個 uid */
    _Atomic int wdead;           /* 寫出失敗、連線已被 shutdown：owner 不必再處理已收進來的資料 */
    /* ---- 受 qlock 保護（葉子鎖：持有它時不會再要別的鎖）---- */
    pthread_mutex_t qlock;
    struct qmsg q[QMAX];
    int      qhead, qcount;
    int      qbad;               /* 佇列滿了：這個人收不到訊息，要斷線 */
    /* ---- 受 g_lock 保護 ---- */
    uint32_t uid;                /* accept 時發號，單調遞增，永不重複（0 = 無）*/
    enum ustate state;
    char     nick[NICK_BUF_SIZE];
    char     ip[INET_ADDRSTRLEN];
    int      port;               /* LOGIN 帶來的 listen port */
    uint32_t tags;
    uint64_t seq;                /* 進入等待的序號 */
    int64_t  wait_since_ms;      /* 進入等待的時間（now_ms），重新等待時更新 */
    int      match;              /* matches[] 的 index，-1 = 沒有 */
    uint32_t last_peer_uid;      /* 上一個對象（0 = 沒有）*/
    int64_t  last_until_ms;      /* 到這個時間之前不能再配回 last_peer_uid */
};

struct match {
    uint32_t       id;           /* 0 = 空；單調遞增，不重用 */
    enum mstate    state;
    int            round;        /* 1 或 2 */
    struct handle  m[2];         /* m[0] = 等比較久的一方（第 1 輪的主動方）*/
    int            linked[2];    /* 這一側的人還「掛」在這個 match 上嗎 */
    int            result[2];    /* RES_NONE / RES_OK / RES_FAIL（本輪）*/
    char           token[TOKEN_BUF_SIZE];
    int64_t        deadline_ms;  /* 本輪的期限（CONNECTING 時有效）*/
};

/* outbox：這個臨界區「動過哪些人的佇列」，放鎖之後要對每個人 flush */
struct outbox {
    int           n;
    struct handle h[OUT_MAX];
};

/* ===== 全域 ===== */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static struct user  users[MAX_USERS];
static struct match matches[MAX_MATCHES];
static uint32_t g_next_uid = 1;
static uint32_t g_next_match_id = 1;
static uint64_t g_next_seq = 1;
static int      g_urandom_fd = -1;
static int      g_verbose;

/* match_pick 用的暫存區：放全域（只在持有 g_lock 時使用），不佔 thread stack */
static struct match_cand g_cand[MAX_USERS];
static struct user      *g_cand_user[MAX_USERS];

#define LOG(...) do { if (g_verbose) { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) < 0 && errno == EINTR)
        ;
}

/* ===== 寫出（小寫 writen：失敗回 -1，保留 errno，不 exit）===== */
static int writen(int fd, const char *buf, size_t n)
{
    int64_t start = now_ms();
    while (n > 0) {
        ssize_t w = write(fd, buf, n);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            return -1;                 /* EPIPE、ECONNRESET、EAGAIN（SO_SNDTIMEO 逾時）*/
        }
        buf += w;
        n -= (size_t)w;
        /* SO_SNDTIMEO 逾時時若已寫出一部分，write 回傳的是部分長度而不是錯誤；
         * 直接再寫剩下的會再等一次 timeout。所以整則訊息合計最多等 SEND_TIMEOUT_S。 */
        if (n > 0 && now_ms() - start >= (int64_t)SEND_TIMEOUT_S * 1000) {
            errno = EAGAIN;
            return -1;
        }
    }
    return 0;
}

/* ===== 出訊息：先入列（有順序），再 flush（持 wlock 依序寫）=====
 *
 * R5：決定的當下（還握著 g_lock）先把訊息放進「該使用者自己的佇列」，佇列順序 = 決定順序。
 * 放鎖之後，各 thread 只負責 flush：持 wlock、依序把佇列寫出去。
 * 若改成各自直接 write，同一個人的訊息可能亂序（例如 MATCH 比先前的 ABORT 先到）。
 * qlock 是葉子鎖：持有它時不再取其他鎖。 */
static void enqueue(struct user *u, uint32_t uid, const char *line, size_t len)
{
    pthread_mutex_lock(&u->qlock);
    if (u->qcount >= QMAX) {
        u->qbad = 1;                    /* 沒人讀、佇列滿了：之後 flush 會把這條連線關掉 */
    } else {
        struct qmsg *m = &u->q[(u->qhead + u->qcount) % QMAX];
        m->uid = uid;
        m->len = len;
        memcpy(m->line, line, len);
        u->qcount++;
    }
    pthread_mutex_unlock(&u->qlock);
}

/* 把某個人的佇列依序倒出去寫。R3：不可持有 g_lock。R4：寫失敗只 shutdown、不 close。 */
static void flush_user(struct handle h)
{
    struct user *u = h.u;
    pthread_mutex_lock(&u->wlock);              /* 同一時間只有一個 thread 在倒這個人的佇列 */
    for (;;) {
        struct qmsg m;
        int have = 0, bad = 0;
        pthread_mutex_lock(&u->qlock);
        if (u->qbad) {
            bad = 1;
        } else if (u->qcount > 0) {
            m = u->q[u->qhead];
            u->qhead = (u->qhead + 1) % QMAX;
            u->qcount--;
            have = 1;
        }
        pthread_mutex_unlock(&u->qlock);

        if (bad) {                              /* 佇列滿了：連線視為死亡 */
            if (u->fd >= 0 && u->wgen == h.uid) {
                atomic_store(&u->wdead, 1);
                shutdown(u->fd, SHUT_RDWR);
            }
            break;
        }
        if (!have)
            break;
        if (u->fd < 0 || u->wgen != m.uid)      /* 過期（對方已離開／slot 已換人）：丟掉 */
            continue;
        if (writen(u->fd, m.line, m.len) < 0) {
            /* 連線已死或慢到逾時（SO_SNDTIMEO）：叫 owner 的 read 返回，由 owner 收屍 */
            atomic_store(&u->wdead, 1);
            shutdown(u->fd, SHUT_RDWR);
            pthread_mutex_lock(&u->qlock);
            u->qhead = u->qcount = 0;           /* 這條連線不會再收到東西了 */
            pthread_mutex_unlock(&u->qlock);
            break;
        }
    }
    pthread_mutex_unlock(&u->wlock);
}

/* 格式化後入列，並記下「放鎖後要 flush 誰」。持有 g_lock 或不持有都可以呼叫。 */
static void ob_add(struct outbox *ob, struct user *u, uint32_t uid, const char *fmt, ...)
{
    if (ob->n >= OUT_MAX) {
        fprintf(stderr, "BUG: outbox overflow\n");
        abort();
    }
    char line[QLINE_SIZE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 1, fmt, ap);   /* 留 1 byte 給 '\n' */
    va_end(ap);
    if (n < 0 || n >= (int)sizeof line - 1) {
        fprintf(stderr, "BUG: message too long\n");
        abort();
    }
    line[n] = '\n';
    LOG("-> uid %u: %.*s", uid, n, line);
    enqueue(u, uid, line, (size_t)n + 1);
    ob->h[ob->n].u = u;
    ob->h[ob->n].uid = uid;
    ob->n++;
}

/* R3：必須在「沒有持有 g_lock」時呼叫 */
static void send_outbox(struct outbox *ob)
{
    for (int i = 0; i < ob->n; i++)
        flush_user(ob->h[i]);
    ob->n = 0;
}

static void send_error(struct user *u, uint32_t uid, const char *reason)
{
    struct outbox ob = { .n = 0 };
    ob_add(&ob, u, uid, "%s %s", MSG_ERROR, reason);
    send_outbox(&ob);
}

static void send_pong(struct user *u, uint32_t uid)
{
    struct outbox ob = { .n = 0 };
    ob_add(&ob, u, uid, "%s", MSG_PONG);
    send_outbox(&ob);
}

/* ===== 以下函式都要「持有 g_lock」時呼叫 ===== */

static void match_free(struct match *m)
{
    memset(m, 0, sizeof *m);       /* id = 0、state = M_FREE */
}

static int side_of(const struct match *m, const struct user *u)
{
    return m->m[0].u == u ? 0 : 1;
}

/* 第 round 輪，side 這一側的角色 */
static const char *role_of(int round, int side)
{
    return ((side == 0) == (round == 1)) ? ROLE_CONNECT : ROLE_LISTEN;
}

static void user_to_waiting(struct user *u)
{
    u->state = U_WAITING;
    u->seq = g_next_seq++;
    u->match = -1;
    u->wait_since_ms = now_ms();
}

static void note_last_peer(struct user *u, uint32_t peer_uid, int64_t now)
{
    u->last_peer_uid = peer_uid;
    u->last_until_ms = now + (int64_t)PAIR_COOLDOWN_S * 1000;
}

static void tags_to_str(uint32_t bits, char *out, size_t size)
{
    out[0] = '\0';
    size_t used = 0;
    for (int i = 0; i < NUM_TAGS; i++) {
        if (!(bits & ((uint32_t)1 << i)))
            continue;
        int n = snprintf(out + used, size - used, "%s%s", used ? "," : "", TAG_NAMES[i]);
        if (n < 0 || (size_t)n >= size - used)
            break;
        used += (size_t)n;
    }
}

static int gen_token(char *out)       /* out 至少 TOKEN_BUF_SIZE；成功回 0 */
{
    unsigned char raw[TOKEN_BYTES];
    size_t got = 0;
    while (got < sizeof raw) {
        ssize_t r = read(g_urandom_fd, raw + got, sizeof raw - got);
        if (r < 0 && errno == EINTR)
            continue;
        if (r <= 0)
            return -1;
        got += (size_t)r;
    }
    for (int i = 0; i < TOKEN_BYTES; i++)
        snprintf(out + 2 * i, 3, "%02x", raw[i]);
    return 0;
}

/* can_pair：對稱（兩個方向都查）；只判斷、不改狀態、不上鎖（match.h 的契約）*/
struct pair_ctx { int64_t now; };

static int can_pair_cb(void *ctx, int i, int j)
{
    int64_t now = ((struct pair_ctx *)ctx)->now;
    const struct user *a = g_cand_user[i], *b = g_cand_user[j];
    if (a->last_peer_uid == b->uid && now < a->last_until_ms)
        return 0;
    if (b->last_peer_uid == a->uid && now < b->last_until_ms)
        return 0;
    return 1;
}

/* 挑一對、建立 match、把雙方改成 CONNECTING、把 MATCH 放進 outbox。成功回 1。
 * 「挑人＋改狀態」都在同一次持鎖內完成。 */
static int try_match_once(struct outbox *ob, int64_t now)
{
    int n = 0;
    for (int i = 0; i < MAX_USERS; i++) {
        struct user *u = &users[i];
        if (u->state != U_WAITING)
            continue;
        g_cand[n].tags = u->tags;
        g_cand[n].seq = u->seq;
        g_cand[n].min_common = (now - u->wait_since_ms >= (int64_t)MATCH_RELAX_S * 1000)
                                ? 0 : MATCH_MIN_COMMON;
        g_cand_user[n] = u;
        n++;
    }
    if (n < 2)
        return 0;

    struct pair_ctx ctx = { now };
    struct pair p;
    if (!match_pick(g_cand, n, can_pair_cb, &ctx, &p))
        return 0;

    int idx = -1;
    for (int i = 0; i < MAX_MATCHES; i++)
        if (matches[i].id == 0) { idx = i; break; }
    if (idx < 0) {
        fprintf(stderr, "BUG: no free match slot\n");
        return 0;
    }

    struct user *a = g_cand_user[p.first];     /* 等比較久：第 1 輪主動方 */
    struct user *b = g_cand_user[p.second];
    struct match *m = &matches[idx];
    match_free(m);
    if (gen_token(m->token) < 0) {
        fprintf(stderr, "gen_token failed\n");
        match_free(m);
        return 0;
    }
    m->id = g_next_match_id++;
    if (g_next_match_id == 0)
        g_next_match_id = 1;
    m->state = M_CONNECTING;
    m->round = 1;
    m->m[0].u = a; m->m[0].uid = a->uid;
    m->m[1].u = b; m->m[1].uid = b->uid;
    m->linked[0] = m->linked[1] = 1;
    m->result[0] = m->result[1] = RES_NONE;
    m->deadline_ms = now + (int64_t)ROUND_DEADLINE_S * 1000;

    a->state = b->state = U_CONNECTING;
    a->match = b->match = idx;

    char common[MAX_TAGS_PER_USER * (MAX_TAG_NAME + 1) + NUM_TAGS * (MAX_TAG_NAME + 1)];
    tags_to_str(a->tags & b->tags, common, sizeof common);

    /* 先送 listen 方（b），再送 connect 方（a）：降低「連入比 MATCH 先到」的機率 */
    ob_add(ob, b, b->uid, "%s %u %s %s %d %s %s %s", MSG_MATCH, m->id,
           a->nick, a->ip, a->port, m->token, ROLE_LISTEN, common);
    ob_add(ob, a, a->uid, "%s %u %s %s %d %s %s %s", MSG_MATCH, m->id,
           b->nick, b->ip, b->port, m->token, ROLE_CONNECT, common);
    LOG("match %u: %s(uid %u) connect -> %s(uid %u)", m->id, a->nick, a->uid, b->nick, b->uid);
    return 1;
}

/* 一個 match 的本輪結果有變化（或逾時補成 fail）後，判定下一步。
 * 判定只會發生一次：判定後 round／result 已經改了，晚到的回報會被丟棄。 */
static void match_decide(struct outbox *ob, struct match *m, int64_t now)
{
    int any_fail = (m->result[0] == RES_FAIL || m->result[1] == RES_FAIL);

    if (!any_fail && m->result[0] == RES_OK && m->result[1] == RES_OK) {
        m->state = M_CONNECTED;
        for (int s = 0; s < 2; s++) {
            m->m[s].u->state = U_CHATTING;
            ob_add(ob, m->m[s].u, m->m[s].uid, "%s %u", MSG_CONNECTED, m->id);
        }
        LOG("match %u: CONNECTED (round %d)", m->id, m->round);
        return;
    }
    if (!any_fail)
        return;                         /* 還在等另一方 */

    if (m->round == CONN_ROUND_1) {     /* 第 1 輪失敗 → 換方向 */
        m->round = CONN_ROUND_2;
        m->result[0] = m->result[1] = RES_NONE;
        m->deadline_ms = now + (int64_t)ROUND_DEADLINE_S * 1000;
        /* 先送 listen 方，再送 connect 方 */
        for (int pass = 0; pass < 2; pass++) {
            for (int s = 0; s < 2; s++) {
                const char *role = role_of(m->round, s);
                int is_listen = (strcmp(role, ROLE_LISTEN) == 0);
                if ((pass == 0) == is_listen)
                    ob_add(ob, m->m[s].u, m->m[s].uid, "%s %u %d %s",
                           MSG_SWAP, m->id, m->round, role);
            }
        }
        LOG("match %u: SWAP -> round 2", m->id);
        return;
    }

    /* 第 2 輪也失敗 → 放棄，雙方回等待，並記「上一個對象」避免馬上又配回來 */
    LOG("match %u: ABORT", m->id);
    for (int s = 0; s < 2; s++) {
        struct user *u = m->m[s].u;
        uint32_t other_uid = m->m[1 - s].uid;
        ob_add(ob, u, m->m[s].uid, "%s %u", MSG_ABORT, m->id);
        note_last_peer(u, other_uid, now);
        user_to_waiting(u);
    }
    match_free(m);
}

/* 這個人要離開（斷線、QUIT、協定違規）：把他從 match 拆下來。 */
static void user_leave_match_on_close(struct outbox *ob, struct user *u)
{
    if (u->match < 0)
        return;
    struct match *m = &matches[u->match];
    int me = side_of(m, u), other = 1 - me;
    m->linked[me] = 0;
    u->match = -1;

    if (!m->linked[other]) {
        match_free(m);                  /* 兩側都離開了 */
        return;
    }
    struct user *o = m->m[other].u;
    if (m->state == M_CONNECTING) {
        /* 連線階段對方消失：留下的人 ABORT 回等待（對方已不在，不用記冷卻）*/
        ob_add(ob, o, m->m[other].uid, "%s %u", MSG_ABORT, m->id);
        user_to_waiting(o);
        match_free(m);
    } else {
        /* 對話中：只通知還掛在 match 上的人；他之後會自己送 DONE peer_offline */
        ob_add(ob, o, m->m[other].uid, "%s %u", MSG_PEER_OFFLINE, m->id);
    }
}

/* ===== 配對流程（需要時由各 thread／計時 thread 呼叫；呼叫時不持鎖）===== */
static void run_matching(void)
{
    for (;;) {
        struct outbox ob = { .n = 0 };
        pthread_mutex_lock(&g_lock);
        int made = try_match_once(&ob, now_ms());
        pthread_mutex_unlock(&g_lock);
        send_outbox(&ob);               /* R3：放鎖之後才送 */
        if (!made)
            break;
    }
}

#ifdef RMC_DEBUG
/* 不變式檢查（只在 -DRMC_DEBUG 編譯時由計時 thread 每秒呼叫）*/
static void check_invariants(void)
{
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_USERS; i++) {
        struct user *u = &users[i];
        if (u->match >= 0) {
            struct match *m = &matches[u->match];
            int ok = (m->id != 0);
            if (ok) {
                int s = side_of(m, u);
                ok = m->linked[s] && m->m[s].u == u && m->m[s].uid == u->uid;
                if (u->state == U_CONNECTING) ok = ok && m->state == M_CONNECTING;
                else if (u->state == U_CHATTING) ok = ok && m->state == M_CONNECTED;
                else ok = 0;
            }
            if (!ok) { fprintf(stderr, "INVARIANT: user %d bad match link\n", i); abort(); }
        } else if (u->state == U_CONNECTING || u->state == U_CHATTING) {
            fprintf(stderr, "INVARIANT: user %d state %d without match\n", i, u->state);
            abort();
        }
        if (u->state == U_FREE && u->match != -1) {
            fprintf(stderr, "INVARIANT: free user %d has match\n", i); abort();
        }
    }
    for (int i = 0; i < MAX_MATCHES; i++) {
        struct match *m = &matches[i];
        if (m->id == 0)
            continue;
        if (!m->linked[0] && !m->linked[1]) { fprintf(stderr, "INVARIANT: orphan match %d\n", i); abort(); }
        if (m->state == M_CONNECTING && !(m->linked[0] && m->linked[1])) {
            fprintf(stderr, "INVARIANT: connecting match %d missing a side\n", i); abort();
        }
        for (int s = 0; s < 2; s++)
            if (m->linked[s] && m->m[s].u->match != i) {
                fprintf(stderr, "INVARIANT: match %d side %d not linked back\n", i, s); abort();
            }
    }
    if (getenv("RMC_STATS")) {          /* 洩漏檢查：全部 client 離開後兩個數字都該是 0 */
        int nu = 0, nm = 0;
        for (int i = 0; i < MAX_USERS; i++)
            nu += (users[i].state != U_FREE);
        for (int i = 0; i < MAX_MATCHES; i++)
            nm += (matches[i].id != 0);
        fprintf(stderr, "STATS users=%d matches=%d\n", nu, nm);
    }
    pthread_mutex_unlock(&g_lock);
}
#endif

/* ===== 解析 ===== */

/* 以單一空白切欄位（原地修改）。空欄位（連續空白、行首／行尾空白）→ -1。 */
static int split_fields(char *line, char *argv[], int max)
{
    int argc = 0;
    char *p = line;
    for (;;) {
        if (argc >= max)
            return -1;
        argv[argc++] = p;
        char *sp = strchr(p, ' ');
        if (p == sp || *p == '\0')
            return -1;
        if (sp == NULL)
            return argc;
        *sp = '\0';
        p = sp + 1;
    }
}

static int parse_u32(const char *s, uint32_t *out)    /* 純十進位數字，最多 10 位 */
{
    size_t n = strlen(s);
    if (n < 1 || n > 10)
        return -1;
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9')
            return -1;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    if (v > UINT32_MAX)
        return -1;
    *out = (uint32_t)v;
    return 0;
}

/* "music,game" → bitmask；不合法回 0（1–5 個、不重複、都認得、不能有空標籤）。
 * 不用 strtok_r：它會把連續的逗號當成一個，"music,"、",music"、"music,,game" 都會被放行。 */
static uint32_t parse_tags(const char *s)
{
    uint32_t bits = 0;
    int count = 0;
    for (;;) {
        const char *end = strchr(s, ',');
        size_t len = end ? (size_t)(end - s) : strlen(s);
        if (len == 0 || len > MAX_TAG_NAME)
            return 0;                   /* 空標籤（含首尾、連續逗號）或過長 */
        char name[MAX_TAG_NAME + 1];
        memcpy(name, s, len);
        name[len] = '\0';
        uint32_t b = proto_tag_bit(name);
        if (b == 0 || (bits & b))
            return 0;
        bits |= b;
        if (++count > MAX_TAGS_PER_USER)
            return 0;
        if (!end)
            return bits;
        s = end + 1;
    }
}

/* ===== 每個訊息的處理（在 owner thread 裡，不持鎖進來）===== */

/* 規則：「檢查狀態＋修改狀態」在同一次持有 g_lock 期間完成（check-then-act）。 */

static void h_login(struct user *u, uint32_t uid, int argc, char **argv)
{
    uint32_t port;
    if (argc != 3 || parse_u32(argv[2], &port) < 0 || port < 1 || port > 65535) {
        send_error(u, uid, ERR_BAD_MSG);
        return;
    }
    if (!proto_nick_valid(argv[1])) {
        send_error(u, uid, ERR_BAD_NICK);
        return;
    }
    const char *err = NULL;
    pthread_mutex_lock(&g_lock);
    if (u->state != U_NEW) {
        err = ERR_BAD_STATE;
    } else {
        strcpy(u->nick, argv[1]);
        u->port = (int)port;
        u->state = U_LOGGED;
    }
    pthread_mutex_unlock(&g_lock);
    if (err)
        send_error(u, uid, err);
}

static void h_tags(struct user *u, uint32_t uid, int argc, char **argv)
{
    uint32_t bits;
    if (argc != 2 || (bits = parse_tags(argv[1])) == 0) {
        send_error(u, uid, argc == 2 ? ERR_BAD_TAGS : ERR_BAD_MSG);
        return;
    }
    const char *err = NULL;
    pthread_mutex_lock(&g_lock);
    if (u->state == U_LOGGED) {
        u->tags = bits;
        user_to_waiting(u);             /* 進入等待，拿新的 seq */
    } else if (u->state == U_WAITING) {
        u->tags = bits;                 /* 等待中改標籤：保留原本的 seq */
    } else {
        err = ERR_BAD_STATE;
    }
    pthread_mutex_unlock(&g_lock);
    if (err) {
        send_error(u, uid, err);
        return;
    }
    run_matching();
}

static void h_conn_result(struct user *u, uint32_t uid, int argc, char **argv)
{
    uint32_t id, round;
    int result;
    if (argc != 4 || parse_u32(argv[1], &id) < 0 || parse_u32(argv[2], &round) < 0 ||
        (round != CONN_ROUND_1 && round != CONN_ROUND_2)) {
        send_error(u, uid, ERR_BAD_MSG);
        return;
    }
    if (strcmp(argv[3], RESULT_OK) == 0)        result = RES_OK;
    else if (strcmp(argv[3], RESULT_FAIL) == 0) result = RES_FAIL;
    else { send_error(u, uid, ERR_BAD_MSG); return; }

    struct outbox ob = { .n = 0 };
    const char *err = NULL;
    pthread_mutex_lock(&g_lock);
    switch (u->state) {
    case U_NEW: case U_LOGGED:
        err = ERR_BAD_STATE;
        break;
    case U_CONNECTING: {
        struct match *m = &matches[u->match];
        int side = side_of(m, u);
        /* 過期（match id 或輪次不符）、重複回報 → 靜靜丟棄 */
        if (m->id != id || (uint32_t)m->round != round || m->result[side] != RES_NONE)
            break;
        m->result[side] = result;
        match_decide(&ob, m, now_ms());
        break;
    }
    default:                            /* WAITING／CHATTING／CLOSING：過期，丟棄 */
        break;
    }
    pthread_mutex_unlock(&g_lock);
    if (err)
        send_error(u, uid, err);
    send_outbox(&ob);
    run_matching();                     /* ABORT 會讓人回到等待 */
}

static void h_done(struct user *u, uint32_t uid, int argc, char **argv)
{
    uint32_t id;
    if (argc != 3 || parse_u32(argv[1], &id) < 0) {
        send_error(u, uid, ERR_BAD_MSG);
        return;
    }
    int record;   /* skip／peer_bye／peer_lost 要記上一個對象；peer_offline 不記 */
    if (strcmp(argv[2], DONE_SKIP) == 0 || strcmp(argv[2], DONE_PEER_BYE) == 0 ||
        strcmp(argv[2], DONE_PEER_LOST) == 0)
        record = 1;
    else if (strcmp(argv[2], DONE_PEER_OFFLINE) == 0)
        record = 0;
    else { send_error(u, uid, ERR_BAD_MSG); return; }

    const char *err = NULL;
    pthread_mutex_lock(&g_lock);
    switch (u->state) {
    case U_NEW: case U_LOGGED: case U_CONNECTING:
        err = ERR_BAD_STATE;
        break;
    case U_CHATTING: {
        struct match *m = &matches[u->match];
        if (m->id != id)
            break;                      /* 過期：丟棄 */
        int me = side_of(m, u), other = 1 - me;
        if (record)
            note_last_peer(u, m->m[other].uid, now_ms());
        m->linked[me] = 0;              /* 我離開 match；對方若也離開了就釋放 */
        if (!m->linked[other])
            match_free(m);
        user_to_waiting(u);             /* 同時把 u->match 設為 -1 */
        break;
    }
    default:                            /* WAITING／CLOSING：過期，丟棄 */
        break;
    }
    pthread_mutex_unlock(&g_lock);
    if (err) {
        send_error(u, uid, err);
        return;
    }
    run_matching();
}

/* 回 0 = 繼續；-1 = 關閉這條連線 */
static int handle_line(struct user *u, uint32_t uid, char *line)
{
    char *argv[5];
    int argc = split_fields(line, argv, 5);
    if (argc < 1) {
        send_error(u, uid, ERR_BAD_MSG);
        return 0;
    }
    const char *cmd = argv[0];
    LOG("<- uid %u: %s (%d fields)", uid, cmd, argc);

    if (strcmp(cmd, MSG_LOGIN) == 0)             h_login(u, uid, argc, argv);
    else if (strcmp(cmd, MSG_TAGS) == 0)         h_tags(u, uid, argc, argv);
    else if (strcmp(cmd, MSG_CONN_RESULT) == 0)  h_conn_result(u, uid, argc, argv);
    else if (strcmp(cmd, MSG_DONE) == 0)         h_done(u, uid, argc, argv);
    else if (strcmp(cmd, MSG_QUIT) == 0)         return argc == 1 ? -1 : (send_error(u, uid, ERR_BAD_MSG), 0);
    else if (strcmp(cmd, MSG_PING) == 0)         return argc == 1 ? (send_pong(u, uid),0) : (send_error(u, uid, ERR_BAD_MSG), 0);
    else                                         send_error(u, uid, ERR_BAD_MSG);   /* DECLINE 是進階 */
    return 0;
}

/* ===== 一個 client 一個 thread ===== */

/* R4：持 wlock 才 close、設 fd = -1。之後任何拿著舊 handle 的 writer 都會看到 -1 而放棄。 */
static void user_close_fd(struct user *u, int fd)
{
    pthread_mutex_lock(&u->wlock);
    close(fd);
    u->fd = -1;
    u->wgen = 0;
    pthread_mutex_unlock(&u->wlock);
}

static void user_slot_free(struct user *u)
{
    pthread_mutex_lock(&u->qlock);      /* 丟掉還沒送出的過期訊息 */
    u->qhead = u->qcount = 0;
    u->qbad = 0;
    pthread_mutex_unlock(&u->qlock);
    pthread_mutex_lock(&g_lock);
    u->state = U_FREE;
    u->match = -1;
    pthread_mutex_unlock(&g_lock);
}

/* owner 收屍的固定順序（R4）：
 *   1 shutdown：叫醒可能卡在 write 的 writer
 *   2 鎖內標 CLOSING＋離開 match，決定要通知誰
 *   3 放鎖後送通知
 *   4 持 wlock 時 close、fd = -1
 *   5 鎖內把 slot 設成 FREE（此後才可能被新連線拿走）*/
static void client_cleanup(struct user *u, int fd)
{
    shutdown(fd, SHUT_RDWR);

    struct outbox ob = { .n = 0 };
    pthread_mutex_lock(&g_lock);
    u->state = U_CLOSING;               /* 不再是配對候選，也不會被當成可通知的對象 */
    user_leave_match_on_close(&ob, u);
    pthread_mutex_unlock(&g_lock);
    send_outbox(&ob);

    user_close_fd(u, fd);
    user_slot_free(u);
    LOG("slot cleaned (fd %d)", fd);
    run_matching();                     /* 被 ABORT 的人回到等待，可能馬上有新對象 */
}

static void *client_thread(void *arg)
{
    struct user *u = arg;
    uint32_t uid = u->uid;      /* accept 迴圈在 pthread_create 之前就設好了 */
    int fd = u->fd;             /* 同上；之後只有我（owner）會把它設成 -1 */
    struct linebuf lb;
    linebuf_init(&lb);

    char tmp[MAX_LINE];
    char line[LINE_BUF_SIZE];
    int stop = 0;
    while (!stop) {
        ssize_t n = read(fd, tmp, sizeof tmp);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            break;                      /* EOF、ECONNRESET，或別的 thread 對我 shutdown */
        for (size_t off = 0; off < (size_t)n && !stop; ) {
            off += linebuf_feed(&lb, tmp + off, (size_t)n - off);
            int r;
            while (!stop && (r = linebuf_next(&lb, line, sizeof line)) != LB_NONE) {
                if (atomic_load(&u->wdead)) {   /* 寫出已失敗：不再處理剩下的資料 */
                    stop = 1;
                } else if (r == LB_BAD) {      /* 過長或含 '\0'：協定違規，關連線 */
                    stop = 1;
                } else if (handle_line(u, uid, line) < 0) {
                    stop = 1;
                }
            }
        }
    }
    client_cleanup(u, fd);
    return NULL;
}

/* ===== 計時 thread：每秒處理逾時的 match，並再試一次配對 ===== */
static void *timer_thread(void *arg)
{
    (void)arg;
    for (;;) {
        sleep_ms(1000);
        for (;;) {
            struct outbox ob = { .n = 0 };
            int found = 0;
            pthread_mutex_lock(&g_lock);
            int64_t now = now_ms();
            for (int i = 0; i < MAX_MATCHES && !found; i++) {
                struct match *m = &matches[i];
                if (m->id != 0 && m->state == M_CONNECTING && now >= m->deadline_ms) {
                    for (int s = 0; s < 2; s++)         /* 沒回報的人視為 fail */
                        if (m->result[s] == RES_NONE)
                            m->result[s] = RES_FAIL;
                    match_decide(&ob, m, now);          /* 一個臨界區只處理一個 match */
                    found = 1;
                }
            }
            pthread_mutex_unlock(&g_lock);
            send_outbox(&ob);
            if (!found)
                break;
        }
        /* 冷卻到期時沒有任何事件會觸發配對（例如只有兩個人），所以每秒都要試一次 */
        run_matching();
#ifdef RMC_DEBUG
        check_invariants();
#endif
    }
    return NULL;
}

/* ===== main ===== */
static int start_thread(void *(*fn)(void *), void *arg)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, THREAD_STACK_SIZE);
    pthread_t tid;
    int rc = pthread_create(&tid, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc;                          /* pthread_* 回傳錯誤碼，不設 errno */
}

int main(int argc, char **argv)
{
    int port = SERVER_PORT;
    if (argc >= 2)
        port = atoi(argv[1]);
    g_verbose = getenv("RMC_VERBOSE") != NULL;

    signal(SIGPIPE, SIG_IGN);           /* 寫到已斷的連線回 -1，不殺整個 process */

    g_urandom_fd = open("/dev/urandom", O_RDONLY);
    if (g_urandom_fd < 0) {
        perror("open /dev/urandom");
        return 1;
    }
    for (int i = 0; i < MAX_USERS; i++) {
        pthread_mutex_init(&users[i].wlock, NULL);
        pthread_mutex_init(&users[i].qlock, NULL);
        users[i].fd = -1;
        users[i].match = -1;
        users[i].state = U_FREE;
    }

    int listenfd = socket(AF_INET, SOCK_STREAM, 0);   /* 只支援 IPv4（protocol.h）*/
    if (listenfd < 0) { perror("socket"); return 1; }
    int on = 1;
    setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(listenfd, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("bind"); return 1; }
    if (listen(listenfd, 1024) < 0) { perror("listen"); return 1; }

    int rc = start_thread(timer_thread, NULL);
    if (rc != 0) {
        fprintf(stderr, "timer thread: %s\n", strerror(rc));
        return 1;
    }
    fprintf(stderr, "server listening on port %d\n", port);

    for (;;) {
        struct sockaddr_in cli;
        socklen_t len = sizeof cli;
        int connfd = accept(listenfd, (struct sockaddr *)&cli, &len);
        if (connfd < 0) {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            perror("accept");           /* EMFILE 等：不要 exit，也不要空轉 */
            sleep_ms(100);
            continue;
        }

        struct timeval tv = { SEND_TIMEOUT_S, 0 };      /* 慢 client 的 write 會逾時 */
        if (setsockopt(connfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv) < 0) {
            perror("setsockopt SO_SNDTIMEO");
            close(connfd);
            continue;
        }

        tv.tv_sec = HB_TIMEOUT_S;
        if (setsockopt(connfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) < 0) {
            perror("setsockopt SO_RCVTIMEO");
            close(connfd);
            continue;
        }

        /* 找空 slot＋發 uid（一次持鎖）*/
        struct user *u = NULL;
        uint32_t uid = 0;
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < MAX_USERS; i++) {
            if (users[i].state == U_FREE) {
                u = &users[i];
                uid = g_next_uid++;
                u->uid = uid;
                u->state = U_NEW;
                u->nick[0] = '\0';
                u->port = 0;
                u->tags = 0;
                u->seq = 0;
                u->wait_since_ms = 0;
                u->match = -1;
                u->last_peer_uid = 0;
                u->last_until_ms = 0;
                inet_ntop(AF_INET, &cli.sin_addr, u->ip, sizeof u->ip);
                break;
            }
        }
        pthread_mutex_unlock(&g_lock);

        if (u == NULL) {                /* 滿了：回 server_full（小訊息，不會卡）後關閉 */
            const char *msg = MSG_ERROR " " ERR_SERVER_FULL "\n";
            writen(connfd, msg, strlen(msg));
            close(connfd);
            continue;
        }

        pthread_mutex_lock(&u->wlock);
        u->fd = connfd;
        u->wgen = uid;
        atomic_store(&u->wdead, 0);
        pthread_mutex_unlock(&u->wlock);

        rc = start_thread(client_thread, u);   /* 傳 &users[i]：每個 slot 位址不同 */
        if (rc != 0) {
            /* 失敗：thread 沒有誕生，所有權沒有轉移，由 main 自己收尾，server 繼續 accept */
            fprintf(stderr, "pthread_create: %s\n", strerror(rc));
            pthread_mutex_lock(&g_lock);
            u->state = U_CLOSING;
            pthread_mutex_unlock(&g_lock);
            user_close_fd(u, connfd);
            user_slot_free(u);
        }
    }
}
