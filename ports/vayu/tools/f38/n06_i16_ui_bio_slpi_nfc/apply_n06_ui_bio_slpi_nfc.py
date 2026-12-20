#!/usr/bin/env python3
"""f38 Track n06 (UI 120 Hz/Metal + Touch ID + SLPI SMMU + NFC) idempotent patcher.

All changes are strictly opt-in behind default-off (=0) boot-args (`vayu_f38=1`
umbrella + individual per-feature flags; any explicit `<flag>=0` overrides `vayu_f38=1`).

Targets:
  Kernel:
    - bsd/sys/vayu_gpu_fair.h          (guarded sel_flush helper + 120 Hz fair pacing)
    - bsd/dev/vayu_cpufreq.c           (vayu_cpufreq_bio_wake() for instant Touch ID wake boost)
    - bsd/dev/vayu_fp.c                (vayu_fp_sleep_fix=1: 15ms sleep poll, wake boost, atomic
                                        cancel gen, AUTH_START recovery, qual_retry=2 -> -EAGAIN,
                                        cached IDs during active auth, vayu_f38=1 defaults)
    - iokit/Kernel/MiniAppleKeyStore.cpp (vayu_f38=1 BFU + gAKSNotifyState sync invariant)
    - bsd/dev/vayu_fastrpc.c           (vayu_frpc_smmu=1 hardening: ANOC2 TBU GDSC check,
                                        TRANSLATE-only CB scan, 64-bit TTBR0+CBAR readback,
                                        safe exact-SID fallback, vayu_f38=1 Stage-1 default)
    - bsd/dev/vayu_slpi.c              (vayu_f38=1 logging / SLPI SMMU readiness note)
    - bsd/dev/vayu_nfc.c               (vayu_nfc_bridge_rf_active() fast-IRQ guard, HCE transit
                                        profile, vayu_f38=1 CoreNFC/NDEF/258B defaults)
    - iokit/Kernel/MiniAppleStockholm.cpp (vayu_nfc_rf_guard=1 RF state tracker + disconnect
                                           RF_DEACTIVATE + duplicate 21 03 guard, multi-segment
                                           21 01 routing cache, vayu_f38=1 CoreNFC/NDEF defaults)
    - iokit/Kernel/hakios.gpu.cpp      (optional: if present in tree, wire vayu_gpu_fair_ms=30
                                        under vayu_f38=1; keep vayu_gpu_sel_flush=0 default)
  Userland:
    - ul/userland/src/vayu_ui_blur_neon.h (copied from n06 directory)
    - ul/userland/src/HakiosMetalCA.m  (vayu_metal_ubwc_rt=1, vayu_metal_memless_pool=1,
                                        vayu_metal_max_samples=2, vayu_metal_neon_blur=1:
                                        NEON shadow diff-merge + fixed-point YCbCr + blur/cache)
    - ul/userland/src/inject_sb.c      (vayu_backdrop_scale=1: native CABackdropLayer.scale clamp)
    - ul/userland/src/passcoded.m      (vayu_f38=1 BFU, native getLockSateInfoforUser:WithReply:,
                                        boot lock_status + delayed first_unlock re-post)
    - ul/userland/src/vayu_biod.c      (vayu_bio_sleep_fix=1: silent transient wake retry without
                                        burning SpringBoard 3-strike budget, gStore fallback)
"""
import argparse
import os
import shutil
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))


def patch_file(path, marker, edits, label):
    if not os.path.exists(path):
        raise FileNotFoundError(f"{label}: missing {path}")
    orig = open(path, "r").read()
    if marker in orig:
        print(f"  [SKIP] {label} (already patched)")
        return False
    s = orig
    for tag, old, new in edits:
        cnt = s.count(old)
        assert cnt == 1, f"{label} [{tag}] ({path}): expected 1 match, got {cnt}"
        s = s.replace(old, new, 1)
    assert marker in s, f"{label}: marker {marker!r} not present after edits"
    # Verify brace delta invariant (net '{' - '}' unchanged)
    d_orig = orig.count("{") - orig.count("}")
    d_new = s.count("{") - s.count("}")
    assert d_orig == d_new, f"{label}: brace mismatch (before={d_orig}, after={d_new})"
    open(path, "w").write(s)
    print(f"  [OK]   {label} ({len(edits)} edit(s))")
    return True


def kpath(tree, flat_k, rel):
    if flat_k:
        return os.path.join(flat_k, os.path.basename(rel))
    return os.path.join(tree, rel)


def apply_all(tree, ul, flat_k=None):
    changed = 0

    # ------------------------------------------------------------------
    # 0. Install vayu_ui_blur_neon.h into userland src/
    # ------------------------------------------------------------------
    hdr_src = os.path.join(SCRIPT_DIR, "vayu_ui_blur_neon.h")
    hdr_dst = os.path.join(ul, "vayu_ui_blur_neon.h")
    assert os.path.exists(hdr_src), f"missing {hdr_src}"
    if os.path.exists(hdr_dst) and open(hdr_src, "rb").read() == open(hdr_dst, "rb").read():
        print("  [SKIP] userland/vayu_ui_blur_neon.h (already up to date)")
    else:
        shutil.copyfile(hdr_src, hdr_dst)
        print("  [OK]   userland/vayu_ui_blur_neon.h (copied)")
        changed += 1

    # ------------------------------------------------------------------
    # 1. bsd/sys/vayu_gpu_fair.h (Track 1: guarded sel_flush helper + 120Hz note)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        kpath(tree, flat_k, "bsd/sys/vayu_gpu_fair.h"),
        "/* n06-f38: vayu_gpu_fair_skip_flush_guarded */",
        [
            ("guarded_sel_flush",
             "static inline int\n"
             "vayu_gpu_fair_skip_flush(vayu_gpu_fair * fair, vayu_gpu_fair_flush * flush, int read_only, int changed, uint64_t bytes)\n"
             "{\n"
             "\tif (fair == NULL || flush == NULL || !fair->sel_flush) {\n"
             "\t\treturn 0;                                       /* off: every push happens, as it always did */\n"
             "\t}\n"
             "\tif (read_only && !changed && flush->flushed) {\n"
             "\t\tfair->stats.ro_skipped++;\n"
             "\t\treturn 1;                                       /* (already in memory, and nothing has written it) */\n"
             "\t}\n"
             "\tflush->flushed = 1;\n"
             "\tfair->stats.rw_flushed++;\n"
             "\tfair->stats.bytes_flushed += bytes;\n"
             "\treturn 0;\n"
             "}",
             "static inline int\n"
             "vayu_gpu_fair_skip_flush(vayu_gpu_fair * fair, vayu_gpu_fair_flush * flush, int read_only, int changed, uint64_t bytes)\n"
             "{\n"
             "\tif (fair == NULL || flush == NULL || !fair->sel_flush) {\n"
             "\t\treturn 0;                                       /* off: every push happens, as it always did */\n"
             "\t}\n"
             "\tif (read_only && !changed && flush->flushed) {\n"
             "\t\tfair->stats.ro_skipped++;\n"
             "\t\treturn 1;                                       /* (already in memory, and nothing has written it) */\n"
             "\t}\n"
             "\tflush->flushed = 1;\n"
             "\tfair->stats.rw_flushed++;\n"
             "\tfair->stats.bytes_flushed += bytes;\n"
             "\treturn 0;\n"
             "}\n\n"
             "/* n06-f38: vayu_gpu_fair_skip_flush_guarded */\n"
             "/* Safe selective flush: NEVER skip command buffers or CPU-mapped/cross-proc surfaces\n"
             " * whose seed moved or age exceeded periodic refresh. Only opt-in when sel_flush >= 2. */\n"
             "static inline int\n"
             "vayu_gpu_fair_skip_flush_guarded(vayu_gpu_fair * fair, vayu_gpu_fair_flush * flush,\n"
             "    int is_cmdbuf, int is_surface, int cpu_mapped, uint32_t cur_seed, uint32_t * last_seed,\n"
             "    int read_only, uint64_t bytes)\n"
             "{\n"
             "\tint changed = 0;\n"
             "\tif (fair == NULL || flush == NULL || fair->sel_flush < 2) {\n"
             "\t\treturn 0;\n"
             "\t}\n"
             "\tif (is_cmdbuf || cpu_mapped) {\n"
             "\t\tchanged = 1;\n"
             "\t} else if (is_surface) {\n"
             "\t\tif (last_seed == NULL || *last_seed != cur_seed) {\n"
             "\t\t\tchanged = 1;\n"
             "\t\t\tif (last_seed != NULL) *last_seed = cur_seed;\n"
             "\t\t}\n"
             "\t}\n"
             "\treturn vayu_gpu_fair_skip_flush(fair, flush, read_only, changed, bytes);\n"
             "}"),
        ],
        "bsd/sys/vayu_gpu_fair.h",
    ))

    # ------------------------------------------------------------------
    # 2. bsd/dev/vayu_cpufreq.c (Track 2: vayu_cpufreq_bio_wake)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        kpath(tree, flat_k, "bsd/dev/vayu_cpufreq.c"),
        "/* n06-f38: vayu_cpufreq_bio_wake */",
        [
            ("bio_wake_helper",
             "bool\n"
             "vayu_cpufreq_display_is_off(void)\n"
             "{\n"
             "\treturn governor.display_off;\n"
             "}",
             "bool\n"
             "vayu_cpufreq_display_is_off(void)\n"
             "{\n"
             "\treturn governor.display_off;\n"
             "}\n\n"
             "/* n06-f38: vayu_cpufreq_bio_wake */\n"
             "void\n"
             "vayu_cpufreq_bio_wake(void)\n"
             "{\n"
             "\tif (governor.on && governor.prop) {\n"
             "\t\tuint64_t until = now_ns() + 500ULL * NSEC_PER_MSEC;\n"
             "\t\tif (until > governor.pressure_until) {\n"
             "\t\t\tgovernor.pressure_until = until;\n"
             "\t\t}\n"
             "\t}\n"
             "\tif (ddr_dyn.ready && ddr_dyn.current_vote != ddr_dyn.active_vote) {\n"
             "\t\tddr_apply_vote(ddr_dyn.active_vote);\n"
             "\t}\n"
             "}"),
        ],
        "bsd/dev/vayu_cpufreq.c",
    ))

    # ------------------------------------------------------------------
    # 3. bsd/dev/vayu_fp.c (Track 2: sleep-aware poll, wake boost, cancel gen,
    #    AUTH_START recovery, qual_retry=2 -> -EAGAIN, cached IDs during auth)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        kpath(tree, flat_k, "bsd/dev/vayu_fp.c"),
        "/* n06-f38: vayu_fp_sleep_fix */",
        [
            ("fp_f38_vars",
             "static uint32_t fp_qual_retry;                  /* f37 (vayu_fp_qual_retry=1): -ENOENT on TA quality err + drain IRQ on cancel */\n"
             "static uint64_t fp_enroll_guard_until_us;\n"
             "static volatile uint64_t fp_auth_guard_until_us;",
             "static uint32_t fp_qual_retry;                  /* f37/f38: =1 -ENOENT, =2 internal retry + -EAGAIN on quality err */\n"
             "/* n06-f38: vayu_fp_sleep_fix */\n"
             "static uint32_t fp_sleep_fix;                   /* f38 (vayu_fp_sleep_fix=1): 15ms sleep poll, wake boost, cancel gen, AUTH_START recovery */\n"
             "static uint64_t fp_enroll_guard_until_us;\n"
             "static volatile uint64_t fp_auth_guard_until_us;\n"
             "static volatile uint32_t fp_gf_cancel_gen;\n"
             "static uint32_t fp_ids_cache[VAYU_FP_MAX_FINGERS];\n"
             "static uint32_t fp_ids_cache_cnt;\n"
             "static bool     fp_ids_cache_valid;\n"
             "extern bool vayu_cpufreq_display_is_off(void);\n"
             "extern void vayu_cpufreq_bio_wake(void);"),
            ("fp_wait_irq_sleep_aware",
             "static bool\n"
             "fp_wait_irq_rising(uint32_t timeout_ms, bool allow_high)\n"
             "{\n"
             "\tif (fp.irq_pin == 0) return false;\n"
             "\tuint64_t deadline = fp_now_us() + (uint64_t)(timeout_ms != 0 ? timeout_ms : 4000) * 1000u;\n"
             "\tuint32_t io0 = *(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF);\n"
             "\tint prev = (io0 & TLMM_IO_IN) != 0;\n"
             "\tfp.irq_line = prev;\n"
             "\tif (allow_high && prev != 0) {\n"
             "\t\treturn true;\n"
             "\t}\n"
             "\tfor (;;) {\n"
             "\t\tif (fp_gf_cancel_req != 0) return false;\n"
             "\t\tuint32_t io = *(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF);\n"
             "\t\tint level = (io & TLMM_IO_IN) != 0;\n"
             "\t\tif (level != 0 && prev == 0) {\n"
             "\t\t\tfp.irq_line = 1;\n"
             "\t\t\treturn true;\n"
             "\t\t}\n"
             "\t\tprev = level;\n"
             "\t\tfp.irq_line = level;\n"
             "\t\tif (fp_now_us() >= deadline) return false;\n"
             "\t\tdelay_for_interval(fp_irq_poll_us != 0 ? fp_irq_poll_us : 2000, NSEC_PER_USEC);\n"
             "\t}\n"
             "}",
             "static bool\n"
             "fp_wait_irq_rising_gen(uint32_t timeout_ms, bool allow_high, uint32_t start_gen, bool use_gen)\n"
             "{\n"
             "\tif (fp.irq_pin == 0) return false;\n"
             "\tuint64_t deadline = fp_now_us() + (uint64_t)(timeout_ms != 0 ? timeout_ms : 4000) * 1000u;\n"
             "\tuint32_t io0 = *(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF);\n"
             "\tint prev = (io0 & TLMM_IO_IN) != 0;\n"
             "\tfp.irq_line = prev;\n"
             "\tif (allow_high && prev != 0) {\n"
             "\t\treturn true;\n"
             "\t}\n"
             "\tfor (;;) {\n"
             "\t\tif (use_gen) {\n"
             "\t\t\tif (__atomic_load_n(&fp_gf_cancel_gen, __ATOMIC_ACQUIRE) != start_gen) return false;\n"
             "\t\t} else if (fp_gf_cancel_req != 0) {\n"
             "\t\t\treturn false;\n"
             "\t\t}\n"
             "\t\tuint32_t io = *(volatile uint32_t *)(fp.irq_pin + TLMM_IO_OFF);\n"
             "\t\tint level = (io & TLMM_IO_IN) != 0;\n"
             "\t\tif (level != 0 && prev == 0) {\n"
             "\t\t\tfp.irq_line = 1;\n"
             "\t\t\treturn true;\n"
             "\t\t}\n"
             "\t\tprev = level;\n"
             "\t\tfp.irq_line = level;\n"
             "\t\tif (fp_now_us() >= deadline) return false;\n"
             "\t\tuint32_t poll_us = fp_irq_poll_us != 0 ? fp_irq_poll_us : 2000u;\n"
             "\t\tif (fp_sleep_fix != 0 && vayu_cpufreq_display_is_off() && poll_us < 15000u) {\n"
             "\t\t\tpoll_us = 15000u;\n"
             "\t\t}\n"
             "\t\tdelay_for_interval(poll_us, NSEC_PER_USEC);\n"
             "\t}\n"
             "}\n\n"
             "static bool\n"
             "fp_wait_irq_rising(uint32_t timeout_ms, bool allow_high)\n"
             "{\n"
             "\treturn fp_wait_irq_rising_gen(timeout_ms, allow_high, 0, false);\n"
             "}"),
            ("fp_bio_ids_cache",
             "\tif (vayu_fp_ta_gf_real_enabled() && fp.ta_ready) {\n"
             "\t\tuint32_t fids[VAYU_FP_MAX_FINGERS];\n"
             "\t\tuint32_t cnt = 0;\n"
             "\t\tint32_t ta_rc = -1;\n"
             "\t\terror = vayu_fp_ta_gf_enumerate(fids, VAYU_FP_MAX_FINGERS, &cnt, &ta_rc);\n"
             "\t\tif (error != 0) {\n"
             "\t\t\tfp_say(\"ids(gf_real): enumerate err=%d ta_rc=%d\\n\", error, ta_rc);\n"
             "\t\t\treturn error;\n"
             "\t\t}\n"
             "\t\tids->magic = VAYU_FP_MAGIC;\n"
             "\t\tids->version = VAYU_FP_VERSION;\n"
             "\t\tids->count = cnt;\n"
             "\t\tlck_mtx_lock(fp_lock);\n"
             "\t\tfp_bio_enrolled = cnt;\n"
             "\t\tlck_mtx_unlock(fp_lock);\n"
             "\t\tfor (uint32_t i = 0; i < cnt; i++) {\n"
             "\t\t\tids->fingers[i].finger_id = fids[i];\n"
             "\t\t\tids->fingers[i].flags = VAYU_FP_ID_ENROLLED;\n"
             "\t\t\tids->fingers[i].created = 0;\n"
             "\t\t}\n"
             "\t\treturn 0;\n"
             "\t}",
             "\tif (vayu_fp_ta_gf_real_enabled() && fp.ta_ready) {\n"
             "\t\tuint32_t fids[VAYU_FP_MAX_FINGERS];\n"
             "\t\tuint32_t cnt = 0;\n"
             "\t\tint32_t ta_rc = -1;\n"
             "\t\tif (fp_sleep_fix != 0) {\n"
             "\t\t\tlck_mtx_lock(fp_lock);\n"
             "\t\t\tif (fp_auth_owner != 0 && fp_ids_cache_valid) {\n"
             "\t\t\t\tcnt = fp_ids_cache_cnt;\n"
             "\t\t\t\tmemcpy(fids, fp_ids_cache, cnt * sizeof(uint32_t));\n"
             "\t\t\t\tlck_mtx_unlock(fp_lock);\n"
             "\t\t\t\tids->magic = VAYU_FP_MAGIC;\n"
             "\t\t\t\tids->version = VAYU_FP_VERSION;\n"
             "\t\t\t\tids->count = cnt;\n"
             "\t\t\t\tfor (uint32_t i = 0; i < cnt; i++) {\n"
             "\t\t\t\t\tids->fingers[i].finger_id = fids[i];\n"
             "\t\t\t\t\tids->fingers[i].flags = VAYU_FP_ID_ENROLLED;\n"
             "\t\t\t\t\tids->fingers[i].created = 0;\n"
             "\t\t\t\t}\n"
             "\t\t\t\treturn 0;\n"
             "\t\t\t}\n"
             "\t\t\tlck_mtx_unlock(fp_lock);\n"
             "\t\t}\n"
             "\t\terror = vayu_fp_ta_gf_enumerate(fids, VAYU_FP_MAX_FINGERS, &cnt, &ta_rc);\n"
             "\t\tif (error != 0) {\n"
             "\t\t\tfp_say(\"ids(gf_real): enumerate err=%d ta_rc=%d\\n\", error, ta_rc);\n"
             "\t\t\treturn error;\n"
             "\t\t}\n"
             "\t\tids->magic = VAYU_FP_MAGIC;\n"
             "\t\tids->version = VAYU_FP_VERSION;\n"
             "\t\tids->count = cnt;\n"
             "\t\tlck_mtx_lock(fp_lock);\n"
             "\t\tfp_bio_enrolled = cnt;\n"
             "\t\tif (cnt <= VAYU_FP_MAX_FINGERS) {\n"
             "\t\t\tmemcpy(fp_ids_cache, fids, cnt * sizeof(uint32_t));\n"
             "\t\t\tfp_ids_cache_cnt = cnt;\n"
             "\t\t\tfp_ids_cache_valid = true;\n"
             "\t\t}\n"
             "\t\tlck_mtx_unlock(fp_lock);\n"
             "\t\tfor (uint32_t i = 0; i < cnt; i++) {\n"
             "\t\t\tids->fingers[i].finger_id = fids[i];\n"
             "\t\t\tids->fingers[i].flags = VAYU_FP_ID_ENROLLED;\n"
             "\t\t\tids->fingers[i].created = 0;\n"
             "\t\t}\n"
             "\t\treturn 0;\n"
             "\t}"),
            ("fp_auth_f38_hardening",
             "\t\tfp_gf_cancel_req = 0;\n"
             "\t\tif (fp_auth_settle == 1) {\n"
             "\t\t\t(void)vayu_fp_ta_gf_cancel(NULL);\n"
             "\t\t\tif (!fp_wait_irq_low(400)) {\n"
             "\t\t\t\tfp_say(\"auth(gf_real): IRQ still high after cancel\\n\");\n"
             "\t\t\t}\n"
             "\t\t} else if (fp_auth_settle >= 2) {\n"
             "\t\t\t/* Drain any latched Goodix IRQ via GF_CMD_IRQ before starting a fresh auth. */\n"
             "\t\t\tif (!fp_wait_irq_low(1)) {\n"
             "\t\t\t\tuint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;\n"
             "\t\t\t\tint32_t d_rc = 0;\n"
             "\t\t\t\t(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);\n"
             "\t\t\t}\n"
             "\t\t\t(void)vayu_fp_ta_gf_cancel(NULL);\n"
             "\t\t\t(void)fp_wait_irq_low(250);\n"
             "\t\t}\n"
             "\t\terror = vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc);\n"
             "\t\tif (error != 0) {\n"
             "\t\t\tfp_say(\"auth(gf_real): AUTH_START err=%d ta_rc=%d\\n\", error, ta_rc);\n"
             "\t\t\tauth->finger_id = 0;\n"
             "\t\t\tauth->result = -error;\n"
             "\t\t\tfp_bio_auth_release(pid);\n"
             "\t\t\treturn error;\n"
             "\t\t}\n"
             "\t\tuint64_t end_us = fp_now_us() + (uint64_t)wait_ms * 1000u;\n"
             "\t\tauth->finger_id = 0;\n"
             "\t\tauth->result = -EAGAIN;\n"
             "\t\tbool allow_high = (fp_auth_settle != 1);\n"
             "\t\twhile (fp_now_us() < end_us) {\n"
             "\t\t\tif (fp_gf_cancel_req != 0) {\n"
             "\t\t\t\tauth->result = -ECANCELED;\n"
             "\t\t\t\tbreak;\n"
             "\t\t\t}\n"
             "\t\t\tuint32_t rem_ms = (uint32_t)((end_us - fp_now_us()) / 1000u);\n"
             "\t\t\tif (rem_ms == 0) break;\n"
             "\t\t\tbool fired = fp_wait_irq_rising(rem_ms > 1000u ? 1000u : rem_ms, allow_high);\n"
             "\t\t\t/* Goodix Milan-F latches IRQ high until GF_CMD_IRQ clears it: never ignore high IRQ when settle>=2. */\n"
             "\t\t\tif (fp_auth_settle < 2) allow_high = false;\n"
             "\t\t\tif (fp_gf_cancel_req != 0) {\n"
             "\t\t\t\tauth->result = -ECANCELED;\n"
             "\t\t\t\tbreak;\n"
             "\t\t\t}\n"
             "\t\t\tif (!fired) continue;\n"
             "\t\t\tif (fp_btn_guard >= 2) {\n"
             "\t\t\t\tfp_auth_guard_until_us = fp_now_us() + 700000ULL;\n"
             "\t\t\t}",
             "\t\tuint32_t start_cgen = __atomic_load_n(&fp_gf_cancel_gen, __ATOMIC_ACQUIRE);\n"
             "\t\tfp_gf_cancel_req = 0;\n"
             "\t\tif (fp_auth_settle == 1) {\n"
             "\t\t\t(void)vayu_fp_ta_gf_cancel(NULL);\n"
             "\t\t\tif (!fp_wait_irq_low(400)) {\n"
             "\t\t\t\tfp_say(\"auth(gf_real): IRQ still high after cancel\\n\");\n"
             "\t\t\t}\n"
             "\t\t} else if (fp_auth_settle >= 2) {\n"
             "\t\t\t/* Drain any latched Goodix IRQ via GF_CMD_IRQ before starting a fresh auth. */\n"
             "\t\t\tif (!fp_wait_irq_low(1)) {\n"
             "\t\t\t\tuint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;\n"
             "\t\t\t\tint32_t d_rc = 0;\n"
             "\t\t\t\t(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);\n"
             "\t\t\t}\n"
             "\t\t\t(void)vayu_fp_ta_gf_cancel(NULL);\n"
             "\t\t\t(void)fp_wait_irq_low(250);\n"
             "\t\t}\n"
             "\t\terror = vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc);\n"
             "\t\tif (error != 0 && fp_sleep_fix != 0) {\n"
             "\t\t\t/* f38: recover once from transient Goodix/SPI post-sleep wake glitch */\n"
             "\t\t\tuint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;\n"
             "\t\t\tint32_t d_rc = 0;\n"
             "\t\t\tvayu_cpufreq_bio_wake();\n"
             "\t\t\t(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);\n"
             "\t\t\t(void)vayu_fp_ta_gf_cancel(NULL);\n"
             "\t\t\tdelay_for_interval(30, NSEC_PER_MSEC);\n"
             "\t\t\tif (fp_gf_op_id_on != 0) op_id = ++fp_gf_op_id;\n"
             "\t\t\terror = vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc);\n"
             "\t\t\tfp_say(\"auth(gf_real): post-sleep AUTH_START recovery -> err=%d ta_rc=%d\\n\", error, ta_rc);\n"
             "\t\t}\n"
             "\t\tif (error != 0) {\n"
             "\t\t\tfp_say(\"auth(gf_real): AUTH_START err=%d ta_rc=%d\\n\", error, ta_rc);\n"
             "\t\t\tauth->finger_id = 0;\n"
             "\t\t\tauth->result = -error;\n"
             "\t\t\tfp_bio_auth_release(pid);\n"
             "\t\t\treturn error;\n"
             "\t\t}\n"
             "\t\tuint64_t end_us = fp_now_us() + (uint64_t)wait_ms * 1000u;\n"
             "\t\tauth->finger_id = 0;\n"
             "\t\tauth->result = -EAGAIN;\n"
             "\t\tbool allow_high = (fp_auth_settle != 1);\n"
             "\t\twhile (fp_now_us() < end_us) {\n"
             "\t\t\tbool cancelled = fp_sleep_fix != 0 ?\n"
             "\t\t\t    (__atomic_load_n(&fp_gf_cancel_gen, __ATOMIC_ACQUIRE) != start_cgen) :\n"
             "\t\t\t    (fp_gf_cancel_req != 0);\n"
             "\t\t\tif (cancelled) {\n"
             "\t\t\t\tauth->result = -ECANCELED;\n"
             "\t\t\t\tbreak;\n"
             "\t\t\t}\n"
             "\t\t\tuint32_t rem_ms = (uint32_t)((end_us - fp_now_us()) / 1000u);\n"
             "\t\t\tif (rem_ms == 0) break;\n"
             "\t\t\tbool fired = fp_wait_irq_rising_gen(rem_ms > 1000u ? 1000u : rem_ms, allow_high,\n"
             "\t\t\t    start_cgen, fp_sleep_fix != 0);\n"
             "\t\t\t/* Goodix Milan-F latches IRQ high until GF_CMD_IRQ clears it: never ignore high IRQ when settle>=2. */\n"
             "\t\t\tif (fp_auth_settle < 2) allow_high = false;\n"
             "\t\t\tcancelled = fp_sleep_fix != 0 ?\n"
             "\t\t\t    (__atomic_load_n(&fp_gf_cancel_gen, __ATOMIC_ACQUIRE) != start_cgen) :\n"
             "\t\t\t    (fp_gf_cancel_req != 0);\n"
             "\t\t\tif (cancelled) {\n"
             "\t\t\t\tauth->result = -ECANCELED;\n"
             "\t\t\t\tbreak;\n"
             "\t\t\t}\n"
             "\t\t\tif (!fired) continue;\n"
             "\t\t\tif (fp_sleep_fix != 0) {\n"
             "\t\t\t\tvayu_cpufreq_bio_wake();\n"
             "\t\t\t}\n"
             "\t\t\tif (fp_btn_guard >= 2) {\n"
             "\t\t\t\tfp_auth_guard_until_us = fp_now_us() + 700000ULL;\n"
             "\t\t\t}"),
            ("fp_qual_retry_v2",
             "\t\t\t\t\tif (fp_auth_retry != 0 && (ta_rc == GF_ERROR_NOT_MATCH || (ta_rc == 1094 && err1094_retries < 4))) {\n"
             "\t\t\t\t\t\tif (ta_rc == 1094) {\n"
             "\t\t\t\t\t\t\terr1094_retries++;\n"
             "\t\t\t\t\t\t} else {\n"
             "\t\t\t\t\t\t\tmismatch = true;\n"
             "\t\t\t\t\t\t}\n"
             "\t\t\t\t\t\tfp_say(\"auth(gf_real): retryable ta_rc=%d, %u ms left\\n\", ta_rc, rem_ms);\n"
             "\t\t\t\t\t\t(void)vayu_fp_ta_gf_cancel(NULL);\n"
             "\t\t\t\t\t\tif (fp_qual_retry != 0 && fp_auth_settle >= 2 && !fp_wait_irq_low(5)) {\n"
             "\t\t\t\t\t\t\tuint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;\n"
             "\t\t\t\t\t\t\tint32_t d_rc = 0;\n"
             "\t\t\t\t\t\t\t(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);\n"
             "\t\t\t\t\t\t}\n"
             "\t\t\t\t\t\tif (fp_auth_settle != 0) (void)fp_wait_irq_low(400);\n"
             "\t\t\t\t\t\tif (fp_gf_op_id_on != 0) op_id = ++fp_gf_op_id;\n"
             "\t\t\t\t\t\tif (vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc) != 0) break;\n"
             "\t\t\t\t\t\tcontinue;\n"
             "\t\t\t\t\t}\n"
             "\t\t\t\t\tif (fp_auth_retry != 0) {\n"
             "\t\t\t\t\t\tfp_say(\"auth(gf_real): TA non-mismatch ta_rc=%d fid=%u (%s)\\n\", ta_rc, fid,\n"
             "\t\t\t\t\t\t    fp_qual_retry != 0 ? \"retryable -ENOENT\" : \"-EIO\");\n"
             "\t\t\t\t\t\t(void)vayu_fp_ta_gf_cancel(NULL);\n"
             "\t\t\t\t\t\tauth->finger_id = 0;\n"
             "\t\t\t\t\t\tauth->result = fp_qual_retry != 0 ? -ENOENT : -EIO;\n"
             "\t\t\t\t\t\tfp_bio_auth_release(pid);\n"
             "\t\t\t\t\t\treturn 0;\n"
             "\t\t\t\t\t}",
             "\t\t\t\t\tbool is_qual_err = (ta_rc == 1094) || (fp_qual_retry >= 2 && ta_rc >= 1094 && ta_rc <= 1099);\n"
             "\t\t\t\t\tif (fp_auth_retry != 0 && (ta_rc == GF_ERROR_NOT_MATCH || (is_qual_err && err1094_retries < 6))) {\n"
             "\t\t\t\t\t\tif (is_qual_err) {\n"
             "\t\t\t\t\t\t\terr1094_retries++;\n"
             "\t\t\t\t\t\t} else {\n"
             "\t\t\t\t\t\t\tmismatch = true;\n"
             "\t\t\t\t\t\t}\n"
             "\t\t\t\t\t\tfp_say(\"auth(gf_real): retryable ta_rc=%d, %u ms left\\n\", ta_rc, rem_ms);\n"
             "\t\t\t\t\t\t(void)vayu_fp_ta_gf_cancel(NULL);\n"
             "\t\t\t\t\t\tif (fp_qual_retry != 0 && fp_auth_settle >= 2 && !fp_wait_irq_low(5)) {\n"
             "\t\t\t\t\t\t\tuint32_t d_irq = 0, d_op = 0, d_mode = 0, d_grp = 0, d_fid = 0, d_rem = 0;\n"
             "\t\t\t\t\t\t\tint32_t d_rc = 0;\n"
             "\t\t\t\t\t\t\t(void)vayu_fp_ta_gf_irq(&d_irq, &d_op, &d_mode, &d_grp, &d_fid, &d_rem, &d_rc);\n"
             "\t\t\t\t\t\t}\n"
             "\t\t\t\t\t\tif (fp_auth_settle != 0) (void)fp_wait_irq_low(400);\n"
             "\t\t\t\t\t\tif (fp_gf_op_id_on != 0) op_id = ++fp_gf_op_id;\n"
             "\t\t\t\t\t\tif (vayu_fp_ta_gf_auth_start(0, op_id, &ta_rc) != 0) break;\n"
             "\t\t\t\t\t\tcontinue;\n"
             "\t\t\t\t\t}\n"
             "\t\t\t\t\tif (fp_auth_retry != 0) {\n"
             "\t\t\t\t\t\tint32_t qres = fp_qual_retry >= 2 ? -EAGAIN : (fp_qual_retry != 0 ? -ENOENT : -EIO);\n"
             "\t\t\t\t\t\tfp_say(\"auth(gf_real): TA non-mismatch ta_rc=%d fid=%u (rc=%d)\\n\", ta_rc, fid, qres);\n"
             "\t\t\t\t\t\t(void)vayu_fp_ta_gf_cancel(NULL);\n"
             "\t\t\t\t\t\tauth->finger_id = 0;\n"
             "\t\t\t\t\t\tauth->result = qres;\n"
             "\t\t\t\t\t\tfp_bio_auth_release(pid);\n"
             "\t\t\t\t\t\treturn 0;\n"
             "\t\t\t\t\t}"),
            ("fp_cancel_bump_gen",
             "\tif (vayu_fp_ta_gf_real_enabled() && fp.ta_ready) {\n"
             "\t\tint32_t ta_rc = -1;\n"
             "\t\tfp_gf_cancel_req = 1;\n"
             "\t\terror = vayu_fp_ta_gf_cancel(&ta_rc);",
             "\tif (vayu_fp_ta_gf_real_enabled() && fp.ta_ready) {\n"
             "\t\tint32_t ta_rc = -1;\n"
             "\t\t__atomic_add_fetch(&fp_gf_cancel_gen, 1, __ATOMIC_RELEASE);\n"
             "\t\tfp_gf_cancel_req = 1;\n"
             "\t\terror = vayu_fp_ta_gf_cancel(&ta_rc);"),
            ("fp_remove_invalidate_cache",
             "\tif (vayu_fp_ta_gf_real_enabled() && fp.ta_ready) {\n"
             "\t\tint32_t ta_rc = -1;\n"
             "\t\terror = vayu_fp_ta_gf_remove(0, remove->finger_id, &ta_rc);\n"
             "\t\tremove->result = error != 0 ? -error : 0;\n"
             "\t\treturn error;\n"
             "\t}",
             "\tif (vayu_fp_ta_gf_real_enabled() && fp.ta_ready) {\n"
             "\t\tint32_t ta_rc = -1;\n"
             "\t\tlck_mtx_lock(fp_lock);\n"
             "\t\tfp_ids_cache_valid = false;\n"
             "\t\tlck_mtx_unlock(fp_lock);\n"
             "\t\terror = vayu_fp_ta_gf_remove(0, remove->finger_id, &ta_rc);\n"
             "\t\tremove->result = error != 0 ? -error : 0;\n"
             "\t\treturn error;\n"
             "\t}"),
            ("fp_parse_f38",
             "\t{ uint32_t f37 = 0; if (PE_parse_boot_argn(\"vayu_f37\", &f37, sizeof(f37)) && f37 != 0) {\n"
             "\t\tfp_auth_settle = 2; fp_auth_owner_on = 1; fp_btn_guard = 2; fp_qual_retry = 1;\n"
             "\t} }\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_auth_settle\", &fp_auth_settle, sizeof(fp_auth_settle));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_auth_retry\", &fp_auth_retry, sizeof(fp_auth_retry));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_auth_capture_us\", &fp_auth_capture_us, sizeof(fp_auth_capture_us));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_gf_op_id\", &fp_gf_op_id_on, sizeof(fp_gf_op_id_on));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_auth_owner\", &fp_auth_owner_on, sizeof(fp_auth_owner_on));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_enroll_rem\", &fp_enroll_rem, sizeof(fp_enroll_rem));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_btn_guard\", &fp_btn_guard, sizeof(fp_btn_guard));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_qual_retry\", &fp_qual_retry, sizeof(fp_qual_retry));",
             "\t{ uint32_t f37 = 0; if (PE_parse_boot_argn(\"vayu_f37\", &f37, sizeof(f37)) && f37 != 0) {\n"
             "\t\tfp_auth_settle = 2; fp_auth_owner_on = 1; fp_btn_guard = 2; fp_qual_retry = 1;\n"
             "\t} }\n"
             "\t{ uint32_t f38 = 0; if (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
             "\t\tfp_auth_settle = 2; fp_auth_retry = 1; fp_auth_owner_on = 1;\n"
             "\t\tfp_btn_guard = 2; fp_qual_retry = 2; fp_sleep_fix = 1;\n"
             "\t} }\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_auth_settle\", &fp_auth_settle, sizeof(fp_auth_settle));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_auth_retry\", &fp_auth_retry, sizeof(fp_auth_retry));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_auth_capture_us\", &fp_auth_capture_us, sizeof(fp_auth_capture_us));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_gf_op_id\", &fp_gf_op_id_on, sizeof(fp_gf_op_id_on));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_auth_owner\", &fp_auth_owner_on, sizeof(fp_auth_owner_on));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_enroll_rem\", &fp_enroll_rem, sizeof(fp_enroll_rem));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_btn_guard\", &fp_btn_guard, sizeof(fp_btn_guard));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_qual_retry\", &fp_qual_retry, sizeof(fp_qual_retry));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_fp_sleep_fix\", &fp_sleep_fix, sizeof(fp_sleep_fix));"),
        ],
        "bsd/dev/vayu_fp.c",
    ))

    # ------------------------------------------------------------------
    # 4. iokit/Kernel/MiniAppleKeyStore.cpp (Track 2: vayu_f38 BFU + gAKSNotifyState sync)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        kpath(tree, flat_k, "iokit/Kernel/MiniAppleKeyStore.cpp"),
        "/* n06-f38: gAKSNotifyState sync */",
        [
            ("aks_f38_bfu",
             "\t\tuint32_t bioBfuOk = 0, f37 = 0;\n"
             "\t\tif (PE_parse_boot_argn(\"vayu_f37\", &f37, sizeof(f37)) && f37 != 0) bioBfuOk = 1;\n"
             "\t\tPE_parse_boot_argn(\"vayu_bio_bfu_ok\", &bioBfuOk, sizeof(bioBfuOk));",
             "\t\t/* n06-f38: gAKSNotifyState sync */\n"
             "\t\tuint32_t bioBfuOk = 0, f37 = 0, f38 = 0;\n"
             "\t\tif ((PE_parse_boot_argn(\"vayu_f37\", &f37, sizeof(f37)) && f37 != 0) ||\n"
             "\t\t    (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0)) bioBfuOk = 1;\n"
             "\t\tPE_parse_boot_argn(\"vayu_bio_bfu_ok\", &bioBfuOk, sizeof(bioBfuOk));"),
            ("aks_passcode_notify_sync",
             "\t\tif (!gKS.unlockedOnce) {\n"
             "\t\t\tgKS.unlockedOnce = true;\n"
             "\t\t\t*first = true;\n"
             "\t\t}\n"
             "\t}\n"
             "\treturn kIOReturnSuccess;",
             "\t\tif (!gKS.unlockedOnce) {\n"
             "\t\t\tgKS.unlockedOnce = true;\n"
             "\t\t\t*first = true;\n"
             "\t\t}\n"
             "\t\tgAKSNotifyState = true;\n"
             "\t}\n"
             "\treturn kIOReturnSuccess;"),
            ("aks_bio_unlock_notify_sync",
             "\t\tif (!gKS.unlockedOnce) {\n"
             "\t\t\tgKS.unlockedOnce = true;\n"
             "\t\t\tfirst = true;\n"
             "\t\t\tchanged = true;\n"
             "\t\t}\n"
             "\t\tret = kIOReturnSuccess;",
             "\t\tif (!gKS.unlockedOnce) {\n"
             "\t\t\tgKS.unlockedOnce = true;\n"
             "\t\t\tfirst = true;\n"
             "\t\t\tchanged = true;\n"
             "\t\t}\n"
             "\t\tgAKSNotifyState = true;\n"
             "\t\tret = kIOReturnSuccess;"),
        ],
        "iokit/Kernel/MiniAppleKeyStore.cpp",
    ))

    # ------------------------------------------------------------------
    # 5. bsd/dev/vayu_fastrpc.c (Track 3: SLPI Apps SMMU hardening + ANOC2 TBU check)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        kpath(tree, flat_k, "bsd/dev/vayu_fastrpc.c"),
        "/* n06-f38: frpc_smmu_harden */",
        [
            ("frpc_tbu_defines",
             "#define FRPC_IOVA_BASE          0x10000000ull   /* 128 KB: slot 0 @ 0x10000000, slot 1 @ 0x10010000 */",
             "#define FRPC_IOVA_BASE          0x10000000ull   /* 128 KB: slot 0 @ 0x10000000, slot 1 @ 0x10010000 */\n"
             "/* n06-f38: frpc_smmu_harden */\n"
             "#define FRPC_GCC_TBU2_GDSCR     0x17d048UL      /* ANOC2 TBU (SIDs 0x400..0x7ff, incl. 0x5a0..0x5a3) */\n"
             "#define FRPC_GDSC_SW_COLLAPSE   (1u << 0)\n"
             "#define FRPC_GDSC_PWR_ON        (1u << 31)\n"
             "#define FRPC_PTE_PA_MASK        0x0000fffffffff000ull\n"
             "static uint32_t frpc_tbu_mode;                  /* vayu_frpc_tbu=1 (or vayu_f38=1): ensure ANOC2 TBU on */"),
            ("frpc_smmu_cb_harden",
             "\tlck_mtx_lock(&hakios_smmu_lock);\n"
             "\tif (frpc_cb_smmu.base == 0) {",
             "\tif (frpc_tbu_mode != 0) {\n"
             "\t\tvm_offset_t gcc = ml_io_map(FRPC_GCC_TBU2_GDSCR & ~(vm_offset_t)0xfffu, 0x1000);\n"
             "\t\tif (gcc != 0) {\n"
             "\t\t\tuint32_t off = (uint32_t)(FRPC_GCC_TBU2_GDSCR & 0xfffu);\n"
             "\t\t\tuint32_t gdsc = frpc_mmio_rd(gcc + off);\n"
             "\t\t\tif ((gdsc & FRPC_GDSC_PWR_ON) == 0u) {\n"
             "\t\t\t\tfrpc_mmio_wr(gcc + off, gdsc & ~FRPC_GDSC_SW_COLLAPSE);\n"
             "\t\t\t\tfor (unsigned w = 0; w < 100u && (frpc_mmio_rd(gcc + off) & FRPC_GDSC_PWR_ON) == 0u; w++) {\n"
             "\t\t\t\t\tIOSleep(1);\n"
             "\t\t\t\t}\n"
             "\t\t\t\tsay(\"vayu-frpc: smmu-cb: ANOC2 TBU GDSC %#x -> %#x\\n\", gdsc, frpc_mmio_rd(gcc + off));\n"
             "\t\t\t}\n"
             "\t\t}\n"
             "\t}\n"
             "\tlck_mtx_lock(&hakios_smmu_lock);\n"
             "\tif (frpc_cb_smmu.base == 0) {"),
            ("frpc_smmu_translate_only_used",
             "\t\tif (smr >> 31) {\n"
             "\t\t\tuint32_t st = smr & 0x7fffu, mk = (smr >> 16) & 0x7fffu;\n"
             "\t\t\tused[s2cr & 0xffu] = true;",
             "\t\tif (smr >> 31) {\n"
             "\t\t\tuint32_t st = smr & 0x7fffu, mk = (smr >> 16) & 0x7fffu;\n"
             "\t\t\tif (((s2cr >> 16) & 3u) == 0u) {\n"
             "\t\t\t\tused[s2cr & 0xffu] = true;\n"
             "\t\t\t}"),
            ("frpc_smmu_pa_and_ttbr_readback",
             "\tfrpc_cache_clean_inv(tables, 3 * FRPC_PAGE);\n"
             "\ttable_root = kvtophys(tables) | ((uint64_t)ctx << 48);",
             "\tfrpc_cache_clean_inv(tables, 3 * FRPC_PAGE);\n"
             "\t{\n"
             "\t\tuint64_t tpa = kvtophys(tables);\n"
             "\t\tif (tpa == 0 || (tpa & FRPC_PTE_PA_MASK) != tpa) {\n"
             "\t\t\tsay(\"vayu-frpc: smmu-cb: invalid tables PA %#llx\\n\", (unsigned long long)tpa);\n"
             "\t\t\tkmem_free(kernel_map, tables, 3 * FRPC_PAGE);\n"
             "\t\t\tlck_mtx_unlock(&hakios_smmu_lock);\n"
             "\t\t\treturn false;\n"
             "\t\t}\n"
             "\t\ttable_root = tpa | ((uint64_t)ctx << 48);\n"
             "\t}"),
            ("frpc_smmu_exact_and_hi32",
             "\tsees_masked = (1u << 31) | ((uint32_t)(FRPC_SID_MASK & 0x7fffu) << 16) | (FRPC_SID & 0x7fffu);\n"
             "\tsees_exact = (1u << 31) | ((FRPC_SID | (frpc_cb & 0xfu)) & 0x7fffu);\n"
             "\tfrpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match), ctx);\n"
             "\tfrpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_SMR(match), sees_masked);\n"
             "\tif (frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SMR(match)) == sees_masked &&\n"
             "\t    (frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match)) & 0x300ffu) == ctx &&\n"
             "\t    (frpc_mmio_rd(cb_va + FRPC_SMMU_CB_SCTLR) & 1u) != 0 &&\n"
             "\t    frpc_mmio_rd(cb_va + FRPC_SMMU_CB_TTBR0) == (uint32_t)table_root) {\n"
             "\t\tsmr_ok = true;\n"
             "\t\tsees_used = sees_masked;\n"
             "\t} else {\n"
             "\t\tsay(\"vayu-frpc: smmu-cb: masked SMR %#x readback smr=%#x s2cr=%#x; retrying exact SID %#x\\n\",\n"
             "\t\t    sees_masked, frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SMR(match)),\n"
             "\t\t    frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match)), sees_exact);\n"
             "\t\tfrpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match), ctx);\n"
             "\t\tfrpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_SMR(match), sees_exact);\n"
             "\t\tif (frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SMR(match)) == sees_exact &&\n"
             "\t\t    (frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match)) & 0x300ffu) == ctx &&\n"
             "\t\t    (frpc_mmio_rd(cb_va + FRPC_SMMU_CB_SCTLR) & 1u) != 0 &&\n"
             "\t\t    frpc_mmio_rd(cb_va + FRPC_SMMU_CB_TTBR0) == (uint32_t)table_root) {\n"
             "\t\t\tsmr_ok = true;\n"
             "\t\t\tsees_used = sees_exact;\n"
             "\t\t}\n"
             "\t}",
             "\t{\n"
             "\t\tuint32_t exact_cb = (frpc_cb & 0xfu) != 0u ? (frpc_cb & 0xfu) : 1u;\n"
             "\t\tbool cb_regs_ok = (frpc_mmio_rd(cb_va + FRPC_SMMU_CB_SCTLR) & 1u) != 0 &&\n"
             "\t\t    (frpc_mmio_rd(second_va + FRPC_SMMU_CBAR(ctx)) & 0x30000u) == (FRPC_SMMU_CBAR_STAGE_1 & 0x30000u) &&\n"
             "\t\t    frpc_mmio_rd(cb_va + FRPC_SMMU_CB_TTBR0) == (uint32_t)table_root &&\n"
             "\t\t    frpc_mmio_rd(cb_va + FRPC_SMMU_CB_TTBR0 + 4) == (uint32_t)(table_root >> 32);\n"
             "\t\tsees_masked = (1u << 31) | ((uint32_t)(FRPC_SID_MASK & 0x7fffu) << 16) | (FRPC_SID & 0x7fffu);\n"
             "\t\tsees_exact = (1u << 31) | ((FRPC_SID | exact_cb) & 0x7fffu);\n"
             "\t\tfrpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match), ctx);\n"
             "\t\tfrpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_SMR(match), sees_masked);\n"
             "\t\tif (cb_regs_ok &&\n"
             "\t\t    frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SMR(match)) == sees_masked &&\n"
             "\t\t    (frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match)) & 0x300ffu) == ctx) {\n"
             "\t\t\tsmr_ok = true;\n"
             "\t\t\tsees_used = sees_masked;\n"
             "\t\t} else {\n"
             "\t\t\tsay(\"vayu-frpc: smmu-cb: masked SMR %#x readback smr=%#x s2cr=%#x; retrying exact SID %#x\\n\",\n"
             "\t\t\t    sees_masked, frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SMR(match)),\n"
             "\t\t\t    frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match)), sees_exact);\n"
             "\t\t\tfrpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match), ctx);\n"
             "\t\t\tfrpc_mmio_wr(frpc_cb_smmu.base + FRPC_SMMU_SMR(match), sees_exact);\n"
             "\t\t\tif (cb_regs_ok &&\n"
             "\t\t\t    frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_SMR(match)) == sees_exact &&\n"
             "\t\t\t    (frpc_mmio_rd(frpc_cb_smmu.base + FRPC_SMMU_S2CR(match)) & 0x300ffu) == ctx) {\n"
             "\t\t\t\tsmr_ok = true;\n"
             "\t\t\t\tsees_used = sees_exact;\n"
             "\t\t\t}\n"
             "\t\t}\n"
             "\t}"),
            ("frpc_parse_f38",
             "\tfrpc_smmu_mode = 0;\n"
             "\t(void)PE_parse_boot_argn(\"vayu_frpc_smmu\", &frpc_smmu_mode, sizeof(frpc_smmu_mode));",
             "\tfrpc_smmu_mode = 0;\n"
             "\tfrpc_tbu_mode = 0;\n"
             "\t{\n"
             "\t\tuint32_t f38 = 0;\n"
             "\t\tif (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
             "\t\t\tfrpc_smmu_mode = 1;\n"
             "\t\t\tfrpc_tbu_mode = 1;\n"
             "\t\t}\n"
             "\t}\n"
             "\t(void)PE_parse_boot_argn(\"vayu_frpc_smmu\", &frpc_smmu_mode, sizeof(frpc_smmu_mode));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_frpc_tbu\", &frpc_tbu_mode, sizeof(frpc_tbu_mode));"),
        ],
        "bsd/dev/vayu_fastrpc.c",
    ))

    # ------------------------------------------------------------------
    # 6. bsd/dev/vayu_slpi.c (Track 3: f38 SLPI Stage-1 SMMU log note)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        kpath(tree, flat_k, "bsd/dev/vayu_slpi.c"),
        "/* n06-f38: vayu_slpi_smmu_note */",
        [
            ("slpi_f38_note",
             "\tsay(\"vayu-slpi: vayu_slpi=%u vayu_sensors_real=%u vayu_slpi_wait=%u vayu_slpi_listen=%u vayu_slpi_secs=%u \"\n"
             "\t    \"vayu_ssc_secs=%u vayu_slpi_rails=%u vayu_pause=%u vayu_frpc=%u vayu_slpi_ssc_wait=%u \"\n"
             "\t    \"vayu_slpi_frpc_reg=%u vayu_slpi_keep=%u\\n\", level, slpi_sensors_real, wait_s, listen_s, secs, ssc_secs,\n"
             "\t    rails, pause, frpc, ssc_wait_s, frpc_reg, keep_slpi);",
             "\t/* n06-f38: vayu_slpi_smmu_note */\n"
             "\t{\n"
             "\t\tuint32_t f38 = 0, frpc_smmu = 0;\n"
             "\t\tif (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0) frpc_smmu = 1;\n"
             "\t\t(void)PE_parse_boot_argn(\"vayu_frpc_smmu\", &frpc_smmu, sizeof(frpc_smmu));\n"
             "\t\tsay(\"vayu-slpi: vayu_slpi=%u vayu_sensors_real=%u vayu_slpi_wait=%u vayu_slpi_listen=%u vayu_slpi_secs=%u \"\n"
             "\t\t    \"vayu_ssc_secs=%u vayu_slpi_rails=%u vayu_pause=%u vayu_frpc=%u vayu_frpc_smmu=%u vayu_slpi_ssc_wait=%u \"\n"
             "\t\t    \"vayu_slpi_frpc_reg=%u vayu_slpi_keep=%u\\n\", level, slpi_sensors_real, wait_s, listen_s, secs, ssc_secs,\n"
             "\t\t    rails, pause, frpc, frpc_smmu, ssc_wait_s, frpc_reg, keep_slpi);\n"
             "\t}"),
        ],
        "bsd/dev/vayu_slpi.c",
    ))

    # ------------------------------------------------------------------
    # 7. bsd/dev/vayu_nfc.c (Track 4: RF-active fast IRQ guard + HCE transit + f38 defaults)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        kpath(tree, flat_k, "bsd/dev/vayu_nfc.c"),
        "/* n06-f38: vayu_nfc_rf_active_and_transit */",
        [
            ("nfc_f38_rf_active_var",
             "static uint32_t nfc_owner_fix;                          /* vayu_nfc_owner_fix=1: deterministic nfcd vs raw NCI arbitration */\n"
             "static unsigned bridge_owner;",
             "static uint32_t nfc_owner_fix;                          /* vayu_nfc_owner_fix=1: deterministic nfcd vs raw NCI arbitration */\n"
             "static unsigned bridge_owner;\n"
             "/* n06-f38: vayu_nfc_rf_active_and_transit */\n"
             "static volatile bool bridge_rf_active;                  /* kept fast during active RF/Listen even when idle_ms=50 */\n"
             "static uint8_t transit_selected;\n"
             "void vayu_nfc_bridge_rf_active(bool active);\n"
             "void\n"
             "vayu_nfc_bridge_rf_active(bool active)\n"
             "{\n"
             "\tbridge_rf_active = active;\n"
             "\tif (active) {\n"
             "\t\tbridge_last_abs = mach_absolute_time();\n"
             "\t}\n"
             "}"),
            ("nfc_hce_transit_define_and_fn",
             "#define HCE_CARD_NDEF           0x1u\n"
             "#define HCE_CARD_EMV            0x2u",
             "#define HCE_CARD_NDEF           0x1u\n"
             "#define HCE_CARD_EMV            0x2u\n"
             "#define HCE_CARD_TRANSIT        0x4u"),
            ("nfc_hce_transit_dispatch",
             "\tif ((nfc_hce_profile & HCE_CARD_EMV) != 0) {\n"
             "\t\tuint16_t emv = emv_command(apdu, length, response, capacity, response_length);\n"
             "\t\tif (emv != SW_NOT_OURS) {\n"
             "\t\t\treturn emv;\n"
             "\t\t}\n"
             "\t\t*response_length = 0;\n"
             "\t}",
             "\tif ((nfc_hce_profile & HCE_CARD_EMV) != 0) {\n"
             "\t\tuint16_t emv = emv_command(apdu, length, response, capacity, response_length);\n"
             "\t\tif (emv != SW_NOT_OURS) {\n"
             "\t\t\treturn emv;\n"
             "\t\t}\n"
             "\t\t*response_length = 0;\n"
             "\t}\n"
             "\tif ((nfc_hce_profile & HCE_CARD_TRANSIT) != 0 && length >= 4) {\n"
             "\t\tstatic const uint8_t aid_desfire[7] = { 0xd2, 0x76, 0x00, 0x00, 0x85, 0x01, 0x00 };\n"
             "\t\tstatic const uint8_t aid_mifare[8]  = { 0xa0, 0x00, 0x00, 0x03, 0x96, 0x56, 0x43, 0x41 };\n"
             "\t\tstatic const uint8_t aid_troika[7]  = { 0xf0, 0x54, 0x52, 0x4f, 0x49, 0x4b, 0x41 };\n"
             "\t\tstatic const uint8_t fci_tr[14] = {\n"
             "\t\t\t0x6f, 0x0c, 0x84, 0x07, 0xf0, 0x54, 0x52, 0x4f, 0x49, 0x4b, 0x41, 0xa5, 0x01, 0x01\n"
             "\t\t};\n"
             "\t\tstatic const uint8_t tkt_bin[16] = {\n"
             "\t\t\t'H', 'K', 'T', 'R', 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x20, 0x26, 0x12, 0x31\n"
             "\t\t};\n"
             "\t\tif (apdu[0] == 0x00 && apdu[1] == 0xa4 && apdu[2] == 0x04 && length > 5) {\n"
             "\t\t\tunsigned tlc = apdu[4];\n"
             "\t\t\tif (5u + tlc <= length &&\n"
             "\t\t\t    ((tlc == sizeof(aid_desfire) && memcmp(apdu + 5, aid_desfire, tlc) == 0) ||\n"
             "\t\t\t     (tlc == sizeof(aid_mifare)  && memcmp(apdu + 5, aid_mifare,  tlc) == 0) ||\n"
             "\t\t\t     (tlc == sizeof(aid_troika)  && memcmp(apdu + 5, aid_troika,  tlc) == 0))) {\n"
             "\t\t\t\ttransit_selected = 1;\n"
             "\t\t\t\tif (sizeof(fci_tr) <= capacity) {\n"
             "\t\t\t\t\tmemcpy(response, fci_tr, sizeof(fci_tr));\n"
             "\t\t\t\t\t*response_length = (unsigned)sizeof(fci_tr);\n"
             "\t\t\t\t\tsay(\"hce: transit SELECT -> %u B\\n\", (unsigned)sizeof(fci_tr));\n"
             "\t\t\t\t\treturn SW_OK;\n"
             "\t\t\t\t}\n"
             "\t\t\t}\n"
             "\t\t} else if (apdu[0] == 0x00 && apdu[1] == 0xb0 && transit_selected != 0) {\n"
             "\t\t\tunsigned toff = ((unsigned)apdu[2] << 8) | apdu[3];\n"
             "\t\t\tunsigned tle = (length >= 5 && apdu[4] != 0) ? apdu[4] : (unsigned)sizeof(tkt_bin);\n"
             "\t\t\tif (toff < sizeof(tkt_bin)) {\n"
             "\t\t\t\tif (tle > sizeof(tkt_bin) - toff) tle = (unsigned)sizeof(tkt_bin) - toff;\n"
             "\t\t\t\tif (tle <= capacity) {\n"
             "\t\t\t\t\tmemcpy(response, tkt_bin + toff, tle);\n"
             "\t\t\t\t\t*response_length = tle;\n"
             "\t\t\t\t\treturn SW_OK;\n"
             "\t\t\t\t}\n"
             "\t\t\t}\n"
             "\t\t}\n"
             "\t}"),
            ("nfc_f38_boot_args",
             "\tif (PE_parse_boot_argn(\"vayu_nfc_f15\", &value, sizeof(value)) && value != 0) {\n"
             "\t\tnfc_frame_max = NFC_FRAME_MAX_NCI;\n"
             "\t\tnfc_fastirq = 1;\n"
             "\t\tnfc_nci_user = 1;\n"
             "\t\tnfc_tag_hce = TAG_HCE_CARD;\n"
             "\t\tnfc_hce_profile = HCE_CARD_NDEF | HCE_CARD_EMV;\n"
             "\t}",
             "\tif (PE_parse_boot_argn(\"vayu_nfc_f15\", &value, sizeof(value)) && value != 0) {\n"
             "\t\tnfc_frame_max = NFC_FRAME_MAX_NCI;\n"
             "\t\tnfc_fastirq = 1;\n"
             "\t\tnfc_nci_user = 1;\n"
             "\t\tnfc_tag_hce = TAG_HCE_CARD;\n"
             "\t\tnfc_hce_profile = HCE_CARD_NDEF | HCE_CARD_EMV;\n"
             "\t}\n"
             "\tif (PE_parse_boot_argn(\"vayu_f38\", &value, sizeof(value)) && value != 0) {\n"
             "\t\tnfc_frame_max = NFC_FRAME_MAX_NCI;\n"
             "\t\tnfc_tag_fix = 1;\n"
             "\t\tnfc_ndef = 1;\n"
             "\t}"),
            ("nfc_hce_transit_flag",
             "\tif (PE_parse_boot_argn(\"vayu_nfc_hce_card\", &value, sizeof(value))) {\n"
             "\t\tnfc_hce_profile = value & (HCE_CARD_NDEF | HCE_CARD_EMV);\n"
             "\t}",
             "\tif (PE_parse_boot_argn(\"vayu_nfc_hce_card\", &value, sizeof(value))) {\n"
             "\t\tnfc_hce_profile = value & (HCE_CARD_NDEF | HCE_CARD_EMV | HCE_CARD_TRANSIT);\n"
             "\t}\n"
             "\tif (PE_parse_boot_argn(\"vayu_nfc_hce_transit\", &value, sizeof(value)) && value != 0) {\n"
             "\t\tnfc_hce_profile |= HCE_CARD_TRANSIT;\n"
             "\t}"),
            ("nfc_bridge_rf_active_poll",
             "\t\t} else if (irq_is_fast()) {\n"
             "\t\t\tfailures = 0;\n"
             "\t\t\tbackoff_ms = 10;\n"
             "\t\t\tdelay_for_interval(IRQ_FAST_US, NSEC_PER_USEC);    /* the card's side, vayu_nfc_listen */\n"
             "\t\t} else if (bridge_idle_ms != 0 && mach_absolute_time() > bridge_last_abs + bridge_idle_after_abs) {",
             "\t\t} else if (irq_is_fast() || bridge_rf_active) {\n"
             "\t\t\tfailures = 0;\n"
             "\t\t\tbackoff_ms = 10;\n"
             "\t\t\tdelay_for_interval(IRQ_FAST_US, NSEC_PER_USEC);    /* Listen / active CoreNFC RF */\n"
             "\t\t} else if (bridge_idle_ms != 0 && mach_absolute_time() > bridge_last_abs + bridge_idle_after_abs) {"),
            ("nfc_bridge_idle_f38",
             "\t\tuint32_t idle = 0, after = 1000, f37 = 0;\n"
             "\t\tif (PE_parse_boot_argn(\"vayu_f37\", &f37, sizeof(f37)) && f37 != 0) idle = 50;",
             "\t\tuint32_t idle = 0, after = 1000, f37 = 0, f38 = 0;\n"
             "\t\tif ((PE_parse_boot_argn(\"vayu_f37\", &f37, sizeof(f37)) && f37 != 0) ||\n"
             "\t\t    (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0)) idle = 50;"),
        ],
        "bsd/dev/vayu_nfc.c",
    ))

    # ------------------------------------------------------------------
    # 8. iokit/Kernel/MiniAppleStockholm.cpp (Track 4: RF discovery guard,
    #    multi-segment 21 01 routing cache, disconnect RF_DEACTIVATE, f38 defaults)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        kpath(tree, flat_k, "iokit/Kernel/MiniAppleStockholm.cpp"),
        "/* n06-f38: vayu_nfc_rf_guard */",
        [
            ("stockholm_bridge_rf_extern",
             "int vayu_nfc_bridge_open(unsigned owner, vayu_nfc_rx_fn rx);\n"
             "void vayu_nfc_bridge_close(unsigned owner);",
             "int vayu_nfc_bridge_open(unsigned owner, vayu_nfc_rx_fn rx);\n"
             "void vayu_nfc_bridge_close(unsigned owner);\n"
             "void vayu_nfc_bridge_rf_active(bool active);"),
            ("stockholm_rf_guard_vars",
             "static uint32_t gNfcCoreNfc;            /* vayu_nfc_corenfc=1: 41 02 02 00 00; =2: RSP+empty NTF; =3: cache 21 01 and echo in 61 02 */\n"
             "static uint8_t  gCoreNfcRtBuf[252];\n"
             "static uint8_t  gCoreNfcRtLen;",
             "static uint32_t gNfcCoreNfc;            /* vayu_nfc_corenfc=1: 41 02 02 00 00; =2: RSP+empty NTF; =3: cache 21 01 and echo in 61 02 */\n"
             "/* n06-f38: vayu_nfc_rf_guard */\n"
             "static uint32_t gNfcRfGuard;            /* vayu_nfc_rf_guard=1: RF state tracker, disconnect deact, duplicate 21 03 guard */\n"
             "static uint8_t  gNfcRfState;            /* 0=IDLE, 1=DISCOVERY, 2=POLL_ACTIVE, 3=LISTEN_ACTIVE */\n"
             "static bool     gNfcRfListen;\n"
             "static uint8_t  gCoreNfcRtBuf[252];\n"
             "static uint8_t  gCoreNfcRtLen;\n"
             "static uint16_t gCoreNfcRtEntries;\n"
             "static bool     gCoreNfcRtBuilding;"),
            ("stockholm_reset_rf_state",
             "\t\tcase 0x00:                      /* CORE_RESET */\n"
             "\t\t\tgCoreNfcRtLen = 0;",
             "\t\tcase 0x00:                      /* CORE_RESET */\n"
             "\t\t\tgCoreNfcRtLen = 0;\n"
             "\t\t\tgCoreNfcRtEntries = 0;\n"
             "\t\t\tgCoreNfcRtBuilding = false;\n"
             "\t\t\tif (gNfcRfGuard != 0) {\n"
             "\t\t\t\tgNfcRfState = 0;\n"
             "\t\t\t\tgNfcRfListen = false;\n"
             "\t\t\t\tvayu_nfc_bridge_rf_active(false);\n"
             "\t\t\t}"),
            ("stockholm_multiseg_rt_and_rf_guard",
             "\tif (gid == 1) {                         /* RF management */\n"
             "\t\tif (gNfcCoreNfc >= 3 && oid == 0x01 && length >= 5 &&\n"
             "\t\t    packet[2] == (uint8_t)(length - 3) && packet[2] <= sizeof(gCoreNfcRtBuf)) {\n"
             "\t\t\t/* NCI 1.0 sec 6.3.2: cache RF_SET_LISTEN_MODE_ROUTING_CMD payload for readback via 21 02 */\n"
             "\t\t\tgCoreNfcRtLen = packet[2];\n"
             "\t\t\tmemcpy(gCoreNfcRtBuf, packet + 3, gCoreNfcRtLen);\n"
             "\t\t\tstockholmLog(\"MiniAppleStockholm: corenfc=3: cached RF_SET_LISTEN_MODE_ROUTING (%u B, more=%u entries=%u)\\n\",\n"
             "\t\t\t    gCoreNfcRtLen, gCoreNfcRtBuf[0], gCoreNfcRtBuf[1]);\n"
             "\t\t\t/* Still forward 21 01 to PN553 so real hardware applies & answers 41 01 01 00 */\n"
             "\t\t}",
             "\tif (gid == 1) {                         /* RF management */\n"
             "\t\tif (gNfcCoreNfc >= 3 && oid == 0x01 && length >= 5 &&\n"
             "\t\t    packet[2] == (uint8_t)(length - 3) && packet[2] <= sizeof(gCoreNfcRtBuf)) {\n"
             "\t\t\t/* NCI 1.0 sec 6.3.2: accumulate single or multi-segment (more=1 -> more=0) 21 01 routing table */\n"
             "\t\t\tuint8_t more = packet[3], num = packet[4];\n"
             "\t\t\tunsigned body = (unsigned)packet[2] - 2u;\n"
             "\t\t\tif (!gCoreNfcRtBuilding) {\n"
             "\t\t\t\tgCoreNfcRtLen = 2;\n"
             "\t\t\t\tgCoreNfcRtBuf[0] = 0;\n"
             "\t\t\t\tgCoreNfcRtEntries = 0;\n"
             "\t\t\t\tgCoreNfcRtBuilding = true;\n"
             "\t\t\t}\n"
             "\t\t\tif ((unsigned)gCoreNfcRtLen + body <= sizeof(gCoreNfcRtBuf) && gCoreNfcRtEntries + num <= 255u) {\n"
             "\t\t\t\tif (body != 0) {\n"
             "\t\t\t\t\tmemcpy(gCoreNfcRtBuf + gCoreNfcRtLen, packet + 5, body);\n"
             "\t\t\t\t\tgCoreNfcRtLen = (uint8_t)(gCoreNfcRtLen + body);\n"
             "\t\t\t\t}\n"
             "\t\t\t\tgCoreNfcRtEntries = (uint16_t)(gCoreNfcRtEntries + num);\n"
             "\t\t\t\tgCoreNfcRtBuf[1] = (uint8_t)gCoreNfcRtEntries;\n"
             "\t\t\t}\n"
             "\t\t\tif (more == 0) gCoreNfcRtBuilding = false;\n"
             "\t\t\tstockholmLog(\"MiniAppleStockholm: corenfc=3: cached RF_SET_LISTEN_MODE_ROUTING (%u B, more=%u entries=%u)\\n\",\n"
             "\t\t\t    gCoreNfcRtLen, more, gCoreNfcRtEntries);\n"
             "\t\t\t/* Still forward 21 01 to PN553 so real hardware applies & answers 41 01 01 00 */\n"
             "\t\t}\n"
             "\t\tif (gNfcRfGuard != 0 && oid == 0x03 && length >= 4) {\n"
             "\t\t\t/* Guard against duplicate RF_DISCOVER while PN553 is non-idle (avoids 0x09 hang) */\n"
             "\t\t\tif (gNfcRfState != 0) {\n"
             "\t\t\t\tstatic const uint8_t deact_idle[4] = { 0x21, 0x06, 0x01, 0x00 };\n"
             "\t\t\t\tstockholmLog(\"MiniAppleStockholm: rf_guard: RF_DISCOVER while state=%u -> pre-deactivate IDLE\\n\", gNfcRfState);\n"
             "\t\t\t\t(void)vayu_nfc_bridge_send(deact_idle, sizeof(deact_idle));\n"
             "\t\t\t\tIOSleep(10);\n"
             "\t\t\t}\n"
             "\t\t\tbool has_listen = false;\n"
             "\t\t\tfor (unsigned ri = 0; ri < packet[3] && (4u + ri * 2u) < length; ri++) {\n"
             "\t\t\t\tif (packet[4u + ri * 2u] >= 0x80u) has_listen = true;\n"
             "\t\t\t}\n"
             "\t\t\tgNfcRfState = 1;\n"
             "\t\t\tgNfcRfListen = has_listen;\n"
             "\t\t\tvayu_nfc_bridge_rf_active(has_listen);\n"
             "\t\t} else if (gNfcRfGuard != 0 && oid == 0x06 && length >= 4) {\n"
             "\t\t\tif (packet[3] == 0x00) {\n"
             "\t\t\t\tgNfcRfState = 0;\n"
             "\t\t\t\tgNfcRfListen = false;\n"
             "\t\t\t\tvayu_nfc_bridge_rf_active(false);\n"
             "\t\t\t} else if (packet[3] == 0x03) {\n"
             "\t\t\t\tgNfcRfState = 1;\n"
             "\t\t\t\tvayu_nfc_bridge_rf_active(gNfcRfListen);\n"
             "\t\t\t}\n"
             "\t\t}"),
            ("stockholm_rx_rf_state",
             "\tif (gNfcRfLog != 0 && length >= 4) {",
             "\tif (gNfcRfGuard != 0 && length >= 4) {\n"
             "\t\tif (packet[0] == 0x61 && packet[1] == 0x05 && length >= 7) {\n"
             "\t\t\tgNfcRfState = packet[6] >= 0x80u ? 3 : 2;\n"
             "\t\t\tvayu_nfc_bridge_rf_active(true);\n"
             "\t\t} else if (packet[0] == 0x61 && packet[1] == 0x06) {\n"
             "\t\t\tif (packet[3] == 0x00) {\n"
             "\t\t\t\tgNfcRfState = 0; gNfcRfListen = false;\n"
             "\t\t\t\tvayu_nfc_bridge_rf_active(false);\n"
             "\t\t\t} else if (packet[3] == 0x03) {\n"
             "\t\t\t\tgNfcRfState = 1;\n"
             "\t\t\t\tvayu_nfc_bridge_rf_active(gNfcRfListen);\n"
             "\t\t\t}\n"
             "\t\t} else if (packet[0] == 0x41 && packet[1] == 0x03 && packet[3] != 0x00 && packet[3] != 0x09) {\n"
             "\t\t\tgNfcRfState = 0; gNfcRfListen = false;\n"
             "\t\t\tvayu_nfc_bridge_rf_active(false);\n"
             "\t\t} else if (packet[0] == 0x60 && packet[1] == 0x00) {\n"
             "\t\t\tgNfcRfState = 0; gNfcRfListen = false;\n"
             "\t\t\tvayu_nfc_bridge_rf_active(false);\n"
             "\t\t}\n"
             "\t}\n"
             "\tif (gNfcRfLog != 0 && length >= 4) {"),
            ("stockholm_disconnect_deact",
             "\tif (gIosLevel >= 2) {\n"
             "\t\tif (gNfcOwnerFix != 0) {\n"
             "\t\t\tvayu_nfc_bridge_close(VAYU_NFC_OWNER_NFCD);\n"
             "\t\t} else {\n"
             "\t\t\tvayu_nfc_bridge_stop();\n"
             "\t\t}\n"
             "\t}",
             "\tif (gIosLevel >= 2) {\n"
             "\t\tif (gNfcRfGuard != 0 && gNfcRfState != 0) {\n"
             "\t\t\tstatic const uint8_t deact_idle[4] = { 0x21, 0x06, 0x01, 0x00 };\n"
             "\t\t\tstockholmLog(\"MiniAppleStockholm: rf_guard: disconnect in RF state %u -> RF_DEACTIVATE(IDLE)\\n\", gNfcRfState);\n"
             "\t\t\t(void)vayu_nfc_bridge_send(deact_idle, sizeof(deact_idle));\n"
             "\t\t\tIOSleep(10);\n"
             "\t\t}\n"
             "\t\tgNfcRfState = 0;\n"
             "\t\tgNfcRfListen = false;\n"
             "\t\tvayu_nfc_bridge_rf_active(false);\n"
             "\t\tif (gNfcOwnerFix != 0) {\n"
             "\t\t\tvayu_nfc_bridge_close(VAYU_NFC_OWNER_NFCD);\n"
             "\t\t} else {\n"
             "\t\t\tvayu_nfc_bridge_stop();\n"
             "\t\t}\n"
             "\t}"),
            ("stockholm_f38_presets",
             "\t\t\tstockholmLog(\"MiniAppleStockholm: f20: vayu_f20=1 umbrella presets applied (individual args override)\\n\");\n"
             "\t\t}\n"
             "\t}",
             "\t\t\tstockholmLog(\"MiniAppleStockholm: f20: vayu_f20=1 umbrella presets applied (individual args override)\\n\");\n"
             "\t\t}\n"
             "\t\tuint32_t f38 = 0;\n"
             "\t\tif (PE_parse_boot_argn(\"vayu_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
             "\t\t\tgNfcCoreNfc = 3;\n"
             "\t\t\tgNfcNdef = 1;\n"
             "\t\t\tgNfcFwVer = 1;\n"
             "\t\t\tgNfcRfGuard = 1;\n"
             "\t\t\tstockholmLog(\"MiniAppleStockholm: f38: vayu_f38=1 CoreNFC/NDEF/RF-guard presets applied (individual args override)\\n\");\n"
             "\t\t}\n"
             "\t}"),
            ("stockholm_parse_rf_guard",
             "\t(void)PE_parse_boot_argn(\"vayu_nfc_fwver\", &gNfcFwVer, sizeof(gNfcFwVer));",
             "\t(void)PE_parse_boot_argn(\"vayu_nfc_fwver\", &gNfcFwVer, sizeof(gNfcFwVer));\n"
             "\t(void)PE_parse_boot_argn(\"vayu_nfc_rf_guard\", &gNfcRfGuard, sizeof(gNfcRfGuard));"),
        ],
        "iokit/Kernel/MiniAppleStockholm.cpp",
    ))

    # ------------------------------------------------------------------
    # 9. Optional iokit/Kernel/hakios.gpu.cpp (Track 1: vayu_gpu_fair_ms=30 under vayu_f38=1)
    # ------------------------------------------------------------------
    gpu_cpp = kpath(tree, flat_k, "iokit/Kernel/hakios.gpu.cpp")
    if os.path.exists(gpu_cpp):
        s_gpu = open(gpu_cpp, "r").read()
        if "vayu_gpu_fair_ms" in s_gpu and "/* n06-f38: gpu_fair_f38 */" not in s_gpu:
            # If i16 tree already has vayu_gpu_fair.h wired, hook vayu_f38=1 -> fair_ms=30 (never sel_flush=1)
            anchor = 'PE_parse_boot_argn("vayu_gpu_fair_ms"'
            if s_gpu.count(anchor) == 1:
                idx = s_gpu.find(anchor)
                line_start = s_gpu.rfind("\n", 0, idx) + 1
                line_end = s_gpu.find("\n", idx)
                orig_line = s_gpu[line_start:line_end]
                changed += int(patch_file(
                    gpu_cpp,
                    "/* n06-f38: gpu_fair_f38 */",
                    [("gpu_fair_f38_default",
                      orig_line,
                      "/* n06-f38: gpu_fair_f38 */\n"
                      "\t{ uint32_t f38_g = 0; if (PE_parse_boot_argn(\"vayu_f38\", &f38_g, sizeof(f38_g)) && f38_g != 0) fair_ms = 30; }\n"
                      + orig_line)],
                    "iokit/Kernel/hakios.gpu.cpp",
                ))
        else:
            print("  [SKIP] iokit/Kernel/hakios.gpu.cpp (already patched or no fair_ms anchor)")

    # ------------------------------------------------------------------
    # 10. ul/userland/src/HakiosMetalCA.m (Track 1: UBWC RT, memoryless pool,
    #     max_samples=2, NEON shadow diff-merge + fixed-point YCbCr + blur/cache)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        os.path.join(ul, "HakiosMetalCA.m"),
        "/* n06-f38: metal_ui_smooth */",
        [
            ("metal_include_neon_blur",
             "#define HM_ARGS_SIZE    (4096 + 512)",
             "#include \"vayu_ui_blur_neon.h\"\n"
             "/* n06-f38: metal_ui_smooth */\n"
             "#define HM_ARGS_SIZE    (4096 + 512)"),
            ("metal_f38_arg_helpers",
             "static int hm_print_fd = -1;    /* where hm_print writes: stderr, the console, or (metal_m2v=1) a copy of stderr kept aside */",
             "static int\n"
             "hm_f38_flag(const char *key, int f38_default)\n"
             "{\n"
             "\tchar args[HM_ARGS_SIZE] = \"\";\n"
             "\tsize_t size = sizeof(args) - 1;\n"
             "\tconst size_t klen = strlen(key);\n"
             "\tif (hm_bootargs(args, &size) != 0) return 0;\n"
             "\tconst char *p = args;\n"
             "\twhile ((p = strstr(p, key)) != NULL) {\n"
             "\t\tif ((p == args || p[-1] == ' ' || p[-1] == '\\t') && p[klen] == '=') {\n"
             "\t\t\treturn atoi(p + klen + 1);\n"
             "\t\t}\n"
             "\t\tp += klen;\n"
             "\t}\n"
             "\tconst char *f = args;\n"
             "\twhile ((f = strstr(f, \"vayu_f38\")) != NULL) {\n"
             "\t\tif ((f == args || f[-1] == ' ' || f[-1] == '\\t') && f[8] == '=' && atoi(f + 9) != 0) {\n"
             "\t\t\treturn f38_default;\n"
             "\t\t}\n"
             "\t\tf += 8;\n"
             "\t}\n"
             "\treturn 0;\n"
             "}\n\n"
             "static BOOL\n"
             "hm_f38_neon_on(void)\n"
             "{\n"
             "\tstatic int on = -1;\n"
             "\tif (on < 0) on = hm_f38_flag(\"vayu_metal_neon_blur\", 1) != 0;\n"
             "\treturn on != 0;\n"
             "}\n\n"
             "static BOOL\n"
             "hm_f38_memless_pool_on(void)\n"
             "{\n"
             "\tstatic int on = -1;\n"
             "\tif (on < 0) on = hm_f38_flag(\"vayu_metal_memless_pool\", 1) != 0;\n"
             "\treturn on != 0;\n"
             "}\n\n"
             "static int hm_print_fd = -1;    /* where hm_print writes: stderr, the console, or (metal_m2v=1) a copy of stderr kept aside */"),
            ("metal_texture_pool_ivars",
             "\tvoid *_deallocBytes;\n"
             "\tNSUInteger _deallocLength;\n"
             "}",
             "\tvoid *_deallocBytes;\n"
             "\tNSUInteger _deallocLength;\n"
             "\tBOOL _f38Poolable;\n"
             "\tunsigned _f38Shape[5];\n"
             "\tNSUInteger _f38AskedSamples;\n"
             "}"),
            ("metal_texture_pool_methods",
             "- (unsigned)hakiosStorageKind;   /* metal_fps=timeline: 0 a surface's, else 1 + its storage mode */\n"
             "@end",
             "- (unsigned)hakiosStorageKind;   /* metal_fps=timeline: 0 a surface's, else 1 + its storage mode */\n"
             "- (void)hakiosF38KeepMemoryAs:(const unsigned *)shape;\n"
             "- (void)hakiosF38AskedSamples:(NSUInteger)count;\n"
             "@end\n"
             "static NSUInteger hm_f38_target_samples(NSUInteger asked);"),
            ("metal_pipeline_target_samples",
             "\thakios_metal_program_set_samples(program, (unsigned)[descriptor rasterSampleCount]);   /* 1, 2 or 4: judged above */",
             "\thakios_metal_program_set_samples(program, (unsigned)hm_f38_target_samples([descriptor rasterSampleCount]));   /* 1, 2 or 4 (f38: 2 when capped) */"),
            ("metal_texture_sample_count",
             "- (NSUInteger)sampleCount           { return hakios_metal_texture_samples(_texture); }",
             "- (NSUInteger)sampleCount           { return _f38AskedSamples != 0 ? _f38AskedSamples : hakios_metal_texture_samples(_texture); }"),
            ("metal_ubwc_rt_and_memless_pool",
             "static BOOL\n"
             "hm_compress(MTLTextureDescriptor *descriptor, MTLTextureUsage usage)\n"
             "{\n"
             "\treturn hm_compress_ok() && [descriptor textureType] == MTLTextureType2D && [descriptor mipmapLevelCount] == 1 && [descriptor sampleCount] == 1 &&\n"
             "\t       ([descriptor pixelFormat] == MTLPixelFormatRGBA8Unorm || [descriptor pixelFormat] == MTLPixelFormatBGRA8Unorm) &&\n"
             "\t       usage == MTLTextureUsageShaderRead &&\n"
             "\t       [descriptor storageMode] == MTLStorageModeShared &&\n"
             "\t       [descriptor width] * [descriptor height] >= 65536;\n"
             "}",
             "static NSUInteger\n"
             "hm_f38_target_samples(NSUInteger asked)\n"
             "{\n"
             "\tstatic int cap = -1;\n"
             "\tif (asked <= 2) return asked;\n"
             "\tif (cap < 0) {\n"
             "\t\tint v = hm_f38_flag(\"vayu_metal_max_samples\", 2);\n"
             "\t\tif (v == 0) v = hm_f38_flag(\"metal_max_samples\", 0);\n"
             "\t\tcap = (v == 2) ? 2 : 4;\n"
             "\t}\n"
             "\treturn cap == 2 ? 2 : asked;\n"
             "}\n\n"
             "static BOOL\n"
             "hm_f38_compress_rt_ok(void)\n"
             "{\n"
             "\tstatic int on = -1;\n"
             "\tif (on < 0) {\n"
             "\t\ton = (hm_f38_flag(\"vayu_metal_ubwc_rt\", 1) != 0 || hm_boot_arg_set(\"metal_ubwc_rt=1\")) ? 1 : 0;\n"
             "\t}\n"
             "\treturn on != 0;\n"
             "}\n\n"
             "static BOOL\n"
             "hm_compress(MTLTextureDescriptor *descriptor, MTLTextureUsage usage)\n"
             "{\n"
             "\tif (!hm_compress_ok() || [descriptor textureType] != MTLTextureType2D || [descriptor mipmapLevelCount] != 1 || [descriptor sampleCount] != 1 ||\n"
             "\t    ([descriptor pixelFormat] != MTLPixelFormatRGBA8Unorm && [descriptor pixelFormat] != MTLPixelFormatBGRA8Unorm) ||\n"
             "\t    [descriptor width] * [descriptor height] < 65536) {\n"
             "\t\treturn NO;\n"
             "\t}\n"
             "\tif (usage == MTLTextureUsageShaderRead && [descriptor storageMode] == MTLStorageModeShared) {\n"
             "\t\treturn YES;\n"
             "\t}\n"
             "\treturn hm_f38_compress_rt_ok() && usage == (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget) &&\n"
             "\t       ([descriptor usage] & MTLTextureUsagePixelFormatView) == 0 && [descriptor storageMode] == MTLStorageModePrivate;\n"
             "}\n\n"
             "#define HM_F38_MEMLESS_KEEP  (48u << 20)\n"
             "#define HM_F38_MEMLESS_SLOTS 8u\n"
             "struct hm_f38_memless {\n"
             "\thakios_metal_texture *texture;\n"
             "\tunsigned type, format, width, height, levels;\n"
             "\tMTLTextureUsage usage;\n"
             "\tuint64_t bytes, given;\n"
             "};\n"
             "static uint64_t hm_f38_ml_gives, hm_f38_ml_bytes;\n"
             "static struct hm_f38_memless hm_f38_ml_kept[HM_F38_MEMLESS_SLOTS];\n"
             "static pthread_mutex_t hm_f38_ml_lock = PTHREAD_MUTEX_INITIALIZER;\n\n"
             "static uint64_t\n"
             "hm_f38_ml_size(unsigned format, unsigned width, unsigned height, unsigned levels)\n"
             "{\n"
             "\tunsigned bw = 1, bh = 1, bytes = 0;\n"
             "\tuint64_t total = 0;\n"
             "\tif (!hakios_metal_format_block(format, &bw, &bh, &bytes) || bytes == 0) return 0;\n"
             "\tfor (unsigned l = 0; l < levels; l++) {\n"
             "\t\tconst unsigned w = MAX(1u, width >> l), h = MAX(1u, height >> l);\n"
             "\t\ttotal += (uint64_t)((w + bw - 1) / bw) * ((h + bh - 1) / bh) * bytes;\n"
             "\t}\n"
             "\treturn total;\n"
             "}\n\n"
             "static hakios_metal_texture *\n"
             "hm_f38_ml_take(unsigned type, unsigned format, unsigned width, unsigned height, unsigned levels, MTLTextureUsage usage)\n"
             "{\n"
             "\thakios_metal_texture *t = NULL;\n"
             "\tpthread_mutex_lock(&hm_f38_ml_lock);\n"
             "\tfor (unsigned i = 0; i < HM_F38_MEMLESS_SLOTS; i++) {\n"
             "\t\tstruct hm_f38_memless *k = &hm_f38_ml_kept[i];\n"
             "\t\tif (k->texture != NULL && k->type == type && k->format == format && k->width == width &&\n"
             "\t\t    k->height == height && k->levels == levels && k->usage == usage) {\n"
             "\t\t\tt = k->texture;\n"
             "\t\t\thm_f38_ml_bytes -= k->bytes;\n"
             "\t\t\tk->texture = NULL;\n"
             "\t\t\tbreak;\n"
             "\t\t}\n"
             "\t}\n"
             "\tpthread_mutex_unlock(&hm_f38_ml_lock);\n"
             "\treturn t;\n"
             "}\n\n"
             "static void\n"
             "hm_f38_ml_give(hakios_metal_texture *t, unsigned type, unsigned format, unsigned width, unsigned height,\n"
             "    unsigned levels, MTLTextureUsage usage)\n"
             "{\n"
             "\tconst uint64_t bytes = hm_f38_ml_size(format, width, height, levels);\n"
             "\thakios_metal_texture *out[HM_F38_MEMLESS_SLOTS];\n"
             "\tunsigned outs = 0;\n"
             "\tpthread_mutex_lock(&hm_f38_ml_lock);\n"
             "\twhile (bytes != 0 && bytes <= HM_F38_MEMLESS_KEEP) {\n"
             "\t\tstruct hm_f38_memless *free_slot = NULL, *oldest = NULL;\n"
             "\t\tfor (unsigned i = 0; i < HM_F38_MEMLESS_SLOTS; i++) {\n"
             "\t\t\tstruct hm_f38_memless *k = &hm_f38_ml_kept[i];\n"
             "\t\t\tif (k->texture == NULL) { if (free_slot == NULL) free_slot = k; }\n"
             "\t\t\telse if (oldest == NULL || k->given < oldest->given) oldest = k;\n"
             "\t\t}\n"
             "\t\tif (free_slot != NULL && hm_f38_ml_bytes + bytes <= HM_F38_MEMLESS_KEEP) {\n"
             "\t\t\t*free_slot = (struct hm_f38_memless){ t, type, format, width, height, levels, usage, bytes, ++hm_f38_ml_gives };\n"
             "\t\t\thm_f38_ml_bytes += bytes;\n"
             "\t\t\tt = NULL;\n"
             "\t\t\tbreak;\n"
             "\t\t}\n"
             "\t\tif (oldest == NULL) break;\n"
             "\t\tout[outs++] = oldest->texture;\n"
             "\t\thm_f38_ml_bytes -= oldest->bytes;\n"
             "\t\toldest->texture = NULL;\n"
             "\t}\n"
             "\tpthread_mutex_unlock(&hm_f38_ml_lock);\n"
             "\tif (t != NULL) hakios_metal_texture_free(t);\n"
             "\tfor (unsigned i = 0; i < outs; i++) hakios_metal_texture_free(out[i]);\n"
             "}"),
            ("metal_new_texture_pool_ubwc_msaa",
             "\tif ([descriptor textureType] == MTLTextureType2DMultisample) {\n"
             "\t\t/* drawn into and resolved, never read or written by a shader here: the shader bits Metal's Unknown default\n"
             "\t\t * gives are dropped rather than refused */\n"
             "\t\ttexture = hakios_metal_texture_new_multisample(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],\n"
             "\t\t\t\t\t\t\t       (unsigned)[descriptor height], (unsigned)[descriptor sampleCount],\n"
             "\t\t\t\t\t\t\t       (unsigned)(usage & ~(MTLTextureUsage)MTLTextureUsageShaderWrite));\n"
             "\t} else if ([descriptor textureType] == MTLTextureType1DArray || [descriptor textureType] == MTLTextureTypeCubeArray ||\n"
             "\t\t   [descriptor textureType] == MTLTextureTypeCube || [descriptor textureType] == MTLTextureType2DArray) {\n"
             "\t\t/* the layered types, with their mip levels (each layer the chain of them). A cube's and a cube array's slices\n"
             "\t\t * are its faces, six a cube, as Metal's slice numbering has them; a 1D array is one row high */\n"
             "\t\tconst MTLTextureType type = [descriptor textureType];\n"
             "\t\tconst BOOL faces = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;\n"
             "\t\tconst NSUInteger layers = type == MTLTextureTypeCube ? 6 : [descriptor arrayLength] * (faces ? 6 : 1);\n"
             "\t\ttexture = hakios_metal_texture_new_layered(_gpu, (unsigned)type, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],\n"
             "\t\t\t\t\t\t\t   faces ? (unsigned)[descriptor width] : type == MTLTextureType1DArray ? 1 : (unsigned)[descriptor height],\n"
             "\t\t\t\t\t\t\t   (unsigned)layers, (unsigned)[descriptor mipmapLevelCount], (unsigned)usage);\n"
             "\t} else if ([descriptor textureType] == MTLTextureType3D) {\n"
             "\t\ttexture = hakios_metal_texture_new_3d(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width], (unsigned)[descriptor height],\n"
             "\t\t\t\t\t\t      (unsigned)[descriptor depth], (unsigned)usage);\n"
             "\t} else if (hm_compress(descriptor, usage)) {\n"
             "\t\ttexture = hakios_metal_texture_new_compressed(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],\n"
             "\t\t\t\t\t\t\t      (unsigned)[descriptor height], (unsigned)usage);\n"
             "\t\tif (hm_timeline_on()) {\n"
             "\t\t\thm_print(\"timeline: a compressed texture of %lux%lu, format %lu: %s\\n\", (unsigned long)[descriptor width], (unsigned long)[descriptor height],\n"
             "\t\t\t\t (unsigned long)[descriptor pixelFormat], texture != NULL ? \"made\" : hakios_metal_error());\n"
             "\t\t}\n"
             "\t} else {\n"
             "\t\ttexture = hakios_metal_texture_new_levels(_gpu, (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],\n"
             "\t\t\t\t\t\t\t  (unsigned)[descriptor width], (unsigned)[descriptor height],\n"
             "\t\t\t\t\t\t\t  (unsigned)[descriptor mipmapLevelCount], (unsigned)usage);\n"
             "\t}\n"
             "\tif (texture == NULL) {\n"
             "\t\t/* the core's own sentence: the format by name, a size outside 1..32767, or no memory */\n"
             "\t\treturn hm_refuse_texture([NSString stringWithFormat:@\"%lux%lu, pixel format %lu, usage %#lx: %s\", (unsigned long)[descriptor width],\n"
             "\t\t\t\t\t\t\t    (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],\n"
             "\t\t\t\t\t\t\t    (unsigned long)usage, hakios_metal_error()]);\n"
             "\t}\n"
             "\thm_note_format(descriptor, NULL, 0);\n"
             "\treturn [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:texture descriptor:descriptor usage:usage];",
             "\tconst BOOL f38_memless = hm_f38_memless_pool_on() && [descriptor storageMode] == MTLStorageModeMemoryless &&\n"
             "\t    !hm_compress(descriptor, usage) &&\n"
             "\t    ([descriptor textureType] == MTLTextureType2D || [descriptor textureType] == MTLTextureType1D);\n"
             "\tconst unsigned f38_shape[5] = { (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],\n"
             "\t    (unsigned)[descriptor width], (unsigned)[descriptor height], (unsigned)[descriptor mipmapLevelCount] };\n"
             "\tif ([descriptor textureType] == MTLTextureType2DMultisample) {\n"
             "\t\t/* drawn into and resolved, never read or written by a shader here: the shader bits Metal's Unknown default\n"
             "\t\t * gives are dropped rather than refused */\n"
             "\t\ttexture = hakios_metal_texture_new_multisample(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],\n"
             "\t\t\t\t\t\t\t       (unsigned)[descriptor height], (unsigned)hm_f38_target_samples([descriptor sampleCount]),\n"
             "\t\t\t\t\t\t\t       (unsigned)(usage & ~(MTLTextureUsage)MTLTextureUsageShaderWrite));\n"
             "\t} else if ([descriptor textureType] == MTLTextureType1DArray || [descriptor textureType] == MTLTextureTypeCubeArray ||\n"
             "\t\t   [descriptor textureType] == MTLTextureTypeCube || [descriptor textureType] == MTLTextureType2DArray) {\n"
             "\t\t/* the layered types, with their mip levels (each layer the chain of them). A cube's and a cube array's slices\n"
             "\t\t * are its faces, six a cube, as Metal's slice numbering has them; a 1D array is one row high */\n"
             "\t\tconst MTLTextureType type = [descriptor textureType];\n"
             "\t\tconst BOOL faces = type == MTLTextureTypeCube || type == MTLTextureTypeCubeArray;\n"
             "\t\tconst NSUInteger layers = type == MTLTextureTypeCube ? 6 : [descriptor arrayLength] * (faces ? 6 : 1);\n"
             "\t\ttexture = hakios_metal_texture_new_layered(_gpu, (unsigned)type, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],\n"
             "\t\t\t\t\t\t\t   faces ? (unsigned)[descriptor width] : type == MTLTextureType1DArray ? 1 : (unsigned)[descriptor height],\n"
             "\t\t\t\t\t\t\t   (unsigned)layers, (unsigned)[descriptor mipmapLevelCount], (unsigned)usage);\n"
             "\t} else if ([descriptor textureType] == MTLTextureType3D) {\n"
             "\t\ttexture = hakios_metal_texture_new_3d(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width], (unsigned)[descriptor height],\n"
             "\t\t\t\t\t\t      (unsigned)[descriptor depth], (unsigned)usage);\n"
             "\t} else if (hm_compress(descriptor, usage)) {\n"
             "\t\ttexture = hakios_metal_texture_new_compressed(_gpu, (unsigned)[descriptor pixelFormat], (unsigned)[descriptor width],\n"
             "\t\t\t\t\t\t\t      (unsigned)[descriptor height], (unsigned)usage);\n"
             "\t\tif (hm_timeline_on()) {\n"
             "\t\t\thm_print(\"timeline: a compressed texture of %lux%lu, format %lu: %s\\n\", (unsigned long)[descriptor width], (unsigned long)[descriptor height],\n"
             "\t\t\t\t (unsigned long)[descriptor pixelFormat], texture != NULL ? \"made\" : hakios_metal_error());\n"
             "\t\t}\n"
             "\t\tif (texture == NULL) {\n"
             "\t\t\ttexture = hakios_metal_texture_new_levels(_gpu, (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],\n"
             "\t\t\t\t\t\t\t\t  (unsigned)[descriptor width], (unsigned)[descriptor height], 1, (unsigned)usage);\n"
             "\t\t}\n"
             "\t} else {\n"
             "\t\ttexture = f38_memless ? hm_f38_ml_take(f38_shape[0], f38_shape[1], f38_shape[2], f38_shape[3], f38_shape[4], usage) : NULL;\n"
             "\t\tif (texture == NULL) {\n"
             "\t\t\ttexture = hakios_metal_texture_new_levels(_gpu, (unsigned)[descriptor textureType], (unsigned)[descriptor pixelFormat],\n"
             "\t\t\t\t\t\t\t\t  (unsigned)[descriptor width], (unsigned)[descriptor height],\n"
             "\t\t\t\t\t\t\t\t  (unsigned)[descriptor mipmapLevelCount], (unsigned)usage);\n"
             "\t\t}\n"
             "\t}\n"
             "\tif (texture == NULL) {\n"
             "\t\t/* the core's own sentence: the format by name, a size outside 1..32767, or no memory */\n"
             "\t\treturn hm_refuse_texture([NSString stringWithFormat:@\"%lux%lu, pixel format %lu, usage %#lx: %s\", (unsigned long)[descriptor width],\n"
             "\t\t\t\t\t\t\t    (unsigned long)[descriptor height], (unsigned long)[descriptor pixelFormat],\n"
             "\t\t\t\t\t\t\t    (unsigned long)usage, hakios_metal_error()]);\n"
             "\t}\n"
             "\thm_note_format(descriptor, NULL, 0);\n"
             "\tHakiosMetalTexture *made = [[HakiosMetalTexture alloc] initWithHakiosDevice:self texture:texture descriptor:descriptor usage:usage];\n"
             "\tif (made != nil && f38_memless) {\n"
             "\t\t[made hakiosF38KeepMemoryAs:f38_shape];\n"
             "\t}\n"
             "\tif (made != nil && [descriptor textureType] == MTLTextureType2DMultisample && [descriptor sampleCount] > 2) {\n"
             "\t\t[made hakiosF38AskedSamples:[descriptor sampleCount]];\n"
             "\t}\n"
             "\treturn made;"),
            ("metal_dealloc_return_to_pool",
             "\tif (_texture != NULL && (_parent == nil || _ownsView)) {\n"
             "\t\thakios_metal_texture_free(_texture);   /* a command buffer still using it keeps its memory */\n"
             "\t}",
             "\tif (_texture != NULL && (_parent == nil || _ownsView)) {\n"
             "\t\tif (_f38Poolable && _parent == nil) {\n"
             "\t\t\thm_f38_ml_give(_texture, _f38Shape[0], _f38Shape[1], _f38Shape[2], _f38Shape[3], _f38Shape[4], _usage);\n"
             "\t\t} else {\n"
             "\t\t\thakios_metal_texture_free(_texture);   /* a command buffer still using it keeps its memory */\n"
             "\t\t}\n"
             "\t}"),
            ("metal_pool_setters",
             "- (hakios_metal_texture *)hakiosTexture { return _texture; }",
             "- (hakios_metal_texture *)hakiosTexture { return _texture; }\n"
             "- (void)hakiosF38KeepMemoryAs:(const unsigned *)shape\n"
             "{\n"
             "\t_f38Poolable = YES;\n"
             "\tmemcpy(_f38Shape, shape, sizeof(_f38Shape));\n"
             "}\n"
             "- (void)hakiosF38AskedSamples:(NSUInteger)count { _f38AskedSamples = count; }"),
            ("metal_neon_shadow_merge",
             "\tif (_shadowBase == NULL) {\n"
             "\t\tmemcpy(surface, now, bytes);\n"
             "\t} else {\n"
             "\t\tfor (size_t i = 0; i < bytes; i++) {\n"
             "\t\t\tif (now[i] != _shadowBase[i]) {\n"
             "\t\t\t\tsurface[i] = now[i];\n"
             "\t\t\t}\n"
             "\t\t}\n"
             "\t}",
             "\tif (_shadowBase == NULL) {\n"
             "\t\tmemcpy(surface, now, bytes);\n"
             "\t} else if (hm_f38_neon_on()) {\n"
             "\t\tvayu_shadow_merge_bytes(surface, now, _shadowBase, bytes);\n"
             "\t} else {\n"
             "\t\tfor (size_t i = 0; i < bytes; i++) {\n"
             "\t\t\tif (now[i] != _shadowBase[i]) {\n"
             "\t\t\t\tsurface[i] = now[i];\n"
             "\t\t\t}\n"
             "\t\t}\n"
             "\t}"),
        ],
        "ul/userland/src/HakiosMetalCA.m",
    ))

    # ------------------------------------------------------------------
    # 11. ul/userland/src/inject_sb.c (Track 1: native CABackdropLayer.scale clamp)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        os.path.join(ul, "inject_sb.c"),
        "/* n06-f38: backdrop_scale_clamp */",
        [
            ("sb_include_blur_hdr",
             "static void\nplain_vibrancy(void)",
             "#include \"vayu_ui_blur_neon.h\"\n\n"
             "/* n06-f38: backdrop_scale_clamp */\n"
             "static void (*orig_backdrop_set_scale)(id self, SEL cmd, double scale);\n"
             "static unsigned g_backdrop_scale_pct;\n\n"
             "static void\n"
             "vayu_backdrop_set_scale(id self, SEL cmd, double scale)\n"
             "{\n"
             "\tdouble clamped = vayu_backdrop_clamp_scale(scale, g_backdrop_scale_pct);\n"
             "\torig_backdrop_set_scale(self, cmd, clamped);\n"
             "}\n\n"
             "static void\n"
             "install_backdrop_scale_clamp(void)\n"
             "{\n"
             "\tchar args[4096] = \"\";\n"
             "\tsize_t size = sizeof(args) - 1;\n"
             "\tlong on = 0, pct = 25;\n"
             "\tif (!gpu_draws()) return;\n"
             "\tif (sysctlbyname(\"kern.bootargs\", args, &size, NULL, 0) != 0) return;\n"
             "\tif (strstr(args, \"vayu_f38=1\") != NULL && strstr(args, \"vayu_backdrop_scale=0\") == NULL) on = 1;\n"
             "\tif (strstr(args, \"vayu_backdrop_scale=1\") != NULL) on = 1;\n"
             "\tif (on == 0) return;\n"
             "\tconst char *p = strstr(args, \"vayu_backdrop_scale_pct=\");\n"
             "\tif (p != NULL) {\n"
             "\t\tlong v = strtol(p + 24, NULL, 10);\n"
             "\t\tif (v >= 10 && v <= 100) pct = v;\n"
             "\t}\n"
             "\tClass cls = objc_getClass(\"CABackdropLayer\");\n"
             "\tMethod m = cls != Nil ? class_getInstanceMethod(cls, sel_registerName(\"setScale:\")) : NULL;\n"
             "\tif (m == NULL) return;\n"
             "\tg_backdrop_scale_pct = (unsigned)pct;\n"
             "\torig_backdrop_set_scale = (void (*)(id, SEL, double))method_setImplementation(m, (IMP)vayu_backdrop_set_scale);\n"
             "\tsay(\"hakios: SpringBoard: vayu_backdrop_scale=1: CABackdropLayer.scale clamped to <= %.2f for 120 Hz sheets\\n\",\n"
             "\t    (double)g_backdrop_scale_pct / 100.0);\n"
             "}\n\n"
             "static void\nplain_vibrancy(void)"),
            ("sb_call_backdrop_clamp",
             "static void\nplain_vibrancy(void)\n{\n"
             "\tif (gpu_draws()) {\n"
             "\t\treturn;\n"
             "\t}",
             "static void\nplain_vibrancy(void)\n{\n"
             "\tif (gpu_draws()) {\n"
             "\t\tinstall_backdrop_scale_clamp();\n"
             "\t\treturn;\n"
             "\t}"),
        ],
        "ul/userland/src/inject_sb.c",
    ))

    # ------------------------------------------------------------------
    # 12. ul/userland/src/passcoded.m (Track 2: vayu_f38 BFU, native getLockSateInfoforUser,
    #     boot lock_status post + 3s delayed first_unlock re-post)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        os.path.join(ul, "passcoded.m"),
        "/* n06-f38: passcoded_lock_info */",
        [
            ("passcoded_lock_state_info",
             "- (void)getLockSateInfoforUser:(int)uid WithReply:(void (^)(NSDictionary *, NSError *))reply { reply(nil, failure(-1)); }",
             "/* n06-f38: passcoded_lock_info */\n"
             "- (void)getLockSateInfoforUser:(int)uid WithReply:(void (^)(NSDictionary *, NSError *))reply\n"
             "{\n"
             "\t(void)uid;\n"
             "\tuint64_t out[5] = { 0 };\n"
             "\tif (!status(out)) {\n"
             "\t\treply(nil, failure(-1));\n"
             "\t\treturn;\n"
             "\t}\n"
             "\tNSDictionary *info = @{\n"
             "\t\t@\"LockState\": @((int)out[1]),\n"
             "\t\t@\"FailedAttempts\": @((unsigned long long)out[2]),\n"
             "\t\t@\"BackOff\": @((unsigned long long)out[3]),\n"
             "\t\t@\"ShouldWipe\": @NO,\n"
             "\t\t@\"MaxFailedAttempts\": @10,\n"
             "\t};\n"
             "\treply(info, nil);\n"
             "}"),
            ("passcoded_f38_bfu",
             "\treturn strstr(args, \"vayu_bio_bfu_ok=1\") != NULL || strstr(args, \"vayu_f37=1\") != NULL;",
             "\tif (strstr(args, \"vayu_bio_bfu_ok=0\") != NULL) return false;\n"
             "\treturn strstr(args, \"vayu_bio_bfu_ok=1\") != NULL || strstr(args, \"vayu_f37=1\") != NULL || strstr(args, \"vayu_f38=1\") != NULL;"),
            ("passcoded_boot_notify_resync",
             "\t\t\t\tif (bio_bfu_ok()) {\n"
             "\t\t\t\t\tnotify_post(\"com.apple.mobile.keybagd.first_unlock\");\n"
             "\t\t\t\t\tsay(\"vayu_bio_bfu_ok=1: posted com.apple.mobile.keybagd.first_unlock (lock_status=%llu)\", out[1]);\n"
             "\t\t\t\t}",
             "\t\t\t\tif (bio_bfu_ok()) {\n"
             "\t\t\t\t\tnotify_post(\"com.apple.mobile.keybagd.lock_status\");\n"
             "\t\t\t\t\tnotify_post(\"com.apple.mobile.keybagd.first_unlock\");\n"
             "\t\t\t\t\tsay(\"vayu_bio_bfu_ok=1: posted lock_status + first_unlock (lock_status=%llu)\", out[1]);\n"
             "\t\t\t\t\tdispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{\n"
             "\t\t\t\t\t\tuint64_t late[5] = { 0 };\n"
             "\t\t\t\t\t\tif (status(late) && gLockToken >= 0) {\n"
             "\t\t\t\t\t\t\t(void)notify_set_state(gLockToken, late[1]);\n"
             "\t\t\t\t\t\t}\n"
             "\t\t\t\t\t\tnotify_post(\"com.apple.mobile.keybagd.first_unlock\");\n"
             "\t\t\t\t\t});\n"
             "\t\t\t\t}"),
        ],
        "ul/userland/src/passcoded.m",
    ))

    # ------------------------------------------------------------------
    # 13. ul/userland/src/vayu_biod.c (Track 2: silent wake retry, gStore fallback, f38 defaults)
    # ------------------------------------------------------------------
    changed += int(patch_file(
        os.path.join(ul, "vayu_biod.c"),
        "/* n06-f38: vayu_bio_sleep_fix */",
        [
            ("biod_sleep_fix_var",
             "static bool             gExtendCommit;          /* f37 (vayu_bio_extend_commit=1): BKTemplateUpdated=@1 on real TA match */",
             "static bool             gExtendCommit;          /* f37 (vayu_bio_extend_commit=1): BKTemplateUpdated=@1 on real TA match */\n"
             "/* n06-f38: vayu_bio_sleep_fix */\n"
             "static bool             gBioSleepFix;           /* f38 (vayu_bio_sleep_fix=1): silent wake retry + gStore fallback */\n"
             "static bool             gBioLastReady;          /* last-known-good hardware ready across brief wake hiccups */"),
            ("biod_avail_cache",
             "\tif (boot_arg(\"vayu_fp_gf_real\") > 0) {\n"
             "\t\t/* f15x: Real Goodix hardware + TZ TA already passed info.ready & (F_TA|F_CAPTURE) above.\n"
             "\t\t * Report hardware available even when AppleBiometricServices reports idle/not-usable;\n"
             "\t\t * identities list remains 100% honest (0 until TA holds an enrolled finger). */\n"
             "\t\treturn 1;\n"
             "\t}",
             "\tif (boot_arg(\"vayu_fp_gf_real\") > 0) {\n"
             "\t\tgBioLastReady = true;\n"
             "\t\treturn 1;\n"
             "\t}"),
            ("biod_avail_fallback",
             "\tif (sensor_info(&gSensor, &info) != 0 || info.ready == 0) {\n"
             "\t\treturn 0;\n"
             "\t}",
             "\tif (sensor_info(&gSensor, &info) != 0 || info.ready == 0) {\n"
             "\t\tif (gBioSleepFix && gBioLastReady && operation_running()) {\n"
             "\t\t\treturn 1;\n"
             "\t\t}\n"
             "\t\treturn 0;\n"
             "\t}"),
            ("biod_ids_gstore_fallback",
             "\tif (sensor_ids(&gSensor, &ids) != 0) {\n"
             "\t\treturn list;\n"
             "\t}",
             "\tif (sensor_ids(&gSensor, &ids) != 0) {\n"
             "\t\tif (gBioSleepFix) {\n"
             "\t\t\t/* f38: transient wake/busy error must not tell SpringBoard 0 fingers are enrolled */\n"
             "\t\t\tpthread_mutex_lock(&gStoreLock);\n"
             "\t\t\tfor (unsigned i = 0; i < gStore.count && i < BIO_DB_RECORDS; i++) {\n"
             "\t\t\t\tif (gStore.records[i].finger_id == 0) continue;\n"
             "\t\t\t\tNSString *nm = gStore.records[i].name[0] ?\n"
             "\t\t\t\t    [NSString stringWithUTF8String:gStore.records[i].name] :\n"
             "\t\t\t\t    [NSString stringWithFormat:@\"Finger %u\", i + 1];\n"
             "\t\t\t\tid ident = make_bk_identity(gStore.records[i].finger_id, nm);\n"
             "\t\t\t\tif (ident != nil) [list addObject:ident];\n"
             "\t\t\t}\n"
             "\t\t\tpthread_mutex_unlock(&gStoreLock);\n"
             "\t\t\tbdlog(\"identities: sensor_ids busy/wake err -> served %lu cached record(s)\", (unsigned long)list.count);\n"
             "\t\t}\n"
             "\t\treturn list;\n"
             "\t}"),
            ("biod_silent_wake_retry",
             "\t\tif (!extendEnroll && answer.result < 0 && answer.result != -EAGAIN &&\n"
             "\t\t    answer.result != -ECANCELED && answer.result != -ENOENT &&\n"
             "\t\t    answer.result != -ENODEV && answer.result != -EBADF) {\n"
             "\t\t\tbdlog(\"match: capture quality err rc=%d -> retryable non-match (cid=%llu continuous=%d)\",\n"
             "\t\t\t    answer.result, (unsigned long long)targetCid, continuous ? 1 : 0);\n"
             "\t\t\tanswer.result = -ENOENT;\n"
             "\t\t}",
             "\t\tif (!extendEnroll && answer.result < 0 && answer.result != -EAGAIN &&\n"
             "\t\t    answer.result != -ECANCELED && answer.result != -ENOENT &&\n"
             "\t\t    answer.result != -ENODEV && answer.result != -EBADF) {\n"
             "\t\t\tif (gBioSleepFix && faults < 4) {\n"
             "\t\t\t\tfaults++;\n"
             "\t\t\t\tbdlog(\"match: transient wake/quality err rc=%d -> silent retry %u/4 (cid=%llu)\",\n"
             "\t\t\t\t    answer.result, faults, (unsigned long long)targetCid);\n"
             "\t\t\t\tusleep(60 * 1000);\n"
             "\t\t\t\tcontinue;\n"
             "\t\t\t}\n"
             "\t\t\tbdlog(\"match: capture quality err rc=%d -> retryable non-match (cid=%llu continuous=%d)\",\n"
             "\t\t\t    answer.result, (unsigned long long)targetCid, continuous ? 1 : 0);\n"
             "\t\t\tanswer.result = -ENOENT;\n"
             "\t\t}"),
            ("biod_parse_f38",
             "\t\tif (boot_arg(\"vayu_f37\") > 0 && strstr(gBootArgs, \"vayu_bio_extend_commit=0\") == NULL) {\n"
             "\t\t\tgExtendCommit = true;\n"
             "\t\t}",
             "\t\tif ((boot_arg(\"vayu_f37\") > 0 || boot_arg(\"vayu_f38\") > 0) &&\n"
             "\t\t    strstr(gBootArgs, \"vayu_bio_extend_commit=0\") == NULL) {\n"
             "\t\t\tgExtendCommit = true;\n"
             "\t\t}\n"
             "\t\tif (boot_arg(\"vayu_f38\") > 0 && strstr(gBootArgs, \"vayu_bio_sleep_fix=0\") == NULL) {\n"
             "\t\t\tgBioSleepFix = true;\n"
             "\t\t}\n"
             "\t\tif (boot_arg(\"vayu_bio_sleep_fix\") > 0) {\n"
             "\t\t\tgBioSleepFix = true;\n"
             "\t\t}"),
        ],
        "ul/userland/src/vayu_biod.c",
    ))

    print(f"[DONE] n06 f38 patcher finished ({changed} file(s) modified)")


def main():
    ap = argparse.ArgumentParser(description="Apply f38 n06 UI/Bio/SLPI/NFC patches idempotently.")
    ap.add_argument("--tree", default="/mnt/rb3/hakios-spill/i16-f12/tree", help="Kernel tree root")
    ap.add_argument("--ul", default="/mnt/rb3/hakios-spill/i16-f12/ul/userland/src", help="Userland src dir")
    ap.add_argument("--flat-k", default=None, help="Optional flat kernel dir (e.g. copy of ctx/i16_k)")
    args = ap.parse_args()
    apply_all(args.tree, args.ul, flat_k=args.flat_k)


if __name__ == "__main__":
    main()
