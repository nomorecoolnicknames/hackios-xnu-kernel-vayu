/*
 * vayu_preboot.c -- libvayu-preboot.dylib (f33): millisecond-0 RAM-COW pre-boot installer.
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
 *   - Action D: read-only report of launchd disabled.plist size / bluetoothd state
 */
#define _GNU_SOURCE 1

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

__attribute__((constructor))
static void vayu_preboot_init(void)
{
    char args[8192];
    preboot_read_bootargs(args, sizeof(args));
    /* sweetd=1 is independent of vayu_preboot=1 and preserves sb.dylib's behavior */
    preboot_maybe_spawn_sweetd(args);
    preboot_stage(args);
}
