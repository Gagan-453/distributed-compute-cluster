/* handlers_client.c — everything a client can ask the scheduler. */
#include "sched.h"
#include "log.h"
#include "sha1.h"
#include "spec.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void send_submit_resp(conn_t *c, submit_result_t code, uint32_t id, const char *msg)
{
    wbuf_t b;
    wb_init(&b);
    wb_u8(&b, (uint8_t)code);
    wb_u32(&b, id);
    wb_str(&b, msg ? msg : "");
    conn_send_wb(c, MSG_S_SUBMIT_RESP, &b);
    wb_free(&b);
}

static void __attribute__((unused)) reply_todo(peer_t *p, const char *what)
{
    reply_error(p->conn, "'%s' is not implemented yet", what);
}

void on_client_hello(peer_t *p, msg_t *m)
{
    rbuf_t r;
    rb_init(&r, m->data, m->len);
    char user[64];
    if (rb_str(&r, user, sizeof user) < 0 || !username_valid(user)) {
        reply_error(p->conn, "invalid username (1-31 chars of A-Z a-z 0-9 _ - .)");
        return; /* stay PEER_UNKNOWN; client may retry */
    }
    client_t *cl = calloc(1, sizeof *cl);
    if (!cl) {
        p->conn->closed = 1;
        return;
    }
    str_copy(cl->user, sizeof cl->user, user);
    p->kind = PEER_CLIENT;
    p->client = cl;
    /* Duplicate usernames are allowed: both sessions act as the same user. */

    wbuf_t b;
    wb_init(&b);
    wb_str(&b, user);
    conn_send_wb(p->conn, MSG_S_LOGIN_OK, &b);
    wb_free(&b);
    log_line("Client '%s' logged in from %s", user, p->addr);
}

/* nodes (Section 3) */
static void on_nodes(peer_t *p)
{
    sbuf_t s;
    sb_init(&s);
    sb_printf(&s, "--- Cluster Status ---\n");
    sb_printf(&s, "%-6s %-10s %-20s %-20s %-18s %s\n",
              "ID", "Status", "Cores (Free/Total)", "RAM (Free/Total)", "GPU (Free/Total)", "Jobs");
    for (int i = 0; i < g.nworkers; i++) {
        worker_t *w = g.workers[i];
        char c[32], ram[32], gpu[32];
        snprintf(c, sizeof c, "%u / %u", w->cores_free, w->cores_total);
        snprintf(ram, sizeof ram, "%u / %u", w->ram_free, w->ram_total);
        snprintf(gpu, sizeof gpu, "%u / %u", w->gpu_free, w->gpu_total);
        sb_printf(&s, "%-6d %-10s %-20s %-20s %-18s %u\n",
                  w->id, worker_state_str(w->state), c, ram, gpu, w->njobs);
    }
    if (g.nworkers == 0)
        sb_printf(&s, "(no workers registered)\n");
    sb_printf(&s, "----------------------\n");
    reply_textbuf(p->conn, s.s, s.len);
    sb_free(&s);
}

/* submit (Sections 3, 4A, 8, 12, 13) */
static void on_submit(peer_t *p, msg_t *m)
{
    rbuf_t r;
    rb_init(&r, m->data, m->len);
    job_spec_t sp;
    if (spec_decode(&r, &sp) < 0) {
        send_submit_resp(p->conn, SUBMIT_INVALID, 0, "malformed submit request");
        return;
    }

    /* Section 12: Cron template registration */
    if (sp.every_sec > 0) {
        if (g.ncrons == g.cap_crons) {
            int nc = g.cap_crons ? g.cap_crons * 2 : 16;
            cron_tmpl_t **nt = realloc(g.crons, (size_t)nc * sizeof *nt);
            if (!nt) {
                send_submit_resp(p->conn, SUBMIT_INVALID, 0, "out of memory");
                return;
            }
            g.crons = nt;
            g.cap_crons = nc;
        }

        cron_tmpl_t *t = calloc(1, sizeof *t);
        if (!t) {
            send_submit_resp(p->conn, SUBMIT_INVALID, 0, "out of memory");
            return;
        }

        t->id = g.ncrons + 1;
        str_copy(t->user, sizeof t->user, p->client->user);
        t->spec = sp;
        t->runs = 0;
        t->cancelled = 0;
        t->next_ms = now_ms() + (int64_t)sp.every_sec * 1000;
        g.crons[g.ncrons++] = t;

        job_spec_t child_spec = t->spec;
        child_spec.every_sec = 0;
        job_t *j = job_create(t->user, &child_spec, JOB_QUEUED);

        if (j) {
            j->has_file = sha1_file_hex(child_spec.binary, j->sha1, &j->file_size) == 0;
            j->cron_id = t->id;
            j->cron_run = ++t->runs;
            notify_user(t->user, "[Event] Cron %d injected Job %d (run #%d).", t->id, j->id, t->runs);
            sched_request_pass();
        }

        send_submit_resp(p->conn, SUBMIT_CRON_OK, (uint32_t)t->id, "");
        log_line("Cron template %d registered by %s: %s (every %us)",
                 t->id, t->user, t->spec.binary, sp.every_sec);
        return;
    }

    /* Section 8: Dependency parsing ("1,2,g3") */
    job_state_t initial = JOB_QUEUED;
    char wait_msg[128] = "";
    int deps[MAX_DEPS];
    int ndeps = 0;

    if (sp.depends_on[0]) {
        char copy[DEPSPEC_LEN];
        str_copy(copy, sizeof copy, sp.depends_on);
        char *save = NULL;
        for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            while (*tok == ' ') tok++;
            if (!*tok) continue;

            if (tok[0] == 'g') {
                uint32_t gid = 0;
                if (parse_u32(tok + 1, &gid) != 0 || gid == 0) {
                    send_submit_resp(p->conn, SUBMIT_BAD_DEPENDENCY, 0, "invalid group syntax");
                    return;
                }
                int group_found = 0;
                for (int i = 0; i < g.njobs; i++) {
                    job_t *gj = g.jobs[i];
                    if (gj->spec.group == gid) {
                        group_found = 1;
                        if (ndeps < MAX_DEPS) {
                            int dup = 0;
                            for (int k = 0; k < ndeps; k++) {
                                if (deps[k] == gj->id) { dup = 1; break; }
                            }
                            if (!dup) deps[ndeps++] = gj->id;
                        }
                    }
                }
                if (!group_found) {
                    send_submit_resp(p->conn, SUBMIT_BAD_DEPENDENCY, 0, "unknown group id");
                    return;
                }
            } else {
                uint32_t jid = 0;
                if (parse_u32(tok, &jid) != 0 || jid == 0) {
                    send_submit_resp(p->conn, SUBMIT_BAD_DEPENDENCY, 0, "invalid job id");
                    return;
                }
                job_t *dj = job_get((int)jid);
                if (!dj) {
                    send_submit_resp(p->conn, SUBMIT_BAD_DEPENDENCY, 0, "unknown job id");
                    return;
                }
                if (ndeps < MAX_DEPS) {
                    int dup = 0;
                    for (int k = 0; k < ndeps; k++) {
                        if (deps[k] == (int)jid) { dup = 1; break; }
                    }
                    if (!dup) deps[ndeps++] = (int)jid;
                }
            }
        }

        int any_failed = 0;
        int all_completed = 1;
        for (int k = 0; k < ndeps; k++) {
            job_t *dj = job_get(deps[k]);
            if (dj) {
                if (dj->state == JOB_FAILED || dj->state == JOB_FAILED_PERMANENT || dj->state == JOB_CANCELLED)
                    any_failed = 1;
                if (dj->state != JOB_COMPLETED)
                    all_completed = 0;
            }
        }

        if (any_failed) {
            initial = JOB_CANCELLED;
        } else if (!all_completed) {
            initial = JOB_WAITING;
            sbuf_t sb;
            sb_init(&sb);
            sb_printf(&sb, "(WAITING on Job");
            int c = 0;
            for (int k = 0; k < ndeps; k++) {
                job_t *dj = job_get(deps[k]);
                if (dj && dj->state != JOB_COMPLETED) {
                    sb_printf(&sb, "%s %d", c > 0 ? "," : "", dj->id);
                    c++;
                    if (c >= 3 && k + 1 < ndeps) {
                        sb_printf(&sb, "...");
                        break;
                    }
                }
            }
            sb_printf(&sb, ")");
            str_copy(wait_msg, sizeof wait_msg, sb.s);
            sb_free(&sb);
        } else {
            initial = JOB_QUEUED;
        }
    }

    if (jobs_pending_count() >= JOB_QUEUE_CAPACITY) {
        send_submit_resp(p->conn, SUBMIT_QUEUE_FULL, 0, "queue full");
        log_line("Submit from %s rejected: QUEUE_FULL", p->client->user);
        return;
    }

    job_t *j = job_create(p->client->user, &sp, initial);
    if (!j) {
        send_submit_resp(p->conn, SUBMIT_INVALID, 0, "out of memory");
        return;
    }

    j->ndeps = ndeps;
    memcpy(j->deps, deps, (size_t)ndeps * sizeof(int));

    /* Section 13: if the scheduler can read the file, it ships it (by hash).
     * Otherwise (bare name like "ls", or a typo) the worker runs it by name;
     * a typo then ends as exit code 127 = "command not found" (5E). */
    j->has_file = sha1_file_hex(sp.binary, j->sha1, &j->file_size) == 0;

    char desc[PATH_MAX_LEN + 128];
    spec_describe(&sp, desc, sizeof desc);
    log_line("Job %d SUBMITTED by %s: %s%s%s%s", j->id, j->user, desc,
             j->has_file ? "" : " [run by name, no transfer]",
             initial == JOB_WAITING ? " [WAITING on dependencies]" : "",
             initial == JOB_CANCELLED ? " [CANCELLED: dependency failed]" : "");

    if (initial == JOB_CANCELLED) {
        notify_user(j->user, "[Event] Job %d WAITING -> CANCELLED (dependency failed).", j->id);
        send_submit_resp(p->conn, SUBMIT_OK, (uint32_t)j->id, "(CANCELLED immediately: dependency failed)");
    } else {
        send_submit_resp(p->conn, SUBMIT_OK, (uint32_t)j->id, wait_msg);
        sched_request_pass();
    }
}

/* ---- status (Sections 3, 5D, 14) ---- */
static void on_status(peer_t *p, msg_t *m)
{
    rbuf_t r;
    rb_init(&r, m->data, m->len);
    uint32_t id = rb_u32(&r);
    job_t *j = job_get((int)id);
    if (r.err || !j) {
        reply_error(p->conn, "no such job %u", id);
        return;
    }
    sbuf_t s;
    sb_init(&s);
    sb_printf(&s, "[Job %d] Status: %s\n", j->id, job_state_str(j->state));
    sb_printf(&s, "[Job %d] User: %s\n", j->id, j->user);

    /* Section 5D: resource telemetry */
    if (j->state == JOB_RUNNING) {
        sb_printf(&s, "[Job %d] Current RAM: %lluMB / %uMB Limit\n",
                  j->id, (unsigned long long)(j->rss_kb / 1024), j->spec.ram_mb);
        sb_printf(&s, "[Job %d] Page Faults: %llu\n",
                  j->id, (unsigned long long)j->page_faults);
        sb_printf(&s, "[Job %d] CPU Time: %.1fs\n",
                  j->id, (double)j->cpu_ms / 1000.0);
    } else if (j->peak_rss_kb > 0) {
        sb_printf(&s, "[Job %d] Peak RAM: %lluMB\n",
                  j->id, (unsigned long long)(j->peak_rss_kb / 1024));
    }

    /* Section 5E: failure/cancellation diagnosis */
    if (j->reason[0] &&
        (j->state == JOB_FAILED || j->state == JOB_FAILED_PERMANENT ||
         j->state == JOB_CANCELLED)) {
        sb_printf(&s, "[Job %d] Diagnosis: %s\n", j->id, j->reason);
    }

    /* Section 14: checkpoint info */
    if (j->ckpt_seq > 0) {
        int64_t age_sec = (now_ms() - j->ckpt_ms) / 1000;
        sb_printf(&s, "[Job %d] Latest Checkpoint: #%d (%u bytes, %llds ago)\n",
                  j->id, j->ckpt_seq, j->ckpt_len, (long long)age_sec);
    } else if (j->state == JOB_RUNNING) {
        sb_printf(&s, "[Job %d] Checkpoint: none yet\n", j->id);
    }

    if (j->worker_id > 0)
        sb_printf(&s, "[Job %d] Assigned to: Worker %d\n", j->id, j->worker_id);
    else
        sb_printf(&s, "[Job %d] Assigned to: None\n", j->id);
    reply_textbuf(p->conn, s.s, s.len);
    sb_free(&s);
}

static void on_crons(peer_t *p)
{
    sbuf_t s;
    sb_init(&s);
    sb_printf(&s, "--- Cron Templates ---\n");
    sb_printf(&s, "%-4s %-12s %-10s %-8s %-12s %s\n",
              "ID", "User", "Interval", "Runs", "Status", "Command");

    for (int i = 0; i < g.ncrons; i++) {
        cron_tmpl_t *t = g.crons[i];
        char interval[32];
        snprintf(interval, sizeof interval, "%us", t->spec.every_sec);
        sb_printf(&s, "%-4d %-12s %-10s %-8d %-12s %s\n",
                  t->id, t->user, interval, t->runs,
                  t->cancelled ? "CANCELLED" : "ACTIVE",
                  t->spec.binary);
    }

    if (g.ncrons == 0)
        sb_printf(&s, "(no cron templates)\n");
    sb_printf(&s, "----------------------\n");
    reply_textbuf(p->conn, s.s, s.len);
    sb_free(&s);
}

static void on_cancel_cron(peer_t *p, msg_t *m)
{
    rbuf_t r;
    rb_init(&r, m->data, m->len);
    uint32_t tid = rb_u32(&r);

    if (r.err || tid < 1 || tid > (uint32_t)g.ncrons || !g.crons[tid - 1] || g.crons[tid - 1]->cancelled) {
        reply_error(p->conn, "no such active cron template %u", tid);
        return;
    }

    cron_tmpl_t *t = g.crons[tid - 1];
    t->cancelled = 1;
    log_line("Cron template %u cancelled by %s", tid, p->client->user);
    reply_text(p->conn, "Cron template %u cancelled.\n", tid);
}

static void on_logs(peer_t *p, msg_t *m)
{
    rbuf_t r;
    rb_init(&r, m->data, m->len);
    uint32_t id = rb_u32(&r);
    uint8_t follow = rb_u8(&r);
    if (r.err) {
        reply_error(p->conn, "malformed logs request");
        return;
    }
    job_t *j = job_get((int)id);
    if (!j) {
        reply_error(p->conn, "no such job %u", id);
        return;
    }

    if (j->tail && j->tail_len > 0) {
        wbuf_t b;
        wb_init(&b);
        wb_u32(&b, id);
        wb_blob(&b, j->tail, (uint32_t)j->tail_len);
        conn_send_wb(p->conn, MSG_S_LOG_DATA, &b);
        wb_free(&b);
    }

    int finished = (j->state == JOB_COMPLETED || j->state == JOB_FAILED ||
                    j->state == JOB_CANCELLED || j->state == JOB_FAILED_PERMANENT);

    if (follow && !finished) {
        p->client->follow_job = (int)id;
        log_line("Client '%s' following Job %u logs", p->client->user, id);
    } else {
        char footer[128];
        if (finished)
            snprintf(footer, sizeof footer, "-- Job %u finished --", id);
        else
            footer[0] = '\0';

        wbuf_t b;
        wb_init(&b);
        wb_u32(&b, id);
        wb_str(&b, footer);
        conn_send_wb(p->conn, MSG_S_LOG_END, &b);
        wb_free(&b);
    }
}

/* cancel */
static void on_cancel(peer_t *p, msg_t *m)
{
    rbuf_t r;
    rb_init(&r, m->data, m->len);
    uint32_t id = rb_u32(&r);
    if (r.err) {
        reply_error(p->conn, "malformed cancel request");
        return;
    }
    job_t *j = job_get((int)id);
    if (!j) {
        reply_error(p->conn, "no such job %u", id);
        return;
    }
    if (j->state == JOB_COMPLETED || j->state == JOB_FAILED ||
        j->state == JOB_CANCELLED || j->state == JOB_FAILED_PERMANENT) {
        reply_error(p->conn, "job %u already %s", id, job_state_str(j->state));
        return;
    }

    str_copy(j->cancel_user, sizeof j->cancel_user, p->client->user);

    if (j->state == JOB_QUEUED || j->state == JOB_WAITING) {
        job_state_t from = j->state;
        char detail[128];
        snprintf(detail, sizeof detail, "requested by %s", p->client->user);
        job_set_state(j, JOB_CANCELLED, detail);
        notify_user(j->user, "[Event] Job %d %s -> CANCELLED (requested by %s).",
                    j->id, job_state_str(from), p->client->user);
        char footer[128];
        snprintf(footer, sizeof footer, "-- Job %u finished --", id);
        notify_log_end(j->id, footer);
        reply_text(p->conn, "Job %u cancelled\n", id);
        sched_request_pass();
        return;
    }

    if (j->state == JOB_RUNNING) {
        worker_t *w = worker_get(j->worker_id);
        if (w && w->conn && !w->conn->closed) {
            log_line("Job %d RUNNING -> CANCELLED (kill sent, requested by %s)",
                     j->id, p->client->user);
            wbuf_t b;
            wb_init(&b);
            wb_u32(&b, j->id);
            wb_u8(&b, (uint8_t)KILL_CANCEL);
            conn_send_wb(w->conn, MSG_S_KILL, &b);
            wb_free(&b);
        } else {
            job_set_state(j, JOB_CANCELLED, "requested by user, worker unavailable");
            notify_user(j->user, "[Event] Job %d RUNNING -> CANCELLED (requested by %s).",
                        j->id, p->client->user);
            char footer[128];
            snprintf(footer, sizeof footer, "-- Job %u finished --", id);
            notify_log_end(j->id, footer);
            sched_request_pass();
        }
        reply_text(p->conn, "Job %u cancelled\n", id);
        return;
    }

    reply_error(p->conn, "cannot cancel job %u in state %s", id, job_state_str(j->state));
}

static void on_migrate(peer_t *p, msg_t *m)
{
    rbuf_t r;
    rb_init(&r, m->data, m->len);
    uint32_t id = rb_u32(&r);

    if (r.err) {
        reply_error(p->conn, "malformed migrate request");
        return;
    }

    job_t *j = job_get((int)id);
    if (!j) {
        reply_error(p->conn, "no such job %u", id);
        return;
    }

    if (j->state != JOB_RUNNING) {
        reply_error(p->conn, "job %u is not RUNNING", id);
        return;
    }

    if (j->migrating) {
        reply_error(p->conn, "job %u is already migrating", id);
        return;
    }

    worker_t *w = worker_get(j->worker_id);
    if (w && w->conn && !w->conn->closed) {
        wbuf_t b;
        wb_init(&b);
        wb_u32(&b, (uint32_t)j->id);
        wb_u8(&b, (uint8_t)KILL_MIGRATE);
        conn_send_wb(w->conn, MSG_S_KILL, &b);
        wb_free(&b);

        j->migrating = 1;
        log_line("Job %d migration initiated off Worker %d", j->id, w->id);
        reply_text(p->conn, "Migrating Job %u off Worker %d. It will resume from checkpoint #%d.",
                   j->id, w->id, j->ckpt_seq);
        return;
    }

    j->migrated_from = w ? w->id : 0;
    j->worker_id     = -1;
    job_set_state(j, JOB_QUEUED, "migrating");

    reply_text(p->conn, "Migrating Job %u off Worker %d. It will resume from checkpoint #%d.",
               j->id, w ? w->id : 0, j->ckpt_seq);
    notify_user(j->user, "[Event] Job %d stopped on Worker %d and moved back to QUEUED; it resumes from checkpoint #%d.",
                j->id, w ? w->id : 0, j->ckpt_seq);

    sched_request_pass();
}

void handle_client_msg(peer_t *p, msg_t *m)
{
    switch (m->type) {
    case MSG_C_NODES:
        on_nodes(p);
        break;
    case MSG_C_SUBMIT:
        on_submit(p, m);
        break;
    case MSG_C_STATUS:
        on_status(p, m);
        break;
    case MSG_C_LOGS:
        on_logs(p, m);
        break;
    case MSG_C_LOGS_STOP:
        if (p->client)
            p->client->follow_job = 0;
        break;
    case MSG_C_CANCEL:
        on_cancel(p, m);
        break;
    case MSG_C_MIGRATE:
        on_migrate(p, m);
        break;
    case MSG_C_CRONS:
        on_crons(p);
        break;
    case MSG_C_CANCEL_CRON:
        on_cancel_cron(p, m);
        break;
    case MSG_C_HELLO:
        reply_error(p->conn, "already logged in as %s", p->client->user);
        break;
    default:
        log_line("Client '%s' sent unexpected %s", p->client->user, msg_type_str(m->type));
        break;
    }
}