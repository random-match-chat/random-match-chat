#include "games/game.h"
#include "client/core.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>

extern const struct game_ops rps_ops __attribute__((weak));
extern const struct game_ops c4_ops  __attribute__((weak));
extern const struct game_ops tug_ops __attribute__((weak));

enum state { ST_IDLE, ST_INVITING, ST_INVITED, ST_PLAYING };

static struct {
    enum state st;
    int is_host;
    uint32_t seq;               /* 這個 session 已發出的邀請數 */
    uint32_t game_id;
    const struct game_ops *ops;
    int i_invited;
    int64_t deadline_ms;
} g;

/* ---- helpers ---- */
static void enter_playing(int64_t now_ms);
static void on_game_msg(const char *line, int64_t now_ms);

static const struct game_ops *find_ops(const char *type)
{
    if(strcmp(type, GAME_TYPE_RPS) == 0){
        return &rps_ops;
    }else if (strcmp(type, GAME_TYPE_C4) == 0){
        return &c4_ops;
    }else if (strcmp(type, GAME_TYPE_TUG) == 0){
        return &tug_ops;
    }
    return NULL;
}

static uint32_t new_game_id(void)
{
    uint32_t id;
    g.seq ++;
    id = 2 * g.seq + (g.is_host ? 0 : 1);
    return id;
}

static const char *cmd_to_type(const char *line)
{
    if(strcmp(line, "/rps") == 0){
        return GAME_TYPE_RPS;
    }else if (strcmp(line, "/c4") == 0){
        return GAME_TYPE_C4;
    }else if (strcmp(line, "/tug") == 0){
        return GAME_TYPE_TUG;
    }
    return NULL;
}

static int is_game_msg(const char *name)
{
    const char *prefix[4] = {"GAME_", "RPS_", "C4_", "TUG_"};
    for (int i = 0; i < 4; i++){
        if(strncmp(name, prefix[i], strlen(prefix[i])) == 0){
            return 1;
        }
    }
    return 0;
}

static void on_invite(const char *line, int64_t now_ms)
{
    uint32_t id;
    char type[16];
    if(sscanf(line, "%*s %u %15s", &id, type) != 2){
        return;
    }
    switch(g.st){
        case ST_INVITING:{
            if(g.is_host) return;
            g.st = ST_IDLE;
        }
        /* fall through */
        case ST_IDLE:{
            const struct game_ops *ops;
            ops = find_ops(type);
            if(ops == NULL){
                peer_send("%s %u", MSG_GAME_REJECT, id);
                return;
            }
            g.st = ST_INVITED;
            g.game_id = id;
            g.ops = ops;
            g.i_invited = 0;
            g.deadline_ms = now_ms + GAME_INVITE_TIMEOUT_MS;
            printf("對方邀請你玩 %s，/y 接受，/n 拒絕\n", type);
            fflush(stdout);
            return;
        }
        case ST_INVITED:{
            peer_send("%s %u", MSG_GAME_REJECT, id);
            return;
        }
        case ST_PLAYING:{
            peer_send("%s %u", MSG_GAME_REJECT, id);
            return;
        }
        default: 
            return;
    }
}

static void on_accept(const char *line, int64_t now_ms)
{
    (void)now_ms;
    uint32_t id;
    if(sscanf(line, "%*s %u", &id) != 1){
        return;
    }
    switch(g.st){
        case ST_INVITING:{
            if(g.game_id != id) return;
            enter_playing(now_ms);
            return;
        }
        case ST_IDLE:{
            peer_send("%s %u %s", MSG_GAME_ABORT, id, GAME_ABORT_ERROR);
            return;
        }
        default:    
            return;
    }
}

static void on_reject(const char *line, int64_t now_ms)
{
    (void)now_ms;
    uint32_t id;
    if(sscanf(line, "%*s %u", &id) != 1){
        return;
    }
    switch(g.st){
        case ST_INVITING:{
            if(g.game_id != id) return;
            g.st = ST_IDLE;
            printf("對方拒絕\n");
            fflush(stdout);
            return;
        }
        default:
            return;
    }
}

static void enter_playing(int64_t now_ms)
{
    g.st = ST_PLAYING;
    if(g.ops->raw_input) core_set_stdin_raw(1);
    struct game_start start;
    start.game_id = g.game_id;
    start.is_host = g.is_host;
    start.i_invited = g.i_invited;
    start.now_ms = now_ms;
    g.ops->on_start(&start);
}

static void on_game_msg(const char *line, int64_t now_ms)
{
    char name[32];
    uint32_t id;
    int n = 0;

    if(g.st != ST_PLAYING) return;
    size_t len = strlen(g.ops->type);
    if(sscanf(line, "%31s %u %n", name, &id, &n) < 2){
        return;
    }
    if(strncasecmp(name, g.ops->type, len) != 0 || name[len] != '_'){
        return;
    }
    if(id != g.game_id) return;
    const char *args = line + n;
    g.ops->on_peer(name, args, now_ms);
}

static void print_abort_result(const char *reason, enum game_outcome outcome){
    if(reason == NULL){
        return;
    }
    else if(strcmp(reason, GAME_ABORT_RESIGN) == 0){
        if(outcome == GAME_OUTCOME_LOSE)printf("你認輸了，對方獲勝\n");
        else if(outcome == GAME_OUTCOME_WIN)printf("對方認輸，你獲勝\n");
    }
    else if(strcmp(reason, GAME_ABORT_VIOLATION) == 0){
        if(outcome == GAME_OUTCOME_WIN)printf("對方違規，你獲勝\n");
        else if(outcome == GAME_OUTCOME_LOSE)printf("對方判定你違規，你落敗\n");
    }
    else if(strcmp(reason, GAME_ABORT_TIMEOUT) == 0){
        if(outcome == GAME_OUTCOME_LOSE)printf("你逾時，對方獲勝\n");
        else if(outcome == GAME_OUTCOME_WIN)printf("對方逾時，你獲勝\n");
    }
    else if(strcmp(reason, GAME_ABORT_ERROR) == 0 && outcome == GAME_OUTCOME_NONE){
        printf("遊戲因錯誤中止，不計勝負\n");
    }else{
        printf("遊戲中止\n");
    }
}

static void finish(enum game_end_cause cause,
                   enum game_outcome outcome,
                   const char *reason)
{
    if(g.st != ST_PLAYING) return;
    const struct game_ops *temp_ops = g.ops;
    g.st = ST_IDLE;
    if(temp_ops->raw_input){
        core_set_stdin_raw(0);
    }
    if(cause == GAME_END_LOCAL_ABORT || cause == GAME_END_PEER_ABORT){
        print_abort_result(reason, outcome);
        fflush(stdout);
    } 
    struct game_end end;
    end.cause = cause;
    end.outcome = outcome;
    end.reason = reason;
    temp_ops->on_end(&end);
}

void game_end(void)
{
    finish(GAME_END_NORMAL, GAME_OUTCOME_NONE, NULL);
}

void game_abort(const char *reason)
{
    enum game_outcome outcome = GAME_OUTCOME_NONE;
    if(g.st != ST_PLAYING) return;
    if(strcmp(reason, GAME_ABORT_RESIGN) == 0){
        outcome = GAME_OUTCOME_LOSE;
    }else if(strcmp(reason, GAME_ABORT_VIOLATION) == 0){
        outcome = GAME_OUTCOME_WIN;
    }else{
        outcome = GAME_OUTCOME_NONE;
        reason = GAME_ABORT_ERROR;
    }
    if(peer_send("%s %u %s", MSG_GAME_ABORT, g.game_id, reason) == -1){
        printf("傳送失敗\n");
        fflush(stdout);
    }
    finish(GAME_END_LOCAL_ABORT, outcome, reason);
}

void game_timeout(int loser_is_host)
{
    enum game_outcome outcome;
    if(g.st != ST_PLAYING) return;
    const char *loser = loser_is_host ? GAME_ROLE_HOST : GAME_ROLE_GUEST;
    if(loser_is_host == g.is_host){
        outcome = GAME_OUTCOME_LOSE;
    }else{
        outcome = GAME_OUTCOME_WIN;
    }
    if(peer_send("%s %u timeout %s", MSG_GAME_ABORT, g.game_id, loser) == -1){
        printf("傳送失敗\n");
        fflush(stdout);
    }
    finish(GAME_END_LOCAL_ABORT, outcome, GAME_ABORT_TIMEOUT);
}

static void on_abort(const char *line, int64_t now_ms)
{
    (void)now_ms;
    char reason[16];
    char role[16] = "";
    uint32_t id;
    int n = sscanf(line, "%*s %u %15s %15s", &id, reason, role);
    if(n < 2) return;
    if(g.st != ST_PLAYING || g.game_id != id) return;

    enum game_outcome outcome = GAME_OUTCOME_NONE;
    const char *final_reason = GAME_ABORT_ERROR;

    if(strcmp(reason, GAME_ABORT_RESIGN) == 0){
        outcome = GAME_OUTCOME_WIN;
        final_reason = GAME_ABORT_RESIGN;
    }else if(strcmp(reason, GAME_ABORT_VIOLATION) == 0){
        outcome = GAME_OUTCOME_LOSE;
        final_reason = GAME_ABORT_VIOLATION;
    }else if(strcmp(reason, GAME_ABORT_TIMEOUT) == 0){
        const char *me = g.is_host ? GAME_ROLE_HOST : GAME_ROLE_GUEST;
        const char *other = g.is_host ? GAME_ROLE_GUEST : GAME_ROLE_HOST;
        if(n >= 3 && strcmp(role, me) == 0){
            outcome = GAME_OUTCOME_LOSE;
            final_reason = GAME_ABORT_TIMEOUT;
        }else if(n >= 3 && strcmp(role, other) == 0){
            outcome = GAME_OUTCOME_WIN;
            final_reason = GAME_ABORT_TIMEOUT;
        }
    }
    finish(GAME_END_PEER_ABORT, outcome, final_reason);
}

/* ---- 第 3 節：給 conv ---- */

void game_session_start(int is_host)
{
    memset(&g, 0, sizeof g);
    g.is_host = is_host;
}

int game_on_stdin(const char *line, int64_t now_ms)
{
    switch(g.st){
        case ST_IDLE:{
            const char *type;
            type = cmd_to_type(line);
            if(type == NULL) return 0;
            const struct game_ops *ops;
            ops = find_ops(type);
            if(ops == NULL){
                printf("尚未提供這個遊戲\n");
                fflush(stdout);
                return 1;
            }
            uint32_t id = new_game_id();
            if(peer_send("%s %u %s", MSG_GAME_INVITE, id, type) == -1){
                printf("傳送失敗\n");
                fflush(stdout);
                return 1;
            }
            g.st = ST_INVITING;
            g.game_id = id;
            g.ops = ops;
            g.i_invited = 1;
            g.deadline_ms = now_ms + GAME_INVITE_TIMEOUT_MS;
            return 1;
        }
        case ST_INVITING:{
            const char *type;
            type = cmd_to_type(line);
            if(type != NULL){
                printf("已送出邀請，等待對方回覆\n");
                fflush(stdout);
                return 1;
            }else{
                return 0;
            }

        }
        case ST_INVITED:{
            if(strcmp(line, "/y") == 0){
                if(peer_send("%s %u", MSG_GAME_ACCEPT, g.game_id) == -1){
                    printf("傳送失敗\n");
                    fflush(stdout);
                    return 1;
                }
                enter_playing(now_ms);
                return 1;
            }else if(strcmp(line, "/n") == 0){
                if(peer_send("%s %u", MSG_GAME_REJECT, g.game_id) == -1){
                    printf("傳送失敗\n");
                    fflush(stdout);
                    return 1;
                }
                g.st = ST_IDLE;
                return 1;
            }else{
                return 0;
            }
        }
        case ST_PLAYING:{
            if(strcmp(line, "/resign") == 0){
                game_abort(GAME_ABORT_RESIGN);
                return 1;
            }
            if(strcmp(line, "/skip") == 0 || strcmp(line, "/quit") == 0){
                return 0;
            }
            g.ops->on_stdin(line, now_ms);
            return 1;
        }
        default:
            return 0;
    }
}

int game_on_peer_line(const char *line, int64_t now_ms)
{
    if(is_game_msg(line) == 0) return 0;
    char name[32];
    sscanf(line, "%31s", name);
    if(strcmp(name, MSG_GAME_INVITE) == 0){
        on_invite(line, now_ms);
    }else if (strcmp(name, MSG_GAME_ACCEPT) == 0){
        on_accept(line, now_ms);
    }else if (strcmp(name, MSG_GAME_REJECT) == 0){
        on_reject(line, now_ms);
    }else if(strcmp(name, MSG_GAME_ABORT) == 0){
        on_abort(line, now_ms);
    }else{
        on_game_msg(line, now_ms);
    }
    return 1;
}

void game_on_peer_gone(void)
{
    if (g.st == ST_INVITING || g.st == ST_INVITED) g.st = ST_IDLE;
    else if(g.st == ST_PLAYING)finish(GAME_END_PEER_GONE, GAME_OUTCOME_NONE, NULL);
}

void game_on_local_exit(void)
{
    if (g.st == ST_INVITING || g.st == ST_INVITED) g.st = ST_IDLE;
    else if(g.st == ST_PLAYING)finish(GAME_END_SHUTDOWN, GAME_OUTCOME_NONE, NULL);
}

void game_on_tick(int64_t now_ms)
{
    if (g.st == ST_INVITING && (now_ms >= g.deadline_ms)){
        g.st = ST_IDLE;
    }else if(g.st == ST_INVITED && (now_ms >= g.deadline_ms)){
        peer_send("%s %u", MSG_GAME_REJECT, g.game_id);
        g.st = ST_IDLE;
    }else if(g.st == ST_PLAYING){
        g.ops->on_tick(now_ms);
    }
}

int game_next_timeout_ms(int64_t now_ms)
{
    if (g.st == ST_IDLE) return -1;
    if (g.st == ST_PLAYING){
        return g.ops->next_timeout_ms(now_ms);
    }
    int64_t rest_time = g.deadline_ms - now_ms;
    if(rest_time < 0 ) rest_time = 0;
    return (int)rest_time;
}

int game_active(void)
{
    return g.st == ST_PLAYING;
}
static void stub_c4_start(const struct game_start *s) { (void)s; game_abort(GAME_ABORT_ERROR); }
static void stub_c4_stdin(const char *in, int64_t ms) { (void)in; (void)ms; }
static void stub_c4_peer(const char *n, const char *a, int64_t ms) { (void)n; (void)a; (void)ms; }
static void stub_c4_tick(int64_t ms) { (void)ms; }
static int  stub_c4_timeout(int64_t ms) { (void)ms; return -1; }
static void stub_c4_end(const struct game_end *e) { (void)e; }

__attribute__((weak)) const struct game_ops c4_ops = {
    .type = GAME_TYPE_C4,
    .raw_input = 0,
    .on_start = stub_c4_start,
    .on_stdin = stub_c4_stdin,
    .on_peer = stub_c4_peer,
    .on_tick = stub_c4_tick,
    .next_timeout_ms = stub_c4_timeout,
    .on_end = stub_c4_end
};
