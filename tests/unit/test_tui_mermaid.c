#include "cli/tui/coding_tui_priv.h"
#include "cli/tui/coding_tui_mermaid_priv.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t
strip_ansi_copy(const char* src, char* dst, size_t cap)
{
    size_t i = 0, o = 0;
    while (src && src[i] && o + 1 < cap) {
        if (src[i] == '\x1b' && src[i + 1] == '[') {
            i += 2;
            while (src[i] && ((unsigned char)src[i] < 0x40 || (unsigned char)src[i] > 0x7e)) {
                i++;
            }
            if (src[i]) i++;
            continue;
        }
        dst[o++] = src[i++];
    }
    if (cap > 0) dst[o] = '\0';
    return o;
}

static bool
result_contains(const tui_mermaid_result_t* r, const char* needle)
{
    char buf[4096];
    for (size_t i = 0; i < r->count; i++) {
        strip_ansi_copy(r->lines[i], buf, sizeof(buf));
        if (strstr(buf, needle) != NULL) return true;
    }
    return false;
}

static void
assert_result_width(const tui_mermaid_result_t* r, int max_cols)
{
    char buf[4096];
    for (size_t i = 0; i < r->count; i++) {
        strip_ansi_copy(r->lines[i], buf, sizeof(buf));
        int w = utf8_display_width(buf, strlen(buf));
        assert(w <= max_cols);
    }
}

static void
test_flow_basic(void)
{
    const char* src =
        "flowchart TD\n"
        "  A[Start] --> B{Ready?}\n"
        "  B -->|yes| C((Done))\n"
        "  B -- no --> D[Retry]\n";
    const tui_theme_t* th = tui_theme_get(NULL);
    tui_mermaid_result_t r = {0};
    assert(tui_mermaid_render(src, strlen(src), 80, th, true, &r));
    assert(r.count >= 6);
    assert(strcmp(r.type, "flowchart") == 0);
    assert(result_contains(&r, "Start"));
    assert(result_contains(&r, "Ready?"));
    assert(result_contains(&r, "yes"));
    assert(result_contains(&r, "Done"));
    assert(result_contains(&r, "no"));
    assert(result_contains(&r, "Retry"));
    assert_result_width(&r, 80);
    tui_mermaid_result_free(&r);
    r = (tui_mermaid_result_t){0};
    assert(tui_mermaid_render(src, strlen(src), 80, th, true, &r));
    tui_mermaid_result_free(&r);
}

static void
test_flow_lr_and_syntax(void)
{
    const char* src =
        "---\n"
        "title: demo\n"
        "---\n"
        "graph LR\n"
        "  %% comment\n"
        "  A([Round]) -.-> B[[Sub]]\n"
        "  B ==> C[(DB)]\n"
        "  subgraph G1[Group]\n"
        "    D{{Hex}} --> E>Flag]\n"
        "  end\n"
        "  C --> D\n"
        "  classDef x fill:#fff\n"
        "  style A fill:#000\n";
    const tui_theme_t* th = tui_theme_get(NULL);
    tui_mermaid_result_t r = {0};
    assert(tui_mermaid_render(src, strlen(src), 72, th, true, &r));
    assert(strcmp(r.type, "graph") == 0);
    assert(result_contains(&r, "Round"));
    assert(result_contains(&r, "Sub"));
    assert(result_contains(&r, "DB"));
    assert(result_contains(&r, "Hex"));
    assert(result_contains(&r, "Flag"));
    assert(result_contains(&r, "Group"));
    assert_result_width(&r, 72);
    tui_mermaid_result_free(&r);
}

static void
test_flow_narrow_and_cycles(void)
{
    const char* cyc =
        "flowchart TD\n"
        "  A[Alpha] --> B[Beta]\n"
        "  B --> A\n";
    const tui_theme_t* th = tui_theme_get(NULL);
    tui_mermaid_result_t r = {0};
    assert(tui_mermaid_render(cyc, strlen(cyc), 30, th, true, &r));
    assert(result_contains(&r, "Alpha"));
    assert(result_contains(&r, "Beta"));
    assert_result_width(&r, 30);
    tui_mermaid_result_free(&r);

    const char* standalone = "flowchart TD\n  A[Only node]\n";
    r = (tui_mermaid_result_t){0};
    assert(tui_mermaid_render(standalone, strlen(standalone), 40, th, true, &r));
    assert(result_contains(&r, "Only node"));
    tui_mermaid_result_free(&r);
}

static void
test_other_diagram_types(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    struct {
        const char* name;
        const char* src;
        const char* type;
        const char* needed[5];
        int         cols;
    } cases[] = {
        {"sequence", "sequenceDiagram\n participant A as Alice\n participant B as Bob\n A->>B: Hello\n B-->>A: Reply\n", "sequence", {"Alice", "Bob", "Hello", "Reply", NULL}, 72},
        {"state", "stateDiagram-v2\n [*] --> Idle\n Idle --> Running : start\n Running --> [*]\n", "state", {"Idle", "Running", "start", NULL, NULL}, 72},
        {"class", "classDiagram\n class Animal {\n +String name\n +eat()\n }\n Animal <|-- Dog\n Dog : +bark()\n", "class", {"Animal", "String name", "eat()", "Dog", "bark()"}, 72},
        {"er", "erDiagram\n CUSTOMER ||--o{ ORDER : places\n ORDER {\n int id\n }\n", "er", {"CUSTOMER", "ORDER", "places", "id", NULL}, 72},
        {"pie", "pie title Pets\n \"Dogs\" : 45\n \"Cats\" : 30\n \"Birds\" : 25\n", "pie", {"Pets", "Dogs", "Cats", "Birds", "45"}, 72},
        {"gantt", "gantt\n title Plan\n dateFormat YYYY-MM-DD\n section Build\n Task A :a1, 2024-01-01, 5d\n Task B :after a1, 3d\n", "gantt", {"Plan", "Build", "Task A", "Task B", NULL}, 72},
        {"journey", "journey\n title My Day\n section Work\n Code: 5: Me\n Review: 3: Team\n", "journey", {"My Day", "Work", "Code", "Review", "Team"}, 72},
        {"timeline", "timeline\n title History\n section 1945\n   WWII ends : peace : treaty\n", "timeline", {"History", "1945", "WWII ends", "peace", NULL}, 72},
        {"mindmap", "mindmap\n  root((Root))\n    A[Alpha]\n      A1(Leaf)\n    B(Beta)\n", "mindmap", {"Root", "Alpha", "Leaf", "Beta", NULL}, 72},
        {"gitgraph", "gitGraph\n commit id: \"c1\"\n branch develop\n checkout develop\n commit id: \"c2\" tag: \"v1\"\n checkout main\n merge develop\n", "gitGraph", {"main", "develop", "c1", "v1", NULL}, 72},
        {"quadrant", "quadrantChart\n title Campaigns\n x-axis Low Reach --> High Reach\n y-axis Low Engagement --> High Engagement\n quadrant-1 Expand\n Campaign A: [0.3, 0.6]\n Campaign B: [0.8, 0.2]\n", "quadrant", {"Campaigns", "Campaign A", "Campaign B", "Expand", "High Reach"}, 72},
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        tui_mermaid_result_t r = {0};
        bool ok = tui_mermaid_render(cases[c].src, strlen(cases[c].src), cases[c].cols, th, true, &r);
        if (!ok) {
            fprintf(stderr, "case %s failed to render\n", cases[c].name);
            assert(ok);
        }
        if (strcmp(r.type, cases[c].type) != 0) {
            fprintf(stderr, "case %s wrong type %s\n", cases[c].name, r.type);
            assert(strcmp(r.type, cases[c].type) == 0);
        }
        for (size_t n = 0; n < 5 && cases[c].needed[n]; n++) {
            if (!result_contains(&r, cases[c].needed[n])) {
                fprintf(stderr, "case %s missing %s\n", cases[c].name, cases[c].needed[n]);
                assert(result_contains(&r, cases[c].needed[n]));
            }
        }
        assert_result_width(&r, cases[c].cols);
        tui_mermaid_result_free(&r);
    }
}

static bool
vlines_contains(const vlines_t* vl, const char* needle)
{
    char buf[4096];
    for (size_t i = 0; i < vl->count; i++) {
        strip_ansi_copy(vl->items[i].text ? vl->items[i].text : "", buf, sizeof(buf));
        if (strstr(buf, needle) != NULL) {
            return true;
        }
    }
    return false;
}

static void
test_code_block_enhancements(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* py =
        "Intro\n"
        "```py\n"
        "print(1)\n"
        "# hi\n"
        "```\n";
    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, py, 60, false, th);
    assert(vlines_contains(&vl, "python"));
    assert(vlines_contains(&vl, "2 lines"));
    assert(vlines_contains(&vl, "│  1 │ "));
    assert(vlines_contains(&vl, "print(1)"));
    assert(vlines_contains(&vl, "# hi"));
    assert(!vlines_contains(&vl, "╭─ py "));
    assert(vlines_contains(&vl, "╰─"));
    vl_free(&vl);

    const char* streaming = "```typescript\nconst x = 1;";
    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, streaming, 60, false, th);
    assert(vlines_contains(&vl, "typescript"));
    assert(vlines_contains(&vl, "streaming"));
    assert(vlines_contains(&vl, "const x = 1;"));
    assert(!vlines_contains(&vl, "╰─"));
    vl_free(&vl);

    const char* diff =
        "```diff\n"
        "@@ -1 +1 @@\n"
        "-old\n"
        "+new\n"
        "```\n";
    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, diff, 60, false, th);
    assert(vlines_contains(&vl, "diff"));
    assert(vlines_contains(&vl, "@@ -1 +1 @@"));
    assert(vlines_contains(&vl, "-old"));
    assert(vlines_contains(&vl, "+new"));
    vl_free(&vl);

    const char* json = "```json\n{\"key\": \"value\"}\n```\n";
    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, json, 60, false, th);
    assert(vlines_contains(&vl, "json"));
    assert(vlines_contains(&vl, "key"));
    assert(vlines_contains(&vl, "value"));
    vl_free(&vl);

    const char* narrow = "```cpp\nint main() { return 0; }\n```\n";
    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, narrow, 30, false, th);
    for (size_t i = 0; i < vl.count; i++) {
        char buf[4096];
        strip_ansi_copy(vl.items[i].text ? vl.items[i].text : "", buf, sizeof(buf));
        assert(utf8_display_width(buf, strlen(buf)) <= 30);
    }
    vl_free(&vl);
}

static void
test_markdown_integration(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    const char* text =
        "Before\n"
        "```mermaid\n"
        "flowchart TD\n"
        "  A[Start] --> B[Finish]\n"
        "```\n"
        "After\n";
    vlines_t vl = {0};
    tui_render_assistant_markdown(&vl, text, 60, false, th);
    assert(vlines_contains(&vl, "Before"));
    assert(vlines_contains(&vl, "╭─ mermaid · flowchart"));
    assert(vlines_contains(&vl, "Start"));
    assert(vlines_contains(&vl, "Finish"));
    assert(vlines_contains(&vl, "After"));
    assert(!vlines_contains(&vl, "flowchart TD"));
    vl_free(&vl);

    const char* bad =
        "```mermaid\n"
        "not a diagram\n"
        "```\n";
    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, bad, 60, false, th);
    assert(vlines_contains(&vl, "╭─ mermaid"));
    assert(vlines_contains(&vl, "not a diagram"));
    vl_free(&vl);

    const char* stream = "```mermaid\nflowchart TD\n  A[One] --> B[Two]";
    vl = (vlines_t){0};
    tui_render_assistant_markdown(&vl, stream, 50, false, th);
    assert(vl.count > 0);
    assert(vlines_contains(&vl, "flowchart TD"));
    assert(vlines_contains(&vl, "A[One]"));
    assert(!vlines_contains(&vl, "╭─ mermaid · flowchart"));
    for (size_t i = 0; i < vl.count; i++) {
        char buf[4096];
        strip_ansi_copy(vl.items[i].text ? vl.items[i].text : "", buf, sizeof(buf));
        assert(utf8_display_width(buf, strlen(buf)) <= 50);
    }
    vl_free(&vl);
}

static void
test_invalid_and_limits(void)
{
    const tui_theme_t* th = tui_theme_get(NULL);
    tui_mermaid_result_t r = {0};
    assert(!tui_mermaid_render("", 0, 80, th, true, &r));
    const char* unknown = "notADiagram\n A --> B\n";
    assert(!tui_mermaid_render(unknown, strlen(unknown), 80, th, true, &r));
    const char prefix[] = "flowchart TD\n";
    char* big = (char*)calloc(1, TM_MAX_SRC_BYTES + sizeof(prefix) + 16);
    assert(big != NULL);
    strcpy(big, prefix);
    memset(big + strlen(big), 'x', TM_MAX_SRC_BYTES);
    assert(!tui_mermaid_render(big, TM_MAX_SRC_BYTES + 1, 80, th, true, &r));
    free(big);
    char overflow[4096];
    strcpy(overflow, "flowchart TD\n");
    for (int i = 0; i < (int)TM_MAX_NODES + 4; i++) {
        strcat(overflow, "  N");
        char tmp[32];
        snprintf(tmp, sizeof(tmp), "%d[X] --> N%d[Y]\n", i, i + 1);
        assert(strlen(overflow) + strlen(tmp) < sizeof(overflow));
        strcat(overflow, tmp);
    }
    assert(!tui_mermaid_render(overflow, strlen(overflow), 80, th, true, &r));
}

int
main(void)
{
    test_flow_basic();
    test_flow_lr_and_syntax();
    test_flow_narrow_and_cycles();
    test_invalid_and_limits();
    test_code_block_enhancements();
    test_markdown_integration();
    test_other_diagram_types();
    printf("ALL test_tui_mermaid assertions PASSED\n");
    return 0;
}
