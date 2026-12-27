#pragma once

/* Builtin plugin catalog backed by thread_host_plugins_builtin.c. The table
 * is terminated by an all-NULL entry; skill CONTENT is materialized to disk
 * by sync_plugin_skills, the table only carries metadata + the SKILL.md body. */

typedef struct {
    const char* id;
    const char* name;
    const char* version;
    const char* category;
    const char* description;
    const char* author;
    const char* skill_name;
    const char* skill_md;
} th_builtin_plugin_t;

extern const th_builtin_plugin_t k_builtin_plugins[];
