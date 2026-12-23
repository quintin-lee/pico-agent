#include "services/ai/tools/mcp/mcp_stdio_pool.h"

#include "services/ai/tools/mcp/mcp_config.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Pool entry. client->last_used is not stored in mf_mcp_client_t; the pool maintains its own timestamp.
   pool == true means the entry is pool-managed (child alive for reuse); false means short-lived outside the pool
   (freed directly on caller release). in_progress means client is still initializing
   (client==NULL placeholder), and other threads must not reuse this slot. */
typedef struct {
    int64_t          user_id;
    int64_t          server_id;
    mf_mcp_client_t* client;
    time_t           last_used;
    uint64_t         reserve_id;  /* Unique token for a placeholder slot: prevents index drift / out-of-bounds after unlocking */
    bool             in_use;      /* Held by a dispatch, skipped by evict */
    bool             pool;        /* Pool entry (vs short-lived) */
    bool             in_progress; /* client==NULL placeholder: initialize in progress */
    bool             stale;       /* Config-changed/deleted marker: destroy immediately on release or handshake completion */
} pool_entry_t;

#define MF_MCP_STDIO_POOL_CAP 64
static pool_entry_t
    s_pool[MF_MCP_STDIO_POOL_CAP]; /* Fixed capacity, upper bound controlled by PICO_AGENT_MCP_STDIO_MAX_PROCS */
static size_t          s_pool_count = 0;
static uint64_t        s_next_reserve_id = 0;
static bool            s_shutting_down = false;
static pthread_mutex_t s_pool_lock = PTHREAD_MUTEX_INITIALIZER;

/* After unlocking to perform I/O, relocate the placeholder slot by reserve_id; never reuse the pre-unlock array index. */
static size_t
find_reserved_slot(uint64_t reserve_id)
{
    if (reserve_id == 0) {
        return SIZE_MAX;
    }
    for (size_t i = 0; i < s_pool_count; i++) {
        if (s_pool[i].in_progress && s_pool[i].reserve_id == reserve_id) {
            return i;
        }
    }
    return SIZE_MAX;
}

/* Find a 'ready' idle slot for (user, server): !in_use && !in_progress.
   in_progress slots (client==NULL placeholder, initialize running) must not be reused -
   other threads must take the short-lived path rather than wait for the handshake to finish. */
static size_t
find_idle_slot(int64_t user_id, int64_t server_id)
{
    size_t scan = s_pool_count;
    for (size_t i = 0; i < scan; i++) {
        if (s_pool[i].user_id == user_id && s_pool[i].server_id == server_id && !s_pool[i].in_use &&
            !s_pool[i].in_progress && !s_pool[i].stale) {
            return i;
        }
    }
    return SIZE_MAX;
}

/* Check whether (user, server) already has an 'in progress' slot (in_progress). */
static size_t
find_in_progress_slot(int64_t user_id, int64_t server_id)
{
    size_t scan = s_pool_count;
    for (size_t i = 0; i < scan; i++) {
        if (s_pool[i].user_id == user_id && s_pool[i].server_id == server_id &&
            s_pool[i].in_progress) {
            return i;
        }
    }
    return SIZE_MAX;
}

mf_mcp_client_t*
mf_mcp_stdio_pool_acquire(
    int64_t user_id, int64_t server_id, const mf_mcp_server_t* server, char* err, size_t err_sz)
{
    /* Pool disabled (_STDIO_MAX_PROCS=0) or non-stdio: take the short-lived new/free path, do not enter the pool */
    if (mf_mcp_config_stdio_max_procs() <= 0 || !server ||
        server->transport != MCP_TRANSPORT_STDIO) {
        mf_mcp_client_t* c = mf_mcp_client_new(server);
        if (c && mf_mcp_client_initialize(c, err, err_sz) != 0) {
            mf_mcp_client_free(c);
            return NULL;
        }
        return c; /* Caller is responsible for mf_mcp_client_free (outside the pool) */
    }

    int max = mf_mcp_config_stdio_max_procs();
    if (max <= 0 || max > MF_MCP_STDIO_POOL_CAP) {
        max = MF_MCP_STDIO_POOL_CAP;
    }

    /* Phase 1: pure bookkeeping under lock - hit ready idle / preempt LRU / reserve placeholder slot.
       All spawn + handshake I/O (initialize) and eviction cleanup (mf_mcp_client_free) run outside
       the lock to avoid holding it during blocking operations or serializing concurrent dispatches. */
    mf_mcp_client_t* evicted_dead = NULL;
    pthread_mutex_lock(&s_pool_lock);

    if (s_shutting_down) {
        pthread_mutex_unlock(&s_pool_lock);
        if (err && err_sz) {
            snprintf(err, err_sz, "mcp stdio pool: shut down");
        }
        return NULL;
    }

    size_t slot = find_idle_slot(user_id, server_id);
    if (slot != SIZE_MAX) {
        /* Hit a ready idle entry: mark in use, update the LRU timestamp */
        s_pool[slot].in_use = true;
        s_pool[slot].last_used = time(NULL);
        mf_mcp_client_t* got = s_pool[slot].client;
        pthread_mutex_unlock(&s_pool_lock);
        return got; /* Caller releases when done; hit does not re-run initialize (session preserved) */
    }

    /* Another thread is handshaking for the same (user, server): do not wait or preempt, use short-lived */
    if (find_in_progress_slot(user_id, server_id) != SIZE_MAX) {
        pthread_mutex_unlock(&s_pool_lock);
        goto short_lived;
    }

    /* When the pool is full, first LRU-evict a 'ready and idle' entry (only non-in_progress ones);
       remove its pointer from the pool under the lock first, then free its child process after unlocking
       to avoid blocking waitpid while holding the lock. */
    if (s_pool_count >= (size_t)max || s_pool_count >= MF_MCP_STDIO_POOL_CAP) {
        size_t victim = SIZE_MAX;
        time_t oldest = 0;
        for (size_t i = 0; i < s_pool_count; i++) {
            if (s_pool[i].in_use || s_pool[i].in_progress) {
                continue;
            }
            if (victim == SIZE_MAX || s_pool[i].last_used < oldest) {
                oldest = s_pool[i].last_used;
                victim = i;
            }
        }
        if (victim == SIZE_MAX) {
            /* All entries occupied/in-progress and pool full: use short-lived (safe isolation of concurrent requests) */
            pthread_mutex_unlock(&s_pool_lock);
            goto short_lived;
        }
        evicted_dead = s_pool[victim].client;
        s_pool[victim] = s_pool[--s_pool_count];
    }

    /* Reserve a placeholder slot: in_progress=true / client=NULL, initialize later outside the lock */
    if (s_pool_count >= MF_MCP_STDIO_POOL_CAP) {
        pthread_mutex_unlock(&s_pool_lock);
        if (evicted_dead) {
            mf_mcp_client_free(evicted_dead);
        }
        goto short_lived;
    }
    size_t   reserve = s_pool_count++;
    uint64_t my_reserve_id = ++s_next_reserve_id;
    if (my_reserve_id == 0) {
        my_reserve_id = ++s_next_reserve_id;
    }
    s_pool[reserve].user_id = user_id;
    s_pool[reserve].server_id = server_id;
    s_pool[reserve].client = NULL;
    s_pool[reserve].last_used = time(NULL);
    s_pool[reserve].reserve_id = my_reserve_id;
    s_pool[reserve].in_use = true;
    s_pool[reserve].pool = true;
    s_pool[reserve].in_progress = true;
    s_pool[reserve].stale = false;
    pthread_mutex_unlock(&s_pool_lock);

    if (evicted_dead) {
        mf_mcp_client_free(evicted_dead);
    }

    /* Phase 2: spawn + handshake outside the lock (child process I/O, seconds).
       The placeholder slot is reserved, so concurrent threads with the same key see in_progress in Phase 1
       and switch to short-lived. Note: while unlocked, s_pool may be compacted by eviction or cleared by
       shutdown, so after re-locking the index must be relocated via find_reserved_slot(my_reserve_id). */
    {
        mf_mcp_client_t* c = mf_mcp_client_new(server);
        if (!c) {
            pthread_mutex_lock(&s_pool_lock);
            size_t idx = find_reserved_slot(my_reserve_id);
            if (idx != SIZE_MAX && s_pool_count > 0) {
                s_pool[idx] = s_pool[--s_pool_count]; /* Reclaim the placeholder slot */
            }
            if (s_shutting_down && s_pool_count == 0) {
                s_shutting_down = false;
            }
            pthread_mutex_unlock(&s_pool_lock);
            if (err && err_sz) {
                snprintf(err, err_sz, "mcp stdio pool: OOM");
            }
            return NULL;
        }
        if (mf_mcp_client_initialize(c, err, err_sz) != 0) {
            mf_mcp_client_free(c);
            pthread_mutex_lock(&s_pool_lock);
            size_t idx = find_reserved_slot(my_reserve_id);
            if (idx != SIZE_MAX && s_pool_count > 0) {
                s_pool[idx] = s_pool[--s_pool_count]; /* Reclaim the placeholder slot */
            }
            if (s_shutting_down && s_pool_count == 0) {
                s_shutting_down = false;
            }
            pthread_mutex_unlock(&s_pool_lock);
            return NULL;
        }

        /* Phase 3: relocate the placeholder slot under lock and fill in the ready entry */
        pthread_mutex_lock(&s_pool_lock);
        size_t idx = find_reserved_slot(my_reserve_id);
        if (idx == SIZE_MAX || s_shutting_down || s_pool[idx].stale) {
            bool was_stale = (idx != SIZE_MAX && s_pool[idx].stale);
            /* Pool shut down or server config changed during handshake: remove placeholder, free client and return failure */
            if (idx != SIZE_MAX && s_pool_count > 0) {
                s_pool[idx] = s_pool[--s_pool_count];
            }
            if (s_shutting_down && s_pool_count == 0) {
                s_shutting_down = false;
            }
            pthread_mutex_unlock(&s_pool_lock);
            mf_mcp_client_free(c);
            if (err && err_sz) {
                snprintf(err,
                         err_sz,
                         "%s",
                         was_stale ? "mcp stdio pool: server config changed during initialize"
                                   : "mcp stdio pool: shut down during initialize");
            }
            return NULL;
        }
        s_pool[idx].client = c;
        s_pool[idx].in_progress = false;
        s_pool[idx].reserve_id = 0;
        s_pool[idx].last_used = time(NULL);
        pthread_mutex_unlock(&s_pool_lock);
        return c; /* Pool entry: caller MUST release when done */
    }

short_lived:
    /* Short-lived outside pool: spawn + handshake entirely outside lock; freed directly on release (pool=false) */
    mf_mcp_client_t* c = mf_mcp_client_new(server);
    if (c && mf_mcp_client_initialize(c, err, err_sz) != 0) {
        mf_mcp_client_free(c);
        return NULL;
    }
    return c; /* Caller releases (outside-pool entries freed directly) */
}

void
mf_mcp_stdio_pool_release(mf_mcp_client_t* client)
{
    if (!client) {
        return;
    }
    mf_mcp_client_t* to_free = NULL;
    pthread_mutex_lock(&s_pool_lock);
    for (size_t i = 0; i < s_pool_count; i++) {
        if (s_pool[i].client == client) {
            if (s_shutting_down || s_pool[i].stale) {
                to_free = s_pool[i].client;
                s_pool[i] = s_pool[--s_pool_count];
                if (s_shutting_down && s_pool_count == 0) {
                    s_shutting_down = false;
                }
            } else {
                s_pool[i].in_use = false;
                s_pool[i].last_used = time(NULL);
            }
            pthread_mutex_unlock(&s_pool_lock);
            if (to_free) {
                mf_mcp_client_free(to_free);
            }
            return; /* Pool entry: keep child process alive for reuse on next acquire */
        }
    }
    pthread_mutex_unlock(&s_pool_lock);
    /* Outside-pool entry (pool disabled/full fallback): close the child process directly */
    mf_mcp_client_free(client);
}

void
mf_mcp_stdio_pool_discard(mf_mcp_client_t* client)
{
    if (!client) {
        return;
    }
    pthread_mutex_lock(&s_pool_lock);
    for (size_t i = 0; i < s_pool_count; i++) {
        if (s_pool[i].client == client) {
            s_pool[i] = s_pool[--s_pool_count];
            if (s_shutting_down && s_pool_count == 0) {
                s_shutting_down = false;
            }
            break;
        }
    }
    pthread_mutex_unlock(&s_pool_lock);
    mf_mcp_client_free(client);
}

int
mf_mcp_stdio_pool_evict_server(int64_t user_id, int64_t server_id)
{
    if (user_id <= 0 || server_id <= 0) {
        return 0;
    }
    mf_mcp_client_t* dead[MF_MCP_STDIO_POOL_CAP];
    size_t           dead_count = 0;
    int              evicted = 0;

    pthread_mutex_lock(&s_pool_lock);
    size_t i = 0;
    while (i < s_pool_count) {
        if (s_pool[i].user_id == user_id && s_pool[i].server_id == server_id) {
            if (!s_pool[i].in_use && !s_pool[i].in_progress) {
                if (s_pool[i].client && dead_count < MF_MCP_STDIO_POOL_CAP) {
                    dead[dead_count++] = s_pool[i].client;
                }
                s_pool[i] = s_pool[--s_pool_count];
                evicted++;
                continue;
            }
            s_pool[i].stale = true;
        }
        i++;
    }
    pthread_mutex_unlock(&s_pool_lock);

    for (size_t k = 0; k < dead_count; k++) {
        mf_mcp_client_free(dead[k]);
    }
    return evicted;
}

int
mf_mcp_stdio_pool_evict_idle(void)
{
    int ttl = mf_mcp_config_cache_ttl_sec();
    if (ttl <= 0) {
        return 0;
    }
    time_t           now = time(NULL);
    mf_mcp_client_t* dead[MF_MCP_STDIO_POOL_CAP];
    size_t           dead_count = 0;
    int              evicted = 0;

    pthread_mutex_lock(&s_pool_lock);
    size_t i = 0;
    while (i < s_pool_count) {
        /* Skip in-progress placeholder slots: initialize is cleaned up by the owning thread, evict must not touch
           client==NULL slots (mf_mcp_client_free(NULL) is a no-op, but last-slot compaction would also
           move the in_progress flag, breaking the owning thread's backfill). */
        if (s_pool[i].in_progress) {
            i++;
            continue;
        }
        if (!s_pool[i].in_use && (now - s_pool[i].last_used) > (time_t)ttl) {
            if (s_pool[i].client && dead_count < MF_MCP_STDIO_POOL_CAP) {
                dead[dead_count++] = s_pool[i].client;
            }
            s_pool[i] = s_pool[--s_pool_count]; /* Last-slot overwrite */
            evicted++;
            /* Do not i++, re-check the overwritten last slot */
        } else {
            i++;
        }
    }
    pthread_mutex_unlock(&s_pool_lock);

    for (size_t k = 0; k < dead_count; k++) {
        mf_mcp_client_free(dead[k]);
    }
    return evicted;
}

int
mf_mcp_stdio_pool_shutdown(void)
{
    mf_mcp_client_t* dead[MF_MCP_STDIO_POOL_CAP];
    size_t           dead_count = 0;
    int              count = 0;

    pthread_mutex_lock(&s_pool_lock);
    s_shutting_down = true;
    size_t i = 0;
    while (i < s_pool_count) {
        if (!s_pool[i].in_use && !s_pool[i].in_progress) {
            /* Idle entry: remove immediately and free the child process */
            if (s_pool[i].client && dead_count < MF_MCP_STDIO_POOL_CAP) {
                dead[dead_count++] = s_pool[i].client;
            }
            s_pool[i] = s_pool[--s_pool_count];
            count++;
        } else {
            /* Active/in-progress entry: mark stale so the owning thread destroys the
             * child process on release/backfill instead of keeping it alive for reuse. */
            s_pool[i].stale = true;
            i++;
        }
    }
    if (s_pool_count == 0) {
        s_shutting_down = false;
    }
    pthread_mutex_unlock(&s_pool_lock);

    for (size_t k = 0; k < dead_count; k++) {
        mf_mcp_client_free(dead[k]);
    }
    return count;
}
