#!/usr/bin/env python3
"""
apply_n03_appstore.py -- Idempotent f38 patcher for HakiOS iOS 16.5 App Store,
FairPlay, Mescal, Apple ID, sapd, WeatherKit, and System Container DAC fixes.

All new behaviors are strictly opt-in behind default-off (=0) boot-args:
  vayu_store_f38=1              (master umbrella)
  vayu_store_dedup=0|1          (kern.exec_inject dedup: fairplay, appleid, mad/activation, mescal)
  vayu_container_dac_fix=0|1    (System + SystemGroup container DAC fix at boot & runtime)
  vayu_sapd_home_fix=0|1        (sapd-home Library/Caches/ipatool/sap symlinks + 256MB + 8KB args)
  vayu_mescal_f38=0|1           (8KB bootargs + AMSMescal class hooks + WeatherKit compat + void fix)
  vayu_fairplay_serve=0|1       (direct per-port fast-fail MIG + OOL mach_msg_destroy + XPC)
  vayu_store_native_cookies=0|1 (preserve AMS cookies & nil FairPlay device type in inject_store.c)

Usage:
  python3 apply_n03_appstore.py --ul-src DIR --store-dir DIR --compat-dir DIR --weather-file FILE
  python3 apply_n03_appstore.py --root /tmp/n03_test   # expects ul/src, f11b_store, f11b_compat, f11b_weather
"""

import argparse
import os
import shutil
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
LOGIC_HDR_SRC = os.path.join(SCRIPT_DIR, "vayu_store_f38_logic.h")


def check_braces(text: str, label: str) -> None:
    opens = text.count("{")
    closes = text.count("}")
    if opens != closes:
        raise AssertionError(f"{label}: brace mismatch ({opens} '{{' vs {closes} '}}')")


def patch_once(path: str, marker: str, old: str, new: str, label: str) -> bool:
    with open(path, "r", encoding="utf-8") as f:
        src = f.read()
    if marker in src:
        print(f"  [SKIP] {label} (already applied)")
        return False
    count = src.count(old)
    if count != 1:
        raise AssertionError(f"{label} ({path}): expected 1 match, got {count}")
    dst = src.replace(old, new, 1)
    if (dst.count("{") - dst.count("}")) != (src.count("{") - src.count("}")):
        raise AssertionError(f"{label} ({path}): unbalanced braces introduced")
    with open(path, "w", encoding="utf-8") as f:
        f.write(dst)
    print(f"  [OK]   {label}")
    return True


def install_header(dst_dir: str) -> None:
    dst = os.path.join(dst_dir, "vayu_store_f38_logic.h")
    with open(LOGIC_HDR_SRC, "rb") as f:
        want = f.read()
    if os.path.exists(dst):
        with open(dst, "rb") as f:
            if f.read() == want:
                print(f"  [SKIP] install {dst} (identical)")
                return
    shutil.copyfile(LOGIC_HDR_SRC, dst)
    print(f"  [OK]   install {dst}")


# ==============================================================================
# 1. init.c
# ==============================================================================

def patch_init_c(path: str) -> None:
    # 1a. Include shared freestanding header
    patch_once(
        path,
        '/* n03_f38_init_hdr */',
        '#include "mini.h"',
        '#include "mini.h"\n#include "vayu_store_f38_logic.h" /* n03_f38_init_hdr */',
        "init.c: include vayu_store_f38_logic.h",
    )

    # 1b. Bump boot_arg() buffer 4096 -> 8192 so ~3.8-4.0KB cmdlines never ENOMEM
    patch_once(
        path,
        '/* n03_f38_bootargs_8k */',
        '\tstatic char args[4096], value[128];\n'
        '\tsize_t len = sizeof(args) - 1, n = strlen(name);',
        '\tstatic char args[8192], value[128]; /* n03_f38_bootargs_8k */\n'
        '\tsize_t len = sizeof(args) - 1, n = strlen(name);',
        "init.c: bump boot_arg() buffer to 8192 bytes",
    )

    # 1c. Add f38 bootargs helper + System Data Container DAC repair (akd Error=10 fix)
    patch_once(
        path,
        '/* n03_f38_container_dac_repair */',
        '\tprintf("  %d system group path(s) seen, %d made 0755 (Library and Database also mobile\'s)\\n",\n'
        '\t    seen, repaired);\n'
        '}',
        '\tprintf("  %d system group path(s) seen, %d made 0755 (Library and Database also mobile\'s)\\n",\n'
        '\t    seen, repaired);\n'
        '}\n'
        '\n'
        '/* n03_f38_container_dac_repair */\n'
        'static vayu_f38_store_policy_t\n'
        'init_f38_store_policy(void)\n'
        '{\n'
        '\tstatic char args[VAYU_F38_BOOTARGS_BUF];\n'
        '\tsize_t len = sizeof(args) - 1;\n'
        '\tif (sysctlbyname("kern.bootargs", args, &len, NULL, 0) != 0) {\n'
        '\t\targs[0] = 0;\n'
        '\t} else {\n'
        '\t\targs[len < sizeof(args) ? len : sizeof(args) - 1] = 0;\n'
        '\t}\n'
        '\treturn vayu_f38_store_policy(args);\n'
        '}\n'
        '\n'
        'static void\n'
        'repair_f38_path(const char *path, int *seen, int *repaired)\n'
        '{\n'
        '\tstruct stat st;\n'
        '\tvayu_container_path_kind_t kind = vayu_container_path_kind(path);\n'
        '\tuint32_t want_uid = 0, want_gid = 0, want_mode = 0;\n'
        '\tint changed = 0;\n'
        '\n'
        '\tif (kind == VAYU_CPATH_NONE || lstat(path, &st) != 0) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\t(*seen)++;\n'
        '\tif (!vayu_container_desired_dac(kind, st.st_uid, st.st_gid, st.st_mode,\n'
        '\t    &want_uid, &want_gid, &want_mode)) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tif (want_uid != st.st_uid || want_gid != st.st_gid) {\n'
        '\t\tif (chown(path, (int)want_uid, (int)want_gid) == 0) {\n'
        '\t\t\tchanged = 1;\n'
        '\t\t}\n'
        '\t}\n'
        '\tif (want_mode != (uint32_t)(st.st_mode & 07777u)) {\n'
        '\t\tif (chmod(path, (int)want_mode) == 0) {\n'
        '\t\t\tchanged = 1;\n'
        '\t\t}\n'
        '\t}\n'
        '\tif (changed) {\n'
        '\t\t(*repaired)++;\n'
        '\t\tprintf("  f38-dac: %s -> %04o %u:%u (was %04o %u:%u)\\n", path,\n'
        '\t\t    (unsigned)want_mode, (unsigned)want_uid, (unsigned)want_gid,\n'
        '\t\t    (unsigned)(st.st_mode & 07777u), (unsigned)st.st_uid, (unsigned)st.st_gid);\n'
        '\t}\n'
        '}\n'
        '\n'
        'static void\n'
        'repair_f38_container_tree(const char *root_dir, int *seen, int *repaired)\n'
        '{\n'
        '\tstatic char buf[4096];\n'
        '\tstatic const char *const subdirs[] = {\n'
        '\t\t"Library", "Library/Caches", "Library/Preferences", "Library/Database", "tmp",\n'
        '\t};\n'
        '\tstatic const char *const dbfiles[] = {\n'
        '\t\t"Library/Caches/Cache.db", "Library/Caches/Cache.db-wal",\n'
        '\t\t"Library/Caches/Cache.db-shm", "Library/Caches/Cache.db-journal",\n'
        '\t};\n'
        '\tchar child[512], sub[768];\n'
        '\toff_t pos = 0;\n'
        '\tssize_t n;\n'
        '\tint fd = open(root_dir, O_RDONLY | O_DIRECTORY, 0);\n'
        '\n'
        '\tif (fd < 0) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\twhile ((n = getdirentries(fd, buf, sizeof(buf), &pos)) > 0) {\n'
        '\t\tfor (ssize_t at = 0; at < n;) {\n'
        '\t\t\tstruct dirent *de = (struct dirent *)(void *)(buf + at);\n'
        '\t\t\tif (de->d_reclen == 0) {\n'
        '\t\t\t\tbreak;\n'
        '\t\t\t}\n'
        '\t\t\tat += de->d_reclen;\n'
        '\t\t\tif (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {\n'
        '\t\t\t\tcontinue;\n'
        '\t\t\t}\n'
        '\t\t\tif (strlen(root_dir) + strlen(de->d_name) + 2 > sizeof(child)) {\n'
        '\t\t\t\tcontinue;\n'
        '\t\t\t}\n'
        '\t\t\tstrcpy(child, root_dir);\n'
        '\t\t\tstrcpy(child + strlen(child), "/");\n'
        '\t\t\tstrcpy(child + strlen(child), de->d_name);\n'
        '\t\t\trepair_f38_path(child, seen, repaired);\n'
        '\t\t\tfor (unsigned i = 0; i < sizeof(subdirs) / sizeof(subdirs[0]); i++) {\n'
        '\t\t\t\tif (strlen(child) + strlen(subdirs[i]) + 2 < sizeof(sub)) {\n'
        '\t\t\t\t\tstrcpy(sub, child);\n'
        '\t\t\t\t\tstrcpy(sub + strlen(sub), "/");\n'
        '\t\t\t\t\tstrcpy(sub + strlen(sub), subdirs[i]);\n'
        '\t\t\t\t\trepair_f38_path(sub, seen, repaired);\n'
        '\t\t\t\t}\n'
        '\t\t\t}\n'
        '\t\t\tfor (unsigned i = 0; i < sizeof(dbfiles) / sizeof(dbfiles[0]); i++) {\n'
        '\t\t\t\tif (strlen(child) + strlen(dbfiles[i]) + 2 < sizeof(sub)) {\n'
        '\t\t\t\t\tstrcpy(sub, child);\n'
        '\t\t\t\t\tstrcpy(sub + strlen(sub), "/");\n'
        '\t\t\t\t\tstrcpy(sub + strlen(sub), dbfiles[i]);\n'
        '\t\t\t\t\trepair_f38_path(sub, seen, repaired);\n'
        '\t\t\t\t}\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t}\n'
        '\tclose(fd);\n'
        '}\n'
        '\n'
        'static void\n'
        'repair_system_data_containers_f38(void)\n'
        '{\n'
        '\tstatic const char *const parents[] = {\n'
        '\t\t"/private/var/tmp",\n'
        '\t\t"/private/var/containers",\n'
        '\t\t"/private/var/containers/Data",\n'
        '\t\t"/private/var/containers/Data/System",\n'
        '\t\t"/private/var/containers/Shared",\n'
        '\t\t"/private/var/containers/Shared/SystemGroup",\n'
        '\t};\n'
        '\tvayu_f38_store_policy_t pol = init_f38_store_policy();\n'
        '\tint seen = 0, repaired = 0;\n'
        '\n'
        '\tif (!pol.container_dac_fix) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tprintf("\\n-- f38 system container DAC repair (vayu_container_dac_fix=1) --\\n");\n'
        '\tfor (unsigned i = 0; i < sizeof(parents) / sizeof(parents[0]); i++) {\n'
        '\t\trepair_f38_path(parents[i], &seen, &repaired);\n'
        '\t}\n'
        '\trepair_f38_container_tree("/private/var/containers/Data/System", &seen, &repaired);\n'
        '\trepair_f38_container_tree("/private/var/containers/Shared/SystemGroup", &seen, &repaired);\n'
        '\tprintf("  f38-dac: %d container path(s) checked, %d repaired\\n", seen, repaired);\n'
        '}',
        "init.c: add repair_system_data_containers_f38()",
    )

    # 1d. Invoke repair_system_data_containers_f38() right after repair_system_groups()
    patch_once(
        path,
        'repair_system_data_containers_f38();',
        '\trepair_system_groups();',
        '\trepair_system_groups();\n\trepair_system_data_containers_f38();',
        "init.c: call repair_system_data_containers_f38() at boot",
    )

    # 1e. Fix duplicate libhakios-appleid.dylib and false libhakios-mad.dylib conflict in inject_appleid_compat()
    patch_once(
        path,
        '/* n03_f38_appleid_dedup */',
        '\tif (boot_number("appleid_compat", 0) == 0) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tlibrary = injected_first_there(appleid_paths, (int)(sizeof(appleid_paths) / sizeof(appleid_paths[0])));\n'
        '\tif (library != NULL) {\n'
        '\t\tat = inject_group(conf, *length, size, library, "akd accountsd appstored itunesstored "\n'
        '\t\t    "amsaccountsd AppStore");\n'
        '\t\tif (at < 0) {\n'
        '\t\t\tprintf("init: the Apple ID group does not fit with etc/inject.conf: not inserted\\n");\n'
        '\t\t} else {\n'
        '\t\t\t*length = at;\n'
        '\t\t\tprintf("init: the Apple ID compatibility library is %s\\n", library);\n'
        '\t\t}\n'
        '\t} else {\n'
        '\t\tprintf("init: appleid_compat=1, but there is no libhakios-appleid.dylib to insert\\n");\n'
        '\t}\n'
        '\tlibrary = injected_first_there(activation_paths,\n'
        '\t    (int)(sizeof(activation_paths) / sizeof(activation_paths[0])));\n'
        '\tif (library == NULL) {\n'
        '\t\tprintf("init: appleid_compat=1, but there is no libhakios-activation.dylib to insert\\n");\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tif (inject_group_present(conf, "/redwood/lib/libhakios-mad.dylib") ||\n'
        '\t    inject_group_present(conf, "/private/var/hakios/lib/libhakios-mad.dylib")) {\n'
        '\t\tprintf("init: %s not inserted into mobileactivationd: libhakios-mad.dylib is already "\n'
        '\t\t    "there and interposes the same call\\n", library);\n'
        '\t\treturn;\n'
        '\t}',
        '\t/* n03_f38_appleid_dedup */\n'
        '\tvayu_f38_store_policy_t f38 = init_f38_store_policy();\n'
        '\tint compat_on = boot_number("appleid_compat", 0) != 0 ||\n'
        '\t    (f38.dedup && boot_arg("appleid_compat") == NULL);\n'
        '\tif (!compat_on) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tlibrary = injected_first_there(appleid_paths, (int)(sizeof(appleid_paths) / sizeof(appleid_paths[0])));\n'
        '\tif (library != NULL) {\n'
        '\t\tif (f38.dedup && (inject_group_present(conf, "/redwood/lib/libhakios-appleid.dylib") ||\n'
        '\t\t    inject_group_present(conf, "/private/var/hakios/lib/libhakios-appleid.dylib"))) {\n'
        '\t\t\tprintf("init: f38-dedup: %s already present in inject table (skipping duplicate)\\n", library);\n'
        '\t\t} else {\n'
        '\t\t\tat = inject_group(conf, *length, size, library, "akd accountsd appstored itunesstored "\n'
        '\t\t\t    "amsaccountsd AppStore");\n'
        '\t\t\tif (at < 0) {\n'
        '\t\t\t\tprintf("init: the Apple ID group does not fit with etc/inject.conf: not inserted\\n");\n'
        '\t\t\t} else {\n'
        '\t\t\t\t*length = at;\n'
        '\t\t\t\tprintf("init: the Apple ID compatibility library is %s\\n", library);\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t} else {\n'
        '\t\tprintf("init: appleid_compat=1, but there is no libhakios-appleid.dylib to insert\\n");\n'
        '\t}\n'
        '\tlibrary = injected_first_there(activation_paths,\n'
        '\t    (int)(sizeof(activation_paths) / sizeof(activation_paths[0])));\n'
        '\tif (library == NULL) {\n'
        '\t\tprintf("init: appleid_compat=1, but there is no libhakios-activation.dylib to insert\\n");\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tif (f38.dedup ? (vayu_inject_group_targets_prog(conf, "/redwood/lib/libhakios-mad.dylib", "mobileactivationd") ||\n'
        '\t    vayu_inject_group_targets_prog(conf, "/private/var/hakios/lib/libhakios-mad.dylib", "mobileactivationd")) :\n'
        '\t    (inject_group_present(conf, "/redwood/lib/libhakios-mad.dylib") ||\n'
        '\t    inject_group_present(conf, "/private/var/hakios/lib/libhakios-mad.dylib"))) {\n'
        '\t\tprintf("init: %s not inserted into mobileactivationd: libhakios-mad.dylib is already "\n'
        '\t\t    "there and interposes the same call\\n", library);\n'
        '\t\treturn;\n'
        '\t}',
        "init.c: deduplicate libhakios-appleid.dylib and fix libhakios-mad.dylib target check",
    )

    # 1f. Strip conflicting libhakios.fairplay.dylib, dedup groups, add weatherd/mobileactivationd to mescal
    patch_once(
        path,
        '/* n03_f38_configure_inject_dedup */',
        '\tif (sysctlbyname("kern.exec_inject", NULL, NULL, conf, (size_t)n + 1) == 0) {',
        '\t/* n03_f38_configure_inject_dedup */\n'
        '\t{\n'
        '\t\tvayu_f38_store_policy_t f38 = init_f38_store_policy();\n'
        '\t\tif (f38.dedup) {\n'
        '\t\t\tint sapd_on = boot_number("sapd", 0) != 0;\n'
        '\t\t\tint fp_diag = boot_number("vayu_fairplay_trace", 0) != 0 ||\n'
        '\t\t\t    boot_number("vayu_fairplay_env", 0) != 0;\n'
        '\t\t\tint have_sapd_fp = inject_group_present(conf, "/redwood/lib/libhakios-fairplay.dylib") ||\n'
        '\t\t\t    inject_group_present(conf, "/private/var/hakios/lib/libhakios-fairplay.dylib");\n'
        '\t\t\tif (sapd_on && have_sapd_fp && !fp_diag) {\n'
        '\t\t\t\tif (vayu_inject_strip_library(conf, "/redwood/lib/libhakios.fairplay.dylib") > 0) {\n'
        '\t\t\t\t\tprintf("init: f38-dedup: stripped conflicting /redwood/lib/libhakios.fairplay.dylib\\n");\n'
        '\t\t\t\t}\n'
        '\t\t\t\t(void)vayu_inject_replace_targets(conf, sizeof(conf),\n'
        '\t\t\t\t    "/redwood/lib/libhakios-fairplay.dylib", "fairplayd.H2");\n'
        '\t\t\t\t(void)vayu_inject_replace_targets(conf, sizeof(conf),\n'
        '\t\t\t\t    "/private/var/hakios/lib/libhakios-fairplay.dylib", "fairplayd.H2");\n'
        '\t\t\t}\n'
        '\t\t\t{\n'
        '\t\t\t\tint dropped = vayu_inject_dedup_groups(conf);\n'
        '\t\t\t\tif (dropped > 0) {\n'
        '\t\t\t\t\tprintf("init: f38-dedup: removed %d duplicate inject group(s)\\n", dropped);\n'
        '\t\t\t\t}\n'
        '\t\t\t}\n'
        '\t\t\t(void)vayu_inject_ensure_prog_in_group(conf, sizeof(conf),\n'
        '\t\t\t    "/redwood/lib/libhakios-mescal-full.dylib", "weatherd");\n'
        '\t\t\t(void)vayu_inject_ensure_prog_in_group(conf, sizeof(conf),\n'
        '\t\t\t    "/private/var/hakios/lib/libhakios-mescal-full.dylib", "weatherd");\n'
        '\t\t\t(void)vayu_inject_ensure_prog_in_group(conf, sizeof(conf),\n'
        '\t\t\t    "/redwood/lib/libhakios-mescal-full.dylib", "mobileactivationd");\n'
        '\t\t\t(void)vayu_inject_ensure_prog_in_group(conf, sizeof(conf),\n'
        '\t\t\t    "/private/var/hakios/lib/libhakios-mescal-full.dylib", "mobileactivationd");\n'
        '\t\t\tn = (long)strlen(conf);\n'
        '\t\t}\n'
        '\t}\n'
        '\tif (sysctlbyname("kern.exec_inject", NULL, NULL, conf, (size_t)n + 1) == 0) {',
        "init.c: f38 FairPlay conflict strip, dedup, and weatherd/mobileactivationd mescal targets",
    )

    # 1g. sapd_start(): stage /private/var/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2 + SAPD_HOME + 256MB
    patch_once(
        path,
        '/* n03_f38_sapd_home_fix */',
        '\t{\n'
        '\t\tsize_t slen = strlen(share);\n'
        '\t\tif (5 + slen >= sizeof(home_env)) { slen = sizeof(home_env) - 6; }\n'
        '\t\tmemcpy(home_env, "HOME=", 5);\n'
        '\t\tmemcpy(home_env + 5, share, slen);\n'
        '\t\thome_env[5 + slen] = 0;\n'
        '\t}\n'
        '\t{\n'
        '\t\tchar *args[] = { (char *)bin, NULL };\n'
        '\t\tchar *envp[] = { home_env, "PATH=/private/var/hakios/bin:/redwood/bin:/hakios/bin:/usr/bin:/bin", NULL };',
        '\t/* n03_f38_sapd_home_fix */\n'
        '\tstatic char sapd_home_env[256];\n'
        '\tvayu_f38_store_policy_t f38 = init_f38_store_policy();\n'
        '\tconst char *use_home = share;\n'
        '\tif (f38.sapd_home_fix) {\n'
        '\t\tstatic const char *const dirs[] = {\n'
        '\t\t\t"/private/var/sapd-home",\n'
        '\t\t\t"/private/var/sapd-home/Library",\n'
        '\t\t\t"/private/var/sapd-home/Library/Caches",\n'
        '\t\t\t"/private/var/sapd-home/Library/Caches/ipatool",\n'
        '\t\t\t"/private/var/sapd-home/Library/Caches/ipatool/sap",\n'
        '\t\t\t"/private/var/sapd-home/Library/Caches/ipatool/sap/apple-assets-v2",\n'
        '\t\t};\n'
        '\t\tstatic const char *const files[] = { "CommerceCore", "CommerceKit", "CoreFP", "CoreFP.icxs" };\n'
        '\t\tunsigned linked = 0;\n'
        '\t\tfor (unsigned i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {\n'
        '\t\t\t(void)mkdir(dirs[i], 0755);\n'
        '\t\t}\n'
        '\t\tfor (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {\n'
        '\t\t\tconst char *dst = join(dirs[5], "/", files[i]);\n'
        '\t\t\tchar dst_copy[512];\n'
        '\t\t\tconst char *src1;\n'
        '\t\t\tif (strlen(dst) >= sizeof(dst_copy)) continue;\n'
        '\t\t\tstrcpy(dst_copy, dst);\n'
        '\t\t\tif (stat(dst_copy, &st) == 0) { linked++; continue; }\n'
        '\t\t\tsrc1 = join(assets, "/", files[i]);\n'
        '\t\t\tif (stat(src1, &st) == 0 && symlink(src1, dst_copy) == 0) {\n'
        '\t\t\t\tlinked++;\n'
        '\t\t\t} else {\n'
        '\t\t\t\tconst char *src2 = join(share, "/", files[i]);\n'
        '\t\t\t\tif (stat(src2, &st) == 0 && symlink(src2, dst_copy) == 0) {\n'
        '\t\t\t\t\tlinked++;\n'
        '\t\t\t\t}\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t\tuse_home = "/private/var/sapd-home";\n'
        '\t\tprintf("  f38-sapd-home: %u/4 SAP assets linked in %s/Library/Caches/ipatool/sap/apple-assets-v2\\n",\n'
        '\t\t    linked, use_home);\n'
        '\t}\n'
        '\t{\n'
        '\t\tsize_t slen = strlen(use_home);\n'
        '\t\tif (5 + slen >= sizeof(home_env)) { slen = sizeof(home_env) - 6; }\n'
        '\t\tmemcpy(home_env, "HOME=", 5);\n'
        '\t\tmemcpy(home_env + 5, use_home, slen);\n'
        '\t\thome_env[5 + slen] = 0;\n'
        '\t\tif (10 + slen < sizeof(sapd_home_env)) {\n'
        '\t\t\tmemcpy(sapd_home_env, "SAPD_HOME=", 10);\n'
        '\t\t\tmemcpy(sapd_home_env + 10, use_home, slen);\n'
        '\t\t\tsapd_home_env[10 + slen] = 0;\n'
        '\t\t}\n'
        '\t}\n'
        '\t{\n'
        '\t\tchar *args[] = { (char *)bin, NULL };\n'
        '\t\tchar *envp[5];\n'
        '\t\tint ei = 0;\n'
        '\t\tenvp[ei++] = home_env;\n'
        '\t\tif (f38.sapd_home_fix) {\n'
        '\t\t\tenvp[ei++] = sapd_home_env;\n'
        '\t\t\tenvp[ei++] = "VAYU_SAPD_MEMLIMIT_MB=256";\n'
        '\t\t}\n'
        '\t\tenvp[ei++] = "PATH=/private/var/hakios/bin:/redwood/bin:/hakios/bin:/usr/bin:/bin";\n'
        '\t\tenvp[ei] = NULL;',
        "init.c: stage sapd-home Library/Caches/ipatool/sap/apple-assets-v2 + SAPD_HOME + 256MB",
    )


# ==============================================================================
# 2. inject.c (containermanagerd / containermanagerd_system runtime DAC fix)
# ==============================================================================

def patch_inject_c(path: str) -> None:
    patch_once(
        path,
        '/* n03_f38_inject_hdr */',
        '#include <sys/sysctl.h>',
        '#include <sys/stat.h>\n#include <sys/sysctl.h>\n#include "vayu_store_f38_logic.h" /* n03_f38_inject_hdr */',
        "inject.c: include sys/stat.h and vayu_store_f38_logic.h",
    )

    patch_once(
        path,
        '/* n03_f38_cm_dac */',
        'static void\n'
        'container_manager_fixes(void)\n'
        '{\n'
        '\tClass cls = objc_getClass("MCMUserIdentityCache");\n'
        '\tMethod method = cls ? class_getClassMethod(cls, sel_registerName("personasAreSupported")) : NULL;\n'
        '\tIMP original = method ? method_getImplementation(method) : NULL;\n'
        '\n'
        '\tif (original == NULL || (uintptr_t)original != 0x1c3ea6298UL + slide) {\n'
        '\t\tsay("hakios: +[MCMUserIdentityCache personasAreSupported]: found %#lx, not what was expected; left alone\\n",\n'
        '\t\t    original ? (uintptr_t)original - slide : 0);\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tmethod_setImplementation(method, (IMP)personas_are_supported);\n'
        '\tsay("hakios: container manager: no personas\\n");\n'
        '}',
        '/* n03_f38_cm_dac */\n'
        'static int g_f38_cm_dac_fix;\n'
        '\n'
        'static int\n'
        'f38_cm_mkdir(const char *path, mode_t mode)\n'
        '{\n'
        '\tvayu_container_path_kind_t kind;\n'
        '\tuint32_t want_uid = 0, want_gid = 0, want_mode = (uint32_t)mode;\n'
        '\tint rc;\n'
        '\n'
        '\tif (!g_f38_cm_dac_fix || path == NULL) {\n'
        '\t\treturn mkdir(path, mode);\n'
        '\t}\n'
        '\tkind = vayu_container_path_kind(path);\n'
        '\tif (kind != VAYU_CPATH_NONE) {\n'
        '\t\t(void)vayu_container_desired_dac(kind, (uint32_t)geteuid(), (uint32_t)getegid(),\n'
        '\t\t    (uint32_t)mode, &want_uid, &want_gid, &want_mode);\n'
        '\t\trc = mkdir(path, (mode_t)want_mode);\n'
        '\t\tif (rc == 0 && kind == VAYU_CPATH_WRITABLE_SUBDIR && want_uid == VAYU_F38_MOBILE_UID) {\n'
        '\t\t\t(void)chown(path, (uid_t)want_uid, (gid_t)want_gid);\n'
        '\t\t\t(void)chmod(path, (mode_t)want_mode);\n'
        '\t\t}\n'
        '\t\treturn rc;\n'
        '\t}\n'
        '\treturn mkdir(path, mode);\n'
        '}\n'
        '\n'
        'static int\n'
        'f38_cm_chmod(const char *path, mode_t mode)\n'
        '{\n'
        '\tif (g_f38_cm_dac_fix && path != NULL) {\n'
        '\t\tvayu_container_path_kind_t kind = vayu_container_path_kind(path);\n'
        '\t\tif (kind != VAYU_CPATH_NONE) {\n'
        '\t\t\tuint32_t u = 0, g = 0, want_mode = (uint32_t)mode;\n'
        '\t\t\t(void)vayu_container_desired_dac(kind, VAYU_F38_MOBILE_UID, VAYU_F38_MOBILE_GID,\n'
        '\t\t\t    (uint32_t)mode, &u, &g, &want_mode);\n'
        '\t\t\tmode = (mode_t)want_mode;\n'
        '\t\t}\n'
        '\t}\n'
        '\treturn chmod(path, mode);\n'
        '}\n'
        '\n'
        'static int\n'
        'f38_cm_chown(const char *path, uid_t owner, gid_t group)\n'
        '{\n'
        '\tif (g_f38_cm_dac_fix && path != NULL) {\n'
        '\t\tvayu_container_path_kind_t kind = vayu_container_path_kind(path);\n'
        '\t\tif (kind == VAYU_CPATH_WRITABLE_SUBDIR || kind == VAYU_CPATH_CACHE_DB_FILE) {\n'
        '\t\t\tuint32_t want_uid = (uint32_t)owner, want_gid = (uint32_t)group, m = 0;\n'
        '\t\t\t(void)vayu_container_desired_dac(kind, (uint32_t)owner, (uint32_t)group,\n'
        '\t\t\t    0755u, &want_uid, &want_gid, &m);\n'
        '\t\t\towner = (uid_t)want_uid;\n'
        '\t\t\tgroup = (gid_t)want_gid;\n'
        '\t\t}\n'
        '\t}\n'
        '\treturn chown(path, owner, group);\n'
        '}\n'
        '\n'
        'static void\n'
        'container_manager_fixes(void)\n'
        '{\n'
        '\tchar bargs[VAYU_F38_BOOTARGS_BUF];\n'
        '\tsize_t bsz = sizeof(bargs) - 1;\n'
        '\tmemset(bargs, 0, sizeof(bargs));\n'
        '\tif (sysctlbyname("kern.bootargs", bargs, &bsz, NULL, 0) == 0) {\n'
        '\t\tbargs[bsz < sizeof(bargs) ? bsz : sizeof(bargs) - 1] = 0;\n'
        '\t\tif (vayu_f38_store_policy(bargs).container_dac_fix) {\n'
        '\t\t\tg_f38_cm_dac_fix = 1;\n'
        '\t\t\tsay("hakios: container manager: f38 runtime DAC fix enabled (vayu_container_dac_fix=1)\\n");\n'
        '\t\t}\n'
        '\t}\n'
        '\tClass cls = objc_getClass("MCMUserIdentityCache");\n'
        '\tMethod method = cls ? class_getClassMethod(cls, sel_registerName("personasAreSupported")) : NULL;\n'
        '\tIMP original = method ? method_getImplementation(method) : NULL;\n'
        '\n'
        '\tif (original == NULL || (uintptr_t)original != 0x1c3ea6298UL + slide) {\n'
        '\t\tsay("hakios: +[MCMUserIdentityCache personasAreSupported]: found %#lx, not what was expected; left alone\\n",\n'
        '\t\t    original ? (uintptr_t)original - slide : 0);\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tmethod_setImplementation(method, (IMP)personas_are_supported);\n'
        '\tsay("hakios: container manager: no personas\\n");\n'
        '}',
        "inject.c: add opt-in containermanagerd runtime DAC wrappers",
    )

    patch_once(
        path,
        'HAKIOS_INTERPOSE(f38_cm_mkdir, mkdir);',
        'HAKIOS_INTERPOSE(fb120_info_value, CFBundleGetValueForInfoDictionaryKey);',
        'HAKIOS_INTERPOSE(fb120_info_value, CFBundleGetValueForInfoDictionaryKey);\n'
        'HAKIOS_INTERPOSE(f38_cm_mkdir, mkdir);\n'
        'HAKIOS_INTERPOSE(f38_cm_chmod, chmod);\n'
        'HAKIOS_INTERPOSE(f38_cm_chown, chown);',
        "inject.c: wire __DATA,__interpose for f38_cm_{mkdir,chmod,chown}",
    )


# ==============================================================================
# 3. inject_fairplay.c (opt-in clean direct per-port fast-fail MIG + OOL cleanup + XPC)
# ==============================================================================

def patch_inject_fairplay_c(path: str) -> None:
    patch_once(
        path,
        '/* n03_f38_fp_hdr */',
        '#include <unistd.h>',
        '#include <unistd.h>\n#include "vayu_store_f38_logic.h" /* n03_f38_fp_hdr */',
        "inject_fairplay.c: include vayu_store_f38_logic.h",
    )

    patch_once(
        path,
        '/* n03_f38_fp_serve */',
        '__attribute__((constructor))\n'
        'static void\n'
        'hakios_fairplay_init(void)',
        '/* n03_f38_fp_serve */\n'
        'extern mach_port_t bootstrap_port;\n'
        'extern kern_return_t bootstrap_check_in(mach_port_t bp, const char *service_name, mach_port_t *server_port);\n'
        '\n'
        'typedef struct {\n'
        '\tmach_msg_header_t Head;\n'
        '\tNDR_record_t NDR;\n'
        '\tkern_return_t RetCode;\n'
        '} f38_fp_mig_reply_t;\n'
        '\n'
        'typedef struct {\n'
        '\tconst char *name;\n'
        '\tmach_port_t port;\n'
        '} f38_fp_port_ctx_t;\n'
        '\n'
        'static bool f38_fp_kernel_has_bridge(void)\n'
        '{\n'
        '\tstatic const char *const drivers[] = { "com_apple_driver_FairPlayIOKit", "AvpFairPlayDriver" };\n'
        '\tfor (unsigned i = 0; i < sizeof(drivers) / sizeof(drivers[0]); i++) {\n'
        '\t\tCFMutableDictionaryRef m = IOServiceMatching(drivers[i]);\n'
        '\t\tif (m != NULL) {\n'
        '\t\t\tio_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, m);\n'
        '\t\t\tif (MACH_PORT_VALID(svc)) {\n'
        '\t\t\t\tIOObjectRelease(svc);\n'
        '\t\t\t\treturn true;\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t}\n'
        '\treturn false;\n'
        '}\n'
        '\n'
        'static void *\n'
        'f38_fp_serve_port(void *arg)\n'
        '{\n'
        '\tf38_fp_port_ctx_t ctx = *(const f38_fp_port_ctx_t *)arg;\n'
        '\tunsigned long handled = 0;\n'
        '\n'
        '\tsay("hakios: fairplayd: f38 direct per-port fast-fail on %s (port %#x)\\n",\n'
        '\t    ctx.name, (unsigned)ctx.port);\n'
        '\tfor (;;) {\n'
        '\t\tunion {\n'
        '\t\t\tmach_msg_header_t Head;\n'
        '\t\t\tunsigned char space[8192];\n'
        '\t\t} req;\n'
        '\t\tkern_return_t kr = mach_msg(&req.Head, MACH_RCV_MSG, 0, sizeof(req), ctx.port,\n'
        '\t\t    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);\n'
        '\t\tif (kr != KERN_SUCCESS) {\n'
        '\t\t\tif (kr == MACH_RCV_INVALID_NAME || kr == MACH_RCV_PORT_DIED || kr == MACH_RCV_PORT_CHANGED) {\n'
        '\t\t\t\tbreak;\n'
        '\t\t\t}\n'
        '\t\t\tcontinue;\n'
        '\t\t}\n'
        '\t\tint id = req.Head.msgh_id;\n'
        '\t\tint complex = vayu_fairplay_mig_has_ool((uint32_t)req.Head.msgh_bits);\n'
        '\t\tmach_port_t reply = req.Head.msgh_remote_port;\n'
        '\t\thandled++;\n'
        '\t\tif (MACH_PORT_VALID(reply)) {\n'
        '\t\t\tf38_fp_mig_reply_t rep;\n'
        '\t\t\tmemset(&rep, 0, sizeof(rep));\n'
        '\t\t\trep.Head.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);\n'
        '\t\t\trep.Head.msgh_size = sizeof(rep);\n'
        '\t\t\trep.Head.msgh_remote_port = reply;\n'
        '\t\t\trep.Head.msgh_id = vayu_fairplay_mig_reply_id(id);\n'
        '\t\t\trep.NDR = NDR_record;\n'
        '\t\t\trep.RetCode = KERN_FAILURE;\n'
        '\t\t\tkr = mach_msg(&rep.Head, MACH_SEND_MSG, sizeof(rep), 0, MACH_PORT_NULL,\n'
        '\t\t\t    MACH_MSG_TIMEOUT_NONE, MACH_PORT_NULL);\n'
        '\t\t\tif (handled <= 32 || (handled % 100) == 0) {\n'
        '\t\t\t\tsay("hakios: fairplayd: f38 %s MIG %d (%s%s) -> KERN_FAILURE (send %#x, n=%lu)\\n",\n'
        '\t\t\t\t    ctx.name, id, vayu_fairplay_mig_describe(id),\n'
        '\t\t\t\t    complex ? ", ool-freed" : "", kr, handled);\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t\t/* Release OOL VM descriptors/vouchers on MIG 1200/1202 without touching receive/reply ports */\n'
        '\t\treq.Head.msgh_local_port = MACH_PORT_NULL;\n'
        '\t\treq.Head.msgh_remote_port = MACH_PORT_NULL;\n'
        '\t\treq.Head.msgh_bits &= ~(mach_msg_bits_t)(MACH_MSGH_BITS_LOCAL_MASK | MACH_MSGH_BITS_REMOTE_MASK);\n'
        '\t\tmach_msg_destroy(&req.Head);\n'
        '\t}\n'
        '\treturn NULL;\n'
        '}\n'
        '\n'
        'static void\n'
        'f38_fp_start_xpc_fast_fail(void)\n'
        '{\n'
        '\ttypedef void *(*create_fn_t)(const char *, dispatch_queue_t, uint64_t);\n'
        '\ttypedef void (*set_handler_fn_t)(void *, void (^)(void *));\n'
        '\ttypedef void (*conn_op_fn_t)(void *);\n'
        '\ttypedef void *(*get_type_fn_t)(void *);\n'
        '\tcreate_fn_t fn_create = (create_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service");\n'
        '\tset_handler_fn_t fn_set = (set_handler_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_set_event_handler");\n'
        '\tconn_op_fn_t fn_resume = (conn_op_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_resume");\n'
        '\tconn_op_fn_t fn_cancel = (conn_op_fn_t)dlsym(RTLD_DEFAULT, "xpc_connection_cancel");\n'
        '\tget_type_fn_t fn_type = (get_type_fn_t)dlsym(RTLD_DEFAULT, "xpc_get_type");\n'
        '\tvoid *type_conn = dlsym(RTLD_DEFAULT, "_xpc_type_connection");\n'
        '\tif (!fn_create || !fn_set || !fn_resume || !fn_cancel || !fn_type || !type_conn) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tstatic void *listener;\n'
        '\tdispatch_queue_t q = dispatch_queue_create("com.hakios.f38.fairplay.xpc", DISPATCH_QUEUE_SERIAL);\n'
        '\tlistener = fn_create("com.apple.fairplayd.xpc", q, 1ULL);\n'
        '\tif (listener == NULL) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tfn_set(listener, ^(void *event) {\n'
        '\t\tif (event != NULL && fn_type(event) == type_conn) {\n'
        '\t\t\tfn_set(event, ^(__unused void *msg) {});\n'
        '\t\t\tfn_resume(event);\n'
        '\t\t\tfn_cancel(event);\n'
        '\t\t}\n'
        '\t});\n'
        '\tfn_resume(listener);\n'
        '\tsay("hakios: fairplayd: f38 fast-failing peers on com.apple.fairplayd.xpc\\n");\n'
        '}\n'
        '\n'
        'static void\n'
        'f38_fp_serve_now(void)\n'
        '{\n'
        '\tstatic const char *const services[] = { "com.apple.fairplayd", "com.apple.fairplayd.versioned" };\n'
        '\tstatic f38_fp_port_ctx_t active[2];\n'
        '\tsize_t checked = 0;\n'
        '\tfor (size_t i = 0; i < 2; i++) {\n'
        '\t\tmach_port_t sp = MACH_PORT_NULL;\n'
        '\t\tif (bootstrap_check_in(bootstrap_port, services[i], &sp) == KERN_SUCCESS && MACH_PORT_VALID(sp)) {\n'
        '\t\t\tactive[checked].name = services[i];\n'
        '\t\t\tactive[checked].port = sp;\n'
        '\t\t\tchecked++;\n'
        '\t\t}\n'
        '\t}\n'
        '\tif (checked == 0) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tf38_fp_start_xpc_fast_fail();\n'
        '\tfor (size_t i = 0; i + 1 < checked; i++) {\n'
        '\t\tpthread_t tid;\n'
        '\t\tif (pthread_create(&tid, NULL, f38_fp_serve_port, &active[i]) == 0) {\n'
        '\t\t\tpthread_detach(tid);\n'
        '\t\t}\n'
        '\t}\n'
        '\tf38_fp_serve_port(&active[checked - 1]);\n'
        '}\n'
        '\n'
        '__attribute__((constructor))\n'
        'static void\n'
        'hakios_fairplay_init(void)',
        "inject_fairplay.c: add f38 direct per-port fast-fail MIG + OOL cleanup + XPC",
    )

    patch_once(
        path,
        '/* n03_f38_fp_gate */',
        '\ttracing = switch_is_on("vayu_fairplay_trace", arguments);\n'
        '\tplatform = switch_is_on("vayu_fairplay_env", arguments);\n'
        '\tif (!tracing && !platform) {\n'
        '\t\treturn;\n'
        '\t}',
        '\t/* n03_f38_fp_gate */\n'
        '\ttracing = switch_is_on("vayu_fairplay_trace", arguments);\n'
        '\tplatform = switch_is_on("vayu_fairplay_env", arguments);\n'
        '\t{\n'
        '\t\tvayu_f38_store_policy_t f38 = vayu_f38_store_policy(arguments);\n'
        '\t\tint watch_only = (getenv("ONEIOS_FP_WATCH_ONLY") != NULL) ? 1 : 0;\n'
        '\t\tint force_stub = (getenv("ONEIOS_FP_FORCE_STUB") != NULL) ? 1 : 0;\n'
        '\t\tvayu_fp_mode_t mode = vayu_fairplay_decide_mode(name, f38.fairplay_serve,\n'
        '\t\t    f38.fairplay_serve ? (f38_fp_kernel_has_bridge() ? 1 : 0) : 0, force_stub, watch_only);\n'
        '\t\tif (mode == VAYU_FP_MODE_SERVE_NOW && !tracing && !platform) {\n'
        '\t\t\tf38_fp_serve_now();\n'
        '\t\t\treturn;\n'
        '\t\t}\n'
        '\t}\n'
        '\tif (!tracing && !platform) {\n'
        '\t\treturn;\n'
        '\t}',
        "inject_fairplay.c: gate f38 FairPlay serve mode behind vayu_fairplay_serve / vayu_store_f38",
    )


# ==============================================================================
# 4. inject_store.c (opt-in preserve AMS cookies + nil FairPlay type + quiet)
# ==============================================================================

def patch_inject_store_c(path: str) -> None:
    patch_once(
        path,
        '/* n03_f38_store_hdr */',
        '#include <unistd.h>',
        '#include <sys/sysctl.h>\n#include <unistd.h>\n#include "vayu_store_f38_logic.h" /* n03_f38_store_hdr */',
        "inject_store.c: include sys/sysctl.h and vayu_store_f38_logic.h",
    )

    patch_once(
        path,
        '/* n03_f38_store_state */',
        'static CFStringRef storefront;',
        'static CFStringRef storefront;\nstatic int g_f38_native_cookies; /* n03_f38_store_state */\nstatic int g_f38_store_debug;',
        "inject_store.c: add g_f38_native_cookies / g_f38_store_debug flags",
    )

    patch_once(
        path,
        '/* n03_f38_cookies_pass */',
        'static void *\n'
        'new_addCookiesBlocking(id self, SEL cmd, void *account, void *client, void *bag, void *cleanup)\n'
        '{\n'
        '\t(void)self;\n'
        '\t(void)cmd;\n'
        '\t(void)account;\n'
        '\t(void)client;\n'
        '\t(void)bag;\n'
        '\t(void)cleanup;\n'
        '\tentered[COUNT_addCookiesBlocking]++;\n'
        '\treturned[COUNT_addCookiesBlocking]++;\n'
        '\tsay("hakios: store: INJECTED ams_addCookiesForAccount:...:cleanupGlobalCookies: answered with "\n'
        '\t    "NO COOKIES (not measured; the real one waits for ever on amsaccountsd)\\n");\n'
        '\treturn NULL;\n'
        '}',
        'static void *\n'
        'new_addCookiesBlocking(id self, SEL cmd, void *account, void *client, void *bag, void *cleanup)\n'
        '{\n'
        '\t/* n03_f38_cookies_pass */\n'
        '\tif (g_f38_native_cookies && old_addCookiesBlocking != NULL) {\n'
        '\t\tentered[COUNT_addCookiesBlocking]++;\n'
        '\t\tvoid *res = old_addCookiesBlocking(self, cmd, account, client, bag, cleanup);\n'
        '\t\treturned[COUNT_addCookiesBlocking]++;\n'
        '\t\treturn res;\n'
        '\t}\n'
        '\t(void)self;\n'
        '\t(void)cmd;\n'
        '\t(void)account;\n'
        '\t(void)client;\n'
        '\t(void)bag;\n'
        '\t(void)cleanup;\n'
        '\tentered[COUNT_addCookiesBlocking]++;\n'
        '\treturned[COUNT_addCookiesBlocking]++;\n'
        '\tsay("hakios: store: INJECTED ams_addCookiesForAccount:...:cleanupGlobalCookies: answered with "\n'
        '\t    "NO COOKIES (not measured; the real one waits for ever on amsaccountsd)\\n");\n'
        '\treturn NULL;\n'
        '}',
        "inject_store.c: preserve native cookies under vayu_store_native_cookies=1",
    )

    patch_once(
        path,
        '/* n03_f38_fp_nil */',
        'static id\n'
        'new_fpDeviceType(id self, SEL _cmd)\n'
        '{\n'
        '\t(void)self;\n'
        '\t(void)_cmd;\n'
        '\tentered[COUNT_fpDeviceType]++;\n'
        '\treturned[COUNT_fpDeviceType]++;\n'
        '\tsay("hakios: store: FairPlay device type answered INJECTED \\"" FAIRPLAY_DEVICE_TYPE "\\" "\n'
        '\t    "(not measured; the real one blocks for ever, see src/inject_fairplay.c)\\n");\n'
        '\treturn (id)fairplay_device_type;\n'
        '}',
        'static id\n'
        'new_fpDeviceType(id self, SEL _cmd)\n'
        '{\n'
        '\t(void)self;\n'
        '\t(void)_cmd;\n'
        '\tentered[COUNT_fpDeviceType]++;\n'
        '\treturned[COUNT_fpDeviceType]++;\n'
        '\t/* n03_f38_fp_nil */\n'
        '\tif (g_f38_native_cookies) {\n'
        '\t\treturn NULL;\n'
        '\t}\n'
        '\tsay("hakios: store: FairPlay device type answered INJECTED \\"" FAIRPLAY_DEVICE_TYPE "\\" "\n'
        '\t    "(not measured; the real one blocks for ever, see src/inject_fairplay.c)\\n");\n'
        '\treturn (id)fairplay_device_type;\n'
        '}',
        "inject_store.c: return nil for _sharedComponentFairPlayDeviceType under vayu_store_native_cookies=1",
    )

    patch_once(
        path,
        '/* n03_f38_store_init */',
        '\twho = name;\n'
        '\tsay("hakios: store(%s): ours is in, storefront to answer with is " STOREFRONT "\\n", name);\n'
        '\t{\n'
        '\t\tpthread_t thread;\n'
        '\n'
        '\t\tif (pthread_create(&thread, NULL, late_report, NULL) == 0) {\n'
        '\t\t\tpthread_detach(thread);\n'
        '\t\t}\n'
        '\t}',
        '\t/* n03_f38_store_init */\n'
        '\t{\n'
        '\t\tchar bargs[VAYU_F38_BOOTARGS_BUF];\n'
        '\t\tsize_t bsz = sizeof(bargs) - 1;\n'
        '\t\tmemset(bargs, 0, sizeof(bargs));\n'
        '\t\tif (sysctlbyname("kern.bootargs", bargs, &bsz, NULL, 0) == 0) {\n'
        '\t\t\tbargs[bsz < sizeof(bargs) ? bsz : sizeof(bargs) - 1] = 0;\n'
        '\t\t\tg_f38_native_cookies = vayu_f38_store_policy(bargs).native_cookies;\n'
        '\t\t\tg_f38_store_debug = vayu_f38_flag(bargs, "vayu_store_debug", 0);\n'
        '\t\t}\n'
        '\t}\n'
        '\twho = name;\n'
        '\tsay("hakios: store(%s): ours is in (f38_native_cookies=%d)\\n", name, g_f38_native_cookies);\n'
        '\tif (!g_f38_native_cookies || g_f38_store_debug) {\n'
        '\t\tpthread_t thread;\n'
        '\n'
        '\t\tif (pthread_create(&thread, NULL, late_report, NULL) == 0) {\n'
        '\t\t\tpthread_detach(thread);\n'
        '\t\t}\n'
        '\t}',
        "inject_store.c: parse f38 bootargs and suppress console-spam thread unless vayu_store_debug=1",
    )


# ==============================================================================
# 5. f11b_store/vayu_libmescal.m (8KB bootargs + void fix + AMSMescal class hooks)
# ==============================================================================

def patch_vayu_libmescal_m(path: str) -> None:
    patch_once(
        path,
        '/* n03_f38_mescal_hdr */',
        '#include "vayu_mescal_logic.h"',
        '#include "vayu_mescal_logic.h"\n#include "vayu_store_f38_logic.h" /* n03_f38_mescal_hdr */',
        "vayu_libmescal.m: include vayu_store_f38_logic.h",
    )

    # Fix compile/UB bug: static id vayu_hook_set_storefront_mt -> static void
    patch_once(
        path,
        '/* n03_f38_void_storefront_mt */',
        'static id\n'
        'vayu_hook_set_storefront_mt(id self, SEL _cmd, id storefront, id media_type)',
        'static void /* n03_f38_void_storefront_mt */\n'
        'vayu_hook_set_storefront_mt(id self, SEL _cmd, id storefront, id media_type)',
        "vayu_libmescal.m: fix non-void return UB on vayu_hook_set_storefront_mt",
    )

    # Add f38 state + reentrancy guard + +[AMSMescal signatureFromData:type:bag:error:] & signaturePromiseFromData:type:bag:
    patch_once(
        path,
        '/* n03_f38_mescal_class_hooks */',
        'static id (*g_orig_decode)(id, SEL, id, id, NSError **);',
        'static id (*g_orig_decode)(id, SEL, id, id, NSError **);\n'
        '/* n03_f38_mescal_class_hooks */\n'
        'static vayu_f38_store_policy_t g_f38_policy;\n'
        'static id (*g_orig_ams_mescal_sig)(id, SEL, id, long long, id, NSError **);\n'
        'static id (*g_orig_ams_mescal_promise)(id, SEL, id, long long, id);\n'
        'static __thread int g_vayu_in_mescal_sign;\n'
        'static char g_f38_mescal_class_hooked_key;',
        "vayu_libmescal.m: add f38 class-method hook originals & reentrancy guard",
    )

    patch_once(
        path,
        '/* n03_f38_mescal_class_impl */',
        'static id\n'
        'vayu_hook_ams_session_sign(id self, SEL _cmd, id data, id bag, NSError **error)\n'
        '{\n'
        '\tNSError *sign_error = nil;\n'
        '\tNSData *signature = vayu_sign_sync((NSData *)data, &sign_error);',
        '/* n03_f38_mescal_class_impl */\n'
        'static id\n'
        'vayu_hook_ams_mescal_sig(id self, SEL _cmd, id data, long long type, id bag, NSError **error)\n'
        '{\n'
        '\tif (!g_vayu_in_mescal_sign && [data isKindOfClass:[NSData class]]) {\n'
        '\t\tNSError *sign_error = nil;\n'
        '\t\tg_vayu_in_mescal_sign = 1;\n'
        '\t\tNSData *signature = vayu_sign_sync((NSData *)data, &sign_error);\n'
        '\t\tg_vayu_in_mescal_sign = 0;\n'
        '\t\tif (signature.length > 0) {\n'
        '\t\t\tos_log(OS_LOG_DEFAULT, "vayu-mescal[%s]: +[AMSMescal signatureFromData:type=%lld] %lu B -> %lu B",\n'
        '\t\t\t       g_prog, type, (unsigned long)[(NSData *)data length], (unsigned long)signature.length);\n'
        '\t\t\tif (error != NULL) {\n'
        '\t\t\t\t*error = nil;\n'
        '\t\t\t}\n'
        '\t\t\treturn signature;\n'
        '\t\t}\n'
        '\t\tos_log_error(OS_LOG_DEFAULT, "vayu-mescal[%s]: +[AMSMescal signatureFromData:type=%lld] failed (%{public}@)",\n'
        '\t\t             g_prog, type, sign_error.localizedDescription ?: @"?");\n'
        '\t\t/* Avoid stacked 22s retry inside AMSMescalSession when signer already failed */\n'
        '\t\tg_vayu_in_mescal_sign = 1;\n'
        '\t\tid fallback = g_orig_ams_mescal_sig(self, _cmd, data, type, bag, error);\n'
        '\t\tg_vayu_in_mescal_sign = 0;\n'
        '\t\treturn fallback;\n'
        '\t}\n'
        '\treturn g_orig_ams_mescal_sig(self, _cmd, data, type, bag, error);\n'
        '}\n'
        '\n'
        'static id\n'
        'vayu_hook_ams_mescal_promise(id self, SEL _cmd, id data, long long type, id bag)\n'
        '{\n'
        '\tif (!g_vayu_in_mescal_sign && [data isKindOfClass:[NSData class]]) {\n'
        '\t\tNSError *sign_error = nil;\n'
        '\t\tg_vayu_in_mescal_sign = 1;\n'
        '\t\tNSData *signature = vayu_sign_sync((NSData *)data, &sign_error);\n'
        '\t\tg_vayu_in_mescal_sign = 0;\n'
        '\t\tif (signature.length > 0) {\n'
        '\t\t\tClass pcls = objc_getClass("AMSPromise");\n'
        '\t\t\tSEL msel = sel_registerName("promiseWithResult:");\n'
        '\t\t\tIMP mimp = pcls != Nil ? class_getMethodImplementation(object_getClass((id)pcls), msel) : NULL;\n'
        '\t\t\tif (mimp != NULL) {\n'
        '\t\t\t\tid promise = ((id (*)(id, SEL, id))mimp)((id)pcls, msel, signature);\n'
        '\t\t\t\tif (promise != nil) {\n'
        '\t\t\t\t\tos_log(OS_LOG_DEFAULT, "vayu-mescal[%s]: +[AMSMescal signaturePromiseFromData:type=%lld] %lu B -> %lu B",\n'
        '\t\t\t\t\t       g_prog, type, (unsigned long)[(NSData *)data length], (unsigned long)signature.length);\n'
        '\t\t\t\t\treturn promise;\n'
        '\t\t\t\t}\n'
        '\t\t\t}\n'
        '\t\t}\n'
        '\t\tg_vayu_in_mescal_sign = 1;\n'
        '\t\tid fallback = g_orig_ams_mescal_promise(self, _cmd, data, type, bag);\n'
        '\t\tg_vayu_in_mescal_sign = 0;\n'
        '\t\treturn fallback;\n'
        '\t}\n'
        '\treturn g_orig_ams_mescal_promise(self, _cmd, data, type, bag);\n'
        '}\n'
        '\n'
        'static id\n'
        'vayu_hook_ams_session_sign(id self, SEL _cmd, id data, id bag, NSError **error)\n'
        '{\n'
        '\tif (g_vayu_in_mescal_sign) {\n'
        '\t\treturn g_orig_ams_session_sign(self, _cmd, data, bag, error);\n'
        '\t}\n'
        '\tNSError *sign_error = nil;\n'
        '\tNSData *signature = vayu_sign_sync((NSData *)data, &sign_error);',
        "vayu_libmescal.m: implement +[AMSMescal ...] hooks with long long type and reentrancy guard",
    )

    # Install +[AMSMescal ...] hooks when g_f38_policy.mescal_f38 is enabled
    patch_once(
        path,
        '/* n03_f38_install_mescal_class */',
        '\tif (!VAYU_HOOKED(g_orig_ssv_sign_async)) {\n'
        '\t\tg_orig_ssv_sign_async = (void (*)(id, SEL, id, void (^)(NSData *, NSError *)))vayu_hook_method(\n'
        '\t\t    "SSVFairPlaySAPSession", "signData:completionBlock:", (IMP)vayu_hook_ssv_sign_async);\n'
        '\t}',
        '\tif (!VAYU_HOOKED(g_orig_ssv_sign_async)) {\n'
        '\t\tg_orig_ssv_sign_async = (void (*)(id, SEL, id, void (^)(NSData *, NSError *)))vayu_hook_method(\n'
        '\t\t    "SSVFairPlaySAPSession", "signData:completionBlock:", (IMP)vayu_hook_ssv_sign_async);\n'
        '\t}\n'
        '\t/* n03_f38_install_mescal_class */\n'
        '\tif (g_f38_policy.mescal_f38) {\n'
        '\t\tClass mescal_cls = objc_getClass("AMSMescal");\n'
        '\t\tif (!VAYU_HOOKED(g_orig_ams_mescal_sig)) {\n'
        '\t\t\tg_orig_ams_mescal_sig = (id (*)(id, SEL, id, long long, id, NSError **))vayu_hook_class_method(\n'
        '\t\t\t    "AMSMescal", "signatureFromData:type:bag:error:", (IMP)vayu_hook_ams_mescal_sig);\n'
        '\t\t}\n'
        '\t\tif (!VAYU_HOOKED(g_orig_ams_mescal_promise)) {\n'
        '\t\t\tg_orig_ams_mescal_promise = (id (*)(id, SEL, id, long long, id))vayu_hook_class_method(\n'
        '\t\t\t    "AMSMescal", "signaturePromiseFromData:type:bag:", (IMP)vayu_hook_ams_mescal_promise);\n'
        '\t\t}\n'
        '\t\tif (mescal_cls != Nil && (VAYU_HOOKED(g_orig_ams_mescal_sig) || VAYU_HOOKED(g_orig_ams_mescal_promise))) {\n'
        '\t\t\tobjc_setAssociatedObject(mescal_cls, &g_f38_mescal_class_hooked_key, @YES,\n'
        '\t\t\t    OBJC_ASSOCIATION_RETAIN_NONATOMIC);\n'
        '\t\t\tsetenv("VAYU_MESCAL_F38_CLASS_HOOKED", "1", 1);\n'
        '\t\t}\n'
        '\t}',
        "vayu_libmescal.m: wire +[AMSMescal ...] hooks under vayu_mescal_f38=1",
    )

    # Fix 1024-byte kern.bootargs ENOMEM bug -> 8192 B + dynamic sysctl probe + strict opt-in gate
    patch_once(
        path,
        '/* n03_f38_mescal_bootargs */',
        'static void\n'
        'vayu_read_bootargs(char *buf, size_t cap)\n'
        '{\n'
        '\tif (buf == NULL || cap == 0) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tbuf[0] = \'\\0\';\n'
        '\tsize_t len = cap;\n'
        '\tif (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) != 0 || len == 0) {\n'
        '\t\tbuf[0] = \'\\0\';\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tbuf[cap - 1] = \'\\0\';\n'
        '}\n'
        '\n'
        'static void\n'
        'vayu_on_image_added(const struct mach_header *header, intptr_t slide)\n'
        '{\n'
        '\t(void)header;\n'
        '\t(void)slide;\n'
        '\tvayu_install_hooks();\n'
        '}\n'
        '\n'
        '__attribute__((constructor)) static void\n'
        'vayu_mescal_init(void)\n'
        '{\n'
        '\tconst char *prog = getprogname();\n'
        '\tg_prog = (prog != NULL && prog[0] != \'\\0\') ? prog : "?";\n'
        '\n'
        '\tchar bootargs[1024];\n'
        '\tvayu_read_bootargs(bootargs, sizeof(bootargs));\n'
        '\tg_policy = vayu_sapd_policy(bootargs);',
        '/* n03_f38_mescal_bootargs */\n'
        'static size_t\n'
        'vayu_read_bootargs(char *buf, size_t cap)\n'
        '{\n'
        '\tif (buf == NULL || cap == 0) {\n'
        '\t\treturn 0;\n'
        '\t}\n'
        '\tbuf[0] = \'\\0\';\n'
        '\tsize_t need = 0;\n'
        '\tif (sysctlbyname("kern.bootargs", NULL, &need, NULL, 0) == 0 && need > 0 && need < cap) {\n'
        '\t\tsize_t len = need;\n'
        '\t\tif (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) == 0 && len > 0) {\n'
        '\t\t\tbuf[len < cap ? len : cap - 1] = \'\\0\';\n'
        '\t\t\treturn strlen(buf);\n'
        '\t\t}\n'
        '\t}\n'
        '\tsize_t len = cap - 1;\n'
        '\tif (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) != 0 || len == 0) {\n'
        '\t\tbuf[0] = \'\\0\';\n'
        '\t\treturn 0;\n'
        '\t}\n'
        '\tbuf[len < cap ? len : cap - 1] = \'\\0\';\n'
        '\treturn strlen(buf);\n'
        '}\n'
        '\n'
        'static void\n'
        'vayu_on_image_added(const struct mach_header *header, intptr_t slide)\n'
        '{\n'
        '\t(void)header;\n'
        '\t(void)slide;\n'
        '\tvayu_install_hooks();\n'
        '}\n'
        '\n'
        '__attribute__((constructor)) static void\n'
        'vayu_mescal_init(void)\n'
        '{\n'
        '\tconst char *prog = getprogname();\n'
        '\tg_prog = (prog != NULL && prog[0] != \'\\0\') ? prog : "?";\n'
        '\n'
        '\tchar bootargs[VAYU_F38_BOOTARGS_BUF];\n'
        '\tsize_t raw_len = vayu_read_bootargs(bootargs, sizeof(bootargs));\n'
        '\tif (!vayu_f38_allow_long_bootargs(bootargs, raw_len, "vayu_mescal_f38")) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tg_f38_policy = vayu_f38_store_policy(bootargs);\n'
        '\tg_policy = vayu_sapd_policy(bootargs);',
        "vayu_libmescal.m: fix 1024-byte kern.bootargs ENOMEM bug (8KB + dynamic probe)",
    )


# ==============================================================================
# 6. f11b_store/vayu_sapd_wrap.c (8KB bootargs + Library/Caches/ipatool/sap)
# ==============================================================================

def patch_vayu_sapd_wrap_c(path: str) -> None:
    patch_once(
        path,
        '/* n03_f38_wrap_hdr */',
        '#include "vayu_mescal_logic.h"',
        '#include "vayu_mescal_logic.h"\n#include "vayu_store_f38_logic.h" /* n03_f38_wrap_hdr */',
        "vayu_sapd_wrap.c: include vayu_store_f38_logic.h",
    )

    patch_once(
        path,
        '/* n03_f38_wrap_bootargs_and_home */',
        'static void\n'
        'vayu_bootargs(char *buf, size_t cap)\n'
        '{\n'
        '\tif (buf == NULL || cap == 0) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tbuf[0] = \'\\0\';\n'
        '\tsize_t len = cap;\n'
        '\tif (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) != 0 || len == 0) {\n'
        '\t\tbuf[0] = \'\\0\';\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tbuf[cap - 1] = \'\\0\';\n'
        '}\n'
        '\n'
        '/* ---- file system predicates the pure logic asks for ---------------------------------------------- */\n'
        '\n'
        'static int\n'
        'vayu_exists(const char *path, void *ctx)\n'
        '{\n'
        '\t(void)ctx;\n'
        '\treturn path != NULL && access(path, F_OK) == 0;\n'
        '}\n'
        '\n'
        '/* <home>/apple-assets-v2 must be a directory: HOME is only useful when the assets are under it. */\n'
        'static int\n'
        'vayu_home_exists(const char *home, void *ctx)\n'
        '{\n'
        '\tchar probe[VAYU_PATH_MAX];\n'
        '\t(void)ctx;\n'
        '\tif (home == NULL) {\n'
        '\t\treturn 0;\n'
        '\t}\n'
        '\tif (!vayu_path_join(home, "apple-assets-v2", probe, sizeof(probe))) {\n'
        '\t\treturn 0;\n'
        '\t}\n'
        '\treturn access(probe, F_OK) == 0;\n'
        '}',
        '/* n03_f38_wrap_bootargs_and_home */\n'
        'static size_t\n'
        'vayu_bootargs(char *buf, size_t cap)\n'
        '{\n'
        '\tif (buf == NULL || cap == 0) {\n'
        '\t\treturn 0;\n'
        '\t}\n'
        '\tbuf[0] = \'\\0\';\n'
        '\tsize_t need = 0;\n'
        '\tif (sysctlbyname("kern.bootargs", NULL, &need, NULL, 0) == 0 && need > 0 && need < cap) {\n'
        '\t\tsize_t len = need;\n'
        '\t\tif (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) == 0 && len > 0) {\n'
        '\t\t\tbuf[len < cap ? len : cap - 1] = \'\\0\';\n'
        '\t\t\treturn strlen(buf);\n'
        '\t\t}\n'
        '\t}\n'
        '\tsize_t len = cap - 1;\n'
        '\tif (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) != 0 || len == 0) {\n'
        '\t\tbuf[0] = \'\\0\';\n'
        '\t\treturn 0;\n'
        '\t}\n'
        '\tbuf[len < cap ? len : cap - 1] = \'\\0\';\n'
        '\treturn strlen(buf);\n'
        '}\n'
        '\n'
        '/* ---- file system predicates the pure logic asks for ---------------------------------------------- */\n'
        '\n'
        'static int\n'
        'vayu_exists(const char *path, void *ctx)\n'
        '{\n'
        '\t(void)ctx;\n'
        '\treturn path != NULL && access(path, F_OK) == 0;\n'
        '}\n'
        '\n'
        '/* Check both <home>/Library/Caches/ipatool/sap/apple-assets-v2 (Rust/Go sapd) and <home>/apple-assets-v2. */\n'
        'static int\n'
        'vayu_home_exists(const char *home, void *ctx)\n'
        '{\n'
        '\tchar probe[VAYU_PATH_MAX];\n'
        '\t(void)ctx;\n'
        '\tif (home == NULL) {\n'
        '\t\treturn 0;\n'
        '\t}\n'
        '\tif (vayu_path_join(home, VAYU_SAPD_CACHE_REL, probe, sizeof(probe)) && access(probe, F_OK) == 0) {\n'
        '\t\treturn 1;\n'
        '\t}\n'
        '\tif (!vayu_path_join(home, VAYU_SAPD_LEGACY_REL, probe, sizeof(probe))) {\n'
        '\t\treturn 0;\n'
        '\t}\n'
        '\treturn access(probe, F_OK) == 0;\n'
        '}',
        "vayu_sapd_wrap.c: 8KB bootargs reader + Library/Caches/ipatool/sap/apple-assets-v2 probe",
    )

    patch_once(
        path,
        '/* n03_f38_wrap_main */',
        '\tchar bootargs[1024];\n'
        '\tvayu_bootargs(bootargs, sizeof(bootargs));\n'
        '\tint memlimit_mb = vayu_sapd_memlimit_mb(bootargs, getenv("VAYU_SAPD_MEMLIMIT_MB"));\n'
        '\t(void)vayu_raise_memlimit(memlimit_mb); /* best effort: never a reason to refuse to start */\n'
        '\n'
        '\tchar cands[VAYU_MAX_CANDIDATES][VAYU_PATH_MAX];\n'
        '\tsize_t n = vayu_sapd_real_candidates(self, cands);\n'
        '\tsize_t idx = vayu_choose_existing(cands, n, vayu_exists, NULL);\n'
        '\tif (idx == (size_t)-1) {\n'
        '\t\tfprintf(stderr, "vayu-sapd-wrap: no real signer next to %s (tried %zu paths)\\n", self, n);\n'
        '\t\treturn 127;\n'
        '\t}\n'
        '\tconst char *real = cands[idx];\n'
        '\n'
        '\tif (getenv("SAPD_HOME") == NULL && getenv("HOME") == NULL) {',
        '\t/* n03_f38_wrap_main */\n'
        '\tchar bootargs[VAYU_F38_BOOTARGS_BUF];\n'
        '\tsize_t raw_len = vayu_bootargs(bootargs, sizeof(bootargs));\n'
        '\tvayu_f38_store_policy_t f38 = vayu_f38_store_policy(bootargs);\n'
        '\tconst char *effective_args = vayu_f38_allow_long_bootargs(bootargs, raw_len, "vayu_sapd_home_fix")\n'
        '\t    ? bootargs : "";\n'
        '\tint memlimit_mb = vayu_sapd_memlimit_mb(effective_args, getenv("VAYU_SAPD_MEMLIMIT_MB"));\n'
        '\t(void)vayu_raise_memlimit(memlimit_mb); /* best effort: never a reason to refuse to start */\n'
        '\n'
        '\tchar cands[VAYU_MAX_CANDIDATES][VAYU_PATH_MAX];\n'
        '\tsize_t n = vayu_sapd_real_candidates(self, cands);\n'
        '\tsize_t idx = vayu_choose_existing(cands, n, vayu_exists, NULL);\n'
        '\tif (idx == (size_t)-1) {\n'
        '\t\tfprintf(stderr, "vayu-sapd-wrap: no real signer next to %s (tried %zu paths)\\n", self, n);\n'
        '\t\treturn 127;\n'
        '\t}\n'
        '\tconst char *real = cands[idx];\n'
        '\n'
        '\tif (getenv("SAPD_HOME") == NULL && (f38.sapd_home_fix || getenv("HOME") == NULL)) {',
        "vayu_sapd_wrap.c: 8KB bootargs gate & set SAPD_HOME under vayu_sapd_home_fix=1",
    )


# ==============================================================================
# 7. f11b_compat/vayu_shim_support.h (8KB bootargs + dynamic sysctl)
# ==============================================================================

def patch_vayu_shim_support_h(path: str) -> None:
    patch_once(
        path,
        '/* n03_f38_compat_hdr */',
        '#include "vayu_compat_logic.h"',
        '#include "vayu_compat_logic.h"\n#include "vayu_store_f38_logic.h" /* n03_f38_compat_hdr */',
        "vayu_shim_support.h: include vayu_store_f38_logic.h",
    )

    patch_once(
        path,
        '/* n03_f38_compat_boot_gate */',
        'static inline int\n'
        'vayu_shim_boot_gate(void)\n'
        '{\n'
        '\tchar bootargs[4096];\n'
        '\tsize_t size = sizeof(bootargs) - 1;\n'
        '\n'
        '\tmemset(bootargs, 0, sizeof(bootargs));\n'
        '\tif (sysctlbyname("kern.bootargs", bootargs, &size, NULL, 0) != 0)\n'
        '\t\treturn 0;\n'
        '\tif (size == 0 || size >= sizeof(bootargs))\n'
        '\t\treturn 0;\n'
        '\tbootargs[size] = \'\\0\';\n'
        '\treturn vayu_appleid_compat_enabled_c(bootargs);\n'
        '}',
        '/* n03_f38_compat_boot_gate */\n'
        'static inline int\n'
        'vayu_shim_boot_gate(void)\n'
        '{\n'
        '\tchar bootargs[VAYU_F38_BOOTARGS_BUF];\n'
        '\tsize_t size = sizeof(bootargs) - 1;\n'
        '\n'
        '\tmemset(bootargs, 0, sizeof(bootargs));\n'
        '\tif (sysctlbyname("kern.bootargs", bootargs, &size, NULL, 0) != 0)\n'
        '\t\treturn 0;\n'
        '\tif (size == 0 || size >= sizeof(bootargs))\n'
        '\t\treturn 0;\n'
        '\tbootargs[size] = \'\\0\';\n'
        '\tif (vayu_appleid_compat_enabled_c(bootargs))\n'
        '\t\treturn 1;\n'
        '\tif (vayu_f38_flag(bootargs, "vayu_store_f38", 0) &&\n'
        '\t    !vayu_f38_boot_arg_long(bootargs, "appleid_compat", NULL))\n'
        '\t\treturn 1;\n'
        '\treturn 0;\n'
        '}',
        "vayu_shim_support.h: bump kern.bootargs buffer to 8192 bytes + vayu_store_f38 support",
    )


# ==============================================================================
# 8. vayu_mescal_weather.m (compatibility with libhakios-mescal-full.dylib)
# ==============================================================================

def patch_vayu_mescal_weather_m(path: str) -> None:
    patch_once(
        path,
        '/* n03_f38_weather_hdr */',
        '#include <unistd.h>',
        '#include <mach-o/dyld.h>\n#include <unistd.h>\n#include "vayu_store_f38_logic.h" /* n03_f38_weather_hdr */',
        "vayu_mescal_weather.m: include mach-o/dyld.h and vayu_store_f38_logic.h",
    )

    patch_once(
        path,
        '/* n03_f38_weather_bootarg */',
        'static bool\n'
        'boot_arg(const char *name)\n'
        '{\n'
        '\tchar args[8192];\n'
        '\tchar want[64];\n'
        '\tsize_t size = sizeof(args) - 1;\n'
        '\tsize_t len;\n'
        '\n'
        '\tif (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || size == 0) {\n'
        '\t\treturn false;\n'
        '\t}\n'
        '\targs[sizeof(args) - 1] = \'\\0\';\n'
        '\tsnprintf(want, sizeof(want), "%s=", name);\n'
        '\tlen = strlen(want);\n'
        '\tfor (const char *at = strstr(args, want); at != NULL; at = strstr(at + len, want)) {\n'
        '\t\tif (strtol(at + len, NULL, 10) != 0) {\n'
        '\t\t\treturn true;\n'
        '\t\t}\n'
        '\t}\n'
        '\treturn false;\n'
        '}',
        '/* n03_f38_weather_bootarg */\n'
        'static bool\n'
        'read_bootargs_buf(char *args, size_t cap)\n'
        '{\n'
        '\tsize_t size = cap - 1;\n'
        '\tmemset(args, 0, cap);\n'
        '\tif (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || size == 0) {\n'
        '\t\targs[0] = \'\\0\';\n'
        '\t\treturn false;\n'
        '\t}\n'
        '\targs[size < cap ? size : cap - 1] = \'\\0\';\n'
        '\treturn true;\n'
        '}\n'
        '\n'
        'static bool\n'
        'boot_arg(const char *name)\n'
        '{\n'
        '\tchar args[VAYU_F38_BOOTARGS_BUF];\n'
        '\tif (!read_bootargs_buf(args, sizeof(args))) {\n'
        '\t\treturn false;\n'
        '\t}\n'
        '\treturn vayu_f38_flag(args, name, 0) != 0;\n'
        '}',
        "vayu_mescal_weather.m: fix word-boundary and last-wins boot_arg() parsing",
    )

    patch_once(
        path,
        '/* n03_f38_weather_ephemeral */',
        '\t[[[NSURLSession sharedSession] dataTaskWithRequest:request',
        '\t/* n03_f38_weather_ephemeral */\n'
        '\tstatic NSURLSession *wsession;\n'
        '\tstatic dispatch_once_t wonce;\n'
        '\tdispatch_once(&wonce, ^{\n'
        '\t\tNSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];\n'
        '\t\tcfg.connectionProxyDictionary = @{};\n'
        '\t\tcfg.URLCache = nil;\n'
        '\t\tcfg.HTTPCookieStorage = nil;\n'
        '\t\tcfg.timeoutIntervalForRequest = 20.0;\n'
        '\t\tcfg.timeoutIntervalForResource = 20.0;\n'
        '\t\twsession = [NSURLSession sessionWithConfiguration:cfg];\n'
        '\t});\n'
        '\t[[wsession dataTaskWithRequest:request',
        "vayu_mescal_weather.m: use dedicated ephemeral NSURLSession instead of sharedSession",
    )

    patch_once(
        path,
        '/* n03_f38_weather_compat_init */',
        '__attribute__((constructor))\n'
        'static void\n'
        'hakios_weather_mescal_start(void)\n'
        '{\n'
        '\tconst char *name = getprogname();\n'
        '\tbool all = boot_arg("vayu_weather_mescal_all");\n'
        '\tClass mescal;\n'
        '\n'
        '\tif (!boot_arg("vayu_weather_mescal")) {\n'
        '\t\treturn;                 /* (default 0: nothing of this is on) */\n'
        '\t}\n'
        '\tif (!all && !is_weather(name)) {\n'
        '\t\tsay("hakios: mescal-weather: not Weather\'s (\\"%s\\"): nothing hooked\\n", name != NULL ? name : "(null)");\n'
        '\t\treturn;\n'
        '\t}\n'
        '\t/*\n'
        '\t * The classes say whether AMS is here at all: a process the kernel inserted this into for another\n'
        '\t * reason has none of them, and then there is nothing to hook (and no AMS to hook it through).\n'
        '\t */\n'
        '\tours = objc_getClass("AMSMescal") != Nil;\n'
        '\tsay("hakios: mescal-weather: in \\"%s\\"%s, sapd at %s\\n", name != NULL ? name : "(null)",\n'
        '\t    ours ? "" : " (no AMS Mescal here: nothing to do)", SAPD_URL);\n'
        '\tif (!ours) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tmescal = objc_getClass("AMSMescal");\n'
        '\told_signature_from_data = (id (*)(id, SEL, id, long long, id, NSError **))hook_class_method(mescal,\n'
        '\t    "signatureFromData:type:bag:error:", (IMP)new_signature_from_data);\n'
        '\told_signature_promise = (id (*)(id, SEL, id, long long, id))hook_class_method(mescal,\n'
        '\t    "signaturePromiseFromData:type:bag:", (IMP)new_signature_promise);\n'
        '}',
        '/* n03_f38_weather_compat_init */\n'
        'static bool g_weather_hooked;\n'
        '\n'
        'static void\n'
        'hakios_weather_try_install(void)\n'
        '{\n'
        '\tClass mescal;\n'
        '\tif (g_weather_hooked) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tif (getenv("VAYU_MESCAL_F38_CLASS_HOOKED") != NULL) {\n'
        '\t\tsay("hakios: mescal-weather: yielding to libhakios-mescal-full.dylib (+[AMSMescal] already hooked)\\n");\n'
        '\t\tg_weather_hooked = true;\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tmescal = objc_getClass("AMSMescal");\n'
        '\tif (mescal == Nil) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tours = true;\n'
        '\tg_weather_hooked = true;\n'
        '\told_signature_from_data = (id (*)(id, SEL, id, long long, id, NSError **))hook_class_method(mescal,\n'
        '\t    "signatureFromData:type:bag:error:", (IMP)new_signature_from_data);\n'
        '\told_signature_promise = (id (*)(id, SEL, id, long long, id))hook_class_method(mescal,\n'
        '\t    "signaturePromiseFromData:type:bag:", (IMP)new_signature_promise);\n'
        '}\n'
        '\n'
        'static void\n'
        'hakios_weather_on_image(const struct mach_header *mh, intptr_t slide)\n'
        '{\n'
        '\t(void)mh;\n'
        '\t(void)slide;\n'
        '\thakios_weather_try_install();\n'
        '}\n'
        '\n'
        '__attribute__((constructor))\n'
        'static void\n'
        'hakios_weather_mescal_start(void)\n'
        '{\n'
        '\tconst char *name = getprogname();\n'
        '\tchar args[VAYU_F38_BOOTARGS_BUF];\n'
        '\tint mescal_full_hooked = (getenv("VAYU_MESCAL_F38_CLASS_HOOKED") != NULL) ? 1 : 0;\n'
        '\n'
        '\tif (!read_bootargs_buf(args, sizeof(args))) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tif (!vayu_weather_should_hook(args, name, mescal_full_hooked)) {\n'
        '\t\treturn;\n'
        '\t}\n'
        '\tsay("hakios: mescal-weather: armed in \\"%s\\", sapd at %s\\n", name != NULL ? name : "(null)", SAPD_URL);\n'
        '\thakios_weather_try_install();\n'
        '\t_dyld_register_func_for_add_image(hakios_weather_on_image);\n'
        '}',
        "vayu_mescal_weather.m: add lazy image hook + yield cleanly when libhakios-mescal-full.dylib owns +[AMSMescal]",
    )


def main() -> int:
    ap = argparse.ArgumentParser(description="Apply f38 App Store / FairPlay / Mescal / Container DAC patches")
    ap.add_argument("--root", help="Test/staging root containing ul/src, f11b_store, f11b_compat, f11b_weather")
    ap.add_argument("--ul-src", help="Path to userland/src directory")
    ap.add_argument("--store-dir", help="Path to f11b_store directory")
    ap.add_argument("--compat-dir", help="Path to f11b_compat directory")
    ap.add_argument("--weather-file", help="Path to vayu_mescal_weather.m")
    args = ap.parse_args()

    ul_src = args.ul_src or (os.path.join(args.root, "ul", "src") if args.root else "/mnt/rb3/hakios-spill/i16-f12/ul/userland/src")
    store_dir = args.store_dir or (os.path.join(args.root, "f11b_store") if args.root else "/mnt/rb3/hakios-spill/f11b-build/store")
    compat_dir = args.compat_dir or (os.path.join(args.root, "f11b_compat") if args.root else "/mnt/rb3/hakios-spill/f11b-build/compat")
    weather_file = args.weather_file or (os.path.join(args.root, "f11b_weather", "vayu_mescal_weather.m") if args.root else None)

    print("=== apply_n03_appstore.py (round f38) ===")
    if not os.path.exists(LOGIC_HDR_SRC):
        raise FileNotFoundError(f"Missing {LOGIC_HDR_SRC}")

    if os.path.isdir(ul_src):
        install_header(ul_src)
        for fn, fn_patch in [
            ("init.c", patch_init_c),
            ("inject.c", patch_inject_c),
            ("inject_fairplay.c", patch_inject_fairplay_c),
            ("inject_store.c", patch_inject_store_c),
        ]:
            fp = os.path.join(ul_src, fn)
            if os.path.isfile(fp):
                fn_patch(fp)
            else:
                print(f"  [WARN] missing {fp}")

    if os.path.isdir(store_dir):
        install_header(store_dir)
        for fn, fn_patch in [
            ("vayu_libmescal.m", patch_vayu_libmescal_m),
            ("vayu_sapd_wrap.c", patch_vayu_sapd_wrap_c),
        ]:
            fp = os.path.join(store_dir, fn)
            if os.path.isfile(fp):
                fn_patch(fp)
            else:
                print(f"  [WARN] missing {fp}")

    if os.path.isdir(compat_dir):
        install_header(compat_dir)
        fp = os.path.join(compat_dir, "vayu_shim_support.h")
        if os.path.isfile(fp):
            patch_vayu_shim_support_h(fp)
        else:
            print(f"  [WARN] missing {fp}")

    if weather_file and os.path.isfile(weather_file):
        install_header(os.path.dirname(weather_file))
        patch_vayu_mescal_weather_m(weather_file)

    print("=== [DONE] n03 App Store / FairPlay / Mescal / DAC patches applied cleanly ===")
    return 0


if __name__ == "__main__":
    sys.exit(main())
