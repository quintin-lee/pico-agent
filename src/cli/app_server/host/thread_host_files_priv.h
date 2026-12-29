#pragma once

#include "cli/app_server/host/thread_host_priv.h"
#include "cli/app_server/host/thread_host_repo_priv.h"

#include <stdbool.h>
#include <stddef.h>

/* Pure, host-free file browsing core (thread_host_files.c). The RPC layer in
 * thread_host_files_rpc.c resolves the workspace target and maps results to
 * JSON-RPC responses; everything below is unit-testable without a host. */

#define TH_FILES_MAX_DEPTH         32
#define TH_FILES_MAX_ENTRIES       2000
#define TH_FILES_MAX_READ_BYTES    (1u << 20) /* 1 MiB text cap (default+hard) */
#define TH_FILES_MAX_IMAGE_BYTES   (4u << 20) /* 4 MiB decoded image cap */

/* Resolve `root` + root-relative `rel` into `out` (capacity `cap`). Enforces
 * depth limits and real-path containment inside `root`; rejects symlinks that
 * escape the root. Returns false with a message in `err`. */
bool th_files_resolve_rooted(const char* root,
                             const char* rel,
                             char*       out,
                             size_t      cap,
                             char*       err,
                             size_t      err_cap);

/* One directory level. `explicit_name` bypasses the noise-list filter when
 * the caller asked for exactly this directory. Sets *truncated when the level
 * exceeds TH_FILES_MAX_ENTRIES. Returns a JSON array (caller frees) or NULL
 * with a message in `err`. */
csilk_json_t* th_files_list_dir(const char* abs_dir,
                                const char* explicit_name,
                                bool*       truncated,
                                char*       err,
                                size_t      err_cap);

/* Read classification for `path` within `max_bytes`. */
typedef struct {
    char* content;       /* utf8 text (NUL-terminated) or base64 payload; owned */
    char  mime[32];      /* image mime when encoding == base64 */
    char  encoding[24];  /* utf8 | base64 | binary-unsupported */
    bool  truncated;
    long  size;          /* full file size on disk */
} th_files_read_t;

bool th_files_is_noise_name(const char* name);
bool th_files_sniff_binary(const unsigned char* buf, size_t len);
const char* th_files_image_mime(const char* ext);
bool th_files_read(const char* path,
                   size_t      max_bytes,
                   th_files_read_t* out,
                   char*       err,
                   size_t      err_cap);
void th_files_read_free(th_files_read_t* r);

/* RPC handlers (thread_host_files_rpc.c), dispatched via th_dispatch_ext_request. */
void th_handle_file_list(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);
void th_handle_file_read(thread_host_t* h, const csilk_json_t* id_node, const csilk_json_t* params);