#include "games/game.h"
#include "client/core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    GSTATE_IDLE = 0,
    GSTATE_INVITING,
    GSTATE_INVITED,
    GSTATE_PLAYING
} GameFwState;

static GameFwState g_state = GSTATE_IDLE;
static int g_is_host = 0;
static uint32_t g_next_seq = 0;
static uint32_t g_game_id = 0;
static int g_i_invited = 0;
static int64_t g_invite_deadline_ms = 0;
static const struct game_ops *g_active_ops = NULL;
static int g_in_end_callback = 0;

static const struct game_ops *find_ops(const char *type)
{
    if (strcmp(type, GAME_TYPE_C4) == 0) {
        return &c4_ops;
    }
    return NULL;
}

static uint32_t alloc_game_id(void)
{
    g_next_seq++;
    uint32_t id = g_next_seq * 2u;
    if (!g_is_host) {
        id += 1u;
    }
    if (id == 0u) {
        id = g_is_host ? 2u : 1u;
    }
    return id;
}

static void clear_invite_state(void)
{
    g_game_id = 0;
    g_i_invited = 0;
    g_invite_deadline_ms = 0;
    g_active_ops = NULL;
}

static void finish_playing(enum game_end_cause cause,
                           enum game_outcome outcome,
                           const char *reason)
{
    if (g_state != GSTATE_PLAYING || g_in_end_callback) {
        return;
    }
    g_in_end_callback = 1;
    const struct game_ops *ops = g_active_ops;
    g_state = GSTATE_IDLE;
    g_game_id = 0;
    g_i_invited = 0;
    g_invite_deadline_ms = 0;
    g_active_ops = NULL;

    if (ops && ops->raw_input) {
        core_set_stdin_raw(0);
    }

    struct game_end end_info;
    memset(&end_info, 0, sizeof(end_info));
    end_info.cause = cause;
    end_info.outcome = outcome;
    end_info.reason = reason;

    if (ops && ops->on_end) {
        ops->on_end(&end_info);
    }
    g_in_end_callback = 0;
}

void game_session_start(int is_host)
{
    if (g_state == GSTATE_PLAYING && g_active_ops && g_active_ops->raw_input) {
        core_set_stdin_raw(0);
    }
    g_state = GSTATE_IDLE;
    g_is_host = (is_host != 0) ? 1 : 0;
    g_next_seq = 0;
    g_in_end_callback = 0;
    clear_invite_state();
}

static int is_game_cmd_line(const char *line, char *out_type, size_t cap)
{
    if (strcmp(line, "/rps") == 0) {
        snprintf(out_type, cap, "%s", GAME_TYPE_RPS);
        return 1;
    }
    if (strcmp(line, "/c4") == 0) {
        snprintf(out_type, cap, "%s", GAME_TYPE_C4);
        return 1;
    }
    if (strcmp(line, "/tug") == 0) {
        snprintf(out_type, cap, "%s", GAME_TYPE_TUG);
        return 1;
    }
    return 0;
}

int game_on_stdin(const char *line, int64_t now_ms)
{
    if (!line || g_in_end_callback) {
        return 0;
    }

    char gtype[16];
    int is_cmd = is_game_cmd_line(line, gtype, sizeof(gtype));

    if (g_state == GSTATE_IDLE) {
        if (!is_cmd) {
            return 0;
        }
        const struct game_ops *ops = find_ops(gtype);
        if (!ops) {
            printf("[Game] 目前尚未支援 %s\n", gtype);
            fflush(stdout);
            return 1;
        }
        uint32_t gid = alloc_game_id();
        if (peer_send("%s %u %s", MSG_GAME_INVITE, gid, gtype) < 0) {
            return 1;
        }
        g_game_id = gid;
        g_i_invited = 1;
        g_active_ops = ops;
        g_invite_deadline_ms = now_ms + GAME_INVITE_TIMEOUT_MS;
        g_state = GSTATE_INVITING;
        printf("[Game] 已送出 %s 邀請，等待對方回覆...\n", gtype);
        fflush(stdout);
        return 1;
    }

    if (g_state == GSTATE_INVITING) {
        if (is_cmd) {
            printf("[Game] 已經送出邀請，請等待對方回覆\n");
            fflush(stdout);
            return 1;
        }
        return 0;
    }

    if (g_state == GSTATE_INVITED) {
        if (strcmp(line, "/y") == 0) {
            const struct game_ops *ops = g_active_ops;
            uint32_t gid = g_game_id;
            int invited_flag = g_i_invited;
            if (!ops) {
                peer_send("%s %u", MSG_GAME_REJECT, gid);
                clear_invite_state();
                g_state = GSTATE_IDLE;
                return 1;
            }
            if (peer_send("%s %u", MSG_GAME_ACCEPT, gid) < 0) {
                clear_invite_state();
                g_state = GSTATE_IDLE;
                return 1;
            }
            g_invite_deadline_ms = 0;
            g_state = GSTATE_PLAYING;
            if (ops->raw_input) {
                core_set_stdin_raw(1);
            }
            struct game_start start_info;
            start_info.game_id = gid;
            start_info.is_host = g_is_host;
            start_info.i_invited = invited_flag;
            start_info.now_ms = now_ms;
            if (ops->on_start) {
                ops->on_start(&start_info);
            }
            return 1;
        }
        if (strcmp(line, "/n") == 0) {
            peer_send("%s %u", MSG_GAME_REJECT, g_game_id);
            clear_invite_state();
            g_state = GSTATE_IDLE;
            printf("[Game] 已拒絕遊戲邀請\n");
            fflush(stdout);
            return 1;
        }
        return 0;
    }

    /* GSTATE_PLAYING */
    if (g_active_ops && g_active_ops->raw_input) {
        if (g_active_ops->on_stdin) {
            g_active_ops->on_stdin(line, now_ms);
        }
        return 1;
    }

    if (strcmp(line, "/resign") == 0) {
        game_abort(GAME_ABORT_RESIGN);
        return 1;
    }
    if (strcmp(line, "/skip") == 0 || strcmp(line, "/quit") == 0) {
        return 0;
    }
    if (g_active_ops && g_active_ops->on_stdin) {
        g_active_ops->on_stdin(line, now_ms);
    }
    return 1;
}

static int msg_belongs_to_game_system(const char *cmd)
{
    if (strncmp(cmd, "GAME_", 5) == 0 ||
        strncmp(cmd, "RPS_", 4) == 0 ||
        strncmp(cmd, "C4_", 3) == 0 ||
        strncmp(cmd, "TUG_", 4) == 0) {
        return 1;
    }
    return 0;
}

static int msg_belongs_to_ops(const struct game_ops *ops, const char *cmd)
{
    if (!ops || !ops->type) {
        return 0;
    }
    if (strcmp(ops->type, GAME_TYPE_C4) == 0) {
        return strncmp(cmd, "C4_", 3) == 0;
    }
    if (strcmp(ops->type, GAME_TYPE_RPS) == 0) {
        return strncmp(cmd, "RPS_", 4) == 0;
    }
    if (strcmp(ops->type, GAME_TYPE_TUG) == 0) {
        return strncmp(cmd, "TUG_", 4) == 0;
    }
    return 0;
}

int game_on_peer_line(const char *line, int64_t now_ms)
{
    if (!line || g_in_end_callback) {
        return 0;
    }

    char cmd[32];
    if (sscanf(line, "%31s", cmd) != 1) {
        return 0;
    }
    if (!msg_belongs_to_game_system(cmd)) {
        return 0;
    }

    const char *p = line + strlen(cmd);
    while (*p == ' ' || *p == '\t') {
        p++;
    }

    if (strcmp(cmd, MSG_GAME_INVITE) == 0) {
        uint32_t gid = 0;
        char gtype[16];
        if (sscanf(p, "%u %15s", &gid, gtype) != 2) {
            return 1;
        }
        const struct game_ops *ops = find_ops(gtype);
        if (g_state == GSTATE_PLAYING || !ops) {
            peer_send("%s %u", MSG_GAME_REJECT, gid);
            return 1;
        }
        if (g_state == GSTATE_INVITING) {
            if (g_is_host) {
                return 1;
            }
            clear_invite_state();
            g_state = GSTATE_IDLE;
        }
        if (g_state == GSTATE_IDLE) {
            g_game_id = gid;
            g_i_invited = 0;
            g_active_ops = ops;
            g_invite_deadline_ms = now_ms + GAME_INVITE_TIMEOUT_MS;
            g_state = GSTATE_INVITED;
            printf("[Game] 收到 %s 遊戲邀請（編號 %u），輸入 /y 接受或 /n 拒絕\n", gtype, gid);
            fflush(stdout);
        }
        return 1;
    }

    if (strcmp(cmd, MSG_GAME_ACCEPT) == 0) {
        uint32_t gid = 0;
        if (sscanf(p, "%u", &gid) == 1 &&
            g_state == GSTATE_INVITING && gid == g_game_id) {
            const struct game_ops *ops = g_active_ops;
            int invited_flag = g_i_invited;
            g_invite_deadline_ms = 0;
            g_state = GSTATE_PLAYING;
            if (ops && ops->raw_input) {
                core_set_stdin_raw(1);
            }
            struct game_start start_info;
            start_info.game_id = gid;
            start_info.is_host = g_is_host;
            start_info.i_invited = invited_flag;
            start_info.now_ms = now_ms;
            if (ops && ops->on_start) {
                ops->on_start(&start_info);
            }
        }
        return 1;
    }

    if (strcmp(cmd, MSG_GAME_REJECT) == 0) {
        uint32_t gid = 0;
        if (sscanf(p, "%u", &gid) == 1 &&
            g_state == GSTATE_INVITING && gid == g_game_id) {
            clear_invite_state();
            g_state = GSTATE_IDLE;
            printf("[Game] 對方拒絕了遊戲邀請\n");
            fflush(stdout);
        }
        return 1;
    }

    if (strcmp(cmd, MSG_GAME_ABORT) == 0) {
        uint32_t gid = 0;
        char reason[32];
        char role_arg[16];
        int nfields = sscanf(p, "%u %31s %15s", &gid, reason, role_arg);
        if (nfields >= 2 && g_state == GSTATE_PLAYING && gid == g_game_id) {
            enum game_outcome outcome = GAME_OUTCOME_NONE;
            const char *canon_reason = GAME_ABORT_ERROR;

            if (strcmp(reason, GAME_ABORT_RESIGN) == 0 && nfields == 2) {
                outcome = GAME_OUTCOME_WIN;
                canon_reason = GAME_ABORT_RESIGN;
                printf("[Game] 對方認輸，你獲勝！\n");
            } else if (strcmp(reason, GAME_ABORT_VIOLATION) == 0 && nfields == 2) {
                outcome = GAME_OUTCOME_LOSE;
                canon_reason = GAME_ABORT_VIOLATION;
                printf("[Game] 遊戲違規中止，你落敗。\n");
            } else if (strcmp(reason, GAME_ABORT_TIMEOUT) == 0 && nfields == 3) {
                int loser_is_host = -1;
                if (strcmp(role_arg, GAME_ROLE_HOST) == 0) {
                    loser_is_host = 1;
                } else if (strcmp(role_arg, GAME_ROLE_GUEST) == 0) {
                    loser_is_host = 0;
                }
                if (loser_is_host >= 0) {
                    int i_am_loser = (loser_is_host == g_is_host) ? 1 : 0;
                    outcome = i_am_loser ? GAME_OUTCOME_LOSE : GAME_OUTCOME_WIN;
                    canon_reason = GAME_ABORT_TIMEOUT;
                    printf("[Game] 遊戲逾時中止，%s。\n", i_am_loser ? "你落敗" : "你獲勝");
                } else {
                    printf("[Game] 遊戲因錯誤中止。\n");
                }
            } else if (strcmp(reason, GAME_ABORT_ERROR) == 0 && nfields == 2) {
                outcome = GAME_OUTCOME_NONE;
                canon_reason = GAME_ABORT_ERROR;
                printf("[Game] 遊戲因錯誤中止。\n");
            } else {
                printf("[Game] 收到格式異常的 GAME_ABORT，以錯誤中止。\n");
            }
            fflush(stdout);
            finish_playing(GAME_END_PEER_ABORT, outcome, canon_reason);
        }
        return 1;
    }

    if (g_state == GSTATE_PLAYING && g_active_ops && msg_belongs_to_ops(g_active_ops, cmd)) {
        uint32_t gid = 0;
        const char *after_gid = p;
        if (sscanf(p, "%u", &gid) == 1 && gid == g_game_id) {
            while (*after_gid && *after_gid != ' ' && *after_gid != '\t') {
                after_gid++;
            }
            while (*after_gid == ' ' || *after_gid == '\t') {
                after_gid++;
            }
            if (g_active_ops->on_peer) {
                g_active_ops->on_peer(cmd, after_gid, now_ms);
            }
        }
    }

    return 1;
}

void game_on_peer_gone(void)
{
    if (g_state == GSTATE_IDLE) {
        return;
    }
    if (g_state == GSTATE_PLAYING) {
        finish_playing(GAME_END_PEER_GONE, GAME_OUTCOME_NONE, NULL);
        return;
    }
    clear_invite_state();
    g_state = GSTATE_IDLE;
}

void game_on_local_exit(void)
{
    if (g_state == GSTATE_IDLE) {
        return;
    }
    if (g_state == GSTATE_PLAYING) {
        finish_playing(GAME_END_SHUTDOWN, GAME_OUTCOME_NONE, NULL);
        return;
    }
    clear_invite_state();
    g_state = GSTATE_IDLE;
}

void game_on_tick(int64_t now_ms)
{
    if (g_in_end_callback) {
        return;
    }
    if ((g_state == GSTATE_INVITING || g_state == GSTATE_INVITED) &&
        g_invite_deadline_ms > 0 && now_ms >= g_invite_deadline_ms) {
        if (g_state == GSTATE_INVITED) {
            peer_send("%s %u", MSG_GAME_REJECT, g_game_id);
        }
        clear_invite_state();
        g_state = GSTATE_IDLE;
        return;
    }
    if (g_state == GSTATE_PLAYING && g_active_ops && g_active_ops->on_tick) {
        g_active_ops->on_tick(now_ms);
    }
}

int game_next_timeout_ms(int64_t now_ms)
{
    int best = -1;
    if ((g_state == GSTATE_INVITING || g_state == GSTATE_INVITED) &&
        g_invite_deadline_ms > 0) {
        int64_t diff = g_invite_deadline_ms - now_ms;
        best = (diff <= 0) ? 0 : (int)diff;
    }
    if (g_state == GSTATE_PLAYING && g_active_ops && g_active_ops->next_timeout_ms) {
        int g_to = g_active_ops->next_timeout_ms(now_ms);
        if (g_to >= 0 && (best < 0 || g_to < best)) {
            best = g_to;
        }
    }
    return best;
}

int game_active(void)
{
    return (g_state == GSTATE_PLAYING) ? 1 : 0;
}

void game_end(void)
{
    if (g_state != GSTATE_PLAYING) {
        return;
    }
    finish_playing(GAME_END_NORMAL, GAME_OUTCOME_NONE, NULL);
}

void game_abort(const char *reason)
{
    if (g_state != GSTATE_PLAYING) {
        return;
    }
    uint32_t gid = g_game_id;
    const char *r = reason ? reason : GAME_ABORT_ERROR;
    enum game_outcome outcome = GAME_OUTCOME_NONE;

    if (strcmp(r, GAME_ABORT_RESIGN) == 0) {
        outcome = GAME_OUTCOME_LOSE;
        printf("[Game] 你已認輸。\n");
    } else if (strcmp(r, GAME_ABORT_VIOLATION) == 0) {
        outcome = GAME_OUTCOME_WIN;
        printf("[Game] 偵測到違規，你獲勝！\n");
    } else if (strcmp(r, GAME_ABORT_ERROR) == 0) {
        outcome = GAME_OUTCOME_NONE;
        printf("[Game] 遊戲因錯誤中止。\n");
    } else {
        r = GAME_ABORT_ERROR;
        outcome = GAME_OUTCOME_NONE;
        printf("[Game] 遊戲因錯誤中止。\n");
    }
    fflush(stdout);

    peer_send("%s %u %s", MSG_GAME_ABORT, gid, r);
    finish_playing(GAME_END_LOCAL_ABORT, outcome, r);
}

void game_timeout(int loser_is_host)
{
    if (g_state != GSTATE_PLAYING) {
        return;
    }
    uint32_t gid = g_game_id;
    const char *loser_role = loser_is_host ? GAME_ROLE_HOST : GAME_ROLE_GUEST;
    int i_am_loser = ((loser_is_host ? 1 : 0) == g_is_host) ? 1 : 0;
    enum game_outcome outcome = i_am_loser ? GAME_OUTCOME_LOSE : GAME_OUTCOME_WIN;

    printf("[Game] 遊戲逾時中止，%s。\n", i_am_loser ? "你落敗" : "你獲勝");
    fflush(stdout);

    peer_send("%s %u %s %s", MSG_GAME_ABORT, gid, GAME_ABORT_TIMEOUT, loser_role);
    finish_playing(GAME_END_LOCAL_ABORT, outcome, GAME_ABORT_TIMEOUT);
}
