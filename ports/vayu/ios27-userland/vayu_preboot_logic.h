/*
 * vayu_preboot_logic.h -- pure C11 testable logic for libvayu-preboot.dylib (f33).
 *
 * Self-contained header (POSIX + zlib only) used by vayu_preboot.c on device and by
 * test_f33_metal_cache.c on the host.  No Objective-C, no Apple-only headers.
 *
 * VMC1 archive format (before gzip):
 *   offset 0 : 4 bytes  "VMC1"
 *   offset 4 : u32 LE   entry count (0 .. VMC1_MAX_ENTRIES)
 *   for each entry:
 *     u16 LE name_len (1 .. VMC1_MAX_NAME)
 *     u32 LE data_len (0 .. VMC1_MAX_ENTRY_BYTES)
 *     name bytes (ASCII/UTF-8 basename, no NUL; safe path rules below)
 *     data bytes
 *
 * The gzip wrapper is a standard gzip stream (zlib windowBits 15+16, default compression),
 * deterministic: mtime 0, written in one deflate stream.  pack_metal_cache.py emits the
 * exact same bytes (header + deflate stream).
 *
 * The unpacker also accepts a legacy count-less stream ("VMC1" followed directly by
 * entries) for forward/backward robustness, but the packer/writer always emits the
 * counted form above.
 */
#ifndef VAYU_PREBOOT_LOGIC_H
#define VAYU_PREBOOT_LOGIC_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <zlib.h>

#define VMC1_MAGIC              "VMC1"
#define VMC1_MAGIC_LEN          4u
#define VMC1_MAX_ENTRIES        4096u
#define VMC1_MAX_NAME           128u
#define VMC1_MAX_ENTRY_BYTES    (64u * 1024u * 1024u)
#define VMC1_MAX_TOTAL_BYTES    (256u * 1024u * 1024u)
#define VMC1_MAX_RAW_BYTES      (VMC1_MAX_TOTAL_BYTES + VMC1_MAX_ENTRIES * (2u + 4u + VMC1_MAX_NAME) + 16u)

#define VMC_SCREENRECORDING_ID  "com.apple.replaykit.controlcenter.screencapture"

enum {
    VMC_OK           =  0,
    VMC_ERR_FORMAT   = -1,
    VMC_ERR_PATH     = -2,
    VMC_ERR_TOO_LARGE = -3,
    VMC_ERR_IO       = -4,
    VMC_ERR_TRUNC    = -5,
    VMC_ERR_NOMEM    = -6,
    VMC_ERR_EXISTS   = -7,
    VMC_ERR_ABSENT   = -8
};

typedef struct {
    char *name;
    uint8_t *data;
    size_t len;
} VmcEntry;

typedef struct {
    VmcEntry *entries;
    size_t count;
    size_t cap;
} VmcBundle;

typedef struct {
    uint8_t *p;
    size_t len;
    size_t cap;
} VmcBuf;

/* --------------------------------------------------------------------------------------------------------- */
/* small helpers                                                                                              */
/* --------------------------------------------------------------------------------------------------------- */

static inline uint16_t vmc_le16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t vmc_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void vmc_put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void vmc_put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline int vmc_buf_reserve(VmcBuf *b, size_t add)
{
    if (add > SIZE_MAX - b->len) return VMC_ERR_TOO_LARGE;
    size_t need = b->len + add;
    if (need <= b->cap) return VMC_OK;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) { cap = need; break; }
        cap *= 2;
    }
    uint8_t *np = (uint8_t *)realloc(b->p, cap);
    if (np == NULL) return VMC_ERR_NOMEM;
    b->p = np;
    b->cap = cap;
    return VMC_OK;
}

static inline int vmc_buf_append(VmcBuf *b, const void *data, size_t n)
{
    if (n == 0) return VMC_OK;
    int rc = vmc_buf_reserve(b, n);
    if (rc != VMC_OK) return rc;
    memcpy(b->p + b->len, data, n);
    b->len += n;
    return VMC_OK;
}

static inline int vmc_write_all_fd(int fd, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0) {
            if (errno == EINTR) continue;
            return VMC_ERR_IO;
        }
        p += (size_t)w;
        n -= (size_t)w;
    }
    return VMC_OK;
}

static inline int vmc_fsync_parent(const char *path)
{
    const char *slash = strrchr(path, '/');
    char dir[1024];
    if (slash == NULL) {
        strcpy(dir, ".");
    } else {
        size_t n = (size_t)(slash - path);
        if (n == 0) n = 1; /* root */
        if (n >= sizeof(dir)) return VMC_OK;
        memcpy(dir, path, n);
        dir[n] = '\0';
    }
    int fd = open(dir, O_RDONLY);
    if (fd < 0) return VMC_OK;
    (void)fsync(fd);
    close(fd);
    return VMC_OK;
}

/* Atomic write of DATA to DEST via DEST.new (fsync + fchmod + rename + parent fsync). */
static inline int vmc_write_file_atomic(const char *dest, const void *data, size_t len, mode_t mode)
{
    if (dest == NULL) return VMC_ERR_IO;
    size_t dl = strlen(dest);
    if (dl > 900) return VMC_ERR_IO;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s.new", dest);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return VMC_ERR_IO;
    int rc = vmc_write_all_fd(fd, data, len);
    if (rc == VMC_OK && fsync(fd) != 0) rc = VMC_ERR_IO;
    if (rc == VMC_OK && chmod(tmp, mode) != 0) rc = VMC_ERR_IO;
    if (close(fd) != 0 && rc == VMC_OK) rc = VMC_ERR_IO;
    if (rc == VMC_OK && rename(tmp, dest) != 0) rc = VMC_ERR_IO;
    if (rc != VMC_OK) {
        unlink(tmp);
        return rc;
    }
    (void)vmc_fsync_parent(dest);
    return VMC_OK;
}

/* --------------------------------------------------------------------------------------------------------- */
/* safe path validation                                                                                       */
/* --------------------------------------------------------------------------------------------------------- */

/* 1 when NAME (exact LEN bytes, no NUL) is a safe single path component / basename. */
static inline int vmc_path_safe(const char *name, size_t len)
{
    if (name == NULL || len == 0 || len > VMC1_MAX_NAME) return 0;
    if (len == 1 && name[0] == '.') return 0;
    if (len == 2 && name[0] == '.' && name[1] == '.') return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)name[i];
        if (c == '\0' || c == '/' || c == '\\') return 0;
        if (c < 0x20 || c == 0x7f) return 0;
    }
    /* reject ".." anywhere in the component, including at the start (../evil, a/../b, etc.) */
    for (size_t i = 0; i + 1 < len; i++) {
        if (name[i] == '.' && name[i + 1] == '.') return 0;
    }
    return 1;
}

/* --------------------------------------------------------------------------------------------------------- */
/* VmcBundle                                                                                                  */
/* --------------------------------------------------------------------------------------------------------- */

static inline void vmc_bundle_init(VmcBundle *b)
{
    if (b != NULL) {
        b->entries = NULL;
        b->count = 0;
        b->cap = 0;
    }
}

static inline void vmc_bundle_clear(VmcBundle *b)
{
    if (b == NULL) return;
    for (size_t i = 0; i < b->count; i++) {
        free(b->entries[i].name);
        free(b->entries[i].data);
    }
    free(b->entries);
    b->entries = NULL;
    b->count = 0;
    b->cap = 0;
}

static inline void vmc_bundle_free(VmcBundle *b)
{
    vmc_bundle_clear(b);
}

static inline size_t vmc_bundle_total(const VmcBundle *b)
{
    size_t total = 0;
    if (b == NULL) return 0;
    for (size_t i = 0; i < b->count; i++) total += b->entries[i].len;
    return total;
}

static inline int vmc_bundle_add(VmcBundle *b, const char *name, const void *data, size_t len)
{
    if (b == NULL || name == NULL) return VMC_ERR_FORMAT;
    size_t nlen = strlen(name);
    if (!vmc_path_safe(name, nlen)) return VMC_ERR_PATH;
    if (len > VMC1_MAX_ENTRY_BYTES) return VMC_ERR_TOO_LARGE;
    if (b->count >= VMC1_MAX_ENTRIES) return VMC_ERR_TOO_LARGE;
    if (data == NULL && len != 0) return VMC_ERR_FORMAT;
    size_t total = vmc_bundle_total(b);
    if (len > VMC1_MAX_TOTAL_BYTES - total) return VMC_ERR_TOO_LARGE;
    for (size_t i = 0; i < b->count; i++) {
        if (strlen(b->entries[i].name) == nlen && memcmp(b->entries[i].name, name, nlen) == 0) {
            return VMC_ERR_EXISTS;
        }
    }
    if (b->count == b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 8;
        if (ncap > VMC1_MAX_ENTRIES) ncap = VMC1_MAX_ENTRIES;
        VmcEntry *ne = (VmcEntry *)realloc(b->entries, ncap * sizeof(VmcEntry));
        if (ne == NULL) return VMC_ERR_NOMEM;
        b->entries = ne;
        b->cap = ncap;
    }
    VmcEntry *e = &b->entries[b->count];
    e->name = (char *)malloc(nlen + 1);
    if (e->name == NULL) return VMC_ERR_NOMEM;
    memcpy(e->name, name, nlen + 1);
    e->len = len;
    e->data = NULL;
    if (len != 0) {
        e->data = (uint8_t *)malloc(len);
        if (e->data == NULL) {
            free(e->name);
            return VMC_ERR_NOMEM;
        }
        memcpy(e->data, data, len);
    }
    b->count++;
    return VMC_OK;
}

/* Serialize bundle into RAW (malloc'd). caller frees *raw. */
static inline int vmc_bundle_serialize(const VmcBundle *b, uint8_t **raw, size_t *raw_len)
{
    if (b == NULL || raw == NULL || raw_len == NULL) return VMC_ERR_FORMAT;
    if (b->count > VMC1_MAX_ENTRIES) return VMC_ERR_TOO_LARGE;
    size_t total = VMC1_MAGIC_LEN + 4;
    for (size_t i = 0; i < b->count; i++) {
        size_t nlen = strlen(b->entries[i].name);
        if (!vmc_path_safe(b->entries[i].name, nlen)) return VMC_ERR_PATH;
        if (b->entries[i].len > VMC1_MAX_ENTRY_BYTES) return VMC_ERR_TOO_LARGE;
        if (nlen > SIZE_MAX - total - 6 - b->entries[i].len) return VMC_ERR_TOO_LARGE;
        total += 2 + 4 + nlen + b->entries[i].len;
    }
    if (total > VMC1_MAX_RAW_BYTES) return VMC_ERR_TOO_LARGE;
    uint8_t *out = (uint8_t *)malloc(total);
    if (out == NULL) return VMC_ERR_NOMEM;
    size_t at = 0;
    memcpy(out + at, VMC1_MAGIC, VMC1_MAGIC_LEN);
    at += VMC1_MAGIC_LEN;
    vmc_put_le32(out + at, (uint32_t)b->count);
    at += 4;
    for (size_t i = 0; i < b->count; i++) {
        size_t nlen = strlen(b->entries[i].name);
        vmc_put_le16(out + at, (uint16_t)nlen);
        at += 2;
        vmc_put_le32(out + at, (uint32_t)b->entries[i].len);
        at += 4;
        memcpy(out + at, b->entries[i].name, nlen);
        at += nlen;
        if (b->entries[i].len != 0) {
            memcpy(out + at, b->entries[i].data, b->entries[i].len);
            at += b->entries[i].len;
        }
    }
    *raw = out;
    *raw_len = at;
    return VMC_OK;
}

/* Parse one stream form. COUNTED=1 expects u32 count after magic; COUNTED=0 reads entries to EOF. */
static inline int vmc_parse_raw_form(const uint8_t *data, size_t len, int counted, VmcBundle *out)
{
    if (data == NULL || out == NULL || len < VMC1_MAGIC_LEN) return VMC_ERR_FORMAT;
    if (memcmp(data, VMC1_MAGIC, VMC1_MAGIC_LEN) != 0) return VMC_ERR_FORMAT;
    size_t at = VMC1_MAGIC_LEN;
    uint32_t want = 0;
    if (counted) {
        if (len < at + 4) return VMC_ERR_TRUNC;
        want = vmc_le32(data + at);
        at += 4;
        if (want > VMC1_MAX_ENTRIES) return VMC_ERR_TOO_LARGE;
    }
    if (counted && want == 0) {
        if (at != len) return VMC_ERR_FORMAT;
        return VMC_OK;
    }
    size_t total_data = 0;
    size_t nread = 0;
    while ((!counted || nread < want)) {
        if (at == len) {
            if (!counted) break;
            return VMC_ERR_TRUNC;
        }
        if (len - at < 2 + 4) return VMC_ERR_TRUNC;
        uint16_t nlen = vmc_le16(data + at);
        at += 2;
        uint32_t dlen = vmc_le32(data + at);
        at += 4;
        if (nlen == 0 || nlen > VMC1_MAX_NAME) return VMC_ERR_PATH;
        if (dlen > VMC1_MAX_ENTRY_BYTES) return VMC_ERR_TOO_LARGE;
        if ((size_t)dlen > VMC1_MAX_TOTAL_BYTES - total_data) return VMC_ERR_TOO_LARGE;
        if (len - at < (size_t)nlen + (size_t)dlen) return VMC_ERR_TRUNC;
        char name[VMC1_MAX_NAME + 1];
        memcpy(name, data + at, nlen);
        name[nlen] = '\0';
        if (!vmc_path_safe(name, nlen)) return VMC_ERR_PATH;
        at += nlen;
        const uint8_t *d = data + at;
        at += dlen;
        int rc = vmc_bundle_add(out, name, d, dlen);
        if (rc != VMC_OK) return rc;
        total_data += dlen;
        nread++;
        if (nread > VMC1_MAX_ENTRIES) return VMC_ERR_TOO_LARGE;
        if (counted && nread == want) {
            if (at != len) return VMC_ERR_FORMAT;
            break;
        }
    }
    if (counted && nread != want) return VMC_ERR_TRUNC;
    return VMC_OK;
}

/* Parse raw VMC1 bytes (counted form, with legacy count-less fallback). Clears OUT first. */
static inline int vmc_parse_raw(const uint8_t *data, size_t len, VmcBundle *out)
{
    if (out == NULL) return VMC_ERR_FORMAT;
    vmc_bundle_clear(out);
    if (data == NULL || len < VMC1_MAGIC_LEN || memcmp(data, VMC1_MAGIC, VMC1_MAGIC_LEN) != 0) {
        return VMC_ERR_FORMAT;
    }
    /* Empty bundle: either "VMC1" alone or "VMC1" + count 0. */
    if (len == VMC1_MAGIC_LEN) return VMC_OK;
    int rc1 = vmc_parse_raw_form(data, len, 1, out);
    if (rc1 == VMC_OK) return VMC_OK;
    if (rc1 == VMC_ERR_PATH) return VMC_ERR_PATH;
    vmc_bundle_clear(out);
    int rc2 = vmc_parse_raw_form(data, len, 0, out);
    if (rc2 == VMC_OK) return VMC_OK;
    if (rc2 == VMC_ERR_PATH) return VMC_ERR_PATH;
    vmc_bundle_clear(out);
    return rc1;
}

/* --------------------------------------------------------------------------------------------------------- */
/* gzip reading (bounded)                                                                                     */
/* --------------------------------------------------------------------------------------------------------- */

static inline int vmc_read_gz_bounded(const char *gz_path, uint8_t **out, size_t *out_len, size_t cap)
{
    if (gz_path == NULL || out == NULL || out_len == NULL) return VMC_ERR_FORMAT;
    *out = NULL;
    *out_len = 0;
    gzFile gz = gzopen(gz_path, "rb");
    if (gz == NULL) return VMC_ERR_IO;
    VmcBuf b = { NULL, 0, 0 };
    uint8_t chunk[65536];
    int rc = VMC_OK;
    for (;;) {
        int n = gzread(gz, chunk, (unsigned)sizeof(chunk));
        if (n < 0) {
            rc = VMC_ERR_FORMAT;
            break;
        }
        if (n == 0) break;
        if ((size_t)n > cap - b.len) {
            rc = VMC_ERR_TOO_LARGE;
            break;
        }
        rc = vmc_buf_append(&b, chunk, (size_t)n);
        if (rc != VMC_OK) break;
    }
    if (rc == VMC_OK) {
        int errnum = Z_OK;
        (void)gzerror(gz, &errnum);
        if (errnum != Z_OK && errnum != Z_STREAM_END) rc = VMC_ERR_FORMAT;
    }
    int gzrc = gzclose(gz);
    if (rc == VMC_OK && gzrc != Z_OK) rc = VMC_ERR_FORMAT;
    if (rc != VMC_OK) {
        free(b.p);
        return rc;
    }
    *out = b.p;
    *out_len = b.len;
    return VMC_OK;
}

static inline int vmc_bundle_read_gz(const char *gz_path, VmcBundle *out)
{
    if (out == NULL) return VMC_ERR_FORMAT;
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    int rc = vmc_read_gz_bounded(gz_path, &raw, &raw_len, VMC1_MAX_RAW_BYTES);
    if (rc != VMC_OK) return rc;
    rc = vmc_parse_raw(raw, raw_len, out);
    free(raw);
    return rc;
}

/* Deterministic gzip writer: zlib deflateInit2 windowBits=15+16, default compression, single Z_FINISH stream. */
static inline int vmc_gzip_compress(const uint8_t *raw, size_t raw_len, uint8_t **out, size_t *out_len)
{
    if (out == NULL || out_len == NULL) return VMC_ERR_FORMAT;
    *out = NULL;
    *out_len = 0;
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        return VMC_ERR_IO;
    }
    uLong bound = deflateBound(&zs, (uLong)raw_len);
    uint8_t *buf = (uint8_t *)malloc((size_t)bound + 32);
    if (buf == NULL) {
        deflateEnd(&zs);
        return VMC_ERR_NOMEM;
    }
    zs.next_in = (Bytef *)(uintptr_t)(const void *)raw;
    zs.avail_in = (uInt)raw_len;
    zs.next_out = buf;
    zs.avail_out = (uInt)((size_t)bound + 32);
    int zrc = deflate(&zs, Z_FINISH);
    if (zrc != Z_STREAM_END) {
        deflateEnd(&zs);
        free(buf);
        return VMC_ERR_IO;
    }
    size_t produced = (size_t)zs.total_out;
    deflateEnd(&zs);
    *out = buf;
    *out_len = produced;
    return VMC_OK;
}

/* Write bundle atomically as deterministic gzip VMC1 to GZ_PATH. */
static inline int vmc_bundle_write_gz(const char *gz_path, const VmcBundle *b)
{
    uint8_t *raw = NULL;
    size_t raw_len = 0;
    int rc = vmc_bundle_serialize(b, &raw, &raw_len);
    if (rc != VMC_OK) return rc;
    uint8_t *gz = NULL;
    size_t gz_len = 0;
    rc = vmc_gzip_compress(raw, raw_len, &gz, &gz_len);
    free(raw);
    if (rc != VMC_OK) return rc;
    rc = vmc_write_file_atomic(gz_path, gz, gz_len, 0644);
    free(gz);
    return rc;
}

/* Unpack a VMC1 .gz archive into DIR, each entry 0644 via temp+rename. */
static inline int vmc_bundle_unpack_gz(const char *gz_path, const char *dir, size_t *count_out)
{
    if (dir == NULL) return VMC_ERR_FORMAT;
    VmcBundle b;
    vmc_bundle_init(&b);
    int rc = vmc_bundle_read_gz(gz_path, &b);
    if (rc != VMC_OK) {
        vmc_bundle_free(&b);
        return rc;
    }
    if (mkdir(dir, 01777) != 0 && errno != EEXIST) {
        vmc_bundle_free(&b);
        return VMC_ERR_IO;
    }
    size_t dlen = strlen(dir);
    for (size_t i = 0; i < b.count; i++) {
        size_t nlen = strlen(b.entries[i].name);
        if (dlen + 1 + nlen + 16 >= 1024) { rc = VMC_ERR_PATH; break; }
        char dest[1024], tmp[1040];
        snprintf(dest, sizeof(dest), "%s/%s", dir, b.entries[i].name);
        snprintf(tmp, sizeof(tmp), "%s.tmp", dest);
        unlink(tmp);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) { rc = VMC_ERR_IO; break; }
        rc = vmc_write_all_fd(fd, b.entries[i].data, b.entries[i].len);
        if (rc == VMC_OK && fsync(fd) != 0) rc = VMC_ERR_IO;
        if (rc == VMC_OK && chmod(tmp, 0644) != 0) rc = VMC_ERR_IO;
        if (close(fd) != 0 && rc == VMC_OK) rc = VMC_ERR_IO;
        if (rc == VMC_OK && rename(tmp, dest) != 0) rc = VMC_ERR_IO;
        if (rc != VMC_OK) { unlink(tmp); break; }
    }
    if (rc == VMC_OK) (void)vmc_fsync_parent(dir);
    if (count_out != NULL && rc == VMC_OK) *count_out = b.count;
    vmc_bundle_free(&b);
    return rc;
}

/* --------------------------------------------------------------------------------------------------------- */
/* atomic binary install (Action A: HakiosMetal.f33.gz -> HakiosMetal.new -> rename)                          */
/* --------------------------------------------------------------------------------------------------------- */

static inline int vmc_install_gz_atomic(const char *gz_path, const char *dest_path, mode_t mode)
{
    if (gz_path == NULL || dest_path == NULL) return VMC_ERR_FORMAT;
    size_t dl = strlen(dest_path);
    if (dl > 900) return VMC_ERR_IO;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s.new", dest_path);
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return VMC_ERR_IO;
    gzFile gz = gzopen(gz_path, "rb");
    if (gz == NULL) {
        close(fd);
        unlink(tmp);
        return VMC_ERR_IO;
    }
    int rc = VMC_OK;
    uint8_t chunk[65536];
    for (;;) {
        int n = gzread(gz, chunk, (unsigned)sizeof(chunk));
        if (n < 0) { rc = VMC_ERR_FORMAT; break; }
        if (n == 0) break;
        rc = vmc_write_all_fd(fd, chunk, (size_t)n);
        if (rc != VMC_OK) break;
    }
    if (rc == VMC_OK) {
        int errnum = Z_OK;
        (void)gzerror(gz, &errnum);
        if (errnum != Z_OK && errnum != Z_STREAM_END) rc = VMC_ERR_FORMAT;
    }
    int gzrc = gzclose(gz);
    if (rc == VMC_OK && gzrc != Z_OK) rc = VMC_ERR_FORMAT;
    if (rc == VMC_OK && fsync(fd) != 0) rc = VMC_ERR_IO;
    if (rc == VMC_OK && chmod(tmp, mode) != 0) rc = VMC_ERR_IO;
    if (close(fd) != 0 && rc == VMC_OK) rc = VMC_ERR_IO;
    if (rc == VMC_OK && rename(tmp, dest_path) != 0) rc = VMC_ERR_IO;
    if (rc != VMC_OK) {
        unlink(tmp);
        return rc;
    }
    (void)vmc_fsync_parent(dest_path);
    return VMC_OK;
}

static inline int vmc_install_raw_atomic(const char *src_path, const char *dest_path, mode_t mode)
{
    if (src_path == NULL || dest_path == NULL) return VMC_ERR_FORMAT;
    size_t dl = strlen(dest_path);
    if (dl > 900) return VMC_ERR_IO;
    int in = open(src_path, O_RDONLY);
    if (in < 0) return VMC_ERR_IO;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s.new", dest_path);
    unlink(tmp);
    int out = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out < 0) {
        close(in);
        return VMC_ERR_IO;
    }
    int rc = VMC_OK;
    uint8_t chunk[65536];
    for (;;) {
        ssize_t n = read(in, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR) continue;
            rc = VMC_ERR_IO;
            break;
        }
        if (n == 0) break;
        rc = vmc_write_all_fd(out, chunk, (size_t)n);
        if (rc != VMC_OK) break;
    }
    close(in);
    if (rc == VMC_OK && fsync(out) != 0) rc = VMC_ERR_IO;
    if (rc == VMC_OK && chmod(tmp, mode) != 0) rc = VMC_ERR_IO;
    if (close(out) != 0 && rc == VMC_OK) rc = VMC_ERR_IO;
    if (rc == VMC_OK && rename(tmp, dest_path) != 0) rc = VMC_ERR_IO;
    if (rc != VMC_OK) {
        unlink(tmp);
        return rc;
    }
    (void)vmc_fsync_parent(dest_path);
    return VMC_OK;
}

/* Prefer gz_path; else raw_path; VMC_ERR_ABSENT if neither exists. */
static inline int vmc_install_any_atomic(const char *gz_path, const char *raw_path, const char *dest_path, mode_t mode)
{
    if (gz_path != NULL && access(gz_path, R_OK) == 0) {
        return vmc_install_gz_atomic(gz_path, dest_path, mode);
    }
    if (raw_path != NULL && access(raw_path, R_OK) == 0) {
        return vmc_install_raw_atomic(raw_path, dest_path, mode);
    }
    return VMC_ERR_ABSENT;
}

/* --------------------------------------------------------------------------------------------------------- */
/* boot-arg token matcher                                                                                     */
/* --------------------------------------------------------------------------------------------------------- */

static inline int vmc_is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* exact whitespace-delimited token match: vmc_bootarg_token("a vayu_preboot=1 b", "vayu_preboot=1") == 1 */
static inline int vmc_bootarg_token(const char *args, const char *token)
{
    if (args == NULL || token == NULL || token[0] == '\0') return 0;
    size_t tlen = strlen(token);
    const char *p = args;
    while (*p != '\0') {
        while (*p != '\0' && vmc_is_space(*p)) p++;
        if (*p == '\0') break;
        const char *start = p;
        while (*p != '\0' && !vmc_is_space(*p)) p++;
        size_t len = (size_t)(p - start);
        if (len == tlen && memcmp(start, token, tlen) == 0) return 1;
    }
    return 0;
}

/* returns 1 only for exact KEY=1 token (absent, KEY=0, KEY=10, xKEY=1 all return 0). */
static inline int vmc_bootarg_on(const char *args, const char *key)
{
    if (key == NULL || key[0] == '\0') return 0;
    size_t klen = strlen(key);
    if (klen > 100) return 0;
    char token[128];
    memcpy(token, key, klen);
    token[klen] = '=';
    token[klen + 1] = '1';
    token[klen + 2] = '\0';
    return vmc_bootarg_token(args, token);
}

/* --------------------------------------------------------------------------------------------------------- */
/* Control Center ModuleConfiguration.plist XML merger                                                        */
/* --------------------------------------------------------------------------------------------------------- */

static const char VMC_SCREENCAPTURE_PLIST_DEFAULT[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\">\n"
    "<dict>\n"
    "    <key>module-identifiers</key>\n"
    "    <array>\n"
    "        <string>" VMC_SCREENRECORDING_ID "</string>\n"
    "    </array>\n"
    "    <key>enabledModuleIdentifiers</key>\n"
    "    <array>\n"
    "        <string>" VMC_SCREENRECORDING_ID "</string>\n"
    "    </array>\n"
    "</dict>\n"
    "</plist>\n";

/* Returns malloc'd NUL-terminated merged XML; *out_len set to strlen (excluding NUL). NULL on error. */
static inline char *vmc_plist_merge_screencapture(const char *xml, size_t xml_len, size_t *out_len)
{
    if (out_len != NULL) *out_len = 0;
    if (xml == NULL || xml_len == 0) {
        size_t n = strlen(VMC_SCREENCAPTURE_PLIST_DEFAULT);
        char *out = (char *)malloc(n + 1);
        if (out == NULL) return NULL;
        memcpy(out, VMC_SCREENCAPTURE_PLIST_DEFAULT, n + 1);
        if (out_len != NULL) *out_len = n;
        return out;
    }
    /* reject binary plist here: caller logs it separately (never corrupt it) */
    if (xml_len >= 6 && memcmp(xml, "bplist", 6) == 0) {
        return NULL;
    }
    /* work on a NUL-terminated copy so strstr can be used safely */
    char *src = (char *)malloc(xml_len + 1);
    if (src == NULL) return NULL;
    memcpy(src, xml, xml_len);
    src[xml_len] = '\0';
    if (strlen(src) != xml_len) {
        free(src);
        return NULL; /* embedded NUL: not XML text */
    }
    /* already contains the module identifier: idempotent, return exact copy */
    if (strstr(src, VMC_SCREENRECORDING_ID) != NULL) {
        if (out_len != NULL) *out_len = xml_len;
        return src;
    }
    /* Ignore empty/whitespace-only document -> fresh plist */
    size_t nonws = 0;
    for (size_t i = 0; i < xml_len; i++) {
        if (!vmc_is_space(src[i])) { nonws = 1; break; }
    }
    if (!nonws) {
        free(src);
        size_t n = strlen(VMC_SCREENCAPTURE_PLIST_DEFAULT);
        char *out = (char *)malloc(n + 1);
        if (out == NULL) return NULL;
        memcpy(out, VMC_SCREENCAPTURE_PLIST_DEFAULT, n + 1);
        if (out_len != NULL) *out_len = n;
        return out;
    }

    const char *key_tag = "<key>enabledModuleIdentifiers</key>";
    const char *key_at = strstr(src, key_tag);
    const char *insert_at = NULL;
    const char *replace_end = NULL;
    const char *insert_text = NULL;
    char insert_buf[256];
    size_t insert_len = 0;

    if (key_at != NULL) {
        const char *arr = strstr(key_at + strlen(key_tag), "<array");
        if (arr != NULL) {
            const char *arr_close = strstr(arr, "</array>");
            if (arr_close != NULL) {
                insert_at = arr_close;
                replace_end = arr_close;
                snprintf(insert_buf, sizeof(insert_buf), "        <string>%s</string>\n    ", VMC_SCREENRECORDING_ID);
                insert_text = insert_buf;
                insert_len = strlen(insert_buf);
            } else {
                /* <array/> self-closing */
                const char *ceil = strchr(arr, '>');
                if (ceil != NULL && ceil > arr && ceil[-1] == '/') {
                    insert_at = ceil - 1; /* at '/' of '/>' */
                    replace_end = ceil + 1;
                    snprintf(insert_buf, sizeof(insert_buf), "><string>%s</string></array>", VMC_SCREENRECORDING_ID);
                    insert_text = insert_buf;
                    insert_len = strlen(insert_buf);
                }
            }
        }
    }
    if (insert_at == NULL) {
        const char *dict = strstr(src, "<dict");
        if (dict != NULL) {
            const char *gt = strchr(dict, '>');
            if (gt != NULL && gt > dict && gt[-1] == '/') {
                insert_at = gt - 1; /* <dict/> -> <dict>...entries...</dict> */
                replace_end = gt + 1;
                snprintf(insert_buf, sizeof(insert_buf),
                         ">\n    <key>enabledModuleIdentifiers</key>\n    <array>\n        <string>%s</string>\n    </array>\n</dict>",
                         VMC_SCREENRECORDING_ID);
                insert_text = insert_buf;
                insert_len = strlen(insert_buf);
            } else if (gt != NULL) {
                insert_at = gt + 1; /* after '<dict>' */
                replace_end = gt + 1;
                snprintf(insert_buf, sizeof(insert_buf),
                         "\n    <key>enabledModuleIdentifiers</key>\n    <array>\n        <string>%s</string>\n    </array>\n",
                         VMC_SCREENRECORDING_ID);
                insert_text = insert_buf;
                insert_len = strlen(insert_buf);
            }
        }
    }
    if (insert_at == NULL || insert_text == NULL) {
        free(src);
        return NULL;
    }
    size_t prefix_len = (size_t)(insert_at - src);
    size_t suffix_at = (size_t)(replace_end - src);
    size_t suffix_len = xml_len - suffix_at;
    size_t total = prefix_len + insert_len + suffix_len;
    char *out = (char *)malloc(total + 1);
    if (out == NULL) {
        free(src);
        return NULL;
    }
    memcpy(out, src, prefix_len);
    memcpy(out + prefix_len, insert_text, insert_len);
    memcpy(out + prefix_len + insert_len, src + suffix_at, suffix_len);
    out[total] = '\0';
    free(src);
    if (out_len != NULL) *out_len = total;
    return out;
}

/* Ensure FILE_PATH exists and contains VMC_SCREENRECORDING_ID; XML plist, atomic 0644 write. */
static inline int vmc_ensure_screencapture_plist_file(const char *path)
{
    if (path == NULL) return VMC_ERR_FORMAT;
    char *xml = NULL;
    size_t xml_len = 0;
    int existed = 0;
    FILE *f = fopen(path, "rb");
    if (f != NULL) {
        existed = 1;
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return VMC_ERR_IO; }
        long sz = ftell(f);
        if (sz < 0 || sz > 4 * 1024 * 1024) { fclose(f); return VMC_ERR_TOO_LARGE; }
        rewind(f);
        xml_len = (size_t)sz;
        xml = (char *)malloc(xml_len + 1);
        if (xml == NULL) { fclose(f); return VMC_ERR_NOMEM; }
        size_t got = fread(xml, 1, xml_len, f);
        fclose(f);
        if (got != xml_len) { free(xml); return VMC_ERR_IO; }
        xml[xml_len] = '\0';
    } else if (errno != ENOENT) {
        return VMC_ERR_IO;
    }
    size_t merged_len = 0;
    char *merged = vmc_plist_merge_screencapture(existed ? xml : NULL, existed ? xml_len : 0, &merged_len);
    if (merged == NULL) {
        free(xml);
        return VMC_ERR_FORMAT;
    }
    int same = existed && merged_len == xml_len && memcmp(merged, xml, xml_len) == 0;
    free(xml);
    if (same) {
        /* already contains the module id: leave content untouched (true idempotence), still enforce 0644 */
        (void)chmod(path, 0644);
        free(merged);
        return VMC_OK;
    }
    int rc = vmc_write_file_atomic(path, merged, merged_len, 0644);
    free(merged);
    return rc;
}

/* --------------------------------------------------------------------------------------------------------- */
/* disabled.plist diagnostics (Action D, read-only)                                                           */
/* --------------------------------------------------------------------------------------------------------- */

/* Returns 1 if XML data mentions com.apple.bluetoothd and a nearby <true/>; sets *is_binary if bplist. */
static inline int vmc_disabled_plist_bluetooth_disabled(const char *data, size_t len, int *is_binary)
{
    if (is_binary != NULL) *is_binary = 0;
    if (data == NULL || len == 0) return 0;
    if (len >= 6 && memcmp(data, "bplist", 6) == 0) {
        if (is_binary != NULL) *is_binary = 1;
        return 0;
    }
    size_t bi = (size_t)-1;
    const char *needle = "com.apple.bluetoothd";
    size_t nl = strlen(needle);
    for (size_t i = 0; i + nl <= len; i++) {
        if (memcmp(data + i, needle, nl) == 0) { bi = i; break; }
    }
    if (bi == (size_t)-1) return 0;
    size_t lo = bi > 64 ? bi - 64 : 0;
    size_t hi = bi + nl + 128 < len ? bi + nl + 128 : len;
    for (size_t i = lo; i + 7 <= hi; i++) {
        if (memcmp(data + i, "<true/>", 7) == 0) return 1;
    }
    return 0;
}

#endif /* VAYU_PREBOOT_LOGIC_H */
