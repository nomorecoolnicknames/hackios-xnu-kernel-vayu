#!/usr/bin/env python3
"""Pack & verify Round f35 RAM-probes (0 flash writes)."""
import argparse
import hashlib
import os
import plistlib
import subprocess
import sys
import tempfile

sys.path.insert(0, "/mnt/rb3/hakios-spill")
sys.path.insert(0, "/mnt/rb3/hakios-spill/i27t")
sys.path.insert(0, "/mnt/rb3/hakios-spill/f33-work/w4")
import pack_probe_verify as ppv
import pack_ios_userland as piu
import mkhfsx
import ios27_bluetoothd_f33 as bt_f33

OUT_DIR = "/mnt/rb3/hakios-spill/f35-flash"
os.makedirs(OUT_DIR, exist_ok=True)

K_I27 = "/mnt/rb3/hakios-spill/i27-f35/mach.development.vayu.f35"
BASE_I27 = "/mnt/rb3/hakios-spill/f32-flash/i27-f32-replay-video-probe.img"

PREFS27_F35   = "/mnt/rb3/hakios-spill/f35-work/libhakios-prefs27.f35.dylib"
REPLAY27_F35  = "/mnt/rb3/hakios-spill/f35-work/libhakios-replay.f35.i27.dylib"
SCREENREC_I27 = "/mnt/rb3/hakios-spill/f35-work/vayu_screenrec.f35.i27"
PREBOOT_F35   = "/mnt/rb3/hakios-spill/f35-work/libvayu-preboot.f35.dylib"
METAL_F35_GZ  = "/mnt/rb3/hakios-spill/f35-work/HakiosMetal.f35b.arm64e.gz"
CC_STATE_PLIST = "/mnt/rb3/hakios-spill/f33-work/ControlsIconState.f33.plist"
CACHE_917_VMC = "/mnt/rb3/hakios-spill/f35-work/metal-cache-917.vmc.gz"


def sha256_bytes(b):
    return hashlib.sha256(b).hexdigest()


def patch_cmdline(orig_line, set_words=None, drop_keys=None, replace_sweetinject=None):
    set_words = set_words or []
    drop_keys = set(drop_keys or [])
    words = orig_line.rstrip("\x00").strip().split()
    out = []
    for w in words:
        k = w.split("=", 1)[0]
        if k in drop_keys:
            continue
        if k == "sweetinject" and replace_sweetinject is not None:
            val = w.split("=", 1)[1]
            parts = [p for p in val.split(";") if p]
            new_parts = []
            for p in parts:
                if p.startswith("/private/bootstrap/lib/sb.dylib") or p.startswith("/private/bootstrap/lib/libhakios-replay.dylib") or p.startswith("/private/bootstrap/lib/libvayu-preboot.dylib"):
                    continue
                new_parts.append(p)
            for extra in replace_sweetinject:
                if extra not in new_parts:
                    new_parts.append(extra)
            w = "sweetinject=" + ";".join(new_parts)
        out.append(w)
    seen = {w.split("=", 1)[0] for w in out}
    for sw in set_words:
        k = sw.split("=", 1)[0]
        if k in seen:
            out = [w for w in out if w.split("=", 1)[0] != k]
        out.append(sw)
        seen.add(k)
    new_line = " ".join(out)
    assert len(new_line) + 355 <= 3950, f"cmdline too long: {len(new_line)} (+355={len(new_line)+355})"
    return new_line


def rebuild_hfsx(orig_rd_bytes, replace_files=None, patch_launchd_fn=None, expect_paths=None):
    replace_files = dict(replace_files or {})
    expect_paths = expect_paths or []
    with tempfile.TemporaryDirectory() as tmp:
        orig_p = os.path.join(tmp, "orig.hfsx")
        open(orig_p, "wb").write(orig_rd_bytes)
        v = mkhfsx.Volume(orig_p)
        root = os.path.join(tmp, "root")
        os.makedirs(root)
        spec_entries = {}

        for item in v.tree():
            path, kind, mode, uid, gid, bsdflags, size, exts = item
            if path == "/" or "HFS+ Private Data" in path:
                continue
            rel = path.lstrip("/")
            full = os.path.join(root, rel)
            if kind == "dir":
                os.makedirs(full, exist_ok=True)
                spec_entries[path] = ("dir", mode, uid, gid, bsdflags, 0, "-")
            elif kind == "file":
                os.makedirs(os.path.dirname(full), exist_ok=True)
                data = v.read_extents(size, exts)
                if path == "/xpc/launchd.plist" and patch_launchd_fn is not None:
                    lp = plistlib.loads(data)
                    patch_launchd_fn(lp)
                    data = plistlib.dumps(lp, fmt=plistlib.FMT_BINARY)
                if path in replace_files:
                    data, mode = replace_files[path]
                open(full, "wb").write(data)
                spec_entries[path] = ("file", mode, uid, gid, bsdflags, len(data), sha256_bytes(data))
            elif kind == "link":
                target = v.read_extents(size, exts).decode("utf-8")
                spec_entries[path] = ("link", mode, uid, gid, bsdflags, len(target), target)

        for path, (data, mode) in replace_files.items():
            if path not in spec_entries:
                rel = path.lstrip("/")
                parent = os.path.dirname(path)
                cur = ""
                for seg in parent.strip("/").split("/"):
                    if not seg:
                        continue
                    cur = cur + "/" + seg
                    if cur not in spec_entries:
                        os.makedirs(os.path.join(root, cur.lstrip("/")), exist_ok=True)
                        spec_entries[cur] = ("dir", 0o040755, 0, 0, 0, 0, "-")
                os.makedirs(os.path.join(root, os.path.dirname(rel)), exist_ok=True)
                open(os.path.join(root, rel), "wb").write(data)
                spec_entries[path] = ("file", mode, 0, 0, 0, len(data), sha256_bytes(data))

        total_bytes = sum(e[5] for e in spec_entries.values() if e[0] == "file")
        rd_size = len(orig_rd_bytes)
        if total_bytes + 1024 * 1024 > rd_size:
            rd_size = ((total_bytes + 2 * 1024 * 1024 + 0xFFFFF) // 0x100000) * 0x100000
        print(f"  [HFSX] files={total_bytes} B -> volume={rd_size} B (free={rd_size - total_bytes} B)")

        spec_path = os.path.join(tmp, "spec.tsv")
        lines = []
        for path in sorted(spec_entries.keys(), key=lambda p: (p.count("/"), p)):
            kind, mode, uid, gid, bsdflags, size, sha_t = spec_entries[path]
            rel_p = path.lstrip("/")
            lines.append(f"{kind}\t{mode:06o}\t{uid}\t{gid}\t{bsdflags:x}\t{size}\t{sha_t}\t-\t{rel_p}")
        open(spec_path, "w").write("\n".join(lines) + "\n")

        out_hfsx = os.path.join(tmp, "new.hfsx")
        entries_obj = mkhfsx.read_spec(spec_path, root)
        mkhfsx.make(entries_obj, out_hfsx, rd_size, name="Bootstrap", journal=False, catalog_slack=16)
        new_bytes = open(out_hfsx, "rb").read()
        assert len(new_bytes) == rd_size

        v2 = mkhfsx.Volume(out_hfsx)
        paths2 = {x[0] for x in v2.tree()}
        for req in ["/sbin/launchd", "/xpc/launchd.plist", "/bin/sweetd", "/lib/libprefs27.dylib"] + list(expect_paths):
            assert req in paths2, f"missing {req} after mkhfsx!"
        return new_bytes


def patch_i27_launchd_f35(lp):
    ld = lp["LaunchDaemons"]
    bt_key = "/System/Library/LaunchDaemons/com.apple.bluetoothd.plist"
    bt_job = bt_f33.build_bluetoothd_plist(stdout="/dev/null", stderr="/dev/null")
    probs = bt_f33.verify_bluetoothd_plist(bt_job)
    assert not probs, f"bluetoothd f33 plist invalid: {probs}"
    ld[bt_key] = bt_job

    rp_key = "/System/Library/LaunchDaemons/com.apple.replayd.plist"
    if rp_key in ld:
        rp = dict(ld[rp_key])
        rp.pop("StandardOutPath", None)
        rp.pop("StandardErrorPath", None)
        ld[rp_key] = rp

    # f35: stop fileindexerd / linkd 2-second crash-storms (15 crashes each + 21 ReportCrashService spawns -> 81.9 C)
    for key in [
        "/System/Library/LaunchDaemons/com.apple.fileindexerd.plist",
        "/System/Library/LaunchDaemons/com.apple.linkd.plist",
    ]:
        if key in ld:
            j = dict(ld[key])
            j["Disabled"] = True
            j["ThrottleInterval"] = 300
            j.pop("KeepAlive", None)
            j.pop("MachServices", None)
            ld[key] = j
            print(f"  [LAUNCHD] disabled (Disabled=True, -MachServices) {key}")


def pack_probe(src_img, dst_name, kernel_bytes, new_rd, set_words, replace_sweetinject, expect_words):
    dst_img = os.path.join(OUT_DIR, dst_name)
    _ppv, image, payload, _raw = piu.open_boot_image(src_img)
    new_line = patch_cmdline(payload.cmdline(), set_words=set_words, drop_keys=["vayu_ir_clk", "vayu_ir_pins", "vayu_ir27", "vayu_gpu_sel_flush"], replace_sweetinject=replace_sweetinject)
    for ew in expect_words:
        assert ew in new_line, f"missing expected token {ew!r} in {dst_name}"

    entries = []
    for name, data, off in payload.entries:
        if name == "kernel":
            data = kernel_bytes
        elif name in ("ramdisk", "resident"):
            data = new_rd
        entries.append((name, data, off))
    again = ppv.Payload(payload.blob, payload.dtb, payload.at, payload.size, entries)
    out_bytes = ppv.rebuild(image, again, new_line)
    piu.write_atomic(dst_img, out_bytes)

    r = subprocess.run(["python3", "/mnt/rb3/hakios-spill/pack_probe_verify.py", "verify", dst_img],
                       capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout, r.stderr)
        raise RuntimeError(f"verify failed for {dst_name}")
    sha = sha256_bytes(out_bytes)
    print(f"  [PASS] {dst_name:40s} {len(out_bytes):9d} B  cmd={len(new_line):4d} (+355={len(new_line)+355}/4095)  sha={sha[:16]}...")
    return dst_img, sha


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cache-vmc", default=CACHE_917_VMC)
    ap.add_argument("--metal-gz", default=METAL_F35_GZ)
    ap.add_argument("--metal-mode", type=int, default=4)
    ap.add_argument("--prefs27", type=int, default=1)
    ap.add_argument("--out-name", default="i27-f35b-final-probe.img")
    ap.add_argument("--gmem", action="store_true", help="Enable metal_gmem=1 (separate 1-variable probe)")
    args = ap.parse_args()

    k_i27 = open(K_I27, "rb").read()
    prefs_b = open(PREFS27_F35, "rb").read()
    replay_b = open(REPLAY27_F35, "rb").read()
    screenrec_b = open(SCREENREC_I27, "rb").read()
    preboot_b = open(PREBOOT_F35, "rb").read()
    metal_gz_b = open(args.metal_gz, "rb").read()

    for tok in (b"vayu_surface_pool_plan", b"cpufreq_busy_floor", b"cpufreq_wake_boost", b"vayu_fbstream"):
        assert tok in k_i27, f"i27-f35 missing {tok!r}"

    _, _, pl, _ = piu.open_boot_image(BASE_I27)
    replace_files = {
        "/lib/libprefs27.dylib": (prefs_b, 0o100755),
        "/lib/libhakios-replay.dylib": (replay_b, 0o100755),
        "/lib/libvayu-preboot.dylib": (preboot_b, 0o100755),
        "/lib/HakiosMetal.f33.gz": (metal_gz_b, 0o100644),  # unpacked by vayu-preboot to /private/var/db/HakiosMetal.bundle
        "/bin/vayu_screenrec": (screenrec_b, 0o100755),
        "/share/ControlsIconState.f33.plist": (open(CC_STATE_PLIST, "rb").read(), 0o100644),
    }
    expect_paths = [
        "/lib/libvayu-preboot.dylib",
        "/lib/HakiosMetal.f33.gz",
        "/lib/libhakios-replay.dylib",
        "/bin/vayu_screenrec",
        "/share/ControlsIconState.f33.plist",
    ]
    if args.cache_vmc:
        vmc_b = open(args.cache_vmc, "rb").read()
        replace_files["/share/metal-cache.vmc.gz"] = (vmc_b, 0o100644)
        expect_paths.append("/share/metal-cache.vmc.gz")
        print(f"  [SEED] bundling {args.cache_vmc} ({len(vmc_b)} B) as /share/metal-cache.vmc.gz")

    rd = rebuild_hfsx(
        piu.entry_of(pl, "ramdisk"),
        replace_files=replace_files,
        patch_launchd_fn=patch_i27_launchd_f35,
        expect_paths=expect_paths,
    )

    sw_inj = [
        "/private/bootstrap/lib/libvayu-preboot.dylib,keybagd,backboardd,SpringBoard",
        "/private/bootstrap/lib/libhakios-replay.dylib,replayd,videocodecd,mediaserverd,mediaplaybackd,ReplayKitAngel,vayu_screenrec",
    ]
    set_words = [
        "vayu_preboot=1",
        f"metal={args.metal_mode}",
        "metal_cc=3",
        "cpufreq_boot_hold=180",
        "vayu_metal27_client=1",
        "vayu_surface_pool=3",
        "cpufreq_busy_floor=1500",
        "cpufreq_wake_boost=1",
        "vayu_island=1",
        "vayu_replay_enc=1",
        "vayu_fbstream=1",
        "vayu_fb_scan_zero=1",
        f"vayu_prefs27={args.prefs27}",
        "vayu_about27_mg_patch=1",
        "vayu_about27_native_push=1",
    ]
    if args.gmem:
        set_words.append("metal_gmem=1")
    expect_words = [
        "vayu_preboot=1",
        "vayu_surface_pool=3",
        "cpufreq_busy_floor=1500",
        "cpufreq_wake_boost=1",
        f"vayu_prefs27={args.prefs27}",
        "vayu_replay_enc=1",
        "vayu_fbstream=1",
        "vayu_fb_scan_zero=1",
        "libvayu-preboot.dylib,keybagd,backboardd,SpringBoard",
        "libhakios-replay.dylib,replayd,videocodecd,mediaserverd,mediaplaybackd,ReplayKitAngel,vayu_screenrec",
    ]
    if args.gmem:
        expect_words.append("metal_gmem=1")

    dst, sha = pack_probe(BASE_I27, args.out_name, k_i27, rd, set_words, sw_inj, expect_words)
    sums_path = os.path.join(OUT_DIR, "SHA256SUMS")
    with open(sums_path, "a") as f:
        f.write(f"{sha}  {os.path.basename(dst)}\n")
    print(f"DONE: {dst} ({sha})")


if __name__ == "__main__":
    main()
