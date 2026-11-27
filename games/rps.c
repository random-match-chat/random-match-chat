/*
 * games/rps.c -- 猜拳（commit-reveal）
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <openssl/sha.h>

#include "client/core.h"
#include "games/game.h"

/* ===== 1. 常數 ===== */
#define RPS_MOVE_TIMEOUT_MS   15000   /* 每一回合出拳的時限 */
#define RPS_PEER_GRACE_MS      5000   /* 我已出拳、對方遲遲沒出時，額外多等的時間 */
#define RPS_NONCE_LEN            32   /* nonce 的十六進位字元數 */
#define RPS_HASH_LEN             64   /* hash 的十六進位字元數 */

/* ===== 2. 狀態 ===== */

/* 這一端目前所處的階段 */
enum rps_phase {
    PHASE_PICKING,      /* 還沒出拳 */
    PHASE_COMMITTED,    /* 已送 commit，等對方的 commit */
    PHASE_REVEALED      /* 已送 reveal，等對方的 reveal */
};

/* 一回合的資料；平手重來時整個重設 */
struct rps_round {
    int            round;                          /* 從 1 開始 */
    enum rps_phase phase;
    char           my_move;                        /* 'r'、'p'、's'；0 = 還沒出 */
    char           my_nonce[RPS_NONCE_LEN + 1];
    int            has_peer_commit;
    char           peer_commit[RPS_HASH_LEN + 1];
    int            has_peer_reveal;
    char           peer_move;
    char           peer_nonce[RPS_NONCE_LEN + 1];
    int64_t        deadline_ms;                    /* 這一回合的逾時時間點 */
};

/* 一場遊戲的資料 */
static struct {
    uint32_t         game_id;
    int              is_host;
    struct rps_round r;
} g;

/* ---- helpers ---- */
static void judge(int64_t now_ms);

static void begin_round(int round, int64_t now_ms){
    memset(&g.r, 0, sizeof(g.r));
    g.r.round = round;
    g.r.phase = PHASE_PICKING;
    g.r.deadline_ms = now_ms + RPS_MOVE_TIMEOUT_MS;
    printf("第 %d 回合：請輸入 r（石頭）、p（布）、s（剪刀）\n", g.r.round);
}

static int make_nonce(char out[RPS_NONCE_LEN + 1]){
    unsigned char buf[RPS_NONCE_LEN / 2];
    int fd = open("/dev/urandom", O_RDONLY);
    if(fd < 0) return -1;
    if(read(fd, buf, sizeof(buf))!= (ssize_t)sizeof(buf)){
        close(fd);
        return -1;
    }
    close(fd);
    for (size_t i = 0; i < sizeof(buf); i++){
        snprintf(out + 2*i, 3, "%02x", buf[i]);
    }
    return 0;
}

static void make_hash(const char *role, char move, const char *nonce, char out[RPS_HASH_LEN + 1]){
    char in[64];
    snprintf(in, sizeof(in), "%s:%c:%s", role, move, nonce);
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256((const unsigned char *)in, strlen(in), digest);
    for (size_t i = 0; i < sizeof(digest); i++){
        snprintf(out + 2*i, 3, "%02x", digest[i]);
    }
}

static const char *role_of(int is_host){
    return is_host ? GAME_ROLE_HOST : GAME_ROLE_GUEST;
}

static int send_reveal(void){
    int n = peer_send("%s %u %d %c %s", MSG_RPS_REVEAL, g.game_id, g.r.round, g.r.my_move, g.r.my_nonce);
    if(n < 0) return -1;
    g.r.phase = PHASE_REVEALED;
    return 0;
}

static int is_hex(const char *s, size_t len){
    if(strlen(s) != len) return 0;
    for (size_t i = 0; i < len; i++){
        if(!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))){
            return 0;
        }
    }
    return 1;
}

static void on_commit(const char *args){
    int round, n = 0;
    char hash[RPS_HASH_LEN + 1];
    if(sscanf(args, "%d %64s%n", &round, hash, &n) != 2 || args[n] != '\0') {
        game_abort(GAME_ABORT_VIOLATION);
        return;
    }
    if(round != g.r.round || g.r.has_peer_commit || !is_hex(hash, RPS_HASH_LEN)){
        game_abort(GAME_ABORT_VIOLATION);
        return;
    }
    g.r.has_peer_commit = 1;
    snprintf(g.r.peer_commit, sizeof(g.r.peer_commit), "%s", hash);
    if(g.r.phase == PHASE_COMMITTED){
        if(send_reveal() < 0){
            game_abort(GAME_ABORT_ERROR);
            return;
        }
    }
}

static void on_reveal(const char *args, int64_t now_ms){
    int round, n = 0;
    char move;
    char nonce[RPS_NONCE_LEN + 1], expect[RPS_HASH_LEN + 1];
    if(sscanf(args, "%d %c %32s%n", &round, &move, nonce, &n) != 3 || args[n] != '\0'){
        game_abort(GAME_ABORT_VIOLATION);
        return;
    }
    if(round != g.r.round || g.r.phase != PHASE_REVEALED || g.r.has_peer_reveal || !is_hex(nonce, RPS_NONCE_LEN)){
        game_abort(GAME_ABORT_VIOLATION);
        return;
    }
    if (move != 'r' && move != 'p' && move != 's') {
        game_abort(GAME_ABORT_VIOLATION);
        return;
    }
    make_hash(role_of(!g.is_host), move, nonce, expect);
    if(strcmp(expect, g.r.peer_commit) != 0){
        game_abort(GAME_ABORT_VIOLATION);
        return;
    }
    g.r.has_peer_reveal = 1;
    g.r.peer_move = move;
    judge(now_ms);
}

static const char *move_name(char move){
    switch(move){
        case 'r': return "石頭";
        case 'p': return "布";
        case 's': return "剪刀";
        default: return "?";
    }
}

static int compare_moves(char mine, char theirs){
    if(mine == theirs) return 0;
    if(mine == 'r' && theirs == 's') return 1;
    if(mine == 's' && theirs == 'p') return 1;
    if(mine == 'p' && theirs == 'r') return 1;
    return -1;
}

static void judge(int64_t now_ms){
    printf("你出%s，對方出%s\n", move_name(g.r.my_move), move_name(g.r.peer_move));
    int result = compare_moves(g.r.my_move, g.r.peer_move);
    if(result == 0){
        printf("平手，再來一回合\n");
        begin_round(g.r.round+1, now_ms);
    }else if(result > 0){
        printf("你贏了！\n");
        game_end();
    }else{
        printf("你輸了\n");
        game_end();
    }
}

static int64_t expire_ms(void){
    if(g.r.phase == PHASE_PICKING) return g.r.deadline_ms;
    else return g.r.deadline_ms + RPS_PEER_GRACE_MS;
}

/* ===== 3. 遊戲介面（struct game_ops 的函式）===== */

static void rps_on_start(const struct game_start *s)
{
    memset(&g, 0, sizeof(g));
    g.game_id = s->game_id;
    g.is_host = s->is_host;
    printf("=== 猜拳 ===\n");
    printf("規則：石頭(r) 勝 剪刀(s)，剪刀(s) 勝 布(p)，布(p) 勝 石頭(r)。\n");
    printf("每回合有 %d 秒出拳，輸入 r、p 或 s 後按 Enter。\n", RPS_MOVE_TIMEOUT_MS / 1000);
    printf("平手會重來一回合。輸入 /resign 可以認輸。\n");
    begin_round(1, s->now_ms);
}

static void rps_on_stdin(const char *input, int64_t now_ms)
{
    (void)now_ms;
    if(g.r.phase != PHASE_PICKING){
        printf("已出拳，請等待對方\n");
        return;
    }
    if (input[0] == '\0' || input[1] != '\0' || strchr("rps", input[0]) == NULL){
        printf("請輸入 r、p 或 s\n");
        return;
    }
    g.r.my_move = input[0];
    if(make_nonce(g.r.my_nonce) < 0){
        game_abort(GAME_ABORT_ERROR);
        return;
    }
    char hash[RPS_HASH_LEN + 1];
    make_hash(role_of(g.is_host), g.r.my_move, g.r.my_nonce, hash);
    if(peer_send("%s %u %d %s", MSG_RPS_COMMIT, g.game_id, g.r.round, hash) < 0){
        game_abort(GAME_ABORT_ERROR);
        return;
    }
    g.r.phase = PHASE_COMMITTED;
    printf("已出拳，等待對方…\n");
    if(g.r.has_peer_commit){
        if(send_reveal() < 0){
            game_abort(GAME_ABORT_ERROR);
            return;
        }
    }

}

static void rps_on_peer(const char *name, const char *args, int64_t now_ms)
{
    if(strcmp(name, MSG_RPS_COMMIT) == 0) on_commit(args);
    else if(strcmp(name, MSG_RPS_REVEAL) == 0) on_reveal(args, now_ms);
    else game_abort(GAME_ABORT_VIOLATION);
}

static void rps_on_tick(int64_t now_ms)
{
    if(now_ms < expire_ms()) return;
    if(g.r.phase == PHASE_PICKING){
        game_timeout(g.is_host);
    }else{
        game_abort(GAME_ABORT_ERROR);
    }
}

static int rps_next_timeout_ms(int64_t now_ms)
{
    int rest_time = (int)(expire_ms() - now_ms);
    return (rest_time <= 0)? 0: rest_time;
}

static void rps_on_end(const struct game_end *e)
{
    (void)e;
    memset(&g, 0, sizeof(g));
}

const struct game_ops rps_ops = {
    .type            = GAME_TYPE_RPS,
    .raw_input       = 0,
    .on_start        = rps_on_start,
    .on_stdin        = rps_on_stdin,
    .on_peer         = rps_on_peer,
    .on_tick         = rps_on_tick,
    .next_timeout_ms = rps_next_timeout_ms,
    .on_end          = rps_on_end,
};