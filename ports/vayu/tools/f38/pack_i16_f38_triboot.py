#!/usr/bin/env python3
import hashlib, os, subprocess, sys, tempfile
os.environ["HAKIOS_APFS_TOOLS"] = "/mnt/forge/vlad/hakios/legacy/tools/apfs"
sys.path.insert(0, "/mnt/rb3/hakios-spill")
import pack_probe_verify as ppv
import pack_ios_userland as piu

SRC   = "/mnt/rb3/hakios-spill/f37-flash/triboot-f37-i16-outdoor-daily-flash.img"
K_I16 = "/mnt/rb3/hakios-spill/i16-f38/mach.development.bcm2837.f38"
ULDIR = "/mnt/rb3/hakios-spill/f38-work/i16-ul-stage"
DST   = "/mnt/rb3/hakios-spill/f38-flash/triboot-f38-i16-daily-flash.img"
os.makedirs(os.path.dirname(DST), exist_ok=True)

k_bytes = open(K_I16, "rb").read()
for tok in (
    b"vayu_f38", b"vayu_cam_session_fix", b"vayu_cam_ddr_hold",
    b"vayu_bt_adv_bridge", b"vayu_awdl_tx",
    b"vayu_calls_fix", b"vayu_hotspot_fix", b"vayu_lte_fix", b"vayu_sms_fix",
    b"vayu_fp_sleep_fix", b"vayu_frpc_tbu", b"vayu_nfc_rf_guard",
):
    assert tok in k_bytes, f"i16-f38 kernel missing {tok!r}"

_ppv, image, payload, _raw = piu.open_boot_image(SRC)
words = payload.cmdline().rstrip("\x00").strip().split()
# Add f38 umbrella flags cleanly (compact!)
for add in ["vayu_f38=1", "vayu_store_f38=1", "vayu_airdrop_f38=1"]:
    k = add.split("=", 1)[0]
    words = [w for w in words if w.split("=", 1)[0] != k]
    words.append(add)
new_line = " ".join(words)
print(f"i16-f38 cmdline len={len(new_line)} (+355={len(new_line)+355}/4095, headroom={4095-len(new_line)-355} B)")
assert len(new_line) + 355 <= 3950, f"cmdline too long: {len(new_line)+355}"

cur_ramdisk = piu.entry_of(payload, "ramdisk")
with tempfile.TemporaryDirectory() as tmp:
    first, tail, apfs = piu.apfs_open_first(cur_ramdisk, tmp)
    vol, counts = piu.apfs_extract(apfs, os.path.join(tmp, "entry.apfs"),
                                   os.path.join(tmp, "tree"), os.path.join(tmp, "manifest"), "ramdisk")
    print(f"Extracted ramdisk vol={vol}: {counts['files']} files, {counts['dirs']} dirs")
    staged = piu.stage_walk(ULDIR)
    bin_count = 0
    for rel, mode, body in staged:
        if body is not None:
            bin_count += 1
            rows, _meta = piu.macho_check(body, rel, require_signature=(rel != "sbin/init"))
            bad = [c for c in rows if c[0] == "FAIL"]
            assert not bad, f"{rel} macho_check FAIL: {bad}"
            print(f"  macho_check PASS: {rel} ({len(body)} B)")
    print(f"Total staged Mach-O binaries/dylibs verified: {bin_count}")
    import plistlib
    tree_dir = os.path.join(tmp, "tree")
    ld_src = os.path.join(tree_dir, "LaunchDaemons")
    ov_entries = []
    # 1. com.apple.rapportd.plist: remove duplicate nearby-idswake
    rp_p = os.path.join(ld_src, "com.apple.rapportd.plist")
    if os.path.exists(rp_p):
        d = plistlib.loads(open(rp_p, "rb").read())
        ms = d.get("MachServices")
        if isinstance(ms, dict) and "com.apple.private.alloy.nearby-idswake" in ms:
            del ms["com.apple.private.alloy.nearby-idswake"]
            body = plistlib.dumps(d, fmt=plistlib.FMT_XML)
            ov_entries.append(("etc/airdrop-ld-f38/com.apple.rapportd.plist", 0o100644, body))
            print(f"  airdrop-ld-f38: rapportd.plist nearby-idswake removed ({len(body)} B)")
    # 2. com.apple.sharingd.plist: ensure sole owner of nearby-idswake
    sh_p = os.path.join(ld_src, "com.apple.sharingd.plist")
    if os.path.exists(sh_p):
        d = plistlib.loads(open(sh_p, "rb").read())
        ms = d.setdefault("MachServices", {})
        ms["com.apple.private.alloy.nearby-idswake"] = True
        body = plistlib.dumps(d, fmt=plistlib.FMT_XML)
        ov_entries.append(("etc/airdrop-ld-f38/com.apple.sharingd.plist", 0o100644, body))
        print(f"  airdrop-ld-f38: sharingd.plist nearby-idswake granted ({len(body)} B)")
    # 3. com.apple.mDNSResponder.plist: KeepAlive=True, EnablePressuredExit=False, ThrottleInterval=2
    md_p = os.path.join(ld_src, "com.apple.mDNSResponder.plist")
    if os.path.exists(md_p):
        d = plistlib.loads(open(md_p, "rb").read())
        d["KeepAlive"] = True
        d["EnablePressuredExit"] = False
        d["ThrottleInterval"] = 2
        d.pop("EnableTransactions", None)
        body = plistlib.dumps(d, fmt=plistlib.FMT_XML)
        ov_entries.append(("etc/airdrop-ld-f38/com.apple.mDNSResponder.plist", 0o100644, body))
        print(f"  airdrop-ld-f38: mDNSResponder.plist KeepAlive=True EnablePressuredExit=False ({len(body)} B)")
    staged_all = list(staged) + [("etc/airdrop-ld-f38", 0o040755, None)] + ov_entries
    piu.place_staged(os.path.join(tmp, "tree"), staged_all, 0, 0, os.path.join(tmp, "manifest"))
    made = os.path.join(tmp, "new.apfs")
    summary = piu.make_apfs(vol, os.path.join(tmp, "tree"), os.path.join(tmp, "manifest"), made, True, tmp)
    print(f"mkapfs.py: {summary}")
    problems = piu.apfs_verify(apfs, made, [(rel, mode, body) for rel, mode, body in staged])
    assert not problems, f"apfs_verify FAIL: {problems}"
    new_ramdisk = open(made, "rb").read() + tail
    print(f"Repacked ramdisk: {len(cur_ramdisk)} -> {len(new_ramdisk)} B")

entries = []
for name, data, off in payload.entries:
    if name == "kernel":
        data = k_bytes
    elif name == "ramdisk":
        data = new_ramdisk
    entries.append((name, data, off))
again = ppv.Payload(payload.blob, payload.dtb, payload.at, payload.size, entries)
out_bytes = ppv.rebuild(image, again, new_line)
piu.write_atomic(DST, out_bytes)

r = subprocess.run([
    "python3", "/mnt/rb3/hakios-spill/pack_probe_verify.py", "verify", DST, "--os", "i16",
    "--expect", "vayu_f37=1", "--expect", "vayu_f38=1",
    "--expect", "vayu_store_f38=1", "--expect", "vayu_airdrop_f38=1",
    "--expect", "cpu_suspend=2", "--expect", "vayu_usb_stable=1",
    "--expect", "vayu_cam_05x=1", "--expect", "vayu_ir=1",
    "--expect", "boot_menu=1", "--expect", "boot_menu29=1", "--expect", "flash_stage=1",
], capture_output=True, text=True)
print(r.stdout, r.stderr)
assert r.returncode == 0, "pack_probe_verify failed"
sha = hashlib.sha256(out_bytes).hexdigest()
open("/mnt/rb3/hakios-spill/f38-flash/SHA256SUMS", "a").write(f"{sha}  {os.path.basename(DST)}\n")
print(f"PACKED & VERIFIED: {DST} ({len(out_bytes)} B, sha256={sha})")
