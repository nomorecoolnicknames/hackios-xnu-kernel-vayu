/*
 * test_f42_04.c -- Host C11 ASan + UBSan unit test suite for Round F42-04:
 *   1. vayu_launchd_merge_rules.f42.h & vayu_launchd_merge.f42.c live plist merge
 *      on BOTH /System/Library/xpc/launchd.plist AND disabled.plist / disabled.501.plist
 *      (executed directly via an in-process XML-plist CoreFoundation test shim under ASan+UBSan!)
 *   2. Protected-daemon disjointness & overlay preservation (bluetoothd=mobile, replayd,
 *      libprefs27.dylib, libwall27.dylib, libhakios-replay.dylib, 38+ core daemons)
 *   3. vayu_calm27=2 non-zero WIFEXITED pacing (exit(1), exit(78) EX_CONFIG, exit(0) ignored)
 *   4. 32 concurrent sleepers (VAYU_CALM27_MAX_SLEEPERS = 32, 33rd cleanly capped)
 *
 * Build & run:
 *   python-zig cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined \
 *       -I . test_f42_04.c -o test_f42_04 && ./test_f42_04
 *
 * SPDX-License-Identifier: MIT
 */
#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* =========================================================================
 * Minimal Leak-Free Host CoreFoundation + XML Plist Test Shim (ASan/UBSan)
 * Allows compiling and executing vayu_launchd_merge.f42.c natively on Linux!
 * ========================================================================= */

typedef const void *CFTypeRef;
typedef unsigned long CFTypeID;
typedef long CFIndex;
typedef const void *CFAllocatorRef;
typedef unsigned char Boolean;
typedef uint32_t CFStringEncoding;
typedef int CFNumberType;
typedef long CFPropertyListFormat;
typedef unsigned long CFOptionFlags;

#define kCFAllocatorDefault NULL
#define kCFAllocatorNull    ((CFAllocatorRef)1)
#define kCFStringEncodingUTF8 0x08000100u
#define kCFNumberSInt32Type 3
#define kCFPropertyListXMLFormat_v1_0    100L
#define kCFPropertyListBinaryFormat_v1_0 200L
#define kCFPropertyListMutableContainersAndLeaves 2UL

enum {
    CF_TID_STRING = 1,
    CF_TID_BOOL   = 2,
    CF_TID_NUMBER = 3,
    CF_TID_DICT   = 4,
    CF_TID_ARRAY  = 5,
    CF_TID_DATA   = 6
};

struct cf_obj {
    CFTypeID tid;
    int      refcnt;
    bool     immortal;
};

struct cf_str {
    struct cf_obj base;
    char         *s;
};

struct cf_bool {
    struct cf_obj base;
    bool          v;
};

struct cf_num {
    struct cf_obj base;
    int32_t       v;
};

struct cf_kv {
    struct cf_str *k;
    struct cf_obj *v;
};

struct cf_dict {
    struct cf_obj base;
    struct cf_kv *items;
    size_t        len;
    size_t        cap;
};

struct cf_arr {
    struct cf_obj  base;
    struct cf_obj **items;
    size_t         len;
    size_t         cap;
};

struct cf_data {
    struct cf_obj base;
    uint8_t      *buf;
    size_t        len;
    bool          owns;
};

typedef const struct cf_str  *CFStringRef;
typedef const struct cf_bool *CFBooleanRef;
typedef const struct cf_num  *CFNumberRef;
typedef const struct cf_dict *CFDictionaryRef;
typedef struct cf_dict       *CFMutableDictionaryRef;
typedef const struct cf_arr  *CFArrayRef;
typedef struct cf_arr        *CFMutableArrayRef;
typedef const struct cf_data *CFDataRef;
typedef CFTypeRef             CFPropertyListRef;
typedef CFTypeRef             CFErrorRef;

static struct cf_bool g_cf_true  = { { CF_TID_BOOL, 1, true }, true };
static struct cf_bool g_cf_false = { { CF_TID_BOOL, 1, true }, false };
static const CFBooleanRef kCFBooleanTrue  = &g_cf_true;
static const CFBooleanRef kCFBooleanFalse = &g_cf_false;

static const int kCFTypeDictionaryKeyCallBacks = 0;
static const int kCFTypeDictionaryValueCallBacks = 0;
static const int kCFTypeArrayCallBacks = 0;

static CFTypeID CFStringGetTypeID(void)     { return CF_TID_STRING; }
static CFTypeID CFBooleanGetTypeID(void)    { return CF_TID_BOOL; }
static CFTypeID CFDictionaryGetTypeID(void) { return CF_TID_DICT; }
static CFTypeID CFArrayGetTypeID(void)      { return CF_TID_ARRAY; }

static CFTypeID
CFGetTypeID(CFTypeRef obj)
{
    return obj != NULL ? ((const struct cf_obj *)obj)->tid : 0;
}

static void
cf_retain(CFTypeRef p)
{
    if (p == NULL) return;
    struct cf_obj *o = (struct cf_obj *)(uintptr_t)p;
    if (!o->immortal) o->refcnt++;
}

static void CFRelease(CFTypeRef p);

static void
CFRelease(CFTypeRef p)
{
    if (p == NULL) return;
    struct cf_obj *o = (struct cf_obj *)(uintptr_t)p;
    if (o->immortal) return;
    o->refcnt--;
    if (o->refcnt > 0) return;
    if (o->tid == CF_TID_STRING) {
        free(((struct cf_str *)o)->s);
    } else if (o->tid == CF_TID_DICT) {
        struct cf_dict *d = (struct cf_dict *)o;
        for (size_t i = 0; i < d->len; i++) {
            CFRelease(d->items[i].k);
            CFRelease(d->items[i].v);
        }
        free(d->items);
    } else if (o->tid == CF_TID_ARRAY) {
        struct cf_arr *a = (struct cf_arr *)o;
        for (size_t i = 0; i < a->len; i++) {
            CFRelease(a->items[i]);
        }
        free(a->items);
    } else if (o->tid == CF_TID_DATA) {
        struct cf_data *dt = (struct cf_data *)o;
        if (dt->owns) free(dt->buf);
    }
    free(o);
}

static CFStringRef
CFStringCreateWithCString(CFAllocatorRef alloc, const char *s, CFStringEncoding enc)
{
    (void)alloc; (void)enc;
    struct cf_str *o = (struct cf_str *)calloc(1, sizeof(*o));
    if (o == NULL) return NULL;
    o->base.tid = CF_TID_STRING;
    o->base.refcnt = 1;
    size_t n = strlen(s);
    o->s = (char *)malloc(n + 1u);
    if (o->s == NULL) { free(o); return NULL; }
    memcpy(o->s, s, n + 1u);
    return o;
}

static Boolean
CFStringGetCString(CFStringRef str, char *buf, CFIndex buf_size, CFStringEncoding enc)
{
    (void)enc;
    if (str == NULL || buf == NULL || buf_size <= 0) return 0;
    size_t n = strlen(str->s);
    if (n + 1u > (size_t)buf_size) return 0;
    memcpy(buf, str->s, n + 1u);
    return 1;
}

static Boolean
CFBooleanGetValue(CFBooleanRef b)
{
    return (b != NULL && b->v) ? 1 : 0;
}

static CFNumberRef
CFNumberCreate(CFAllocatorRef alloc, CFNumberType t, const void *vp)
{
    (void)alloc; (void)t;
    struct cf_num *o = (struct cf_num *)calloc(1, sizeof(*o));
    if (o == NULL) return NULL;
    o->base.tid = CF_TID_NUMBER;
    o->base.refcnt = 1;
    o->v = *(const int32_t *)vp;
    return o;
}

static CFMutableDictionaryRef
CFDictionaryCreateMutable(CFAllocatorRef alloc, CFIndex cap, const void *kcb, const void *vcb)
{
    (void)alloc; (void)cap; (void)kcb; (void)vcb;
    struct cf_dict *d = (struct cf_dict *)calloc(1, sizeof(*d));
    if (d == NULL) return NULL;
    d->base.tid = CF_TID_DICT;
    d->base.refcnt = 1;
    return d;
}

static CFTypeRef
CFDictionaryGetValue(CFDictionaryRef d, const void *k)
{
    if (d == NULL || k == NULL) return NULL;
    const struct cf_str *ks = (const struct cf_str *)k;
    for (size_t i = 0; i < d->len; i++) {
        if (strcmp(d->items[i].k->s, ks->s) == 0) {
            return d->items[i].v;
        }
    }
    return NULL;
}

static Boolean
CFDictionaryContainsKey(CFDictionaryRef d, const void *k)
{
    return CFDictionaryGetValue(d, k) != NULL ? 1 : 0;
}

static void
CFDictionarySetValue(CFMutableDictionaryRef d, const void *k, const void *v)
{
    if (d == NULL || k == NULL || v == NULL) return;
    const struct cf_str *ks = (const struct cf_str *)k;
    for (size_t i = 0; i < d->len; i++) {
        if (strcmp(d->items[i].k->s, ks->s) == 0) {
            cf_retain(v);
            CFRelease(d->items[i].v);
            d->items[i].v = (struct cf_obj *)(uintptr_t)v;
            return;
        }
    }
    if (d->len == d->cap) {
        size_t nc = d->cap ? d->cap * 2u : 8u;
        struct cf_kv *ni = (struct cf_kv *)realloc(d->items, nc * sizeof(*ni));
        if (ni == NULL) return;
        d->items = ni;
        d->cap = nc;
    }
    cf_retain(k);
    cf_retain(v);
    d->items[d->len].k = (struct cf_str *)(uintptr_t)k;
    d->items[d->len].v = (struct cf_obj *)(uintptr_t)v;
    d->len++;
}

static void
CFDictionaryRemoveValue(CFMutableDictionaryRef d, const void *k)
{
    if (d == NULL || k == NULL) return;
    const struct cf_str *ks = (const struct cf_str *)k;
    for (size_t i = 0; i < d->len; i++) {
        if (strcmp(d->items[i].k->s, ks->s) == 0) {
            CFRelease(d->items[i].k);
            CFRelease(d->items[i].v);
            if (i + 1u < d->len) {
                memmove(&d->items[i], &d->items[i + 1u], (d->len - i - 1u) * sizeof(d->items[0]));
            }
            d->len--;
            return;
        }
    }
}

static CFIndex
CFDictionaryGetCount(CFDictionaryRef d)
{
    return d != NULL ? (CFIndex)d->len : 0;
}

static void
CFDictionaryGetKeysAndValues(CFDictionaryRef d, const void **keys, const void **vals)
{
    if (d == NULL) return;
    for (size_t i = 0; i < d->len; i++) {
        if (keys != NULL) keys[i] = d->items[i].k;
        if (vals != NULL) vals[i] = d->items[i].v;
    }
}

static CFMutableDictionaryRef
CFDictionaryCreateMutableCopy(CFAllocatorRef alloc, CFIndex cap, CFDictionaryRef src)
{
    CFMutableDictionaryRef dst = CFDictionaryCreateMutable(alloc, cap, NULL, NULL);
    if (dst == NULL || src == NULL) return dst;
    for (size_t i = 0; i < src->len; i++) {
        CFDictionarySetValue(dst, src->items[i].k, src->items[i].v);
    }
    return dst;
}

static CFMutableArrayRef
CFArrayCreateMutable(CFAllocatorRef alloc, CFIndex cap, const void *cb)
{
    (void)alloc; (void)cap; (void)cb;
    struct cf_arr *a = (struct cf_arr *)calloc(1, sizeof(*a));
    if (a == NULL) return NULL;
    a->base.tid = CF_TID_ARRAY;
    a->base.refcnt = 1;
    return a;
}

static void
CFArrayAppendValue(CFMutableArrayRef a, const void *v)
{
    if (a == NULL || v == NULL) return;
    if (a->len == a->cap) {
        size_t nc = a->cap ? a->cap * 2u : 8u;
        struct cf_obj **ni = (struct cf_obj **)realloc(a->items, nc * sizeof(*ni));
        if (ni == NULL) return;
        a->items = ni;
        a->cap = nc;
    }
    cf_retain(v);
    a->items[a->len++] = (struct cf_obj *)(uintptr_t)v;
}

static CFIndex
CFArrayGetCount(CFArrayRef a)
{
    return a != NULL ? (CFIndex)a->len : 0;
}

static const void *
CFArrayGetValueAtIndex(CFArrayRef a, CFIndex idx)
{
    if (a == NULL || idx < 0 || (size_t)idx >= a->len) return NULL;
    return a->items[idx];
}

static CFDataRef
CFDataCreateWithBytesNoCopy(CFAllocatorRef alloc, const uint8_t *bytes, CFIndex len, CFAllocatorRef dealloc)
{
    (void)alloc;
    struct cf_data *d = (struct cf_data *)calloc(1, sizeof(*d));
    if (d == NULL) return NULL;
    d->base.tid = CF_TID_DATA;
    d->base.refcnt = 1;
    d->buf = (uint8_t *)(uintptr_t)bytes;
    d->len = (size_t)len;
    d->owns = (dealloc != kCFAllocatorNull);
    return d;
}

static const uint8_t *CFDataGetBytePtr(CFDataRef d) { return d != NULL ? d->buf : NULL; }
static CFIndex CFDataGetLength(CFDataRef d) { return d != NULL ? (CFIndex)d->len : 0; }

/* --- Minimal Recursive XML Plist Parser & Serializer (supports dict/array/string/integer/true/false) --- */
struct xml_cur {
    const char *p;
    const char *end;
};

static void
xml_skip_ws_and_decl(struct xml_cur *c)
{
    for (;;) {
        while (c->p < c->end && isspace((unsigned char)*c->p)) c->p++;
        if (c->p + 2 <= c->end && memcmp(c->p, "<?", 2) == 0) {
            const char *q = strstr(c->p, "?>");
            if (q == NULL) { c->p = c->end; return; }
            c->p = q + 2;
            continue;
        }
        if (c->p + 4 <= c->end && memcmp(c->p, "<!--", 4) == 0) {
            const char *q = strstr(c->p, "-->");
            if (q == NULL) { c->p = c->end; return; }
            c->p = q + 3;
            continue;
        }
        if (c->p + 2 <= c->end && memcmp(c->p, "<!", 2) == 0) {
            const char *q = strchr(c->p, '>');
            if (q == NULL) { c->p = c->end; return; }
            c->p = q + 1;
            continue;
        }
        break;
    }
}

static bool
xml_match(struct xml_cur *c, const char *lit)
{
    size_t n = strlen(lit);
    if ((size_t)(c->end - c->p) >= n && memcmp(c->p, lit, n) == 0) {
        c->p += n;
        return true;
    }
    return false;
}

static char *
xml_read_until(struct xml_cur *c, const char *closing)
{
    const char *pos = strstr(c->p, closing);
    if (pos == NULL || pos > c->end) return NULL;
    size_t n = (size_t)(pos - c->p);
    char *s = (char *)malloc(n + 1u);
    if (s == NULL) return NULL;
    memcpy(s, c->p, n);
    s[n] = '\0';
    c->p = pos + strlen(closing);
    return s;
}

static CFTypeRef xml_parse_value(struct xml_cur *c);

static CFTypeRef
xml_parse_value(struct xml_cur *c)
{
    xml_skip_ws_and_decl(c);
    if (xml_match(c, "<true/>"))  { cf_retain(kCFBooleanTrue);  return kCFBooleanTrue; }
    if (xml_match(c, "<false/>")) { cf_retain(kCFBooleanFalse); return kCFBooleanFalse; }
    if (xml_match(c, "<dict/>"))  { return CFDictionaryCreateMutable(kCFAllocatorDefault, 0, NULL, NULL); }
    if (xml_match(c, "<array/>")) { return CFArrayCreateMutable(kCFAllocatorDefault, 0, NULL); }
    if (xml_match(c, "<string>")) {
        char *s = xml_read_until(c, "</string>");
        if (s == NULL) return NULL;
        CFStringRef r = CFStringCreateWithCString(kCFAllocatorDefault, s, kCFStringEncodingUTF8);
        free(s);
        return r;
    }
    if (xml_match(c, "<integer>")) {
        char *s = xml_read_until(c, "</integer>");
        if (s == NULL) return NULL;
        int32_t v = (int32_t)strtol(s, NULL, 10);
        free(s);
        return CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
    }
    if (xml_match(c, "<array>")) {
        CFMutableArrayRef a = CFArrayCreateMutable(kCFAllocatorDefault, 0, NULL);
        for (;;) {
            xml_skip_ws_and_decl(c);
            if (xml_match(c, "</array>")) return a;
            CFTypeRef elem = xml_parse_value(c);
            if (elem == NULL) { CFRelease(a); return NULL; }
            CFArrayAppendValue(a, elem);
            CFRelease(elem);
        }
    }
    if (xml_match(c, "<dict>")) {
        CFMutableDictionaryRef d = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, NULL, NULL);
        for (;;) {
            xml_skip_ws_and_decl(c);
            if (xml_match(c, "</dict>")) return d;
            if (!xml_match(c, "<key>")) { CFRelease(d); return NULL; }
            char *ks = xml_read_until(c, "</key>");
            if (ks == NULL) { CFRelease(d); return NULL; }
            CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, ks, kCFStringEncodingUTF8);
            free(ks);
            CFTypeRef val = xml_parse_value(c);
            if (val == NULL) { CFRelease(k); CFRelease(d); return NULL; }
            CFDictionarySetValue(d, k, val);
            CFRelease(k);
            CFRelease(val);
        }
    }
    return NULL;
}

static CFPropertyListRef
CFPropertyListCreateWithData(CFAllocatorRef alloc, CFDataRef data, CFOptionFlags opts,
                             CFPropertyListFormat *fmt, CFErrorRef *err)
{
    (void)alloc; (void)opts;
    if (err != NULL) *err = NULL;
    if (fmt != NULL) *fmt = kCFPropertyListXMLFormat_v1_0;
    if (data == NULL || data->len == 0) return NULL;
    /* Copy into NUL-terminated buffer so strstr is always bounded and ASan-clean */
    char *copy = (char *)malloc(data->len + 1u);
    if (copy == NULL) return NULL;
    memcpy(copy, data->buf, data->len);
    copy[data->len] = '\0';
    struct xml_cur c = { copy, copy + data->len };
    xml_skip_ws_and_decl(&c);
    if (strncmp(c.p, "<plist", 6) == 0) {
        const char *gt = strchr(c.p, '>');
        if (gt == NULL) { free(copy); return NULL; }
        c.p = gt + 1;
    }
    CFTypeRef root = xml_parse_value(&c);
    free(copy);
    return root;
}

struct strbuf {
    char  *b;
    size_t len;
    size_t cap;
};

static void
sb_append(struct strbuf *sb, const char *s)
{
    size_t n = strlen(s);
    if (sb->len + n + 1u > sb->cap) {
        size_t nc = sb->cap ? sb->cap * 2u : 1024u;
        while (nc < sb->len + n + 1u) nc *= 2u;
        char *nb = (char *)realloc(sb->b, nc);
        if (nb == NULL) return;
        sb->b = nb;
        sb->cap = nc;
    }
    memcpy(sb->b + sb->len, s, n + 1u);
    sb->len += n;
}

static void
xml_emit_value(struct strbuf *sb, CFTypeRef v)
{
    CFTypeID tid = CFGetTypeID(v);
    if (tid == CF_TID_BOOL) {
        sb_append(sb, ((const struct cf_bool *)v)->v ? "<true/>\n" : "<false/>\n");
    } else if (tid == CF_TID_STRING) {
        sb_append(sb, "<string>");
        sb_append(sb, ((const struct cf_str *)v)->s);
        sb_append(sb, "</string>\n");
    } else if (tid == CF_TID_NUMBER) {
        char num[32];
        snprintf(num, sizeof(num), "<integer>%d</integer>\n", ((const struct cf_num *)v)->v);
        sb_append(sb, num);
    } else if (tid == CF_TID_ARRAY) {
        const struct cf_arr *a = (const struct cf_arr *)v;
        sb_append(sb, "<array>\n");
        for (size_t i = 0; i < a->len; i++) {
            xml_emit_value(sb, a->items[i]);
        }
        sb_append(sb, "</array>\n");
    } else if (tid == CF_TID_DICT) {
        const struct cf_dict *d = (const struct cf_dict *)v;
        sb_append(sb, "<dict>\n");
        for (size_t i = 0; i < d->len; i++) {
            sb_append(sb, "<key>");
            sb_append(sb, d->items[i].k->s);
            sb_append(sb, "</key>\n");
            xml_emit_value(sb, d->items[i].v);
        }
        sb_append(sb, "</dict>\n");
    }
}

static CFDataRef
CFPropertyListCreateData(CFAllocatorRef alloc, CFPropertyListRef plist, CFPropertyListFormat fmt,
                         CFOptionFlags opts, CFErrorRef *err)
{
    (void)alloc; (void)fmt; (void)opts;
    if (err != NULL) *err = NULL;
    struct strbuf sb = { NULL, 0, 0 };
    sb_append(&sb, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\">\n");
    xml_emit_value(&sb, plist);
    sb_append(&sb, "</plist>\n");
    struct cf_data *d = (struct cf_data *)calloc(1, sizeof(*d));
    if (d == NULL) { free(sb.b); return NULL; }
    d->base.tid = CF_TID_DATA;
    d->base.refcnt = 1;
    d->buf = (uint8_t *)sb.b;
    d->len = sb.len;
    d->owns = true;
    return d;
}

/* Compile and test the ACTUAL vayu_launchd_merge.f42.c implementation natively! */
#define VLM_HOST_TEST 1
#define VLM_HOST_TEST_NO_MAIN 1
#include "vayu_launchd_merge.f42.c"

/* Include F42-04 kernel shared logic header */
#include "vayu_i27_perf_sleep_logic.h"

static uint64_t g_pass = 0;
static uint64_t g_fail = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (cond) {                                                            \
            g_pass++;                                                          \
        } else {                                                               \
            g_fail++;                                                          \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                      \
    } while (0)

static CFPropertyListRef
load_plist_file(const char *path)
{
    size_t len = 0;
    uint8_t *raw = vlm_read_file_all(path, &len);
    if (raw == NULL || len == 0) {
        free(raw);
        return NULL;
    }
    CFDataRef d = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, raw, (CFIndex)len, kCFAllocatorNull);
    CFPropertyListFormat fmt = kCFPropertyListXMLFormat_v1_0;
    CFErrorRef err = NULL;
    CFPropertyListRef pl = CFPropertyListCreateWithData(
        kCFAllocatorDefault, d, kCFPropertyListMutableContainersAndLeaves, &fmt, &err);
    CFRelease(d);
    free(raw);
    return pl;
}

static bool
dict_has_key(CFDictionaryRef d, const char *key)
{
    CFStringRef k = vlm_cfstr(key);
    bool r = CFDictionaryContainsKey(d, k) != 0;
    CFRelease(k);
    return r;
}

static bool
dict_get_bool_val(CFDictionaryRef d, const char *key, bool *out)
{
    CFStringRef k = vlm_cfstr(key);
    CFTypeRef v = CFDictionaryGetValue(d, k);
    CFRelease(k);
    if (v == NULL || CFGetTypeID(v) != CFBooleanGetTypeID()) return false;
    *out = CFBooleanGetValue((CFBooleanRef)v) != 0;
    return true;
}

static bool
dict_get_int32_val(CFDictionaryRef d, const char *key, int32_t *out)
{
    CFStringRef k = vlm_cfstr(key);
    CFTypeRef v = CFDictionaryGetValue(d, k);
    CFRelease(k);
    if (v == NULL || CFGetTypeID(v) != CF_TID_NUMBER) return false;
    *out = ((const struct cf_num *)v)->v;
    return true;
}

static bool
dict_cstr_eq(CFDictionaryRef d, const char *key, const char *want)
{
    CFStringRef k = vlm_cfstr(key);
    CFTypeRef v = CFDictionaryGetValue(d, k);
    CFRelease(k);
    if (v == NULL || CFGetTypeID(v) != CFStringGetTypeID()) return false;
    return strcmp(((const struct cf_str *)v)->s, want) == 0;
}

static CFDictionaryRef
dict_get_subdict(CFDictionaryRef d, const char *key)
{
    CFStringRef k = vlm_cfstr(key);
    CFTypeRef v = CFDictionaryGetValue(d, k);
    CFRelease(k);
    if (v == NULL || CFGetTypeID(v) != CFDictionaryGetTypeID()) return NULL;
    return (CFDictionaryRef)v;
}

/* --- Section 1: Rules & Protected-Daemon Safety Invariants ----------------------------------- */
static void
test_rules_and_protected_safety(void)
{
    CHECK(vlm_validate_rules() == 0u);
    CHECK(VLM_DISABLE_RULE_COUNT == 16u);
    CHECK(vayu_calm27_preboot_disable_count() == 16u);
    CHECK(vayu_calm27_lists_disjoint());

    /* Verify parity between vayu_launchd_merge_rules.f42.h and vayu_i27_perf_sleep_logic.h */
    for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
        const struct vayu_calm27_disable_entry *ke = vayu_calm27_preboot_disable_get(i);
        CHECK(ke != NULL);
        CHECK(strcmp(VLM_DISABLE_RULES[i].label, ke->label) == 0);
        CHECK(strcmp(VLM_DISABLE_RULES[i].daemon_key, ke->plist_key) == 0);
        CHECK(strcmp(VLM_DISABLE_RULES[i].comm_prefix, ke->comm_prefix) == 0);
        CHECK(strstr(VLM_DISABLE_RULES[i].daemon_key, "PodcastsWidget") == NULL);
        CHECK(strstr(VLM_DISABLE_RULES[i].daemon_key, "BooksWidgetExtension") == NULL);
        CHECK(strstr(VLM_DISABLE_RULES[i].daemon_key, ".appex") == NULL);
        CHECK(VLM_DISABLE_RULES[i].n_remove_keys == 5u);
    }

    /* All 38+ F41 + F42-04 protected daemons MUST be recognized as protected in BOTH layers */
    static const char *const protected_must[] = {
        "launchd", "SpringBoard", "backboardd", "Preferences", "bluetoothd",
        "wifid", "replayd", "ReplayKitAngel", "chronod", "WidgetRenderer_D",
        "WidgetRenderer_Default", "WidgetRenderer_S", "mDNSResponder", "configd",
        "runningboardd", "mobileassetd", "cfprefsd", "sweetd", "vayu_lockdown_bridge",
        "vayu_lockdown_br", "sharingd", "rapportd", "mediaserverd", "mediaplaybackd",
        "audiomxd", "videocodecd", "assetsd", "photolibraryd", "lockdownd",
        "afcd", "usbmuxd", "securityd", "lsd", "installd", "nfcd", "CommCenter",
        "coreaudiod", "biometrickitd", "PosterBoard", "keybagd", "Camera", "Photos",
        "MiRemote", "MobileSafari", "AppStore", "WindowServer", "assertiond",
        "usernoted", "iconservicesagen", "sh", "bash", "zsh"
    };
    for (size_t i = 0; i < sizeof(protected_must) / sizeof(protected_must[0]); i++) {
        CHECK(vlm_is_protected_comm(protected_must[i]));
        CHECK(vayu_calm27_is_protected(protected_must[i]));
        char lbl[128];
        snprintf(lbl, sizeof(lbl), "com.apple.%s", protected_must[i]);
        CHECK(vlm_is_protected_label(lbl));
        char dkey[192];
        snprintf(dkey, sizeof(dkey), "/System/Library/LaunchDaemons/com.apple.%s.plist", protected_must[i]);
        CHECK(vlm_is_protected_daemon_key(dkey));
    }
    CHECK(vlm_is_protected_label("com.hakios.vayu-lockdown-bridge"));
    CHECK(vlm_is_protected_label("com.hakios.sweetd"));

    /* Disabled loopers MUST NOT be classified as protected */
    for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
        CHECK(!vlm_is_protected_label(VLM_DISABLE_RULES[i].label));
        CHECK(!vlm_is_protected_daemon_key(VLM_DISABLE_RULES[i].daemon_key));
        CHECK(!vlm_is_protected_comm(VLM_DISABLE_RULES[i].comm_prefix));
        CHECK(!vayu_calm27_is_protected(VLM_DISABLE_RULES[i].comm_prefix));
    }

    /* Boot-arg opt-in strictness */
    CHECK(!vlm_bootarg_enabled(NULL));
    CHECK(!vlm_bootarg_enabled(""));
    CHECK(!vlm_bootarg_enabled("nbdroot_launchd_merge=0"));
    CHECK( vlm_bootarg_enabled("vayu_calm27=2 nbdroot_launchd_merge=1"));

    /* disabled*.plist filename matcher */
    CHECK( vlm_is_disabled_plist_name("disabled.plist"));
    CHECK( vlm_is_disabled_plist_name("disabled.501.plist"));
    CHECK( vlm_is_disabled_plist_name("disabled.0.plist"));
    CHECK(!vlm_is_disabled_plist_name("disabled.501.plist.tmp"));
    CHECK(!vlm_is_disabled_plist_name("disabled.abc.plist"));
}

/* --- Section 2: Live Merge on launchd.plist + disabled.plist + disabled.501.plist ------------- */
static void
test_live_plist_and_disabled_merge(void)
{
    char tmpl[] = "/tmp/f42_04_vlm_XXXXXX";
    char *root_dir = mkdtemp(tmpl);
    CHECK(root_dir != NULL);
    if (root_dir == NULL) return;

    char plist_path[512], stock_path[512], tmp_path[512], dis_dir[512], log_path[512];
    char dis_sys[512], dis_501[512], dis_0[512];
    snprintf(plist_path, sizeof(plist_path), "%s/launchd.plist", root_dir);
    snprintf(stock_path, sizeof(stock_path), "%s/launchd.plist.stock", root_dir);
    snprintf(tmp_path,   sizeof(tmp_path),   "%s/launchd.plist.tmp", root_dir);
    snprintf(dis_dir,    sizeof(dis_dir),    "%s/disabled_db", root_dir);
    snprintf(log_path,   sizeof(log_path),   "%s/vayu-launchd-merge.log", root_dir);
    snprintf(dis_sys,    sizeof(dis_sys),    "%s/disabled.plist", dis_dir);
    snprintf(dis_501,    sizeof(dis_501),    "%s/disabled.501.plist", dis_dir);
    snprintf(dis_0,      sizeof(dis_0),      "%s/disabled.0.plist", dis_dir);
    vlm_log_open(log_path);

    /* Construct a realistic launchd.plist with bluetoothd, replayd+overlay, SpringBoard+libwall27,
     * Preferences+libprefs27, core protected daemons, dead vayu-bt-kick, and all 16 crash loopers
     * (including one looper under an alternate plist path to verify Pass 2 label fallback!). */
    FILE *fp = fopen(plist_path, "w");
    CHECK(fp != NULL);
    if (fp == NULL) return;
    fprintf(fp,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "<key>LaunchDaemons</key>\n"
        "<dict>\n"
        /* bluetoothd: stock-like with _bluetooth, Disabled=true, LaunchEvents, EnableTransactions, MachServices */
        "<key>/System/Library/LaunchDaemons/com.apple.bluetoothd.plist</key>\n"
        "<dict>\n"
        "  <key>Label</key><string>com.apple.bluetoothd</string>\n"
        "  <key>UserName</key><string>_bluetooth</string>\n"
        "  <key>GroupName</key><string>_bluetooth</string>\n"
        "  <key>Disabled</key><true/>\n"
        "  <key>LaunchEvents</key><dict><key>ev</key><true/></dict>\n"
        "  <key>EnableTransactions</key><true/>\n"
        "  <key>MachServices</key><dict><key>com.apple.server.bluetooth</key><true/></dict>\n"
        "  <key>PublishesEvents</key><array><string>com.apple.bluetooth.discovery</string></array>\n"
        "  <key>_PanicOnCrash</key><false/>\n"
        "</dict>\n"
        /* replayd: has libhakios-replay.dylib overlay + stale Disabled/stdio */
        "<key>/System/Library/LaunchDaemons/com.apple.replayd.plist</key>\n"
        "<dict>\n"
        "  <key>Label</key><string>com.apple.replayd</string>\n"
        "  <key>Disabled</key><true/>\n"
        "  <key>StandardOutPath</key><string>/dev/console</string>\n"
        "  <key>StandardErrorPath</key><string>/dev/console</string>\n"
        "  <key>EnvironmentVariables</key><dict><key>DYLD_INSERT_LIBRARIES</key><string>/private/bootstrap/lib/libhakios-replay.dylib</string></dict>\n"
        "</dict>\n"
        /* Protected SpringBoard + libwall27.dylib overlay */
        "<key>/System/Library/LaunchDaemons/com.apple.SpringBoard.plist</key>\n"
        "<dict>\n"
        "  <key>Label</key><string>com.apple.SpringBoard</string>\n"
        "  <key>KeepAlive</key><true/>\n"
        "  <key>RunAtLoad</key><true/>\n"
        "  <key>EnvironmentVariables</key><dict><key>DYLD_INSERT_LIBRARIES</key><string>/private/bootstrap/lib/libwall27.dylib</string></dict>\n"
        "</dict>\n"
        /* Protected Preferences + libprefs27.dylib overlay */
        "<key>/System/Library/LaunchDaemons/com.apple.Preferences.plist</key>\n"
        "<dict>\n"
        "  <key>Label</key><string>com.apple.Preferences</string>\n"
        "  <key>KeepAlive</key><true/>\n"
        "  <key>EnvironmentVariables</key><dict><key>DYLD_INSERT_LIBRARIES</key><string>/private/bootstrap/lib/libprefs27.dylib</string></dict>\n"
        "</dict>\n"
        /* Protected vayu_lockdown_bridge + sweetd + WidgetRenderer_Default */
        "<key>/System/Library/LaunchDaemons/com.hakios.vayu-lockdown-bridge.plist</key>\n"
        "<dict><key>Label</key><string>com.hakios.vayu-lockdown-bridge</string><key>KeepAlive</key><true/><key>RunAtLoad</key><true/></dict>\n"
        "<key>/System/Library/LaunchDaemons/com.apple.WidgetRenderer_Default.plist</key>\n"
        "<dict><key>Label</key><string>com.apple.WidgetRenderer_Default</string><key>KeepAlive</key><true/><key>MachServices</key><dict><key>wr</key><true/></dict></dict>\n"
        /* Dead com.hakios.vayu-bt-kick MUST be purged */
        "<key>/System/Library/LaunchDaemons/com.hakios.vayu-bt-kick.plist</key>\n"
        "<dict><key>Label</key><string>com.hakios.vayu-bt-kick</string><key>RunAtLoad</key><true/></dict>\n");

    /* Emit all 16 crash/jetsam/ReportCrash loopers with ALL 5 trigger keys set!
     * Put the last one (ReportCrashService) under an alternate plist key to verify Pass 2 fallback! */
    for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
        const char *k = (i + 1u == VLM_DISABLE_RULE_COUNT)
            ? "/System/Library/LaunchAgents/com.apple.ReportCrashService.plist"
            : VLM_DISABLE_RULES[i].daemon_key;
        fprintf(fp,
            "<key>%s</key>\n"
            "<dict>\n"
            "  <key>Label</key><string>%s</string>\n"
            "  <key>Disabled</key><false/>\n"
            "  <key>KeepAlive</key><true/>\n"
            "  <key>MachServices</key><dict><key>%s.xpc</key><true/></dict>\n"
            "  <key>RunAtLoad</key><true/>\n"
            "  <key>LaunchEvents</key><dict><key>com.apple.xpc.activity</key><dict/></dict>\n"
            "  <key>EnableTransactions</key><true/>\n"
            "</dict>\n",
            k, VLM_DISABLE_RULES[i].label, VLM_DISABLE_RULES[i].label);
    }
    fprintf(fp, "</dict>\n</dict>\n</plist>\n");
    fclose(fp);

    /* Pre-populate disabled.plist with stale bluetoothd=true, replayd=true, and an unrelated key;
     * leave disabled.501.plist ABSENT initially to prove it is created automatically! */
    CHECK(mkdir(dis_dir, 0755) == 0);
    fp = fopen(dis_sys, "w");
    CHECK(fp != NULL);
    fprintf(fp,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "  <key>com.apple.bluetoothd</key><true/>\n"
        "  <key>com.apple.replayd</key><true/>\n"
        "  <key>com.example.user_preserved</key><true/>\n"
        "</dict>\n"
        "</plist>\n");
    fclose(fp);

    /* Also place disabled.0.plist with stale replayd=true */
    fp = fopen(dis_0, "w");
    CHECK(fp != NULL);
    fprintf(fp,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "  <key>com.apple.replayd</key><true/>\n"
        "</dict>\n"
        "</plist>\n");
    fclose(fp);

    /* --- Pass 1: Run vayu_launchd_merge.f42.c on launchd.plist and disabled_db --- */
    CHECK(vlm_process_launchd_plist(plist_path, stock_path, tmp_path) == 0);
    CHECK(vlm_update_disabled_dir(dis_dir) == 0);

    /* Verify stock backup exists */
    struct stat st;
    CHECK(stat(stock_path, &st) == 0 && st.st_size > 0);
    off_t stock_size = st.st_size;

    /* Inspect merged launchd.plist */
    CFPropertyListRef merged = load_plist_file(plist_path);
    CHECK(merged != NULL && CFGetTypeID(merged) == CFDictionaryGetTypeID());
    CFDictionaryRef ld = dict_get_subdict((CFDictionaryRef)merged, "LaunchDaemons");
    CHECK(ld != NULL);

    /* 1. bluetoothd: mobile:mobile, /dev/null, RunAtLoad+KeepAlive, Throttle=5, preserved MachServices */
    {
        CFDictionaryRef bt = dict_get_subdict(ld, VLM_KEY_BLUETOOTHD);
        CHECK(bt != NULL);
        CHECK(dict_cstr_eq(bt, "UserName", "mobile"));
        CHECK(dict_cstr_eq(bt, "GroupName", "mobile"));
        CHECK(dict_cstr_eq(bt, "StandardOutPath", "/dev/null"));
        CHECK(dict_cstr_eq(bt, "StandardErrorPath", "/dev/null"));
        CHECK(dict_cstr_eq(bt, "POSIXSpawnType", "Interactive"));
        bool bv = false;
        int32_t iv = 0;
        CHECK(dict_get_bool_val(bt, "RunAtLoad", &bv) && bv);
        CHECK(dict_get_bool_val(bt, "KeepAlive", &bv) && bv);
        CHECK(dict_get_bool_val(bt, "EnablePressuredExit", &bv) && !bv);
        CHECK(dict_get_int32_val(bt, "ThrottleInterval", &iv) && iv == 5);
        CHECK(!dict_has_key(bt, "Disabled"));
        CHECK(!dict_has_key(bt, "LaunchEvents"));
        CHECK(!dict_has_key(bt, "EnableTransactions"));
        CHECK(dict_has_key(bt, "MachServices"));
        CHECK(dict_has_key(bt, "PublishesEvents"));
        CHECK(dict_has_key(bt, "_PanicOnCrash"));
        CFDictionaryRef env = dict_get_subdict(bt, "EnvironmentVariables");
        CHECK(env != NULL);
        CHECK(dict_cstr_eq(env, "BT_BAUDRATE", "115200"));
        CHECK(dict_cstr_eq(env, "BT_HCI_TRANSPORT", "H4:POSIX:com.vayu.bt.uart,115200"));
        CHECK(dict_cstr_eq(env, "OS_ACTIVITY_ENABLE_DYNAMIC", "1"));
    }

    /* 2. replayd cleaned & libhakios-replay.dylib overlay preserved */
    {
        CFDictionaryRef rd = dict_get_subdict(ld, VLM_KEY_REPLAYD);
        CHECK(rd != NULL);
        CHECK(!dict_has_key(rd, "Disabled"));
        CHECK(!dict_has_key(rd, "StandardOutPath"));
        CHECK(!dict_has_key(rd, "StandardErrorPath"));
        CFDictionaryRef env = dict_get_subdict(rd, "EnvironmentVariables");
        CHECK(env != NULL && dict_cstr_eq(env, "DYLD_INSERT_LIBRARIES", "/private/bootstrap/lib/libhakios-replay.dylib"));
    }

    /* 3. SpringBoard (libwall27), Preferences (libprefs27), vayu_lockdown_bridge, WidgetRenderer untouched */
    {
        CFDictionaryRef sb = dict_get_subdict(ld, "/System/Library/LaunchDaemons/com.apple.SpringBoard.plist");
        CHECK(sb != NULL && dict_has_key(sb, "KeepAlive") && dict_has_key(sb, "RunAtLoad") && !dict_has_key(sb, "Disabled"));
        CFDictionaryRef sb_env = dict_get_subdict(sb, "EnvironmentVariables");
        CHECK(sb_env != NULL && dict_cstr_eq(sb_env, "DYLD_INSERT_LIBRARIES", "/private/bootstrap/lib/libwall27.dylib"));

        CFDictionaryRef pr = dict_get_subdict(ld, "/System/Library/LaunchDaemons/com.apple.Preferences.plist");
        CHECK(pr != NULL && dict_has_key(pr, "KeepAlive") && !dict_has_key(pr, "Disabled"));
        CFDictionaryRef pr_env = dict_get_subdict(pr, "EnvironmentVariables");
        CHECK(pr_env != NULL && dict_cstr_eq(pr_env, "DYLD_INSERT_LIBRARIES", "/private/bootstrap/lib/libprefs27.dylib"));

        CFDictionaryRef lb = dict_get_subdict(ld, "/System/Library/LaunchDaemons/com.hakios.vayu-lockdown-bridge.plist");
        CHECK(lb != NULL && dict_has_key(lb, "KeepAlive") && dict_has_key(lb, "RunAtLoad") && !dict_has_key(lb, "Disabled"));

        CFDictionaryRef wr = dict_get_subdict(ld, "/System/Library/LaunchDaemons/com.apple.WidgetRenderer_Default.plist");
        CHECK(wr != NULL && dict_has_key(wr, "KeepAlive") && dict_has_key(wr, "MachServices") && !dict_has_key(wr, "Disabled"));
    }

    /* 4. Dead com.hakios.vayu-bt-kick purged */
    CHECK(!dict_has_key(ld, VLM_KEY_DEAD_BT_KICK));

    /* 5. ALL 16 crash/jetsam/ReportCrash loopers disabled + throttled 300 + ALL 5 trigger keys stripped! */
    for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
        const char *k = (i + 1u == VLM_DISABLE_RULE_COUNT)
            ? "/System/Library/LaunchAgents/com.apple.ReportCrashService.plist"
            : VLM_DISABLE_RULES[i].daemon_key;
        CFDictionaryRef d = dict_get_subdict(ld, k);
        CHECK(d != NULL);
        bool dis = false;
        int32_t th = 0;
        CHECK(dict_get_bool_val(d, "Disabled", &dis) && dis == true);
        CHECK(dict_get_int32_val(d, "ThrottleInterval", &th) && th == 300);
        CHECK(!dict_has_key(d, "KeepAlive"));
        CHECK(!dict_has_key(d, "MachServices"));
        CHECK(!dict_has_key(d, "RunAtLoad"));
        CHECK(!dict_has_key(d, "LaunchEvents"));
        CHECK(!dict_has_key(d, "EnableTransactions"));
    }
    CFRelease(merged);

    /* 6. Verify BOTH disabled.plist AND disabled.501.plist AND disabled.0.plist! */
    const char *dis_files[3] = { dis_sys, dis_501, dis_0 };
    for (size_t f = 0; f < 3u; f++) {
        CFPropertyListRef dpl = load_plist_file(dis_files[f]);
        CHECK(dpl != NULL && CFGetTypeID(dpl) == CFDictionaryGetTypeID());
        CFDictionaryRef dd = (CFDictionaryRef)dpl;
        bool bv = false;
        /* bluetoothd and replayd MUST be strictly <false/> (enabled) */
        CHECK(dict_get_bool_val(dd, "com.apple.bluetoothd", &bv) && bv == false);
        CHECK(dict_get_bool_val(dd, "com.apple.replayd", &bv) && bv == false);
        /* Every one of the 16 disabled daemons MUST be <true/> */
        for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
            bv = false;
            CHECK(dict_get_bool_val(dd, VLM_DISABLE_RULES[i].label, &bv) && bv == true);
        }
        /* Protected daemons MUST NEVER appear as <true/> */
        CHECK(!dict_has_key(dd, "com.apple.SpringBoard"));
        CHECK(!dict_has_key(dd, "com.apple.backboardd"));
        CHECK(!dict_has_key(dd, "com.apple.Preferences"));
        CHECK(!dict_has_key(dd, "com.apple.wifid"));
        CHECK(!dict_has_key(dd, "com.apple.WidgetRenderer_Default"));
        if (f == 0u) {
            /* Unrelated existing key preserved in disabled.plist */
            CHECK(dict_get_bool_val(dd, "com.example.user_preserved", &bv) && bv == true);
        }
        CFRelease(dpl);
    }

    /* --- Pass 2: Idempotency verification --- */
    size_t sys_len1 = 0, u501_len1 = 0;
    uint8_t *sys_b1 = vlm_read_file_all(dis_sys, &sys_len1);
    uint8_t *u501_b1 = vlm_read_file_all(dis_501, &u501_len1);
    CHECK(sys_b1 != NULL && u501_b1 != NULL);

    CHECK(vlm_process_launchd_plist(plist_path, stock_path, tmp_path) == 0);
    /* vlm_update_disabled_file MUST return 0 (no changes) on 2nd run */
    CHECK(vlm_update_disabled_file(dis_sys, true) == 0);
    CHECK(vlm_update_disabled_file(dis_501, true) == 0);
    CHECK(vlm_update_disabled_dir(dis_dir) == 0);

    /* Stock backup untouched */
    CHECK(stat(stock_path, &st) == 0 && st.st_size == stock_size);

    size_t sys_len2 = 0, u501_len2 = 0;
    uint8_t *sys_b2 = vlm_read_file_all(dis_sys, &sys_len2);
    uint8_t *u501_b2 = vlm_read_file_all(dis_501, &u501_len2);
    CHECK(sys_len1 == sys_len2 && memcmp(sys_b1, sys_b2, sys_len1) == 0);
    CHECK(u501_len1 == u501_len2 && memcmp(u501_b1, u501_b2, u501_len1) == 0);
    free(sys_b1); free(u501_b1); free(sys_b2); free(u501_b2);

    /* Verify log written cleanly */
    vlm_log_close();
    CHECK(stat(log_path, &st) == 0 && st.st_size > 100);

    /* Clean up temp dir */
    unlink(plist_path); unlink(stock_path); unlink(tmp_path); unlink(log_path);
    unlink(dis_sys); unlink(dis_501); unlink(dis_0);
    rmdir(dis_dir); rmdir(root_dir);
}

/* --- Section 3: Non-Zero WIFEXITED Pacing + Protected Exemption ------------------------------- */
static void
test_nonzero_exit_pacing(void)
{
    /* Wait-status classifier verification (POSIX/XNU <sys/wait.h> encoding) */
    int code = -1;
    CHECK(vayu_calm27_classify_wait_status(0, &code) == VAYU_CALM27_EXIT_IGNORE && code == 0);          /* exit(0) */
    CHECK(vayu_calm27_classify_wait_status(1 << 8, &code) == VAYU_CALM27_EXIT_NONZERO_CODE && code == 1);  /* exit(1) */
    CHECK(vayu_calm27_classify_wait_status(78 << 8, &code) == VAYU_CALM27_EXIT_NONZERO_CODE && code == 78);/* EX_CONFIG */
    CHECK(vayu_calm27_classify_wait_status(127 << 8, &code) == VAYU_CALM27_EXIT_NONZERO_CODE && code == 127);
    CHECK(vayu_calm27_classify_wait_status(VAYU_SIG_TRAP, &code) == VAYU_CALM27_EXIT_CRASH_SIGNAL && code == 5);
    CHECK(vayu_calm27_classify_wait_status(VAYU_SIG_SEGV, &code) == VAYU_CALM27_EXIT_CRASH_SIGNAL && code == 11);
    CHECK(vayu_calm27_classify_wait_status(9, &code) == VAYU_CALM27_EXIT_IGNORE);                      /* SIGKILL */
    CHECK(vayu_calm27_classify_wait_status(15, &code) == VAYU_CALM27_EXIT_IGNORE);                     /* SIGTERM */
    CHECK(vayu_calm27_classify_wait_status(0x7f, &code) == VAYU_CALM27_EXIT_IGNORE);                   /* WIFSTOPPED */
    CHECK(vayu_calm27_classify_wait_status((17 << 8) | 0x7f, &code) == VAYU_CALM27_EXIT_IGNORE);       /* SIGSTOP */

    struct vayu_calm27_tracker tr;
    vayu_calm27_tracker_init(&tr);
    uint64_t t = 10ULL * 1000000000ULL;

    /* 1. Clean exit(0) NEVER paced even at 100 exits/sec */
    for (int i = 0; i < 100; i++) {
        CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, "clean_worker",
              0, t + (uint64_t)i * 10000000ULL, true, NULL, NULL, NULL) == 0u);
    }
    CHECK(tr.total_paced == 0u);

    /* 2. Rapid exit(78) EX_CONFIG loop paces: 5000 ms -> 10000 ms -> 15000 ms -> 15000 ms */
    const uint32_t expected[4] = { 5000u, 10000u, 15000u, 15000u };
    for (uint32_t burst = 0; burst < 4u; burst++) {
        for (uint32_t c = 0; c < VAYU_CALM27_THRESHOLD - 1u; c++) {
            t += 500000000ULL;
            CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, "exconfig_looper",
                  78 << 8, t, true, NULL, NULL, NULL) == 0u);
        }
        t += 500000000ULL;
        uint32_t out_b = 0;
        enum vayu_calm27_exit_kind ek = VAYU_CALM27_EXIT_IGNORE;
        int ec = 0;
        uint32_t hold = vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, "exconfig_looper",
              78 << 8, t, true, &out_b, &ek, &ec);
        CHECK(hold == expected[burst]);
        CHECK(out_b == burst + 1u);
        CHECK(ek == VAYU_CALM27_EXIT_NONZERO_CODE);
        CHECK(ec == 78);
    }
    CHECK(tr.total_paced == 4u && tr.total_nonzero_paced == 4u);

    /* 3. Rapid exit(1) loop paces identically */
    for (uint32_t c = 0; c < VAYU_CALM27_THRESHOLD - 1u; c++) {
        CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, "exit1_looper",
              1 << 8, t + 100ULL + c, true, NULL, NULL, NULL) == 0u);
    }
    {
        enum vayu_calm27_exit_kind ek = VAYU_CALM27_EXIT_IGNORE;
        int ec = 0;
        uint32_t hold = vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, "exit1_looper",
              1 << 8, t + 200ULL, true, NULL, &ek, &ec);
        CHECK(hold == VAYU_CALM27_HOLD_B1_MS && ek == VAYU_CALM27_EXIT_NONZERO_CODE && ec == 1);
    }

    /* 4. Protected daemons NEVER paced even on exit(1), exit(78), or SIGTRAP */
    const char *protected_samples[] = {
        "launchd", "SpringBoard", "backboardd", "Preferences", "bluetoothd", "wifid",
        "replayd", "ReplayKitAngel", "chronod", "WidgetRenderer_D", "WidgetRenderer_Default",
        "mDNSResponder", "configd", "runningboardd", "mobileassetd", "cfprefsd", "sweetd",
        "vayu_lockdown_br", "sharingd", "rapportd", "mediaserverd", "mediaplaybackd",
        "audiomxd", "videocodecd", "assetsd", "photolibraryd", "lockdownd", "afcd", "usbmuxd"
    };
    uint32_t before_paced = tr.total_paced;
    for (size_t i = 0; i < sizeof(protected_samples) / sizeof(protected_samples[0]); i++) {
        for (int k = 0; k < 8; k++) {
            CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, protected_samples[i],
                  1 << 8, t + 1000ULL + (uint64_t)k, true, NULL, NULL, NULL) == 0u);
            CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, protected_samples[i],
                  78 << 8, t + 2000ULL + (uint64_t)k, true, NULL, NULL, NULL) == 0u);
            CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, protected_samples[i],
                  VAYU_SIG_TRAP, t + 3000ULL + (uint64_t)k, true, NULL, NULL, NULL) == 0u);
        }
    }
    CHECK(tr.total_paced == before_paced);

    /* 5. Default-0 (OFF) and legacy ENOEXEC mode never return sleep hold */
    for (int k = 0; k < 8; k++) {
        CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_OFF, "off_looper",
              1 << 8, t + 5000ULL + (uint64_t)k, true, NULL, NULL, NULL) == 0u);
        CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_LEGACY_ENOEXEC, "leg_looper",
              1 << 8, t + 5000ULL + (uint64_t)k, true, NULL, NULL, NULL) == 0u);
    }

    /* 6. Window expiration (>30s) resets counter for non-zero exits */
    uint64_t tw = 500ULL * 1000000000ULL;
    for (uint32_t c = 0; c < 3u; c++) {
        CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, "slow_nonzero",
              1 << 8, tw + (uint64_t)c * 1000000000ULL, true, NULL, NULL, NULL) == 0u);
    }
    tw += VAYU_CALM27_WINDOW_NS + 2000000000ULL;
    for (uint32_t c = 0; c < 3u; c++) {
        CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, "slow_nonzero",
              1 << 8, tw + (uint64_t)c * 1000000000ULL, true, NULL, NULL, NULL) == 0u);
    }
    CHECK(tr.total_paced == before_paced);
}

/* --- Section 4: 32 Concurrent Sleepers + Slot Stress ------------------------------------------ */
static void
test_32_concurrent_sleepers(void)
{
    CHECK(VAYU_CALM27_MAX_SLEEPERS == 32u);
    CHECK(VAYU_CALM27_SLOTS == 64u);

    struct vayu_calm27_tracker tr;
    vayu_calm27_tracker_init(&tr);
    uint64_t now = 100ULL * 1000000000ULL;

    /* 32 distinct daemons (mixing fatal signals & non-zero exits) ALL get paced simultaneously! */
    for (uint32_t d = 0; d < 32u; d++) {
        char comm[24];
        snprintf(comm, sizeof(comm), "looper_%02u", d);
        int rv = (d & 1u) ? (78 << 8) : VAYU_SIG_TRAP;
        for (uint32_t c = 0; c < VAYU_CALM27_THRESHOLD - 1u; c++) {
            CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, comm, rv,
                  now + c * 1000000ULL, true, NULL, NULL, NULL) == 0u);
        }
        uint32_t hold = vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, comm, rv,
              now + 5000000ULL, true, NULL, NULL, NULL);
        CHECK(hold == VAYU_CALM27_HOLD_B1_MS);
        tr.active_sleepers++;
    }
    CHECK(tr.active_sleepers == 32u);
    CHECK(tr.total_paced == 32u);
    CHECK(tr.total_nonzero_paced == 16u);
    CHECK(tr.capped_skips == 0u);

    /* 33rd concurrent looper hits VAYU_CALM27_MAX_SLEEPERS (32) and is cleanly capped */
    for (uint32_t c = 0; c < VAYU_CALM27_THRESHOLD; c++) {
        CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, "looper_32", 1 << 8,
              now + 10000000ULL + c, true, NULL, NULL, NULL) == 0u);
    }
    CHECK(tr.capped_skips == 1u);

    /* Once 1 sleeper wakes (active_sleepers 32 -> 31), the 34th looper is paced immediately! */
    tr.active_sleepers--;
    for (uint32_t c = 0; c < VAYU_CALM27_THRESHOLD - 1u; c++) {
        CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, "looper_33", 1 << 8,
              now + 20000000ULL + c, true, NULL, NULL, NULL) == 0u);
    }
    CHECK(vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, "looper_33", 1 << 8,
          now + 20000100ULL, true, NULL, NULL, NULL) == VAYU_CALM27_HOLD_B1_MS);
    CHECK(tr.total_paced == 33u);

    /* Backwards-compatible vayu_calm27_record_exit() wrapper still works identically */
    tr.active_sleepers = 0u;
    for (uint32_t c = 0; c < VAYU_CALM27_THRESHOLD - 1u; c++) {
        CHECK(vayu_calm27_record_exit(&tr, VAYU_CALM27_EXIT_PACE, "compat_sig", VAYU_SIG_ABRT,
              now + 30000000ULL + c, true, NULL) == 0u);
    }
    CHECK(vayu_calm27_record_exit(&tr, VAYU_CALM27_EXIT_PACE, "compat_sig", VAYU_SIG_ABRT,
          now + 30000100ULL, true, NULL) == VAYU_CALM27_HOLD_B1_MS);

    /* 128-daemon slot-eviction stress test under ASan+UBSan */
    for (uint32_t d = 0; d < 128u; d++) {
        char comm[24];
        snprintf(comm, sizeof(comm), "stress_%03u", d);
        for (uint32_t c = 0; c < VAYU_CALM27_THRESHOLD; c++) {
            uint32_t h = vayu_calm27_record_exit_status(&tr, VAYU_CALM27_EXIT_PACE, comm,
                  (d & 1u) ? (1 << 8) : VAYU_SIG_SEGV,
                  now + 100000000ULL + (uint64_t)d * 1000000ULL + c, true, NULL, NULL, NULL);
            CHECK(h == (c + 1u == VAYU_CALM27_THRESHOLD ? VAYU_CALM27_HOLD_B1_MS : 0u));
        }
    }
}

int
main(void)
{
    test_rules_and_protected_safety();
    test_live_plist_and_disabled_merge();
    test_nonzero_exit_pacing();
    test_32_concurrent_sleepers();

    printf("[F42-04 TEST] %llu PASS, %llu FAIL\n",
           (unsigned long long)g_pass, (unsigned long long)g_fail);
    return g_fail == 0 ? 0 : 1;
}
