#include "cli/app_server/host/thread_host_files_priv.h"

#include <assert.h>
#include <limits.h>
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
    assert(fclose(fp) == 0);
}

static void
write_text(const char* path, const char* text)
{
    write_bytes(path, text, strlen(text));
}

static int
find_entry(const csilk_json_t* arr, const char* name)
{
    size_t n = csilk_json_array_size(arr);
    for (size_t i = 0; i < n; i++) {
        const csilk_json_t* e = csilk_json_array_get(arr, i);
        const char* nm = e ? csilk_json_get_string(e, "name") : NULL;
        if (nm && strcmp(nm, name) == 0) return (int)i;
    }
    return -1;
}

static void
test_resolve_rooted(const char* root, const char* ws)
{
    char out[PATH_MAX], err[256] = {0};
    /* Empty rel maps to root itself. */
    assert(th_files_resolve_rooted(root, "", out, sizeof(out), err, sizeof(err)));
    assert(strcmp(out, root) == 0);
    /* Normal nested path resolves. */
    assert(th_files_resolve_rooted(root, "src/app", out, sizeof(out), err, sizeof(err)));
    char want[PATH_MAX];
    char want_src[PATH_MAX];
    snprintf(want_src, sizeof(want_src), "%s/src/app", root);
    assert(realpath(want_src, want) != NULL);
    assert(strcmp(out, want) == 0);
    /* Escapes rejected: ../, absolute, embedded .., depth overflow. */
    assert(!th_files_resolve_rooted(root, "../outside", out, sizeof(out), err, sizeof(err)));
    assert(!th_files_resolve_rooted(root, "/etc/passwd", out, sizeof(out), err, sizeof(err)));
    assert(!th_files_resolve_rooted(root, "a/../../outside", out, sizeof(out), err, sizeof(err)));
    char deep[TH_FILES_MAX_DEPTH * 4 + 8];
    deep[0] = '\0';
    for (int i = 0; i <= TH_FILES_MAX_DEPTH; i++) strncat(deep, "d/", sizeof(deep) - strlen(deep) - 1);
    assert(!th_files_resolve_rooted(root, deep, out, sizeof(out), err, sizeof(err)));
    /* Symlink inside the workspace is allowed and canonicalized. */
    char link[PATH_MAX], inner[PATH_MAX], canon[PATH_MAX];
    snprintf(inner, sizeof(inner), "%s/src/app", root);
    snprintf(link, sizeof(link), "%s/lnk", ws);
    assert(symlink(inner, link) == 0);
    assert(th_files_resolve_rooted(root, "lnk", out, sizeof(out), err, sizeof(err)));
    assert(realpath(inner, canon) && strcmp(out, canon) == 0);
    /* Symlink escaping the workspace is rejected. */
    char esc[PATH_MAX];
    snprintf(esc, sizeof(esc), "%s/esc-link", ws);
    assert(symlink("/tmp", esc) == 0);
    assert(!th_files_resolve_rooted(root, "esc-link", out, sizeof(out), err, sizeof(err)));
    printf("[PASS] th_files_resolve_rooted\n");
}

static void
test_noise_and_sniff(void)
{
    assert(th_files_is_noise_name("node_modules"));
    assert(th_files_is_noise_name("__pycache__"));
    assert(th_files_is_noise_name("dist"));
    assert(!th_files_is_noise_name(".git")); /* .git is always skipped in list, not "noise" */
    assert(!th_files_is_noise_name("src"));
    unsigned char text[] = "hello world\nsecond line";
    unsigned char bin[] = { 'e', 'l', 'f', 0x7f, 'E', 'L', 'F', 0x00, 0x01, 0x02 };
    assert(!th_files_sniff_binary(text, sizeof(text) - 1));
    assert(th_files_sniff_binary(bin, sizeof(bin) - 1));
    assert(strcmp(th_files_image_mime("png"), "image/png") == 0);
    assert(strcmp(th_files_image_mime("jpg"), "image/jpeg") == 0);
    assert(strcmp(th_files_image_mime("jpeg"), "image/jpeg") == 0);
    assert(th_files_image_mime("svg") == NULL); /* svg is utf8 text */
    assert(th_files_image_mime("txt") == NULL);
    printf("[PASS] th_files_is_noise_name / sniff / mime\n");
}

static void
test_list_dir(const char* root)
{
    char err[256] = {0};
    bool trunc = false;
    /* Layout: dirs first (alpha), then files (alpha); .git and noise skipped;
     * explicit request of a noise dir still lists it. */
    char d[PATH_MAX];
    snprintf(d, sizeof(d), "%s/zebra", root); assert(mkdir(d, 0700) == 0);
    snprintf(d, sizeof(d), "%s/alpha", root); assert(mkdir(d, 0700) == 0);
    snprintf(d, sizeof(d), "%s/.git", root); assert(mkdir(d, 0700) == 0);
    snprintf(d, sizeof(d), "%s/node_modules", root); assert(mkdir(d, 0700) == 0);
    snprintf(d, sizeof(d), "%s/README.md", root); write_text(d, "# hi\n");
    snprintf(d, sizeof(d), "%s/App.tsx", root); write_text(d, "x");

    csilk_json_t* arr = th_files_list_dir(root, NULL, &trunc, err, sizeof(err));
    assert(arr != NULL);
    assert(!trunc);
    /* alpha, zebra dirs + App.tsx, README.md files (src/ and lnk from the
     * resolve test also live here). */
    assert(csilk_json_array_size(arr) >= 4);
    int alpha_i = find_entry(arr, "alpha");
    int zebra_i = find_entry(arr, "zebra");
    assert(alpha_i >= 0 && zebra_i > alpha_i);
    const csilk_json_t* first = csilk_json_array_get(arr, 0);
    assert(first && strcmp(csilk_json_get_string(first, "kind"), "dir") == 0);
    assert(find_entry(arr, ".git") == -1);
    int nm_idx = find_entry(arr, "node_modules");
    assert(nm_idx == -1);
    int rd = find_entry(arr, "README.md");
    assert(rd >= 0);
    long sz = csilk_json_as_int64(csilk_json_get(csilk_json_array_get(arr, (size_t)rd), "size"), -1);
    assert(sz == 5);
    csilk_json_free(arr);

    /* Explicit noise dir lists its contents. */
    char nm_root[PATH_MAX], nm_dir[PATH_MAX + 64], nm_pkg[PATH_MAX + 128];
    snprintf(nm_root, sizeof(nm_root), "%s/nm-root", root);
    assert(mkdir(nm_root, 0700) == 0);
    snprintf(nm_dir, sizeof(nm_dir), "%s/node_modules", nm_root);
    assert(mkdir(nm_dir, 0700) == 0);
    snprintf(nm_pkg, sizeof(nm_pkg), "%s/pkg", nm_dir);
    assert(mkdir(nm_pkg, 0700) == 0);
    arr = th_files_list_dir(nm_root, "node_modules", &trunc, err, sizeof(err));
    assert(arr && csilk_json_array_size(arr) == 1);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(arr, 0), "name"), "node_modules") == 0);
    csilk_json_free(arr);
    /* Inside the noise directory, normal listing shows its contents. */
    arr = th_files_list_dir(nm_dir, NULL, &trunc, err, sizeof(err));
    assert(arr && csilk_json_array_size(arr) == 1);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(arr, 0), "name"), "pkg") == 0);
    csilk_json_free(arr);

    /* Truncation beyond TH_FILES_MAX_ENTRIES. */
    char many[PATH_MAX];
    snprintf(many, sizeof(many), "%s/many", root);
    assert(mkdir(many, 0700) == 0);
    char f[16];
    for (int i = 0; i < TH_FILES_MAX_ENTRIES + 1; i++) {
        snprintf(f, sizeof(f), "f%04d.txt", i);
        char ffull[PATH_MAX + 32];
        snprintf(ffull, sizeof(ffull), "%s/%s", many, f);
        write_text(ffull, "x");
    }
    arr = th_files_list_dir(many, NULL, &trunc, err, sizeof(err));
    assert(arr != NULL && trunc);
    assert(csilk_json_array_size(arr) == TH_FILES_MAX_ENTRIES);
    csilk_json_free(arr);
    printf("[PASS] th_files_list_dir\n");
}

static void
test_read(const char* root)
{
    char err[256] = {0};
    th_files_read_t r;
    char p[PATH_MAX];

    /* utf8 text */
    snprintf(p, sizeof(p), "%s/notes.txt", root);
    write_text(p, "hello 世界\n");
    assert(th_files_read(p, TH_FILES_MAX_READ_BYTES, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "utf8") == 0 && !r.truncated && r.size == 13);
    assert(strcmp(r.content, "hello 世界\n") == 0);
    th_files_read_free(&r);

    /* Valid UTF-8 ending in multi-byte CJK + emoji with no trailing newline
     * must NOT lose its final character when not truncated. */
    snprintf(p, sizeof(p), "%s/utf8_tail.txt", root);
    const char* tail_utf8 = "结尾中文🎉";
    write_text(p, tail_utf8);
    assert(th_files_read(p, TH_FILES_MAX_READ_BYTES, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "utf8") == 0 && !r.truncated);
    assert(strcmp(r.content, tail_utf8) == 0);
    th_files_read_free(&r);

    /* Exact-fit read (file size == max_bytes) must report truncated == false. */
    snprintf(p, sizeof(p), "%s/exact.txt", root);
    write_text(p, "12345");
    assert(th_files_read(p, 5, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "utf8") == 0 && !r.truncated);
    assert(strcmp(r.content, "12345") == 0);
    th_files_read_free(&r);

    /* One byte over max_bytes reports truncated == true. */
    assert(th_files_read(p, 4, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "utf8") == 0 && r.truncated);
    assert(strcmp(r.content, "1234") == 0);
    th_files_read_free(&r);

    /* Clamp at max_bytes on a UTF-8 boundary: 3-byte char must not split,
     * while a complete 3-byte char ending exactly at max_bytes is preserved. */
    snprintf(p, sizeof(p), "%s/multi.txt", root);
    static const unsigned char multi[] = { 'a', 'a', 0xe6, 0x96, 0x87, 'b', 'b' };
    write_bytes(p, multi, sizeof(multi));
    assert(th_files_read(p, 4, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "utf8") == 0 && r.truncated);
    assert(strcmp(r.content, "aa") == 0); /* cut before the 3-byte char */
    assert(r.size == 7);
    th_files_read_free(&r);
    assert(th_files_read(p, 5, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "utf8") == 0 && r.truncated);
    assert(strcmp(r.content, "aa文") == 0); /* complete char kept */
    th_files_read_free(&r);

    /* Binary sniff → binary-unsupported. */
    snprintf(p, sizeof(p), "%s/blob.bin", root);
    unsigned char bin[] = {0x7f, 'E', 'L', 'F', 0x00, 0x01};
    write_bytes(p, bin, sizeof(bin));
    assert(th_files_read(p, TH_FILES_MAX_READ_BYTES, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "binary-unsupported") == 0 && r.size == 6);
    assert(r.content == NULL);
    th_files_read_free(&r);

    /* Image WITH 0x00 bytes (real PNG IHDR chunk length) → base64 + mime. */
    snprintf(p, sizeof(p), "%s/shot.png", root);
    unsigned char png[] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a,
                           0x00, 0x00, 0x00, 0x0d, 'I', 'H', 'D', 'R'};
    write_bytes(p, png, sizeof(png));
    assert(th_files_read(p, TH_FILES_MAX_READ_BYTES, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "base64") == 0 && strcmp(r.mime, "image/png") == 0);
    assert(r.content && strcmp(r.content, "iVBORw0KGgoAAAANSUhEUg==") == 0);
    th_files_read_free(&r);

    /* Caller cap smaller than image size returns binary-unsupported (never partial). */
    assert(th_files_read(p, 4, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "binary-unsupported") == 0);
    th_files_read_free(&r);

    /* Image between 1 MiB and 4 MiB succeeds when max_bytes == 0 (default). */
    snprintf(p, sizeof(p), "%s/mid.png", root);
    size_t mid_len = TH_FILES_MAX_READ_BYTES + 1024;
    unsigned char* mid_png = (unsigned char*)calloc(1, mid_len);
    assert(mid_png != NULL);
    memcpy(mid_png, png, sizeof(png));
    write_bytes(p, mid_png, mid_len);
    free(mid_png);
    assert(th_files_read(p, 0, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "base64") == 0 && strcmp(r.mime, "image/png") == 0);
    assert(r.size == (long)mid_len);
    assert(r.content && strlen(r.content) == ((mid_len + 2) / 3) * 4);
    th_files_read_free(&r);

    /* Oversized image → binary-unsupported. */
    snprintf(p, sizeof(p), "%s/big.jpg", root);
    FILE* fp = fopen(p, "wb");
    assert(fp != NULL);
    assert(fseek(fp, (long)TH_FILES_MAX_IMAGE_BYTES + 1, SEEK_SET) == 0);
    assert(fwrite("\0", 1, 1, fp) == 1);
    assert(fclose(fp) == 0);
    assert(th_files_read(p, TH_FILES_MAX_READ_BYTES, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "binary-unsupported") == 0);
    th_files_read_free(&r);

    /* SVG is utf8 text, not base64. */
    snprintf(p, sizeof(p), "%s/icon.svg", root);
    write_text(p, "<svg/>");
    assert(th_files_read(p, TH_FILES_MAX_READ_BYTES, &r, err, sizeof(err)));
    assert(strcmp(r.encoding, "utf8") == 0);
    th_files_read_free(&r);

    /* Missing file fails. */
    snprintf(p, sizeof(p), "%s/nope.txt", root);
    assert(!th_files_read(p, TH_FILES_MAX_READ_BYTES, &r, err, sizeof(err)));
    printf("[PASS] th_files_read\n");
}

int
main(void)
{
    char tmpl[] = "/tmp/pico-files-unit-XXXXXX";
    char* root = mkdtemp(tmpl);
    assert(root != NULL);
    /* Bound the analyzed string length (mkdtemp yields ~27 chars) without
     * mutating the path: a 24-char NUL would truncate the template itself. */
    size_t root_len = strlen(root);
    assert(root_len <= 27);
    char ws[64], src[64], app[64];
    assert(snprintf(ws, sizeof(ws), "%.*s/ws", (int)root_len, root) < (int)sizeof(ws));
    assert(snprintf(src, sizeof(src), "%.*s/ws/src", (int)root_len, root) < (int)sizeof(src));
    assert(snprintf(app, sizeof(app), "%.*s/ws/src/app", (int)root_len, root) < (int)sizeof(app));
    assert(mkdir(ws, 0700) == 0);
    assert(mkdir(src, 0700) == 0);
    assert(mkdir(app, 0700) == 0);

    test_resolve_rooted(ws, ws);
    test_noise_and_sniff();
    test_list_dir(ws);
    test_read(ws);

    char cmd[PATH_MAX + 32];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", root);
    (void)system(cmd);
    printf("PASS test_files_host\n");
    return 0;
}