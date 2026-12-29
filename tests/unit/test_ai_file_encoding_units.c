/**
 * @file test_ai_file_encoding_units.c
 * @brief Unit tests for GB18030/GBK-safe file decoding and encoding preservation.
 */
#include "csilk/csilk.h"
#include "services/ai/coding/context/coding_file_encoding.h"
#include "services/ai/coding/tools/coding_tools.h"
#include "services/ai/tools/context.h"
#include "services/ai/tools/dispatcher.h"
#include "services/ai/tools/registry.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void
write_bytes(const char* path, const void* data, size_t len)
{
    FILE* fp = fopen(path, "wb");
    assert(fp != NULL);
    assert(fwrite(data, 1, len, fp) == len);
    fclose(fp);
}

static char*
read_bytes(const char* path, size_t* out_len)
{
    FILE* fp = fopen(path, "rb");
    assert(fp != NULL);
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    char* buf = (char*)malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t n = fread(buf, 1, (size_t)sz, fp);
    buf[n] = '\0';
    fclose(fp);
    if (out_len) {
        *out_len = n;
    }
    return buf;
}

static void
test_detect_decode_encode(void)
{
    char  err[256] = {0};
    char* out = NULL;
    size_t out_len = 0;

    /* Plain UTF-8. */
    const char* utf8 = "hello 中文\n";
    coding_file_encoding_t enc = 0;
    assert(coding_file_encoding_decode(
        utf8, strlen(utf8), &enc, &out, &out_len, err, sizeof(err)));
    assert(enc == CODING_FILE_ENCODING_UTF8);
    assert(out_len == strlen(utf8) && strcmp(out, utf8) == 0);
    assert(strcmp(coding_file_encoding_name(enc), "utf-8") == 0);
    free(out);

    /* UTF-8 BOM is stripped on decode and restored on encode. */
    const unsigned char utf8_bom[] = {0xEF, 0xBB, 0xBF, 'h', 'i', '\n'};
    out = NULL;
    assert(coding_file_encoding_decode(
        (const char*)utf8_bom, sizeof(utf8_bom), &enc, &out, &out_len, err, sizeof(err)));
    assert(enc == CODING_FILE_ENCODING_UTF8_BOM);
    assert(out_len == 3 && strcmp(out, "hi\n") == 0);
    char* bytes = NULL;
    size_t bytes_len = 0;
    assert(coding_file_encoding_encode(
        enc, out, out_len, &bytes, &bytes_len, err, sizeof(err)));
    assert(bytes_len == sizeof(utf8_bom) && memcmp(bytes, utf8_bom, sizeof(utf8_bom)) == 0);
    free(bytes);
    free(out);

    /* GBK: 中文\n -> d6 d0 ce c4 0a */
    const unsigned char gbk[] = {0xD6, 0xD0, 0xCE, 0xC4, '\n'};
    out = NULL;
    assert(coding_file_encoding_decode(
        (const char*)gbk, sizeof(gbk), &enc, &out, &out_len, err, sizeof(err)));
    assert(enc == CODING_FILE_ENCODING_GBK);
    assert(strcmp(out, "中文\n") == 0 && out_len == strlen("中文\n"));
    assert(strcmp(coding_file_encoding_name(enc), "gbk") == 0);
    bytes = NULL;
    assert(coding_file_encoding_encode(
        enc, out, out_len, &bytes, &bytes_len, err, sizeof(err)));
    assert(bytes_len == sizeof(gbk) && memcmp(bytes, gbk, sizeof(gbk)) == 0);
    free(bytes);
    free(out);

    /* GB18030-only 4-byte sequence: 😀 = 94 39 fc 36 */
    const unsigned char gb18030[] = {0x94, 0x39, 0xFC, 0x36, '\n'};
    out = NULL;
    assert(coding_file_encoding_decode(
        (const char*)gb18030, sizeof(gb18030), &enc, &out, &out_len, err, sizeof(err)));
    assert(enc == CODING_FILE_ENCODING_GB18030);
    assert(strcmp(coding_file_encoding_name(enc), "gb18030") == 0);
    assert(strstr(out, "\xF0\x9F\x98\x80") != NULL);
    bytes = NULL;
    assert(coding_file_encoding_encode(
        enc, out, out_len, &bytes, &bytes_len, err, sizeof(err)));
    assert(bytes_len == sizeof(gb18030) &&
           memcmp(bytes, gb18030, sizeof(gb18030)) == 0);
    free(bytes);
    free(out);

    /* UTF-16LE BOM: 中文 = 2d 4e 87 65 */
    const unsigned char utf16le[] = {0xFF, 0xFE, 0x2D, 0x4E, 0x87, 0x65, 0x0A, 0x00};
    out = NULL;
    assert(coding_file_encoding_decode(
        (const char*)utf16le, sizeof(utf16le), &enc, &out, &out_len, err, sizeof(err)));
    assert(enc == CODING_FILE_ENCODING_UTF16LE);
    assert(strcmp(out, "中文\n") == 0);
    bytes = NULL;
    assert(coding_file_encoding_encode(
        enc, out, out_len, &bytes, &bytes_len, err, sizeof(err)));
    assert(bytes_len == sizeof(utf16le) && memcmp(bytes, utf16le, sizeof(utf16le)) == 0);
    free(bytes);
    free(out);

    /* Encode fails rather than replacing unrepresentable characters. */
    err[0] = '\0';
    bytes = NULL;
    assert(!coding_file_encoding_encode(
        CODING_FILE_ENCODING_GBK, "emoji 😀", strlen("emoji 😀"), &bytes, &bytes_len, err, sizeof(err)));
    assert(bytes == NULL);
    assert(err[0] != '\0');
    assert(strstr(err, "represent") != NULL || strstr(err, "encode") != NULL);

    /* Binary / invalid data is rejected with an error mentioning binary. */
    const unsigned char bin[] = {0x7F, 'E', 'L', 'F', 0x00, 1, 2, 3};
    out = NULL;
    err[0] = '\0';
    assert(!coding_file_encoding_decode(
        (const char*)bin, sizeof(bin), &enc, &out, &out_len, err, sizeof(err)));
    assert(out == NULL && strstr(err, "binary") != NULL);

    const unsigned char invalid[] = {0xFF, 0xFF, 0xFE, 0x80};
    out = NULL;
    err[0] = '\0';
    assert(!coding_file_encoding_decode(
        (const char*)invalid, sizeof(invalid), &enc, &out, &out_len, err, sizeof(err)));
    assert(out == NULL && strstr(err, "binary") != NULL);

    printf("[PASS] encoding detect/decode/encode\n");
}

static void
test_read_file_encoding(void)
{
    char tmpl[] = "/tmp/pico-encoding-test-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);

    ai_tool_registry_init();
    ai_tool_context_t* ctx = ai_tool_context_create(NULL, 1, 0, "encoding-trace");
    snprintf(ctx->workspace_root, sizeof(ctx->workspace_root), "%s", ws);
    ctx->sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;

    char path[512];
    snprintf(path, sizeof(path), "%s/gbk.txt", ws);
    const unsigned char gbk_content[] = {
        0xC4, 0xE3, 0xBA, 0xC3, '\n', /* 你好 */
        'w', 'o', 'r', 'l', 'd', '\n',
    };
    write_bytes(path, gbk_content, sizeof(gbk_content));

    csilk_json_t* args = csilk_json_object();
    csilk_json_add_string(args, "path", "gbk.txt");
    char* res = ai_tool_dispatch_parsed(ctx, "read_file", args);
    csilk_json_free(args);
    assert(res != NULL);
    assert(strstr(res, "\"encoding\":\"gbk\"") != NULL);
    assert(strstr(res, "1: 你好") != NULL);
    assert(strstr(res, "2: world") != NULL);
    free(res);

    printf("[PASS] read_file decodes GBK to UTF-8\n");

    /* Batch read reports encoding for each entry. */
    char utf8_path[512];
    snprintf(utf8_path, sizeof(utf8_path), "%s/utf8.txt", ws);
    write_bytes(utf8_path, "alpha\n", 6);
    char* batch = ai_tool_dispatch(
        ctx, "read_file", "{\"paths\":[\"gbk.txt\",\"utf8.txt\"]}");
    assert(batch != NULL && strstr(batch, "\"encoding\":\"gbk\"") != NULL &&
           strstr(batch, "\"encoding\":\"utf-8\"") != NULL &&
           strstr(batch, "1: 你好") != NULL);
    free(batch);
    printf("[PASS] batch read_file reports per-file encoding\n");

    ai_tool_context_free(ctx);
}

static void
test_apply_patch_preserves_encoding(void)
{
    char tmpl[] = "/tmp/pico-encoding-patch-XXXXXX";
    char* ws = mkdtemp(tmpl);
    assert(ws != NULL);

    ai_tool_registry_init();
    ai_tool_context_t* ctx = ai_tool_context_create(NULL, 1, 0, "encoding-patch-trace");
    snprintf(ctx->workspace_root, sizeof(ctx->workspace_root), "%s", ws);
    ctx->sandbox_mode = AI_SANDBOX_WORKSPACE_WRITE;

    /* Codex multi-file update on a GBK file: 中文\nold\nend\n */
    char path[512];
    snprintf(path, sizeof(path), "%s/codex_gbk.txt", ws);
    const unsigned char gbk_orig[] = {0xD6, 0xD0, 0xCE, 0xC4, '\n', 'o', 'l', 'd', '\n', 'e', 'n', 'd', '\n'};
    write_bytes(path, gbk_orig, sizeof(gbk_orig));

    const char* patch =
        "*** Begin Patch\n"
        "*** Update File: codex_gbk.txt\n"
        "@@\n"
        " 中文\n"
        "-old\n"
        "+新值\n"
        " end\n"
        "*** End Patch\n";
    csilk_json_t* pargs = csilk_json_object();
    csilk_json_add_string(pargs, "patch", patch);
    char* res = ai_tool_dispatch_parsed(ctx, "apply_patch", pargs);
    csilk_json_free(pargs);
    assert(res != NULL && strstr(res, "\"ok\":true") != NULL);
    free(res);

    size_t after_len = 0;
    char*  after = read_bytes(path, &after_len);
    /* GBK bytes for 新值: d0 c2 d6 b5 */
    const unsigned char expect_gbk[] = {0xD6, 0xD0, 0xCE, 0xC4, '\n', 0xD0, 0xC2, 0xD6, 0xB5, '\n', 'e', 'n', 'd', '\n'};
    assert(after_len == sizeof(expect_gbk));
    assert(memcmp(after, expect_gbk, sizeof(expect_gbk)) == 0);
    free(after);
    printf("[PASS] codex apply_patch preserves GBK encoding\n");

    /* Legacy old_text path preserves GBK encoding. */
    snprintf(path, sizeof(path), "%s/legacy_gbk.txt", ws);
    const unsigned char legacy_orig[] = {0xD6, 0xD0, 0xCE, 0xC4, '\n', 't', 'a', 'i', 'l', '\n'};
    write_bytes(path, legacy_orig, sizeof(legacy_orig));

    csilk_json_t* largs = csilk_json_object();
    csilk_json_add_string(largs, "path", "legacy_gbk.txt");
    csilk_json_add_string(largs, "old_text", "中文");
    csilk_json_add_string(largs, "new_text", "汉字");
    char* lres = ai_tool_dispatch_parsed(ctx, "apply_patch", largs);
    csilk_json_free(largs);
    assert(lres != NULL && strstr(lres, "\"ok\":true") != NULL);
    free(lres);

    after = read_bytes(path, &after_len);
    /* GBK for 汉字: ba ba d7 d6 */
    const unsigned char expect_legacy[] = {0xBA, 0xBA, 0xD7, 0xD6, '\n', 't', 'a', 'i', 'l', '\n'};
    assert(after_len == sizeof(expect_legacy));
    assert(memcmp(after, expect_legacy, sizeof(expect_legacy)) == 0);
    free(after);
    printf("[PASS] legacy apply_patch preserves GBK encoding\n");

    /* Unrepresentable replacement must fail without touching the file. */
    csilk_json_t* uargs = csilk_json_object();
    csilk_json_add_string(uargs, "path", "legacy_gbk.txt");
    csilk_json_add_string(uargs, "old_text", "汉字");
    csilk_json_add_string(uargs, "new_text", "😀");
    char* ures = ai_tool_dispatch_parsed(ctx, "apply_patch", uargs);
    csilk_json_free(uargs);
    assert(ures != NULL && strstr(ures, "error") != NULL);
    free(ures);

    after = read_bytes(path, &after_len);
    assert(after_len == sizeof(expect_legacy));
    assert(memcmp(after, expect_legacy, sizeof(expect_legacy)) == 0);
    free(after);
    printf("[PASS] unrepresentable patch edit fails closed and keeps file intact\n");

    /* New file via ADD defaults to UTF-8. */
    const char* add_patch =
        "*** Begin Patch\n*** Add File: added_utf8.txt\n+你好\n*** End Patch\n";
    pargs = csilk_json_object();
    csilk_json_add_string(pargs, "patch", add_patch);
    res = ai_tool_dispatch_parsed(ctx, "apply_patch", pargs);
    csilk_json_free(pargs);
    assert(res != NULL && strstr(res, "\"ok\":true") != NULL);
    free(res);

    snprintf(path, sizeof(path), "%s/added_utf8.txt", ws);
    after = read_bytes(path, &after_len);
    const char* expect_add = "你好\n";
    assert(after_len == strlen(expect_add) && memcmp(after, expect_add, after_len) == 0);
    free(after);
    printf("[PASS] codex Add File defaults to UTF-8\n");

    ai_tool_context_free(ctx);
}

int
main(void)
{
    test_detect_decode_encode();
    test_read_file_encoding();
    test_apply_patch_preserves_encoding();
    printf("ALL file encoding unit tests PASSED\n");
    return 0;
}
