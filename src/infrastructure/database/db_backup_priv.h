#pragma once

#include <stddef.h>
#include <time.h>

typedef struct {
    char   name[256];
    time_t mtime;
    size_t size;
} db_backup_priv_entry_t;

int db_backup_priv_ensure_dir_exists(const char* path);
int db_backup_priv_compare_desc(const void* a, const void* b);
