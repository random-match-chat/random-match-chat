/* games/rps.c 的單元測試。
 * 不需要網路、也不連結 core.c／game.c：peer_send、core_set_stdin_raw 與
 * game_end／game_abort／game_timeout 都用假的取代，只透過 rps_ops 操作遊戲。
 * 假的 game_* 與真的框架一樣，會在返回前呼叫一次 on_end。
 * 編譯與執行：make test_rps（需要 libssl-dev，連結 -lcrypto） */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <openssl/sha.h>
#include "games/game.h"
#include "client/core.h"

/* ---------- 測試框架 ---------- */
static int checks, failures;

#define CHECK(c) do { \
    checks++; \
    if (!(c)) { failures++; fprintf(stderr, "    FAIL line %d: %s\n", __LINE__, #c); } \
} while (0)

/* ---------- 假的 core：記錄 peer_send ---------- */
static char sent[32][160];
static int  nsent;
static int  send_fail;

int peer_send(const char *fmt, ...)
{
    va_list ap;
    if (send_fail) return -1;
    va_start(ap, fmt);
    vsnprintf(sent[nsent < 32 ? nsent : 31], sizeof sent[0], fmt, ap);
    va_end(ap);
    nsent++;
    return 0;
}

void core_set_stdin_raw(int on) { (void)on; }

/* ---------- 假的框架：記錄遊戲怎麼結束，並呼叫 on_end ---------- */
static struct {
    int  end_n, abort_n, timeout_n;
    char reason[16];
    int  loser_is_host;
} ev;

static void fire_on_end(enum game_end_cause c, const char *reason)
{
    struct game_end e = { c, GAME_OUTCOME_NONE, reason };
    rps_ops.on_end(&e);
}

void game_end(void)
{
    ev.end_n++;
    fire_on_end(GAME_END_NORMAL, NULL);
}

void game_abort(const char *reason)
{
    ev.abort_n++;
    snprintf(ev.reason, sizeof ev.reason, "%s", reason);
    fire_on_end(GAME_END_LOCAL_ABORT, reason);
}

void game_timeout(int loser_is_host)
{
    ev.timeout_n++;
    ev.loser_is_host = loser_is_host;
    fire_on_end(GAME_END_LOCAL_ABORT, GAME_ABORT_TIMEOUT);
}

/* ---------- 擷取 stdout，檢查遊戲印了什麼 ---------- */
static int  cap_fd = -1;
static long out_mark;

static void out_init(void)
{
    FILE *t = tmpfile();
    fflush(stdout);
    cap_fd = fileno(t);
    dup2(cap_fd, STDOUT_FILENO);
    setvbuf(stdout, NULL, _IONBF, 0);
}

static void out_reset(void)
{
    out_mark = (long)lseek(cap_fd, 0, SEEK_CUR);
}

/* 自上次 out_reset 以來是否印過 needle */
static int out_has(const char *needle)
{
    static char buf[8192];
    long end = (long)lseek(cap_fd, 0, SEEK_CUR);
    long len = end - out_mark;
    ssize_t n;
    if (len <= 0) return 0;
    if (len > (long)sizeof(buf) - 1) len = (long)sizeof(buf) - 1;
    n = pread(cap_fd, buf, (size_t)len, out_mark);
    if (n < 0) return 0;
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

/* ---------- 測試用的小工具 ---------- */
#define NONCE_A "00112233445566778899aabbccddeeff"
#define NONCE_B "ffeeddccbbaa99887766554433221100"
#define HASH_OK "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"

static const char *role_name(int is_host)
{
    return is_host ? GAME_ROLE_HOST : GAME_ROLE_GUEST;
}

/* 獨立算一次 hash：SHA-256("<role>:<move>:<nonce>") 的小寫十六進位 */
static void ref_hash(const char *role, char move, const char *nonce, char out[65])
{
    char in[96];
    unsigned char d[SHA256_DIGEST_LENGTH];
    snprintf(in, sizeof in, "%s:%c:%s", role, move, nonce);
    SHA256((const unsigned char *)in, strlen(in), d);
    for (size_t i = 0; i < sizeof d; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

static int is_lower_hex(const char *s, size_t len)
{
    if (strlen(s) != len) return 0;
    for (size_t i = 0; i < len; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return 1;
}

static int parse_commit(const char *line, unsigned *id, int *round, char hash[65])
{
    char name[32];
    return sscanf(line, "%31s %u %d %64s", name, id, round, hash) == 4
        && strcmp(name, MSG_RPS_COMMIT) == 0;
}

static int parse_reveal(const char *line, unsigned *id, int *round, char *move, char nonce[33])
{
    char name[32];
    return sscanf(line, "%31s %u %d %c %32s", name, id, round, move, nonce) == 5
        && strcmp(name, MSG_RPS_REVEAL) == 0;
}

static unsigned cur_id;
static int      cur_host;

static void start_game(int is_host, int64_t now)
{
    struct game_start s;
    memset(&ev, 0, sizeof ev);
    nsent = 0;
    send_fail = 0;
    cur_host = is_host;
    cur_id = is_host ? 2u : 3u;
    s.game_id = cur_id;
    s.is_host = is_host;
    s.i_invited = is_host;
    s.now_ms = now;
    out_reset();
    rps_ops.on_start(&s);
}

/* 對方（角色與我相反）送出 commit */
static void peer_commit(int round, char move, const char *nonce, int64_t now)
{
    char hash[65], args[128];
    ref_hash(role_name(!cur_host), move, nonce, hash);
    snprintf(args, sizeof args, "%d %s", round, hash);
    rps_ops.on_peer(MSG_RPS_COMMIT, args, now);
}

static void peer_reveal(int round, char move, const char *nonce, int64_t now)
{
    char args[128];
    snprintf(args, sizeof args, "%d %c %s", round, move, nonce);
    rps_ops.on_peer(MSG_RPS_REVEAL, args, now);
}

static void peer_raw(const char *name, const char *args, int64_t now)
{
    rps_ops.on_peer(name, args, now);
}

/* 正常的一回合：我先出、對方後出。回傳之前的 nsent 起點，讓呼叫端檢查送出的訊息。 */
static void play_round(int round, char mine, char theirs, int64_t now)
{
    char in[2] = { mine, '\0' };
    rps_ops.on_stdin(in, now);              /* 送 COMMIT */
    peer_commit(round, theirs, NONCE_B, now); /* 收對方 COMMIT，送 REVEAL */
    peer_reveal(round, theirs, NONCE_B, now); /* 收對方 REVEAL，判定 */
}

/* 走到「我已 reveal、等對方 reveal」的狀態（我出 r，對方將出 s） */
static void reach_revealed(int is_host)
{
    start_game(is_host, 0);
    rps_ops.on_stdin("r", 10);
    peer_commit(1, 's', NONCE_B, 20);
}

static int violated(void)
{
    return ev.abort_n == 1 && strcmp(ev.reason, GAME_ABORT_VIOLATION) == 0
        && ev.end_n == 0 && ev.timeout_n == 0;
}

/* ===================================================================== */

static void test_commit_message(void)
{
    for (int host = 0; host <= 1; host++) {
        unsigned id; int round; char hash[65], expect[65];
        unsigned id2; int round2; char move; char nonce[33];

        start_game(host, 0);
        CHECK(nsent == 0);                       /* 還沒出拳不會送任何東西 */
        rps_ops.on_stdin("r", 10);
        CHECK(nsent == 1);
        CHECK(parse_commit(sent[0], &id, &round, hash));
        CHECK(id == cur_id && round == 1);
        CHECK(is_lower_hex(hash, 64));
        peer_commit(1, 's', NONCE_B, 20);
        CHECK(nsent == 2);
        CHECK(parse_reveal(sent[1], &id2, &round2, &move, nonce));
        CHECK(id2 == cur_id && round2 == 1 && move == 'r');
        CHECK(is_lower_hex(nonce, 32));
        /* commit 的 hash 必須是 SHA-256("<我的角色>:<move>:<nonce>") */
        ref_hash(role_name(host), 'r', nonce, expect);
        CHECK(strcmp(hash, expect) == 0);
        CHECK(ev.abort_n == 0 && ev.end_n == 0);
    }
}

static void test_sha_vector(void)
{
    /* 確認連結到的 SHA-256 是標準實作：SHA-256("abc") */
    unsigned char d[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char *)"abc", 3, d);
    CHECK(d[0] == 0xba && d[1] == 0x78 && d[2] == 0x16 && d[3] == 0xbf);
    CHECK(d[30] == 0x15 && d[31] == 0xad);
}

static void test_outcomes(void)
{
    static const char M[3] = { 'r', 'p', 's' };
    for (int host = 0; host <= 1; host++) {
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) {
                char a = M[i], b = M[j];
                int win = (a == 'r' && b == 's') || (a == 's' && b == 'p') || (a == 'p' && b == 'r');
                start_game(host, 0);
                play_round(1, a, b, 100);
                if (a == b) {
                    CHECK(ev.end_n == 0 && ev.abort_n == 0);
                    CHECK(out_has("平手"));
                    CHECK(out_has("第 2 回合"));
                } else {
                    CHECK(ev.end_n == 1 && ev.abort_n == 0 && ev.timeout_n == 0);
                    CHECK(out_has(win ? "你贏了" : "你輸了"));
                    CHECK(!out_has(win ? "你輸了" : "你贏了"));
                }
            }
        }
    }
}

static void test_peer_commit_first(void)
{
    /* 對方比我先出：我出拳之前不能送 reveal；我出拳之後 COMMIT 與 REVEAL 連續送出 */
    unsigned id; int round; char move; char nonce[33];
    start_game(1, 0);
    peer_commit(1, 'p', NONCE_B, 5);
    CHECK(nsent == 0);
    rps_ops.on_stdin("s", 10);
    CHECK(nsent == 2);
    CHECK(strncmp(sent[0], MSG_RPS_COMMIT, strlen(MSG_RPS_COMMIT)) == 0);
    CHECK(parse_reveal(sent[1], &id, &round, &move, nonce) && move == 's' && round == 1);
    peer_reveal(1, 'p', NONCE_B, 30);
    CHECK(ev.end_n == 1 && out_has("你贏了"));
}

static void test_draw_rounds(void)
{
    /* 連續平手：round 遞增、每回合 nonce 都不同、deadline 以新回合重算 */
    char seen[5][33];
    start_game(0, 0);
    for (int r = 1; r <= 5; r++) {
        unsigned id; int round; char hash[65]; char move; char nonce[33];
        int base = nsent;
        play_round(r, 'r', 'r', r * 1000);
        CHECK(parse_commit(sent[base], &id, &round, hash) && round == r);
        CHECK(parse_reveal(sent[base + 1], &id, &round, &move, nonce) && round == r);
        snprintf(seen[r - 1], sizeof seen[0], "%s", nonce);
        CHECK(is_lower_hex(nonce, 32));
        CHECK(ev.end_n == 0 && ev.abort_n == 0);
    }
    for (int i = 0; i < 5; i++)
        for (int j = i + 1; j < 5; j++)
            CHECK(strcmp(seen[i], seen[j]) != 0);   /* nonce 不可重複 */
    CHECK(rps_ops.next_timeout_ms(5000) == 15000);  /* 第 6 回合從 5000 起算 */
    play_round(6, 'p', 'r', 6000);
    CHECK(ev.end_n == 1 && out_has("你贏了"));
}

static void test_stdin_validation(void)
{
    static const char *bad[] = { "", "x", "rr", "rp", "R", " r", "r ", "rock", "/", "\n" };
    start_game(1, 0);
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        rps_ops.on_stdin(bad[i], 10);
        CHECK(nsent == 0);
        CHECK(out_has("請輸入 r、p 或 s"));
        out_reset();
    }
    CHECK(ev.abort_n == 0);
    rps_ops.on_stdin("p", 20);                      /* 之後輸入合法的仍然正常 */
    CHECK(nsent == 1);
    out_reset();
    rps_ops.on_stdin("r", 21);                      /* 已出拳，不能再出 */
    CHECK(nsent == 1);
    CHECK(out_has("已出拳"));
}

static void test_violations_commit(void)
{
    static const char *bad[] = {
        "1",                                                                  /* 缺 hash */
        "1 " HASH_OK " extra",                                                /* 多欄位 */
        "2 " HASH_OK,                                                         /* round 不符 */
        "0 " HASH_OK,
        "x " HASH_OK,                                                         /* round 不是數字 */
        "1 aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",  /* 63 字元 */
        "1 aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",/* 65 字元 */
        "1 AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",  /* 大寫 */
        "1 gaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",  /* 非 hex */
        "",
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        start_game(1, 0);
        rps_ops.on_peer(MSG_RPS_COMMIT, bad[i][0] ? bad[i] : "", 10);
        CHECK(violated());
    }
    /* 對照組：格式正確的不會被當成違規 */
    start_game(1, 0);
    peer_raw(MSG_RPS_COMMIT, "1 " HASH_OK, 10);
    CHECK(ev.abort_n == 0);
    /* 同一回合重複 commit */
    peer_raw(MSG_RPS_COMMIT, "1 " HASH_OK, 11);
    CHECK(violated());
}

static void test_violations_reveal(void)
{
    char big[200];

    /* 還沒收到對方 commit 就 reveal（PICKING／COMMITTED 都算違規） */
    start_game(1, 0);
    peer_reveal(1, 's', NONCE_B, 10);
    CHECK(violated());
    start_game(1, 0);
    rps_ops.on_stdin("r", 10);
    peer_reveal(1, 's', NONCE_B, 11);
    CHECK(violated());

    /* 我還沒出拳，對方已 commit 又 reveal（hash 正確，但順序不合）也是違規 */
    start_game(1, 0);
    peer_commit(1, 's', NONCE_B, 10);
    peer_reveal(1, 's', NONCE_B, 11);
    CHECK(violated());

    /* 對照組：reach_revealed 之後送正確的 reveal 不違規 */
    reach_revealed(1);
    peer_reveal(1, 's', NONCE_B, 30);
    CHECK(ev.abort_n == 0 && ev.end_n == 1);

    /* 改 nonce、改拳（hash 對不上） */
    reach_revealed(1); peer_reveal(1, 's', NONCE_A, 30);  CHECK(violated());
    reach_revealed(1); peer_reveal(1, 'p', NONCE_B, 30);  CHECK(violated());
    reach_revealed(1); peer_reveal(1, 'r', NONCE_B, 30);  CHECK(violated());
    /* round 不符 */
    reach_revealed(1); peer_reveal(2, 's', NONCE_B, 30);  CHECK(violated());
    /* 非法拳 */
    reach_revealed(1); peer_reveal(1, 'x', NONCE_B, 30);  CHECK(violated());
    reach_revealed(1); peer_reveal(1, 'S', NONCE_B, 30);  CHECK(violated());
    /* nonce 長度／字元不對 */
    reach_revealed(1);
    snprintf(big, sizeof big, "1 s 00112233445566778899aabbccddee");           /* 30 字元 */
    peer_raw(MSG_RPS_REVEAL, big, 30);                     CHECK(violated());
    reach_revealed(1);
    snprintf(big, sizeof big, "1 s 00112233445566778899aabbccddeeff00");       /* 34 字元 */
    peer_raw(MSG_RPS_REVEAL, big, 30);                     CHECK(violated());
    reach_revealed(1);
    peer_raw(MSG_RPS_REVEAL, "1 s 00112233445566778899AABBCCDDEEFF", 30);       /* 大寫 */
    CHECK(violated());
    reach_revealed(1);
    peer_raw(MSG_RPS_REVEAL, "1 s 00112233445566778899aabbccddeegg", 30);       /* 非 hex */
    CHECK(violated());
    /* 欄位數不對 */
    reach_revealed(1); peer_raw(MSG_RPS_REVEAL, "1 s", 30);                      CHECK(violated());
    reach_revealed(1); peer_raw(MSG_RPS_REVEAL, "1 s " NONCE_B " extra", 30);    CHECK(violated());
    reach_revealed(1); peer_raw(MSG_RPS_REVEAL, "", 30);                         CHECK(violated());

    /* 不認得的訊息名稱 */
    start_game(1, 0);
    rps_ops.on_peer("RPS_FOO", "1", 10);
    CHECK(violated());
}

static void test_commit_copy_attack(void)
{
    /* 對方把我的 commit 原封不動複製回來，等我 reveal 後也 reveal 同樣的 (move, nonce)。
     * hash 輸入含角色，所以對方角色的重算結果對不上 → 違規。 */
    for (int host = 0; host <= 1; host++) {
        unsigned id; int round; char hash[65];
        unsigned id2; int round2; char move; char nonce[33];
        char args[128];

        start_game(host, 0);
        rps_ops.on_stdin("r", 10);
        CHECK(parse_commit(sent[0], &id, &round, hash));
        snprintf(args, sizeof args, "%d %s", round, hash);
        rps_ops.on_peer(MSG_RPS_COMMIT, args, 20);          /* 複製我的 commit */
        CHECK(ev.abort_n == 0);                              /* commit 本身看不出來 */
        CHECK(parse_reveal(sent[1], &id2, &round2, &move, nonce));
        snprintf(args, sizeof args, "%d %c %s", round2, move, nonce);
        rps_ops.on_peer(MSG_RPS_REVEAL, args, 30);          /* 複製我的 reveal */
        CHECK(violated());
    }
}

static void test_timeouts(void)
{
    for (int host = 0; host <= 1; host++) {
        /* PICKING：15000 ms 到期，輸家是自己 */
        start_game(host, 1000);
        CHECK(rps_ops.next_timeout_ms(1000) == 15000);
        CHECK(rps_ops.next_timeout_ms(10000) == 6000);
        rps_ops.on_tick(15999);
        CHECK(ev.timeout_n == 0 && ev.abort_n == 0);
        CHECK(rps_ops.next_timeout_ms(15999) == 1);
        CHECK(rps_ops.next_timeout_ms(16000) == 0);
        CHECK(rps_ops.next_timeout_ms(99999) == 0);
        rps_ops.on_tick(16000);
        CHECK(ev.timeout_n == 1 && ev.abort_n == 0 && ev.end_n == 0);
        CHECK(ev.loser_is_host == host);

        /* COMMITTED：到期後再多等 5000 ms 才中止，原因是 error（沒有勝負） */
        start_game(host, 1000);
        rps_ops.on_stdin("r", 2000);
        rps_ops.on_tick(16000);
        CHECK(ev.timeout_n == 0 && ev.abort_n == 0);
        CHECK(rps_ops.next_timeout_ms(16000) == 5000);
        rps_ops.on_tick(20999);
        CHECK(ev.abort_n == 0);
        rps_ops.on_tick(21000);
        CHECK(ev.abort_n == 1 && strcmp(ev.reason, GAME_ABORT_ERROR) == 0 && ev.timeout_n == 0);

        /* REVEALED：同樣的寬限 */
        reach_revealed(host);
        rps_ops.on_tick(15000);
        CHECK(ev.abort_n == 0 && ev.timeout_n == 0);
        rps_ops.on_tick(20000);
        CHECK(ev.abort_n == 1 && strcmp(ev.reason, GAME_ABORT_ERROR) == 0);
    }
}

static void test_send_failure(void)
{
    /* 出拳時送不出 commit */
    start_game(1, 0);
    send_fail = 1;
    rps_ops.on_stdin("r", 10);
    CHECK(ev.abort_n == 1 && strcmp(ev.reason, GAME_ABORT_ERROR) == 0);

    /* 收到對方 commit、要送 reveal 時失敗 */
    start_game(0, 0);
    rps_ops.on_stdin("r", 10);
    send_fail = 1;
    peer_commit(1, 's', NONCE_B, 20);
    CHECK(ev.abort_n == 1 && strcmp(ev.reason, GAME_ABORT_ERROR) == 0);

}

static void test_restart(void)
{
    /* 一場遊戲違規結束後，on_end 會清空狀態；下一場 on_start 要從頭開始 */
    reach_revealed(1);
    peer_reveal(1, 's', NONCE_A, 30);
    CHECK(violated());
    start_game(0, 500);
    CHECK(nsent == 0);
    CHECK(out_has("第 1 回合"));
    CHECK(rps_ops.next_timeout_ms(500) == 15000);
    play_round(1, 's', 'p', 600);
    CHECK(ev.end_n == 1 && out_has("你贏了"));
}

static void test_ops_table(void)
{
    CHECK(strcmp(rps_ops.type, GAME_TYPE_RPS) == 0);
    CHECK(rps_ops.raw_input == 0);
    CHECK(rps_ops.on_start && rps_ops.on_stdin && rps_ops.on_peer);
    CHECK(rps_ops.on_tick && rps_ops.next_timeout_ms && rps_ops.on_end);
}

int main(void)
{
    struct { const char *name; void (*fn)(void); } tests[] = {
        { "ops 表",                   test_ops_table },
        { "SHA-256 標準向量",         test_sha_vector },
        { "commit／reveal 訊息格式",  test_commit_message },
        { "勝負 3x3 × host/guest",    test_outcomes },
        { "對方先 commit",            test_peer_commit_first },
        { "連續平手與 nonce 不重複",  test_draw_rounds },
        { "stdin 輸入檢查",           test_stdin_validation },
        { "違規：commit",             test_violations_commit },
        { "違規：reveal",             test_violations_reveal },
        { "commit 複製攻擊",          test_commit_copy_attack },
        { "計時",                     test_timeouts },
        { "peer_send 失敗",           test_send_failure },
        { "重新開始",                 test_restart },
    };
    out_init();
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        int before = failures;
        tests[i].fn();
        fprintf(stderr, "[%s] %s\n", failures == before ? " OK " : "FAIL", tests[i].name);
    }
    fprintf(stderr, "%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
