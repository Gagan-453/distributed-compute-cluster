/* commands.c — parse a client> line and send the matching request. */
#include "client.h"
#include "spec.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

#define MAX_TOK 64

static int tokenize(char *line, char **tok, int max)
{
    int n = 0;
    char *save = NULL;
    for (char *t = strtok_r(line, " \t\r\n", &save); t && n < max; t = strtok_r(NULL, " \t\r\n", &save))
        tok[n++] = t;
    return n;
}

static int need_id(int nt, char **tok, uint32_t *id)
{
    if (nt < 2 || parse_u32(tok[1], id) != 0 || *id == 0) {
        printf("[Client] usage: %s <id>\n", tok[0]);
        return -1;
    }
    return 0;
}

static void send_u32(uint32_t type, uint32_t v)
{
    wbuf_t b;
    wb_init(&b);
    wb_u32(&b, v);
    conn_send_wb(C.conn, type, &b);
    wb_free(&b);
    C.awaiting = 1;
}

static void print_help(void)
{
    printf("commands:\n"
           "  nodes                          list workers\n"
           "  submit <binary> -cores N -ram MB -time SEC -prio 1-3 [-gpu N]\n"
           "         [-depends-on 1,g2] [-group G] [-preemptible] [-every SEC] [-- args]\n"
           "  status <job_id>\n"
           "  logs <job_id> [-f]             (-f follows; Ctrl+C returns to the prompt)\n"
           "  cancel <job_id>\n"
           "  migrate <job_id>\n"
           "  crons | cancel-cron <id>\n"
           "  help | quit\n");
}

int run_command(char *line)
{
    char *tok[MAX_TOK];
    int nt = tokenize(line, tok, MAX_TOK);
    uint32_t id;
    if (nt == 0)
        return CMD_OK;
    const char *cmd = tok[0];

    if (!strcmp(cmd, "nodes")) {
        conn_send_empty(C.conn, MSG_C_NODES);
        C.awaiting = 1;
    } else if (!strcmp(cmd, "status")) {
        if (need_id(nt, tok, &id) == 0)
            send_u32(MSG_C_STATUS, id);
    } else if (!strcmp(cmd, "submit")) {
        job_spec_t sp;
        char err[512];
        if (spec_parse(nt - 1, tok + 1, &sp, err, sizeof err) < 0) {
            printf("[Client] %s\n", err);
            return CMD_OK;
        }
        wbuf_t b;
        wb_init(&b);
        spec_encode(&b, &sp);
        conn_send_wb(C.conn, MSG_C_SUBMIT, &b);
        wb_free(&b);
        C.awaiting = 1;
    } else if (!strcmp(cmd, "logs")) {
        if (need_id(nt, tok, &id) < 0)
            return CMD_OK;
        int follow = nt >= 3 && !strcmp(tok[2], "-f");
        wbuf_t b;
        wb_init(&b);
        wb_u32(&b, id);
        wb_u8(&b, (uint8_t)follow);
        conn_send_wb(C.conn, MSG_C_LOGS, &b);
        wb_free(&b);
        C.awaiting = 1;
        if (follow) {
            C.following = 1;
            C.follow_job = id;
        }
    } else if (!strcmp(cmd, "cancel")) {
        if (need_id(nt, tok, &id) == 0)
            send_u32(MSG_C_CANCEL, id);
    } else if (!strcmp(cmd, "migrate")) {
        if (need_id(nt, tok, &id) == 0)
            send_u32(MSG_C_MIGRATE, id);
    } else if (!strcmp(cmd, "crons")) {
        conn_send_empty(C.conn, MSG_C_CRONS);
        C.awaiting = 1;
    } else if (!strcmp(cmd, "cancel-cron")) {
        if (need_id(nt, tok, &id) == 0)
            send_u32(MSG_C_CANCEL_CRON, id);
    } else if (!strcmp(cmd, "help")) {
        print_help();
    } else if (!strcmp(cmd, "quit") || !strcmp(cmd, "exit")) {
        return CMD_QUIT;
    } else {
        printf("[Client] unknown command '%s' (try 'help')\n", cmd);
    }
    return CMD_OK;
}
