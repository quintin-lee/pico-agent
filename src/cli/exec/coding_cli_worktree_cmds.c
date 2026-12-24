#include "cli/exec/coding_cli.h"
#include "services/ai/coding/worktree/coding_worktree.h"
#include "csilk/core/json/json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
print_worktree_usage(void)
{
    printf("Usage: pico-agent worktree <subcommand> [options]\n"
           "Subcommands:\n"
           "  list [-C <dir>] [--json]\n"
           "  create [-C <dir>] [name] [--base <ref>] [--json]\n"
           "  diff [-C <dir>] <name|path> [--stat]\n"
           "  apply [-C <dir>] <name|path> [--dry-run]\n"
           "  merge [-C <dir>] <name|path> [--squash] [-m <msg>] [--delete]\n"
           "  remove [-C <dir>] <name|path> [--force] [--delete-branch]\n"
           "  clean [-C <dir>] [--force]\n");
}

static void
add_wt_json(csilk_json_t* o, const coding_worktree_info_t* w)
{
    csilk_json_add_string(o, "name", w->name);
    csilk_json_add_string(o, "branch", w->branch);
    csilk_json_add_string(o, "path", w->path);
    csilk_json_add_string(o, "head_commit", w->head_commit);
    csilk_json_add_string(o, "base_repo", w->base_repo);
    csilk_json_add_bool(o, "is_main", w->is_main);
    csilk_json_add_bool(o, "is_managed", w->is_managed);
    csilk_json_add_bool(o, "is_detached", w->is_detached);
    csilk_json_add_bool(o, "is_dirty", w->is_dirty);
    csilk_json_add_int(o, "dirty_count", w->dirty_count);
    csilk_json_add_int(o, "ahead_count", w->ahead_count);
    csilk_json_add_int(o, "behind_count", w->behind_count);
}

int
pico_cli_run_worktree(int argc, char** argv)
{
    const char* sub = (argc >= 1) ? argv[0] : "list";
    if (strcmp(sub, "-h") == 0 || strcmp(sub, "--help") == 0 || strcmp(sub, "help") == 0) {
        print_worktree_usage();
        return 0;
    }

    const char* cwd = ".";
    const char* target = NULL;
    const char* base_ref = NULL;
    const char* message = NULL;
    bool        json_out = false;
    bool        stat_only = false;
    bool        dry_run = false;
    bool        squash = false;
    bool        del_after = false;
    bool        force = false;
    bool        del_branch = false;

    for (int i = 1; i < argc; i++) {
        const char* a = argv[i];
        if ((strcmp(a, "-C") == 0 || strcmp(a, "--cwd") == 0) && i + 1 < argc) {
            cwd = argv[++i];
        } else if (strcmp(a, "--base") == 0 && i + 1 < argc) {
            base_ref = argv[++i];
        } else if ((strcmp(a, "-m") == 0 || strcmp(a, "--message") == 0) && i + 1 < argc) {
            message = argv[++i];
        } else if (strcmp(a, "--json") == 0) {
            json_out = true;
        } else if (strcmp(a, "--stat") == 0) {
            stat_only = true;
        } else if (strcmp(a, "--dry-run") == 0 || strcmp(a, "--check") == 0) {
            dry_run = true;
        } else if (strcmp(a, "--squash") == 0) {
            squash = true;
        } else if (strcmp(a, "--delete") == 0) {
            del_after = true;
        } else if (strcmp(a, "--delete-branch") == 0) {
            del_branch = true;
        } else if (strcmp(a, "--force") == 0 || strcmp(a, "-f") == 0) {
            force = true;
        } else if (a[0] != '-' && !target) {
            target = a;
        } else {
            fprintf(stderr, "Unknown option: %s\n", a);
            print_worktree_usage();
            return 1;
        }
    }

    char err[512] = {0};
    if (strcmp(sub, "list") == 0 || strcmp(sub, "ls") == 0) {
        coding_worktree_info_t items[64];
        size_t                 cnt = 0;
        if (coding_worktree_list(cwd, items, 64, &cnt, err, sizeof(err)) != 0) {
            fprintf(stderr, "worktree list failed: %s\n", err);
            return 1;
        }
        if (json_out) {
            csilk_json_t* root = csilk_json_object();
            csilk_json_t* arr = csilk_json_array();
            for (size_t i = 0; i < cnt; i++) {
                csilk_json_t* o = csilk_json_object();
                add_wt_json(o, &items[i]);
                csilk_json_add_item(arr, o);
            }
            csilk_json_add_array(root, "worktrees", arr);
            char* s = csilk_json_serialize(root, NULL);
            csilk_json_free(root);
            if (s) {
                puts(s);
                free(s);
            }
            return 0;
        }
        if (cnt == 0) {
            printf("No worktrees found.\n");
            return 0;
        }
        for (size_t i = 0; i < cnt; i++) {
            printf("%-20s  %-22s  [%s%s%s]  %s\n",
                   items[i].name,
                   items[i].branch[0] ? items[i].branch : "(detached)",
                   items[i].is_main ? "main" : (items[i].is_managed ? "managed" : "linked"),
                   items[i].is_dirty ? ", dirty" : ", clean",
                   items[i].ahead_count > 0 ? ", ahead" : "",
                   items[i].path);
        }
        return 0;
    }

    if (strcmp(sub, "create") == 0 || strcmp(sub, "new") == 0) {
        coding_worktree_info_t info;
        if (coding_worktree_create(cwd, target, base_ref, &info, err, sizeof(err)) != 0) {
            fprintf(stderr, "worktree create failed: %s\n", err);
            return 1;
        }
        if (json_out) {
            csilk_json_t* o = csilk_json_object();
            add_wt_json(o, &info);
            char* s = csilk_json_serialize(o, NULL);
            csilk_json_free(o);
            if (s) {
                puts(s);
                free(s);
            }
        } else {
            printf("Created worktree %s (%s)\n  path: %s\n", info.name, info.branch, info.path);
        }
        return 0;
    }

    if (strcmp(sub, "diff") == 0) {
        if (!target) {
            fprintf(stderr, "worktree diff requires <name|path>\n");
            return 1;
        }
        char* diff = NULL;
        char* stat = NULL;
        if (coding_worktree_diff(cwd, target, stat_only ? NULL : &diff, &stat, err, sizeof(err)) != 0) {
            fprintf(stderr, "worktree diff failed: %s\n", err);
            return 1;
        }
        if (stat && stat[0]) {
            printf("%s", stat);
        }
        if (!stat_only && diff && diff[0]) {
            printf("%s", diff);
        }
        free(diff);
        free(stat);
        return 0;
    }

    if (strcmp(sub, "apply") == 0) {
        if (!target) {
            fprintf(stderr, "worktree apply requires <name|path>\n");
            return 1;
        }
        if (coding_worktree_apply(cwd, target, dry_run, err, sizeof(err)) != 0) {
            fprintf(stderr, "worktree apply failed: %s\n", err);
            return 1;
        }
        printf("%s worktree '%s' changes.\n", dry_run ? "Check passed for" : "Applied", target);
        return 0;
    }

    if (strcmp(sub, "merge") == 0) {
        if (!target) {
            fprintf(stderr, "worktree merge requires <name|path>\n");
            return 1;
        }
        if (coding_worktree_merge(cwd, target, squash, message, del_after, err, sizeof(err)) != 0) {
            fprintf(stderr, "worktree merge failed: %s\n", err);
            return 1;
        }
        printf("Merged worktree '%s'%s.\n", target, del_after ? " and removed it" : "");
        return 0;
    }

    if (strcmp(sub, "remove") == 0 || strcmp(sub, "rm") == 0) {
        if (!target) {
            fprintf(stderr, "worktree remove requires <name|path>\n");
            return 1;
        }
        if (coding_worktree_remove(cwd, target, force, del_branch || force, err, sizeof(err)) != 0) {
            fprintf(stderr, "worktree remove failed: %s\n", err);
            return 1;
        }
        printf("Removed worktree '%s'.\n", target);
        return 0;
    }

    if (strcmp(sub, "clean") == 0) {
        size_t removed = 0;
        if (coding_worktree_clean(cwd, force, &removed, err, sizeof(err)) != 0) {
            fprintf(stderr, "worktree clean failed: %s\n", err);
            return 1;
        }
        printf("Cleaned %zu managed worktree(s).\n", removed);
        return 0;
    }

    fprintf(stderr, "Unknown worktree subcommand: %s\n", sub);
    print_worktree_usage();
    return 1;
}
