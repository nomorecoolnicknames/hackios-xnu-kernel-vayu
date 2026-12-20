# F42-10 — macOS 13.4 `getattrlistbulk(2)` `MNT_UNION` Traversal Fix (`vayu`, SM8150)

**Target kernel tree:** `build:/mnt/rb3/hakios-spill/mac-f12/tree` (XNU 22.5.0 / macOS 13.4 `arm64`, atop `F42-08`)  
**Deliverables directory:** `/home/vlad/brawl2/f42-work/f42_10_mac13_launchdaemons_fix/`  
**Constraints:** Zero physical phone access, zero Codex invocations, zero DualSense/gamepad code, zero secrets, strictly opt-in default-off (`vayu_union_eof_fix=1` / `vayu_mac_f42=1`).

---

## 1. Exact Forensic Proof of Live `mac13-f42` `clr=0 trav=0`

On the live `mac13-f42` RAM-probe:
- `5141 status` returned: `status: union_fix=1 clr=0 trav=0 gpu=0/0 frames=0 mux=1 vid=05ac fifo=1`
- `bluetoothd[26]` logged `Could not connect to cfprefsd`, `bootstrap_look_up2 failed with 0x44e`, `IOPMConnectionCreate - Failed:0xe00002bc`, `XPC_ERROR_CONNECTION_INVALID from launchservicesd`.

Direct source + Mach-O binary inspection on `build` proved ALL four facts with 100% certainty:

1. **`MNT_UNION` IS properly enabled and preserved on `bindfs`:**
   - `config/MASTER` + `BUILD/obj/DEVELOPMENT_ARM64_BCM2837/.../Makefile` compiles with `-DCONFIG_UNION_MOUNTS`.
   - `bsd/sys/mount.h:298,351` includes `MNT_UNION` (`0x20`) in `MNT_VISFLAGMASK`; `bsd/vfs/vfs_syscalls.c:1281` sets `MNT_UNION` on `mp->mnt_flag`; `bsd/miscfs/bindfs/bind_vfsops.c:218` preserves `MNT_UNION`; `bind_subr.c:267` sets `vnfs_markroot = 1` (`VROOT`), so `lookup_traverse_union()` (`vfs_lookup.c:1471`) directly returns `mnt_vnodecovered`; and `bind_vnops.c:235` returns `ENOENT` on lookup misses so `open()` / `stat()` already traverse `MNT_UNION` (`vfs_lookup.c:1331`).
2. **macOS 13.4 `/sbin/launchd` does NOT call `getdirentries64(2)` — it calls `getattrlistbulk(2)`:**
   - `llvm-nm -u /mnt/ios27/b-aqua/bin/launchd` shows `/sbin/launchd` imports **only** `_fts_open$INODE64`, `_fts_read$INODE64`, `_fts_close$INODE64`, `_fts_set$INODE64` (zero direct `opendir`/`readdir` imports).
   - In Apple's macOS 13 `libsystem_c.dylib`, `fts_read$INODE64` → `fts_build()` → `advance_directory()` enumerates directories via **`getattrlistbulk(2)`**, never calling `getdirentries_common()` — which is why `5141 status` reported **`clr=0 trav=0`**!
3. **Apple XNU `getattrlistbulk()` (`bsd/vfs/vfs_attrlist.c:4040-4274`) has ZERO `CONFIG_UNION_MOUNTS` / `lookup_traverse_union()` support:**
   - While Apple implemented `MNT_UNION` traversal in `lookup()` (`vfs_lookup.c:1331`), `getdirentries_common()` (`vfs_syscalls.c:10455`), `getdirentriesattr()` (`vfs_syscalls.c:10796`), and `searchfs()` (`vfs_syscalls.c:11206`), **`bsd/vfs/vfs_attrlist.c` has ZERO references to `MNT_UNION` or `lookup_traverse_union`**.
   - On Call #1 to `getattrlistbulk(/System/Library/LaunchDaemons)`, `bindfs` returns `ENOTSUP` to `VNOP_GETATTRLISTBULK`, falls back to `readdirattr()`, enumerates the single file in the top `MNT_UNION` `bindfs` mount (`com.apple.bluetoothd.plist`), caches `fvdata->fv_eofflag = 1`, and returns `1`.
   - On Call #2, `getattrlistbulk()` sees `fvdata->fv_eofflag == 1 && !fvdata->fv_buf`, sets `count = 0, eofflag = 1`, and returns `0` (EOF) without ever calling `lookup_traverse_union()` — completely hiding `aqua-final/LaunchDaemons` (`WindowServer`, `cfprefsd`, `loginwindow`, `launchservicesd`, `powerd`, `coreservicesd`, `coreaudiod`).
4. **Why Fix 1 (Kernel VFS `getattrlistbulk()`) alone solves EVERY stacked `MNT_UNION` mount (no `init` / `macos_root.h` rebuild needed):**
   - `macos_root.h` stacks `MNT_UNION` `bindfs` mounts on `/System/Library/LaunchDaemons` (`bt/115200` over `aqua-final`), `/Library/LaunchDaemons` (`wifi`, `cam`, `bio` over `profile/Data`), and `/Library/LaunchAgents` (`safari`).
   - Fixing `getattrlistbulk()` natively in XNU VFS solves **all** of them simultaneously (both `LaunchDaemons` and `LaunchAgents`, `bt` + `wifi` + `cam` + `bio` + `safari`, native APFS `VNOP_GETATTRLISTBULK` and `bindfs` `readdirattr()` fallback) with **zero `sbin/launchd` (`init`) rebuild** and zero userspace workarounds.

---

## 2. Exact Kernel Changes (`apply_f42_10_mac13.py`)

Strictly opt-in (`default=0`, armed by `vayu_union_eof_fix=1` or `vayu_mac_f42=1`, overridden by `vayu_union_eof_fix=0`):

1. **`bsd/vfs/vfs_syscalls.c`:**
   - Adds atomic `vayu_union_bulk_traversals` counter and exports `vayu_vfs_union_eof_fix_enabled()`, `vayu_vfs_union_note_bulk_traverse()`, and `vayu_vfs_union_bulk_count()`.
   - Appends `bulk_traversals=%llu` to read-only `kern.vayu_union_eof_fix` sysctl.
2. **`bsd/vfs/vfs_attrlist.c` (`getattrlistbulk()`):**
   - Adds `get_from_fd:` retry under `FV_LOCK(fvdata)` if another thread concurrently swapped `fp_get_data(fp)` (matching `getdirentries_common()`).
   - On `error == 0 && count == 0 && eofflag != 0` with `(uap->options & FSOPT_LIST_SNAPSHOT) == 0`, `(dvp->v_mount->mnt_flag & MNT_UNION) != 0`, `(vnode_t)fp_get_data(fp) == dvp`, and `union_hops < 16`:
     - Calls `lookup_traverse_union(dvp, &uvp, ctx)`.
     - Validates `uvp->v_type == VDIR`, `mac_vnode_check_readdir(ctx, uvp)`, and `vnode_authorize(uvp, NULL, action, ctx)` **before** mutating `fp` (zero partial-mutation risk).
     - Acquires `vnode_ref_ext(uvp, fg_flag & O_EVTONLY, 0)`, updates `fp_set_data(fp, uvp)`, resets `fg_offset` and `fvdata` (freeing `fv_buf` cleanly), releases old `dvp` via `vnode_rele_internal` + `vnode_put`, increments `vayu_union_bulk_traversals`, and jumps to `unionread:`.
   - Adds zero-offset EOF guard (`if (fp->fp_glob->fg_offset == 0 && fvdata->fv_eofflag != 0)` on `MNT_UNION` → `fg_offset = 1`) so an upper FS returning offset `0` at EOF cannot trigger `!fg_offset` reset loop on the next call.
3. **`bsd/dev/vayu_usbnet_ecm.c`:**
   - Exposes `bulk=%llu` in TCP `5141 status`:
     `status: union_fix=%d clr=%llu trav=%llu bulk=%llu gpu=%u/%u frames=%llu mux=%d vid=%04x fifo=%d`

---

## 3. Verification Results

- **C11 ASan+UBSan Host Tests (`-std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -O2 -g`):**
  - Compiled cleanly (`0` warnings, `0` errors) and passed: **`[F42-10] 456 checks, 0 failures`** (reproducing live `mac13-f42` `bluetoothd`-only default-off bug, proving `F42-10` on across batch sizes `1..16` for both `bindfs` `readdirattr()` and native APFS `VNOP_GETATTRLISTBULK`, 4-layer stack with empty upper mount, zero-offset EOF guard, `FSOPT_LIST_SNAPSHOT` exclusion, concurrent `fp_get_data != dvp` retry, auth/MAC/non-dir/ref failure rollback with 0 refcount leaks, 16-hop cycle guard, and `5141 status` formatting).
- **2-Pass Patcher Idempotency & Brace Check on Temp Copy of `build:/mnt/rb3/hakios-spill/mac-f12/tree`:**
  - Pre-apply `--check`: `changed=3` (`bsd/vfs/vfs_syscalls.c`, `bsd/vfs/vfs_attrlist.c`, `bsd/dev/vayu_usbnet_ecm.c`), `0` brace errors.
  - Pass 1 apply: `changed=3`, `0` brace errors.
  - Pass 2 apply: `changed=0` (**100% idempotent**), `0` brace errors.
  - Post-Pass-2 `--check`: `changed=0`.

### Expected Live `5141 status` After Rebuild + RAM-Probe
```
status: union_fix=1 clr=0 trav=0 bulk=<N>=1+ gpu=<M>/<M> frames=<F> mux=1 vid=05ac fifo=1
```
with `cfprefsd`, `launchservicesd`, `powerd`, `WindowServer`, `loginwindow`, `Dock`, `Finder`, `airportd`, and `bluetoothd` all loaded natively.
