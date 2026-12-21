/*
 * vayu_launchd_merge_rules.f44.h -- Pure C11 declarative rules & invariants for
 * vayu_launchd_merge.f44 (Round f44, Track F44-09: iOS 27 launchd PID 1 CPU < 25% +
 * App Store / Camera / Hotspot / AirDrop / ReplayKit daemon protection).
 *
 * Single source of truth shared between:
 *   - vayu_launchd_merge_rules.f44.c (arm64e -fno-ptrauth-returns CoreFoundation pre-PID-1 merger)
 *   - test_f44_09.c (Linux C11 ASan + UBSan test suite)
 *
 * Key Round f44-09 additions over f43-04:
 *   1. Expands VLM_DISABLE_RULES from 35 -> 41 verified non-essential iOS 27 background CPU hogs
 *      spotted live in i27-f43 ps aux:
 *        - com.apple.fitcored         (Fitness+ / workout telemetry)
 *        - com.apple.audioaccessoryd  (AirPods/Beats companion accessory manager; core audio uses
 *                                      mediaserverd/audiomxd/coreaudiod; core BT uses bluetoothd)
 *        - com.apple.homed            (HomeKit smart-home daemon)
 *        - com.apple.biomed           (Biome ML event stream; distinct from Touch ID biometrickitd/vayu_biod)
 *        - com.apple.cloudd           (CloudKit background sync; distinct from App Store appstored/itunesstored)
 *        - com.apple.modelmanagerd    (Apple Intelligence on-device foundation model manager)
 *   2. Verifies strict disjointness of all 41 disabled daemons from VLM_UNDISABLE_LABELS[7] and
 *      VLM_PROTECTED_COMMS (SpringBoard, Wi-Fi, BT, AirDrop, Hotspot, Camera, Touch ID, Cellular,
 *      App Store, ReplayKit, VideoToolbox).
 *   3. Emits ONE clean boot summary line:
 *        vayu_launchd_merge.f44: disabled=X/Y absent=Z undisabled=U
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_LAUNCHD_MERGE_RULES_F44_H
#define VAYU_LAUNCHD_MERGE_RULES_F44_H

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

/* Un-disabled labels strictly forced to <false/> (enabled) in disabled*.plist */
#define VLM_LABEL_BLUETOOTHD              "com.apple.bluetoothd"
#define VLM_LABEL_REPLAYD                 "com.apple.replayd"
/* F42_09_AIRDROP_LABELS + F43_04_HOTSPOT_LABELS */
#define VLM_LABEL_SHARINGD                "com.apple.sharingd"
#define VLM_LABEL_RAPPORTD                "com.apple.rapportd"
#define VLM_LABEL_MDNSRESPONDER           "com.apple.mDNSResponder.reloaded"
#define VLM_LABEL_BOOTPD                  "com.apple.bootpd"
#define VLM_LABEL_MOBILE_INTERNET_SHARING "com.apple.MobileInternetSharing"
#define VLM_LABEL_DEAD_BT_KICK            "com.hakios.vayu-bt-kick"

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

struct vlm_run_summary {
    unsigned disabled_applied;
    unsigned disabled_total;
    unsigned disabled_absent;
    unsigned undisabled_count;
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
 * Strip ALL 5 activation/respawn triggers from every disabled daemon in
 * /System/Library/xpc/launchd.plist.
 */
static const char *const VLM_DISABLE_REMOVE_KEYS[5] = {
    "KeepAlive",
    "MachServices",
    "RunAtLoad",
    "LaunchEvents",
    "EnableTransactions"
};

#define VLM_DISABLE_RULE_COUNT 41u

/*
 * F44-09 verified non-essential iOS 27 crash/jetsam/proactive/AI/analysis/OTA/telemetry/
 * background CPU-hog daemons (16 from F42-04 + 19 from F43-04 + 6 live i27-f43 CPU hogs).
 * Strictly disjoint from all protected core/UI/App Store/Camera/Touch ID/Hotspot/AirDrop/
 * media/ReplayKit/Cellular/USB daemons.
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
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    /* F43-04 additions (verified non-essential iOS 27 loopers) */
    { "com.apple.coreduetd",
      "/System/Library/LaunchDaemons/com.apple.coreduetd.plist",
      "coreduetd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.proactived",
      "/System/Library/LaunchDaemons/com.apple.proactived.plist",
      "proactived",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.intelligenceplatformd",
      "/System/Library/LaunchDaemons/com.apple.intelligenceplatformd.plist",
      "intelligenceplat",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.biomeagent",
      "/System/Library/LaunchDaemons/com.apple.biomeagent.plist",
      "biomeagent",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.photoanalysisd",
      "/System/Library/LaunchDaemons/com.apple.photoanalysisd.plist",
      "photoanalysisd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.mediaanalysisd",
      "/System/Library/LaunchDaemons/com.apple.mediaanalysisd.plist",
      "mediaanalysisd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.assistantd",
      "/System/Library/LaunchDaemons/com.apple.assistantd.plist",
      "assistantd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.tipsd",
      "/System/Library/LaunchDaemons/com.apple.tipsd.plist",
      "tipsd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.spotlightknowledged",
      "/System/Library/LaunchDaemons/com.apple.spotlightknowledged.plist",
      "spotlightknowled",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.prngseedd",
      "/System/Library/LaunchDaemons/com.apple.prngseedd.plist",
      "prngseedd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.aned",
      "/System/Library/LaunchDaemons/com.apple.aned.plist",
      "aned",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.accessibility.axassetsd",
      "/System/Library/LaunchDaemons/com.apple.accessibility.axassetsd.plist",
      "axassetsd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.osanalytics.osanalyticshelper",
      "/System/Library/LaunchDaemons/com.apple.osanalytics.osanalyticshelper.plist",
      "osanalyticshelpe",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.osanalytics.osanalyticshelper.agent",
      "/System/Library/LaunchDaemons/com.apple.osanalytics.osanalyticshelper.agent.plist",
      "osanalyticshelpe",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.mobile.softwareupdated",
      "/System/Library/LaunchDaemons/com.apple.mobile.softwareupdated.plist",
      "softwareupdated",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.softwareupdateservicesd",
      "/System/Library/LaunchDaemons/com.apple.softwareupdateservicesd.plist",
      "softwareupdatese",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.OTATaskingAgent",
      "/System/Library/LaunchDaemons/com.apple.OTATaskingAgent.plist",
      "OTATaskingAgent",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.OTACrashCopier",
      "/System/Library/LaunchDaemons/com.apple.OTACrashCopier.plist",
      "OTACrashCopier",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.watchdogd",
      "/System/Library/LaunchDaemons/com.apple.watchdogd.plist",
      "watchdogd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    /* F44-09 additions: final 6 non-essential iOS 27 background CPU hogs spotted in i27-f43 ps aux */
    { "com.apple.fitcored",
      "/System/Library/LaunchDaemons/com.apple.fitcored.plist",
      "fitcored",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.audioaccessoryd",
      "/System/Library/LaunchDaemons/com.apple.audioaccessoryd.plist",
      "audioaccessoryd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.homed",
      "/System/Library/LaunchDaemons/com.apple.homed.plist",
      "homed",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.biomed",
      "/System/Library/LaunchDaemons/com.apple.biomed.plist",
      "biomed",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.cloudd",
      "/System/Library/LaunchDaemons/com.apple.cloudd.plist",
      "cloudd",
      1, VLM_DISABLE_THROTTLE, VLM_DISABLE_REMOVE_KEYS, 5u },
    { "com.apple.modelmanagerd",
      "/System/Library/LaunchDaemons/com.apple.modelmanagerd.plist",
      "modelmanagerd",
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
 * Labels explicitly forced to <false/> (enabled) in disabled.plist and
 * disabled.501.plist BEFORE PID 1 launchd boots.
 */
#define VLM_UNDISABLE_COUNT     7u

static const char *const VLM_UNDISABLE_LABELS[VLM_UNDISABLE_COUNT] = {
    VLM_LABEL_BLUETOOTHD,
    VLM_LABEL_REPLAYD,
    VLM_LABEL_SHARINGD,
    VLM_LABEL_RAPPORTD,
    VLM_LABEL_MDNSRESPONDER,
    VLM_LABEL_BOOTPD,
    VLM_LABEL_MOBILE_INTERNET_SHARING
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
 * Protected core, UI, App Store, Camera, Touch ID, Hotspot, AirDrop, media, connectivity,
 * overlay, and USB daemons that MUST NEVER be disabled, stripped, or throttled.
 * Strictly synchronized with vayu_calm27_is_protected() in vayu_i27_perf_sleep_logic.h.
 */
static const char *const VLM_PROTECTED_COMMS[] = {
    /* Core OS / UI / Settings */
    "launchd", "SpringBoard", "backboardd", "Preferences", "sweetd",
    "WindowServer", "PosterBoard", "cfprefsd", "runningboardd",
    "assertiond", "usernoted", "chronod", "iconservicesagen",
    "WidgetRenderer_D", "securityd", "keybagd", "lsd", "installd",
    "mobileassetd", "sh", "bash", "zsh",
    /* Media / Camera / ReplayKit / VideoToolbox */
    "mediaserverd", "mediaplaybackd", "audiomxd", "coreaudiod",
    "cameracaptured", "videocodecd", "VTEncoderXPCServ", "VTDecoderXPCServ",
    "assetsd", "photolibraryd", "replayd", "ReplayKitAngel",
    "vayu_screenrec", "Camera", "Photos",
    /* App Store / Apple ID / FairPlay / Activation */
    "AppStore", "appstored", "itunesstored", "amsaccountsd", "storekitd",
    "sapd", "sapd.real", "akd", "fairplayd.H2", "mobileactivationd",
    /* Touch ID / Cellular / Stability shims */
    "biometrickitd", "vayu_biod", "CommCenter", "ctshimd", "apphangd",
    /* Connectivity / Hotspot / AirDrop / USB / NFC / IR */
    "bluetoothd", "wifid", "mDNSResponder", "configd", "nfcd",
    "sharingd", "rapportd", "bootpd", "MobileInternetSharing",
    "lockdownd", "vayu_lockdown_br", "vayu_lockdown_bridge", "afcd", "usbmuxd",
    "MobileSafari", "MiRemote", "vayu_irsend"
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
 * Check whether a launchd job label (e.g. "com.apple.bluetoothd", "com.apple.fairplayd.H2",
 * "com.apple.mDNSResponder.reloaded", "com.hakios.sweetd", "com.apple.WidgetRenderer_Default")
 * corresponds to a protected daemon or an explicitly un-disabled label.
 */
static inline bool
vlm_is_protected_label(const char *label)
{
    const char *tail;
    const char *stripped;
    if (label == NULL || label[0] == '\0') {
        return true;
    }
    if (strstr(label, "WidgetRenderer") != NULL) {
        return true;
    }
    if (vlm_str_array_has(VLM_UNDISABLE_LABELS, VLM_UNDISABLE_COUNT, label)) {
        return true;
    }
    if (vlm_is_protected_comm(label)) {
        return true;
    }
    /* Strip standard reverse-DNS prefix so multi-dot names (fairplayd.H2, sapd.real,
     * mDNSResponder.reloaded) match cleanly. */
    stripped = label;
    if (strncmp(stripped, "com.apple.", 10u) == 0) {
        stripped += 10u;
    } else if (strncmp(stripped, "com.hakios.", 11u) == 0) {
        stripped += 11u;
    }
    if (stripped != label && stripped[0] != '\0') {
        const char *dot;
        if (vlm_is_protected_comm(stripped)) {
            return true;
        }
        dot = strchr(stripped, '.');
        if (dot != NULL && dot > stripped) {
            char first_seg[64];
            size_t slen = (size_t)(dot - stripped);
            if (slen < sizeof(first_seg)) {
                memcpy(first_seg, stripped, slen);
                first_seg[slen] = '\0';
                if (vlm_is_protected_comm(first_seg)) {
                    return true;
                }
            }
        }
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
 * Verify all Round f44-09 launchd merge rule invariants. Returns 0 on success, or non-zero bitmask.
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
    /* 7. All 41 disabled rules valid, strip all 5 keys, ZERO bogus .appex, ZERO protected/undisable overlap */
    {
        static const char *const must_disable[] = {
            "com.apple.fileindexerd", "com.apple.linkd", "com.apple.icloudmailagent",
            "com.apple.duetexpertd", "com.apple.suggestd", "com.apple.proactiveeventtrackerd",
            "com.apple.siriknowledged", "com.apple.parsec-fbf", "com.apple.triald",
            "com.apple.terminusd", "com.apple.aonsensed", "com.apple.deviceaccessd",
            "com.apple.IOMFB_FDR_Loader", "com.apple.ReportCrash",
            "com.apple.ReportCrash.Root", "com.apple.ReportCrashService",
            "com.apple.coreduetd", "com.apple.proactived", "com.apple.intelligenceplatformd",
            "com.apple.biomeagent", "com.apple.photoanalysisd", "com.apple.mediaanalysisd",
            "com.apple.assistantd", "com.apple.tipsd", "com.apple.spotlightknowledged",
            /* F44-09 final 6 CPU hogs */
            "com.apple.fitcored", "com.apple.audioaccessoryd", "com.apple.homed",
            "com.apple.biomed", "com.apple.cloudd", "com.apple.modelmanagerd"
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
            /* Reject duplicate labels inside VLM_DISABLE_RULES */
            for (size_t j = i + 1u; j < VLM_DISABLE_RULE_COUNT; j++) {
                if (strcmp(d->label, VLM_DISABLE_RULES[j].label) == 0) {
                    err |= VLM_ERR_DISABLE;
                }
            }
            /* Reject the 2 bogus .appex widget entries from f41 */
            if (strstr(d->daemon_key, "PodcastsWidget") != NULL ||
                strstr(d->daemon_key, "BooksWidgetExtension") != NULL ||
                strstr(d->daemon_key, ".appex") != NULL) {
                err |= VLM_ERR_FORBIDDEN;
            }
            /* Strict disjointness with protected daemons and ALL VLM_UNDISABLE_COUNT labels */
            if (vlm_is_protected_label(d->label) ||
                vlm_is_protected_daemon_key(d->daemon_key) ||
                vlm_is_protected_comm(d->comm_prefix) ||
                vlm_str_array_has(VLM_UNDISABLE_LABELS, VLM_UNDISABLE_COUNT, d->label)) {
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
    /* 9. All VLM_UNDISABLE_COUNT (7) essential labels forced enabled before PID 1 launchd */
    if ((sizeof(VLM_UNDISABLE_LABELS) / sizeof(VLM_UNDISABLE_LABELS[0])) != VLM_UNDISABLE_COUNT ||
        !vlm_str_array_has(VLM_UNDISABLE_LABELS, VLM_UNDISABLE_COUNT, VLM_LABEL_BLUETOOTHD) ||
        !vlm_str_array_has(VLM_UNDISABLE_LABELS, VLM_UNDISABLE_COUNT, VLM_LABEL_REPLAYD) ||
        !vlm_str_array_has(VLM_UNDISABLE_LABELS, VLM_UNDISABLE_COUNT, VLM_LABEL_SHARINGD) ||
        !vlm_str_array_has(VLM_UNDISABLE_LABELS, VLM_UNDISABLE_COUNT, VLM_LABEL_RAPPORTD) ||
        !vlm_str_array_has(VLM_UNDISABLE_LABELS, VLM_UNDISABLE_COUNT, VLM_LABEL_MDNSRESPONDER) ||
        !vlm_str_array_has(VLM_UNDISABLE_LABELS, VLM_UNDISABLE_COUNT, VLM_LABEL_BOOTPD) ||
        !vlm_str_array_has(VLM_UNDISABLE_LABELS, VLM_UNDISABLE_COUNT, VLM_LABEL_MOBILE_INTERNET_SHARING)) {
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

#endif /* VAYU_LAUNCHD_MERGE_RULES_F44_H */
