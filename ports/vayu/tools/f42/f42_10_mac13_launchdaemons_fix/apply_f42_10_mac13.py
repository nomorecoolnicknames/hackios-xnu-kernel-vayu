#!/usr/bin/env python3
"""
F42-10 Idempotent 2-Pass Brace-Checked Patcher for XNU `getattrlistbulk(2)`
`MNT_UNION` Traversal on HakiOS / POCO X3 Pro (`vayu`, SM8150,
`/mnt/rb3/hakios-spill/mac-f12/tree` on top of `f42-08`).

Root cause proven by live `mac13-f42` RAM-probe (`5141 status` ->
`union_fix=1 clr=0 trav=0 gpu=0/0 frames=0`):
  - macOS 13.4 `/sbin/launchd` imports `_fts_open$INODE64` / `_fts_read$INODE64`
    (verified via `llvm-nm -u`), whose `libsystem_c.dylib` `fts_build()` ->
    `advance_directory()` enumerates directories via **`getattrlistbulk(2)`**,
    NOT `getdirentries64(2)`.
  - Unlike `lookup()`, `getdirentries64()`, `getdirentriesattr()`, and `searchfs()`,
    Apple XNU's `getattrlistbulk()` (`bsd/vfs/vfs_attrlist.c:4040-4274`) has ZERO
    `CONFIG_UNION_MOUNTS` / `lookup_traverse_union()` traversal!
  - Consequently, `macos_bt_jobs()`'s 1-file `MNT_UNION` `bindfs` mount on
    `/System/Library/LaunchDaemons` (`com.apple.bluetoothd.plist`) returned EOF
    after 1 entry and completely hid all `aqua-final/LaunchDaemons` (`WindowServer`,
    `cfprefsd`, `loginwindow`, `launchservicesd`, `powerd`, `coreservicesd`),
    and the same applied to stacked `wifi`/`cam`/`bio`/`safari` `MNT_UNION` mounts.

Fixes applied (strictly opt-in, default=0, behind `vayu_union_eof_fix=1` / `vayu_mac_f42=1`):
  1. `bsd/vfs/vfs_syscalls.c`:
     - Exports `vayu_vfs_union_eof_fix_enabled()`, `vayu_vfs_union_note_bulk_traverse()`,
       and `vayu_vfs_union_bulk_count()`, and adds `bulk_traversals=%llu` to
       read-only `kern.vayu_union_eof_fix` sysctl.
  2. `bsd/vfs/vfs_attrlist.c` (`getattrlistbulk()`):
     - Adds race-free `get_from_fd:` recheck under `FV_LOCK(fvdata)` when
       `fp_get_data(fp) != dvp` (mirrors `getdirentries_common()`).
     - Adds `CONFIG_UNION_MOUNTS` traversal on `error == 0 && count == 0 && eofflag != 0`
       when `(dvp->v_mount->mnt_flag & MNT_UNION) != 0` and `!(uap->options & FSOPT_LIST_SNAPSHOT)`:
       calls `lookup_traverse_union(dvp, &uvp, ctx)`, verifies `VDIR`, MAC readdir,
       and `vnode_authorize(uvp, NULL, action, ctx)` BEFORE mutating `fp`, then swaps
       `fp_set_data(fp, uvp)` with proper `vnode_ref_ext`/`vnode_rele_internal`/`vnode_put`
       balance, resets `fvdata` + `fg_offset = 0`, increments `vayu_union_bulk_traversals`,
       and loops to `unionread:` (bounded by `union_hops < 16`).
     - Adds zero-offset EOF guard so an upper union FS returning `uio_offset == 0`
       at EOF cannot trigger `!fp->fp_glob->fg_offset` reset loop on the next call.
  3. `bsd/dev/vayu_usbnet_ecm.c`:
     - Exposes `bulk=%llu` in TCP `5141 status` output:
       `status: union_fix=%d clr=%llu trav=%llu bulk=%llu gpu=%u/%u frames=%llu mux=%d vid=%04x fifo=%d`

Usage:
  python3 apply_f42_10_mac13.py --root /mnt/rb3/hakios-spill/mac-f12/tree [--check]
"""

from __future__ import annotations

import argparse
import pathlib
import sys


def check_c_braces(text: str, label: str) -> None:
    """Verify balanced {}, (), [] outside C/C++ comments, strings, and char literals."""
    depth_brace = 0
    depth_paren = 0
    depth_brack = 0
    i = 0
    n = len(text)
    line = 1
    in_line_comment = False
    in_block_comment = False
    in_str = False
    in_chr = False

    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""

        if ch == "\n":
            line += 1
            in_line_comment = False
            i += 1
            continue

        if in_line_comment:
            i += 1
            continue

        if in_block_comment:
            if ch == "*" and nxt == "/":
                in_block_comment = False
                i += 2
            else:
                i += 1
            continue

        if in_str:
            if ch == "\\" and i + 1 < n:
                if nxt == "\n":
                    line += 1
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue

        if in_chr:
            if ch == "\\" and i + 1 < n:
                if nxt == "\n":
                    line += 1
                i += 2
                continue
            if ch == "'":
                in_chr = False
            i += 1
            continue

        if ch == "/" and nxt == "/":
            in_line_comment = True
            i += 2
            continue
        if ch == "/" and nxt == "*":
            in_block_comment = True
            i += 2
            continue
        if ch == '"':
            in_str = True
            i += 1
            continue
        if ch == "'":
            in_chr = True
            i += 1
            continue

        if ch == "{":
            depth_brace += 1
        elif ch == "}":
            depth_brace -= 1
            if depth_brace < 0:
                raise RuntimeError(f"[brace-check:{label}] negative '}}' at line {line}")
        elif ch == "(":
            depth_paren += 1
        elif ch == ")":
            depth_paren -= 1
            if depth_paren < 0:
                raise RuntimeError(f"[brace-check:{label}] negative ')' at line {line}")
        elif ch == "[":
            depth_brack += 1
        elif ch == "]":
            depth_brack -= 1
            if depth_brack < 0:
                raise RuntimeError(f"[brace-check:{label}] negative ']' at line {line}")

        i += 1

    if in_block_comment or in_str or in_chr:
        raise RuntimeError(f"[brace-check:{label}] unterminated comment/literal at EOF")
    if depth_brace != 0 or depth_paren != 0 or depth_brack != 0:
        raise RuntimeError(
            f"[brace-check:{label}] unbalanced delimiters at EOF: "
            f"{{}}={depth_brace} ()={depth_paren} []={depth_brack}"
        )


def patch_once(text: str, marker: str, anchor: str, replacement: str, label: str) -> tuple[str, bool]:
    if marker in text:
        return text, False
    count = text.count(anchor)
    if count == 0:
        raise RuntimeError(f"[{label}] anchor not found:\n{anchor}")
    if count != 1:
        raise RuntimeError(f"[{label}] anchor matched {count} times (expected 1):\n{anchor}")
    return text.replace(anchor, replacement, 1), True


def patch_file(path: pathlib.Path, ops: list[tuple[str, str, str, str]], check_only: bool) -> bool:
    if not path.is_file():
        raise FileNotFoundError(f"Missing target file: {path}")
    orig = path.read_text(encoding="utf-8")
    cur = orig
    changed = False
    for marker, anchor, replacement, label in ops:
        cur, did = patch_once(cur, marker, anchor, replacement, f"{path.name}:{label}")
        if did:
            changed = True
    check_c_braces(cur, path.name)
    if changed and not check_only:
        path.write_text(cur, encoding="utf-8")
    return changed


def patch_vfs_syscalls(root: pathlib.Path, check_only: bool) -> bool:
    path = root / "bsd" / "vfs" / "vfs_syscalls.c"
    ops = [
        (
            "F42_10_MAC13_UNION_BULK_HELPERS",
            "static uint64_t vayu_union_eof_traversals;\n\n"
            "static bool\n"
            "vayu_union_eof_fix_enabled(void)",
            "static uint64_t vayu_union_eof_traversals;\n"
            "static uint64_t vayu_union_bulk_traversals; /* F42_10_MAC13_UNION_BULK_HELPERS */\n\n"
            "static bool\n"
            "vayu_union_eof_fix_enabled(void)",
            "union_bulk_counter_var",
        ),
        (
            "F42_10_MAC13_UNION_BULK_EXPORTS",
            "static int\n"
            "sysctl_vayu_union_eof_fix SYSCTL_HANDLER_ARGS\n"
            "{\n"
            "\tchar buf[96];\n"
            "\tuint64_t clears = 0, trav = 0;\n"
            "\tint en = 0;\n"
            "\t(void)oidp;\n"
            "\t(void)arg1;\n"
            "\t(void)arg2;\n"
            "\tif (req->newptr != USER_ADDR_NULL) {\n"
            "\t\treturn EPERM;\n"
            "\t}\n"
            "\tvayu_vfs_union_stats(&clears, &trav, &en);\n"
            '\tsnprintf(buf, sizeof(buf), "enabled=%d eof_clears=%llu traversals=%llu",\n'
            "\t    en, (unsigned long long)clears, (unsigned long long)trav);\n"
            "\treturn SYSCTL_OUT(req, buf, strlen(buf) + 1);\n"
            "}",
            "/* F42_10_MAC13_UNION_BULK_EXPORTS: shared with bsd/vfs/vfs_attrlist.c getattrlistbulk() */\n"
            "bool vayu_vfs_union_eof_fix_enabled(void);\n"
            "bool\n"
            "vayu_vfs_union_eof_fix_enabled(void)\n"
            "{\n"
            "\treturn vayu_union_eof_fix_enabled();\n"
            "}\n\n"
            "void vayu_vfs_union_note_bulk_traverse(void);\n"
            "void\n"
            "vayu_vfs_union_note_bulk_traverse(void)\n"
            "{\n"
            "\tos_atomic_inc(&vayu_union_bulk_traversals, relaxed);\n"
            "}\n\n"
            "uint64_t vayu_vfs_union_bulk_count(void);\n"
            "uint64_t\n"
            "vayu_vfs_union_bulk_count(void)\n"
            "{\n"
            "\treturn os_atomic_load(&vayu_union_bulk_traversals, relaxed);\n"
            "}\n\n"
            "static int\n"
            "sysctl_vayu_union_eof_fix SYSCTL_HANDLER_ARGS\n"
            "{\n"
            "\tchar buf[128];\n"
            "\tuint64_t clears = 0, trav = 0, bulk = 0;\n"
            "\tint en = 0;\n"
            "\t(void)oidp;\n"
            "\t(void)arg1;\n"
            "\t(void)arg2;\n"
            "\tif (req->newptr != USER_ADDR_NULL) {\n"
            "\t\treturn EPERM;\n"
            "\t}\n"
            "\tvayu_vfs_union_stats(&clears, &trav, &en);\n"
            "\tbulk = vayu_vfs_union_bulk_count();\n"
            '\tsnprintf(buf, sizeof(buf), "enabled=%d eof_clears=%llu traversals=%llu bulk_traversals=%llu",\n'
            "\t    en, (unsigned long long)clears, (unsigned long long)trav, (unsigned long long)bulk);\n"
            "\treturn SYSCTL_OUT(req, buf, strlen(buf) + 1);\n"
            "}",
            "union_bulk_exports_and_sysctl",
        ),
    ]
    return patch_file(path, ops, check_only)


def patch_vfs_attrlist(root: pathlib.Path, check_only: bool) -> bool:
    path = root / "bsd" / "vfs" / "vfs_attrlist.c"
    ops = [
        (
            "F42_10_MAC13_ATTRLISTBULK_EXTERNS",
            "int\n"
            "getattrlistbulk(proc_t p, struct getattrlistbulk_args *uap, int32_t *retval)\n"
            "{\n"
            "\tstruct attrlist al;\n"
            "\tvnode_t dvp = NULLVP;\n"
            "\tstruct fileproc *fp;\n"
            "\tstruct fd_vn_data *fvdata;\n"
            "\tvfs_context_t ctx;\n"
            "\tuthread_t ut;\n"
            "\tenum uio_seg segflg;\n"
            "\tint count;\n"
            "\tuio_t auio = NULL;\n"
            "\tuio_stackbuf_t uio_buf[(UIO_SIZEOF(1) + sizeof(uio_stackbuf_t) - 1) / sizeof(uio_stackbuf_t)];\n"
            "\tkauth_action_t action;\n"
            "\tint eofflag;\n"
            "\tuint64_t options;\n"
            "\tint error;\n\n"
            "\t*retval = 0;\n\n"
            "\terror = fp_getfvp(p, uap->dirfd, &fp, &dvp);",
            "#if CONFIG_UNION_MOUNTS\n"
            "/* F42_10_MAC13_ATTRLISTBULK_EXTERNS: opt-in MNT_UNION traversal for getattrlistbulk(2) */\n"
            "extern bool vayu_vfs_union_eof_fix_enabled(void);\n"
            "extern void vayu_vfs_union_note_bulk_traverse(void);\n"
            "#endif /* CONFIG_UNION_MOUNTS */\n\n"
            "int\n"
            "getattrlistbulk(proc_t p, struct getattrlistbulk_args *uap, int32_t *retval)\n"
            "{\n"
            "\tstruct attrlist al;\n"
            "\tvnode_t dvp = NULLVP;\n"
            "\tstruct fileproc *fp;\n"
            "\tstruct fd_vn_data *fvdata;\n"
            "\tvfs_context_t ctx;\n"
            "\tuthread_t ut;\n"
            "\tenum uio_seg segflg;\n"
            "\tint count;\n"
            "\tuio_t auio = NULL;\n"
            "\tuio_stackbuf_t uio_buf[(UIO_SIZEOF(1) + sizeof(uio_stackbuf_t) - 1) / sizeof(uio_stackbuf_t)];\n"
            "\tkauth_action_t action;\n"
            "\tint eofflag;\n"
            "\tuint64_t options;\n"
            "\tint error;\n"
            "#if CONFIG_UNION_MOUNTS\n"
            "\tint union_hops = 0;\n"
            "#endif /* CONFIG_UNION_MOUNTS */\n\n"
            "\t*retval = 0;\n\n"
            "#if CONFIG_UNION_MOUNTS\n"
            "get_from_fd:\n"
            "#endif /* CONFIG_UNION_MOUNTS */\n"
            "\terror = fp_getfvp(p, uap->dirfd, &fp, &dvp);",
            "getattrlistbulk_header_and_retry",
        ),
        (
            "F42_10_MAC13_ATTRLISTBULK_FV_RECHECK",
            "\tFV_LOCK(fvdata);\n\n"
            "\t/*\n"
            "\t * getattrlistbulk(2) maintains its offset in fv_offset. However\n"
            "\t * if the offset in the file glob is set (or reset) to 0, the directory\n"
            "\t * traversal needs to be restarted (Any existing state in the\n"
            "\t * directory buffer is removed as well).\n"
            "\t */\n"
            "\tif (!fp->fp_glob->fg_offset) {\n"
            "\t\tfvdata->fv_offset = 0;\n"
            "\t\tkfree_data(fvdata->fv_buf, fvdata->fv_bufallocsiz);\n"
            "\t\tfvdata->fv_bufsiz = 0;\n"
            "\t\tfvdata->fv_bufdone = 0;\n"
            "\t\tfvdata->fv_soff = 0;\n"
            "\t\tfvdata->fv_eoff = 0;\n"
            "\t\tfvdata->fv_eofflag = 0;\n"
            "\t}\n\n"
            "\tauio = uio_createwithbuffer(1, fvdata->fv_offset, segflg, UIO_READ,",
            "\tFV_LOCK(fvdata);\n\n"
            "#if CONFIG_UNION_MOUNTS\n"
            "\t/* F42_10_MAC13_ATTRLISTBULK_FV_RECHECK: retry if another thread traversed union on this fd */\n"
            "\tif (vayu_vfs_union_eof_fix_enabled() &&\n"
            "\t    (uap->options & FSOPT_LIST_SNAPSHOT) == 0 &&\n"
            "\t    (vnode_t)fp_get_data(fp) != dvp) {\n"
            "\t\tFV_UNLOCK(fvdata);\n"
            "\t\tvnode_put(dvp);\n"
            "\t\tdvp = NULLVP;\n"
            "\t\tfile_drop(uap->dirfd);\n"
            "\t\tgoto get_from_fd;\n"
            "\t}\n"
            "#endif /* CONFIG_UNION_MOUNTS */\n\n"
            "\t/*\n"
            "\t * getattrlistbulk(2) maintains its offset in fv_offset. However\n"
            "\t * if the offset in the file glob is set (or reset) to 0, the directory\n"
            "\t * traversal needs to be restarted (Any existing state in the\n"
            "\t * directory buffer is removed as well).\n"
            "\t */\n"
            "\tif (!fp->fp_glob->fg_offset) {\n"
            "\t\tfvdata->fv_offset = 0;\n"
            "\t\tkfree_data(fvdata->fv_buf, fvdata->fv_bufallocsiz);\n"
            "\t\tfvdata->fv_bufsiz = 0;\n"
            "\t\tfvdata->fv_bufdone = 0;\n"
            "\t\tfvdata->fv_soff = 0;\n"
            "\t\tfvdata->fv_eoff = 0;\n"
            "\t\tfvdata->fv_eofflag = 0;\n"
            "\t}\n\n"
            "#if CONFIG_UNION_MOUNTS\n"
            "unionread:\n"
            "#endif /* CONFIG_UNION_MOUNTS */\n"
            "\tauio = uio_createwithbuffer(1, fvdata->fv_offset, segflg, UIO_READ,",
            "getattrlistbulk_fv_recheck_and_label",
        ),
        (
            "F42_10_MAC13_ATTRLISTBULK_UNION",
            "\tif (count) {\n"
            "\t\tfvdata->fv_offset = uio_offset(auio);\n"
            "\t\tfp->fp_glob->fg_offset = fvdata->fv_offset;\n"
            "\t\t*retval = count;\n"
            "\t\terror = 0;\n"
            "\t} else if (!error && !eofflag) {\n"
            "\t\t/*\n"
            "\t\t * This just means the buffer was too small to fit even a\n"
            "\t\t * single entry.\n"
            "\t\t */\n"
            "\t\terror = ERANGE;\n"
            "\t}",
            "#if CONFIG_UNION_MOUNTS\n"
            "\t/*\n"
            "\t * F42_10_MAC13_ATTRLISTBULK_UNION: traverse MNT_UNION mount stack on EOF with\n"
            "\t * count == 0 so macOS 13 launchd (fts_read -> getattrlistbulk) sees lower layers\n"
            "\t * (aqua-final LaunchDaemons/LaunchAgents + stacked wifi/cam/bio/bt bindfs).\n"
            "\t * Strictly opt-in (default 0; armed by vayu_union_eof_fix=1 / vayu_mac_f42=1).\n"
            "\t */\n"
            "\tif (vayu_vfs_union_eof_fix_enabled() &&\n"
            "\t    error == 0 && count == 0 && eofflag != 0 &&\n"
            "\t    (uap->options & FSOPT_LIST_SNAPSHOT) == 0 &&\n"
            "\t    dvp->v_mount != NULL &&\n"
            "\t    (dvp->v_mount->mnt_flag & MNT_UNION) != 0 &&\n"
            "\t    (vnode_t)fp_get_data(fp) == dvp &&\n"
            "\t    union_hops < 16) {\n"
            "\t\tvnode_t uvp = NULLVP;\n\n"
            "\t\tif (lookup_traverse_union(dvp, &uvp, ctx) == 0) {\n"
            "\t\t\tint uerr = 0;\n"
            "\t\t\tif (uvp->v_type != VDIR) {\n"
            "\t\t\t\tuerr = ENOTDIR;\n"
            "\t\t\t}\n"
            "#if CONFIG_MACF\n"
            "\t\t\tif (uerr == 0) {\n"
            "\t\t\t\tuerr = mac_vnode_check_readdir(ctx, uvp);\n"
            "\t\t\t}\n"
            "#endif /* CONFIG_MACF */\n"
            "\t\t\tif (uerr == 0) {\n"
            "\t\t\t\tuerr = vnode_authorize(uvp, NULL, action, ctx);\n"
            "\t\t\t}\n"
            "\t\t\tif (uerr == 0 &&\n"
            "\t\t\t    vnode_ref_ext(uvp, fp->fp_glob->fg_flag & O_EVTONLY, 0) == 0) {\n"
            "\t\t\t\tfp_set_data(fp, uvp);\n"
            "\t\t\t\tfp->fp_glob->fg_offset = 0;\n"
            "\t\t\t\tfvdata->fv_offset = 0;\n"
            "\t\t\t\tif (fvdata->fv_buf != NULL) {\n"
            "\t\t\t\t\tkfree_data(fvdata->fv_buf, fvdata->fv_bufallocsiz);\n"
            "\t\t\t\t\tfvdata->fv_buf = NULL;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tfvdata->fv_bufsiz = 0;\n"
            "\t\t\t\tfvdata->fv_bufdone = 0;\n"
            "\t\t\t\tfvdata->fv_bufallocsiz = 0;\n"
            "\t\t\t\tfvdata->fv_soff = 0;\n"
            "\t\t\t\tfvdata->fv_eoff = 0;\n"
            "\t\t\t\tfvdata->fv_eofflag = 0;\n"
            "\t\t\t\tvnode_rele_internal(dvp, fp->fp_glob->fg_flag & O_EVTONLY, 0, 0);\n"
            "\t\t\t\tvnode_put(dvp);\n"
            "\t\t\t\tdvp = uvp;\n"
            "\t\t\t\teofflag = 0;\n"
            "\t\t\t\tcount = 0;\n"
            "\t\t\t\tunion_hops++;\n"
            "\t\t\t\tvayu_vfs_union_note_bulk_traverse();\n"
            "\t\t\t\tgoto unionread;\n"
            "\t\t\t} else {\n"
            "\t\t\t\tvnode_put(uvp);\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t}\n"
            "#endif /* CONFIG_UNION_MOUNTS */\n\n"
            "\tif (count) {\n"
            "\t\tfvdata->fv_offset = uio_offset(auio);\n"
            "\t\tfp->fp_glob->fg_offset = fvdata->fv_offset;\n"
            "#if CONFIG_UNION_MOUNTS\n"
            "\t\tif (fp->fp_glob->fg_offset == 0 && fvdata->fv_eofflag != 0 &&\n"
            "\t\t    vayu_vfs_union_eof_fix_enabled() &&\n"
            "\t\t    dvp->v_mount != NULL && (dvp->v_mount->mnt_flag & MNT_UNION) != 0) {\n"
            "\t\t\t/* Guard against FS returning offset 0 at EOF: prevent !fg_offset reset loop */\n"
            "\t\t\tfp->fp_glob->fg_offset = 1;\n"
            "\t\t}\n"
            "#endif /* CONFIG_UNION_MOUNTS */\n"
            "\t\t*retval = count;\n"
            "\t\terror = 0;\n"
            "\t} else if (!error && !eofflag) {\n"
            "\t\t/*\n"
            "\t\t * This just means the buffer was too small to fit even a\n"
            "\t\t * single entry.\n"
            "\t\t */\n"
            "\t\terror = ERANGE;\n"
            "\t}",
            "getattrlistbulk_union_traverse",
        ),
    ]
    return patch_file(path, ops, check_only)


def patch_vayu_usbnet_ecm(root: pathlib.Path, check_only: bool) -> bool:
    path = root / "bsd" / "dev" / "vayu_usbnet_ecm.c"
    ops = [
        (
            "F42_10_MAC13_STATUS_BULK_EXTERN",
            "extern void vayu_vfs_union_stats(uint64_t *clears, uint64_t *traversals, int *enabled) __attribute__((weak));\n"
            "extern void vayu_gpu_diag_counts(uint32_t *done, uint32_t *total, uint64_t *frames) __attribute__((weak));",
            "extern void vayu_vfs_union_stats(uint64_t *clears, uint64_t *traversals, int *enabled) __attribute__((weak));\n"
            "extern uint64_t vayu_vfs_union_bulk_count(void) __attribute__((weak)); /* F42_10_MAC13_STATUS_BULK_EXTERN */\n"
            "extern void vayu_gpu_diag_counts(uint32_t *done, uint32_t *total, uint64_t *frames) __attribute__((weak));",
            "status_bulk_extern",
        ),
        (
            "F42_10_MAC13_STATUS_BULK_FIELD",
            "\t\t} else if (strcmp(line, \"status\") == 0) { /* F42_08_MAC13_CMD_STATUS_HANDLER */\n"
            "\t\t\tuint64_t u_clr = 0, u_trav = 0, fb_frames = 0;\n"
            "\t\t\tuint32_t g_done = 0, g_tot = 0;\n"
            "\t\t\tint u_en = 0;\n"
            "\t\t\tif (vayu_vfs_union_stats != NULL) {\n"
            "\t\t\t\tvayu_vfs_union_stats(&u_clr, &u_trav, &u_en);\n"
            "\t\t\t}\n"
            "\t\t\tif (vayu_gpu_diag_counts != NULL) {\n"
            "\t\t\t\tvayu_gpu_diag_counts(&g_done, &g_tot, &fb_frames);\n"
            "\t\t\t}\n"
            "\t\t\tsnprintf(reply, sizeof(reply),\n"
            '\t\t\t    "status: union_fix=%d clr=%llu trav=%llu gpu=%u/%u frames=%llu mux=%d vid=%04x fifo=%d\\n",\n'
            "\t\t\t    u_en, (unsigned long long)u_clr, (unsigned long long)u_trav,\n"
            "\t\t\t    g_done, g_tot, (unsigned long long)fb_frames,\n"
            "\t\t\t    vayu_usbnet_mux_wanted() ? 1 : 0,\n"
            "\t\t\t    vayu_usbnet_apple_vid_wanted() ? 0x05acu : 0x18d1u,\n"
            "\t\t\t    vayu_usbnet_mux_fifo_ok() ? 1 : 0);",
            "\t\t} else if (strcmp(line, \"status\") == 0) { /* F42_08_MAC13_CMD_STATUS_HANDLER + F42_10_MAC13_STATUS_BULK_FIELD */\n"
            "\t\t\tuint64_t u_clr = 0, u_trav = 0, u_bulk = 0, fb_frames = 0;\n"
            "\t\t\tuint32_t g_done = 0, g_tot = 0;\n"
            "\t\t\tint u_en = 0;\n"
            "\t\t\tif (vayu_vfs_union_stats != NULL) {\n"
            "\t\t\t\tvayu_vfs_union_stats(&u_clr, &u_trav, &u_en);\n"
            "\t\t\t}\n"
            "\t\t\tif (vayu_vfs_union_bulk_count != NULL) {\n"
            "\t\t\t\tu_bulk = vayu_vfs_union_bulk_count();\n"
            "\t\t\t}\n"
            "\t\t\tif (vayu_gpu_diag_counts != NULL) {\n"
            "\t\t\t\tvayu_gpu_diag_counts(&g_done, &g_tot, &fb_frames);\n"
            "\t\t\t}\n"
            "\t\t\tsnprintf(reply, sizeof(reply),\n"
            '\t\t\t    "status: union_fix=%d clr=%llu trav=%llu bulk=%llu gpu=%u/%u frames=%llu mux=%d vid=%04x fifo=%d\\n",\n'
            "\t\t\t    u_en, (unsigned long long)u_clr, (unsigned long long)u_trav, (unsigned long long)u_bulk,\n"
            "\t\t\t    g_done, g_tot, (unsigned long long)fb_frames,\n"
            "\t\t\t    vayu_usbnet_mux_wanted() ? 1 : 0,\n"
            "\t\t\t    vayu_usbnet_apple_vid_wanted() ? 0x05acu : 0x18d1u,\n"
            "\t\t\t    vayu_usbnet_mux_fifo_ok() ? 1 : 0);",
            "status_bulk_field",
        ),
    ]
    return patch_file(path, ops, check_only)


def apply_all(root: pathlib.Path, check_only: bool) -> list[str]:
    changed: list[str] = []
    if patch_vfs_syscalls(root, check_only):
        changed.append(str(root / "bsd" / "vfs" / "vfs_syscalls.c"))
    if patch_vfs_attrlist(root, check_only):
        changed.append(str(root / "bsd" / "vfs" / "vfs_attrlist.c"))
    if patch_vayu_usbnet_ecm(root, check_only):
        changed.append(str(root / "bsd" / "dev" / "vayu_usbnet_ecm.c"))
    return changed


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description="F42-10 idempotent getattrlistbulk MNT_UNION patcher")
    ap.add_argument("--root", required=True, type=pathlib.Path, help="Path to mac-f12/tree")
    ap.add_argument("--check", action="store_true", help="Dry-run anchor + brace verification only")
    args = ap.parse_args(argv)

    changed = apply_all(args.root, args.check)
    mode = "CHECK" if args.check else "APPLY"
    print(f"[F42-10 {mode}] changed={len(changed)} files:")
    for c in changed:
        print(f"  - {c}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
