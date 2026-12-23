#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CODING_MEMORY_MAX_ENTRIES 200
#define CODING_MEMORY_DEFAULT_MAX_BYTES 4096

typedef struct {
    char    id[32];
    char    scope[16];          /* "workspace" | "global" */
    char    workspace_root[PATH_MAX];
    char    category[32];
    char    content[1024];
    bool    pinned;
    int64_t created_at;
    int64_t updated_at;
} coding_memory_entry_t;

/**
 * @brief List memories relevant to ws_root (matching workspace or verified main repo,
 *        plus global entries when include_global is true).
 *        Ordered deterministically: pinned first, then workspace newest, then global newest.
 */
int coding_memories_list(const char*            ws_root,
                         bool                   include_global,
                         coding_memory_entry_t* out_items,
                         size_t                 max_items,
                         size_t*                out_count);

/**
 * @brief Save (or deduplicate & update) a memory entry in <pico_home>/memories/memories.json.
 *        Never writes inside workspace .pico-agent/.
 */
int coding_memories_save(const char* ws_root,
                         const char* scope,
                         const char* category,
                         const char* content,
                         bool        pinned,
                         char*       out_id,
                         size_t      id_cap,
                         char*       err_buf,
                         size_t      err_cap);

/**
 * @brief Delete a memory entry by ID.
 */
int coding_memories_delete(const char* id, char* err_buf, size_t err_cap);

/**
 * @brief Clear workspace memories (and global memories if include_global is true).
 */
int coding_memories_clear(const char* ws_root,
                          bool        include_global,
                          size_t*     out_removed,
                          char*       err_buf,
                          size_t      err_cap);

/**
 * @brief Build the deterministic [LOCAL MEMORIES] prompt block capped at max_bytes.
 *        Caller owns returned string and frees with free(). Returns NULL if empty.
 */
char* coding_memories_build_prompt(const char* ws_root, int max_bytes);

#ifdef __cplusplus
}
#endif
