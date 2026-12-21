/*
 * vayu_launchd_merge_rules.f44.c -- Live pre-launchd /System/Library/xpc/launchd.plist &
 * disabled*.plist (disabled.plist + disabled.501.plist) merger for iOS 27 (Round f44, F44-09).
 *
 * Installed at: /private/bootstrap/bin/vayu_launchd_merge
 * Invoked by:   nbdboot (PID 1) right after kern.hakios_switch_root and BEFORE execve("/sbin/launchd"),
 *               strictly opt-in when rw == 1 && nbdroot_launchd_merge=1.
 *
 * Build (macbuild, arm64e PAC-safe, pac_ret=0):
 *   clang -arch arm64e -fno-ptrauth-returns -O2 -Wall -Wextra -Werror \
 *         -miphoneos-version-min=16.0 -isysroot <iPhoneOS.sdk> \
 *         -framework CoreFoundation \
 *         -I . vayu_launchd_merge_rules.f44.c -o vayu_launchd_merge.f44
 *   codesign -f -s - vayu_launchd_merge.f44
 *
 * SPDX-License-Identifier: MIT
 */
#if defined(__has_feature)
#if __has_feature(ptrauth_returns)
#error "vayu_launchd_merge_rules.f44.c MUST be compiled with -fno-ptrauth-returns"
#endif
#endif

#ifndef VLM_HOST_TEST
#include <CoreFoundation/CoreFoundation.h>
#include <sys/sysctl.h>
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "vayu_launchd_merge_rules.f44.h"

static int g_log_fd = -1;

static void
vlm_log_open(const char *log_path)
{
    if (log_path == NULL || log_path[0] == '\0') return;
    (void)mkdir("/private/var/tmp", 01777);
    g_log_fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
}

static void
vlm_log_close(void)
{
    if (g_log_fd >= 0) {
        (void)fsync(g_log_fd);
        close(g_log_fd);
        g_log_fd = -1;
    }
}

static void vlm_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Detailed per-step log goes to /private/var/tmp/vayu-launchd-merge.log (keeps boot console clean). */
static void
vlm_log(const char *fmt, ...)
{
    char msg[1400];
    char line[1536];
    va_list ap;
    int n, l;

    va_start(ap, fmt);
    n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof(msg)) n = (int)sizeof(msg) - 1;
    l = snprintf(line, sizeof(line), "vayu_launchd_merge.f44: %.*s\n", n, msg);
    if (l <= 0) return;
    if ((size_t)l > sizeof(line)) l = (int)sizeof(line);
    if (g_log_fd >= 0) {
        (void)write(g_log_fd, line, (size_t)l);
    }
}

/* Format and emit the ONE clean boot summary line to both log file and stderr (5140 console). */
static size_t
vlm_format_summary(const struct vlm_run_summary *s, char *buf, size_t buf_sz)
{
    int l;
    if (s == NULL || buf == NULL || buf_sz == 0) return 0u;
    l = snprintf(buf, buf_sz, "vayu_launchd_merge.f44: disabled=%u/%u absent=%u undisabled=%u\n",
                 s->disabled_applied, s->disabled_total, s->disabled_absent, s->undisabled_count);
    if (l <= 0) return 0u;
    return ((size_t)l < buf_sz) ? (size_t)l : (buf_sz - 1u);
}

static void
vlm_emit_summary(const struct vlm_run_summary *s)
{
    char line[256];
    size_t l = vlm_format_summary(s, line, sizeof(line));
    if (l == 0u) return;
    if (g_log_fd >= 0) {
        (void)write(g_log_fd, line, l);
    }
    (void)write(STDERR_FILENO, line, l);
}

static CFStringRef
vlm_cfstr(const char *s)
{
    return CFStringCreateWithCString(kCFAllocatorDefault, s, kCFStringEncodingUTF8);
}

static void
vlm_dict_set_cstr(CFMutableDictionaryRef dict, const char *key, const char *val)
{
    CFStringRef k = vlm_cfstr(key);
    CFStringRef v = vlm_cfstr(val);
    if (k != NULL && v != NULL) {
        CFDictionarySetValue(dict, k, v);
    }
    if (k != NULL) CFRelease(k);
    if (v != NULL) CFRelease(v);
}

static void
vlm_dict_set_bool(CFMutableDictionaryRef dict, const char *key, bool val)
{
    CFStringRef k = vlm_cfstr(key);
    if (k != NULL) {
        CFDictionarySetValue(dict, k, val ? kCFBooleanTrue : kCFBooleanFalse);
        CFRelease(k);
    }
}

/* Set dict[key] = want (CFBoolean). Returns true iff the value was newly added or changed. */
static bool
vlm_dict_ensure_bool(CFMutableDictionaryRef dict, const char *key, bool want)
{
    CFStringRef k = vlm_cfstr(key);
    if (k == NULL) return false;
    CFTypeRef cur = CFDictionaryGetValue(dict, k);
    if (cur != NULL && CFGetTypeID(cur) == CFBooleanGetTypeID()) {
        bool cur_val = (CFBooleanGetValue((CFBooleanRef)cur) != false);
        if (cur_val == want) {
            CFRelease(k);
            return false;
        }
    }
    CFDictionarySetValue(dict, k, want ? kCFBooleanTrue : kCFBooleanFalse);
    CFRelease(k);
    return true;
}

static void
vlm_dict_set_int32(CFMutableDictionaryRef dict, const char *key, int32_t val)
{
    CFStringRef k = vlm_cfstr(key);
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &val);
    if (k != NULL && n != NULL) {
        CFDictionarySetValue(dict, k, n);
    }
    if (k != NULL) CFRelease(k);
    if (n != NULL) CFRelease(n);
}

static bool
vlm_dict_remove_key(CFMutableDictionaryRef dict, const char *key)
{
    CFStringRef k = vlm_cfstr(key);
    bool existed = false;
    if (k != NULL) {
        if (CFDictionaryContainsKey(dict, k)) {
            CFDictionaryRemoveValue(dict, k);
            existed = true;
        }
        CFRelease(k);
    }
    return existed;
}

static uint8_t *
vlm_read_file_all(const char *path, size_t *out_len)
{
    struct stat st;
    int fd;
    uint8_t *buf;
    size_t got = 0;

    if (out_len != NULL) *out_len = 0;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return NULL;
    }
    if (fstat(fd, &st) != 0 || st.st_size < 0 || st.st_size > (off_t)(64 * 1024 * 1024)) {
        close(fd);
        errno = EFBIG;
        return NULL;
    }
    size_t total = (size_t)st.st_size;
    buf = (uint8_t *)malloc(total > 0 ? total : 1u);
    if (buf == NULL) {
        close(fd);
        errno = ENOMEM;
        return NULL;
    }
    while (got < total) {
        ssize_t r = read(fd, buf + got, total - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return NULL;
        }
        if (r == 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (out_len != NULL) *out_len = got;
    return buf;
}

/* Atomic write: write tmp -> fsync -> fchmod(0644) -> close -> rename. */
static int
vlm_write_file_atomic(const char *dst_path, const char *tmp_path, const uint8_t *data, size_t len)
{
    int fd;
    size_t off = 0;

    (void)unlink(tmp_path);
    fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        return -1;
    }
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            close(fd);
            (void)unlink(tmp_path);
            errno = e;
            return -1;
        }
        off += (size_t)w;
    }
    if (fsync(fd) != 0 || fchmod(fd, 0644) != 0) {
        int e = errno;
        close(fd);
        (void)unlink(tmp_path);
        errno = e;
        return -1;
    }
    if (close(fd) != 0) {
        int e = errno;
        (void)unlink(tmp_path);
        errno = e;
        return -1;
    }
    if (rename(tmp_path, dst_path) != 0) {
        int e = errno;
        (void)unlink(tmp_path);
        errno = e;
        return -1;
    }
    return 0;
}

/* Create directory path (single leaf or nested parent dirs) if missing. */
static void
vlm_mkdir_p(const char *dir_path)
{
    char tmp[1024];
    size_t len;

    if (dir_path == NULL || dir_path[0] == '\0') return;
    len = strlen(dir_path);
    if (len >= sizeof(tmp)) return;
    memcpy(tmp, dir_path, len + 1u);
    for (char *p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

/* Step 1: Backup launchd.plist -> launchd.plist.stock once if .stock does not exist. */
static int
vlm_backup_stock_once(const char *plist_path, const char *stock_path)
{
    struct stat st;
    if (stat(stock_path, &st) == 0) {
        vlm_log("step 1: %s already exists (%lld B); keeping original stock backup",
                stock_path, (long long)st.st_size);
        return 0;
    }
    size_t len = 0;
    uint8_t *raw = vlm_read_file_all(plist_path, &len);
    if (raw == NULL || len == 0) {
        vlm_log("step 1: FAILED to read %s for backup: %s", plist_path, strerror(errno));
        free(raw);
        return -1;
    }
    char stock_tmp[1024];
    if (snprintf(stock_tmp, sizeof(stock_tmp), "%s.tmp", stock_path) >= (int)sizeof(stock_tmp)) {
        free(raw);
        errno = ENAMETOOLONG;
        return -1;
    }
    int rc = vlm_write_file_atomic(stock_path, stock_tmp, raw, len);
    free(raw);
    if (rc != 0) {
        vlm_log("step 1: FAILED to save stock backup %s: %s", stock_path, strerror(errno));
        return -1;
    }
    vlm_log("step 1: saved stock backup %s -> %s (%zu B, 0644)", plist_path, stock_path, len);
    return 0;
}

/* Step 3a: Merge com.apple.bluetoothd in-place (preserving MachServices, PublishesEvents, _PanicOnCrash, overlays). */
static void
vlm_merge_bluetoothd(CFMutableDictionaryRef launch_daemons)
{
    CFStringRef bt_key = vlm_cfstr(VLM_BT_RULE.daemon_key);
    if (bt_key == NULL) return;

    CFMutableDictionaryRef bt = NULL;
    bool created_fresh = false;
    CFTypeRef existing = CFDictionaryGetValue(launch_daemons, bt_key);

    if (existing != NULL && CFGetTypeID(existing) == CFDictionaryGetTypeID()) {
        bt = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)existing);
    } else {
        bt = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        created_fresh = true;
    }
    if (bt == NULL) {
        CFRelease(bt_key);
        vlm_log("step 3a: OOM creating bluetoothd dict");
        return;
    }

    if (created_fresh) {
        vlm_dict_set_cstr(bt, "Label", VLM_BT_RULE.label);
        CFMutableArrayRef prog = CFArrayCreateMutable(kCFAllocatorDefault, 1, &kCFTypeArrayCallBacks);
        if (prog != NULL) {
            CFStringRef pstr = vlm_cfstr(VLM_BT_RULE.program);
            if (pstr != NULL) {
                CFArrayAppendValue(prog, pstr);
                CFRelease(pstr);
            }
            CFStringRef pk = vlm_cfstr("ProgramArguments");
            if (pk != NULL) {
                CFDictionarySetValue(bt, pk, prog);
                CFRelease(pk);
            }
            CFRelease(prog);
        }
    }

    /* Core bluetoothd overrides: mobile:mobile (NOT _bluetooth), /dev/null stdio, RunAtLoad+KeepAlive */
    vlm_dict_set_cstr(bt, "UserName", VLM_BT_RULE.username);
    vlm_dict_set_cstr(bt, "GroupName", VLM_BT_RULE.groupname);
    vlm_dict_set_bool(bt, "RunAtLoad", VLM_BT_RULE.run_at_load != 0);
    vlm_dict_set_bool(bt, "KeepAlive", VLM_BT_RULE.keep_alive != 0);
    vlm_dict_set_int32(bt, "ThrottleInterval", VLM_BT_RULE.throttle_interval);
    vlm_dict_set_bool(bt, "EnablePressuredExit", VLM_BT_RULE.enable_pressured_exit != 0);
    vlm_dict_set_cstr(bt, "POSIXSpawnType", VLM_BT_RULE.posix_spawn_type);
    vlm_dict_set_cstr(bt, "StandardOutPath", VLM_BT_RULE.stdout_path);
    vlm_dict_set_cstr(bt, "StandardErrorPath", VLM_BT_RULE.stderr_path);

    /* Remove LaunchEvents, EnableTransactions, Disabled */
    unsigned removed = 0;
    for (size_t i = 0; i < VLM_BT_RULE.n_remove_keys; i++) {
        if (vlm_dict_remove_key(bt, VLM_BT_RULE.remove_keys[i])) removed++;
    }

    /* Merge EnvironmentVariables (preserving existing keys, ensuring BT_BAUDRATE / BT_HCI_TRANSPORT / OS_ACTIVITY) */
    CFStringRef env_key = vlm_cfstr("EnvironmentVariables");
    if (env_key != NULL) {
        CFMutableDictionaryRef env = NULL;
        CFTypeRef cur_env = CFDictionaryGetValue(bt, env_key);
        if (cur_env != NULL && CFGetTypeID(cur_env) == CFDictionaryGetTypeID()) {
            env = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)cur_env);
        } else {
            env = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        }
        if (env != NULL) {
            for (size_t i = 0; i < VLM_BT_RULE.n_env_vars; i++) {
                vlm_dict_set_cstr(env, VLM_BT_RULE.env_vars[i].key, VLM_BT_RULE.env_vars[i].val);
            }
            CFDictionarySetValue(bt, env_key, env);
            CFRelease(env);
        }
        CFRelease(env_key);
    }

    /* Preserve existing MachServices; populate fallback ONLY if absent */
    CFIndex mach_count = 0;
    CFStringRef ms_key = vlm_cfstr("MachServices");
    if (ms_key != NULL) {
        CFTypeRef cur_ms = CFDictionaryGetValue(bt, ms_key);
        if (cur_ms != NULL && CFGetTypeID(cur_ms) == CFDictionaryGetTypeID()) {
            mach_count = CFDictionaryGetCount((CFDictionaryRef)cur_ms);
        } else {
            CFMutableDictionaryRef ms = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
                &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
            if (ms != NULL) {
                for (size_t i = 0; i < sizeof(VLM_BT_FALLBACK_MACH_SERVICES) / sizeof(VLM_BT_FALLBACK_MACH_SERVICES[0]); i++) {
                    vlm_dict_set_bool(ms, VLM_BT_FALLBACK_MACH_SERVICES[i], true);
                }
                mach_count = CFDictionaryGetCount(ms);
                CFDictionarySetValue(bt, ms_key, ms);
                CFRelease(ms);
            }
        }
        CFRelease(ms_key);
    }

    /* Preserve existing PublishesEvents; populate fallback ONLY if absent */
    CFIndex pub_count = 0;
    CFStringRef pe_key = vlm_cfstr("PublishesEvents");
    if (pe_key != NULL) {
        CFTypeRef cur_pe = CFDictionaryGetValue(bt, pe_key);
        if (cur_pe != NULL && CFGetTypeID(cur_pe) == CFArrayGetTypeID()) {
            pub_count = CFArrayGetCount((CFArrayRef)cur_pe);
        } else {
            CFMutableArrayRef pe = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
            if (pe != NULL) {
                for (size_t i = 0; i < sizeof(VLM_BT_FALLBACK_PUBLISHES_EVENTS) / sizeof(VLM_BT_FALLBACK_PUBLISHES_EVENTS[0]); i++) {
                    CFStringRef s = vlm_cfstr(VLM_BT_FALLBACK_PUBLISHES_EVENTS[i]);
                    if (s != NULL) {
                        CFArrayAppendValue(pe, s);
                        CFRelease(s);
                    }
                }
                pub_count = CFArrayGetCount(pe);
                CFDictionarySetValue(bt, pe_key, pe);
                CFRelease(pe);
            }
        }
        CFRelease(pe_key);
    }

    CFDictionarySetValue(launch_daemons, bt_key, bt);
    CFRelease(bt);
    CFRelease(bt_key);
    vlm_log("step 3a: merged com.apple.bluetoothd (created=%d user=%s:%s stdio=%s removed=%u mach=%ld pub=%ld)",
            created_fresh ? 1 : 0, VLM_BT_RULE.username, VLM_BT_RULE.groupname,
            VLM_BT_RULE.stdout_path, removed, (long)mach_count, (long)pub_count);
}

/* Step 3b: Clean com.apple.replayd (remove StandardOutPath, StandardErrorPath, Disabled; preserve overlays). */
static void
vlm_merge_replayd(CFMutableDictionaryRef launch_daemons)
{
    CFStringRef key = vlm_cfstr(VLM_REPLAYD_RULE.daemon_key);
    if (key == NULL) return;

    CFTypeRef existing = CFDictionaryGetValue(launch_daemons, key);
    if (existing == NULL || CFGetTypeID(existing) != CFDictionaryGetTypeID()) {
        CFRelease(key);
        vlm_log("step 3b: %s absent in LaunchDaemons (skipped)", VLM_REPLAYD_RULE.daemon_key);
        return;
    }
    CFMutableDictionaryRef rd = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)existing);
    if (rd == NULL) {
        CFRelease(key);
        return;
    }
    unsigned removed = 0;
    for (size_t i = 0; i < VLM_REPLAYD_RULE.n_remove_keys; i++) {
        if (vlm_dict_remove_key(rd, VLM_REPLAYD_RULE.remove_keys[i])) removed++;
    }
    CFDictionarySetValue(launch_daemons, key, rd);
    CFRelease(rd);
    CFRelease(key);
    vlm_log("step 3b: cleaned com.apple.replayd (removed %u key(s))", removed);
}

static bool
vlm_apply_disable_rule_to_entry(CFMutableDictionaryRef launch_daemons, CFStringRef key,
                                CFDictionaryRef existing, const struct vlm_disable_daemon_config *rule)
{
    if (vlm_is_protected_label(rule->label) || vlm_is_protected_daemon_key(rule->daemon_key)) {
        vlm_log("step 3c: REFUSED to disable protected daemon %s", rule->label);
        return false;
    }
    CFMutableDictionaryRef d = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, existing);
    if (d == NULL) return false;

    vlm_dict_set_bool(d, "Disabled", rule->disabled != 0);
    vlm_dict_set_int32(d, "ThrottleInterval", rule->throttle_interval);
    unsigned removed = 0;
    for (size_t j = 0; j < rule->n_remove_keys; j++) {
        if (vlm_dict_remove_key(d, rule->remove_keys[j])) removed++;
    }
    CFDictionarySetValue(launch_daemons, key, d);
    CFRelease(d);
    vlm_log("step 3c: disabled %s (Disabled=true ThrottleInterval=%d stripped=%u/5)",
            rule->label, rule->throttle_interval, removed);
    return true;
}

/*
 * Step 3c: Disable + throttle all VLM_DISABLE_RULE_COUNT (41) verified non-essential iOS 27
 * crash/jetsam/proactive/AI/analysis/OTA/telemetry/background CPU hogs in launchd.plist
 * (stripping KeepAlive, MachServices, RunAtLoad, LaunchEvents, EnableTransactions). Matches by
 * canonical daemon_key first, with Label scan fallback so alternate plist paths are caught cleanly.
 */
static void
vlm_merge_disabled_daemons(CFMutableDictionaryRef launch_daemons, struct vlm_run_summary *summary)
{
    bool matched[VLM_DISABLE_RULE_COUNT];
    unsigned applied = 0u, absent = 0u;
    memset(matched, 0, sizeof(matched));

    /* Pass 1: Direct lookup by canonical /System/Library/LaunchDaemons/<label>.plist key */
    for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
        const struct vlm_disable_daemon_config *rule = &VLM_DISABLE_RULES[i];
        CFStringRef key = vlm_cfstr(rule->daemon_key);
        if (key == NULL) continue;
        CFTypeRef existing = CFDictionaryGetValue(launch_daemons, key);
        if (existing != NULL && CFGetTypeID(existing) == CFDictionaryGetTypeID()) {
            if (vlm_apply_disable_rule_to_entry(launch_daemons, key, (CFDictionaryRef)existing, rule)) {
                matched[i] = true;
            }
        }
        CFRelease(key);
    }

    /* Pass 2: Label-based fallback for any remaining unmatched rules (e.g. non-standard plist path) */
    bool any_missing = false;
    for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
        if (!matched[i]) {
            any_missing = true;
            break;
        }
    }
    if (any_missing) {
        CFIndex cnt = CFDictionaryGetCount(launch_daemons);
        if (cnt > 0) {
            const void **keys = (const void **)malloc((size_t)cnt * sizeof(void *));
            const void **vals = (const void **)malloc((size_t)cnt * sizeof(void *));
            CFStringRef label_key = vlm_cfstr("Label");
            if (keys != NULL && vals != NULL && label_key != NULL) {
                CFDictionaryGetKeysAndValues(launch_daemons, keys, vals);
                for (CFIndex e = 0; e < cnt; e++) {
                    if (keys[e] == NULL || vals[e] == NULL ||
                        CFGetTypeID(keys[e]) != CFStringGetTypeID() ||
                        CFGetTypeID(vals[e]) != CFDictionaryGetTypeID()) {
                        continue;
                    }
                    CFTypeRef lbl = CFDictionaryGetValue((CFDictionaryRef)vals[e], label_key);
                    if (lbl == NULL || CFGetTypeID(lbl) != CFStringGetTypeID()) continue;
                    char lbuf[160];
                    if (!CFStringGetCString((CFStringRef)lbl, lbuf, sizeof(lbuf), kCFStringEncodingUTF8)) continue;
                    if (vlm_is_protected_label(lbuf)) continue;
                    for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
                        if (!matched[i] && strcmp(lbuf, VLM_DISABLE_RULES[i].label) == 0) {
                            if (vlm_apply_disable_rule_to_entry(launch_daemons, (CFStringRef)keys[e],
                                                                (CFDictionaryRef)vals[e], &VLM_DISABLE_RULES[i])) {
                                matched[i] = true;
                            }
                            break;
                        }
                    }
                }
            }
            if (label_key != NULL) CFRelease(label_key);
            free(keys);
            free(vals);
        }
    }

    for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
        if (matched[i]) {
            applied++;
        } else {
            absent++;
            vlm_log("step 3c: %s absent in launchd.plist (will still disable in disabled*.plist)",
                    VLM_DISABLE_RULES[i].label);
        }
    }
    if (summary != NULL) {
        summary->disabled_applied = applied;
        summary->disabled_total = VLM_DISABLE_RULE_COUNT;
        summary->disabled_absent = absent;
    }
}

/* Step 3d: Purge any dead com.hakios.vayu-bt-kick (/bin/launchctl) job. */
static void
vlm_purge_dead_jobs(CFMutableDictionaryRef launch_daemons)
{
    unsigned purged = 0;

    for (size_t i = 0; i < sizeof(VLM_PURGE_DAEMON_KEYS) / sizeof(VLM_PURGE_DAEMON_KEYS[0]); i++) {
        if (vlm_dict_remove_key(launch_daemons, VLM_PURGE_DAEMON_KEYS[i])) {
            purged++;
        }
    }

    /* Also scan by Label in case it was inserted under a different path key */
    CFIndex cnt = CFDictionaryGetCount(launch_daemons);
    if (cnt > 0) {
        const void **keys = (const void **)malloc((size_t)cnt * sizeof(void *));
        const void **vals = (const void **)malloc((size_t)cnt * sizeof(void *));
        CFMutableArrayRef to_remove = CFArrayCreateMutable(kCFAllocatorDefault, 0, &kCFTypeArrayCallBacks);
        CFStringRef label_key = vlm_cfstr("Label");

        if (keys != NULL && vals != NULL && to_remove != NULL && label_key != NULL) {
            CFDictionaryGetKeysAndValues(launch_daemons, keys, vals);
            for (CFIndex i = 0; i < cnt; i++) {
                if (vals[i] == NULL || CFGetTypeID(vals[i]) != CFDictionaryGetTypeID()) continue;
                CFTypeRef lbl = CFDictionaryGetValue((CFDictionaryRef)vals[i], label_key);
                if (lbl == NULL || CFGetTypeID(lbl) != CFStringGetTypeID()) continue;
                char buf[128];
                if (!CFStringGetCString((CFStringRef)lbl, buf, sizeof(buf), kCFStringEncodingUTF8)) continue;
                for (size_t p = 0; p < sizeof(VLM_PURGE_LABELS) / sizeof(VLM_PURGE_LABELS[0]); p++) {
                    if (strcmp(buf, VLM_PURGE_LABELS[p]) == 0) {
                        CFArrayAppendValue(to_remove, keys[i]);
                        break;
                    }
                }
            }
            CFIndex rc = CFArrayGetCount(to_remove);
            for (CFIndex i = 0; i < rc; i++) {
                CFDictionaryRemoveValue(launch_daemons, CFArrayGetValueAtIndex(to_remove, i));
                purged++;
            }
        }
        if (label_key != NULL) CFRelease(label_key);
        if (to_remove != NULL) CFRelease(to_remove);
        free(keys);
        free(vals);
    }
    vlm_log("step 3d: purged %u dead com.hakios.vayu-bt-kick job(s)", purged);
}

/* Step 2 + 3 + 4: Read actual launchd.plist (ZERO .base check), merge targeted entries, write atomically. */
static int
vlm_process_launchd_plist(const char *plist_path, const char *stock_path, const char *tmp_path,
                          struct vlm_run_summary *summary)
{
    if (vlm_backup_stock_once(plist_path, stock_path) != 0) {
        return -1;
    }

    size_t raw_len = 0;
    uint8_t *raw = vlm_read_file_all(plist_path, &raw_len);
    if (raw == NULL || raw_len == 0) {
        vlm_log("step 2: FAILED to read %s: %s", plist_path, strerror(errno));
        free(raw);
        return -1;
    }

    CFDataRef in_data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, raw, (CFIndex)raw_len, kCFAllocatorNull);
    if (in_data == NULL) {
        free(raw);
        vlm_log("step 2: OOM creating CFData");
        return -1;
    }

    CFPropertyListFormat fmt = kCFPropertyListBinaryFormat_v1_0;
    CFErrorRef err = NULL;
    CFPropertyListRef plist = CFPropertyListCreateWithData(
        kCFAllocatorDefault, in_data, kCFPropertyListMutableContainersAndLeaves, &fmt, &err);
    CFRelease(in_data);
    free(raw);

    if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        vlm_log("step 2: FAILED to parse %s as CFDictionary plist", plist_path);
        if (err != NULL) CFRelease(err);
        if (plist != NULL) CFRelease(plist);
        return -1;
    }
    if (err != NULL) CFRelease(err);

    CFMutableDictionaryRef root = (CFMutableDictionaryRef)plist;
    CFStringRef ld_key = vlm_cfstr("LaunchDaemons");
    CFTypeRef ld_val = (ld_key != NULL) ? CFDictionaryGetValue(root, ld_key) : NULL;
    if (ld_key == NULL || ld_val == NULL || CFGetTypeID(ld_val) != CFDictionaryGetTypeID()) {
        vlm_log("step 2: %s missing LaunchDaemons dictionary", plist_path);
        if (ld_key != NULL) CFRelease(ld_key);
        CFRelease(root);
        return -1;
    }

    CFMutableDictionaryRef launch_daemons = CFDictionaryCreateMutableCopy(
        kCFAllocatorDefault, 0, (CFDictionaryRef)ld_val);
    if (launch_daemons == NULL) {
        CFRelease(ld_key);
        CFRelease(root);
        return -1;
    }

    CFIndex total_before = CFDictionaryGetCount(launch_daemons);
    vlm_log("step 2: parsed %s (%zu B, fmt=%ld, %ld LaunchDaemons; ZERO .base check)",
            plist_path, raw_len, (long)fmt, (long)total_before);

    /* Step 3: Targeted merges only (preserves all overlays & protected daemons verbatim) */
    vlm_merge_bluetoothd(launch_daemons);
    vlm_merge_replayd(launch_daemons);
    vlm_merge_disabled_daemons(launch_daemons, summary);
    vlm_purge_dead_jobs(launch_daemons);

    CFIndex total_after = CFDictionaryGetCount(launch_daemons);
    CFDictionarySetValue(root, ld_key, launch_daemons);
    CFRelease(launch_daemons);
    CFRelease(ld_key);

    /* Step 4: Serialize and atomic write (.tmp -> fsync -> fchmod 0644 -> rename) */
    CFPropertyListFormat out_fmt = (fmt == kCFPropertyListXMLFormat_v1_0)
        ? kCFPropertyListXMLFormat_v1_0 : kCFPropertyListBinaryFormat_v1_0;
    CFErrorRef werr = NULL;
    CFDataRef out_data = CFPropertyListCreateData(kCFAllocatorDefault, root, out_fmt, 0, &werr);
    CFRelease(root);

    if (out_data == NULL) {
        vlm_log("step 4: FAILED to serialize merged launchd.plist");
        if (werr != NULL) CFRelease(werr);
        return -1;
    }
    if (werr != NULL) CFRelease(werr);

    const uint8_t *out_bytes = CFDataGetBytePtr(out_data);
    size_t out_len = (size_t)CFDataGetLength(out_data);
    int wrc = vlm_write_file_atomic(plist_path, tmp_path, out_bytes, out_len);
    CFRelease(out_data);
    if (wrc != 0) {
        vlm_log("step 4: FAILED atomic write %s -> %s: %s", tmp_path, plist_path, strerror(errno));
        return -1;
    }
    vlm_log("step 4: atomically wrote %s (%zu B, 0644, daemons %ld -> %ld)",
            plist_path, out_len, (long)total_before, (long)total_after);
    return 0;
}

/*
 * Step 5: Update a disabled*.plist file via CoreFoundation BEFORE PID 1 launchd boots:
 *   - Sets <key>label</key><true/> for every non-protected daemon in VLM_DISABLE_RULES (41)
 *   - Sets <key>label</key><false/> for all VLM_UNDISABLE_COUNT (7) essential labels
 *   - Preserves all unrelated keys in the plist
 *   - If create_if_missing == true and the file does not exist yet, creates a fresh XML plist
 *   - Atomically writes only when modified or newly created (strictly idempotent on 2nd run)
 */
static int
vlm_update_disabled_file(const char *path, bool create_if_missing)
{
    CFMutableDictionaryRef dict = NULL;
    CFPropertyListFormat fmt = kCFPropertyListXMLFormat_v1_0;
    bool newly_created = false;

    size_t raw_len = 0;
    uint8_t *raw = vlm_read_file_all(path, &raw_len);
    if (raw == NULL || raw_len == 0) {
        int saved_err = errno;
        free(raw);
        if (!create_if_missing) {
            vlm_log("step 5: skip unreadable/empty %s (%s)", path, strerror(saved_err));
            return 0;
        }
        dict = CFDictionaryCreateMutable(kCFAllocatorDefault, 0,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (dict == NULL) {
            vlm_log("step 5: OOM creating fresh dict for %s", path);
            return -1;
        }
        newly_created = true;
    } else {
        CFDataRef in_data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, raw, (CFIndex)raw_len, kCFAllocatorNull);
        if (in_data == NULL) {
            free(raw);
            return -1;
        }
        CFErrorRef err = NULL;
        CFPropertyListRef plist = CFPropertyListCreateWithData(
            kCFAllocatorDefault, in_data, kCFPropertyListMutableContainersAndLeaves, &fmt, &err);
        CFRelease(in_data);
        free(raw);

        if (plist == NULL || CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
            vlm_log("step 5: %s is not a CFDictionary plist (left untouched)", path);
            if (err != NULL) CFRelease(err);
            if (plist != NULL) CFRelease(plist);
            return 0;
        }
        if (err != NULL) CFRelease(err);
        dict = (CFMutableDictionaryRef)plist;
    }

    unsigned disabled_changed = 0;
    unsigned enabled_changed = 0;

    /* 1. Mark every proven non-essential crash/jetsam/CPU-hog daemon <true/> (disabled) */
    for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
        const char *lbl = VLM_DISABLE_RULES[i].label;
        if (vlm_is_protected_label(lbl)) {
            vlm_log("step 5: REFUSED to disable protected label %s in %s", lbl, path);
            continue;
        }
        if (vlm_dict_ensure_bool(dict, lbl, true)) {
            disabled_changed++;
        }
    }

    /* 2. Strictly enforce all VLM_UNDISABLE_COUNT (7) essential daemons <false/> (enabled) */
    for (size_t i = 0; i < VLM_UNDISABLE_COUNT; i++) {
        if (vlm_dict_ensure_bool(dict, VLM_UNDISABLE_LABELS[i], false)) {
            enabled_changed++;
        }
    }

    if (!newly_created && disabled_changed == 0 && enabled_changed == 0) {
        CFRelease(dict);
        vlm_log("step 5: %s already up-to-date (0 changes)", path);
        return 0;
    }

    CFPropertyListFormat out_fmt = (fmt == kCFPropertyListBinaryFormat_v1_0)
        ? kCFPropertyListBinaryFormat_v1_0 : kCFPropertyListXMLFormat_v1_0;
    CFErrorRef werr = NULL;
    CFDataRef out_data = CFPropertyListCreateData(kCFAllocatorDefault, dict, out_fmt, 0, &werr);
    CFRelease(dict);
    if (out_data == NULL) {
        vlm_log("step 5: FAILED to serialize %s", path);
        if (werr != NULL) CFRelease(werr);
        return -1;
    }
    if (werr != NULL) CFRelease(werr);

    char tmp_path[1024];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >= (int)sizeof(tmp_path)) {
        CFRelease(out_data);
        return -1;
    }
    int wrc = vlm_write_file_atomic(path, tmp_path, CFDataGetBytePtr(out_data), (size_t)CFDataGetLength(out_data));
    CFRelease(out_data);
    if (wrc != 0) {
        vlm_log("step 5: FAILED atomic write %s: %s", path, strerror(errno));
        return -1;
    }
    vlm_log("step 5: atomically updated %s (created=%d disabled_set=%u enabled_set=%u, 0644)",
            path, newly_created ? 1 : 0, disabled_changed, enabled_changed);
    return 1;
}

static int
vlm_update_disabled_dir(const char *dir_path, struct vlm_run_summary *summary)
{
    unsigned scanned = 0, updated = 0;
    int rc_any_err = 0;

    /* Ensure /private/var/db/com.apple.xpc.launchd exists so both required plists can be written */
    vlm_mkdir_p(dir_path);

    /* 1. Always update BOTH disabled.plist AND disabled.501.plist (creating if absent) */
    for (size_t i = 0; i < sizeof(VLM_REQUIRED_DISABLED_PLISTS) / sizeof(VLM_REQUIRED_DISABLED_PLISTS[0]); i++) {
        char full[1024];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, VLM_REQUIRED_DISABLED_PLISTS[i]) >= (int)sizeof(full)) {
            rc_any_err = -1;
            continue;
        }
        scanned++;
        int rc = vlm_update_disabled_file(full, true);
        if (rc > 0) updated++;
        else if (rc < 0) rc_any_err = -1;
    }

    /* 2. Also update any additional existing disabled.<uid>.plist files in the directory */
    DIR *d = opendir(dir_path);
    if (d == NULL) {
        vlm_log("step 5: %s unreadable (%s) after required update", dir_path, strerror(errno));
        if (summary != NULL && rc_any_err == 0) {
            summary->undisabled_count = VLM_UNDISABLE_COUNT;
        }
        return rc_any_err;
    }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!vlm_is_disabled_plist_name(de->d_name)) continue;
        if (strcmp(de->d_name, VLM_DISABLED_SYS_NAME) == 0 ||
            strcmp(de->d_name, VLM_DISABLED_501_NAME) == 0) {
            continue; /* already processed above */
        }
        char full[1024];
        if (snprintf(full, sizeof(full), "%s/%s", dir_path, de->d_name) >= (int)sizeof(full)) continue;
        scanned++;
        int rc = vlm_update_disabled_file(full, false);
        if (rc > 0) updated++;
        else if (rc < 0) rc_any_err = -1;
    }
    closedir(d);
    if (summary != NULL && rc_any_err == 0) {
        summary->undisabled_count = VLM_UNDISABLE_COUNT;
    }
    vlm_log("step 5: disabled*.plist sync done in %s (processed=%u updated=%u)", dir_path, scanned, updated);
    return rc_any_err;
}

#ifndef VLM_HOST_TEST_NO_MAIN
static bool
vlm_check_bootarg(void)
{
    char args[VLM_BOOTARGS_MAX];
    size_t len = sizeof(args) - 1u;

    memset(args, 0, sizeof(args));
    if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {
        vlm_log("sysctlbyname(kern.bootargs) failed: %s", strerror(errno));
        return false;
    }
    args[len < sizeof(args) ? len : sizeof(args) - 1u] = '\0';
    return vlm_bootarg_enabled(args);
}

int
main(int argc, char **argv)
{
    const char *plist_path = VLM_LAUNCHD_PLIST;
    const char *stock_path = VLM_LAUNCHD_STOCK;
    const char *tmp_path = VLM_LAUNCHD_TMP;
    const char *disabled_dir = VLM_DISABLED_DIR;
    const char *log_path = VLM_LOG_PATH;
    bool force = false;
    struct vlm_run_summary summary;

    memset(&summary, 0, sizeof(summary));
    summary.disabled_total = VLM_DISABLE_RULE_COUNT;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--force") == 0) {
            force = true;
        } else if (strcmp(argv[i], "--launchd-plist") == 0 && i + 1 < argc) {
            plist_path = argv[++i];
        } else if (strcmp(argv[i], "--stock-plist") == 0 && i + 1 < argc) {
            stock_path = argv[++i];
        } else if (strcmp(argv[i], "--tmp-plist") == 0 && i + 1 < argc) {
            tmp_path = argv[++i];
        } else if (strcmp(argv[i], "--disabled-dir") == 0 && i + 1 < argc) {
            disabled_dir = argv[++i];
        } else if (strcmp(argv[i], "--log-path") == 0 && i + 1 < argc) {
            log_path = argv[++i];
        }
    }

    vlm_log_open(log_path);
    vlm_log("start f44-09 (pid=%d uid=%u euid=%u)", (int)getpid(), (unsigned)getuid(), (unsigned)geteuid());

    unsigned rerr = vlm_validate_rules();
    if (rerr != 0u) {
        vlm_log("INTERNAL ERROR: rule self-validation failed (mask=0x%x)", rerr);
        vlm_log_close();
        return 2;
    }

    if (!force && !vlm_check_bootarg()) {
        vlm_log("disabled: boot-arg %s=1 not set (strict opt-in; exiting 0)", VLM_BOOTARG_KEY);
        vlm_log_close();
        return 0;
    }

    int rc1 = vlm_process_launchd_plist(plist_path, stock_path, tmp_path, &summary);
    int rc2 = vlm_update_disabled_dir(disabled_dir, &summary);

    /* Emit ONE clean boot summary line to stderr (5140 console) + log file */
    vlm_emit_summary(&summary);
    vlm_log("done (launchd_plist_rc=%d disabled_dir_rc=%d)", rc1, rc2);
    vlm_log_close();
    return (rc1 == 0 && rc2 == 0) ? 0 : 1;
}
#endif /* VLM_HOST_TEST_NO_MAIN */
