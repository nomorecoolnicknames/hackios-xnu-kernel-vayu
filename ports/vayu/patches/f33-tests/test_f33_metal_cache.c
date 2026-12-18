/*
 * test_f33_metal_cache.c -- host C11 test suite for f33 preboot logic.
 * Build: gcc -std=c11 -Wall -Wextra -Werror -O2 test_f33_metal_cache.c -lz -o test_f33_metal_cache
 */
#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "vayu_preboot_logic.h"

static int g_checks = 0;
static int g_fails = 0;

#define CHECK(cond) do { \
    g_checks++; \
    if (!(cond)) { \
        g_fails++; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static char *path_join(const char *a, const char *b)
{
    size_t la = strlen(a), lb = strlen(b);
    char *p = (char *)malloc(la + lb + 2);
    if (p == NULL) return NULL;
    memcpy(p, a, la);
    p[la] = '/';
    memcpy(p + la + 1, b, lb + 1);
    return p;
}

static int write_plain(const char *path, const void *data, size_t len, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    const uint8_t *p = (const uint8_t *)data;
    size_t left = len;
    while (left > 0) {
        ssize_t w = write(fd, p, left);
        if (w <= 0) { close(fd); return -1; }
        p += (size_t)w;
        left -= (size_t)w;
    }
    if (fchmod(fd, mode) != 0) { close(fd); return -1; }
    return close(fd);
}

static uint8_t *read_plain(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz + 1);
    if (buf == NULL) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) { free(buf); return NULL; }
    buf[sz] = 0;
    if (len_out != NULL) *len_out = (size_t)sz;
    return buf;
}

static int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int dir_entry_count(const char *dir)
{
    DIR *d = opendir(dir);
    if (d == NULL) return -1;
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        n++;
    }
    closedir(d);
    return n;
}

static void rm_rf(const char *path)
{
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d != NULL) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
                char *child = path_join(path, de->d_name);
                if (child != NULL) {
                    rm_rf(child);
                    free(child);
                }
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static char *make_tmpdir(const char *tag)
{
    char tmpl[256];
    snprintf(tmpl, sizeof(tmpl), "/tmp/f33_test_%s_XXXXXX", tag);
    char *d = mkdtemp(tmpl);
    if (d == NULL) {
        fprintf(stderr, "mkdtemp failed: %s\n", strerror(errno));
        exit(1);
    }
    return strdup(d);
}

static void write_gz_from_raw(const char *path, const uint8_t *raw, size_t raw_len)
{
    uint8_t *gz = NULL;
    size_t gz_len = 0;
    int rc = vmc_gzip_compress(raw, raw_len, &gz, &gz_len);
    CHECK(rc == VMC_OK);
    if (rc == VMC_OK) {
        CHECK(write_plain(path, gz, gz_len, 0644) == 0);
        free(gz);
    }
}

static void test_valid_and_empty_unpack(void)
{
    char *base = make_tmpdir("unpack");
    char *gz = path_join(base, "bundle.gz");
    char *out = path_join(base, "out");
    VmcBundle b;
    vmc_bundle_init(&b);
    static const uint8_t d1[] = { 0x00, 0x11, 0x22, 0x33, 0xff, 0x00, 0x7f };
    static const uint8_t d2[] = { 's', 't', 'a', 'g', 'e' };
    CHECK(vmc_bundle_add(&b, "alpha.stage", d1, sizeof(d1)) == VMC_OK);
    CHECK(vmc_bundle_add(&b, "beta_123.stage", d2, sizeof(d2)) == VMC_OK);
    /* unsafe names rejected at add */
    CHECK(vmc_bundle_add(&b, "../evil", d1, 1) == VMC_ERR_PATH);
    CHECK(vmc_bundle_add(&b, "dir/file.stage", d1, 1) == VMC_ERR_PATH);
    CHECK(vmc_bundle_add(&b, "", d1, 1) == VMC_ERR_PATH);
    CHECK(vmc_bundle_add(&b, "..", d1, 1) == VMC_ERR_PATH);
    CHECK(vmc_bundle_add(&b, "a\\b.stage", d1, 1) == VMC_ERR_PATH);
    CHECK(vmc_bundle_add(&b, "alpha.stage", d2, sizeof(d2)) == VMC_ERR_EXISTS);
    char longname[200];
    memset(longname, 'a', sizeof(longname) - 1);
    longname[sizeof(longname) - 1] = 0;
    CHECK(vmc_bundle_add(&b, longname, d1, 1) == VMC_ERR_PATH);
    CHECK(vmc_bundle_add(&b, "huge.stage", NULL, (size_t)VMC1_MAX_ENTRY_BYTES + 1u) == VMC_ERR_TOO_LARGE);
    CHECK(vmc_bundle_write_gz(gz, &b) == VMC_OK);
    vmc_bundle_free(&b);

    size_t count = 999;
    CHECK(vmc_bundle_unpack_gz(gz, out, &count) == VMC_OK);
    CHECK(count == 2);
    char *p1 = path_join(out, "alpha.stage");
    char *p2 = path_join(out, "beta_123.stage");
    size_t l1 = 0, l2 = 0;
    uint8_t *r1 = read_plain(p1, &l1);
    uint8_t *r2 = read_plain(p2, &l2);
    CHECK(r1 != NULL && l1 == sizeof(d1) && memcmp(r1, d1, sizeof(d1)) == 0);
    CHECK(r2 != NULL && l2 == sizeof(d2) && memcmp(r2, d2, sizeof(d2)) == 0);
    struct stat st;
    CHECK(stat(p1, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0644);
    CHECK(stat(p2, &st) == 0 && (st.st_mode & 0777) == 0644);
    free(r1); free(r2); free(p1); free(p2);

    /* empty counted bundle: magic + count 0 */
    char *empty_gz = path_join(base, "empty_counted.gz");
    VmcBundle e;
    vmc_bundle_init(&e);
    CHECK(vmc_bundle_write_gz(empty_gz, &e) == VMC_OK);
    vmc_bundle_free(&e);
    char *empty_out = path_join(base, "empty_out");
    size_t ecount = 123;
    CHECK(vmc_bundle_unpack_gz(empty_gz, empty_out, &ecount) == VMC_OK);
    CHECK(ecount == 0);
    CHECK(dir_entry_count(empty_out) == 0);

    /* empty legacy stream: magic only (4 bytes) */
    uint8_t magic_only[4] = { 'V', 'M', 'C', '1' };
    char *magic_gz = path_join(base, "empty_magic.gz");
    write_gz_from_raw(magic_gz, magic_only, sizeof(magic_only));
    char *magic_out = path_join(base, "magic_out");
    ecount = 123;
    CHECK(vmc_bundle_unpack_gz(magic_gz, magic_out, &ecount) == VMC_OK);
    CHECK(ecount == 0);
    CHECK(dir_entry_count(magic_out) == 0);

    /* legacy count-less valid bundle (VMC1 + entries directly) */
    uint8_t legacy[64];
    size_t at = 0;
    memcpy(legacy + at, "VMC1", 4); at += 4;
    const char *ln = "legacy.stage";
    vmc_put_le16(legacy + at, (uint16_t)strlen(ln)); at += 2;
    vmc_put_le32(legacy + at, 3); at += 4;
    memcpy(legacy + at, ln, strlen(ln)); at += strlen(ln);
    memcpy(legacy + at, "xyz", 3); at += 3;
    char *legacy_gz = path_join(base, "legacy.gz");
    write_gz_from_raw(legacy_gz, legacy, at);
    char *legacy_out = path_join(base, "legacy_out");
    ecount = 0;
    CHECK(vmc_bundle_unpack_gz(legacy_gz, legacy_out, &ecount) == VMC_OK);
    CHECK(ecount == 1);
    char *lp = path_join(legacy_out, "legacy.stage");
    size_t ll = 0;
    uint8_t *lr = read_plain(lp, &ll);
    CHECK(lr != NULL && ll == 3 && memcmp(lr, "xyz", 3) == 0);
    free(lr); free(lp);

    free(magic_gz); free(magic_out); free(empty_out); free(empty_gz);
    free(legacy_gz); free(legacy_out);
    free(gz); free(out);
    rm_rf(base);
    free(base);
}

static void test_bad_archives(void)
{
    char *base = make_tmpdir("bad");
    uint8_t raw[128];
    size_t at;

    /* path traversal in raw archive, gzip wrapped */
    memcpy(raw, "VMC1", 4); at = 4;
    vmc_put_le32(raw + at, 1); at += 4;
    const char *evil = "../evil";
    vmc_put_le16(raw + at, (uint16_t)strlen(evil)); at += 2;
    vmc_put_le32(raw + at, 1); at += 4;
    memcpy(raw + at, evil, strlen(evil)); at += strlen(evil);
    raw[at++] = 'X';
    char *evil_gz = path_join(base, "evil.gz");
    write_gz_from_raw(evil_gz, raw, at);
    char *evil_out = path_join(base, "out_evil");
    size_t count = 0;
    CHECK(vmc_bundle_unpack_gz(evil_gz, evil_out, &count) == VMC_ERR_PATH);
    CHECK(dir_entry_count(evil_out) <= 0);
    char *escaped = path_join(base, "evil");
    CHECK(!file_exists(escaped));
    free(escaped); free(evil_gz);

    /* absolute path in archive */
    memcpy(raw, "VMC1", 4); at = 4;
    vmc_put_le32(raw + at, 1); at += 4;
    const char *absn = "/etc/passwd";
    vmc_put_le16(raw + at, (uint16_t)strlen(absn)); at += 2;
    vmc_put_le32(raw + at, 0); at += 4;
    memcpy(raw + at, absn, strlen(absn)); at += strlen(absn);
    char *abs_gz = path_join(base, "abs.gz");
    write_gz_from_raw(abs_gz, raw, at);
    char *abs_out = path_join(base, "out_abs");
    CHECK(vmc_bundle_unpack_gz(abs_gz, abs_out, &count) == VMC_ERR_PATH);
    free(abs_gz);

    /* empty name in archive */
    memcpy(raw, "VMC1", 4); at = 4;
    vmc_put_le32(raw + at, 1); at += 4;
    vmc_put_le16(raw + at, 0); at += 2;
    vmc_put_le32(raw + at, 0); at += 4;
    char *emptyname_gz = path_join(base, "emptyname.gz");
    write_gz_from_raw(emptyname_gz, raw, at);
    char *emptyname_out = path_join(base, "out_emptyname");
    CHECK(vmc_bundle_unpack_gz(emptyname_gz, emptyname_out, &count) == VMC_ERR_PATH);
    free(emptyname_gz);

    /* oversized entry advertised */
    memcpy(raw, "VMC1", 4); at = 4;
    vmc_put_le32(raw + at, 1); at += 4;
    const char *okn = "big.stage";
    vmc_put_le16(raw + at, (uint16_t)strlen(okn)); at += 2;
    vmc_put_le32(raw + at, VMC1_MAX_ENTRY_BYTES + 1u); at += 4;
    memcpy(raw + at, okn, strlen(okn)); at += strlen(okn);
    char *big_gz = path_join(base, "big.gz");
    write_gz_from_raw(big_gz, raw, at);
    char *big_out = path_join(base, "out_big");
    CHECK(vmc_bundle_unpack_gz(big_gz, big_out, &count) == VMC_ERR_TOO_LARGE);
    free(big_gz);

    /* truncated stream: valid gz, cut in half */
    VmcBundle b;
    vmc_bundle_init(&b);
    static const uint8_t payload[4096] = { 1, 2, 3, 4 };
    CHECK(vmc_bundle_add(&b, "trunc.stage", payload, sizeof(payload)) == VMC_OK);
    char *valid_gz = path_join(base, "valid.gz");
    CHECK(vmc_bundle_write_gz(valid_gz, &b) == VMC_OK);
    vmc_bundle_free(&b);
    size_t glen = 0;
    uint8_t *gdata = read_plain(valid_gz, &glen);
    CHECK(gdata != NULL && glen > 8);
    char *trunc_gz = path_join(base, "trunc.gz");
    CHECK(write_plain(trunc_gz, gdata, glen / 2, 0644) == 0);
    char *trunc_out = path_join(base, "out_trunc");
    CHECK(vmc_bundle_unpack_gz(trunc_gz, trunc_out, &count) != VMC_OK);
    CHECK(dir_entry_count(trunc_out) <= 0);
    free(gdata); free(valid_gz); free(trunc_gz);

    /* truncated raw entry (valid gzip, raw stream says 10 bytes but has 2) */
    memcpy(raw, "VMC1", 4); at = 4;
    vmc_put_le32(raw + at, 1); at += 4;
    const char *tn = "t.stage";
    vmc_put_le16(raw + at, (uint16_t)strlen(tn)); at += 2;
    vmc_put_le32(raw + at, 10); at += 4;
    memcpy(raw + at, tn, strlen(tn)); at += strlen(tn);
    raw[at++] = 'a'; raw[at++] = 'b';
    char *rawtrunc_gz = path_join(base, "rawtrunc.gz");
    write_gz_from_raw(rawtrunc_gz, raw, at);
    char *rawtrunc_out = path_join(base, "out_rawtrunc");
    CHECK(vmc_bundle_unpack_gz(rawtrunc_gz, rawtrunc_out, &count) == VMC_ERR_TRUNC);
    free(rawtrunc_gz);

    /* corrupt gzip bytes */
    char *corrupt_gz = path_join(base, "corrupt.gz");
    static const uint8_t garbage[] = { 0x1f, 0x8b, 0x08, 0x00, 0xde, 0xad, 0xbe, 0xef, 0x00, 0x01 };
    CHECK(write_plain(corrupt_gz, garbage, sizeof(garbage), 0644) == 0);
    char *corrupt_out = path_join(base, "out_corrupt");
    CHECK(vmc_bundle_unpack_gz(corrupt_gz, corrupt_out, &count) != VMC_OK);
    free(corrupt_gz);

    free(evil_out); free(abs_out); free(emptyname_out); free(big_out); free(trunc_out); free(rawtrunc_out);
    free(corrupt_out);
    rm_rf(base);
    free(base);
}

static void test_atomic_install(void)
{
    char *base = make_tmpdir("install");
    char *bundle = path_join(base, "HakiosMetal.bundle");
    CHECK(mkdir(bundle, 0755) == 0);
    char *dest = path_join(bundle, "HakiosMetal");
    char *dest_new = path_join(bundle, "HakiosMetal.new");
    char *gz = path_join(base, "HakiosMetal.f33.gz");
    char *rawpath = path_join(base, "HakiosMetal.f33");

    const size_t plen = 200000;
    uint8_t *payload = (uint8_t *)malloc(plen);
    CHECK(payload != NULL);
    uint32_t x = 0x12345678u;
    for (size_t i = 0; i < plen; i++) {
        x = x * 1664525u + 1013904223u;
        payload[i] = (uint8_t)(x >> 24);
    }
    uint8_t *compressed = NULL;
    size_t clen = 0;
    CHECK(vmc_gzip_compress(payload, plen, &compressed, &clen) == VMC_OK);
    CHECK(write_plain(gz, compressed, clen, 0644) == 0);
    free(compressed);

    /* pre-existing old binary must be atomically replaced */
    static const char oldbin[] = "OLD-F24-BINARY";
    CHECK(write_plain(dest, oldbin, sizeof(oldbin) - 1, 0600) == 0);
    CHECK(vmc_install_gz_atomic(gz, dest, 0755) == VMC_OK);
    size_t gotlen = 0;
    uint8_t *got = read_plain(dest, &gotlen);
    CHECK(got != NULL && gotlen == plen && memcmp(got, payload, plen) == 0);
    uint32_t h = 2166136261u;
    for (size_t i = 0; got != NULL && i < gotlen; i++) h = (h ^ got[i]) * 16777619u;
    uint32_t h0 = 2166136261u;
    for (size_t i = 0; i < plen; i++) h0 = (h0 ^ payload[i]) * 16777619u;
    CHECK(h == h0);
    printf("  install SHA/FNV fingerprint: %08x (%zu bytes)\n", h, gotlen);
    free(got);
    struct stat st;
    CHECK(stat(dest, &st) == 0 && (st.st_mode & 0777) == 0755);
    CHECK(!file_exists(dest_new));

    /* corrupt gz must leave the old destination intact and remove .new */
    static const uint8_t badgz[] = { 0x1f, 0x8b, 0x08, 0, 0, 0, 0, 0, 0, 0x03, 0xff, 0xff, 0xff };
    CHECK(write_plain(gz, badgz, sizeof(badgz), 0644) == 0);
    CHECK(vmc_install_gz_atomic(gz, dest, 0755) != VMC_OK);
    got = read_plain(dest, &gotlen);
    CHECK(got != NULL && gotlen == plen && memcmp(got, payload, plen) == 0);
    free(got);
    CHECK(!file_exists(dest_new));

    /* raw uncompressed fallback */
    CHECK(write_plain(rawpath, payload, plen, 0644) == 0);
    unlink(gz);
    CHECK(vmc_install_any_atomic(gz, rawpath, dest, 0755) == VMC_OK);
    got = read_plain(dest, &gotlen);
    CHECK(got != NULL && gotlen == plen && memcmp(got, payload, plen) == 0);
    free(got);
    CHECK(stat(dest, &st) == 0 && (st.st_mode & 0777) == 0755);

    size_t dummy = 0;
    CHECK(vmc_install_any_atomic(gz, NULL, dest, 0755) == VMC_ERR_ABSENT);
    (void)dummy;

    free(payload); free(gz); free(rawpath); free(dest); free(dest_new); free(bundle);
    rm_rf(base);
    free(base);
}

static void test_plist(void)
{
    char *base = make_tmpdir("plist");
    char *plist = path_join(base, "ModuleConfiguration.plist");
    size_t len = 0;
    char *fresh = vmc_plist_merge_screencapture(NULL, 0, &len);
    CHECK(fresh != NULL && strstr(fresh, VMC_SCREENRECORDING_ID) != NULL);
    CHECK(fresh != NULL && strstr(fresh, "<plist") != NULL && strstr(fresh, "</plist>") != NULL);
    free(fresh);

    /* fresh file creation + idempotent re-run */
    CHECK(vmc_ensure_screencapture_plist_file(plist) == VMC_OK);
    uint8_t *b1 = read_plain(plist, &len);
    CHECK(b1 != NULL && strstr((char *)b1, VMC_SCREENRECORDING_ID) != NULL);
    struct stat st;
    CHECK(stat(plist, &st) == 0 && (st.st_mode & 0777) == 0644);
    CHECK(vmc_ensure_screencapture_plist_file(plist) == VMC_OK);
    size_t len2 = 0;
    uint8_t *b2 = read_plain(plist, &len2);
    CHECK(b2 != NULL && len == len2 && memcmp(b1, b2, len) == 0);
    /* exactly one occurrence */
    int occ = 0;
    const char *p = (char *)b1;
    while ((p = strstr(p, VMC_SCREENRECORDING_ID)) != NULL) { occ++; p += strlen(VMC_SCREENRECORDING_ID); }
    CHECK(occ == 1);
    free(b1); free(b2);

    /* existing XML with enabledModuleIdentifiers array: id inserted into it, other entries kept */
    const char *existing =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\">\n<dict>\n"
        "    <key>enabledModuleIdentifiers</key>\n"
        "    <array>\n"
        "        <string>com.apple.control-center.ConnectivityModule</string>\n"
        "    </array>\n"
        "</dict>\n</plist>\n";
    char *merged = vmc_plist_merge_screencapture(existing, strlen(existing), &len);
    CHECK(merged != NULL && strstr(merged, VMC_SCREENRECORDING_ID) != NULL);
    CHECK(merged != NULL && strstr(merged, "ConnectivityModule") != NULL);
    CHECK(merged != NULL && strstr(merged, VMC_SCREENRECORDING_ID) < strstr(merged, "</array>"));
    /* idempotent on already merged XML */
    size_t len_again = 0;
    char *merged2 = vmc_plist_merge_screencapture(merged, len, &len_again);
    CHECK(merged2 != NULL && len_again == len && memcmp(merged, merged2, len) == 0);
    free(merged2);

    /* existing XML already containing id unchanged */
    size_t olen = 0;
    char *same = vmc_plist_merge_screencapture(merged, len, &olen);
    CHECK(same != NULL && olen == len && memcmp(same, merged, len) == 0);
    free(same);
    free(merged);

    /* existing XML dict without array gets key/array inserted */
    const char *plain = "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>Foo</key><string>Bar</string></dict></plist>";
    char *ins = vmc_plist_merge_screencapture(plain, strlen(plain), &len);
    CHECK(ins != NULL && strstr(ins, VMC_SCREENRECORDING_ID) != NULL);
    CHECK(ins != NULL && strstr(ins, "enabledModuleIdentifiers") != NULL);
    CHECK(ins != NULL && strstr(ins, "<key>Foo</key>") != NULL);
    free(ins);

    /* ensure file on existing pre-populated XML */
    CHECK(write_plain(plist, existing, strlen(existing), 0600) == 0);
    CHECK(vmc_ensure_screencapture_plist_file(plist) == VMC_OK);
    uint8_t *b3 = read_plain(plist, &len);
    CHECK(b3 != NULL && strstr((char *)b3, VMC_SCREENRECORDING_ID) != NULL);
    CHECK(strstr((char *)b3, "ConnectivityModule") != NULL);
    CHECK(stat(plist, &st) == 0 && (st.st_mode & 0777) == 0644);
    free(b3);

    free(plist);
    rm_rf(base);
    free(base);
}

static void test_bootargs(void)
{
    CHECK(vmc_bootarg_on("foo vayu_preboot=1 bar", "vayu_preboot") == 1);
    CHECK(vmc_bootarg_on("vayu_preboot=1", "vayu_preboot") == 1);
    CHECK(vmc_bootarg_on("vayu_preboot=1\nsweetd=1", "vayu_preboot") == 1);
    CHECK(vmc_bootarg_on("vayu_preboot=1\nsweetd=1", "sweetd") == 1);
    CHECK(vmc_bootarg_on("sweetd=1 vayu_preboot=0", "sweetd") == 1);
    CHECK(vmc_bootarg_on("sweetd=1 vayu_preboot=0", "vayu_preboot") == 0);
    CHECK(vmc_bootarg_on("foo bar", "vayu_preboot") == 0);
    CHECK(vmc_bootarg_on("vayu_preboot=0", "vayu_preboot") == 0);
    CHECK(vmc_bootarg_on("vayu_preboot=10", "vayu_preboot") == 0);
    CHECK(vmc_bootarg_on("vayu_preboot=11", "vayu_preboot") == 0);
    CHECK(vmc_bootarg_on("xvayu_preboot=1", "vayu_preboot") == 0);
    CHECK(vmc_bootarg_on("vayu_preboot=1x", "vayu_preboot") == 0);
    CHECK(vmc_bootarg_on("vayu_preboot=2", "vayu_preboot") == 0);
    CHECK(vmc_bootarg_on("sweetd=0", "sweetd") == 0);
    CHECK(vmc_bootarg_on(NULL, "vayu_preboot") == 0);
    CHECK(vmc_bootarg_on("vayu_preboot=1", NULL) == 0);
    CHECK(vmc_bootarg_token("a=b c=d", "a=b") == 1);
    CHECK(vmc_bootarg_token("a=b c=d", "b=c") == 0);
    CHECK(vmc_bootarg_token("  vayu_preboot=1\t", "vayu_preboot=1") == 1);
}

static int run_python(const char *script, char *const argv_tail[])
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char *args[16];
        size_t i = 0;
        args[i++] = (char *)"python3";
        args[i++] = (char *)script;
        for (size_t j = 0; argv_tail[j] != NULL && i < 15; j++) args[i++] = argv_tail[j];
        args[i] = NULL;
        execvp("python3", args);
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return -1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return -1;
}

static void test_cross_python(const char *script)
{
    char *base = make_tmpdir("python");
    char *indir = path_join(base, "stages");
    char *outdir = path_join(base, "py_unpack");
    CHECK(mkdir(indir, 0755) == 0);

    VmcBundle b;
    vmc_bundle_init(&b);
    static const uint8_t s1[] = { 0x01, 0x02, 0x03, 0, 0xff };
    static const uint8_t s2[] = "compiled-stage-bytes-1234567890";
    static const uint8_t s3[] = { 0 };
    /* sorted by name, matching pack_metal_cache.py's deterministic order */
    CHECK(vmc_bundle_add(&b, "one.stage", s1, sizeof(s1)) == VMC_OK);
    CHECK(vmc_bundle_add(&b, "three.stage", s3, sizeof(s3)) == VMC_OK);
    CHECK(vmc_bundle_add(&b, "two.stage", s2, sizeof(s2)) == VMC_OK);
    char *f1 = path_join(indir, "one.stage");
    char *f2 = path_join(indir, "two.stage");
    char *f3 = path_join(indir, "three.stage");
    CHECK(write_plain(f1, s1, sizeof(s1), 0644) == 0);
    CHECK(write_plain(f2, s2, sizeof(s2), 0644) == 0);
    CHECK(write_plain(f3, s3, sizeof(s3), 0644) == 0);

    char *py_gz = path_join(base, "python.gz");
    char *args_pack[] = { indir, py_gz, NULL };
    CHECK(run_python(script, args_pack) == 0);

    char *c_gz = path_join(base, "c.gz");
    CHECK(vmc_bundle_write_gz(c_gz, &b) == VMC_OK);

    /* deterministic gzip + VMC1 byte-for-byte match C vs Python */
    size_t c_len = 0, py_len = 0;
    uint8_t *c_bytes = read_plain(c_gz, &c_len);
    uint8_t *py_bytes = read_plain(py_gz, &py_len);
    CHECK(c_bytes != NULL && py_bytes != NULL);
    if (c_bytes != NULL && py_bytes != NULL) {
        if (c_len != py_len || memcmp(c_bytes, py_bytes, c_len) != 0) {
            fprintf(stderr, "  note: C gz len %zu vs Python gz len %zu\n", c_len, py_len);
        }
        CHECK(c_len == py_len && memcmp(c_bytes, py_bytes, c_len) == 0);
    }
    free(c_bytes); free(py_bytes);

    /* C unpacks Python-packed archive */
    char *c_out = path_join(base, "c_unpack");
    size_t count = 0;
    CHECK(vmc_bundle_unpack_gz(py_gz, c_out, &count) == VMC_OK);
    CHECK(count == 3);
    char *co1 = path_join(c_out, "one.stage");
    size_t l = 0;
    uint8_t *r = read_plain(co1, &l);
    CHECK(r != NULL && l == sizeof(s1) && memcmp(r, s1, sizeof(s1)) == 0);
    free(r); free(co1);

    /* Python verifies its archive and unpacks C archive */
    char *args_verify[] = { py_gz, indir, NULL };
    CHECK(run_python(script, (char *const[]){"--verify", py_gz, indir, NULL}) == 0);
    (void)args_verify;
    CHECK(run_python(script, (char *const[]){"--unpack", c_gz, outdir, NULL}) == 0);
    char *po2 = path_join(outdir, "two.stage");
    r = read_plain(po2, &l);
    CHECK(r != NULL && l == sizeof(s2) && memcmp(r, s2, sizeof(s2)) == 0);
    free(r); free(po2);

    vmc_bundle_free(&b);
    free(f1); free(f2); free(f3); free(py_gz); free(c_gz); free(c_out); free(outdir); free(indir);
    rm_rf(base);
    free(base);
}

int main(int argc, char **argv)
{
    const char *script = argc > 1 ? argv[1] : "./pack_metal_cache.py";
    if (access(script, R_OK) != 0) {
        script = "/tmp/f33-work/w2/out/pack_metal_cache.py";
    }
    printf("test_f33_metal_cache: script=%s\n", script);
    printf("[1] VMC1 valid/empty unpack...\n");
    test_valid_and_empty_unpack();
    printf("[2] VMC1 bad archives / path traversal / truncation...\n");
    test_bad_archives();
    printf("[3] gzipped binary atomic install...\n");
    test_atomic_install();
    printf("[4] ModuleConfiguration.plist idempotent merge...\n");
    test_plist();
    printf("[5] boot-arg token parsing...\n");
    test_bootargs();
    printf("[6] Python pack_metal_cache.py cross-test...\n");
    test_cross_python(script);
    printf("test_f33_metal_cache: %d checks, %d failures\n", g_checks, g_fails);
    if (g_fails != 0) {
        printf("RESULT: FAIL\n");
        return 1;
    }
    printf("RESULT: PASS (100%%)\n");
    return 0;
}
