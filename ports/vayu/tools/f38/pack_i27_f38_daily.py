#!/usr/bin/env python3
"""Pack & strictly verify i27-f38-daily-probe.img + hkboot-ios27-f38-daily.slot."""
import hashlib, os, plistlib, subprocess, sys, tempfile

sys.path.insert(0, "/mnt/rb3/hakios-spill")
sys.path.insert(0, "/mnt/rb3/hakios-spill/i27t")
sys.path.insert(0, "/mnt/rb3/hakios-spill/f33-work/w4")
import pack_probe_verify as ppv
import pack_ios_userland as piu
import mkhfsx
import ios27_bluetoothd_f33 as bt_f33

OUT_DIR       = "/mnt/rb3/hakios-spill/f38-flash"
MKBOOT_SLOT   = "/mnt/rb3/hakios-spill/f12-xnuloader29/mkboot_slot.py"
K_I27         = "/mnt/rb3/hakios-spill/f38-work/i27-artifacts/mach.development.vayu.f38"
BASE_I27      = "/mnt/rb3/hakios-spill/f32-flash/i27-f32-replay-video-probe.img"

PREFS27_F38   = "/mnt/rb3/hakios-spill/f38-work/i27-artifacts/libhakios-prefs27.f38.dylib"
REPLAY27_F38  = "/mnt/rb3/hakios-spill/f38-work/i27-artifacts/libhakios-replay.f38b.i27.dylib"
PREBOOT_F38   = "/mnt/rb3/hakios-spill/f38-work/i27-artifacts/libvayu-preboot.f38.dylib"
METAL_F38_GZ  = "/mnt/rb3/hakios-spill/f38-work/i27-artifacts/HakiosMetal.f38.arm64e.gz"
SCREENREC_I27 = "/mnt/rb3/hakios-spill/f35-work/vayu_screenrec.f35.i27"
CC_STATE      = "/mnt/rb3/hakios-spill/f33-work/ControlsIconState.f33.plist"
CACHE_917_VMC = "/mnt/rb3/hakios-spill/f35-work/metal-cache-917.vmc.gz"
ABOUT_VMC_GZ  = "/mnt/rb3/hakios-spill/f36-work/AboutSettings.vmc.gz"
MIREMOTE_VMC  = "/mnt/rb3/hakios-spill/f36-work/MiRemote.i27.vmc.gz"
IRSEND_I27    = "/mnt/rb3/hakios-spill/f28-work/vayu_irsend.i27"
MESCAL_I27    = "/mnt/rb3/hakios-spill/f38-work/i16-store/out_store/i27/libhakios-mescal-full.dylib"
SAPD_WRAP_I27 = "/mnt/rb3/hakios-spill/f38-work/i16-store/out_store/i27/vayu_sapd_wrap"

os.makedirs(OUT_DIR, exist_ok=True)
def sha256_bytes(b): return hashlib.sha256(b).hexdigest()

def patch_cmdline(orig_line, set_words, drop_keys, replace_sweetinject):
    drop_keys = set(drop_keys)
    words = orig_line.rstrip("\x00").strip().split()
    out = []
    for w in words:
        k = w.split("=", 1)[0]
        if k in drop_keys:
            continue
        if k == "sweetinject":
            parts = [p for p in w.split("=", 1)[1].split(";") if p]
            new_parts = [p for p in parts if not (
                p.startswith("/private/bootstrap/lib/sb.dylib")
                or p.startswith("/private/bootstrap/lib/libhakios-replay.dylib")
                or p.startswith("/private/bootstrap/lib/libvayu-preboot.dylib")
            )]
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
    # Place vayu_i27_f38=1 right at the front (after xnu=12377) so every dylib sees it even with small bootargs buffers!
    out = [w for w in out if w.split("=", 1)[0] != "vayu_i27_f38"]
    if out and out[0].startswith("xnu="):
        out.insert(1, "vayu_i27_f38=1")
    else:
        out.insert(0, "vayu_i27_f38=1")
    new_line = " ".join(out)
    print(f"  [CMDLINE] len={len(new_line)} (+355={len(new_line)+355}/4095, headroom={4095-len(new_line)-355} B)")
    assert len(new_line) + 355 <= 3950, f"cmdline too long: {len(new_line)+355}"
    return new_line

def patch_launchd(lp):
    ld = lp["LaunchDaemons"]
    bt_key = "/System/Library/LaunchDaemons/com.apple.bluetoothd.plist"
    bt_job = bt_f33.build_bluetoothd_plist(stdout="/dev/null", stderr="/dev/null")
    assert not bt_f33.verify_bluetoothd_plist(bt_job)
    ld[bt_key] = bt_job
    rp_key = "/System/Library/LaunchDaemons/com.apple.replayd.plist"
    if rp_key in ld:
        rp = dict(ld[rp_key])
        rp.pop("StandardOutPath", None)
        rp.pop("StandardErrorPath", None)
        ld[rp_key] = rp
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

def rebuild_hfsx(orig_rd_bytes, replace_files):
    with tempfile.TemporaryDirectory() as tmp:
        orig_p = os.path.join(tmp, "orig.hfsx")
        open(orig_p, "wb").write(orig_rd_bytes)
        v = mkhfsx.Volume(orig_p)
        root = os.path.join(tmp, "root")
        os.makedirs(root)
        spec = {}
        for path, kind, mode, uid, gid, bsdflags, size, exts in v.tree():
            if path == "/" or "HFS+ Private Data" in path: continue
            full = os.path.join(root, path.lstrip("/"))
            if kind == "dir":
                os.makedirs(full, exist_ok=True)
                spec[path] = ("dir", mode, uid, gid, bsdflags, 0, "-")
            elif kind == "file":
                os.makedirs(os.path.dirname(full), exist_ok=True)
                data = v.read_extents(size, exts)
                if path == "/xpc/launchd.plist":
                    lp = plistlib.loads(data)
                    patch_launchd(lp)
                    data = plistlib.dumps(lp, fmt=plistlib.FMT_BINARY)
                if path in replace_files:
                    data, mode = replace_files[path]
                open(full, "wb").write(data)
                spec[path] = ("file", mode, uid, gid, bsdflags, len(data), sha256_bytes(data))
            elif kind == "link":
                target = v.read_extents(size, exts).decode("utf-8")
                spec[path] = ("link", mode, uid, gid, bsdflags, len(target), target)
        for path, (data, mode) in replace_files.items():
            if path not in spec:
                parent = os.path.dirname(path)
                if parent and parent != "/" and parent not in spec:
                    os.makedirs(os.path.join(root, parent.lstrip("/")), exist_ok=True)
                    spec[parent] = ("dir", 0o040755, 0, 0, 0, 0, "-")
                full = os.path.join(root, path.lstrip("/"))
                os.makedirs(os.path.dirname(full), exist_ok=True)
                open(full, "wb").write(data)
                spec[path] = ("file", mode, 0, 0, 0, len(data), sha256_bytes(data))
        spec_p = os.path.join(tmp, "spec.tsv")
        lines = []
        for path in sorted(spec.keys(), key=lambda p: (p.count("/"), p)):
            kind, mode, uid, gid, bsdflags, size, sha_t = spec[path]
            relp = path.lstrip("/")
            lines.append(f"{kind}\t{mode:06o}\t{uid}\t{gid}\t{bsdflags:x}\t{size}\t{sha_t}\t-\t{relp}")
        open(spec_p, "w").write("\n".join(lines) + "\n")
        out_p = os.path.join(tmp, "new.hfsx")
        mkhfsx.make(mkhfsx.read_spec(spec_p, root), out_p, len(orig_rd_bytes), name="Bootstrap", journal=False, catalog_slack=16)
        new_b = open(out_p, "rb").read()
        assert len(new_b) == len(orig_rd_bytes)
        v2 = mkhfsx.Volume(out_p)
        paths2 = {x[0] for x in v2.tree()}
        for req in ["/sbin/launchd", "/xpc/launchd.plist", "/bin/sweetd", "/bin/vayu_irsend", "/share/MiRemote.vmc.gz",
                    "/share/AboutSettings.vmc.gz", "/share/metal-cache.vmc.gz", "/lib/HakiosMetal.f33.gz", "/lib/libvayu-preboot.dylib"]:
            assert req in paths2, f"missing {req}"
        print(f"  [HFSX] verified {len(paths2)} entries (MiRemote.vmc.gz + vayu_irsend + AboutSettings + 917 cache + Metal f36d)")
        return new_b

k_i27 = open(K_I27, "rb").read()
for tok in (b"vayu_ir27", b"vayu_i27_f38", b"vayu_cam_start_idle_fix", b"vayu_l3_low", b"vayu_glink_idle_ms", b"vayu_usb_unplugged_ms"):
    assert tok in k_i27, f"i27-f38 kernel missing {tok!r}!"

_ppv, image, payload, _raw = piu.open_boot_image(BASE_I27)
replace_files = {
    "/lib/libprefs27.dylib": (open(PREFS27_F38, "rb").read(), 0o100755),
    "/lib/libhakios-replay.dylib": (open(REPLAY27_F38, "rb").read(), 0o100755),
    "/lib/libvayu-preboot.dylib": (open(PREBOOT_F38, "rb").read(), 0o100755),
    "/lib/HakiosMetal.f33.gz": (open(METAL_F38_GZ, "rb").read(), 0o100644),
    "/bin/vayu_screenrec": (open(SCREENREC_I27, "rb").read(), 0o100755),
    "/bin/vayu_irsend": (open(IRSEND_I27, "rb").read(), 0o100755),
    "/share/ControlsIconState.f33.plist": (open(CC_STATE, "rb").read(), 0o100644),
    "/share/metal-cache.vmc.gz": (open(CACHE_917_VMC, "rb").read(), 0o100644),
    "/share/AboutSettings.vmc.gz": (open(ABOUT_VMC_GZ, "rb").read(), 0o100644),
    "/share/MiRemote.vmc.gz": (open(MIREMOTE_VMC, "rb").read(), 0o100644),
}
if os.path.exists(MESCAL_I27):
    replace_files["/lib/libhakios-mescal-full.dylib"] = (open(MESCAL_I27, "rb").read(), 0o100755)
if os.path.exists(SAPD_WRAP_I27):
    replace_files["/bin/vayu_sapd_wrap"] = (open(SAPD_WRAP_I27, "rb").read(), 0o100755)

rd = rebuild_hfsx(piu.entry_of(payload, "ramdisk"), replace_files)

sw_inj = [
    "/private/bootstrap/lib/libvayu-preboot.dylib,keybagd,backboardd,SpringBoard",
    "/private/bootstrap/lib/libhakios-replay.dylib,replayd,videocodecd,mediaserverd,mediaplaybackd,ReplayKitAngel,vayu_screenrec",
]
set_words = [
    "sweetspeed=4",
    "vayu_preboot=1",
    "metal=4",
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
    "vayu_prefs27=1",
    "vayu_about27_mg_patch=1",
    "vayu_about27_native_push=1",
    "vayu_ir_clk=1",
    "vayu_ir_pins=1",
    "vayu_ir27=1",
    "vayu_usb_stable=1",
    "vayu_chg_sdp_cap=1",
    "vayu_i27_f38=1",
    "vayu_eyes=1",
]
new_line = patch_cmdline(
    payload.cmdline(),
    set_words=set_words,
    drop_keys=["vayu_gpu_sel_flush", "sched_preemption_disable_debug_mode", "vayu_wallpaper27", "sweetatpath", "vayu_widget27_fix", "sbx_container_enoent", "vayu_wifi_keep"],
    replace_sweetinject=sw_inj,
)
for tok in ("vayu_i27_f38=1", "vayu_eyes=1", "vayu_ir27=1", "vayu_ufs_ramcow=1", "vayu_preboot=1", "metal=4", "vayu_replay_enc=1", "vayu_prefs27=1", "vayu_usb_stable=1"):
    assert tok in new_line, f"missing {tok}"

entries = []
for name, data, off in payload.entries:
    if name == "kernel": data = k_i27
    elif name in ("ramdisk", "resident"): data = rd
    entries.append((name, data, off))
again = ppv.Payload(payload.blob, payload.dtb, payload.at, payload.size, entries)
out_bytes = ppv.rebuild(image, again, new_line)

DST_IMG = os.path.join(OUT_DIR, "i27-f38-daily-probe.img")
DST_SLOT = os.path.join(OUT_DIR, "hkboot-ios27-f38-daily.slot")
piu.write_atomic(DST_IMG, out_bytes)

r = subprocess.run(["python3", "/mnt/rb3/hakios-spill/pack_probe_verify.py", "verify", DST_IMG], capture_output=True, text=True)
print(r.stdout, r.stderr)
assert r.returncode == 0

r2 = subprocess.run([
    "python3", MKBOOT_SLOT, "pack", "-o", DST_SLOT,
    "--os", "ios27", "--label", "iOS 27 (f38 Daily)", "--part-name", "ios27", DST_IMG
], capture_output=True, text=True)
print(r2.stdout, r2.stderr)
assert r2.returncode == 0

r3 = subprocess.run([
    "python3", MKBOOT_SLOT, "verify", "--part-name", "ios27", "--max-payload-blocks", "16383", DST_SLOT
], capture_output=True, text=True)
print(r3.stdout, r3.stderr)
assert r3.returncode == 0

slot_sz = os.path.getsize(DST_SLOT)
assert slot_sz % 4096 == 0 and (slot_sz // 4096) <= 16384
img_sha = sha256_bytes(out_bytes)
slot_sha = sha256_bytes(open(DST_SLOT, "rb").read())
open(os.path.join(OUT_DIR, "SHA256SUMS"), "a").write(f"{img_sha}  {os.path.basename(DST_IMG)}\n{slot_sha}  {os.path.basename(DST_SLOT)}\n")
print(f"[PASS IMG ] {DST_IMG}  {len(out_bytes)} B  sha256={img_sha}")
print(f"[PASS SLOT] {DST_SLOT}  {slot_sz} B ({slot_sz//4096}/16384 blks)  sha256={slot_sha}")
