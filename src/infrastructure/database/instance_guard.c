#include "infrastructure/database/instance_guard.h"

#include "common/db.h"

#include <errno.h>
#include <openssl/rand.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MF_INSTANCE_PEER_SUMMARY_CAP 512
#define MF_INSTANCE_PEER_SUMMARY_MAX 4

struct mf_instance_guard_s {
    csilk_db_pool_t*     pool;
    char                 instance_id[MF_INSTANCE_ID_MAX];
    char                 hostname[MF_INSTANCE_HOST_MAX];
    int64_t              pid;
    int                  lease_ttl_sec;
    int                  heartbeat_interval_sec;
    pthread_mutex_t      mutex;
    pthread_cond_t       cond;
    pthread_t            thread;
    bool                 cond_init;
    bool                 thread_started;
    bool                 stopping;
    mf_instance_status_t status;
};

static pthread_mutex_t            g_active_lock = PTHREAD_MUTEX_INITIALIZER;
static const mf_instance_guard_t* g_active_guard = NULL;
static mf_instance_status_t       g_active_status = {0};
static atomic_uint_fast64_t       g_id_fallback_seq = 1;

static void
format_hex_lower(const unsigned char* src, size_t len, char* dst)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < len; i++) {
        dst[i * 2] = hex[(src[i] >> 4) & 0x0f];
        dst[i * 2 + 1] = hex[src[i] & 0x0f];
    }
    dst[len * 2] = '\0';
}

int
mf_instance_guard_generate_id(char* out, size_t out_cap)
{
    if (!out || out_cap < 25) {
        return -1;
    }

    unsigned char raw[12];
    if (RAND_bytes(raw, (int)sizeof(raw)) != 1) {
        uint64_t seq = atomic_fetch_add_explicit(&g_id_fallback_seq, 1, memory_order_relaxed);
        uint64_t now = (uint64_t)time(NULL);
        uint64_t pid = (uint64_t)getpid();
        for (int i = 0; i < 4; i++) {
            raw[i] = (unsigned char)((now >> (i * 8)) & 0xff);
            raw[4 + i] = (unsigned char)((pid >> (i * 8)) & 0xff);
            raw[8 + i] = (unsigned char)((seq >> (i * 8)) & 0xff);
        }
    }

    format_hex_lower(raw, sizeof(raw), out);
    return 0;
}

static void
resolve_hostname(const char* override_host, char* out, size_t out_cap)
{
    out[0] = '\0';
    if (override_host && override_host[0]) {
        snprintf(out, out_cap, "%s", override_host);
        return;
    }
    if (gethostname(out, out_cap) != 0) {
        snprintf(out, out_cap, "unknown");
        return;
    }
    out[out_cap - 1] = '\0';
}

static void
publish_status_if_active(const mf_instance_guard_t* guard, const mf_instance_status_t* snapshot)
{
    pthread_mutex_lock(&g_active_lock);
    if (g_active_guard == guard && snapshot) {
        g_active_status = *snapshot;
    }
    pthread_mutex_unlock(&g_active_lock);
}

static void
append_peer_summary(char*       buf,
                    size_t      cap,
                    size_t*     offset,
                    const char* peer_id,
                    const char* peer_host,
                    int64_t     peer_pid,
                    int         index)
{
    if (!buf || !offset || *offset >= cap) {
        return;
    }
    const char* safe_id = (peer_id && peer_id[0]) ? peer_id : "unknown";
    const char* safe_host = (peer_host && peer_host[0]) ? peer_host : "unknown";
    int         written = snprintf(buf + *offset,
                                   cap - *offset,
                                   "%s%s(%s:%lld)",
                                   index > 0 ? ", " : "",
                                   safe_id,
                                   safe_host,
                                   (long long)peer_pid);
    if (written > 0) {
        size_t avail = cap - *offset - 1;
        *offset += (size_t)written < avail ? (size_t)written : avail;
    }
}

static int
probe_once(mf_instance_guard_t* guard, int64_t now_ts, bool is_startup)
{
    if (!guard || !guard->pool) {
        return -1;
    }
    if (now_ts <= 0) {
        now_ts = (int64_t)time(NULL);
    }
    int64_t expires_at = now_ts + (int64_t)guard->lease_ttl_sec;

    const csilk_db_param_t del_params[] = {
        db_param_i64(now_ts),
        csilk_db_params_end(),
    };
    if (csilk_db_exec_param_typed(
            guard->pool, "DELETE FROM runtime_instances WHERE expires_at <= ?", del_params) != 0) {
        goto degraded;
    }

    const csilk_db_param_t upsert_params[] = {
        db_param_text(guard->instance_id),
        db_param_text(guard->hostname),
        db_param_i64(guard->pid),
        db_param_i64(now_ts),
        db_param_i64(now_ts),
        db_param_i64(expires_at),
        csilk_db_params_end(),
    };
    const char* upsert_sql =
        "INSERT INTO runtime_instances "
        "    (instance_id, hostname, pid, started_at, heartbeat_at, expires_at) "
        "VALUES (?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(instance_id) DO UPDATE SET "
        "    hostname = excluded.hostname, "
        "    pid = excluded.pid, "
        "    heartbeat_at = excluded.heartbeat_at, "
        "    expires_at = excluded.expires_at";
    if (csilk_db_exec_param_typed(guard->pool, upsert_sql, upsert_params) != 0) {
        goto degraded;
    }

    const csilk_db_param_t peer_params[] = {
        db_param_i64(now_ts),
        db_param_text(guard->instance_id),
        csilk_db_params_end(),
    };
    csilk_json_t* peers =
        csilk_db_query_param_json_typed(guard->pool,
                                        "SELECT instance_id, hostname, pid, started_at "
                                        "FROM runtime_instances "
                                        "WHERE expires_at > ? AND instance_id <> ? "
                                        "ORDER BY started_at ASC",
                                        peer_params);
    if (!peers) {
        goto degraded;
    }

    size_t peer_total = csilk_json_array_size(peers);
    int    peer_count = (int)peer_total;
    char   summary[MF_INSTANCE_PEER_SUMMARY_CAP];
    summary[0] = '\0';
    size_t summary_off = 0;

    int listed =
        peer_count < MF_INSTANCE_PEER_SUMMARY_MAX ? peer_count : MF_INSTANCE_PEER_SUMMARY_MAX;
    for (int i = 0; i < listed; i++) {
        const csilk_json_t* row = csilk_json_array_get(peers, (size_t)i);
        const char*         pid_str = csilk_json_get_string(row, "instance_id");
        const char*         phost = csilk_json_get_string(row, "hostname");
        int64_t             ppid = db_get_int(row, "pid");
        append_peer_summary(summary, sizeof(summary), &summary_off, pid_str, phost, ppid, i);
    }
    if (peer_count > MF_INSTANCE_PEER_SUMMARY_MAX && summary_off < sizeof(summary) - 1) {
        (void)snprintf(summary + summary_off,
                       sizeof(summary) - summary_off,
                       ", +%d more",
                       peer_count - MF_INSTANCE_PEER_SUMMARY_MAX);
    }
    csilk_json_free(peers);

    mf_instance_status_t snapshot;
    int                  prev_peer_count = 0;
    pthread_mutex_lock(&guard->mutex);
    prev_peer_count = guard->status.peer_count;
    guard->status.active = true;
    guard->status.last_heartbeat_at = now_ts;
    guard->status.peer_count = peer_count;
    guard->status.active_instances = 1 + peer_count;
    guard->status.multi_replica_detected = (peer_count > 0);
    guard->status.probe_degraded = false;
    snapshot = guard->status;
    pthread_mutex_unlock(&guard->mutex);

    publish_status_if_active(guard, &snapshot);

    if (is_startup) {
        CSILK_LOG_I("[instance-guard] registered instance_id=%s host=%s pid=%lld lease_ttl=%ds",
                    guard->instance_id,
                    guard->hostname,
                    (long long)guard->pid,
                    guard->lease_ttl_sec);
    }

    if (peer_count > 0 && (is_startup || prev_peer_count == 0 || peer_count > prev_peer_count)) {
        CSILK_LOG_W("[instance-guard] WARNING: %s (self=%s, active_instances=%d, peers=[%s]). "
                    "Valuation/index caches (g_rates/g_indices_cache) may drift across replicas. "
                    "Stale leases expire after %ds.",
                    MF_INSTANCE_MULTI_REPLICA_WARNING,
                    guard->instance_id,
                    snapshot.active_instances,
                    summary,
                    guard->lease_ttl_sec);
        fprintf(stderr,
                "[instance-guard] WARNING: %s (self=%s, active_instances=%d, peers=[%s]). "
                "Valuation/index caches (g_rates/g_indices_cache) may drift across replicas. "
                "Stale leases expire after %ds.\n",
                MF_INSTANCE_MULTI_REPLICA_WARNING,
                guard->instance_id,
                snapshot.active_instances,
                summary,
                guard->lease_ttl_sec);
    } else if (!is_startup && prev_peer_count > 0 && peer_count == 0) {
        CSILK_LOG_I("[instance-guard] single-instance state restored for instance_id=%s",
                    guard->instance_id);
    }

    return 0;

degraded:
    {
        mf_instance_status_t snapshot;
        pthread_mutex_lock(&guard->mutex);
        guard->status.active = true;
        guard->status.probe_degraded = true;
        if (guard->status.active_instances < 1) {
            guard->status.active_instances = 1;
        }
        snapshot = guard->status;
        pthread_mutex_unlock(&guard->mutex);

        publish_status_if_active(guard, &snapshot);

        CSILK_LOG_W(
            "[instance-guard] degraded probe for instance_id=%s (runtime_instances unavailable)",
            guard->instance_id);
        return -1;
    }
}

static void*
heartbeat_thread_main(void* arg)
{
    mf_instance_guard_t* guard = (mf_instance_guard_t*)arg;
    pthread_mutex_lock(&guard->mutex);
    while (!guard->stopping) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += guard->heartbeat_interval_sec;
        (void)pthread_cond_timedwait(&guard->cond, &guard->mutex, &ts);
        if (guard->stopping) {
            break;
        }
        pthread_mutex_unlock(&guard->mutex);
        (void)probe_once(guard, 0, false);
        pthread_mutex_lock(&guard->mutex);
    }
    pthread_mutex_unlock(&guard->mutex);
    return NULL;
}

int
mf_instance_guard_start(csilk_db_pool_t*                   pool,
                        const mf_instance_guard_options_t* opts,
                        mf_instance_guard_t**              out_guard)
{
    if (!pool || !out_guard) {
        return -1;
    }
    *out_guard = NULL;

    mf_instance_guard_t* guard = calloc(1, sizeof(*guard));
    if (!guard) {
        return -1;
    }

    guard->pool = pool;
    guard->lease_ttl_sec =
        (opts && opts->lease_ttl_sec > 0) ? opts->lease_ttl_sec : MF_INSTANCE_DEFAULT_TTL;
    guard->heartbeat_interval_sec = (opts && opts->heartbeat_interval_sec > 0)
                                        ? opts->heartbeat_interval_sec
                                        : MF_INSTANCE_DEFAULT_BEAT;
    guard->pid = (opts && opts->pid > 0) ? opts->pid : (int64_t)getpid();

    if (opts && opts->instance_id && opts->instance_id[0]) {
        snprintf(guard->instance_id, sizeof(guard->instance_id), "%s", opts->instance_id);
    } else if (mf_instance_guard_generate_id(guard->instance_id, sizeof(guard->instance_id)) != 0) {
        free(guard);
        return -1;
    }
    resolve_hostname(opts ? opts->hostname : NULL, guard->hostname, sizeof(guard->hostname));

    int64_t now_ts = (int64_t)time(NULL);
    guard->status.active = true;
    snprintf(
        guard->status.instance_id, sizeof(guard->status.instance_id), "%s", guard->instance_id);
    guard->status.started_at = now_ts;
    guard->status.active_instances = 1;

    if (pthread_mutex_init(&guard->mutex, NULL) != 0) {
        free(guard);
        return -1;
    }

    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
    if (pthread_cond_init(&guard->cond, &cattr) != 0) {
        pthread_condattr_destroy(&cattr);
        pthread_mutex_destroy(&guard->mutex);
        free(guard);
        return -1;
    }
    pthread_condattr_destroy(&cattr);
    guard->cond_init = true;

    (void)probe_once(guard, now_ts, true);

    if (opts && opts->start_heartbeat_thread) {
        if (pthread_create(&guard->thread, NULL, heartbeat_thread_main, guard) == 0) {
            guard->thread_started = true;
        } else {
            CSILK_LOG_W("[instance-guard] failed to start heartbeat thread for instance_id=%s",
                        guard->instance_id);
        }
    }

    *out_guard = guard;
    return 0;
}

int
mf_instance_guard_heartbeat(mf_instance_guard_t* guard, int64_t now_ts)
{
    if (!guard) {
        return -1;
    }
    return probe_once(guard, now_ts, false);
}

void
mf_instance_guard_get_status(const mf_instance_guard_t* guard, mf_instance_status_t* out_status)
{
    if (!out_status) {
        return;
    }
    memset(out_status, 0, sizeof(*out_status));
    if (!guard) {
        return;
    }
    mf_instance_guard_t* self = (mf_instance_guard_t*)guard;
    pthread_mutex_lock(&self->mutex);
    *out_status = self->status;
    pthread_mutex_unlock(&self->mutex);
}

void
mf_instance_guard_set_active(mf_instance_guard_t* guard)
{
    mf_instance_status_t snapshot = {0};
    if (guard) {
        mf_instance_guard_get_status(guard, &snapshot);
    }
    pthread_mutex_lock(&g_active_lock);
    g_active_guard = guard;
    g_active_status = snapshot;
    pthread_mutex_unlock(&g_active_lock);
}

void
mf_instance_guard_clear_active(const mf_instance_guard_t* guard)
{
    pthread_mutex_lock(&g_active_lock);
    if (!guard || g_active_guard == guard) {
        g_active_guard = NULL;
        memset(&g_active_status, 0, sizeof(g_active_status));
    }
    pthread_mutex_unlock(&g_active_lock);
}

void
mf_instance_guard_get_active_status(mf_instance_status_t* out_status)
{
    if (!out_status) {
        return;
    }
    pthread_mutex_lock(&g_active_lock);
    *out_status = g_active_status;
    pthread_mutex_unlock(&g_active_lock);
}

void
mf_instance_guard_stop(mf_instance_guard_t* guard)
{
    if (!guard) {
        return;
    }

    pthread_mutex_lock(&guard->mutex);
    guard->stopping = true;
    if (guard->cond_init) {
        pthread_cond_broadcast(&guard->cond);
    }
    bool started = guard->thread_started;
    pthread_mutex_unlock(&guard->mutex);

    if (started) {
        pthread_join(guard->thread, NULL);
        guard->thread_started = false;
    }

    mf_instance_guard_clear_active(guard);

    if (guard->pool) {
        const csilk_db_param_t params[] = {
            db_param_text(guard->instance_id),
            csilk_db_params_end(),
        };
        (void)csilk_db_exec_param_typed(
            guard->pool, "DELETE FROM runtime_instances WHERE instance_id = ?", params);
    }

    if (guard->cond_init) {
        pthread_cond_destroy(&guard->cond);
        guard->cond_init = false;
    }
    pthread_mutex_destroy(&guard->mutex);
    free(guard);
}
