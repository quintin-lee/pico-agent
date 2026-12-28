/**
 * @file test_ai_tools_schema_validation_units.c
 * @brief Direct unit tests for JSON schema builders and tool argument validation/normalization.
 */
#include "services/ai/tools/schema.h"
#include "services/ai/tools/validation.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void
test_schema_builders(void)
{
    csilk_json_t* s = ai_schema_create_object();
    assert(s != NULL && csilk_json_is_object(s));
    assert(strcmp(csilk_json_get_string(s, "type"), "object") == 0);
    const csilk_json_t* props = csilk_json_get(s, "properties");
    const csilk_json_t* req = csilk_json_get(s, "required");
    assert(props && csilk_json_is_object(props) && csilk_json_object_size(props) == 0);
    assert(req && csilk_json_is_array(req) && csilk_json_array_size(req) == 0);

    ai_schema_add_prop(s, "path", "string", "File path");
    ai_schema_add_prop(s, "count", "integer", NULL);
    const char* values[] = {"a", "b"};
    ai_schema_add_prop_enum(s, "mode", "Execution mode", values, 2);
    assert(csilk_json_object_size(props) == 3);

    const csilk_json_t* path_prop = csilk_json_get(props, "path");
    assert(strcmp(csilk_json_get_string(path_prop, "type"), "string") == 0);
    assert(strcmp(csilk_json_get_string(path_prop, "description"), "File path") == 0);
    const csilk_json_t* count_prop = csilk_json_get(props, "count");
    assert(strcmp(csilk_json_get_string(count_prop, "type"), "integer") == 0);
    const csilk_json_t* mode_prop = csilk_json_get(props, "mode");
    assert(strcmp(csilk_json_get_string(mode_prop, "type"), "string") == 0);
    assert(strcmp(csilk_json_get_string(mode_prop, "description"), "Execution mode") == 0);
    const csilk_json_t* en = csilk_json_get(mode_prop, "enum");
    assert(en && csilk_json_array_size(en) == 2);
    assert(strcmp(csilk_json_string_value(csilk_json_array_get(en, 0)), "a") == 0);
    assert(strcmp(csilk_json_string_value(csilk_json_array_get(en, 1)), "b") == 0);

    ai_schema_add_required(s, "path");
    ai_schema_add_required(s, "mode");
    assert(csilk_json_array_size(req) == 2);
    assert(strcmp(csilk_json_string_value(csilk_json_array_get(req, 0)), "path") == 0);
    assert(strcmp(csilk_json_string_value(csilk_json_array_get(req, 1)), "mode") == 0);

    ai_schema_add_prop(NULL, "x", "string", "x");
    ai_schema_add_prop(s, NULL, "string", "x");
    ai_schema_add_prop(s, "x", NULL, "x");
    ai_schema_add_prop_enum(s, "x", "x", NULL, 0);
    ai_schema_add_required(NULL, "x");
    ai_schema_add_required(s, NULL);
    assert(csilk_json_object_size(props) == 3);
    assert(csilk_json_array_size(req) == 2);
    csilk_json_free(s);
    printf("[PASS] schema object/property/enum/required builders\n");
}

static void
test_validation_errors(void)
{
    csilk_json_t* s = ai_schema_create_object();
    ai_schema_add_prop(s, "path", "string", "File path");
    ai_schema_add_prop(s, "count", "integer", NULL);
    const char* values[] = {"a", "b"};
    ai_schema_add_prop_enum(s, "mode", "Mode", values, 2);
    ai_schema_add_required(s, "path");
    ai_schema_add_required(s, "mode");

    char err[256];
    char code[64];
    char field[64];
    csilk_json_t* args = csilk_json_parse("{\"path\":\"/tmp/a\",\"count\":3,\"mode\":\"a\"}");
    strcpy(err, "dirty");
    strcpy(code, "dirty");
    strcpy(field, "dirty");
    assert(ai_tool_validate_args_ex(s, args, err, sizeof(err), code, sizeof(code), field, sizeof(field)) == 0);
    assert(err[0] == '\0' && code[0] == '\0' && field[0] == '\0');

    csilk_json_t* extra = csilk_json_parse("{\"path\":\"/p\",\"mode\":\"b\",\"extra\":1}");
    assert(ai_tool_validate_args(s, extra, err, sizeof(err)) == 0);
    csilk_json_free(extra);

    csilk_json_free(args);
    args = csilk_json_parse("{\"path\":\"/p\"}");
    assert(ai_tool_validate_args_ex(s, args, err, sizeof(err), code, sizeof(code), field, sizeof(field)) == -1);
    assert(strcmp(code, "missing_field") == 0);
    assert(strcmp(field, "mode") == 0);
    assert(strstr(err, "Missing required field: 'mode' (expected string)") != NULL);
    csilk_json_free(args);

    args = csilk_json_parse("{\"path\":\"\",\"mode\":\"a\"}");
    assert(ai_tool_validate_args_ex(s, args, err, sizeof(err), code, sizeof(code), field, sizeof(field)) == -1);
    assert(strcmp(code, "missing_field") == 0);
    assert(strcmp(field, "path") == 0);
    assert(strstr(err, "cannot be empty") != NULL);
    csilk_json_free(args);

    args = csilk_json_parse("{\"path\":null,\"mode\":\"a\"}");
    assert(ai_tool_validate_args(s, args, err, sizeof(err)) == -1);
    assert(strstr(err, "Missing required field: 'path'") != NULL);
    csilk_json_free(args);

    args = csilk_json_parse("{\"path\":\"/p\",\"mode\":\"z\"}");
    assert(ai_tool_validate_args_ex(s, args, err, sizeof(err), code, sizeof(code), field, sizeof(field)) == -1);
    assert(strcmp(code, "invalid_value") == 0);
    assert(strcmp(field, "mode") == 0);
    assert(strstr(err, "Allowed values: a, b") != NULL);
    csilk_json_free(args);

    args = csilk_json_parse("{\"path\":\"/p\",\"mode\":1}");
    assert(ai_tool_validate_args_ex(s, args, err, sizeof(err), code, sizeof(code), field, sizeof(field)) == -1);
    assert(strcmp(code, "type_mismatch") == 0);
    assert(strcmp(field, "mode") == 0);
    csilk_json_free(args);

    args = csilk_json_parse("{\"path\":\"/p\",\"mode\":\"\"}");
    assert(ai_tool_validate_args_ex(s, args, err, sizeof(err), code, sizeof(code), field, sizeof(field)) == -1);
    assert(strcmp(code, "missing_field") == 0);
    assert(strcmp(field, "mode") == 0);
    assert(strstr(err, "cannot be empty") != NULL);
    csilk_json_free(args);

    assert(ai_tool_validate_args_ex(s, NULL, err, sizeof(err), code, sizeof(code), field, sizeof(field)) == -1);
    assert(strcmp(code, "parse_error") == 0);
    assert(field[0] == '\0');
    assert(strcmp(err, "Invalid arguments: expected JSON object") == 0);
    args = csilk_json_parse("[1,2]");
    assert(ai_tool_validate_args(s, args, err, sizeof(err)) == -1);
    assert(strstr(err, "expected JSON object") != NULL);
    csilk_json_free(args);

    args = csilk_json_parse("{\"anything\":1}");
    assert(ai_tool_validate_args(NULL, args, err, sizeof(err)) == 0);

    csilk_json_add_bool(s, "additionalProperties", false);
    csilk_json_free(args);
    args = csilk_json_parse("{\"path\":\"/p\",\"mode\":\"a\",\"extra\":1}");
    assert(ai_tool_validate_args_ex(s, args, err, sizeof(err), code, sizeof(code), field, sizeof(field)) == -1);
    assert(strcmp(code, "unknown_field") == 0);
    assert(strcmp(field, "extra") == 0);
    assert(strstr(err, "Unexpected field 'extra'") != NULL);
    assert(strstr(err, "Allowed fields:") != NULL);
    csilk_json_free(args);
    csilk_json_free(s);
    printf("[PASS] validation parse/missing/empty/enum/unknown field diagnostics\n");
}

static void
test_normalize_args(void)
{
    csilk_json_t* args = csilk_json_parse("{\"path\":\"/tmp/a\",\"nested\":{\"x\":2}}");
    csilk_json_t* copy = ai_tool_normalize_args(NULL, args);
    assert(copy != NULL && copy != args);
    assert(strcmp(csilk_json_get_string(copy, "path"), "/tmp/a") == 0);
    assert(csilk_json_get_number(csilk_json_get(copy, "nested"), "x") == 2.0);
    csilk_json_free(args);
    assert(strcmp(csilk_json_get_string(copy, "path"), "/tmp/a") == 0);
    assert(csilk_json_get_number(csilk_json_get(copy, "nested"), "x") == 2.0);
    csilk_json_free(copy);

    copy = ai_tool_normalize_args(NULL, NULL);
    assert(copy != NULL && csilk_json_is_object(copy));
    assert(csilk_json_object_size(copy) == 0);
    csilk_json_free(copy);
    printf("[PASS] tool argument normalization deep copy and NULL fallback\n");
}

int
main(void)
{
    test_schema_builders();
    test_validation_errors();
    test_normalize_args();
    printf("ALL ai-tools-schema-validation tests PASSED\n");
    return 0;
}
