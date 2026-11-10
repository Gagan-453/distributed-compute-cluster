/* spec.h — parse / (de)serialise a job submission, validate usernames. */
#ifndef OSN_SPEC_H
#define OSN_SPEC_H

#include <stddef.h>
#include "protocol.h"
#include "wire.h"

/* argv[0] = binary, rest = flags. Program arguments may follow "--":
 *   submit ./sleeper -cores 1 -ram 64 -time 10 -prio 2 -- 5
 * Returns 0 on success; on failure fills err and returns -1. */
int  spec_parse(int argc, char **argv, job_spec_t *out, char *err, size_t errlen);
void spec_encode(wbuf_t *b, const job_spec_t *s);
int  spec_decode(rbuf_t *r, job_spec_t *s);          /* 0 ok, -1 malformed */
void spec_describe(const job_spec_t *s, char *out, size_t n); /* one-line summary */

/* 1..31 chars of [A-Za-z0-9_.-] (Section 3). */
int  username_valid(const char *u);

#endif /* OSN_SPEC_H */
