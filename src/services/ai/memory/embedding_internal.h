#pragma once

#include <stdatomic.h>
#include <stddef.h>
#include <stdbool.h>

void ai_embedding_format_http_error(long        http_code,
                                    const char* resp_body,
                                    char*       err_buf,
                                    size_t      err_sz);

/* Thread-local 'transfer abort' switch: inside an embedding / vector-store worker thread,
 * after calling ai_embedding_abort_set(true), an in-flight curl transfer returns non-zero at the next
 * XFERINFO callback and is immediately aborted by curl. Used by shutdown paths.
 */
void ai_embedding_abort_set(bool abort_requested);
bool ai_embedding_abort_get(void);
void ai_embedding_abort_bind(const atomic_bool* flag);

