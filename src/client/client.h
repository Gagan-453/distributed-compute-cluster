/* client.h — client state shared between main.c and commands.c */
#ifndef OSN_CLIENT_H
#define OSN_CLIENT_H

#include <signal.h>
#include <stdint.h>
#include "protocol.h"
#include "net.h"

typedef struct cstate {
    conn_t  *conn;
    char     user[USERNAME_MAX + 1];
    uint16_t disc_port;
    char     fb_ip[64];
    uint16_t fb_port;
    int      have_fb;
    int      awaiting;      /* sent a request, waiting for its reply: no prompt yet */
    int      following;     /* inside "logs <id> -f" */
    uint32_t follow_job;
} cstate_t;

extern cstate_t C;
extern volatile sig_atomic_t g_sigint;

enum { CMD_OK = 0, CMD_QUIT = 1 };
int run_command(char *line);   /* commands.c */

#endif /* OSN_CLIENT_H */
