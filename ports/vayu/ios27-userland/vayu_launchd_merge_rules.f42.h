/*
 * vayu_launchd_merge_rules.f42.h -- Pure C11 declarative rules & invariants for
 * vayu_launchd_merge (Round f42, Track F42-04: iOS 27 launchd PID 1 CPU killer).
 *
 * Single source of truth shared between:
 *   - vayu_launchd_merge.f42.c (arm64e CoreFoundation pre-PID-1 merger)
 *   - test_f42_04.c (Linux C11 ASan + UBSan test suite)
 *
 * Key Round f42-04 fixes over f40/f41:
 *   1. Removes 2 bogus .appex paths from VLM_DISABLE_RULES (PodcastsWidget, BooksWidgetExtension)
 *      that did not exist under /System/Library/LaunchDaemons/ and were silently skipped.
 *   2. Keeps the 9 proven dead background loopers and adds the 7 verified iOS 27 crash/jetsam/
 *      amplification loopers:
 *        - com.apple.terminusd (repeating SIGTRAP at dsc 0x293444828)
 *        - com.apple.aonsensed (6 MB jetsam kill-respawn loop ~57x)
 *        - com.apple.deviceaccessd (6 MB jetsam kill-respawn loop)
 *        - com.apple.IOMFB_FDR_Loader (repeating failure on vayu)
 *        - com.apple.ReportCrash / com.apple.ReportCrash.Root / com.apple.ReportCrashService
 *          (21x spawn amplification per crash storm)
 *   3. Strips ALL 5 respawn/activation keys from disabled daemons in launchd.plist:
 *      KeepAlive, MachServices, RunAtLoad, LaunchEvents, EnableTransactions
 *      (in addition to Disabled=true and ThrottleInterval=300).
 *   4. Writes <key>label</key><true/> into BOTH:
 *        - /private/var/db/com.apple.xpc.launchd/disabled.plist
 *        - /private/var/db/com.apple.xpc.launchd/disabled.501.plist
 *      while strictly setting com.apple.bluetoothd and com.apple.replayd to <false/> (enabled).
 *   5. Preserves bluetoothd as mobile:mobile, replayd clean, all libprefs27.dylib /
 *      libwall27.dylib / libhakios-replay.dylib overlays, and NEVER touches any protected daemon.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_LAUNCHD_MERGE_RULES_F42_H
#define VAYU_LAUNCHD_MERGE_RULES_F42_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Canonical paths */
#define VLM_LAUNCHD_PLIST       "/System/Library/xpc/launchd.plist"
#define VLM_LAUNCHD_STOCK       "/System/Library/xpc/launchd.plist.stock"
#define VLM_LAUNCHD_TMP         "/System/Library/xpc/launchd.plist.tmp"
#define VLM_DISABLED_DIR        "/private/var/db/com.apple.xpc.launchd"
#define VLM_DISABLED_SYS_NAME   "disabled.plist"
#define VLM_DISABLED_501_NAME   "disabled.501.plist"
#define VLM_LOG_PATH            "/private/var/tmp/vayu-launchd-merge.log"
#define VLM_BOOTARG_KEY         "nbdroot_launchd_merge"
#define VLM_BOOTARGS_MAX        8192u

/* LaunchDaemons dictionary keys inside /System/Library/xpc/launchd.plist */
#define VLM_KEY_BLUETOOTHD      "/System/Library/LaunchDaemons/com.apple.bluetoothd.plist"
#define VLM_KEY_REPLAYD         "/System/Library/LaunchDaemons/com.apple.replayd.plist"
#define VLM_KEY_FILEINDEXERD    "/System/Library/LaunchDaemons/com.apple.fileindexerd.plist"
#define VLM_KEY_LINKD           "/System/Library/LaunchDaemons/com.apple.linkd.plist"
#define VLM_KEY_DEAD_BT_KICK    "/System/Library/LaunchDaemons/com.hakios.vayu-bt-kick.plist"

#define VLM_LABEL_BLUETOOTHD    "com.apple.bluetoothd"
#define VLM_LABEL_REPLAYD       "com.apple.replayd"
#define VLM_LABEL_DEAD_BT_KICK  "com.hakios.vayu-bt-kick"

#define VLM_BT_PROGRAM          "/usr/sbin/bluetoothd"
#define VLM_BT_USERNAME         "mobile"
#define VLM_BT_GROUPNAME        "mobile"
#define VLM_BT_SPAWN_TYPE       "Interactive"
#define VLM_BT_STDOUT           "/dev/null"
#define VLM_BT_STDERR           "/dev/null"
#define VLM_BT_THROTTLE_SEC     5
#define VLM_DISABLE_THROTTLE    300
#define VLM_COMM_MAX            16u

struct vlm_kv {
    const char *key;
    const char *val;
};

struct vlm_bt_config {
    const char          *daemon_key;
    const char          *label;
    const char          *program;
    const char          *username;
    const char          *groupname;
    int                  run_at_load;
    int                  keep_alive;
    int                  throttle_interval;
    int                  enable_pressured_exit;
    const char          *posix_spawn_type;
    const char          *stdout_path;
    const char          *stderr_path;
    const char *const   *remove_keys;
    size_t               n_remove_keys;
    const struct vlm_kv *env_vars;
    size_t               n_env_vars;
    int                  preserve_mach_services;
    int                  preserve_publishes_events;
    int                  preserve_panic_on_crash_rename;
};

struct vlm_replayd_config {
    const char        *daemon_key;
    const char *const *remove_keys;
    size_t             n_remove_keys;
};

struct vlm_disable_daemon_config {
    const char        *label;
    const char        *daemon_key;
    const char        *comm_prefix;
    int                disabled;
    int                throttle_interval;
    const char *const *remove_keys;
    size_t             n_remove_keys;
};

static const char *const VLM_BT_REMOVE_KEYS[3] = {
    "LaunchEvents",
    "EnableTransactions",
    "Disabled"
};

static const struct vlm_kv VLM_BT_ENV_VARS[3] = {
    { "BT_BAUDRATE",                "115200" },
    { "BT_HCI_TRANSPORT",           "H4:POSIX:com.vayu.bt.uart,115200" },
    { "OS_ACTIVITY_ENABLE_DYNAMIC", "1" }
};

/* Fallback MachServices/PublishesEvents used ONLY if bluetoothd entry was completely absent. */
static const char *const VLM_BT_FALLBACK_MACH_SERVICES[15] = {
    "com.apple.BTAudioHALPlugin.xpc",
    "com.apple.ExposureNotification",
    "com.apple.ULLAConcierge.xpc.diagnostics",
    "com.apple.bluetooth.BTPacketLogger",
    "com.apple.bluetooth.BTPacketLogger.ios",
    "com.apple.bluetooth.cloudkit.xpc",
    "com.apple.bluetooth.xpc",
    "com.apple.server.bluetooth",
    "com.apple.server.bluetooth.bbprovider.xpc",
    "com.apple.server.bluetooth.classic.xpc",
    "com.apple.server.bluetooth.general.xpc",
    "com.apple.server.bluetooth.le.att.xpc",
    "com.apple.server.bluetooth.le.pipe.xpc",
    "com.apple.usernotifications.delegate.com.apple.ExposureNotification.UserNotification",
    "com.apple.wirelessproxd"
};

static const char *const VLM_BT_FALLBACK_PUBLISHES_EVENTS[3] = {
    "com.apple.bluetooth.connections",
    "com.apple.bluetooth.discovery",
    "com.apple.bluetooth.scalablePipe"
};

static const struct vlm_bt_config VLM_BT_RULE = {
    .daemon_key                     = VLM_KEY_BLUETOOTHD,
    .label                          = VLM_LABEL_BLUETOOTHD,
    .program                        = VLM_BT_PROGRAM,
    .username                       = VLM_BT_USERNAME,
    .groupname                      = VLM_BT_GROUPNAME,
    .run_at_load                    = 1,
    .keep_alive                     = 1,
    .throttle_interval              = VLM_BT_THROTTLE_SEC,
    .enable_pressured_exit          = 0,
    .posix_spawn_type               = VLM_BT_SPAWN_TYPE,
    .stdout_path                    = VLM_BT_STDOUT,
    .stderr_path                    = VLM_BT_STDERR,
    .remove_keys                    = VLM_BT_REMOVE_KEYS,
    .n_remove_keys                  = 3u,
    .env_vars                       = VLM_BT_ENV_VARS,
    .n_env_vars                     = 3u,
    .preserve_mach_services         = 1,
    .preserve_publishes_events      = 1,
    .preserve_panic_on_crash_rename = 1
};

static const char *const VLM_REPLAYD_REMOVE_KEYS[3] = {
    "StandardOutPath",
    "StandardErrorPath",
    "Disabled"
};

static const struct vlm_replayd_config VLM_REPLAYD_RULE = {
    .daemon_key    = VLM_KEY_REPLAYD,
    .remove_keys   = VLM_REPLAYD_REMOVE_KEYS,
    .n_remove_keys = 3u
};

/*
 * F42-04: Strip ALL 5 activation/respawn triggers from every disabled daemon in
 * /System/Library/xpc/launchd.plist (f40 only stripped KeepAlive + MachServices,
 * leaving RunAtLoad, LaunchEvents, and EnableTransactions triggering respawns!).
 */
static const char *const VLM_DISABLE_REMOVE_KEYS[5] = {
    "KeepAlive",
    "MachServices",
    "RunAtLoad",
    "LaunchEvents",
    "EnableTransactions"
};

#define VLM_DISABLE_RULE_COUNT 16u

/*
 * F42-04 verified iOS 27 non-essential crash/jetsam/amplification loopers:
 *   - 9 valid background loopers retained from f41 (2 bogus .appex entries removed)
 *   - 4 newly proven vayu crash/jetsam loopers (terminusd, aonsensed, deviceaccessd, IOMFB_FDR_Loader)
 *   - 3 ReportCrash spawn-amplification daemons (21x spawn storm per crash)
 * Strictly disjoint from all protected core/UI/media/USB/network daemons.
 */
static const struct vlm_disable_daemon_config VLM_DISABLE_RULES[VLM_DISABLE_RULE_COUNT] = {
    { "com.apple.fileindexerd",
      VLM_KEY_FILEINDEXERD,
      "fileindexerd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.linkd",
      VLM_KEY_LINKD,
      "linkd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.icloudmailagent",
      "/System/Library/LaunchDaemons/com.apple.icloudmailagent.plist",
      "icloudmailagent",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.duetexpertd",
      "/System/Library/LaunchDaemons/com.apple.duetexpertd.plist",
      "duetexpertd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.suggestd",
      "/System/Library/LaunchDaemons/com.apple.suggestd.plist",
      "suggestd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.proactiveeventtrackerd",
      "/System/Library/LaunchDaemons/com.apple.proactiveeventtrackerd.plist",
      "proactiveeventtr",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.siriknowledged",
      "/System/Library/LaunchDaemons/com.apple.siriknowledged.plist",
      "siriknowledged",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.parsec-fbf",
      "/System/Library/LaunchDaemons/com.apple.parsec-fbf.plist",
      "parsec-fbf",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.triald",
      "/System/Library/LaunchDaemons/com.apple.triald.plist",
      "triald",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.terminusd",
      "/System/Library/LaunchDaemons/com.apple.terminusd.plist",
      "terminusd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.aonsensed",
      "/System/Library/LaunchDaemons/com.apple.aonsensed.plist",
      "aonsensed",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.deviceaccessd",
      "/System/Library/LaunchDaemons/com.apple.deviceaccessd.plist",
      "deviceaccessd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.IOMFB_FDR_Loader",
      "/System/Library/LaunchDaemons/com.apple.IOMFB_FDR_Loader.plist",
      "IOMFB_FDR_Loader",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.ReportCrash",
      "/System/Library/LaunchDaemons/com.apple.ReportCrash.plist",
      "ReportCrash",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.ReportCrash.Root",
      "/System/Library/LaunchDaemons/com.apple.ReportCrash.Root.plist",
      "ReportCrash",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.ReportCrashService",
      "/System/Library/LaunchDaemons/com.apple.ReportCrashService.plist",
      "ReportCrashServi",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u }
};

/* Dead jobs that MUST be purged from LaunchDaemons */
static const char *const VLM_PURGE_DAEMON_KEYS[1] = {
    VLM_KEY_DEAD_BT_KICK
};

static const char *const VLM_PURGE_LABELS[1] = {
    VLM_LABEL_DEAD_BT_KICK
};

/*
 * Labels explicitly forced to <false/> (enabled) in disabled.plist and disabled.501.plist
 * BEFORE PID 1 launchd boots.
 */
static const char *const VLM_UNDISABLE_LABELS[2] = {
    VLM_LABEL_BLUETOOTHD,
    VLM_LABEL_REPLAYD
};

/*
 * Required disabled plist targets in /private/var/db/com.apple.xpc.launchd/ that MUST
 * always be updated (created if absent) before PID 1 launchd boots.
 */
static const char *const VLM_REQUIRED_DISABLED_PLISTS[2] = {
    VLM_DISABLED_SYS_NAME,
    VLM_DISABLED_501_NAME
};

/*
 * Protected core, UI, media, connectivity, overlay, and USB daemons that MUST NEVER be
 * disabled, stripped, or throttled (includes all 38 f41 protected daemons + F42-04 core set).
 */
static const char *const VLM_PROTECTED_COMMS[] = {
    "launchd", "SpringBoard", "backboardd", "Preferences", "sweetd",
    "mediaserverd", "audiomxd", "bluetoothd", "wifid", "securityd",
    "lsd", "installd", "MobileSafari", "AppStore", "Camera", "Photos",
    "MiRemote", "vayu_irsend", "sh", "bash", "zsh", "cfprefsd",
    "runningboardd", "assertiond", "usernoted", "chronod", "WindowServer",
    "iconservicesagen", "WidgetRenderer_D", "mDNSResponder", "configd",
    "nfcd", "sharingd", "CommCenter", "coreaudiod", "biometrickitd",
    "replayd", "mobileassetd",
    /* Additional core/media/USB/overlay daemons explicitly protected in F42-04 */
    "ReplayKitAngel", "vayu_lockdown_br", "vayu_lockdown_bridge",
    "rapportd", "mediaplaybackd", "videocodecd", "assetsd",
    "photolibraryd", "lockdownd", "afcd", "usbmuxd",
    "PosterBoard", "keybagd", "vayu_screenrec",
    "VTEncoderXPCServ", "VTDecoderXPCServ"
};

/* =========================================================================
 * Pure C11 helpers (boot-arg opt-in, disabled*.plist filename matcher,
 * protected-daemon guards, and declarative rule self-validator)
 * ========================================================================= */

static inline bool
vlm_bootarg_enabled(const char *bootargs)
{
    const char *p, *end;
    const size_t klen = sizeof(VLM_BOOTARG_KEY) - 1u;

    if (bootargs == NULL) return false;
    for (p = bootargs; *p != '\0'; p = end) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p == '\0') break;
        for (end = p; *end != '\0' && *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n'; end++) {}
        size_t tlen = (size_t)(end - p);
        if (tlen == klen + 2u && memcmp(p, VLM_BOOTARG_KEY, klen) == 0 &&
            p[klen] == '=' && p[klen + 1u] == '1') {
            return true;
        }
    }
    return false;
}

/* Match "disabled.plist" and "disabled.<digits>.plist" (strict, rejects .tmp / non-numeric). */
static inline bool
vlm_is_disabled_plist_name(const char *name)
{
    size_t len;

    if (name == NULL) return false;
    if (strcmp(name, "disabled.plist") == 0) return true;
    if (strncmp(name, "disabled.", 9u) != 0) return false;
    len = strlen(name);
    /* minimum: "disabled.0.plist" -> 16 chars */
    if (len < 16u || strcmp(name + len - 6u, ".plist") != 0) return false;
    for (size_t i = 9u; i < len - 6u; i++) {
        if (name[i] < '0' || name[i] > '9') return false;
    }
    return true;
}

static inline bool
vlm_str_array_has(const char *const *arr, size_t n, const char *want)
{
    if (want == NULL) return false;
    for (size_t i = 0; i < n; i++) {
        if (arr[i] != NULL && strcmp(arr[i], want) == 0) return true;
    }
    return false;
}

static inline bool
vlm_is_protected_comm(const char *comm)
{
    if (comm == NULL || comm[0] == '\0') {
        return true;
    }
    if (strncmp(comm, "WidgetRenderer", 14u) == 0) {
        return true;
    }
    for (size_t i = 0; i < sizeof(VLM_PROTECTED_COMMS) / sizeof(VLM_PROTECTED_COMMS[0]); i++) {
        if (strncmp(comm, VLM_PROTECTED_COMMS[i], VLM_COMM_MAX) == 0) {
            return true;
        }
    }
    return false;
}

/*
 * Check whether a launchd job label (e.g. "com.apple.bluetoothd", "com.hakios.sweetd",
 * "com.apple.WidgetRenderer_Default") corresponds to a protected daemon.
 */
static inline bool
vlm_is_protected_label(const char *label)
{
    const char *tail;
    if (label == NULL || label[0] == '\0') {
        return true;
    }
    if (strstr(label, "WidgetRenderer") != NULL) {
        return true;
    }
    if (vlm_is_protected_comm(label)) {
        return true;
    }
    tail = strrchr(label, '.');
    if (tail != NULL && tail[1] != '\0') {
        if (vlm_is_protected_comm(tail + 1)) {
            return true;
        }
        /* Handle hyphenated custom labels such as com.hakios.vayu-lockdown-bridge */
        if (strstr(tail + 1, "lockdown-bridge") != NULL ||
            strstr(tail + 1, "lockdown_bridge") != NULL) {
            return true;
        }
    }
    return false;
}

static inline bool
vlm_is_protected_daemon_key(const char *daemon_key)
{
    const char *base;
    char buf[128];
    size_t len;

    if (daemon_key == NULL || daemon_key[0] == '\0') {
        return true;
    }
    base = strrchr(daemon_key, '/');
    base = (base != NULL && base[1] != '\0') ? (base + 1) : daemon_key;
    len = strlen(base);
    if (len >= 6u && strcmp(base + len - 6u, ".plist") == 0) {
        len -= 6u;
    }
    if (len >= sizeof(buf)) {
        len = sizeof(buf) - 1u;
    }
    memcpy(buf, base, len);
    buf[len] = '\0';
    return vlm_is_protected_label(buf);
}

enum vlm_rule_err {
    VLM_ERR_BT_USER      = 1u << 0,
    VLM_ERR_BT_GROUP     = 1u << 1,
    VLM_ERR_BT_STDIO     = 1u << 2,
    VLM_ERR_BT_FLAGS     = 1u << 3,
    VLM_ERR_BT_ENV       = 1u << 4,
    VLM_ERR_BT_REMOVE    = 1u << 5,
    VLM_ERR_REPLAYD      = 1u << 6,
    VLM_ERR_DISABLE      = 1u << 7,
    VLM_ERR_PURGE        = 1u << 8,
    VLM_ERR_UNDISABLE    = 1u << 9,
    VLM_ERR_FORBIDDEN    = 1u << 10,
    VLM_ERR_PROTECTED    = 1u << 11
};

/*
 * Verify all Round f42-04 launchd merge rule invariants. Returns 0 on success, or non-zero bitmask.
 */
static inline unsigned
vlm_validate_rules(void)
{
    unsigned err = 0u;

    /* 1. bluetoothd user/group MUST be mobile:mobile, NEVER _bluetooth */
    if (VLM_BT_RULE.username == NULL || strcmp(VLM_BT_RULE.username, "mobile") != 0 ||
        strcmp(VLM_BT_RULE.username, "_bluetooth") == 0) {
        err |= VLM_ERR_BT_USER;
    }
    if (VLM_BT_RULE.groupname == NULL || strcmp(VLM_BT_RULE.groupname, "mobile") != 0 ||
        strcmp(VLM_BT_RULE.groupname, "_bluetooth") == 0) {
        err |= VLM_ERR_BT_GROUP;
    }
    /* 2. stdio MUST be /dev/null (NEVER /dev/console) */
    if (VLM_BT_RULE.stdout_path == NULL || strcmp(VLM_BT_RULE.stdout_path, "/dev/null") != 0 ||
        VLM_BT_RULE.stderr_path == NULL || strcmp(VLM_BT_RULE.stderr_path, "/dev/null") != 0) {
        err |= VLM_ERR_BT_STDIO;
    }
    /* 3. RunAtLoad, KeepAlive, ThrottleInterval=5, EnablePressuredExit=false, POSIXSpawnType=Interactive */
    if (VLM_BT_RULE.run_at_load != 1 || VLM_BT_RULE.keep_alive != 1 ||
        VLM_BT_RULE.throttle_interval != 5 || VLM_BT_RULE.enable_pressured_exit != 0 ||
        VLM_BT_RULE.posix_spawn_type == NULL ||
        strcmp(VLM_BT_RULE.posix_spawn_type, "Interactive") != 0 ||
        VLM_BT_RULE.preserve_mach_services != 1 ||
        VLM_BT_RULE.preserve_publishes_events != 1) {
        err |= VLM_ERR_BT_FLAGS;
    }
    /* 4. Required bluetoothd env vars */
    {
        bool has_baud = false, has_tr = false, has_act = false;
        for (size_t i = 0; i < VLM_BT_RULE.n_env_vars; i++) {
            const struct vlm_kv *kv = &VLM_BT_RULE.env_vars[i];
            if (strcmp(kv->key, "BT_BAUDRATE") == 0 && strcmp(kv->val, "115200") == 0) has_baud = true;
            if (strcmp(kv->key, "BT_HCI_TRANSPORT") == 0 &&
                strcmp(kv->val, "H4:POSIX:com.vayu.bt.uart,115200") == 0) has_tr = true;
            if (strcmp(kv->key, "OS_ACTIVITY_ENABLE_DYNAMIC") == 0 && strcmp(kv->val, "1") == 0) has_act = true;
            if (strstr(kv->val, "/bin/launchctl") != NULL) err |= VLM_ERR_FORBIDDEN;
        }
        if (!has_baud || !has_tr || !has_act) err |= VLM_ERR_BT_ENV;
    }
    /* 5. bluetoothd removed keys */
    if (!vlm_str_array_has(VLM_BT_RULE.remove_keys, VLM_BT_RULE.n_remove_keys, "LaunchEvents") ||
        !vlm_str_array_has(VLM_BT_RULE.remove_keys, VLM_BT_RULE.n_remove_keys, "EnableTransactions") ||
        !vlm_str_array_has(VLM_BT_RULE.remove_keys, VLM_BT_RULE.n_remove_keys, "Disabled")) {
        err |= VLM_ERR_BT_REMOVE;
    }
    /* 6. replayd removed keys */
    if (strcmp(VLM_REPLAYD_RULE.daemon_key, VLM_KEY_REPLAYD) != 0 ||
        !vlm_str_array_has(VLM_REPLAYD_RULE.remove_keys, VLM_REPLAYD_RULE.n_remove_keys, "StandardOutPath") ||
        !vlm_str_array_has(VLM_REPLAYD_RULE.remove_keys, VLM_REPLAYD_RULE.n_remove_keys, "StandardErrorPath") ||
        !vlm_str_array_has(VLM_REPLAYD_RULE.remove_keys, VLM_REPLAYD_RULE.n_remove_keys, "Disabled")) {
        err |= VLM_ERR_REPLAYD;
    }
    /* 7. All 16 disabled rules valid, strip all 5 keys, ZERO bogus .appex, ZERO protected overlap */
    {
        static const char *const must_disable[] = {
            "com.apple.fileindexerd", "com.apple.linkd", "com.apple.icloudmailagent",
            "com.apple.duetexpertd", "com.apple.suggestd", "com.apple.proactiveeventtrackerd",
            "com.apple.siriknowledged", "com.apple.parsec-fbf", "com.apple.triald",
            "com.apple.terminusd", "com.apple.aonsensed", "com.apple.deviceaccessd",
            "com.apple.IOMFB_FDR_Loader", "com.apple.ReportCrash",
            "com.apple.ReportCrash.Root", "com.apple.ReportCrashService"
        };
        for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
            const struct vlm_disable_daemon_config *d = &VLM_DISABLE_RULES[i];
            if (d->label == NULL || d->daemon_key == NULL || d->comm_prefix == NULL ||
                d->disabled != 1 || d->throttle_interval != 300 ||
                !vlm_str_array_has(d->remove_keys, d->n_remove_keys, "KeepAlive") ||
                !vlm_str_array_has(d->remove_keys, d->n_remove_keys, "MachServices") ||
                !vlm_str_array_has(d->remove_keys, d->n_remove_keys, "RunAtLoad") ||
                !vlm_str_array_has(d->remove_keys, d->n_remove_keys, "LaunchEvents") ||
                !vlm_str_array_has(d->remove_keys, d->n_remove_keys, "EnableTransactions")) {
                err |= VLM_ERR_DISABLE;
            }
            /* Reject the 2 bogus .appex widget entries from f41 */
            if (strstr(d->daemon_key, "PodcastsWidget") != NULL ||
                strstr(d->daemon_key, "BooksWidgetExtension") != NULL ||
                strstr(d->daemon_key, ".appex") != NULL) {
                err |= VLM_ERR_FORBIDDEN;
            }
            /* Strict disjointness with protected daemons and un-disabled list */
            if (vlm_is_protected_label(d->label) ||
                vlm_is_protected_daemon_key(d->daemon_key) ||
                vlm_is_protected_comm(d->comm_prefix) ||
                vlm_str_array_has(VLM_UNDISABLE_LABELS, 2u, d->label)) {
                err |= VLM_ERR_PROTECTED;
            }
        }
        for (size_t m = 0; m < sizeof(must_disable) / sizeof(must_disable[0]); m++) {
            bool found = false;
            for (size_t i = 0; i < VLM_DISABLE_RULE_COUNT; i++) {
                if (strcmp(VLM_DISABLE_RULES[i].label, must_disable[m]) == 0) {
                    found = true;
                    break;
                }
            }
            if (!found) err |= VLM_ERR_DISABLE;
        }
    }
    /* 8. Dead com.hakios.vayu-bt-kick purge present */
    if (!vlm_str_array_has(VLM_PURGE_DAEMON_KEYS, 1u, VLM_KEY_DEAD_BT_KICK) ||
        !vlm_str_array_has(VLM_PURGE_LABELS, 1u, VLM_LABEL_DEAD_BT_KICK)) {
        err |= VLM_ERR_PURGE;
    }
    /* 9. bluetoothd and replayd un-disabled before PID 1 launchd */
    if (!vlm_str_array_has(VLM_UNDISABLE_LABELS, 2u, VLM_LABEL_BLUETOOTHD) ||
        !vlm_str_array_has(VLM_UNDISABLE_LABELS, 2u, VLM_LABEL_REPLAYD)) {
        err |= VLM_ERR_UNDISABLE;
    }
    /* 10. Program must NEVER be /bin/launchctl */
    if (VLM_BT_RULE.program == NULL || strcmp(VLM_BT_RULE.program, "/usr/sbin/bluetoothd") != 0 ||
        strstr(VLM_BT_RULE.program, "launchctl") != NULL) {
        err |= VLM_ERR_FORBIDDEN;
    }
    /* 11. Fallback MachServices (15) and PublishesEvents (3) must all be non-empty */
    for (size_t i = 0; i < sizeof(VLM_BT_FALLBACK_MACH_SERVICES) / sizeof(VLM_BT_FALLBACK_MACH_SERVICES[0]); i++) {
        if (VLM_BT_FALLBACK_MACH_SERVICES[i] == NULL || VLM_BT_FALLBACK_MACH_SERVICES[i][0] == '\0') {
            err |= VLM_ERR_BT_FLAGS;
        }
    }
    for (size_t i = 0; i < sizeof(VLM_BT_FALLBACK_PUBLISHES_EVENTS) / sizeof(VLM_BT_FALLBACK_PUBLISHES_EVENTS[0]); i++) {
        if (VLM_BT_FALLBACK_PUBLISHES_EVENTS[i] == NULL || VLM_BT_FALLBACK_PUBLISHES_EVENTS[i][0] == '\0') {
            err |= VLM_ERR_BT_FLAGS;
        }
    }
    return err;
}

#endif /* VAYU_LAUNCHD_MERGE_RULES_F42_H */
