/*
 * log.h — the single central log_line() required by Section 7.
 *
 *   [14:03:21] [SCHEDULER] Worker 1001 -> DEAD (3 missed heartbeats)
 *   [14:03:22] [WORKER 1002] Job 2 ASSIGNED, forking...
 *
 * Every state change, scheduling decision and discovery outcome must go
 * through log_line(). Do not printf() logs anywhere else in the scheduler
 * or worker. (The client prints user-facing text with plain printf.)
 */
#ifndef OSN_LOG_H
#define OSN_LOG_H

void log_init(const char *component);   /* "SCHEDULER" or "WORKER" */
void log_set_id(int id);                /* worker id once registered; -1 = none */
void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif /* OSN_LOG_H */
