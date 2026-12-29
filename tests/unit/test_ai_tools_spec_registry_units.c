/**
 * @file test_ai_tools_spec_registry_units.c
 * @brief Direct unit tests for declarative tool specs, schema building and spec registration.
 */
#include "services/ai/tools/registry.h"
#include "services/ai/tools/tool_spec.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void
test_build_schema(void)
{
    csilk_json_t* s = ai_tool_spec_build_schema(NULL);
    assert(s && csilk_json_is_object(s));
    assert(strcmp(csilk_json_get_string(s, "type"), "object") == 0);
    assert(csilk_json_object_size(csilk_json_get(s, "properties")) == 0);
    assert(csilk_json_array_size(csilk_json_get(s, "required")) == 0);
    csilk_json_free(s);

    ai_tool_spec_t spec = {0};
    spec.name = "spec_tool";
    spec.param_count = 4;
    spec.params[0] = (ai_tool_param_spec_t)AI_TOOL_PARAM_REQ("path", "string", "File path");
    spec.params[1] = (ai_tool_param_spec_t)AI_TOOL_PARAM_ENUM("mode", "Mode", false, "a", "b");
    spec.params[2] = (ai_tool_param_spec_t){.name = "count", .required = false};
    spec.params[3] = (ai_tool_param_spec_t){.name = "", .type = "string"};

    s = ai_tool_spec_build_schema(&spec);
    assert(s && csilk_json_is_object(s));
    const csilk_json_t* props = csilk_json_get(s, "properties");
    assert(csilk_json_object_size(props) == 3);
    const csilk_json_t* path = csilk_json_get(props, "path");
    assert(strcmp(csilk_json_get_string(path, "type"), "string") == 0);
    assert(strcmp(csilk_json_get_string(path, "description"), "File path") == 0);
    const csilk_json_t* mode = csilk_json_get(props, "mode");
    assert(strcmp(csilk_json_get_string(mode, "type"), "string") == 0);
    const csilk_json_t* en = csilk_json_get(mode, "enum");
    assert(en && csilk_json_array_size(en) == 2);
    assert(strcmp(csilk_json_string_value(csilk_json_array_get(en, 0)), "a") == 0);
    assert(strcmp(csilk_json_string_value(csilk_json_array_get(en, 1)), "b") == 0);
    const csilk_json_t* count = csilk_json_get(props, "count");
    assert(strcmp(csilk_json_get_string(count, "type"), "string") == 0);
    assert(csilk_json_get(count, "description") == NULL);
    const csilk_json_t* req = csilk_json_get(s, "required");
    assert(req && csilk_json_array_size(req) == 1);
    assert(strcmp(csilk_json_string_value(csilk_json_array_get(req, 0)), "path") == 0);
    csilk_json_free(s);

    spec.raw_schema_json = "{\"type\":\"object\",\"properties\":{\"raw\":{\"type\":\"boolean\"}}}";
    s = ai_tool_spec_build_schema(&spec);
    const csilk_json_t* raw_props = csilk_json_get(s, "properties");
    assert(csilk_json_object_size(raw_props) == 1);
    assert(csilk_json_get(raw_props, "raw") != NULL);
    csilk_json_free(s);

    spec.raw_schema_json = "{\"broken\":";
    s = ai_tool_spec_build_schema(&spec);
    assert(csilk_json_object_size(csilk_json_get(s, "properties")) == 3);
    csilk_json_free(s);

    spec.raw_schema_json = "[1,2]";
    s = ai_tool_spec_build_schema(&spec);
    assert(csilk_json_is_array(s) && csilk_json_array_size(s) == 2);
    csilk_json_free(s);

    spec.param_count = 1;
    spec.params[0] = (ai_tool_param_spec_t){.name = "only", .type = "boolean", .description = "flag"};
    spec.raw_schema_json = NULL;
    s = ai_tool_spec_build_schema(&spec);
    assert(csilk_json_object_size(csilk_json_get(s, "properties")) == 1);
    assert(strcmp(csilk_json_get_string(csilk_json_get(csilk_json_get(s, "properties"), "only"), "type"),
                  "boolean") == 0);
    csilk_json_free(s);
    printf("[PASS] declarative tool schema build, raw schema override and param filtering\n");
}

static void
test_spec_registration(void)
{
    assert(ai_tool_register_spec(NULL) == -1);
    ai_tool_spec_t invalid = {0};
    assert(ai_tool_register_spec(&invalid) == -1);
    invalid.name = "";
    assert(ai_tool_register_spec(&invalid) == -1);
    assert(ai_tool_register_specs(NULL, 1) == -1);
    assert(ai_tool_register_specs(&invalid, 0) == 0);

    ai_tool_registry_init();
    ai_tool_spec_t spec = {0};
    spec.name = "unit_test_spec_register_tool";
    spec.description = "Spec registration test tool";
    spec.action_type = "unit_action";
    spec.permission = AI_PERM_WRITE;
    spec.risk = AI_RISK_MEDIUM;
    spec.is_mutation = true;
    spec.ratio_only_allowed = true;
    spec.requires_id = true;
    spec.internal_only = true;
    spec.param_count = 1;
    spec.params[0] = (ai_tool_param_spec_t)AI_TOOL_PARAM_REQ("input", "string", "Input text");

    assert(ai_tool_register_spec(&spec) == 0);
    const ai_tool_t* t = ai_tool_find(spec.name);
    assert(t != NULL);
    assert(strcmp(t->name, spec.name) == 0);
    assert(strcmp(t->description, spec.description) == 0);
    assert(strcmp(t->action_type, "unit_action") == 0);
    assert(t->permission == AI_PERM_WRITE);
    assert(t->risk == AI_RISK_MEDIUM);
    assert(t->is_mutation);
    assert(t->ratio_only_allowed);
    assert(t->requires_id);
    assert(t->internal_only);
    csilk_json_t* schema = ai_tool_spec_build_schema(&spec);
    assert(schema != NULL);
    assert(strcmp(csilk_json_get_string(csilk_json_get(csilk_json_get(schema, "properties"), "input"),
                                        "type"),
                  "string") == 0);
    csilk_json_free(schema);
    assert(t->parameters_schema != NULL);

    /* Registry entries are shallow copies and unregister does not free the
       schema built by ai_tool_register_spec, so release it explicitly here. */
    csilk_json_t* registered_schema = t->parameters_schema;
    assert(ai_tool_unregister(spec.name) == 0);
    csilk_json_free(registered_schema);
    assert(ai_tool_find(spec.name) == NULL);
    assert(ai_tool_unregister(spec.name) == -1);

    spec.param_count = 0;
    spec.name = "unit_test_spec_register_tool2";
    assert(ai_tool_register_specs(&spec, 1) == 0);
    t = ai_tool_find(spec.name);
    assert(t != NULL && t->parameters_schema != NULL);
    registered_schema = t->parameters_schema;
    assert(ai_tool_unregister(spec.name) == 0);
    csilk_json_free(registered_schema);
    printf("[PASS] tool spec registration, field copy and unregister cleanup\n");
}

int
main(void)
{
    test_build_schema();
    test_spec_registration();
    printf("ALL ai-tools-spec-registry tests PASSED\n");
    return 0;
}
