#include "cli/exec/coding_cli.h"
#include "services/ai/coding/context/coding_memories.h"
#include "csilk/core/json/json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
print_memories_usage(void)
{
    printf("Usage: pico-agent memories <subcommand> [options]\n"
           "Subcommands:\n"
           "  list [-C <dir>] [--workspace-only] [--json]\n"
           "  add [-C <dir>] [--global] [--category <cat>] [--pin] <text>\n"
           "  forget <id>\n"
           "  clear [-C <dir>] [--all]\n");
}

int
pico_cli_run_memories(int argc, char** argv)
{
    const char* sub = (argc >= 1) ? argv[0] : "list";
    if (strcmp(sub, "-h") == 0 || strcmp(sub, "--help") == 0 || strcmp(sub, "help") == 0) {
        print_memories_usage();
        return 0;
    }

    const char* cwd = ".";
    const char* category = "general";
    const char* arg = NULL;
    bool        json_out = false;
    bool        is_global = false;
    bool        ws_only = false;
    bool        pinned = false;
    bool        clear_all = false;

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if (strcmp(a, "--category") == 0 && i + 1 < argc) {
            category = argv[++i];
        } else if (strcmp(a, "--json") == 0) {
            json_out = true;
        } else if (strcmp(a, "--global") == 0) {
            is_global = true;
        } else if (strcmp(a, "--workspace-only") == 0) {
            ws_only = true;
        } else if (strcmp(a, "--pin") == 0) {
            pinned = true;
        } else if (strcmp(a, "--all") == 0) {
            clear_all = true;
        } else if (a[0] != '-' && !arg) {
            arg = a;
        } else {
            fprintf(stderr, "Unknown option: %s\n", a);
            print_memories_usage();
            return 1;
        }
    }

    char err[256] = {0};
    if (strcmp(sub, "list") == 0 || strcmp(sub, "ls") == 0) {
        coding_memory_entry_t items[CODING_MEMORY_MAX_ENTRIES];
        size_t                cnt = 0;
        coding_memories_list(cwd, !ws_only, items, CODING_MEMORY_MAX_ENTRIES, &cnt);
        if (json_out) {
            csilk_json_t* root = csilk_json_object();
            csilk_json_t* arr = csilk_json_array();
            for (size_t i = 0; i < cnt; i++) {
                csilk_json_t* o = csilk_json_object();
                csilk_json_add_string(o, "id", items[i].id);
                csilk_json_add_string(o, "scope", items[i].scope);
                csilk_json_add_string(o, "workspace_root", items[i].workspace_root);
                csilk_json_add_string(o, "category", items[i].category);
                csilk_json_add_string(o, "content", items[i].content);
                csilk_json_add_bool(o, "pinned", items[i].pinned);
                csilk_json_add_number(o, "updated_at", (double)items[i].updated_at);
                csilk_json_add_item(arr, o);
            }
            csilk_json_add_array(root, "memories", arr);
            char* s = csilk_json_serialize(root, NULL);
            csilk_json_free(root);
            if (s) {
                puts(s);
                free(s);
            }
            return 0;
        }
        if (cnt == 0) {
            printf("No local memories saved.\n");
            return 0;
        }
        for (size_t i = 0; i < cnt; i++) {
            printf("%s%s  [%-9s/%-10s]  %s\n",
                   items[i].id,
                   items[i].pinned ? "*" : " ",
                   items[i].scope,
                   items[i].category,
                   items[i].content);
        }
        return 0;
    }

    if (strcmp(sub, "add") == 0 || strcmp(sub, "save") == 0) {
        if (!arg || !arg[0]) {
            fprintf(stderr, "memories add requires <text>\n");
            return 1;
        }
        char id[32] = {0};
        if (coding_memories_save(cwd, is_global ? "global" : "workspace", category, arg, pinned, id, sizeof(id), err, sizeof(err)) != 0) {
            fprintf(stderr, "memories add failed: %s\n", err);
            return 1;
        }
        printf("Saved memory %s\n", id);
        return 0;
    }

    if (strcmp(sub, "forget") == 0 || strcmp(sub, "rm") == 0 || strcmp(sub, "delete") == 0) {
        if (!arg || !arg[0]) {
            fprintf(stderr, "memories forget requires <id>\n");
            return 1;
        }
        if (coding_memories_delete(arg, err, sizeof(err)) != 0) {
            fprintf(stderr, "memories forget failed: %s\n", err);
            return 1;
        }
        printf("Deleted memory %s\n", arg);
        return 0;
    }

    if (strcmp(sub, "clear") == 0) {
        size_t removed = 0;
        if (coding_memories_clear(cwd, clear_all, &removed, err, sizeof(err)) != 0) {
            fprintf(stderr, "memories clear failed: %s\n", err);
            return 1;
        }
        printf("Cleared %zu memory entry(ies).\n", removed);
        return 0;
    }

    fprintf(stderr, "Unknown memories subcommand: %s\n", sub);
    print_memories_usage();
    return 1;
}
