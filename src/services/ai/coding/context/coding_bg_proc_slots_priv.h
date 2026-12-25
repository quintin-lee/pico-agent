#pragma once

#include "services/ai/coding/context/coding_bg_proc_priv.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define CODING_BG_MAX_PROCS     32
#define CODING_BG_BUF_CAP       (128 * 1024)
#define CODING_BG_WAIT_DEFAULT  500
#define CODING_BG_WAIT_MAX      60000
#define CODING_BG_IDLE_YIELD_MS 50

typedef struct {
    bool    used;
    bool    running;
    bool    stopping;
    bool    is_pty;
    char    proc_id[32];
    int     session_id;
    pid_t   pid;
    int     in_fd;
    int     out_fd;
    char    command[256];
    char    cwd[PATH_MAX];
    int     exit_code;
    int64_t started_at;
    char*   buf;
    size_t  buf_len;
    size_t  read_cursor;
    size_t  total_output_bytes;
} coding_bg_slot_t;

void              coding_bg_proc_priv_lock(void);
void              coding_bg_proc_priv_unlock(void);
coding_bg_slot_t* coding_bg_proc_priv_slots(void);
unsigned          coding_bg_proc_priv_next_seq(void);
int64_t           coding_bg_proc_priv_mono_ms(void);
void              coding_bg_proc_priv_slot_drain_locked(coding_bg_slot_t* s);
void              coding_bg_proc_priv_slot_reap_locked(coding_bg_slot_t* s);
char*             coding_bg_proc_priv_slot_consume_locked(coding_bg_slot_t* s);
coding_bg_slot_t* coding_bg_proc_priv_find_slot_locked(const char* proc_id);
void              coding_bg_proc_priv_slot_free_locked(coding_bg_slot_t* s);
