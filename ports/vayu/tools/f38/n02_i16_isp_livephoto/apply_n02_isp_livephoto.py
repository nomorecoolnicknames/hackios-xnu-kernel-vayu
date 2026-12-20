#!/usr/bin/env python3
"""
apply_n02_isp_livephoto.py — Idempotent patcher for HakiOS iOS 16.5 (f38) Pro ISP,
photo-saving speedups, f31 antibanding/S-curve wiring, and Live Photo (Iris) fixes.

All changes are strictly opt-in behind default-off (=0) boot arguments:
  vayu_f38=1                umbrella enabling all four below (each overridable)
  vayu_cam_pro_isp=1        sensor CCMs, skin-protected bounded AWB, NEON+scalar edge-preserving
                            luma+chroma denoise, Smart HDR tone curve + midtone local contrast,
                            and still capture speedups
  vayu_cam_antiband=50|60   50/60 Hz mains anti-banding quantizer (+ gain compensation in pro_isp)
  vayu_cam_scurve=1         filmic S-curve with soft toe (camera_isp_f31.h)
  vayu_cam_iris_fix=1       Live Photo (BWIrisStagingNode valve/opener recovery, non-VIS Iris,
                            BWAudioFormat live propagation, drift-bounded PTS, VCPHEVC MT + avc1->hvc1)

Usage:
  python3 apply_n02_isp_livephoto.py [--ul-src /path/to/userland/src]
"""
import argparse
import os
import shutil
import sys

DEFAULT_UL_SRC = "/mnt/rb3/hakios-spill/i16-f12/ul/userland/src"
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))

MARKER = "/* f38_n02_isp_livephoto */"


def install_header(ul_src: str, filename: str) -> None:
    src = os.path.join(SCRIPT_DIR, filename)
    dst = os.path.join(ul_src, filename)
    if not os.path.isfile(src):
        raise FileNotFoundError(f"Missing companion header: {src}")
    if os.path.isfile(dst) and open(src, "rb").read() == open(dst, "rb").read():
        print(f"OK (unchanged) {filename}")
        return
    shutil.copyfile(src, dst)
    print(f"INSTALLED {filename} -> {dst}")


def patch_file(ul_src: str, rel: str, marker: str, edits: list) -> None:
    path = os.path.join(ul_src, rel)
    if not os.path.isfile(path):
        raise FileNotFoundError(f"Target file not found: {path}")
    text = open(path, "r", encoding="utf-8").read()
    if marker in text:
        print(f"ALREADY APPLIED {rel}")
        return
    orig = text
    for tag, old, new in edits:
        cnt = text.count(old)
        if cnt != 1:
            raise AssertionError(f"{rel} [{tag}]: expected 1 match, got {cnt}")
        text = text.replace(old, new, 1)
    assert marker in text, f"{rel}: marker missing after edits"
    if text != orig:
        open(path, "w", encoding="utf-8").write(text)
        print(f"PATCHED {rel} ({len(edits)} edit(s))")


def patch_camera_isp_h(ul_src: str) -> None:
    patch_file(ul_src, "camera_isp.h", MARKER, [
        ("f38_struct_fields",
         "\tbool            scurve;                 /* vayu_cam_scurve=1 (default 0: the gamma table as it was) */\n"
         "\tuint8_t         scurve_lut[256];        /* the S-curve over the gamma table's codes (cam_scurve_lut_build()) */\n"
         "};",
         "\tbool            scurve;                 /* vayu_cam_scurve=1 (default 0: the gamma table as it was) */\n"
         "\tuint8_t         scurve_lut[256];        /* the S-curve over the gamma table's codes (cam_scurve_lut_build()) */\n"
         "\t" + MARKER + "\n"
         "\tbool            pro_isp;                /* vayu_cam_pro_isp=1 (default 0): f38 Pro ISP pipeline */\n"
         "\tuint32_t        pro_sensor;             /* active sensor ID (1=IMX582, 2=S5K3T2, 3=OV8856) */\n"
         "\tfloat           pro_gain;               /* last frame analog gain for ISO-adaptive tone curve */\n"
         "\tbool            pro_lcon_ready;         /* precomputed local contrast map (avoids 8x redundant scan) */\n"
         "\tuint8_t         pro_lcon_map[25][33];   /* shared 33x25 local contrast grid for still_job_render */\n"
         "};"),
        ("f38_decls",
         "/* the same out of the boot arguments: vayu_cam_antiband=50|60 and vayu_cam_scurve=1, each default 0 */\n"
         "void isp_f31_boot(struct isp *isp, const char *arguments);",
         "/* the same out of the boot arguments: vayu_cam_antiband=50|60 and vayu_cam_scurve=1, each default 0 */\n"
         "void isp_f31_boot(struct isp *isp, const char *arguments);\n"
         "/* f38: Pro ISP + umbrella boot-arg wiring (vayu_f38=1, vayu_cam_pro_isp=1, antiband, scurve) */\n"
         "void isp_set_pro(struct isp *isp, bool on, uint32_t sensor);\n"
         "void isp_f38_boot(struct isp *isp, const char *arguments, uint32_t sensor);\n"
         "void isp_pro_prepare_lcon(struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw);\n"
         "void isp_pro_still_postprocess(uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride,\n"
         "    uint32_t width, uint32_t height, float gain, void *queue);"),
    ])


def patch_camera_isp_c(ul_src: str) -> None:
    patch_file(ul_src, "camera_isp.c", MARKER, [
        ("include_pro",
         "#include \"camera_isp_f31.h\"\n"
         "#include \"camera_style.h\"",
         "#include \"camera_isp_f31.h\"\n"
         "#include \"camera_isp_pro.h\" " + MARKER + "\n"
         "#include \"camera_style.h\""),

        ("build_gamma_pro",
         "static void\n"
         "build_gamma(const struct isp *isp, uint8_t *table, bool still)\n"
         "{\n"
         "\tdouble rolloff = still ? (double)isp->look.rolloff : 0;\n"
         "\tdouble knee = still && isp->beauty ? 0.85 : 0.9;",
         "static void\n"
         "build_gamma(const struct isp *isp, uint8_t *table, bool still)\n"
         "{\n"
         "\tif (isp->pro_isp) {\n"
         "\t\tfloat g = still ? (isp->pro_gain > 1.0f ? isp->pro_gain : 1.0f) : 1.0f;\n"
         "\t\tcam_pro_tone_lut_build(table, LUT_WHITE, g, isp->scurve, isp->scurve ? isp->scurve_lut : NULL);\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tdouble rolloff = still ? (double)isp->look.rolloff : 0;\n"
         "\tdouble knee = still && isp->beauty ? 0.85 : 0.9;"),

        ("isp_f31_and_f38_boot",
         "void\n"
         "isp_f31_boot(struct isp *isp, const char *arguments)\n"
         "{\n"
         "\tconst char *at;\n"
         "\tchar *end = NULL;\n"
         "\tint hz = 0;\n"
         "\tbool scurve = false;\n"
         "\n"
         "\tif (isp == NULL) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (arguments != NULL) {\n"
         "\t\tat = strstr(arguments, \"vayu_cam_antiband=\");\n"
         "\t\tif (at != NULL) {\n"
         "\t\t\tlong v = strtol(at + 18, &end, 10);\n"
         "\n"
         "\t\t\tif (end != at + 18 && (v == CAM_ANTIBAND_HZ50 || v == CAM_ANTIBAND_HZ60)) {\n"
         "\t\t\t\thz = (int)v;\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tat = strstr(arguments, \"vayu_cam_scurve=\");\n"
         "\t\tif (at != NULL) {\n"
         "\t\t\tlong v = strtol(at + 16, &end, 10);\n"
         "\n"
         "\t\t\tif (end != at + 16 && v != 0) {\n"
         "\t\t\t\tscurve = true;\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t}\n"
         "\tisp_set_f31(isp, hz, scurve);\n"
         "}",
         "void\n"
         "isp_f31_boot(struct isp *isp, const char *arguments)\n"
         "{\n"
         "\tstruct cam_f38_cfg cfg;\n"
         "\n"
         "\tif (isp == NULL) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tcam_f38_boot_parse(arguments, &cfg);\n"
         "\tisp_set_f31(isp, cfg.antiband_hz, cfg.scurve);\n"
         "}\n"
         "\n"
         "void\n"
         "isp_set_pro(struct isp *isp, bool on, uint32_t sensor)\n"
         "{\n"
         "\tif (isp == NULL) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tisp->pro_isp = on;\n"
         "\tisp->pro_sensor = sensor;\n"
         "\tisp->pro_gain = 1.0f;\n"
         "\tisp->pro_lcon_ready = false;\n"
         "\tif (on) {\n"
         "\t\tfloat m[9];\n"
         "\t\tcam_pro_ccm_for_sensor(sensor, 5000.0f, 1.0f, m);\n"
         "\t\tisp_set_ccm(isp, m);\n"
         "\t\tbuild_gamma(isp, isp->gamma, false);\n"
         "\t\tbuild_gamma(isp, isp->gamma_still, true);\n"
         "\t}\n"
         "}\n"
         "\n"
         "void\n"
         "isp_f38_boot(struct isp *isp, const char *arguments, uint32_t sensor)\n"
         "{\n"
         "\tstruct cam_f38_cfg cfg;\n"
         "\n"
         "\tif (isp == NULL) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tcam_f38_boot_parse(arguments, &cfg);\n"
         "\tisp_set_f31(isp, cfg.antiband_hz, cfg.scurve);\n"
         "\tisp_set_pro(isp, cfg.pro_isp, sensor);\n"
         "}"),

        ("measure_skin_pro",
         "\t\t\t\t\tif (isp->beauty && wr > 1.08f && wr < 1.45f && wb > 0.72f && wb < 1.0f) {",
         "\t\t\t\t\tif ((isp->beauty || isp->pro_isp) && wr > 1.06f && wr < 1.48f && wb > 0.68f && wb < 0.99f) {"),

        ("antiband_hold_fix_and_gain_comp",
         "\tq_us = cam_quantize_antiband_hold_us(exp_us, isp->antiband_hz, min_us, max_us, isp->antiband_us);\n"
         "\tisp->antiband_us = q_us != exp_us ? q_us : 0;   /* (a multiple to hold, or none: daylight) */",
         "\tq_us = cam_quantize_antiband_hold_us(exp_us, isp->antiband_hz, min_us, max_us, isp->antiband_us);\n"
         "\t{\n"
         "\t\tuint32_t half = isp->antiband_hz == CAM_ANTIBAND_HZ50 ? CAM_ANTIBAND_HALF50_US : CAM_ANTIBAND_HALF60_US;\n"
         "\t\tisp->antiband_us = (q_us >= half && (q_us % half == 0)) ? q_us : 0;\n"
         "\t}"),

        ("ae_pro_antiband_gain_comp",
         "\t/* (f31: vayu_cam_antiband=50|60 snaps it to the light's half period; off, the ladder's own) */\n"
         "\tisp_antiband(isp, f, &lines, &frame_lines, fast, longest);",
         "\t/* (f31/f38: vayu_cam_antiband=50|60 snaps exposure; pro_isp re-balances gain to keep brightness flat) */\n"
         "\t{\n"
         "\t\tuint32_t pre_lines = lines;\n"
         "\t\tisp_antiband(isp, f, &lines, &frame_lines, fast, longest);\n"
         "\t\tif (isp->pro_isp && lines != pre_lines && lines > 0) {\n"
         "\t\t\tcam_pro_antiband_compensate(want, lines, unity, f->gain_max, &gain, &digital);\n"
         "\t\t}\n"
         "\t}"),

        ("ae_pro_highlight_guard",
         "\tif (isp->beauty && s->cells > 0) {",
         "\tif ((isp->beauty || isp->pro_isp) && s->cells > 0) {"),

        ("awb_pro_hook",
         "void\n"
         "isp_awb(struct isp *isp, const struct isp_stats *s)\n"
         "{\n"
         "\t/*\n"
         "\t * The nearly grey cells, when there are enough of them (1 in 32); else every cell neither near\n"
         "\t * white nor near black, when there are enough of those (1 in 16); else every cell's light.\n"
         "\t */\n"
         "\tfloat r, b;",
         "void\n"
         "isp_awb(struct isp *isp, const struct isp_stats *s)\n"
         "{\n"
         "\tif (isp->pro_isp) {\n"
         "\t\tstruct cam_pro_awb_in ai;\n"
         "\t\tstruct cam_pro_awb_out ao;\n"
         "\t\tfloat raw_r = 0, raw_b = 0;\n"
         "\t\tmemset(&ai, 0, sizeof(ai));\n"
         "\t\tai.sensor = isp->pro_sensor;\n"
         "\t\tai.cur_r = isp->wb[0];\n"
         "\t\tai.cur_b = isp->wb[2];\n"
         "\t\tai.awb_r = isp->awb_r;\n"
         "\t\tai.awb_b = isp->awb_b;\n"
         "\t\tai.settled = isp->awb_settled;\n"
         "\t\tai.cells = s->cells;\n"
         "\t\tai.neutral_cells = s->neutral_cells;\n"
         "\t\tai.grey_cells = s->grey_cells;\n"
         "\t\tai.skin_cells = s->skin_cells;\n"
         "\t\tmemcpy(ai.mean, s->mean, sizeof(ai.mean));\n"
         "\t\tmemcpy(ai.neutral, s->neutral, sizeof(ai.neutral));\n"
         "\t\tmemcpy(ai.grey, s->grey, sizeof(ai.grey));\n"
         "\t\tmemcpy(ai.skin, s->skin, sizeof(ai.skin));\n"
         "\t\tif (s->neutral_cells * 32 >= s->cells && s->neutral[0] > 0.05 && s->neutral[1] > 0.05) {\n"
         "\t\t\traw_r = (float)(1.0 / s->neutral[0]); raw_b = (float)(1.0 / s->neutral[1]);\n"
         "\t\t} else if (s->grey_cells * 16 >= s->cells && s->grey[0] > 0.05 && s->grey[1] > 0.05) {\n"
         "\t\t\traw_r = (float)(1.0 / s->grey[0]); raw_b = (float)(1.0 / s->grey[1]);\n"
         "\t\t}\n"
         "\t\tif (isp->tuning != NULL && isp->tuning->refs >= 2 && raw_r > 0.1f && raw_b > 0.1f) {\n"
         "\t\t\tconst struct isp_tuning *t = isp->tuning;\n"
         "\t\t\tuint32_t seg = 0;\n"
         "\t\t\tfloat u = 0;\n"
         "\t\t\ton_reference_line(t, 1.0f / raw_r, 1.0f / raw_b, &seg, &u);\n"
         "\t\t\tai.has_ref = true;\n"
         "\t\t\tai.ref_r = 1.0f / expf(logf(t->ref[seg][0]) + u * (logf(t->ref[seg + 1][0]) - logf(t->ref[seg][0])));\n"
         "\t\t\tai.ref_b = 1.0f / expf(logf(t->ref[seg][1]) + u * (logf(t->ref[seg + 1][1]) - logf(t->ref[seg][1])));\n"
         "\t\t}\n"
         "\t\tao = cam_pro_awb_step(&ai);\n"
         "\t\tif (ao.valid) {\n"
         "\t\t\tisp->wb[0] = ao.wb_r;\n"
         "\t\t\tisp->wb[2] = ao.wb_b;\n"
         "\t\t\tisp->awb_r = ao.wb_r;\n"
         "\t\t\tisp->awb_b = ao.wb_b;\n"
         "\t\t\tisp->awb_settled = ao.settled;\n"
         "\t\t}\n"
         "\t\treturn;\n"
         "\t}\n"
         "\t/*\n"
         "\t * The nearly grey cells, when there are enough of them (1 in 32); else every cell neither near\n"
         "\t * white nor near black, when there are enough of those (1 in 16); else every cell's light.\n"
         "\t */\n"
         "\tfloat r, b;"),

        ("look_out_row_midtone_lcon",
         "static void\n"
         "look_out_row(struct look_rows *r, uint32_t row, uint32_t lo, uint32_t hi, float amount, float thresh, float lcon,\n"
         "    const uint8_t map[LOOK_LCON_H][LOOK_LCON_W], uint32_t width, uint32_t fh, bool turned, bool video_range,\n"
         "    bool use_skin, bool halo_clamp, uint8_t *dst)",
         "static void\n"
         "look_out_row(struct look_rows *r, uint32_t row, uint32_t lo, uint32_t hi, float amount, float thresh, float lcon,\n"
         "    const uint8_t map[LOOK_LCON_H][LOOK_LCON_W], uint32_t width, uint32_t fh, bool turned, bool video_range,\n"
         "    bool use_skin, bool halo_clamp, bool midtone_lcon, uint8_t *dst)"),

        ("look_out_row_midtone_apply_full",
         "\t\t\t\tint cur = (int)dst[x];\n"
         "\t\t\t\tint diff = cur - blur;\n"
         "\t\t\t\tint out = cur + ((lcon_q8 * diff + (diff >= 0 ? 128 : -128)) >> 8);\n"
         "\t\t\t\tdst[x] = (uint8_t)(out < 0 ? 0 : out > 255 ? 255 : out);",
         "\t\t\t\tint cur = (int)dst[x];\n"
         "\t\t\t\tint diff = cur - blur;\n"
         "\t\t\t\tint lc = midtone_lcon ? ((lcon_q8 * cam_pro_lcon_weight(cur) + 128) >> 8) : lcon_q8;\n"
         "\t\t\t\tint out = cur + ((lc * diff + (diff >= 0 ? 128 : -128)) >> 8);\n"
         "\t\t\t\tdst[x] = (uint8_t)(out < 0 ? 0 : out > 255 ? 255 : out);"),

        ("look_out_row_midtone_apply_video",
         "\t\t\t\tint cur = (int)dst[x];\n"
         "\t\t\t\tint diff = cur - blur;\n"
         "\t\t\t\tint out = cur + ((lcon_q8 * diff + (diff >= 0 ? 128 : -128)) >> 8);\n"
         "\t\t\t\tout = clamp_int(out, 0, 255);",
         "\t\t\t\tint cur = (int)dst[x];\n"
         "\t\t\t\tint diff = cur - blur;\n"
         "\t\t\t\tint lc = midtone_lcon ? ((lcon_q8 * cam_pro_lcon_weight(cur) + 128) >> 8) : lcon_q8;\n"
         "\t\t\t\tint out = cur + ((lc * diff + (diff >= 0 ? 128 : -128)) >> 8);\n"
         "\t\t\t\tout = clamp_int(out, 0, 255);"),

        ("look_uv_row_skin_vib",
         "static void\n"
         "look_uv_row(const struct look_rows *r, uint32_t pair, uint32_t lo, uint32_t hi, uint32_t cw, bool nr, float vibrance,\n"
         "    bool video_range, uint8_t *uv)\n"
         "{\n"
         "\tunsigned long long began = now_ns();\n"
         "\n"
         "\tfor (uint32_t x = 0; x < cw; x++) {\n"
         "\t\tint cb = 0, cr = 0;\n"
         "\n"
         "\t\tif (nr) {\n"
         "\t\t\tfor (int dy = -2; dy <= 2; dy++) {\n"
         "\t\t\t\tuint32_t row = clamp_row((int)pair + dy, lo, hi);\n"
         "\n"
         "\t\t\t\tcb += r->cb[look_slot(row)][x];\n"
         "\t\t\t\tcr += r->cr[look_slot(row)][x];\n"
         "\t\t\t}\n"
         "\t\t\tcb = (cb + 12) / 25;\n"
         "\t\t\tcr = (cr + 12) / 25;\n"
         "\t\t} else {\n"
         "\t\t\tcb = r->cb[look_slot(pair)][x];\n"
         "\t\t\tcr = r->cr[look_slot(pair)][x];\n"
         "\t\t}\n"
         "\t\tuv_put(uv, x, cb, cr, vibrance, false, video_range);\n"
         "\t}\n"
         "\tlook_add(0, now_ns() - began);\n"
         "}",
         "static void\n"
         "look_uv_row(const struct look_rows *r, uint32_t pair, uint32_t lo, uint32_t hi, uint32_t cw, bool nr, float vibrance,\n"
         "    bool skin_protect, bool video_range, uint8_t *uv)\n"
         "{\n"
         "\tunsigned long long began = now_ns();\n"
         "\n"
         "\tfor (uint32_t x = 0; x < cw; x++) {\n"
         "\t\tint cb = 0, cr = 0;\n"
         "\n"
         "\t\tif (nr) {\n"
         "\t\t\tfor (int dy = -2; dy <= 2; dy++) {\n"
         "\t\t\t\tuint32_t row = clamp_row((int)pair + dy, lo, hi);\n"
         "\n"
         "\t\t\t\tcb += r->cb[look_slot(row)][x];\n"
         "\t\t\t\tcr += r->cr[look_slot(row)][x];\n"
         "\t\t\t}\n"
         "\t\t\tcb = (cb + 12) / 25;\n"
         "\t\t\tcr = (cr + 12) / 25;\n"
         "\t\t} else {\n"
         "\t\t\tcb = r->cb[look_slot(pair)][x];\n"
         "\t\t\tcr = r->cr[look_slot(pair)][x];\n"
         "\t\t}\n"
         "\t\tuv_put(uv, x, cb, cr, vibrance, skin_protect, video_range);\n"
         "\t}\n"
         "\tlook_add(0, now_ns() - began);\n"
         "}"),

        ("look_render_pro_optimizations",
         "\tbool cnr = beauty || isp->cnr;\n"
         "\tbool halo_clamp = beauty || isp->cnr;\n"
         "\tbool skin = beauty && isp->beauty_knobs.skin > 0;",
         "\t/* f38 pro_isp runs full 2D edge-preserving 7x7 chroma NR in isp_pro_still_postprocess: skip redundant 3x3 here */\n"
         "\tbool cnr = !isp->pro_isp && (beauty || isp->cnr);\n"
         "\tbool halo_clamp = beauty || isp->cnr;\n"
         "\tbool skin = beauty && isp->beauty_knobs.skin > 0;"),

        ("look_render_precomputed_lcon",
         "\tif (lcon > 0) {\n"
         "\t\tfloat sx_at = 2.0f * g->x0 + 0.5f * g->sx_step - 0.5f;\n"
         "\n"
         "\t\tlcon_map(isp, g->f, g->raw, lut, map);",
         "\tif (lcon > 0) {\n"
         "\t\tfloat sx_at = 2.0f * g->x0 + 0.5f * g->sx_step - 0.5f;\n"
         "\n"
         "\t\tif (isp->pro_lcon_ready) {\n"
         "\t\t\tmemcpy(map, isp->pro_lcon_map, sizeof(map));\n"
         "\t\t} else {\n"
         "\t\t\tlcon_map(isp, g->f, g->raw, lut, map);\n"
         "\t\t}"),

        ("look_out_row_call1",
         "\t\twhile (have_skin && next_out + 1 <= skin_hi) {\n"
         "\t\t\tlook_out_row(rows, next_out, lo, skin_hi, amount, thresh, lcon, map, width, g->f->height, isp->turned,\n"
         "\t\t\t    video_range, true, true, y + (size_t)next_out * y_stride);\n"
         "\t\t\tnext_out++;\n"
         "\t\t}\n"
         "\t\twhile (!skin && have_nr && next_out + 1 <= nr_hi) {\n"
         "\t\t\tlook_out_row(rows, next_out, lo, nr_hi, amount, thresh, lcon, map, width, g->f->height, isp->turned,\n"
         "\t\t\t    video_range, false, halo_clamp, y + (size_t)next_out * y_stride);\n"
         "\t\t\tnext_out++;\n"
         "\t\t}\n"
         "\t\twhile (next_uv + 2 <= uv_hi) {\n"
         "\t\t\tif (cnr) {\n"
         "\t\t\t\tlook_uv_row_fast_cnr(rows, next_uv, lo / 2, uv_hi, (width + 1) / 2, cramp, vibrance,\n"
         "\t\t\t\t    video_range, uv + (size_t)next_uv * uv_stride);\n"
         "\t\t\t} else {\n"
         "\t\t\t\tlook_uv_row(rows, next_uv, lo / 2, uv_hi, (width + 1) / 2, nr, vibrance, video_range,\n"
         "\t\t\t\t    uv + (size_t)next_uv * uv_stride);\n"
         "\t\t\t}\n"
         "\t\t\tnext_uv++;\n"
         "\t\t}",
         "\t\twhile (have_skin && next_out + 1 <= skin_hi) {\n"
         "\t\t\tlook_out_row(rows, next_out, lo, skin_hi, amount, thresh, lcon, map, width, g->f->height, isp->turned,\n"
         "\t\t\t    video_range, true, true, isp->pro_isp, y + (size_t)next_out * y_stride);\n"
         "\t\t\tnext_out++;\n"
         "\t\t}\n"
         "\t\twhile (!skin && have_nr && next_out + 1 <= nr_hi) {\n"
         "\t\t\tlook_out_row(rows, next_out, lo, nr_hi, amount, thresh, lcon, map, width, g->f->height, isp->turned,\n"
         "\t\t\t    video_range, false, halo_clamp, isp->pro_isp, y + (size_t)next_out * y_stride);\n"
         "\t\t\tnext_out++;\n"
         "\t\t}\n"
         "\t\twhile (next_uv + 2 <= uv_hi) {\n"
         "\t\t\tif (cnr) {\n"
         "\t\t\t\tlook_uv_row_fast_cnr(rows, next_uv, lo / 2, uv_hi, (width + 1) / 2, cramp, vibrance,\n"
         "\t\t\t\t    video_range, uv + (size_t)next_uv * uv_stride);\n"
         "\t\t\t} else {\n"
         "\t\t\t\tlook_uv_row(rows, next_uv, lo / 2, uv_hi, (width + 1) / 2, nr, vibrance, isp->pro_isp, video_range,\n"
         "\t\t\t\t    uv + (size_t)next_uv * uv_stride);\n"
         "\t\t\t}\n"
         "\t\t\tnext_uv++;\n"
         "\t\t}"),

        ("look_out_row_call2",
         "\twhile (have_skin && next_out <= hi) {\n"
         "\t\tlook_out_row(rows, next_out, lo, hi, amount, thresh, lcon, map, width, g->f->height, isp->turned, video_range,\n"
         "\t\t    true, true, y + (size_t)next_out * y_stride);\n"
         "\t\tnext_out++;\n"
         "\t}\n"
         "\twhile (!skin && have_nr && next_out <= hi) {\n"
         "\t\tlook_out_row(rows, next_out, lo, nr_hi, amount, thresh, lcon, map, width, g->f->height, isp->turned, video_range,\n"
         "\t\t    false, halo_clamp, y + (size_t)next_out * y_stride);\n"
         "\t\tnext_out++;\n"
         "\t}\n"
         "\twhile (next_uv <= hi / 2) {\n"
         "\t\tif (cnr) {\n"
         "\t\t\tlook_uv_row_fast_cnr(rows, next_uv, lo / 2, hi / 2, (width + 1) / 2, cramp, vibrance,\n"
         "\t\t\t    video_range, uv + (size_t)next_uv * uv_stride);\n"
         "\t\t} else {\n"
         "\t\t\tlook_uv_row(rows, next_uv, lo / 2, hi / 2, (width + 1) / 2, nr, vibrance, video_range,\n"
         "\t\t\t    uv + (size_t)next_uv * uv_stride);\n"
         "\t\t}\n"
         "\t\tnext_uv++;\n"
         "\t}",
         "\twhile (have_skin && next_out <= hi) {\n"
         "\t\tlook_out_row(rows, next_out, lo, hi, amount, thresh, lcon, map, width, g->f->height, isp->turned, video_range,\n"
         "\t\t    true, true, isp->pro_isp, y + (size_t)next_out * y_stride);\n"
         "\t\tnext_out++;\n"
         "\t}\n"
         "\twhile (!skin && have_nr && next_out <= hi) {\n"
         "\t\tlook_out_row(rows, next_out, lo, nr_hi, amount, thresh, lcon, map, width, g->f->height, isp->turned, video_range,\n"
         "\t\t    false, halo_clamp, isp->pro_isp, y + (size_t)next_out * y_stride);\n"
         "\t\tnext_out++;\n"
         "\t}\n"
         "\twhile (next_uv <= hi / 2) {\n"
         "\t\tif (cnr) {\n"
         "\t\t\tlook_uv_row_fast_cnr(rows, next_uv, lo / 2, hi / 2, (width + 1) / 2, cramp, vibrance,\n"
         "\t\t\t    video_range, uv + (size_t)next_uv * uv_stride);\n"
         "\t\t} else {\n"
         "\t\t\tlook_uv_row(rows, next_uv, lo / 2, hi / 2, (width + 1) / 2, nr, vibrance, isp->pro_isp, video_range,\n"
         "\t\t\t    uv + (size_t)next_uv * uv_stride);\n"
         "\t\t}\n"
         "\t\tnext_uv++;\n"
         "\t}"),

        ("isp_pro_prepare_lcon_def",
         "void\n"
         "isp_render_still_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,",
         "void\n"
         "isp_pro_prepare_lcon(struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw)\n"
         "{\n"
         "\tif (isp == NULL || f == NULL || raw == NULL || !isp->pro_isp) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\t{\n"
         "\t\tfloat g = f->gain_unity > 0 ? (float)f->gain / (float)f->gain_unity : 1.0f;\n"
         "\t\tisp->pro_gain = g < 1.0f ? 1.0f : g > 16.0f ? 16.0f : g;\n"
         "\t\tbuild_gamma(isp, isp->gamma_still, true);\n"
         "\t}\n"
         "\tif (isp->look.lcon > 0) {\n"
         "\t\tconst uint8_t *lut = isp->look.rolloff > 0 ? isp->gamma_still : isp->gamma;\n"
         "\t\tlcon_map(isp, f, raw, lut, isp->pro_lcon_map);\n"
         "\t\tisp->pro_lcon_ready = true;\n"
         "\t} else {\n"
         "\t\tisp->pro_lcon_ready = false;\n"
         "\t}\n"
         "}\n"
         "\n"
         "void\n"
         "isp_render_still_nv12(const struct isp *isp, const struct hakios_camera_frame *f, const uint8_t *raw, uint8_t *y, size_t y_stride,"),

        ("isp_tune_pro_ccm",
         "void\n"
         "isp_tune(struct isp *isp, float lux_index, float cct)\n"
         "{\n"
         "\tconst struct isp_tuning *t = isp->tuning;\n"
         "\tfloat m[9], g[4 * LSC_H * LSC_W];\n"
         "\tconst int grid = LSC_H * LSC_W;\n"
         "\n"
         "\tif (t == NULL) {\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tisp->tune_gen++;\n"
         "\ttune_blend(&t->ccm, lux_index, cct, 9, m);\n"
         "\tisp_set_ccm(isp, m);",
         "void\n"
         "isp_tune(struct isp *isp, float lux_index, float cct)\n"
         "{\n"
         "\tconst struct isp_tuning *t = isp->tuning;\n"
         "\tfloat m[9], g[4 * LSC_H * LSC_W];\n"
         "\tconst int grid = LSC_H * LSC_W;\n"
         "\n"
         "\tif (t == NULL) {\n"
         "\t\tif (isp->pro_isp) {\n"
         "\t\t\tfloat sc[9];\n"
         "\t\t\tcam_pro_ccm_for_sensor(isp->pro_sensor, cct, isp->pro_gain, sc);\n"
         "\t\t\tisp_set_ccm(isp, sc);\n"
         "\t\t}\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tisp->tune_gen++;\n"
         "\ttune_blend(&t->ccm, lux_index, cct, 9, m);\n"
         "\tif (isp->pro_isp) {\n"
         "\t\tfloat sc[9], blended[9];\n"
         "\t\tcam_pro_ccm_for_sensor(isp->pro_sensor, cct, isp->pro_gain, sc);\n"
         "\t\tcam_pro_ccm_blend(m, sc, 0.35f, blended);\n"
         "\t\tisp_set_ccm(isp, blended);\n"
         "\t} else {\n"
         "\t\tisp_set_ccm(isp, m);\n"
         "\t}"),
    ])


def patch_camera_isp_gcam_c(ul_src: str) -> None:
    pro_post_block = """
/* ---- 8. f38 Pro ISP parallel still post-processor (NEON + exact scalar, L2-hot band halo) ----- */
""" + MARKER + """
#include "camera_isp_pro.h"

#define PRO_LUMA_BAND 64u

struct pro_luma_job {
	uint8_t                    *y;
	size_t                      stride;
	uint32_t                    w, h;
	const uint8_t              *halos;
	struct cam_pro_luma_params  params;
};

static void
pro_luma_band_worker(void *ctx, size_t band)
{
	const struct pro_luma_job *j = (const struct pro_luma_job *)ctx;
	uint32_t y_lo = (uint32_t)band * PRO_LUMA_BAND;
	uint32_t y_hi = y_lo + PRO_LUMA_BAND > j->h ? j->h : y_lo + PRO_LUMA_BAND;
	static _Thread_local uint8_t *tls_scratch;
	static _Thread_local size_t tls_cap;
	size_t need;

	if (y_lo >= j->h) {
		return;
	}
	need = (size_t)((PRO_LUMA_BAND + 6u) + (PRO_LUMA_BAND + 2u)) * j->w;
	if (need > tls_cap) {
		uint8_t *p = (uint8_t *)realloc(tls_scratch, need);
		if (p == NULL) {
			return;
		}
		tls_scratch = p;
		tls_cap = need;
	}
	{
		const uint8_t *ht = j->halos + band * 6u * j->w;
		const uint8_t *hb = ht + 3u * j->w;
		cam_pro_luma_process_band(j->y, j->stride, j->w, j->h, y_lo, y_hi, ht, hb, tls_scratch, &j->params);
	}
}

struct pro_chroma_job {
	uint8_t       *uv;
	size_t         uv_stride;
	const uint8_t *y;
	size_t         y_stride;
	uint8_t       *tmp;
	uint32_t       cw, ch;
	int            rmp;
	int            sh_desat;
};

static void
pro_chroma_h_worker(void *ctx, size_t band)
{
	const struct pro_chroma_job *j = (const struct pro_chroma_job *)ctx;
	uint32_t lo = (uint32_t)band * PRO_LUMA_BAND;
	uint32_t hi = lo + PRO_LUMA_BAND > j->ch ? j->ch : lo + PRO_LUMA_BAND;

	for (uint32_t r = lo; r < hi; r++) {
		cam_pro_chroma_h_row(j->uv + (size_t)r * j->uv_stride, j->tmp + (size_t)r * 2u * j->cw, j->cw, j->rmp);
	}
}

static void
pro_chroma_v_worker(void *ctx, size_t band)
{
	const struct pro_chroma_job *j = (const struct pro_chroma_job *)ctx;
	uint32_t lo = (uint32_t)band * PRO_LUMA_BAND;
	uint32_t hi = lo + PRO_LUMA_BAND > j->ch ? j->ch : lo + PRO_LUMA_BAND;

	for (uint32_t r = lo; r < hi; r++) {
		const uint8_t *rows[7];
		const uint8_t *yrow = (j->y != NULL) ? (j->y + (size_t)(r * 2u) * j->y_stride) : NULL;
		for (int d = -3; d <= 3; d++) {
			int yy = (int)r + d;
			if (yy < 0) yy = 0; else if (yy >= (int)j->ch) yy = (int)j->ch - 1;
			rows[d + 3] = j->tmp + (size_t)yy * 2u * j->cw;
		}
		cam_pro_chroma_v_row(rows, j->uv + (size_t)r * j->uv_stride, j->cw, j->rmp, yrow, j->sh_desat);
	}
}

void
isp_pro_still_postprocess(uint8_t *y, size_t y_stride, uint8_t *uv, size_t uv_stride,
    uint32_t width, uint32_t height, float gain, void *queue)
{
	dispatch_queue_t q = queue != NULL ? (dispatch_queue_t)queue : dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
	static uint8_t *cached_halos;
	static size_t cached_halos_cap;
	static uint8_t *cached_uv_tmp;
	static size_t cached_uv_cap;
	static pthread_mutex_t pro_buf_lock = PTHREAD_MUTEX_INITIALIZER;

	if (y == NULL || width < 8 || height < 8 || y_stride < width) {
		return;
	}
	pthread_mutex_lock(&pro_buf_lock);
	/* 1. Luma edge-preserving bilateral + halo-free shadow-masked micro-detail (single dispatch, L2-hot) */
	{
		size_t nbands = ((size_t)height + PRO_LUMA_BAND - 1u) / PRO_LUMA_BAND;
		size_t halo_bytes = nbands * 6u * (size_t)width;
		if (halo_bytes > cached_halos_cap) {
			uint8_t *p = (uint8_t *)realloc(cached_halos, halo_bytes);
			if (p != NULL) {
				cached_halos = p;
				cached_halos_cap = halo_bytes;
			}
		}
		if (cached_halos != NULL && cached_halos_cap >= halo_bytes) {
			for (size_t b = 0; b < nbands; b++) {
				uint32_t y_lo = (uint32_t)b * PRO_LUMA_BAND;
				uint32_t y_hi = y_lo + PRO_LUMA_BAND > height ? height : y_lo + PRO_LUMA_BAND;
				uint8_t *ht = cached_halos + b * 6u * (size_t)width;
				uint8_t *hb = ht + 3u * (size_t)width;
				for (int k = 0; k < 3; k++) {
					int yt = (int)y_lo - 3 + k;
					int yb = (int)y_hi + k;
					if (yt < 0) yt = 0; else if (yt >= (int)height) yt = (int)height - 1;
					if (yb < 0) yb = 0; else if (yb >= (int)height) yb = (int)height - 1;
					memcpy(ht + (size_t)k * width, y + (size_t)yt * y_stride, width);
					memcpy(hb + (size_t)k * width, y + (size_t)yb * y_stride, width);
				}
			}
			struct pro_luma_job lj;
			lj.y = y;
			lj.stride = y_stride;
			lj.w = width;
			lj.h = height;
			lj.halos = cached_halos;
			lj.params = cam_pro_luma_params_for_gain(gain, 1.0f, 1.0f);
			dispatch_apply_f(nbands, q, &lj, pro_luma_band_worker);
		}
	}
	/* 2. 2D Edge-preserving 7x7 chroma bilateral (both H and V) + high-ISO deep-shadow cleanup */
	if (uv != NULL) {
		uint32_t cw = (width + 1u) / 2u;
		uint32_t ch = (height + 1u) / 2u;
		size_t uv_bytes = (size_t)2u * cw * ch;
		if (cw >= 4 && ch >= 4 && uv_stride >= (size_t)2u * cw) {
			if (uv_bytes > cached_uv_cap) {
				uint8_t *p = (uint8_t *)realloc(cached_uv_tmp, uv_bytes);
				if (p != NULL) {
					cached_uv_tmp = p;
					cached_uv_cap = uv_bytes;
				}
			}
			if (cached_uv_tmp != NULL && cached_uv_cap >= uv_bytes) {
				float g = gain < 1.0f ? 1.0f : gain > 16.0f ? 16.0f : gain;
				int rmp = (int)(12.0f + 3.2f * g + 0.5f);
				int sh_desat = g >= 3.0f ? (int)(90.0f * ((g - 3.0f) / 13.0f)) : 0;
				size_t cbands = ((size_t)ch + PRO_LUMA_BAND - 1u) / PRO_LUMA_BAND;
				struct pro_chroma_job cj = {
					uv, uv_stride, y, y_stride, cached_uv_tmp, cw, ch,
					rmp < 10 ? 10 : rmp > 64 ? 64 : rmp,
					sh_desat > 90 ? 90 : sh_desat
				};
				dispatch_apply_f(cbands, q, &cj, pro_chroma_h_worker);
				dispatch_apply_f(cbands, q, &cj, pro_chroma_v_worker);
			}
		}
	}
	pthread_mutex_unlock(&pro_buf_lock);
}
"""
    patch_file(ul_src, "camera_isp_gcam.c", MARKER, [
        ("append_pro_postprocess",
         "\t\t\t\tpair[1] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t}\n"
         "}",
         "\t\t\t\tpair[1] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t}\n"
         "}\n" + pro_post_block),
    ])


def patch_camera_device_c(ul_src: str) -> None:
    patch_file(ul_src, "camera_device.c", MARKER, [
        ("include_headers",
         "#include \"camera_isp.h\"\n"
         "#include \"hakios.torch.h\"",
         "#include \"camera_isp.h\"\n"
         "#include \"camera_isp_pro.h\" " + MARKER + "\n"
         "#include \"camera_iris_fix.h\"\n"
         "#include \"hakios.torch.h\""),

        ("iris_fix_boot_global",
         "static bool iris_capable, props_log, iris_booted, iris_novis;",
         "static bool iris_capable, props_log, iris_booted, iris_novis, iris_fix;"),

        ("iris_boot_parse_fix",
         "\t\tiris_novis = nv != NULL && strtol(nv, NULL, 10) != 0;\n"
         "\t}",
         "\t\tiris_fix = iris_fix_parse_bootargs(arguments);\n"
         "\t\t/* f38 iris_fix: VIS is forced off in inject_media.c, so advertise non-VIS Iris cleanly */\n"
         "\t\tiris_novis = (nv != NULL) ? (strtol(nv, NULL, 10) != 0) : iris_fix;\n"
         "\t}"),

        ("iris_boot_log",
         "\tsay(\"Live Photo (vayu_cam_iris=1): IrisSupported=true + %zu extra fmt, %zu extra props\",\n"
         "\t    iris_fmt_n, iris_props_n);",
         "\tsay(\"Live Photo (vayu_cam_iris=1): IrisSupported=true, IrisVIS=%s, iris_fix=%d + %zu extra fmt, %zu extra props\",\n"
         "\t    iris_novis ? \"false\" : \"true\", iris_fix ? 1 : 0, iris_fmt_n, iris_props_n);"),

        ("stream_f38_fields",
         "\tbool            iris_movie;     /* vayu_cam_iris=1: keep preview frames flowing across still for Live Photo */\n"
         "\tbool            torch_sync;",
         "\tbool            iris_movie;     /* vayu_cam_iris=1: keep preview frames flowing across still for Live Photo */\n"
         "\tbool            pro_isp;        /* vayu_cam_pro_isp=1 / vayu_f38=1: Pro ISP + still speedups */\n"
         "\tbool            iris_fix;       /* vayu_cam_iris_fix=1 / vayu_f38=1: Live Photo PTS/stream continuity */\n"
         "\tstruct iris_pts_tracker iris_pts;\n"
         "\tbool            torch_sync;"),

        ("still_job_render_pro",
         "\tdispatch_apply_f(job.pieces, j->render_queue != NULL ? j->render_queue :\n"
         "\t    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &job, render_piece);\n"
         "\t/*\n"
         "\t * (f15u: what is done to the whole photograph once its pieces are there, cam_nr_fast=1 and cam_style=N\n"
         "\t * -- the banded luma NR and the halo-free sharpen first, then the style, as a film's grain and then its\n"
         "\t * emulsion would be. Without either argument nothing here runs and the picture is the one it was.)\n"
         "\t */\n"
         "\tif (j->isp.nr_fast) {\n"
         "\t\tvoid *p0 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0);\n"
         "\n"
         "\t\tif (p0 != NULL) {\n"
         "\t\t\tfloat gain = j->f.gain_unity > 0 ? (float)j->f.gain / (float)j->f.gain_unity : 1.0f;\n"
         "\t\t\tfloat g = gain < 1 ? 1 : gain > 16 ? 16 : gain;\n"
         "\n"
         "\t\t\tlook_luma_nr_fast_neon(p0, CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), j->width, j->height,\n"
         "\t\t\t    0.70f - 0.30f * (g - 1) / 15.0f, 2.0f + 0.30f * (g - 1), j->render_queue);\n"
         "\t\t}\n"
         "\t}\n"
         "\tif (j->isp.cnr && j->isp.look.nr <= 0 && j->isp.look.sharpen <= 0 && j->isp.look.lcon <= 0 &&\n"
         "\t    j->isp.look.vibrance <= 0 && !j->isp.beauty) {",
         "\tif (j->isp.pro_isp) {\n"
         "\t\t/* f38: precompute 33x25 local contrast map ONCE before dispatch_apply_f (avoids 8x redundant scan) */\n"
         "\t\tisp_pro_prepare_lcon(&j->isp, &j->f, j->raw);\n"
         "\t}\n"
         "\tdispatch_apply_f(job.pieces, j->render_queue != NULL ? j->render_queue :\n"
         "\t    dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &job, render_piece);\n"
         "\tif (j->isp.pro_isp) {\n"
         "\t\tvoid *p0 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0);\n"
         "\t\tvoid *p1 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 1);\n"
         "\t\tif (p0 != NULL) {\n"
         "\t\t\tfloat gain = j->f.gain_unity > 0 ? (float)j->f.gain / (float)j->f.gain_unity : 1.0f;\n"
         "\t\t\tisp_pro_still_postprocess(p0, CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0),\n"
         "\t\t\t    p1, p1 != NULL ? CVPixelBufferGetBytesPerRowOfPlane(j->pb, 1) : 0,\n"
         "\t\t\t    j->width, j->height, gain, j->render_queue);\n"
         "\t\t}\n"
         "\t} else if (j->isp.nr_fast) {\n"
         "\t\tvoid *p0 = CVPixelBufferGetBaseAddressOfPlane(j->pb, 0);\n"
         "\n"
         "\t\tif (p0 != NULL) {\n"
         "\t\t\tfloat gain = j->f.gain_unity > 0 ? (float)j->f.gain / (float)j->f.gain_unity : 1.0f;\n"
         "\t\t\tfloat g = gain < 1 ? 1 : gain > 16 ? 16 : gain;\n"
         "\n"
         "\t\t\tlook_luma_nr_fast_neon(p0, CVPixelBufferGetBytesPerRowOfPlane(j->pb, 0), j->width, j->height,\n"
         "\t\t\t    0.70f - 0.30f * (g - 1) / 15.0f, 2.0f + 0.30f * (g - 1), j->render_queue);\n"
         "\t\t}\n"
         "\t}\n"
         "\tif (!j->isp.pro_isp && j->isp.cnr && j->isp.look.nr <= 0 && j->isp.look.sharpen <= 0 && j->isp.look.lcon <= 0 &&\n"
         "\t    j->isp.look.vibrance <= 0 && !j->isp.beauty) {"),

        ("frame_time_iris_fix",
         "\tstart = f->time - readout;\n"
         "\tlast = s->rec_last;",
         "\tstart = f->time - readout;\n"
         "\tif (s->iris_fix) {\n"
         "\t\t/* f38 iris_fix: monotonic + drift-bounded PTS so video, still, and audio stay aligned */\n"
         "\t\tuint64_t synced = iris_fix_pts_sync(&s->iris_pts, start, period, s->recording || s->iris_movie);\n"
         "\t\ts->rec_have = true;\n"
         "\t\ts->rec_last = synced;\n"
         "\t\treturn synced;\n"
         "\t}\n"
         "\tlast = s->rec_last;"),

        ("deliver_unlock_during_render",
         "\t\tcrumb(\"deliver: rendering\");\n"
         "\t\t{\n"
         "\t\t\tstruct render_job job = { isp, f, raw, pb, pf, width, height, s->pieces, still, s->render_pool,\n"
         "\t\t\t    s->split_big, s->split_slow };\n"
         "\t\t\tuint64_t began = mach_absolute_time();\n"
         "\n"
         "\t\t\tdispatch_apply_f(job.pieces, s->render_queue != NULL ? s->render_queue :\n"
         "\t\t\t    dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &job, render_piece);",
         "\t\tcrumb(\"deliver: rendering\");\n"
         "\t\t{\n"
         "\t\t\tstruct render_job job = { isp, f, raw, pb, pf, width, height, s->pieces, still, s->render_pool,\n"
         "\t\t\t    s->split_big, s->split_slow };\n"
         "\t\t\tuint64_t began = mach_absolute_time();\n"
         "\t\t\tbool unlock_render = s->pro_isp && !still;\n"
         "\n"
         "\t\t\t/* f38 pro_isp: do not hold s->lock across preview render so shutter tap is never blocked */\n"
         "\t\t\tif (unlock_render) pthread_mutex_unlock(&s->lock);\n"
         "\t\t\tdispatch_apply_f(job.pieces, s->render_queue != NULL ? s->render_queue :\n"
         "\t\t\t    dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), &job, render_piece);\n"
         "\t\t\tif (unlock_render) pthread_mutex_lock(&s->lock);"),

        ("load_fast_wire_f38_and_f31",
         "\ts->still_max_ms = (uint32_t)(still_max_ms > 0 ? (still_max_ms > 100 ? 100 : still_max_ms) : 0);\n"
         "\ts->still_af_ms = (uint32_t)(still_af_ms > 0 ? (still_af_ms > 3000 ? 3000 : still_af_ms) : 0);",
         "\t{\n"
         "\t\tstruct cam_f38_cfg f38;\n"
         "\t\tuint32_t sid = s->camera != NULL ? s->camera->sensor : 1u;\n"
         "\t\tcam_f38_boot_parse(arguments, &f38);\n"
         "\t\tisp_f38_boot(isp, arguments, sid);\n"
         "\t\ts->pro_isp = f38.pro_isp;\n"
         "\t\ts->iris_fix = f38.iris_fix;\n"
         "\t\tmemset(&s->iris_pts, 0, sizeof(s->iris_pts));\n"
         "\t\tif (f38.pro_isp) {\n"
         "\t\t\tisp->nr_fast = true;\n"
         "\t\t\tisp->look.nr = 0;\n"
         "\t\t\tisp->look.sharpen = 0;\n"
         "\t\t\tif (isp->look.lcon <= 0) isp->look.lcon = 0.12f;\n"
         "\t\t\tif (isp->look.vibrance <= 0) isp->look.vibrance = 0.16f;\n"
         "\t\t\tif (isp->look.rolloff <= 0) isp->look.rolloff = 0.90f;\n"
         "\t\t\tif (still_af_ms > 400) still_af_ms = 400;\n"
         "\t\t\t/* Single-frame daylight fast path can safely use zero-copy buffer handoff even with cam_merge=1 */\n"
         "\t\t\tif (s->still_fast && !s->hdr) s->still_no_copy = true;\n"
         "\t\t\tif (s->render_queue == NULL) {\n"
         "\t\t\t\ts->render_queue = dispatch_queue_create(\"hakios-camera-render\",\n"
         "\t\t\t\t    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT,\n"
         "\t\t\t\t    QOS_CLASS_USER_INTERACTIVE, 0));\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tif (f38.iris_fix && s->iris_movie) {\n"
         "\t\t\t/* Keep sensor streaming continuously in stills/preview mode to avoid Live Photo PTS gaps */\n"
         "\t\t\ts->still_preview = true;\n"
         "\t\t\ts->still_keep = true;\n"
         "\t\t}\n"
         "\t\tif (f38.pro_isp || f38.antiband_hz != 0 || f38.scurve || f38.iris_fix) {\n"
         "\t\t\tsay(\"f38 ISP/LivePhoto: pro_isp=%d antiband=%dHz scurve=%d iris_fix=%d (sensor %u)\",\n"
         "\t\t\t    f38.pro_isp ? 1 : 0, f38.antiband_hz, f38.scurve ? 1 : 0, f38.iris_fix ? 1 : 0, sid);\n"
         "\t\t}\n"
         "\t}\n"
         "\ts->still_max_ms = (uint32_t)(still_max_ms > 0 ? (still_max_ms > 100 ? 100 : still_max_ms) : 0);\n"
         "\ts->still_af_ms = (uint32_t)(still_af_ms > 0 ? (still_af_ms > 3000 ? 3000 : still_af_ms) : 0);"),

        ("load_tuning_pro_fallback",
         "\t} else {\n"
         "\t\tsay(\"no colour tuning for the %s (%s): no colour matrix, no lens shading\", names[sensor], path);\n"
         "\t\tisp_set_ccm(isp, (const float[9]){ 1, 0, 0, 0, 1, 0, 0, 0, 1 });\n"
         "\t\tisp->lsc.on = false;\n"
         "\t}",
         "\t} else {\n"
         "\t\tsay(\"no colour tuning for the %s (%s): %s\", names[sensor], path,\n"
         "\t\t    isp->pro_isp ? \"using f38 sensor-calibrated CCM\" : \"no colour matrix, no lens shading\");\n"
         "\t\tif (isp->pro_isp) {\n"
         "\t\t\tfloat sc[9];\n"
         "\t\t\tisp->pro_sensor = sensor;\n"
         "\t\t\tcam_pro_ccm_for_sensor(sensor, 5000.0f, 1.0f, sc);\n"
         "\t\t\tisp_set_ccm(isp, sc);\n"
         "\t\t} else {\n"
         "\t\t\tisp_set_ccm(isp, (const float[9]){ 1, 0, 0, 0, 1, 0, 0, 0, 1 });\n"
         "\t\t}\n"
         "\t\tisp->lsc.on = false;\n"
         "\t}"),

        ("worker_pro_fast_settle_and_adaptive_merge",
         "\t\tbool stills_frame = f->mode == FRAME_MODE_STILLS;\n"
         "\t\tbool settled = !stills_frame || s->mode_frames > s->still_settle ||\n"
         "\t\t    (s->still_long && s->mode_frames >= 2 &&\n"
         "\t\t     (!isp.asked || (f->exposure_lines == isp.asked_lines && f->gain == isp.asked_gain)));\n"
         "\n"
         "\t\tisp_measure(&isp, f, raw, &st);",
         "\t\tbool stills_frame = f->mode == FRAME_MODE_STILLS;\n"
         "\t\tif (s->pro_isp && f->gain_unity > 0) {\n"
         "\t\t\tisp.pro_gain = (float)f->gain / (float)f->gain_unity;\n"
         "\t\t\tisp.pro_sensor = f->sensor;\n"
         "\t\t}\n"
         "\t\tisp_measure(&isp, f, raw, &st);\n"
         "\t\tbool settled = !stills_frame || s->mode_frames > s->still_settle ||\n"
         "\t\t    (s->pro_isp && s->mode_frames >= 1 && st.mean[1] >= 48.0 && st.mean[1] <= 460.0) ||\n"
         "\t\t    (s->still_long && s->mode_frames >= 2 &&\n"
         "\t\t     (!isp.asked || (f->exposure_lines == isp.asked_lines && f->gain == isp.asked_gain)));"),

        ("worker_pro_af_and_daylight_single_frame",
         "\t\t\t{\n"
         "\t\t\t\tbool af_wait = s->still_af && (af.state != AF_WATCH || af.hold > 0);\n"
         "\t\t\t\tif (still && (s->stills_wanted == 0 || (stills_frame && !settled) || af_wait ||\n"
         "\t\t\t\t    (!stills_frame && s->still_ok && !s->recording && !s->iris_movie && s->still_wait_ms > 0 &&\n"
         "\t\t\t\t     now_ms() - s->stills_asked_at < (uint64_t)s->still_wait_ms))) {\n"
         "\t\t\t\t\tcontinue;\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t\tif (still && (s->hdr || s->merge) && stills_frame) {",
         "\t\t\t{\n"
         "\t\t\t\tbool af_busy = s->pro_isp ? (af.state != AF_WATCH && af.state != AF_STEADY) : (af.state != AF_WATCH);\n"
         "\t\t\t\tbool af_wait = s->still_af && (af_busy || af.hold > 0);\n"
         "\t\t\t\tif (still && (s->stills_wanted == 0 || (stills_frame && !settled) || af_wait ||\n"
         "\t\t\t\t    (!stills_frame && s->still_ok && !s->recording && !s->iris_movie && s->still_wait_ms > 0 &&\n"
         "\t\t\t\t     now_ms() - s->stills_asked_at < (uint64_t)s->still_wait_ms))) {\n"
         "\t\t\t\t\tcontinue;\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t\t/* f38 pro_isp: adaptive daylight fast-path skips slow 3-frame RAW merge when gain < 2.5x */\n"
         "\t\t\tif (still && (s->hdr || (s->merge && (!s->pro_isp || isp.pro_gain >= 2.5f))) && stills_frame) {"),

        ("still_queue_qos",
         "\ts->still_queue = dispatch_queue_create(\"hakios-camera-still\", DISPATCH_QUEUE_SERIAL);",
         "\t{\n"
         "\t\tchar ba[4096] = \"\";\n"
         "\t\tsize_t bsz = sizeof(ba) - 1;\n"
         "\t\tstruct cam_f38_cfg f38;\n"
         "\t\tmemset(&f38, 0, sizeof(f38));\n"
         "\t\tif (sysctlbyname(\"kern.bootargs\", ba, &bsz, NULL, 0) == 0) {\n"
         "\t\t\tcam_f38_boot_parse(ba, &f38);\n"
         "\t\t}\n"
         "\t\ts->still_queue = dispatch_queue_create(\"hakios-camera-still\", f38.pro_isp ?\n"
         "\t\t    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0) :\n"
         "\t\t    DISPATCH_QUEUE_SERIAL);\n"
         "\t}"),
    ])


def patch_inject_media_c(ul_src: str) -> None:
    patch_file(ul_src, "inject_media.c", MARKER, [
        ("include_iris_fix",
         "#include <unistd.h>",
         "#include <unistd.h>\n#include \"camera_iris_fix.h\" " + MARKER),

        ("iris_fix_flag",
         "static bool audio_wanted;                       /* vayu_cam_rec_audio=1 or vayu_cam_iris=1 */",
         "static bool audio_wanted;                       /* vayu_cam_rec_audio=1 or vayu_cam_iris=1 */\n"
         "static bool iris_fix;                           /* vayu_cam_iris_fix=1 or vayu_f38=1 */"),

        ("audio_format_live_propagation",
         "\tfeed.node = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName(\"retain\"));",
         "\tfeed.node = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName(\"retain\"));\n"
         "\tif (iris_fix && feed.format != NULL) {\n"
         "\t\t/* f38 iris_fix: natively propagate 48 kHz 16-bit mono BWAudioFormat to BWIrisStagingNode */\n"
         "\t\tid out = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName(\"output\"));\n"
         "\t\tClass fmt_cls = objc_getClass(\"BWAudioFormat\");\n"
         "\t\tSEL fmt_sel = sel_registerName(\"formatWithAudioFormatDescription:\");\n"
         "\t\tif (out != nil && fmt_cls != Nil &&\n"
         "\t\t    ((BOOL (*)(Class, SEL, SEL))objc_msgSend)(fmt_cls, sel_registerName(\"respondsToSelector:\"), fmt_sel)) {\n"
         "\t\t\tid bw_fmt = ((id (*)(Class, SEL, CMAudioFormatDescriptionRef))objc_msgSend)(fmt_cls, fmt_sel, feed.format);\n"
         "\t\t\tif (bw_fmt != nil) {\n"
         "\t\t\t\tif (((BOOL (*)(id, SEL, SEL))objc_msgSend)(out, sel_registerName(\"respondsToSelector:\"),\n"
         "\t\t\t\t    sel_registerName(\"setFormat:\"))) {\n"
         "\t\t\t\t\t((void (*)(id, SEL, id))objc_msgSend)(out, sel_registerName(\"setFormat:\"), bw_fmt);\n"
         "\t\t\t\t}\n"
         "\t\t\t\tif (((BOOL (*)(id, SEL, SEL))objc_msgSend)(out, sel_registerName(\"respondsToSelector:\"),\n"
         "\t\t\t\t    sel_registerName(\"makeConfiguredFormatLive\"))) {\n"
         "\t\t\t\t\t((void (*)(id, SEL))objc_msgSend)(out, sel_registerName(\"makeConfiguredFormatLive\"));\n"
         "\t\t\t\t\tsay(\"hakios: mediaserverd: iris_fix: BWAudioSourceNode liveFormat propagated (48kHz s16 mono)\\n\");\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t}"),

        ("iris_ivar_writers",
         "static bool\n"
         "iris_int(id self, const char *name, int *out)",
         "static bool\n"
         "iris_set_byte(id self, const char *name, bool val)\n"
         "{\n"
         "\tfor (Class cls = object_getClass(self); cls != Nil; cls = class_getSuperclass(cls)) {\n"
         "\t\tIvar iv = class_getInstanceVariable(cls, name);\n"
         "\t\tif (iv != NULL) {\n"
         "\t\t\t*(bool *)((char *)self + ivar_getOffset(iv)) = val;\n"
         "\t\t\treturn true;\n"
         "\t\t}\n"
         "\t}\n"
         "\treturn false;\n"
         "}\n"
         "\n"
         "static bool\n"
         "iris_set_quad(id self, const char *name, int64_t val)\n"
         "{\n"
         "\tfor (Class cls = object_getClass(self); cls != Nil; cls = class_getSuperclass(cls)) {\n"
         "\t\tIvar iv = class_getInstanceVariable(cls, name);\n"
         "\t\tif (iv != NULL) {\n"
         "\t\t\t*(int64_t *)((char *)self + ivar_getOffset(iv)) = val;\n"
         "\t\t\treturn true;\n"
         "\t\t}\n"
         "\t}\n"
         "\treturn false;\n"
         "}\n"
         "\n"
         "static bool\n"
         "iris_int(id self, const char *name, int *out)"),

        ("iris_enqueue_recovery",
         "\tint result = ((int (*)(id, SEL, id))original_iris_enqueue)(self, selector, request);\n"
         "\tstatic unsigned said;\n"
         "\tbool valve = false, finishing = false, draining = false, audio = false;\n"
         "\tint64_t opener = -1, settings = -1;\n"
         "\tid settings_object;\n"
         "\n"
         "\tif (result == 0 && said >= 8) {\n"
         "\t\treturn result;\n"
         "\t}\n"
         "\tsaid++;\n"
         "\tsettings_object = request != NULL ? ((id (*)(id, SEL))objc_msgSend)(request, sel_registerName(\"settings\")) : nil;\n"
         "\tif (settings_object != nil) {\n"
         "\t\tsettings = ((int64_t (*)(id, SEL))objc_msgSend)(settings_object, sel_registerName(\"settingsID\"));\n"
         "\t}\n"
         "\t(void)iris_byte(self, \"_valveOpen\", &valve);\n"
         "\t(void)iris_byte(self, \"_finishingAllEnqueuedRequests\", &finishing);\n"
         "\t(void)iris_byte(self, \"_valveDraining\", &draining);\n"
         "\t(void)iris_byte(self, \"_emittedFirstAudio\", &audio);\n"
         "\t(void)iris_quad(self, \"_valveOpenerSettingsID\", &opener);",
         "\tint result = ((int (*)(id, SEL, id))original_iris_enqueue)(self, selector, request);\n"
         "\tstatic unsigned said;\n"
         "\tbool valve = false, finishing = false, draining = false, audio = false;\n"
         "\tint64_t opener = -1, settings = -1;\n"
         "\tid settings_object;\n"
         "\n"
         "\tsettings_object = request != NULL ? ((id (*)(id, SEL))objc_msgSend)(request, sel_registerName(\"settings\")) : nil;\n"
         "\tif (settings_object != nil) {\n"
         "\t\tsettings = ((int64_t (*)(id, SEL))objc_msgSend)(settings_object, sel_registerName(\"settingsID\"));\n"
         "\t}\n"
         "\t/* f38 iris_fix: native BWIrisStagingNode valve/opener recovery state machine */\n"
         "\tfor (int attempt = 0; iris_fix && result != 0 && attempt < 2; attempt++) {\n"
         "\t\tstruct iris_staging_snapshot snap;\n"
         "\t\tenum iris_enqueue_action act;\n"
         "\t\tmemset(&snap, 0, sizeof(snap));\n"
         "\t\t(void)iris_byte(self, \"_valveOpen\", &snap.valve_open);\n"
         "\t\t(void)iris_byte(self, \"_finishingAllEnqueuedRequests\", &snap.finishing);\n"
         "\t\t(void)iris_byte(self, \"_valveDraining\", &snap.draining);\n"
         "\t\t(void)iris_byte(self, \"_emittedFirstAudio\", &snap.emitted_first_audio);\n"
         "\t\t(void)iris_quad(self, \"_valveOpenerSettingsID\", &snap.opener_id);\n"
         "\t\tact = iris_fix_enqueue_decision(&snap, settings, result, attempt);\n"
         "\t\tif (act == IRIS_ACT_OPEN_VALVE_AND_RETRY) {\n"
         "\t\t\tint orc = original_iris_open_valve != NULL ?\n"
         "\t\t\t    ((int (*)(id, SEL, id))original_iris_open_valve)(self, sel_registerName(\"openValveWithIrisRequest:\"), request) : -1;\n"
         "\t\t\tsay(\"hakios: mediaserverd: iris_fix: valve was shut for sid=%lld -> openValve rc=%d, retrying enqueue\\n\",\n"
         "\t\t\t    (long long)settings, orc);\n"
         "\t\t\tresult = ((int (*)(id, SEL, id))original_iris_enqueue)(self, selector, request);\n"
         "\t\t} else if (act == IRIS_ACT_CLEAR_DRAIN_AND_RETRY) {\n"
         "\t\t\tif (((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName(\"respondsToSelector:\"),\n"
         "\t\t\t    sel_registerName(\"closeValve\"))) {\n"
         "\t\t\t\t((void (*)(id, SEL))objc_msgSend)(self, sel_registerName(\"closeValve\"));\n"
         "\t\t\t}\n"
         "\t\t\t(void)iris_set_byte(self, \"_valveDraining\", false);\n"
         "\t\t\tint orc = original_iris_open_valve != NULL ?\n"
         "\t\t\t    ((int (*)(id, SEL, id))original_iris_open_valve)(self, sel_registerName(\"openValveWithIrisRequest:\"), request) : -1;\n"
         "\t\t\tsay(\"hakios: mediaserverd: iris_fix: cleared stuck drain for sid=%lld -> openValve rc=%d, retrying enqueue\\n\",\n"
         "\t\t\t    (long long)settings, orc);\n"
         "\t\t\tresult = ((int (*)(id, SEL, id))original_iris_enqueue)(self, selector, request);\n"
         "\t\t} else if (act == IRIS_ACT_SYNC_OPENER_AND_RETRY) {\n"
         "\t\t\t(void)iris_set_quad(self, \"_valveOpenerSettingsID\", settings);\n"
         "\t\t\tsay(\"hakios: mediaserverd: iris_fix: synced stale opener %lld -> %lld, retrying enqueue\\n\",\n"
         "\t\t\t    (long long)snap.opener_id, (long long)settings);\n"
         "\t\t\tresult = ((int (*)(id, SEL, id))original_iris_enqueue)(self, selector, request);\n"
         "\t\t} else {\n"
         "\t\t\tbreak;\n"
         "\t\t}\n"
         "\t}\n"
         "\tif (result == 0 && said >= 8) {\n"
         "\t\treturn result;\n"
         "\t}\n"
         "\tsaid++;\n"
         "\t(void)iris_byte(self, \"_valveOpen\", &valve);\n"
         "\t(void)iris_byte(self, \"_finishingAllEnqueuedRequests\", &finishing);\n"
         "\t(void)iris_byte(self, \"_valveDraining\", &draining);\n"
         "\t(void)iris_byte(self, \"_emittedFirstAudio\", &audio);\n"
         "\t(void)iris_quad(self, \"_valveOpenerSettingsID\", &opener);"),

        ("vcphevc_multithread",
         "static void\n"
         "register_hevc_encoder(void)\n"
         "{\n"
         "\tvoid *codec = dlopen(\"/System/Library/VideoCodecs/VCPHEVC.videocodec\", RTLD_NOW | RTLD_LOCAL);",
         "static void\n"
         "register_hevc_encoder(void)\n"
         "{\n"
         "\tif (iris_fix) {\n"
         "\t\t/* f38 iris_fix: set VCPHEVC multi-threading prefs BEFORE loading codec so 3s Live Photo .MOV encodes fast */\n"
         "\t\tCFPreferencesSetAppValue(CFSTR(\"threading\"), CFSTR(\"auto\"), CFSTR(\"com.apple.VideoProcessing\"));\n"
         "\t\tCFPreferencesSetAppValue(CFSTR(\"max-threads\"), CFSTR(\"6\"), CFSTR(\"com.apple.VideoProcessing\"));\n"
         "\t\tCFPreferencesAppSynchronize(CFSTR(\"com.apple.VideoProcessing\"));\n"
         "\t}\n"
         "\tvoid *codec = dlopen(\"/System/Library/VideoCodecs/VCPHEVC.videocodec\", RTLD_NOW | RTLD_LOCAL);"),

        ("still_output_format_and_movie_codec",
         "static int\n"
         "still_output_format(id self, SEL selector)\n"
         "{\n"
         "\tint fmt = original_still_output_format != NULL ?\n"
         "\t    ((int (*)(id, SEL))original_still_output_format)(self, selector) : 0;\n"
         "\tstatic int said;\n"
         "\tif (photo_format < 0) return fmt;\n"
         "\tif (__sync_bool_compare_and_swap(&said, 0, 1)) {\n"
         "\t\tsay(\"hakios: mediaserverd: photo outputFormat %d -> %d (vayu_cam_photo_format=)\\n\", fmt, photo_format);\n"
         "\t}\n"
         "\treturn photo_format;\n"
         "}",
         "static IMP original_movie_video_settings;\n"
         "\n"
         "/* f38 iris_fix: rewrite 'avc1' -> 'hvc1' in Live Photo / movie recording settings (only VCPHEVC is registered) */\n"
         "static id\n"
         "movie_rec_video_settings(id self, SEL selector)\n"
         "{\n"
         "\tid dict = original_movie_video_settings != NULL ?\n"
         "\t    ((id (*)(id, SEL))original_movie_video_settings)(self, selector) : nil;\n"
         "\tstatic bool said;\n"
         "\tif (!iris_fix || dict == nil || CFGetTypeID((CFTypeRef)dict) != CFDictionaryGetTypeID()) {\n"
         "\t\treturn dict;\n"
         "\t}\n"
         "\tCFTypeRef codec = CFDictionaryGetValue((CFDictionaryRef)dict, CFSTR(\"AVVideoCodecKey\"));\n"
         "\tif (codec != NULL && CFGetTypeID(codec) == CFStringGetTypeID()) {\n"
         "\t\tchar cstr[32] = \"\";\n"
         "\t\tif (CFStringGetCString((CFStringRef)codec, cstr, sizeof(cstr), kCFStringEncodingUTF8) &&\n"
         "\t\t    iris_fix_should_rewrite_codec_str(cstr)) {\n"
         "\t\t\tCFMutableDictionaryRef copy = CFDictionaryCreateMutableCopy(kCFAllocatorDefault, 0, (CFDictionaryRef)dict);\n"
         "\t\t\tif (copy != NULL) {\n"
         "\t\t\t\tCFDictionarySetValue(copy, CFSTR(\"AVVideoCodecKey\"), CFSTR(\"hvc1\"));\n"
         "\t\t\t\tif (!said) {\n"
         "\t\t\t\t\tsaid = true;\n"
         "\t\t\t\t\tsay(\"hakios: mediaserverd: iris_fix: movie videoSettings codec avc1 -> hvc1 (VCPHEVC)\\n\");\n"
         "\t\t\t\t}\n"
         "\t\t\t\treturn ((id (*)(id, SEL))objc_msgSend)((id)copy, sel_registerName(\"autorelease\"));\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t}\n"
         "\treturn dict;\n"
         "}\n"
         "\n"
         "static int\n"
         "still_output_format(id self, SEL selector)\n"
         "{\n"
         "\tint fmt = original_still_output_format != NULL ?\n"
         "\t    ((int (*)(id, SEL))original_still_output_format)(self, selector) : 0;\n"
         "\tint movie_mode = 0, resolved;\n"
         "\tstatic int said;\n"
         "\tif (iris_fix && self != nil &&\n"
         "\t    ((BOOL (*)(id, SEL, SEL))objc_msgSend)(self, sel_registerName(\"respondsToSelector:\"),\n"
         "\t    sel_registerName(\"movieMode\"))) {\n"
         "\t\tmovie_mode = ((int (*)(id, SEL))objc_msgSend)(self, sel_registerName(\"movieMode\"));\n"
         "\t}\n"
         "\tresolved = iris_fix_still_format(fmt, photo_format, movie_mode, iris_fix);\n"
         "\tif (photo_format < 0) return fmt;\n"
         "\tif (__sync_bool_compare_and_swap(&said, 0, 1)) {\n"
         "\t\tsay(\"hakios: mediaserverd: photo outputFormat %d -> %d (movieMode=%d, iris_fix=%d)\\n\",\n"
         "\t\t    fmt, resolved, movie_mode, iris_fix ? 1 : 0);\n"
         "\t}\n"
         "\treturn resolved;\n"
         "}"),

        ("replacements_add_movie_video_settings",
         "\t{ \"FigCaptureStillImageSettings\", \"outputFileType\", 0, (IMP)still_output_file_type, &original_still_output_file_type, true,\n"
         "\t  false, false, false },\n"
         "};",
         "\t{ \"FigCaptureStillImageSettings\", \"outputFileType\", 0, (IMP)still_output_file_type, &original_still_output_file_type, true,\n"
         "\t  false, false, false },\n"
         "\t{ \"FigCaptureMovieFileRecordingSettings\", \"videoSettings\", 0, (IMP)movie_rec_video_settings, &original_movie_video_settings, true,\n"
         "\t  false, false, false },\n"
         "};"),

        ("init_parse_iris_fix",
         "\t\taudio_wanted = audio_capture || strstr(arguments, \"vayu_cam_iris=1\") != NULL ||\n"
         "\t\t    ((f15v || strstr(arguments, \"vayu_cam_f15=1\") != NULL) && strstr(arguments, \"vayu_cam_iris=0\") == NULL);",
         "\t\tiris_fix = iris_fix_parse_bootargs(arguments);\n"
         "\t\taudio_wanted = audio_capture || iris_fix || strstr(arguments, \"vayu_cam_iris=1\") != NULL ||\n"
         "\t\t    ((f15v || strstr(arguments, \"vayu_cam_f15=1\") != NULL) && strstr(arguments, \"vayu_cam_iris=0\") == NULL);\n"
         "\t\tif (iris_fix) {\n"
         "\t\t\taudio_silence = true;\n"
         "\t\t\tsay(\"hakios: mediaserverd: Live Photo fixes active (vayu_cam_iris_fix=1)\\n\");\n"
         "\t\t}"),
    ])


def main() -> int:
    ap = argparse.ArgumentParser(description="Apply HakiOS f38 n02 ISP + Live Photo patches (idempotent)")
    ap.add_argument("--ul-src", default=DEFAULT_UL_SRC, help="Path to userland/src directory")
    args = ap.parse_args()

    ul_src = os.path.abspath(args.ul_src)
    if not os.path.isdir(ul_src):
        print(f"ERROR: userland/src directory not found: {ul_src}", file=sys.stderr)
        return 1

    install_header(ul_src, "camera_isp_pro.h")
    install_header(ul_src, "camera_iris_fix.h")
    patch_camera_isp_h(ul_src)
    patch_camera_isp_c(ul_src)
    patch_camera_isp_gcam_c(ul_src)
    patch_camera_device_c(ul_src)
    patch_inject_media_c(ul_src)
    print("DONE: n02_i16_isp_livephoto applied cleanly.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
