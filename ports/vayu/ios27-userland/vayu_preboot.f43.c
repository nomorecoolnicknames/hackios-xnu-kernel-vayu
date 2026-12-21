/*
 * vayu_preboot.f43.c -- libvayu-preboot.dylib (f43): millisecond-0 RAM-COW pre-boot installer.
 *
 * Injected into keybagd,backboardd,SpringBoard via sweetinject.  A constructor runs before main()
 * of the first root process (keybagd or backboardd), stages everything synchronously under
 * flock(/tmp/.vayu_preboot.lock), and writes /tmp/.vayu_preboot.done; concurrent processes block
 * on the lock briefly and then see .done.
 *
 * Pure POSIX + zlib (no external deps).  All actions are RAM-COW writes only:
 *   - preserves sweetd=1 spawning of /private/bootstrap/bin/sweetd (uid==0, atomic /tmp/.sweetd_started)
 *   - only stages when boot args have the exact token vayu_preboot=1 (default OFF)
 *   - Action A: /private/bootstrap/lib/HakiosMetal.f33(.gz) -> /System/Library/Extensions/
 *               HakiosMetal.bundle/HakiosMetal (atomic .new + fsync + rename, 0755)
 *   - Action B: sticky 01777 shader cache dirs + unpack metal-cache VMC1 .gz into /private/var/db/
 *               hakios-metal-cache (0644, chown 0:0)
 *   - Action C: Control Center ModuleConfiguration.plist gains
 *               com.apple.replaykit.controlcenter.screencapture (idempotent XML merge, 0644, 501:501)
 *   - Action D / D-f39: bluetoothd un-disable + runtime permissions
 *   - Action E: ReplayKit dir, AboutSettings.bundle, wallpaper handling
 *   - Action f38/f43 sapd + dirs: exact token-boundary last-wins parser accepting sapd=2 OR
 *               vayu_sapd27=1 OR vayu_i27_f38=1 (sapd=0 wins if later!), redirecting sapd
 *               stdout/stderr to /private/var/tmp/sapd.log and logging PID or exact errno
 *   - Action RUCA (F43-05): strictly opt-in veim_merge_ruca_only() into kern.exec_inject ONLY
 *               when vayu_ruca_scoped=2 (or 1) with token-boundary last-wins parsing, strictly
 *               limited to MobileSafari/SafariViewService/WebKit.Networking/nsurlsessiond/Sileo/
 *               ruca_selftest (NEVER trustd/securityd/launchd/SpringBoard/backboardd, NEVER
 *               .mobileconfig/TrustStore.sqlite3/trustd/Keychains), respecting 4095 B cap and
 *               preserving existing libprefs27/libwall27/libhakios-replay entries
 *   - Action F: MiRemote.app staging with F42_09_PREBOOT_MIREMOTE_CLEAN_CS (_CodeSignature purge)
 */
#define _GNU_SOURCE 1
#define _DARWIN_C_SOURCE 1

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

#include "vayu_preboot_logic.h"
#include "vayu_bt27_f39_logic.h" /* M05_F39_PREBOOT_INC */
#include <pwd.h>
#include "vayu_poster27.h"
#include "vayu_exec_inject_merge.f43.h" /* F43_05_PREBOOT_VEIM_INC */
#include "vayu_preboot_f43_logic.h"     /* F43_05_PREBOOT_LOGIC_INC */

#define PREBOOT_LOCK_PATH   "/tmp/.vayu_preboot.lock"
#define PREBOOT_DONE_PATH   "/tmp/.vayu_preboot.done"
#define SWEETD_MARKER_PATH  "/tmp/.sweetd_started"
#define SWEETD_BIN_PATH     "/private/bootstrap/bin/sweetd"

#define METAL_F33_GZ        "/private/bootstrap/lib/HakiosMetal.f33.gz"
#define METAL_F33_RAW       "/private/bootstrap/lib/HakiosMetal.f33"
#define METAL_DEST          "/System/Library/Extensions/HakiosMetal.bundle/HakiosMetal"
#define METAL_CACHE_DB      "/private/var/db/hakios-metal-cache"
#define METAL_CACHE_TMP     "/private/var/tmp/hakios-metal-cache"
#define METAL_CACHE_ARCHIVE "/private/bootstrap/share/metal-cache.tar.gz"
#define METAL_CACHE_ARCHIVE2 "/private/bootstrap/share/metal-cache.vmc.gz"
#define CC_DIR              "/private/var/mobile/Library/ControlCenter"
#define CC_PLIST            "/private/var/mobile/Library/ControlCenter/ModuleConfiguration.plist"
#define CC_CONTROLS_PLIST   "/private/var/mobile/Library/ControlCenter/ControlsIconState.plist"
#define CC_CONTROLS_SEED    "/private/bootstrap/share/ControlsIconState.f33.plist"
#define LAUNCHD_DISABLED    "/private/var/db/com.apple.xpc.launchd/disabled.plist"
#define REPLAYKIT_DIR       "/private/var/mobile/Library/ReplayKit"
#define POSTER_STORE_DIR    "/private/var/mobile/Library/Application Support/PRBPosterExtensionDataStore"
#define POSTER_STORE_EXTS   "/private/var/mobile/Library/Application Support/PRBPosterExtensionDataStore/61/Extensions"
#define POSTER_PREF1        "/private/var/mobile/Library/Preferences/com.apple.PosterBoard.plist"
#define POSTER_PREF2        "/private/var/mobile/Library/Preferences/com.apple.PosterBoardServices.plist"
#define DEFAULT_WP_PLIST    "/Library/Wallpaper/DefaultWallpapers~iphone.plist"
#define ABOUT_BUNDLE_SEED   "/private/bootstrap/share/AboutSettings.vmc.gz"
#define ABOUT_BUNDLE_DIR    "/System/Library/PreferenceBundles/AboutSettings.bundle"
#define ABOUT_BUNDLE_BIN    "/System/Library/PreferenceBundles/AboutSettings.bundle/AboutSettings"
#define MIREMOTE_SEED       "/private/bootstrap/share/MiRemote.vmc.gz"
#define MIREMOTE_APP_DIR    "/Applications/MiRemote.app"
#define MIREMOTE_APP_BIN    "/Applications/MiRemote.app/MiRemote"
#define INSTALLD_LAST_BUILD "/private/var/installd/Library/MobileInstallation/LastBuildInfo.plist"
#define INSTALLD_MIGRATION  "/private/var/installd/Library/MobileInstallation/MigrationInfo.plist"

static int g_console_fd = -1;

static void preboot_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void preboot_log(const char *fmt, ...)
{
    char msg[1400];
    char line[1536];
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof(msg)) n = (int)sizeof(msg) - 1;
    int l = snprintf(line, sizeof(line), "vayu-preboot: %.*s\n", n, msg);
    if (l <= 0) return;
    if ((size_t)l > sizeof(line)) l = (int)sizeof(line);
    if (g_console_fd < 0) {
        g_console_fd = open("/dev/console", O_WRONLY | O_APPEND | O_CLOEXEC);
        if (g_console_fd < 0) g_console_fd = STDERR_FILENO;
    }
    int fd = g_console_fd >= 0 ? g_console_fd : STDERR_FILENO;
    (void)!write(fd, line, (size_t)l);
}

static void preboot_read_bootargs(char *buf, size_t room)
{
    if (buf == NULL || room == 0) return;
    buf[0] = '\0';
#ifdef __APPLE__
    size_t size = room;
    if (sysctlbyname("kern.bootargs", buf, &size, NULL, 0) != 0) {
        buf[0] = '\0';
        return;
    }
    buf[room - 1] = '\0';
#else
    const char *env = getenv("VAYU_PREBOOT_BOOTARGS");
    if (env != NULL) {
        snprintf(buf, room, "%s", env);
        return;
    }
    FILE *f = fopen("/proc/cmdline", "r");
    if (f != NULL) {
        if (fgets(buf, (int)room, f) == NULL) buf[0] = '\0';
        fclose(f);
        buf[strcspn(buf, "\r\n")] = '\0';
    }
#endif
}

/* sweetd=1 compatibility replacement for sb.dylib: atomic marker, only uid 0. */
static void preboot_maybe_spawn_sweetd(const char *bootargs)
{
    if (!vmc_bootarg_on(bootargs, "sweetd")) return;
    if (geteuid() != 0) {
        preboot_log("sweetd=1 requested but uid=%u (not root): not spawning sweetd", (unsigned)geteuid());
        return;
    }
    int mfd = open(SWEETD_MARKER_PATH, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (mfd < 0) {
        if (errno == EEXIST) return; /* already started */
        preboot_log("sweetd=1: cannot create %s: %s", SWEETD_MARKER_PATH, strerror(errno));
        return;
    }
    if (access(SWEETD_BIN_PATH, X_OK) != 0) {
        preboot_log("sweetd=1: %s is not executable: %s", SWEETD_BIN_PATH, strerror(errno));
        close(mfd);
        unlink(SWEETD_MARKER_PATH);
        return;
    }
    pid_t pid = fork();
    if (pid < 0) {
        preboot_log("sweetd=1: fork failed: %s", strerror(errno));
        close(mfd);
        unlink(SWEETD_MARKER_PATH);
        return;
    }
    if (pid == 0) {
        (void)setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
            if (devnull > 2) close(devnull);
        }
        execl(SWEETD_BIN_PATH, "sweetd", (char *)NULL);
        _exit(127);
    }
    char pidbuf[32];
    int pn = snprintf(pidbuf, sizeof(pidbuf), "%ld\n", (long)pid);
    if (pn > 0) (void)!write(mfd, pidbuf, (size_t)pn);
    close(mfd);
    preboot_log("sweetd=1: spawned %s (pid %ld)", SWEETD_BIN_PATH, (long)pid);
}

static void preboot_mkdir_chmod(const char *path, mode_t mode)
{
    if (mkdir(path, mode) != 0 && errno != EEXIST) {
        preboot_log("mkdir %s failed: %s", path, strerror(errno));
    }
    (void)chmod(path, mode);
}

static void preboot_chown_best(const char *path, uid_t uid, gid_t gid)
{
    if (chown(path, uid, gid) != 0) { /* best-effort */ }
}

static void preboot_action_a(void)
{
    int rc = vmc_install_any_atomic(METAL_F33_GZ, METAL_F33_RAW, METAL_DEST, 0755);
    if (rc == VMC_OK) {
        struct stat st;
        if (stat(METAL_DEST, &st) == 0) {
            preboot_log("Action A: installed HakiosMetal.f33 -> %s (%lld bytes, mode 0755)",
                        METAL_DEST, (long long)st.st_size);
        } else {
            preboot_log("Action A: installed HakiosMetal.f33 -> %s", METAL_DEST);
        }
    } else if (rc == VMC_ERR_ABSENT) {
        preboot_log("Action A: no %s or %s, keeping existing HakiosMetal", METAL_F33_GZ, METAL_F33_RAW);
    } else {
        preboot_log("Action A: install failed (%d) from %s/%s -> %s", rc, METAL_F33_GZ, METAL_F33_RAW, METAL_DEST);
    }
}

static void preboot_action_b(void)
{
    preboot_mkdir_chmod(METAL_CACHE_DB, 01777);
    preboot_mkdir_chmod(METAL_CACHE_TMP, 01777);
    preboot_log("Action B: shader cache dirs ready (%s, %s mode 01777)", METAL_CACHE_DB, METAL_CACHE_TMP);

    const char *archive = NULL;
    if (access(METAL_CACHE_ARCHIVE, R_OK) == 0) archive = METAL_CACHE_ARCHIVE;
    else if (access(METAL_CACHE_ARCHIVE2, R_OK) == 0) archive = METAL_CACHE_ARCHIVE2;
    if (archive == NULL) {
        preboot_log("Action B: no pre-seed archive at %s (or %s)", METAL_CACHE_ARCHIVE, METAL_CACHE_ARCHIVE2);
        return;
    }
    size_t count = 0;
    int rc = vmc_bundle_unpack_gz(archive, METAL_CACHE_DB, &count);
    if (rc != VMC_OK) {
        preboot_log("Action B: unpacking %s failed (%d)", archive, rc);
        return;
    }
    /* chmod 0644 / chown 0:0 every .stage file we just unpacked */
    DIR *d = opendir(METAL_CACHE_DB);
    unsigned fixed = 0;
    if (d != NULL) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            size_t nl = strlen(de->d_name);
            int is_stage = (nl >= 6 && strcmp(de->d_name + nl - 6, ".stage") == 0);
            int is_kernel = (nl >= 7 && strcmp(de->d_name + nl - 7, ".kernel") == 0);
            if (!is_stage && !is_kernel) continue;
            char full[1024];
            if (snprintf(full, sizeof(full), "%s/%s", METAL_CACHE_DB, de->d_name) >= (int)sizeof(full)) continue;
            (void)chmod(full, 0644);
            preboot_chown_best(full, 0, 0);
            fixed++;
        }
        closedir(d);
    }
    preboot_log("Action B: unpacked %zu stage(s) from %s into %s (0644, 0:0; verified %u)",
                count, archive, METAL_CACHE_DB, fixed);
}

static void preboot_action_c(void)
{
    preboot_mkdir_chmod("/private/var/mobile", 0755);
    preboot_mkdir_chmod("/private/var/mobile/Library", 0755);
    preboot_mkdir_chmod(CC_DIR, 0755);
    preboot_chown_best(CC_DIR, 501, 501);
    (void)chmod(CC_DIR, 0755);

    int rc = vmc_ensure_screencapture_plist_file(CC_PLIST);
    if (rc == VMC_OK) {
        (void)chmod(CC_PLIST, 0644);
        preboot_chown_best(CC_PLIST, 501, 501);
        preboot_log("Action C: %s ensured with %s (0644, 501:501)", CC_PLIST, VMC_SCREENRECORDING_ID);
    } else {
        preboot_log("Action C: %s merge failed (%d), existing file left untouched", CC_PLIST, rc);
    }

    /* iOS 18-27 Control Center v2 layout: ControlsIconState.plist (binary or XML) */
    if (access(CC_CONTROLS_SEED, R_OK) == 0) {
        int already = 0;
        FILE *ef = fopen(CC_CONTROLS_PLIST, "rb");
        if (ef != NULL) {
            struct stat est;
            if (fstat(fileno(ef), &est) == 0 && est.st_size > 0 && est.st_size < (off_t)(256 * 1024)) {
                char *ebuf = (char *)malloc((size_t)est.st_size);
                if (ebuf != NULL) {
                    size_t eg = fread(ebuf, 1, (size_t)est.st_size, ef);
                    if (eg > 0 && memmem(ebuf, eg, VMC_SCREENRECORDING_ID, strlen(VMC_SCREENRECORDING_ID)) != NULL) {
                        already = 1;
                    }
                    free(ebuf);
                }
            }
            fclose(ef);
        }
        if (already) {
            preboot_log("Action C: %s already contains %s", CC_CONTROLS_PLIST, VMC_SCREENRECORDING_ID);
        } else {
            FILE *sf = fopen(CC_CONTROLS_SEED, "rb");
            if (sf != NULL) {
                struct stat sst;
                if (fstat(fileno(sf), &sst) == 0 && sst.st_size > 0 && sst.st_size < (off_t)(256 * 1024)) {
                    char *sbuf = (char *)malloc((size_t)sst.st_size);
                    if (sbuf != NULL) {
                        size_t sg = fread(sbuf, 1, (size_t)sst.st_size, sf);
                        if (sg == (size_t)sst.st_size) {
                            int wrc = vmc_write_file_atomic(CC_CONTROLS_PLIST, sbuf, sg, 0644);
                            if (wrc == VMC_OK) {
                                (void)chmod(CC_CONTROLS_PLIST, 0644);
                                preboot_chown_best(CC_CONTROLS_PLIST, 501, 501);
                                preboot_log("Action C: %s seeded with %s (%zu B, 0644, 501:501)",
                                            CC_CONTROLS_PLIST, VMC_SCREENRECORDING_ID, sg);
                            } else {
                                preboot_log("Action C: %s atomic seed write failed (%d)", CC_CONTROLS_PLIST, wrc);
                            }
                        }
                        free(sbuf);
                    }
                }
                fclose(sf);
            }
        }
    }
}

static void preboot_action_d(void)
{
    struct stat st;
    if (stat(LAUNCHD_DISABLED, &st) != 0) {
        preboot_log("Action D: %s absent (%s)", LAUNCHD_DISABLED, strerror(errno));
        return;
    }
    preboot_log("Action D: %s exists, %lld bytes", LAUNCHD_DISABLED, (long long)st.st_size);
    FILE *f = fopen(LAUNCHD_DISABLED, "rb");
    if (f == NULL) {
        preboot_log("Action D: cannot read %s: %s", LAUNCHD_DISABLED, strerror(errno));
        return;
    }
    size_t want = st.st_size > 0 && st.st_size < (off_t)(1024 * 1024) ? (size_t)st.st_size : 1024 * 1024;
    char *data = (char *)malloc(want ? want : 1);
    if (data == NULL) {
        fclose(f);
        preboot_log("Action D: out of memory reading disabled.plist");
        return;
    }
    size_t got = fread(data, 1, want, f);
    fclose(f);
    int binary = 0;
    int disabled = vmc_disabled_plist_bluetooth_disabled(data, got, &binary);
    if (binary) {
        preboot_log("Action D: %s is a binary plist (%zu bytes read); com.apple.bluetoothd state not parsed (read-only, untouched)",
                    LAUNCHD_DISABLED, got);
    } else if (disabled) {
        preboot_log("Action D: XML disabled.plist marks com.apple.bluetoothd disabled (true) -> flipping to false in RAM-COW");
        const char *k = strstr(data, "com.apple.bluetoothd");
        const char *t = k != NULL ? strstr(k, "<true/>") : NULL;
        if (t != NULL && (size_t)(t - k) < 96) {
            size_t prefix = (size_t)(t - data);
            size_t suffix_off = prefix + 7; /* strlen("<true/>") */
            size_t new_len = prefix + 8 + (got - suffix_off); /* strlen("<false/>") = 8 */
            char *patched = (char *)malloc(new_len + 1);
            if (patched != NULL) {
                memcpy(patched, data, prefix);
                memcpy(patched + prefix, "<false/>", 8);
                memcpy(patched + prefix + 8, data + suffix_off, got - suffix_off);
                patched[new_len] = '\0';
                int wrc = vmc_write_file_atomic(LAUNCHD_DISABLED, patched, new_len, 0644);
                free(patched);
                preboot_log("Action D: un-disabled com.apple.bluetoothd in %s (rc=%d)", LAUNCHD_DISABLED, wrc);
            }
        }
    } else {
        preboot_log("Action D: XML disabled.plist read (%zu bytes); com.apple.bluetoothd not marked disabled=true", got);
    }
    free(data);
}

static void preboot_rm_rf(const char *path, int depth)
{
    if (depth > 16 || path == NULL) return;
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d != NULL) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
                char child[1024];
                if (snprintf(child, sizeof(child), "%s/%s", path, de->d_name) < (int)sizeof(child)) {
                    preboot_rm_rf(child, depth + 1);
                }
            }
            closedir(d);
        }
        (void)rmdir(path);
    } else {
        (void)unlink(path);
    }
}

static unsigned preboot_count_poster_configs(void)
{
    DIR *ed = opendir(POSTER_STORE_EXTS);
    if (ed == NULL) return 0;
    unsigned found = 0;
    struct dirent *de;
    while ((de = readdir(ed)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char cpath[1024];
        if (snprintf(cpath, sizeof(cpath), "%s/%s/configurations", POSTER_STORE_EXTS, de->d_name) >= (int)sizeof(cpath)) {
            continue;
        }
        DIR *cd = opendir(cpath);
        if (cd == NULL) continue;
        struct dirent *ce;
        while ((ce = readdir(cd)) != NULL) {
            if (ce->d_name[0] == '.') continue;
            found++;
        }
        closedir(cd);
    }
    closedir(ed);
    return found;
}

/* Action E (f36): ReplayKit dir permissions, stock AboutSettings.bundle staging if absent,
 * and (behind vayu_wallpaper27=1) stale empty PosterBoard reset + Stripe Blue 7390 default wallpaper. */
static void preboot_action_e(const char *bootargs)
{
    /* Ensure /private/var/mobile/Library/ReplayKit is readable/writable by mobile (501:501, 0755) */
    preboot_mkdir_chmod(REPLAYKIT_DIR, 0755);
    preboot_chown_best(REPLAYKIT_DIR, 501, 501);

    /* Stage stock AboutSettings.bundle into RAM-COW if absent and bundled in bootstrap ramdisk */
    if (access(ABOUT_BUNDLE_BIN, F_OK) != 0 && access(ABOUT_BUNDLE_SEED, R_OK) == 0) {
        preboot_mkdir_chmod("/System/Library/PreferenceBundles", 0755);
        preboot_mkdir_chmod(ABOUT_BUNDLE_DIR, 0755);
        size_t unpacked = 0;
        int rc = vmc_bundle_unpack_gz(ABOUT_BUNDLE_SEED, ABOUT_BUNDLE_DIR, &unpacked);
        if (rc == VMC_OK) {
            (void)chmod(ABOUT_BUNDLE_BIN, 0755);
            preboot_chown_best(ABOUT_BUNDLE_BIN, 0, 0);
            preboot_log("Action E: staged stock AboutSettings.bundle (%zu files) -> %s", unpacked, ABOUT_BUNDLE_DIR);
        } else {
            preboot_log("Action E: failed to unpack %s (%d)", ABOUT_BUNDLE_SEED, rc);
        }
    }

    /* F41_05_KEEP_POSTER_STORE: when vayu_wallpaper27_f41=1 is active, do NOT delete
     * PRBPosterExtensionDataStore (avoids 9-extension PosterBoard boot storm); SpringBoard
     * renders the zero-overhead wallpaper directly inside SBWallpaperWindow. */
    if (vmc_bootarg_on(bootargs, "vayu_wallpaper27_f41")) {
        preboot_log("Action E: vayu_wallpaper27_f41=1 active; preserving PRBPosterExtensionDataStore");
        return;
    }
    if (!vmc_bootarg_on(bootargs, "vayu_wallpaper27")) {
        return;
    }

    /* Reset stale empty PRBPosterExtensionDataStore (0 configurations -> PosterBoard skips first-boot setup) */
    struct stat st;
    if (stat(POSTER_STORE_DIR, &st) == 0) {
        unsigned cfgs = preboot_count_poster_configs();
        if (cfgs == 0) {
            preboot_rm_rf(POSTER_STORE_DIR, 0);
            (void)unlink(POSTER_PREF1);
            (void)unlink(POSTER_PREF2);
            preboot_log("Action E: cleared stale empty PRBPosterExtensionDataStore (0 configs) + PosterBoard prefs");
        } else {
            preboot_log("Action E: kept PRBPosterExtensionDataStore (%u config(s) already present)", cfgs);
        }
    }

    /* Point DefaultWallpapers~iphone.plist to pure-CoreAnimation Stripe Blue 7390 (logicalScreenClass='any') */
    static const char stripe_plist[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "  <key>default</key>\n"
        "  <dict>\n"
        "    <key>collectionIdentifier</key>\n"
        "    <string>2939274C-F444-4AA8-806E-6E3FAFBA79B1</string>\n"
        "    <key>wallpaperIdentifier</key>\n"
        "    <integer>7390</integer>\n"
        "  </dict>\n"
        "  <key>iPhone10,3</key>\n"
        "  <dict>\n"
        "    <key>collectionIdentifier</key>\n"
        "    <string>2939274C-F444-4AA8-806E-6E3FAFBA79B1</string>\n"
        "    <key>wallpaperIdentifier</key>\n"
        "    <integer>7390</integer>\n"
        "  </dict>\n"
        "</dict>\n"
        "</plist>\n";
    int wrc = vmc_write_file_atomic(DEFAULT_WP_PLIST, stripe_plist, sizeof(stripe_plist) - 1, 0644);
    if (wrc == VMC_OK) {
        preboot_chown_best(DEFAULT_WP_PLIST, 0, 0);
        preboot_log("Action E: set %s -> Stripe Blue 7390 (CoreAnimation)", DEFAULT_WP_PLIST);
    } else {
        preboot_log("Action E: failed to write %s (%d)", DEFAULT_WP_PLIST, wrc);
    }
}

/*
 * F43-05: Opt-in ReplayKit + DCIM/100APPLE dirs (0755, 501:501) and sapd root launcher.
 * Uses exact token-boundary last-wins parsing on the full 8 KB bootargs buffer:
 *   - accepts sapd=2 OR vayu_sapd27=1 OR vayu_i27_f38=1 (sapd=0 wins if later!)
 *   - redirects sapd stdout/stderr to /private/var/tmp/sapd.log
 *   - logs spawned PID or exact errno via preboot_log()
 */
static void preboot_f38_dirs_and_sapd(const char *bootargs)
{
    bool rdirs = vp43_replay_dirs_enabled(bootargs);
    enum vp43_sapd_trigger sapd_trig = VP43_SAPD_OFF;
    bool sapd_on = vp43_sapd_should_spawn(bootargs, &sapd_trig);

    if (rdirs) {
        const char *dirs[] = {
            "/private/var/mobile/Library/ReplayKit",
            "/private/var/mobile/Media",
            "/private/var/mobile/Media/DCIM",
            "/private/var/mobile/Media/DCIM/100APPLE",
            NULL
        };
        for (int i = 0; dirs[i]; i++) {
            (void)mkdir(dirs[i], 0755);
            (void)chown(dirs[i], 501, 501);
            (void)chmod(dirs[i], 0755);
        }
        preboot_log("Action f38-dirs: ensured ReplayKit + DCIM/100APPLE (0755, 501:501)");
    }

    if (!sapd_on) {
        return;
    }
    if (geteuid() != 0) {
        preboot_log("Action sapd: enabled (%s) but uid=%u (not root); skipping",
                    vp43_sapd_trigger_str(sapd_trig), (unsigned)geteuid());
        return;
    }
    if (access(VP43_SAPD_BIN_PATH, X_OK) != 0) {
        int err = errno;
        preboot_log("Action sapd: enabled (%s) but %s not executable (errno=%d: %s)",
                    vp43_sapd_trigger_str(sapd_trig), VP43_SAPD_BIN_PATH, err, strerror(err));
        return;
    }

    int mfd = open(VP43_SAPD_MARKER_PATH, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);
    if (mfd < 0) {
        int err = errno;
        if (err == EEXIST) {
            preboot_log("Action sapd: already started (%s exists)", VP43_SAPD_MARKER_PATH);
        } else {
            preboot_log("Action sapd: cannot create marker %s (errno=%d: %s)",
                        VP43_SAPD_MARKER_PATH, err, strerror(err));
        }
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        int err = errno;
        close(mfd);
        (void)unlink(VP43_SAPD_MARKER_PATH);
        preboot_log("Action sapd: fork failed (errno=%d: %s)", err, strerror(err));
        return;
    }
    if (pid == 0) {
        (void)setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)dup2(devnull, STDIN_FILENO);
        }
        (void)mkdir("/private/var/tmp", 01777);
        int lfd = open(VP43_SAPD_LOG_PATH, O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0644);
        if (lfd >= 0) {
            (void)dup2(lfd, STDOUT_FILENO);
            (void)dup2(lfd, STDERR_FILENO);
            if (lfd > 2) close(lfd);
        } else if (devnull >= 0) {
            (void)dup2(devnull, STDOUT_FILENO);
            (void)dup2(devnull, STDERR_FILENO);
        }
        if (devnull > 2) close(devnull);

        char *argv[] = { (char *)VP43_SAPD_BIN_PATH, (char *)"serve", NULL };
        execv(argv[0], argv);
        _exit(127);
    }

    char pidbuf[32];
    int pn = snprintf(pidbuf, sizeof(pidbuf), "%ld\n", (long)pid);
    if (pn > 0) (void)!write(mfd, pidbuf, (size_t)pn);
    close(mfd);
    preboot_log("Action sapd: spawned %s serve (pid=%ld, trigger=%s, log=%s)",
                VP43_SAPD_BIN_PATH, (long)pid, vp43_sapd_trigger_str(sapd_trig), VP43_SAPD_LOG_PATH);
}

/*
 * F43-05: Strictly opt-in domain-scoped RUCA kern.exec_inject merge.
 *   - NEVER writes .mobileconfig, TrustStore.sqlite3, /trustd/, or /Keychains/!
 *   - ONLY activates when token-boundary last-wins vayu_ruca_scoped=2 (or 1).
 *   - Preserves all existing kern.exec_inject groups (libprefs27, libwall27, libhakios-replay, ...),
 *     respects 4095 B cap, and refuses if any forbidden daemon would be targeted.
 */
static void preboot_f43_ruca_exec_inject(const char *bootargs)
{
    uint32_t mode = vp43_ruca_mode(bootargs);
    bool dylib_present = (access(VEIM_LIB_RUCA, R_OK) == 0);
    int dylib_err = dylib_present ? 0 : errno;

    if (mode == VP43_RUCA_MODE_OFF) {
        if (dylib_present) {
            preboot_log("Action RUCA: %s staged (mode=0-off, kern.exec_inject untouched, NEVER global TrustStore)",
                        VEIM_LIB_RUCA);
        }
        return;
    }
    if (!dylib_present) {
        preboot_log("Action RUCA: vayu_ruca_scoped=%u (%s) set but %s absent (errno=%d: %s); kern.exec_inject untouched",
                    (unsigned)mode, vp43_ruca_mode_str(mode), VEIM_LIB_RUCA, dylib_err, strerror(dylib_err));
        return;
    }
    if (geteuid() != 0) {
        preboot_log("Action RUCA: vayu_ruca_scoped=%u requested but uid=%u (not root); skipping kern.exec_inject",
                    (unsigned)mode, (unsigned)geteuid());
        return;
    }

#ifdef __APPLE__
    char cur[4096];
    char merged[4096];
    size_t cur_len = sizeof(cur) - 1u;
    size_t out_len = 0u;
    int changed = 0;

    memset(cur, 0, sizeof(cur));
    if (sysctlbyname("kern.exec_inject", cur, &cur_len, NULL, 0) != 0) {
        int err = errno;
        if (err == ENOENT) {
            cur[0] = '\0';
        } else {
            /* Fail-safe: never overwrite an unreadable kern.exec_inject (preserves libprefs27/libwall27/replay) */
            preboot_log("Action RUCA: kern.exec_inject read failed (errno=%d: %s); aborting merge to preserve existing entries",
                        err, strerror(err));
            return;
        }
    } else {
        cur[cur_len < sizeof(cur) ? cur_len : sizeof(cur) - 1u] = '\0';
    }

    enum vp43_ruca_plan_rc prc = vp43_plan_ruca_exec_inject(
        bootargs, cur, dylib_present, merged, sizeof(merged), &out_len, &changed, &mode);

    if (prc == VP43_RUCA_UNCHANGED) {
        preboot_log("Action RUCA: kern.exec_inject already has %s (%zu B, mode=%s, NEVER global TrustStore)",
                    VEIM_BASE_RUCA, out_len, vp43_ruca_mode_str(mode));
        return;
    }
    if (prc == VP43_RUCA_MERGED) {
        if (sysctlbyname("kern.exec_inject", NULL, NULL, merged, out_len + 1u) == 0) {
            preboot_log("Action RUCA: merged %s into kern.exec_inject (%zu B, mode=%s, 6 scoped targets ONLY, NEVER trustd/securityd)",
                        VEIM_BASE_RUCA, out_len, vp43_ruca_mode_str(mode));
        } else {
            int err = errno;
            preboot_log("Action RUCA: kern.exec_inject write (%zu B) failed (errno=%d: %s); existing entries preserved",
                        out_len, err, strerror(err));
        }
        return;
    }
    if (prc == VP43_RUCA_ERR_OVERFLOW) {
        preboot_log("Action RUCA: kern.exec_inject merge would exceed %u B cap; left untouched (no corruption)",
                    (unsigned)VEIM_CAP_PATCHED_4K);
        return;
    }
    preboot_log("Action RUCA: merge refused (rc=%d, mode=%s); kern.exec_inject untouched",
                (int)prc, vp43_ruca_mode_str(mode));
#else
    preboot_log("Action RUCA: non-Apple host build (mode=%s, dylib=%s)",
                vp43_ruca_mode_str(mode), VEIM_LIB_RUCA);
#endif
}

/* M05_F39_BT_PREBOOT: clean ALL XML + bplist00 disabled*.plist (system + user domains),
 * ensure /private/var/run/bluetooth & /dev/vayu-bt + /dev/cu.bluetooth match UserName
 * (_bluetooth or root fallback), and kickstart com.apple.bluetoothd via launchctl so
 * launchd's PID-1 disabled.plist cache cannot keep bluetoothd down.
 */
static void preboot_action_d_f39(const char *bootargs)
{
    if (!vbt39_bootstrap_enabled(bootargs)) {
        return;
    }
    int cleaned = vbt39_clean_disabled_dir(VBT39_DISABLED_DIR);
    preboot_log("Action D-f39: cleaned %d disabled*.plist file(s) in %s (XML + bplist00, system + user)",
                cleaned, VBT39_DISABLED_DIR);

    struct passwd *pw = getpwnam("_bluetooth");
    struct stat dst;
    int dev_ok = (stat(VBT39_DEV_VAYU_BT, &dst) == 0 || stat(VBT39_DEV_CU_BT, &dst) == 0);
    struct vbt39_user_choice uc = vbt39_select_user(
        bootargs,
        pw != NULL ? 1 : 0, pw ? pw->pw_uid : 0, pw ? pw->pw_gid : 0,
        dev_ok, dev_ok ? dst.st_uid : 0, dev_ok ? dst.st_gid : 0, dev_ok ? dst.st_mode : 0);

    (void)vbt39_ensure_bt_runtime_perms(VBT39_RUN_DIR, VBT39_DEV_VAYU_BT, VBT39_DEV_CU_BT, uc.uid, uc.gid);
    preboot_log("Action D-f39: bt runtime ready user=%s(%u:%u) fallback_root=%d oslogcache=%d",
                uc.username, (unsigned)uc.uid, (unsigned)uc.gid, uc.fell_back_to_root,
                vbt39_oslogcache_armed(bootargs));

    if (!vbt39_kickstart_enabled(bootargs)) {
        return;
    }
    int mfd = open(VBT39_KICK_MARKER, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (mfd < 0) {
        return; /* already kickstarted once */
    }
    close(mfd);
    if (access("/bin/launchctl", X_OK) == 0) {
        pid_t p1 = fork();
        if (p1 == 0) {
            execl("/bin/launchctl", "launchctl", "enable", "system/" VBT39_LABEL, (char *)NULL);
            _exit(127);
        }
        if (p1 > 0) (void)waitpid(p1, NULL, 0);

        pid_t p2 = fork();
        if (p2 == 0) {
            execl("/bin/launchctl", "launchctl", "kickstart", "-k", "system/" VBT39_LABEL, (char *)NULL);
            _exit(127);
        }
        if (p2 > 0) (void)waitpid(p2, NULL, 0);
        preboot_log("Action D-f39: ran launchctl enable + kickstart -k system/%s", VBT39_LABEL);
    }
}

static void preboot_stage(const char *bootargs)
{
    if (!vmc_bootarg_on(bootargs, "vayu_preboot")) {
        return; /* default OFF unless exact token vayu_preboot=1 */
    }
    if (geteuid() != 0) {
        /* Non-root process (e.g. SpringBoard): wait up to 5s for root preboot to finish; never write .done */
        for (int w = 0; w < 100; w++) {
            if (access(PREBOOT_DONE_PATH, F_OK) == 0) return;
            usleep(50000);
        }
        return;
    }
    int lockfd = open(PREBOOT_LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lockfd < 0) {
        preboot_log("cannot open %s: %s; staging without lock", PREBOOT_LOCK_PATH, strerror(errno));
    } else {
        if (flock(lockfd, LOCK_EX) != 0) {
            preboot_log("flock %s failed: %s", PREBOOT_LOCK_PATH, strerror(errno));
        }
    }
    if (access(PREBOOT_DONE_PATH, F_OK) == 0) {
        if (lockfd >= 0) {
            (void)flock(lockfd, LOCK_UN);
            close(lockfd);
        }
        return;
    }
    preboot_log("pre-boot staging start (uid %u, pid %ld)", (unsigned)geteuid(), (long)getpid());
    preboot_action_a();
    preboot_action_b();
    preboot_action_c();
    preboot_action_d();
    preboot_action_d_f39(bootargs); /* M05_F39_CALL_D_F39 */
    preboot_action_e(bootargs);

    preboot_f38_dirs_and_sapd(bootargs);
    preboot_f43_ruca_exec_inject(bootargs); /* F43_05_PREBOOT_RUCA_EXEC_INJECT */

    /* Action F (f36 daily): stage MiRemote.app ("Mi Пульт" v2.9.0 / f41+f43 arm64e) into
     * /Applications/MiRemote.app before installd/lsd start, and clear LastBuildInfo.plist
     * in RAM-COW so installd natively rescans /Applications and registers MiRemote.app. */
    if (access(MIREMOTE_SEED, R_OK) == 0) {
        /* F42_09_PREBOOT_MIREMOTE_CLEAN_CS: purge stale _CodeSignature before upgrading MiRemote.f41 */
        preboot_rm_rf(MIREMOTE_APP_DIR "/_CodeSignature", 0);
        preboot_mkdir_chmod(MIREMOTE_APP_DIR, 0755);
        preboot_chown_best(MIREMOTE_APP_DIR, 0, 80);
        size_t mr_files = 0;
        int mrc = vmc_bundle_unpack_gz(MIREMOTE_SEED, MIREMOTE_APP_DIR, &mr_files);
        if (mrc == VMC_OK) {
            DIR *md = opendir(MIREMOTE_APP_DIR);
            if (md != NULL) {
                struct dirent *mde;
                while ((mde = readdir(md)) != NULL) {
                    if (mde->d_name[0] == '.') continue;
                    char fp[1024];
                    if (snprintf(fp, sizeof(fp), "%s/%s", MIREMOTE_APP_DIR, mde->d_name) >= (int)sizeof(fp)) continue;
                    (void)chmod(fp, strcmp(mde->d_name, "MiRemote") == 0 ? 0755 : 0644);
                    preboot_chown_best(fp, 0, 80);
                }
                closedir(md);
            }
            (void)chmod(MIREMOTE_APP_BIN, 0755);
            preboot_chown_best(MIREMOTE_APP_BIN, 0, 80);
            /* Move flat VMC1 _CodeResources -> _CodeSignature/CodeResources so installd validates the bundle */
            if (access(MIREMOTE_APP_DIR "/_CodeResources", F_OK) == 0) {
                preboot_mkdir_chmod(MIREMOTE_APP_DIR "/_CodeSignature", 0755);
                preboot_chown_best(MIREMOTE_APP_DIR "/_CodeSignature", 0, 80);
                (void)rename(MIREMOTE_APP_DIR "/_CodeResources", MIREMOTE_APP_DIR "/_CodeSignature/CodeResources");
                (void)chmod(MIREMOTE_APP_DIR "/_CodeSignature/CodeResources", 0644);
                preboot_chown_best(MIREMOTE_APP_DIR "/_CodeSignature/CodeResources", 0, 80);
            }
            int u1 = unlink(INSTALLD_LAST_BUILD);
            int u2 = unlink(INSTALLD_MIGRATION);
            preboot_log("Action F: staged MiRemote.app (%zu files) -> %s (unlink LastBuild=%d Migration=%d)",
                        mr_files, MIREMOTE_APP_DIR, u1, u2);
        } else {
            preboot_log("Action F: failed to unpack %s (%d)", MIREMOTE_SEED, mrc);
        }
    }

    int dfd = open(PREBOOT_DONE_PATH, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (dfd >= 0) {
        (void)!write(dfd, "1\n", 2);
        (void)fsync(dfd);
        close(dfd);
    }
    preboot_log("pre-boot staging done (%s written)", PREBOOT_DONE_PATH);
    if (lockfd >= 0) {
        (void)flock(lockfd, LOCK_UN);
        close(lockfd);
    }
}

#ifdef __APPLE__
static void preboot_sb_check_miremote(void *ctx)
{
    (void)ctx;
    if (access(MIREMOTE_APP_BIN, X_OK) != 0) return;
    void *(*gCls)(const char *) = (void *(*)(const char *))dlsym(RTLD_DEFAULT, "objc_getClass");
    void *(*rSel)(const char *) = (void *(*)(const char *))dlsym(RTLD_DEFAULT, "sel_registerName");
    void *msg = dlsym(RTLD_DEFAULT, "objc_msgSend");
    if (!gCls || !rSel || !msg) return;

    void *wsCls = gCls("LSApplicationWorkspace");
    if (!wsCls) { preboot_log("SB MiRemote: LSApplicationWorkspace absent"); return; }
    void *ws = ((void *(*)(void *, void *))msg)(wsCls, rSel("defaultWorkspace"));
    void *nsStr = gCls("NSString");
    void *nsUrl = gCls("NSURL");
    if (!ws || !nsStr || !nsUrl) return;

    void *bid = ((void *(*)(void *, void *, const char *))msg)(nsStr, rSel("stringWithUTF8String:"), "com.hakios.miremote");
    void *path = ((void *(*)(void *, void *, const char *))msg)(nsStr, rSel("stringWithUTF8String:"), MIREMOTE_APP_DIR);
    void *url = ((void *(*)(void *, void *, void *))msg)(nsUrl, rSel("fileURLWithPath:"), path);

    signed char inst = ((signed char (*)(void *, void *, void *))msg)(ws, rSel("applicationIsInstalled:"), bid);
    preboot_log("SB MiRemote: +18s applicationIsInstalled(com.hakios.miremote)=%d", (int)inst);
    if (!inst) {
        signed char r1 = ((signed char (*)(void *, void *, void *))msg)(ws, rSel("registerApplication:"), url);
        signed char r2 = ((signed char (*)(void *, void *, signed char, signed char, signed char))msg)(
            ws, rSel("_LSPrivateRebuildApplicationDatabasesForSystemApps:internal:user:"), 1, 0, 0);
        signed char inst2 = ((signed char (*)(void *, void *, void *))msg)(ws, rSel("applicationIsInstalled:"), bid);
        preboot_log("SB MiRemote: fallback regApp=%d rebuildSys=%d -> installed=%d", (int)r1, (int)r2, (int)inst2);
    }
}

static void preboot_sb_schedule_miremote(void)
{
    const char *prog = getprogname();
    if (prog == NULL || strcmp(prog, "SpringBoard") != 0) return;
    if (access(MIREMOTE_APP_BIN, X_OK) != 0) return;
    uint64_t (*dTime)(uint64_t, int64_t) = (uint64_t (*)(uint64_t, int64_t))dlsym(RTLD_DEFAULT, "dispatch_time");
    void *(*dQ)(long, unsigned long) = (void *(*)(long, unsigned long))dlsym(RTLD_DEFAULT, "dispatch_get_global_queue");
    void (*dAfter)(uint64_t, void *, void *, void (*)(void *)) =
        (void (*)(uint64_t, void *, void *, void (*)(void *)))dlsym(RTLD_DEFAULT, "dispatch_after_f");
    if (dTime && dQ && dAfter) {
        dAfter(dTime(0, 18LL * 1000000000LL), dQ(0, 0), NULL, preboot_sb_check_miremote);
    }
}
#endif

static void preboot_maybe_spawn_lockdown(const char *args)
{
    if (!vmc_bootarg_on(args, "vayu_lockdown_f39")) return;
    if (getuid() != 0) return;
    if (access("/private/bootstrap/bin/vayu_lockdown_bridge", X_OK) != 0) return;
    int mfd = open("/tmp/.vayu_lockdown_started", O_CREAT | O_EXCL | O_WRONLY, 0644);
    if (mfd < 0) return;
    pid_t pid = fork();
    if (pid < 0) { close(mfd); unlink("/tmp/.vayu_lockdown_started"); return; }
    if (pid == 0) {
        close(mfd);
        setsid();
        int lfd = open("/private/var/tmp/vayu_lockdown_bridge.log", O_CREAT | O_WRONLY | O_APPEND, 0644);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { (void)dup2(devnull, STDIN_FILENO); if (devnull > 2) close(devnull); }
        if (lfd >= 0) { (void)dup2(lfd, STDOUT_FILENO); (void)dup2(lfd, STDERR_FILENO); if (lfd > 2) close(lfd); }
        execl("/private/bootstrap/bin/vayu_lockdown_bridge", "vayu_lockdown_bridge",
              "--udid", "6552418b8ab740dd0f93ea50c2ed7134c7306d8e", (char *)NULL);
        _exit(127);
    }
    char pidbuf[32];
    int pn = snprintf(pidbuf, sizeof(pidbuf), "%ld\n", (long)pid);
    if (pn > 0) (void)!write(mfd, pidbuf, (size_t)pn);
    close(mfd);
    preboot_log("vayu_lockdown_f39=1: spawned /private/bootstrap/bin/vayu_lockdown_bridge (pid %ld)", (long)pid);
}

__attribute__((constructor))
static void vayu_preboot_init(void)
{
    char args[8192];
    preboot_read_bootargs(args, sizeof(args));
    /* sweetd=1 is independent of vayu_preboot=1 and preserves sb.dylib's behavior */
    preboot_maybe_spawn_sweetd(args);
    preboot_maybe_spawn_lockdown(args);
    preboot_stage(args);
    vayu_poster27_maybe_init(args);
#ifdef __APPLE__
    if (vmc_bootarg_on(args, "vayu_preboot")) {
        preboot_sb_schedule_miremote();
    }
#endif
}
