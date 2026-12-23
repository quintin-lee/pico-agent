#include "services/ai/workflow/engine.h"
/* pico-agent: no built-in domain workflows; may be dynamically registered by the host platform */
#include <pthread.h>
#include <string.h>

#define MAX_WORKFLOWS 32
static ai_workflow_graph_t g_workflows[MAX_WORKFLOWS];
static size_t              g_workflow_count = 0;

/* Workflow table is read-only registration: read-only after startup, find/get_all need no lock */
static pthread_once_t  s_engine_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t s_engine_mutex = PTHREAD_MUTEX_INITIALIZER;

static void
ensure_init_builtin_workflows(void)
{
    /* pico-agent: no built-in business workflows; may be dynamically registered by the host platform */
    g_workflow_count = 0;
}

void
ai_workflow_engine_init(void)
{
    pthread_once(&s_engine_once, ensure_init_builtin_workflows);
}

int
ai_workflow_register(const ai_workflow_graph_t* graph)
{
    if (!graph || !graph->id) {
        return -1;
    }
    pthread_mutex_lock(&s_engine_mutex);
    for (size_t i = 0; i < g_workflow_count; i++) {
        if (strcmp(g_workflows[i].id, graph->id) == 0) {
            g_workflows[i] = *graph;
            pthread_mutex_unlock(&s_engine_mutex);
            return 0;
        }
    }
    if (g_workflow_count >= MAX_WORKFLOWS) {
        pthread_mutex_unlock(&s_engine_mutex);
        return -1;
    }
    g_workflows[g_workflow_count++] = *graph;
    pthread_mutex_unlock(&s_engine_mutex);
    return 0;
}

const ai_workflow_graph_t*
ai_workflow_find(const char* workflow_id)
{
    if (!workflow_id) {
        return NULL;
    }
    ai_workflow_engine_init();
    for (size_t i = 0; i < g_workflow_count; i++) {
        if (strcmp(g_workflows[i].id, workflow_id) == 0) {
            return &g_workflows[i];
        }
    }
    return NULL;
}

csilk_json_t*
ai_workflow_get_all_definitions_json(void)
{
    ai_workflow_engine_init();
    csilk_json_t* arr = csilk_json_array();
    for (size_t i = 0; i < g_workflow_count; i++) {
        const ai_workflow_graph_t* wf = &g_workflows[i];
        csilk_json_t*              w = csilk_json_object();
        csilk_json_add_string(w, "id", wf->id);
        csilk_json_add_string(w, "title", wf->title);
        csilk_json_add_string(w, "description", wf->description);
        csilk_json_add_string(w, "icon", wf->icon);
        csilk_json_add_number(w, "step_count", (double)wf->node_count);

        csilk_json_t* steps_arr = csilk_json_array();
        for (int j = 0; j < wf->node_count; j++) {
            csilk_json_t* st = csilk_json_object();
            csilk_json_add_string(st, "step_id", wf->nodes[j].node_id);
            csilk_json_add_string(st, "title", wf->nodes[j].title);
            csilk_json_add_string(st, "description", wf->nodes[j].description);
            csilk_json_array_append(steps_arr, st);
        }
        csilk_json_add_array(w, "steps", steps_arr);
        csilk_json_array_append(arr, w);
    }
    return arr;
}
