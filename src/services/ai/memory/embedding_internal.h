#pragma once

#include <stddef.h>
#include <stdbool.h>

void ai_embedding_format_http_error(long        http_code,
                                    const char* resp_body,
                                    char*       err_buf,
                                    size_t      err_sz);

/* 线程局部「传输中止」开关：在 embedding / vector-store worker 线程内，
 * 调用 ai_embedding_abort_set(true) 后，进行中的 curl 传输会在下一次
 * XFERINFO 回调点返回非零从而被 curl 立即中断。供停机路径使用。
 */
void ai_embedding_abort_set(bool abort_requested);
bool ai_embedding_abort_get(void);

