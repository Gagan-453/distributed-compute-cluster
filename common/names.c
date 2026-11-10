/* names.c — enum -> string helpers for logs and client output. */
#include "protocol.h"

const char *job_state_str(job_state_t s)
{
    switch (s) {
    case JOB_WAITING:          return "WAITING";
    case JOB_QUEUED:           return "QUEUED";
    case JOB_RUNNING:          return "RUNNING";
    case JOB_COMPLETED:        return "COMPLETED";
    case JOB_FAILED:           return "FAILED";
    case JOB_CANCELLED:        return "CANCELLED";
    case JOB_LOST:             return "LOST";
    case JOB_FAILED_PERMANENT: return "FAILED_PERMANENT";
    }
    return "UNKNOWN";
}

const char *worker_state_str(worker_state_t s)
{
    switch (s) {
    case W_ALIVE:     return "ALIVE";
    case W_SUSPECTED: return "SUSPECTED";
    case W_DEAD:      return "DEAD";
    case W_DRAINING:  return "DRAINING";
    }
    return "UNKNOWN";
}

const char *algo_str(sched_algo_t a)
{
    return a == ALGO_PRIORITY ? "PRIORITY" : "FIFO";
}

const char *msg_type_str(uint32_t t)
{
    switch (t) {
    case MSG_C_HELLO:          return "C_HELLO";
    case MSG_C_SUBMIT:         return "C_SUBMIT";
    case MSG_C_STATUS:         return "C_STATUS";
    case MSG_C_NODES:          return "C_NODES";
    case MSG_C_LOGS:           return "C_LOGS";
    case MSG_C_LOGS_STOP:      return "C_LOGS_STOP";
    case MSG_C_CANCEL:         return "C_CANCEL";
    case MSG_C_MIGRATE:        return "C_MIGRATE";
    case MSG_C_CRONS:          return "C_CRONS";
    case MSG_C_CANCEL_CRON:    return "C_CANCEL_CRON";
    case MSG_S_LOGIN_OK:       return "S_LOGIN_OK";
    case MSG_S_SUBMIT_RESP:    return "S_SUBMIT_RESP";
    case MSG_S_TEXT:           return "S_TEXT";
    case MSG_S_ERROR:          return "S_ERROR";
    case MSG_S_EVENT:          return "S_EVENT";
    case MSG_S_LOG_DATA:       return "S_LOG_DATA";
    case MSG_S_LOG_END:        return "S_LOG_END";
    case MSG_W_REGISTER:       return "W_REGISTER";
    case MSG_W_HEARTBEAT:      return "W_HEARTBEAT";
    case MSG_W_JOB_STARTED:    return "W_JOB_STARTED";
    case MSG_W_JOB_OUTPUT:     return "W_JOB_OUTPUT";
    case MSG_W_JOB_DONE:       return "W_JOB_DONE";
    case MSG_W_DRAIN:          return "W_DRAIN";
    case MSG_W_CACHE_INV:      return "W_CACHE_INV";
    case MSG_W_CACHE_MISS:     return "W_CACHE_MISS";
    case MSG_W_CHECKPOINT:     return "W_CHECKPOINT";
    case MSG_S_REGISTER_OK:    return "S_REGISTER_OK";
    case MSG_S_ASSIGN:         return "S_ASSIGN";
    case MSG_S_FILE_BEGIN:     return "S_FILE_BEGIN";
    case MSG_S_FILE_CHUNK:     return "S_FILE_CHUNK";
    case MSG_S_FILE_END:       return "S_FILE_END";
    case MSG_S_CHECKPOINT_PUT: return "S_CHECKPOINT_PUT";
    case MSG_S_KILL:           return "S_KILL";
    case MSG_S_DRAIN_ACK:      return "S_DRAIN_ACK";
    }
    return "UNKNOWN_MSG";
}
