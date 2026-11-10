/* spec.c — see spec.h */
#include "spec.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

static int depspec_valid(const char *s)
{
    /* "1,2,g3" — digits, 'g' prefix, commas. Semantic checks are the scheduler's job. */
    if (!*s)
        return 0;
    for (const char *p = s; *p; p++)
        if (!((*p >= '0' && *p <= '9') || *p == ',' || *p == 'g'))
            return 0;
    return 1;
}

int spec_parse(int argc, char **argv, job_spec_t *sp, char *err, size_t errlen)
{
    memset(sp, 0, sizeof *sp);
    if (argc < 1) {
        snprintf(err, errlen, "usage: submit <binary> -cores N -ram MB -time SEC -prio 1-3 "
                              "[-gpu N] [-depends-on 1,g2] [-group G] [-preemptible] "
                              "[-every SEC] [-- args...]");
        return -1;
    }
    if (strlen(argv[0]) >= sizeof sp->binary) {
        snprintf(err, errlen, "binary path too long");
        return -1;
    }
    str_copy(sp->binary, sizeof sp->binary, argv[0]);

    int have_cores = 0, have_ram = 0, have_time = 0, have_prio = 0;
    for (int i = 1; i < argc; i++) {
        const char *f = argv[i];
        if (!strcmp(f, "--")) {
            for (int j = i + 1; j < argc; j++) {
                if (sp->argc >= MAX_JOB_ARGS || strlen(argv[j]) >= JOB_ARG_LEN) {
                    snprintf(err, errlen, "too many / too long program arguments");
                    return -1;
                }
                str_copy(sp->argv[sp->argc++], JOB_ARG_LEN, argv[j]);
            }
            break;
        }
        if (!strcmp(f, "-preemptible")) {
            sp->preemptible = 1;
            continue;
        }
        if (i + 1 >= argc) {
            snprintf(err, errlen, "flag %s needs a value", f);
            return -1;
        }
        const char *v = argv[++i];
        uint32_t n = 0;
        int isnum = parse_u32(v, &n) == 0;

        if (!strcmp(f, "-cores")) {
            if (!isnum || n == 0) goto bad;
            sp->cores = n; have_cores = 1;
        } else if (!strcmp(f, "-ram")) {
            if (!isnum || n == 0) goto bad;
            sp->ram_mb = n; have_ram = 1;
        } else if (!strcmp(f, "-time")) {
            if (!isnum || n == 0) goto bad;
            sp->time_sec = n; have_time = 1;
        } else if (!strcmp(f, "-prio")) {
            if (!isnum || n < 1 || n > 3) goto bad;
            sp->prio = n; have_prio = 1;
        } else if (!strcmp(f, "-gpu")) {
            if (!isnum) goto bad;
            sp->gpu = n;
        } else if (!strcmp(f, "-group")) {
            if (!isnum || n == 0) goto bad;
            sp->group = n;
        } else if (!strcmp(f, "-every")) {
            if (!isnum || n == 0) goto bad;
            sp->every_sec = n;
        } else if (!strcmp(f, "-depends-on")) {
            if (!depspec_valid(v) || strlen(v) >= sizeof sp->depends_on) goto bad;
            str_copy(sp->depends_on, sizeof sp->depends_on, v);
        } else {
            snprintf(err, errlen, "unknown flag %s", f);
            return -1;
        }
        continue;
    bad:
        snprintf(err, errlen, "invalid value '%s' for %s", v, f);
        return -1;
    }

    if (!have_cores || !have_ram || !have_time || !have_prio) {
        snprintf(err, errlen, "missing required flag(s):%s%s%s%s",
                 have_cores ? "" : " -cores", have_ram ? "" : " -ram",
                 have_time ? "" : " -time", have_prio ? "" : " -prio");
        return -1;
    }
    if (sp->every_sec && sp->depends_on[0]) {
        snprintf(err, errlen, "-every cannot be combined with -depends-on");
        return -1;
    }
    return 0;
}

void spec_encode(wbuf_t *b, const job_spec_t *s)
{
    wb_str(b, s->binary);
    wb_u32(b, s->argc);
    for (uint32_t i = 0; i < s->argc; i++)
        wb_str(b, s->argv[i]);
    wb_u32(b, s->cores);
    wb_u32(b, s->ram_mb);
    wb_u32(b, s->time_sec);
    wb_u32(b, s->prio);
    wb_u32(b, s->gpu);
    wb_str(b, s->depends_on);
    wb_u32(b, s->group);
    wb_u8(b, s->preemptible);
    wb_u32(b, s->every_sec);
}

int spec_decode(rbuf_t *r, job_spec_t *s)
{
    memset(s, 0, sizeof *s);
    rb_str(r, s->binary, sizeof s->binary);
    s->argc = rb_u32(r);
    if (s->argc > MAX_JOB_ARGS)
        return -1;
    for (uint32_t i = 0; i < s->argc; i++)
        rb_str(r, s->argv[i], JOB_ARG_LEN);
    s->cores = rb_u32(r);
    s->ram_mb = rb_u32(r);
    s->time_sec = rb_u32(r);
    s->prio = rb_u32(r);
    s->gpu = rb_u32(r);
    rb_str(r, s->depends_on, sizeof s->depends_on);
    s->group = rb_u32(r);
    s->preemptible = rb_u8(r);
    s->every_sec = rb_u32(r);
    if (r->err || !s->binary[0] || s->prio < 1 || s->prio > 3)
        return -1;
    return 0;
}

void spec_describe(const job_spec_t *s, char *out, size_t n)
{
    snprintf(out, n, "%s (cores=%u ram=%uMB time=%us prio=%u gpu=%u%s)",
             s->binary, s->cores, s->ram_mb, s->time_sec, s->prio, s->gpu,
             s->preemptible ? " preemptible" : "");
}

int username_valid(const char *u)
{
    size_t n = strlen(u);
    if (n < 1 || n > USERNAME_MAX)
        return 0;
    for (const char *p = u; *p; p++) {
        char c = *p;
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
            return 0;
    }
    return 1;
}
