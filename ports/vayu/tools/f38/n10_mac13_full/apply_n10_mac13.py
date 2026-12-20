#!/usr/bin/env python3
"""
apply_n10_mac13.py -- Idempotent f38 flagship patcher for macOS 13.4 HakiOS on POCO X3 Pro (vayu, SM8150).

Strict invariants:
  - Every new feature is strictly opt-in behind default-off (=0) boot-args:
    master umbrella `vayu_mac_f38=1` + individual flags (explicit `=0` overrides umbrella).
  - PMIC writes (`vayu_chg_enable=1`) are NEVER auto-enabled by `vayu_mac_f38=1`; the umbrella only
    arms the protective `vayu_chg_sdp_cap=1` (500 mA cap on pure SDP ports).
  - Never touches partition layout `sda35@3686399` or any UFS/APFS volume geometry.
  - Idempotent: running twice produces byte-identical output and exits 0.
  - Brace-balance checked on every C/C++/ObjC file modified.

Supports both flat kernel directory layout (e.g. copy of `ctx/mac13_k/`) and full XNU tree layout
(`bsd/dev/`, `bsd/sys/`, `iokit/Kernel/`).
"""
import argparse
import os
import shutil
import sys

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
DEFAULT_AWDL_SRC = "/home/vlad/brawl2/f38-work/ctx/i16_k"
DEFAULT_GPU_FAIR_SRC = "/home/vlad/brawl2/f38-work/ctx/i16_f31_f37/vayu_gpu_fair.h"


def resolve_kpath(kdir, subdir, filename):
    """Resolve a kernel file in either XNU tree layout or flat mac13_k layout."""
    tree_path = os.path.join(kdir, subdir, filename)
    if os.path.exists(tree_path):
        return tree_path
    flat_path = os.path.join(kdir, filename)
    if os.path.exists(flat_path):
        return flat_path
    # For new files to be created: pick tree subdir if it exists, else flat
    if os.path.isdir(os.path.join(kdir, subdir)):
        return tree_path
    return flat_path


def patch_file(path, edits, check_only=False, check_braces=True):
    """Apply list of (label, marker, old, new) edits idempotently."""
    with open(path, "r", encoding="utf-8") as f:
        orig = f.read()
    cur = orig
    applied = 0
    skipped = 0
    for label, marker, old, new in edits:
        assert marker in new, f"{path} [{label}]: bug in patcher: marker not in replacement!"
        if marker in cur:
            skipped += 1
            continue
        cnt = cur.count(old)
        if cnt != 1:
            raise RuntimeError(f"{path} [{label}]: expected 1 anchor match, got {cnt}")
        assert "3686399" not in new and "sda35" not in new, f"{label}: forbidden layout touch"
        nxt = cur.replace(old, new, 1)
        if check_braces:
            b_old = cur.count("{") - cur.count("}")
            b_new = nxt.count("{") - nxt.count("}")
            if b_old != b_new:
                raise RuntimeError(f"{path} [{label}]: brace imbalance {b_old} -> {b_new}")
        cur = nxt
        applied += 1
    if cur != orig and not check_only:
        with open(path, "w", encoding="utf-8") as f:
            f.write(cur)
    status = "DRY-OK" if check_only else ("PATCHED" if applied else "SKIP(idempotent)")
    print(f"  [{status}] {os.path.basename(path)}: +{applied} edit(s), {skipped} already present")
    return applied


def copy_if_changed(src, dst, transform=None, check_only=False):
    with open(src, "r", encoding="utf-8") as f:
        body = f.read()
    if transform is not None:
        body = transform(body)
    if os.path.exists(dst):
        with open(dst, "r", encoding="utf-8") as f:
            if f.read() == body:
                print(f"  [SKIP(idempotent)] {os.path.basename(dst)} (identical)")
                return 0
    if not check_only:
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        with open(dst, "w", encoding="utf-8") as f:
            f.write(body)
    print(f"  [{'DRY-COPY' if check_only else 'INSTALLED'}] {os.path.basename(dst)}")
    return 1


# ================================================================================================
# 1. USB self-heal (f37b) -> vayu_usbnet.h, vayu_usbnet.c, vayu_usbnet_ecm.c
# ================================================================================================
def patch_usb(kdir, check_only):
    print("[1/6] USB self-heal (f37b) ...")
    p_h = resolve_kpath(kdir, "bsd/sys", "vayu_usbnet.h")
    patch_file(p_h, [
        ("usb_h_stable_decls",
         "vayu_usbnet_ecm_is_configured(void);",
         "uint32_t vayu_usbnet_level(void);       /* 1, 2 or 3: the boot-arg's level */",
         "uint32_t vayu_usbnet_level(void);       /* 1, 2 or 3: the boot-arg's level */\n"
         "bool vayu_usbnet_stable(void);          /* f38: vayu_usb_stable=1 / vayu_mac_f38=1 */\n"
         "bool vayu_usbnet_ecm_is_configured(void);\n"
         "void vayu_usbnet_ecm_quiesce_soft(void);"),
    ], check_only)

    p_ecm = resolve_kpath(kdir, "bsd/dev", "vayu_usbnet_ecm.c")
    patch_file(p_ecm, [
        ("ecm_cfg_ok_var",
         "static bool usbnet_configured_ok;",
         "static bool ep0_configured;",
         "static bool ep0_configured;\n"
         "static bool usbnet_configured_ok;"),
        ("ecm_ep0_end_safe",
         "/* f38: never ENDTRANSFER(rsc=0) under vayu_usb_stable */",
         "\tvayu_usbnet_ep_cmd((unsigned int)ep0_active, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |\n"
         "\t    USB_DEPCMD_PARAM(ep0_rsc), 0, 0, 0);\n"
         "\tdelay(100);",
         "\t/* f38: never ENDTRANSFER(rsc=0) under vayu_usb_stable */\n"
         "\tif (!vayu_usbnet_stable() || ep0_rsc != 0) {\n"
         "\t\tvayu_usbnet_ep_cmd((unsigned int)ep0_active, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC |\n"
         "\t\t    USB_DEPCMD_PARAM(ep0_rsc), 0, 0, 0);\n"
         "\t\tdelay(vayu_usbnet_stable() ? 1000 : 100);\n"
         "\t}"),
        ("ecm_set_config_track",
         "usbnet_configured_ok = usbnet_configured();",
         "\t\t\tep0_configured = usbnet_configured();\n"
         "\t\t\tif (!ep0_configured) {\n"
         "\t\t\t\tep0_stall();    /* (the host sees the failure: no configured link over dead endpoints) */\n"
         "\t\t\t\treturn;\n"
         "\t\t\t}",
         "\t\t\tusbnet_configured_ok = usbnet_configured();\n"
         "\t\t\tep0_configured = usbnet_configured_ok;\n"
         "\t\t\tif (!ep0_configured) {\n"
         "\t\t\t\tep0_stall();    /* (the host sees the failure: no configured link over dead endpoints) */\n"
         "\t\t\t\treturn;\n"
         "\t\t\t}"),
        ("ecm_unconfig_clear",
         "ep0_configured = false;\n\t\t\tusbnet_configured_ok = false;",
         "\t\t\tusbnet_data_stop();\n"
         "\t\t\tep0_configured = false;\n"
         "\t\t\tprintf(\"vayu-usbnet: unconfigured\\n\");",
         "\t\t\tusbnet_data_stop();\n"
         "\t\t\tep0_configured = false;\n"
         "\t\t\tusbnet_configured_ok = false;\n"
         "\t\t\tprintf(\"vayu-usbnet: unconfigured\\n\");"),
        ("ecm_setup_done_hook",
         "vayu_usbnet_setup_done();",
         "\t\tep0_setup();\n"
         "\t\treturn;",
         "\t\tvayu_usbnet_setup_done();\n"
         "\t\tep0_setup();\n"
         "\t\treturn;"),
        ("ecm_reset_and_quiesce_soft",
         "vayu_usbnet_ecm_quiesce_soft(void)",
         "void\nvayu_usbnet_ecm_disconnect(void)\n{\n"
         "\tusbnet_data_abandon();\n"
         "\tncm_state_reset();\n"
         "\tep0_configured = false;",
         "void\nvayu_usbnet_ecm_quiesce_soft(void)\n{\n"
         "\tusbnet_data_stop();\n"
         "\tep0_end();\n"
         "\tncm_state_reset();\n"
         "\tep0_configured = false;\n"
         "\tusbnet_configured_ok = false;\n"
         "\tep0_alt = 0;\n"
         "\tusbnet_suspended = false;\n"
         "\tusbnet_backoff = 0;\n"
         "\tep0_length = 0;\n"
         "\tep0_wlength = 0;\n"
         "\tep0_state = EP0_ARMED;\n"
         "\tep0_active = -1;\n"
         "}\n\n"
         "void\nvayu_usbnet_ecm_disconnect(void)\n{\n"
         "\tif (vayu_usbnet_stable()) {\n"
         "\t\tusbnet_data_stop();\n"
         "\t} else {\n"
         "\t\tusbnet_data_abandon();\n"
         "\t}\n"
         "\tncm_state_reset();\n"
         "\tep0_configured = false;\n"
         "\tusbnet_configured_ok = false;"),
        ("ecm_reset_clear_ok",
         "ep0_configured = false;\n\tusbnet_configured_ok = false;\n\tep0_alt = 0;\n\tusbnet_suspended = false;       /* (a reset",
         "\tep0_configured = false;\n"
         "\tep0_alt = 0;\n"
         "\tusbnet_suspended = false;       /* (a reset",
         "\tep0_configured = false;\n"
         "\tusbnet_configured_ok = false;\n"
         "\tep0_alt = 0;\n"
         "\tusbnet_suspended = false;       /* (a reset"),
        ("ecm_is_configured_export",
         "vayu_usbnet_ecm_is_configured(void)",
         "void\nvayu_usbnet_ecm_counters(void)",
         "bool\nvayu_usbnet_ecm_is_configured(void)\n{\n"
         "\treturn ep0_configured && usbnet_configured_ok;\n"
         "}\n\n"
         "void\nvayu_usbnet_ecm_counters(void)"),
    ], check_only)

    p_usb = resolve_kpath(kdir, "bsd/dev", "vayu_usbnet.c")
    patch_file(p_usb, [
        ("usb_f38_defs_and_vbus",
         "/* f38: vayu_usb_stable=1 + VBUS-gated unplugged poll + auto CSFTRST recovery */",
         "static uint32_t usb_level;              /* vayu_usbnet=: what the thread was started for */",
         "/* f38: vayu_usb_stable=1 + VBUS-gated unplugged poll + auto CSFTRST recovery */\n"
         "#define GUCTL1_TX_IPGAP_LINECHECK_DIS   (1u << 28)\n"
         "#define DCFG_LPMCAP                     (1u << 22)\n"
         "#define DCTL_HIRDTHRES_MASK             (0x1fu << 24)\n"
         "#define DCTL_LPM_NYET_THRES_MASK        (0xfu << 20)\n"
         "#define DCTL_U1U2_MASK                  ((1u << 9) | (1u << 10) | (1u << 11) | (1u << 12))\n"
         "#define USB_RECOVERY_GRACE_MS           3000u\n"
         "#define USB_RECOVERY_MAX_MS             16000u\n"
         "#define USB_RECOVERY_DETACH_MS          300u\n"
         "#define USB_RECOVERY_MAX_TRIES          5u\n"
         "#define USB_THREAD_PRI_STABLE           92\n\n"
         "extern bool hakios_spmi_peek(uint16_t id, uint8_t reg, uint8_t *value);\n\n"
         "static uint32_t usb_level;              /* vayu_usbnet=: what the thread was started for */\n"
         "static uint32_t usb_idle_ms = 5;\n"
         "static uint32_t usb_unplugged_ms;\n"
         "static uint32_t usb_stable;\n"
         "static bool usb_was_addressed;\n"
         "static bool usb_recovery_armed;\n"
         "static uint64_t usb_recovery_deadline;\n"
         "static uint32_t usb_recovery_wait_ms;\n"
         "static uint32_t usb_recovery_tries;\n"
         "static uint32_t usb_recoveries_total;\n"
         "static uint32_t ep0_setup_rsc;\n"
         "static bool ep0_setup_active;\n\n"
         "bool\nvayu_usbnet_stable(void)\n{\n\treturn usb_stable != 0;\n}\n\n"
         "static bool\nusb_vbus_present(void)\n{\n"
         "\tstatic uint64_t next_check = 0;\n"
         "\tstatic bool cached = true;\n"
         "\tuint64_t now = mach_absolute_time();\n"
         "\tif (now < next_check) {\n"
         "\t\treturn cached;\n"
         "\t}\n"
         "\tclock_interval_to_deadline(1000, NSEC_PER_MSEC, &next_check);\n"
         "\tuint8_t usbin = 0;\n"
         "\tif (hakios_spmi_peek(0x213, 0x10, &usbin)) {\n"
         "\t\tcached = (usbin & 0x10) != 0;\n"
         "\t} else {\n"
         "\t\tcached = true;\n"
         "\t}\n"
         "\treturn cached;\n"
         "}"),
        ("usb_ep_cmd_susphy_quirk",
         "/* f38: SM8150 dis_u2_susphy + dis_enblslpm quirk */",
         "\tif (saved != 0) {\n"
         "\t\tvayu_usbnet_wr(GUSB2PHYCFG0, cfg);\n"
         "\t}",
         "\tif (saved != 0) {\n"
         "\t\tvayu_usbnet_wr(GUSB2PHYCFG0, cfg);\n"
         "\t\tif (usb_stable != 0) {\n"
         "\t\t\t/* f38: SM8150 dis_u2_susphy + dis_enblslpm quirk */\n"
         "\t\t\tsaved = 0;\n"
         "\t\t}\n"
         "\t}"),
        ("usb_setup_arm_safe",
         "vayu_usbnet_setup_done(void)",
         "void\nvayu_usbnet_setup_arm(void)\n{\n"
         "\tuint64_t trb = vayu_usbnet_dma_pa(USB_DMA_EP0_TRB);\n\n"
         "\tvayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_SETUP), 8,\n"
         "\t    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_CONTROL_SETUP));\n"
         "\tif (vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_STARTTRANSFER, (uint32_t)(trb >> 32), (uint32_t)trb, 0) != 0) {\n"
         "\t\tprintf(\"vayu-usbnet: ep0: the SETUP transfer cannot be started\\n\");\n"
         "\t}\n"
         "}",
         "void\nvayu_usbnet_setup_done(void)\n{\n"
         "\tep0_setup_active = false;\n"
         "\tif (usb_stable != 0) {\n"
         "\t\tep0_setup_rsc = 0;\n"
         "\t}\n"
         "}\n\n"
         "void\nvayu_usbnet_setup_arm(void)\n{\n"
         "\tuint64_t trb = vayu_usbnet_dma_pa(USB_DMA_EP0_TRB);\n"
         "\tif (usb_stable != 0) {\n"
         "\t\tint error = 0;\n"
         "\t\tif (ep0_setup_active) {\n"
         "\t\t\tstruct vayu_usbnet_trb *entry = (struct vayu_usbnet_trb *)vayu_usbnet_dma_va(USB_DMA_EP0_TRB);\n"
         "\t\t\tvayu_usbnet_inval((vm_offset_t)entry, sizeof(*entry));\n"
         "\t\t\tif ((entry->ctrl & USB_TRB_HWO) != 0 && ((entry->ctrl >> 4) & 0x3f) == USB_TRBCTL_CONTROL_SETUP) {\n"
         "\t\t\t\treturn;\n"
         "\t\t\t}\n"
         "\t\t\tep0_setup_active = false;\n"
         "\t\t\tep0_setup_rsc = 0;\n"
         "\t\t}\n"
         "\t\tfor (unsigned int attempt = 0; attempt < 5; attempt++) {\n"
         "\t\t\tuint32_t rsc = 0;\n"
         "\t\t\tvayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_SETUP), 8,\n"
         "\t\t\t    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_CONTROL_SETUP));\n"
         "\t\t\terror = vayu_usbnet_ep_cmd_rsc(USB_EP_EP0OUT, USB_DEPCMD_STARTTRANSFER, (uint32_t)(trb >> 32), (uint32_t)trb, 0, &rsc);\n"
         "\t\t\tif (error == 0) {\n"
         "\t\t\t\tep0_setup_rsc = rsc;\n"
         "\t\t\t\tep0_setup_active = true;\n"
         "\t\t\t\treturn;\n"
         "\t\t\t}\n"
         "\t\t\tif (ep0_setup_rsc != 0) {\n"
         "\t\t\t\tvayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_ENDTRANSFER | USB_DEPCMD_FORCERM | USB_DEPCMD_CMDIOC | USB_DEPCMD_PARAM(ep0_setup_rsc), 0, 0, 0);\n"
         "\t\t\t\tep0_setup_rsc = 0;\n"
         "\t\t\t\tdelay(1000);\n"
         "\t\t\t} else {\n"
         "\t\t\t\tdelay(500);\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tprintf(\"vayu-usbnet: ep0: SETUP STARTTRANSFER failed (%d); core recovery armed\\n\", error);\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tvayu_usbnet_trb(USB_DMA_EP0_TRB, vayu_usbnet_dma_pa(USB_DMA_EP0_SETUP), 8,\n"
         "\t    USB_TRB_HWO | USB_TRB_LST | USB_TRB_ISP_IMI | USB_TRB_IOC | USB_TRB_TYPE(USB_TRBCTL_CONTROL_SETUP));\n"
         "\tif (vayu_usbnet_ep_cmd(USB_EP_EP0OUT, USB_DEPCMD_STARTTRANSFER, (uint32_t)(trb >> 32), (uint32_t)trb, 0) != 0) {\n"
         "\t\tprintf(\"vayu-usbnet: ep0: the SETUP transfer cannot be started\\n\");\n"
         "\t}\n"
         "}"),
        ("usb_dwc3_take_quirks_and_recovery",
         "static bool\ndwc3_take_internal(bool is_recovery)",
         "static bool\ndwc3_take(void)\n{\n"
         "\tuint32_t gctl, dcfg;",
         "static bool\ndwc3_take_internal(bool is_recovery)\n{\n"
         "\tuint32_t gctl, dcfg, dctl;\n\t(void)is_recovery;"),
        ("usb_dwc3_take_detach_and_quirks",
         "/* (3) device mode; f38: SM8150 GUCTL1 + LPM + DCTL quirks */",
         "\t/* (3) device mode; GCTL, GUSB2PHYCFG0 and GUSB3PIPECTL0 otherwise as UEFI left them */\n"
         "\tgctl = rd(dwc3, GCTL);\n"
         "\tif ((gctl & GCTL_PRTCAP_MASK) != GCTL_PRTCAP_DEVICE) {\n"
         "\t\treg_write_logged(\"GCTL\", GCTL, (gctl & ~GCTL_PRTCAP_MASK) | GCTL_PRTCAP_DEVICE);\n"
         "\t}",
         "\tif (is_recovery) {\n"
         "\t\tdelay_for_interval(USB_RECOVERY_DETACH_MS, NSEC_PER_MSEC);\n"
         "\t\tusb_event_at = 0;\n"
         "\t\tusb_link_state = 0xffffffffu;\n"
         "\t}\n"
         "\t/* (3) device mode; f38: SM8150 GUCTL1 + LPM + DCTL quirks */\n"
         "\tgctl = rd(dwc3, GCTL);\n"
         "\tif ((gctl & GCTL_PRTCAP_MASK) != GCTL_PRTCAP_DEVICE) {\n"
         "\t\treg_write_logged(\"GCTL\", GCTL, (gctl & ~GCTL_PRTCAP_MASK) | GCTL_PRTCAP_DEVICE);\n"
         "\t}\n"
         "\tif (usb_stable != 0) {\n"
         "\t\tuint32_t phycfg = rd(dwc3, GUSB2PHYCFG0);\n"
         "\t\tuint32_t guctl1 = rd(dwc3, GUCTL1);\n"
         "\t\tif ((phycfg & (GUSB2PHYCFG_SUSPHY | GUSB2PHYCFG_ENBLSLPM)) != 0) {\n"
         "\t\t\treg_write_logged(\"GUSB2PHYCFG0\", GUSB2PHYCFG0, phycfg & ~(GUSB2PHYCFG_SUSPHY | GUSB2PHYCFG_ENBLSLPM));\n"
         "\t\t}\n"
         "\t\tif ((guctl1 & GUCTL1_TX_IPGAP_LINECHECK_DIS) == 0) {\n"
         "\t\t\treg_write_logged(\"GUCTL1\", GUCTL1, guctl1 | GUCTL1_TX_IPGAP_LINECHECK_DIS);\n"
         "\t\t}\n"
         "\t}"),
        ("usb_dwc3_dcfg_dctl_recovery_poll",
         "static void\nusb_recovery_poll(void)",
         "\t/* (5) high speed, address 0 (gadget.c:2165, the run_stop's DCFG) */\n"
         "\tdcfg = rd(dwc3, DCFG) & ~(DCFG_SPEED_MASK | DCFG_DEVADDR_MASK);\n"
         "\treg_write_logged(\"DCFG\", DCFG, dcfg);\n\n"
         "\t/* (6) the endpoints */\n"
         "\tif (!dwc3_endpoints()) {\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\t/* the loader's FIFOs (GTXFIFOSIZ(0) is ep0's): used as they are, not resized */\n"
         "\tprintf(\"vayu-usbnet: GTXFIFOSIZ 1 %08x, 2 %08x%s\\n\", rd(dwc3, GTXFIFOSIZ(1)), rd(dwc3, GTXFIFOSIZ(2)),\n"
         "\t    rd(dwc3, GTXFIFOSIZ(1)) != 0 && rd(dwc3, GTXFIFOSIZ(2)) != 0 ? \"\" :\n"
         "\t    \": NOT ALLOCATED, the notify and bulk IN endpoints will not move\");\n\n"
         "\t/* (7) one SETUP TRB waiting (ep0.c: dwc3_ep0_out_start) */\n"
         "\tvayu_usbnet_setup_arm();\n\n"
         "\t/* (8) the events the loop wants (core.h:405-416) */\n"
         "\treg_write_logged(\"DEVTEN\", DEVTEN, DEVTEN_DISCONNECT | DEVTEN_USBRST | DEVTEN_CONNECTDONE | DEVTEN_ULSTCNG);\n\n"
         "\t/* (9) and run (gadget.c:2185) */\n"
         "\treg_write_logged(\"DCTL\", DCTL, rd(dwc3, DCTL) | DCTL_RUN_STOP);\n"
         "\tif (!wait_bits(DSTS, DSTS_DEVCTRLHLT, false, 100)) {\n"
         "\t\tprintf(\"vayu-usbnet: DSTS.DEVCTRLHLT does not clear: the controller does not run\\n\");\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: running as a USB device (ECM), waiting for the host\\n\");\n"
         "\treturn true;\n"
         "}",
         "\t/* (5) high speed, address 0 (gadget.c:2165, the run_stop's DCFG) */\n"
         "\tdcfg = rd(dwc3, DCFG) & ~(DCFG_SPEED_MASK | DCFG_DEVADDR_MASK);\n"
         "\tif (usb_stable != 0) {\n"
         "\t\tdcfg &= ~DCFG_LPMCAP;\n"
         "\t}\n"
         "\treg_write_logged(\"DCFG\", DCFG, dcfg);\n\n"
         "\t/* (6) the endpoints */\n"
         "\tif (!dwc3_endpoints()) {\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: GTXFIFOSIZ 1 %08x, 2 %08x%s\\n\", rd(dwc3, GTXFIFOSIZ(1)), rd(dwc3, GTXFIFOSIZ(2)),\n"
         "\t    rd(dwc3, GTXFIFOSIZ(1)) != 0 && rd(dwc3, GTXFIFOSIZ(2)) != 0 ? \"\" :\n"
         "\t    \": NOT ALLOCATED, the notify and bulk IN endpoints will not move\");\n\n"
         "\t/* (7) one SETUP TRB waiting (ep0.c: dwc3_ep0_out_start) */\n"
         "\tep0_setup_active = false;\n"
         "\tep0_setup_rsc = 0;\n"
         "\tvayu_usbnet_setup_arm();\n\n"
         "\t/* (8) the events the loop wants (core.h:405-416) */\n"
         "\treg_write_logged(\"DEVTEN\", DEVTEN, DEVTEN_DISCONNECT | DEVTEN_USBRST | DEVTEN_CONNECTDONE | DEVTEN_ULSTCNG);\n\n"
         "\t/* (9) and run (gadget.c:2185) */\n"
         "\tdctl = rd(dwc3, DCTL);\n"
         "\tif (usb_stable != 0) {\n"
         "\t\tdctl &= ~(DCTL_HIRDTHRES_MASK | DCTL_LPM_NYET_THRES_MASK | DCTL_U1U2_MASK);\n"
         "\t}\n"
         "\treg_write_logged(\"DCTL\", DCTL, dctl | DCTL_RUN_STOP);\n"
         "\tif (!wait_bits(DSTS, DSTS_DEVCTRLHLT, false, 100)) {\n"
         "\t\tprintf(\"vayu-usbnet: DSTS.DEVCTRLHLT does not clear: the controller does not run\\n\");\n"
         "\t\treturn false;\n"
         "\t}\n"
         "\tprintf(\"vayu-usbnet: running as a USB device (ECM), waiting for the host\\n\");\n"
         "\treturn true;\n"
         "}\n\n"
         "static bool\ndwc3_take(void)\n{\n\treturn dwc3_take_internal(false);\n}\n\n"
         "static void\nusb_arm_recovery(void)\n{\n"
         "\tif (usb_stable == 0 || usb_recovery_armed) return;\n"
         "\tusb_recovery_armed = true;\n"
         "\tusb_recovery_tries = 0;\n"
         "\tusb_recovery_wait_ms = USB_RECOVERY_GRACE_MS;\n"
         "\tclock_interval_to_deadline(usb_recovery_wait_ms, NSEC_PER_MSEC, &usb_recovery_deadline);\n"
         "}\n\n"
         "static void\nusb_recovery_poll(void)\n{\n"
         "\tuint32_t dcfg, dctl, dsts;\n"
         "\tif (usb_stable == 0 || usb_quiesced) return;\n"
         "\tdcfg = rd(dwc3, DCFG);\n"
         "\tbool addressed = (dcfg & DCFG_DEVADDR_MASK) != 0;\n"
         "\tbool configured = vayu_usbnet_ecm_is_configured();\n"
         "\tif (addressed && configured) {\n"
         "\t\tusb_was_addressed = true;\n"
         "\t\tif (usb_recovery_armed) { usb_recovery_armed = false; usb_recovery_tries = 0; }\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tif (addressed && !configured) {\n"
         "\t\tusb_arm_recovery();\n"
         "\t}\n"
         "\tdctl = rd(dwc3, DCTL);\n"
         "\tdsts = rd(dwc3, DSTS);\n"
         "\tif ((dctl & DCTL_RUN_STOP) != 0 && (dsts & DSTS_DEVCTRLHLT) != 0) {\n"
         "\t\tusb_arm_recovery();\n"
         "\t}\n"
         "\tif (!usb_recovery_armed || mach_absolute_time() < usb_recovery_deadline) return;\n"
         "\tif (!usb_vbus_present()) { usb_recovery_armed = false; return; }\n"
         "\tif (usb_recovery_tries >= USB_RECOVERY_MAX_TRIES) {\n"
         "\t\tusb_recovery_armed = false;\n"
         "\t\tprintf(\"vayu-usbnet: recovery: no host after %u soft-resets (unplugged?); waiting quietly\\n\", USB_RECOVERY_MAX_TRIES);\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tusb_recovery_tries++;\n"
         "\tusb_recoveries_total++;\n"
         "\tprintf(\"vayu-usbnet: recovery #%u (try %u/%u): DEVADDR=%u cfg=%u for %u ms -> detach (%u ms) + CSFTRST\\n\",\n"
         "\t    usb_recoveries_total, usb_recovery_tries, USB_RECOVERY_MAX_TRIES,\n"
         "\t    (dcfg & DCFG_DEVADDR_MASK) >> 3, configured ? 1u : 0u, usb_recovery_wait_ms, USB_RECOVERY_DETACH_MS);\n"
         "\tvayu_usbnet_ecm_quiesce_soft();\n"
         "\t(void)dwc3_take_internal(true);\n"
         "\tif (usb_recovery_wait_ms < USB_RECOVERY_MAX_MS) {\n"
         "\t\tusb_recovery_wait_ms *= 2;\n"
         "\t\tif (usb_recovery_wait_ms > USB_RECOVERY_MAX_MS) usb_recovery_wait_ms = USB_RECOVERY_MAX_MS;\n"
         "\t}\n"
         "\tclock_interval_to_deadline(usb_recovery_wait_ms, NSEC_PER_MSEC, &usb_recovery_deadline);\n"
         "}"),
        ("usb_event_one_arm",
         "if (usb_stable != 0 && usb_was_addressed)",
         "\t\tcase 0:\n"
         "\t\t\tprintf(\"vayu-usbnet: the host is gone (disconnect)\\n\");\n"
         "\t\t\tvayu_usbnet_ecm_disconnect();\n"
         "\t\t\tbreak;\n"
         "\t\tcase 1:\n"
         "\t\t\tprintf(\"vayu-usbnet: USB reset\\n\");\n"
         "\t\t\tvayu_usbnet_wr(USB_DCFG, vayu_usbnet_rd(USB_DCFG) & ~DCFG_DEVADDR_MASK);\n"
         "\t\t\tvayu_usbnet_ecm_reset();\n"
         "\t\t\tbreak;",
         "\t\tcase 0:\n"
         "\t\t\tprintf(\"vayu-usbnet: the host is gone (disconnect)\\n\");\n"
         "\t\t\tvayu_usbnet_ecm_disconnect();\n"
         "\t\t\tif (usb_stable != 0 && usb_was_addressed) {\n"
         "\t\t\t\tusb_arm_recovery();\n"
         "\t\t\t}\n"
         "\t\t\tbreak;\n"
         "\t\tcase 1:\n"
         "\t\t\tprintf(\"vayu-usbnet: USB reset\\n\");\n"
         "\t\t\tvayu_usbnet_wr(USB_DCFG, vayu_usbnet_rd(USB_DCFG) & ~DCFG_DEVADDR_MASK);\n"
         "\t\t\tvayu_usbnet_ecm_reset();\n"
         "\t\t\tusb_arm_recovery();\n"
         "\t\t\tbreak;"),
        ("usb_event_loop_vbus_gate",
         "\t\tusb_recovery_poll();",
         "\t\tinterval = (count != 0 || quiet < 1000) ? 1 : 5;\n"
         "\t\t/* (vayu_usb_recover=1: what should be running and is not, once a pass) */\n"
         "\t\tvayu_usbnet_ecm_tick();",
         "\t\tinterval = (count != 0 || quiet < 1000 || (usb_stable != 0 && usb_recovery_armed)) ? 1 : usb_idle_ms;\n"
         "\t\tif (count == 0 && quiet >= 1000 && usb_unplugged_ms > interval && !usb_recovery_armed && !usb_vbus_present()) {\n"
         "\t\t\tinterval = usb_unplugged_ms;\n"
         "\t\t}\n"
         "\t\tvayu_usbnet_ecm_tick();\n"
         "\t\tusb_recovery_poll();"),
        ("usb_init_parse_f38",
         "PE_parse_boot_argn(\"vayu_usb_unplugged_ms\"",
         "\tusb_level = level;\n"
         "\tif (kernel_thread_start(vayu_usbnet_thread, (void *)(uintptr_t)level, &thread) != KERN_SUCCESS) {",
         "\tusb_level = level;\n"
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\tusb_stable = 1;\n"
         "\t\t\tusb_idle_ms = 5;\n"
         "\t\t\tusb_unplugged_ms = 200;\n"
         "\t\t}\n"
         "\t\tPE_parse_boot_argn(\"vayu_usb_stable\", &usb_stable, sizeof(usb_stable));\n"
         "\t\tPE_parse_boot_argn(\"vayu_usb_idle_ms\", &usb_idle_ms, sizeof(usb_idle_ms));\n"
         "\t\tif (usb_idle_ms < 5) usb_idle_ms = 5;\n"
         "\t\tif (usb_idle_ms > 200) usb_idle_ms = 200;\n"
         "\t\tPE_parse_boot_argn(\"vayu_usb_unplugged_ms\", &usb_unplugged_ms, sizeof(usb_unplugged_ms));\n"
         "\t\tif (usb_unplugged_ms > 500) usb_unplugged_ms = 500;\n"
         "\t}\n"
         "\tif (usb_stable != 0) {\n"
         "\t\tprintf(\"vayu-usbnet: vayu_usb_stable=1 (f38: SM8150 quirks, safe EP0, idle=%ums, unplugged=%ums, auto CSFTRST)\\n\",\n"
         "\t\t    usb_idle_ms, usb_unplugged_ms);\n"
         "\t}\n"
         "\tif ((usb_stable != 0 ?\n"
         "\t    kernel_thread_start_priority(vayu_usbnet_thread, (void *)(uintptr_t)level, USB_THREAD_PRI_STABLE, &thread) :\n"
         "\t    kernel_thread_start(vayu_usbnet_thread, (void *)(uintptr_t)level, &thread)) != KERN_SUCCESS) {"),
    ], check_only)


# ================================================================================================
# 2. Power / Thermal (f37b) -> vayu_cpufreq.h/.c, vayu_display_power.c, vayu_pas.h/.c,
#                              hakios.battery.c, vayu_adreno.c
# ================================================================================================
def patch_power_thermal(kdir, check_only):
    print("[2/6] Power / Thermal (f37b) ...")
    p_cf_h = resolve_kpath(kdir, "bsd/sys", "vayu_cpufreq.h")
    patch_file(p_cf_h, [
        ("cpufreq_h_display_decls",
         "vayu_cpufreq_display_is_off(void);",
         "void vayu_cpufreq_quiesce(void);        /* on the way back to the loader: the row the firmware had left */",
         "void vayu_cpufreq_quiesce(void);        /* on the way back to the loader: the row the firmware had left */\n"
         "void vayu_cpufreq_display(bool on);\n"
         "bool vayu_cpufreq_display_is_off(void);"),
    ], check_only)

    p_dp = resolve_kpath(kdir, "bsd/dev", "vayu_display_power.c")
    patch_file(p_dp, [
        ("dp_cpufreq_notify",
         "extern void vayu_cpufreq_display(bool on);",
         "extern bool (*hakios_display_power)(bool on);    /* vayu_wled.c's (vayu_wled=2), for wake_on_touch */",
         "extern bool (*hakios_display_power)(bool on);    /* vayu_wled.c's (vayu_wled=2), for wake_on_touch */\n"
         "extern void vayu_cpufreq_display(bool on);"),
        ("dp_state_call",
         "vayu_cpufreq_display(on);",
         "\tlck_mtx_unlock(&display_power_lock);\n}\n\n/* Before the backlight is lit",
         "\tlck_mtx_unlock(&display_power_lock);\n"
         "\tvayu_cpufreq_display(on);\n}\n\n/* Before the backlight is lit"),
        ("dp_wake_call",
         "vayu_cpufreq_display(true);\n\t/* (woken)",
         "\tos_atomic_store(&display_off, false, release);\n"
         "\tlck_mtx_unlock(&display_power_lock);\n}\n\n/*",
         "\tos_atomic_store(&display_off, false, release);\n"
         "\tlck_mtx_unlock(&display_power_lock);\n"
         "\tvayu_cpufreq_display(true);\n\t/* (woken) */\n}\n\n/*"),
    ], check_only)

    p_cf = resolve_kpath(kdir, "bsd/dev", "vayu_cpufreq.c")
    patch_file(p_cf, [
        ("cf_l3_struct_and_hyst",
         "static uint32_t gL3Hyst;",
         "static struct {\n"
         "\tvm_offset_t base;\n"
         "\tuint32_t was, top;\n"
         "\tuint32_t written;                       /* the row thermal_apply() last wrote */\n"
         "\tbool wrote;\n"
         "} l3_raised;",
         "static struct {\n"
         "\tvm_offset_t base;\n"
         "\tuint32_t was, top, rest;\n"
         "\tuint32_t written;                       /* the row thermal_apply() last wrote */\n"
         "\tbool wrote;\n"
         "\tuint32_t pending_row;\n"
         "\tuint64_t pending_since_ns;\n"
         "\tbool pending_valid;\n"
         "} l3_raised;\n\n"
         "#define VAYU_L3_UP_HYST_MS 500u\n"
         "static uint32_t gL3Hyst;\n"
         "static bool gL3HystRead;\n\n"
         "static void\nl3_hyst_configure(void)\n{\n"
         "\tuint32_t v = 0, f38 = 0;\n"
         "\tif (gL3HystRead) return;\n"
         "\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) v = 1;\n"
         "\t(void)PE_parse_boot_argn(\"vayu_l3_hyst\", &v, sizeof(v));\n"
         "\tgL3Hyst = v;\n"
         "\tgL3HystRead = true;\n"
         "\tif (gL3Hyst != 0) {\n"
         "\t\ttell(\"cpufreq: vayu: L3 hysteresis on: down at once, up after %u ms (vayu_l3_hyst=1)\\n\", VAYU_L3_UP_HYST_MS);\n"
         "\t}\n"
         "}\n\n"
         "static bool\nl3_should_write(uint32_t row)\n{\n"
         "\tuint64_t now_n;\n"
         "\tif (l3_raised.base == 0) return false;\n"
         "\tl3_hyst_configure();\n"
         "\tif (row == l3_raised.written) { l3_raised.pending_valid = false; return false; }\n"
         "\tif (gL3Hyst != 0 && row == l3_raised.top) {\n"
         "\t\tabsolutetime_to_nanoseconds(mach_absolute_time(), &now_n);\n"
         "\t\tif (!l3_raised.pending_valid || l3_raised.pending_row != row) {\n"
         "\t\t\tl3_raised.pending_row = row;\n"
         "\t\t\tl3_raised.pending_since_ns = now_n;\n"
         "\t\t\tl3_raised.pending_valid = true;\n"
         "\t\t\treturn false;\n"
         "\t\t}\n"
         "\t\tif (now_n - l3_raised.pending_since_ns < (uint64_t)VAYU_L3_UP_HYST_MS * NSEC_PER_MSEC) return false;\n"
         "\t}\n"
         "\tl3_raised.wrote = true;\n"
         "\t*(volatile uint32_t *)(l3_raised.base + OSM_PERF_STATE) = row;\n"
         "\t__asm__ volatile (\"dsb sy\" ::: \"memory\");\n"
         "\tl3_raised.written = row;\n"
         "\tl3_raised.pending_valid = false;\n"
         "\treturn true;\n"
         "}"),
        ("cf_l3_low",
         "vayu_l3_low=1: idle/rest row",
         "\tl3_raised.base = base;\n"
         "\tl3_raised.was = state;\n"
         "\tl3_raised.top = top.index;",
         "\tl3_hyst_configure();\n"
         "\tuint32_t l3_low = 0, f38_l3 = 0, l3_rest = state;\n"
         "\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38_l3, sizeof(f38_l3)) && f38_l3 != 0) l3_low = 1;\n"
         "\tPE_parse_boot_argn(\"vayu_l3_low\", &l3_low, sizeof(l3_low));\n"
         "\tif (l3_low != 0) {\n"
         "\t\tuint32_t l3_row[3], l3_khz[3];\n"
         "\t\tthermal_rows(base, rows, true, &top, l3_row, l3_khz);\n"
         "\t\tl3_rest = l3_row[2];\n"
         "\t\ttell(\"cpufreq: vayu: L3: vayu_l3_low=1: idle/rest row %u (%u MHz) instead of boot row %u (%u MHz)\\n\",\n"
         "\t\t    l3_rest, l3_khz[2] / 1000, state, now.khz / 1000);\n"
         "\t}\n"
         "\tl3_raised.base = base;\n"
         "\tl3_raised.was = state;\n"
         "\tl3_raised.rest = l3_rest;\n"
         "\tl3_raised.top = top.index;"),
        ("cf_ddr_dyn_struct",
         "} ddr_dyn;",
         "#define VAYU_CMD_DB_PHYS        0x85f20000UL    /* mainline sm8150.dtsi; boot-arg vayu_cmd_db */",
         "#define VAYU_CMD_DB_PHYS        0x85f20000UL    /* mainline sm8150.dtsi; boot-arg vayu_cmd_db */\n\n"
         "static struct {\n"
         "\tbool ready;\n"
         "\tvm_offset_t tcs;\n"
         "\tuint32_t mc0, sh0, acv;\n"
         "\tuint32_t active_vote, off_vote, current_vote;\n"
         "} ddr_dyn;"),
        ("cf_ddr_dyn_apply",
         "static void\nddr_apply_vote(uint32_t target)",
         "\ttell(\"cpufreq: vayu: ddr: bandwidth vote %u on MC0/SH0 + ACV 0x8: %s\\n\", vote, done ? \"done\" : \"NO ANSWER\");\n"
         "\ttell(\"cpufreq: vayu: ddr: CMD_STATUS %#x %#x %#x\\n\", status[0], status[1], status[2]);\n}",
         "\ttell(\"cpufreq: vayu: ddr: bandwidth vote %u on MC0/SH0 + ACV 0x8: %s\\n\", vote, done ? \"done\" : \"NO ANSWER\");\n"
         "\ttell(\"cpufreq: vayu: ddr: CMD_STATUS %#x %#x %#x\\n\", status[0], status[1], status[2]);\n"
         "\tif (done) {\n"
         "\t\tuint32_t off_vote = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) off_vote = 4096;\n"
         "\t\tPE_parse_boot_argn(\"vayu_ddr_off_vote\", &off_vote, sizeof(off_vote));\n"
         "\t\tif (off_vote > 0 && off_vote < vote) {\n"
         "\t\t\tddr_dyn.tcs = tcs; ddr_dyn.mc0 = mc0; ddr_dyn.sh0 = sh0; ddr_dyn.acv = acv;\n"
         "\t\t\tddr_dyn.active_vote = vote; ddr_dyn.off_vote = off_vote; ddr_dyn.current_vote = vote;\n"
         "\t\t\tddr_dyn.ready = true;\n"
         "\t\t\ttell(\"cpufreq: vayu: ddr: vayu_ddr_off_vote=%u armed (screen-off >=90s drops %u -> %u)\\n\", off_vote, vote, off_vote);\n"
         "\t\t}\n"
         "\t}\n}\n\n"
         "static void\nddr_apply_vote(uint32_t target)\n{\n"
         "\tuint32_t address[3], data[3], status[3] = { 0 };\n"
         "\tbool held, done;\n"
         "\tif (!ddr_dyn.ready || target == ddr_dyn.current_vote || target == 0 || target > 0x3fff) return;\n"
         "\taddress[0] = ddr_dyn.mc0; address[1] = ddr_dyn.sh0; address[2] = ddr_dyn.acv;\n"
         "\tdata[0] = BCM_VOTE(target, target); data[1] = BCM_VOTE(target, target); data[2] = BCM_VOTE(0, BCM_ACV_APPS);\n"
         "\theld = vayu_rsc_tcs_lock(\"cpufreq\");\n"
         "\tif (!held && vayu_rsc_tcs_gave_up()) return;\n"
         "\tdone = rpmh_vote(ddr_dyn.tcs, address, data, 3, status);\n"
         "\tif (held) vayu_rsc_tcs_unlock();\n"
         "\tif (done) {\n"
         "\t\tddr_dyn.current_vote = target;\n"
         "\t\ttell(\"cpufreq: vayu: ddr: dynamic vote -> %u\\n\", target);\n"
         "\t}\n}"),
        ("cf_gov_fields_and_display",
         "vayu_cpufreq_display_is_off(void)",
         "\tuint64_t idle_before[MAX_CPUS];\n"
         "\tuint64_t then;\n"
         "} governor;",
         "\tuint64_t idle_before[MAX_CPUS];\n"
         "\tuint64_t then;\n"
         "\tbool boost_fix;                         /* f38: cpufreq_touch_boost_fix=1 */\n"
         "\tvolatile bool display_off;\n"
         "\tvolatile uint64_t display_off_at;\n"
         "\tbool screen_hold;\n"
         "} governor;\n\n"
         "static uint64_t now_ns(void);\n\n"
         "void\nvayu_cpufreq_display(bool on)\n{\n"
         "\tif (!on && !governor.display_off) governor.display_off_at = now_ns();\n"
         "\tgovernor.display_off = !on;\n}\n\n"
         "bool\nvayu_cpufreq_display_is_off(void)\n{\n\treturn governor.display_off;\n}"),
        ("cf_eff_level_screen_hold",
         "if (thermal.sdp_hold || governor.screen_hold)",
         "\tif (thermal.sdp_hold) {\n"
         "\t\tlevel = 2;\n"
         "\t}",
         "\tif (thermal.sdp_hold || governor.screen_hold) {\n"
         "\t\tlevel = 2;\n"
         "\t}"),
        ("cf_touch_boost_fix",
         "/* f38: cpufreq_touch_boost_fix=1 compares real time, not 19.2 MHz ticks vs ns */",
         "\t\tif (governor.touch_boost != 0) {\n"
         "\t\t\tuint64_t idle = hakios_touch_idle_abs();\n"
         "\t\t\tuint64_t hold = (uint64_t)governor.touch_boost_ms * NSEC_PER_MSEC;\n\n"
         "\t\t\tboost = idle == 0 || idle < hold;\n"
         "\t\t}",
         "\t\tif (governor.touch_boost != 0) {\n"
         "\t\t\tuint64_t idle = hakios_touch_idle_abs();\n"
         "\t\t\tuint64_t hold = (uint64_t)governor.touch_boost_ms * NSEC_PER_MSEC;\n"
         "\t\t\t/* f38: cpufreq_touch_boost_fix=1 compares real time, not 19.2 MHz ticks vs ns */\n"
         "\t\t\tif (governor.boost_fix) {\n"
         "\t\t\t\tnanoseconds_to_absolutetime(hold, &hold);\n"
         "\t\t\t}\n"
         "\t\t\tboost = idle == 0 || idle < hold;\n"
         "\t\t}"),
        ("cf_l3_apply_hyst_rest",
         "row = level == 2 ? l3_raised.rest : l3_raised.top;",
         "\t\trow = level == 2 ? l3_raised.was : l3_raised.top;\n"
         "\t\tif (row != l3_raised.written) {\n"
         "\t\t\t*(volatile uint32_t *)(l3_raised.base + OSM_PERF_STATE) = row;\n"
         "\t\t\tl3_raised.written = row;\n"
         "\t\t\ttell(\"thermal: vayu: L3 -> row %u\\n\", row);\n"
         "\t\t}",
         "\t\trow = level == 2 ? l3_raised.rest : l3_raised.top;\n"
         "\t\tif (l3_should_write(row)) {\n"
         "\t\t\ttell(\"thermal: vayu: L3 -> row %u\\n\", row);\n"
         "\t\t}"),
        ("cf_thermal_thread_ddr_screen_off",
         "bool ddr_off = governor.screen_hold && now_ns() >= 90ULL * NSEC_PER_SEC;",
         "\t\t{\n"
         "\t\t\tuint32_t signature = applied_signature();",
         "\t\t{\n"
         "\t\t\tbool hold = governor.display_off && (now_ns() - governor.display_off_at >= 5000ULL * NSEC_PER_MSEC);\n"
         "\t\t\tif (hold != governor.screen_hold) {\n"
         "\t\t\t\tgovernor.screen_hold = hold;\n"
         "\t\t\t\ttell(\"cpufreq: vayu: screen off hold %s\\n\", hold ? \"ON\" : \"off\");\n"
         "\t\t\t}\n"
         "\t\t\tif (ddr_dyn.ready) {\n"
         "\t\t\t\tbool ddr_off = governor.screen_hold && now_ns() >= 90ULL * NSEC_PER_SEC;\n"
         "\t\t\t\tddr_apply_vote(ddr_off ? ddr_dyn.off_vote : ddr_dyn.active_vote);\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\t{\n"
         "\t\t\tuint32_t signature = applied_signature();"),
        ("cf_parse_boost_fix",
         "PE_parse_boot_argn(\"cpufreq_touch_boost_fix\"",
         "\tPE_parse_boot_argn(\"cpufreq_touch_boost\", &boost, sizeof(boost));\n"
         "\tPE_parse_boot_argn(\"cpufreq_touch_boost_ms\", &boost_ms, sizeof(boost_ms));",
         "\tPE_parse_boot_argn(\"cpufreq_touch_boost\", &boost, sizeof(boost));\n"
         "\tPE_parse_boot_argn(\"cpufreq_touch_boost_ms\", &boost_ms, sizeof(boost_ms));\n"
         "\t{\n"
         "\t\tuint32_t bfix = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) bfix = 1;\n"
         "\t\tPE_parse_boot_argn(\"cpufreq_touch_boost_fix\", &bfix, sizeof(bfix));\n"
         "\t\tgovernor.boost_fix = bfix != 0;\n"
         "\t}"),
    ], check_only)

    p_pas_h = resolve_kpath(kdir, "bsd/sys", "vayu_pas.h")
    patch_file(p_pas_h, [
        ("pas_h_tx_seq",
         "volatile uint32_t tx_seq;",
         "\tvolatile bool thread_wanted, thread_runs;\n};",
         "\tvolatile bool thread_wanted, thread_runs;\n\tvolatile uint32_t tx_seq;\n};"),
    ], check_only)

    p_pas = resolve_kpath(kdir, "bsd/dev", "vayu_pas.c")
    patch_file(p_pas, [
        ("pas_glink_tx_seq",
         "__atomic_add_fetch(&g->tx_seq, 1, __ATOMIC_RELEASE);",
         "\tvayu_smem_poke(g->descriptor + GLINK_OUR_HEAD, (head + padded) % g->ours_size);\n"
         "\tsettle();",
         "\tvayu_smem_poke(g->descriptor + GLINK_OUR_HEAD, (head + padded) % g->ours_size);\n"
         "\t__atomic_add_fetch(&g->tx_seq, 1, __ATOMIC_RELEASE);\n"
         "\tsettle();"),
        ("pas_glink_idle_backoff",
         "static int32_t glink_idle_ms_arg = -1;",
         "static void\nglink_thread(void *parameter, __unused wait_result_t result)\n{\n"
         "\tstruct vayu_glink *g = parameter;\n"
         "\tstruct smp2p last;\n"
         "\tbool gave_up = false;\n\n"
         "\tbzero(&last, sizeof(last));\n"
         "\ttheir_words(g->rp, &last);\n"
         "\twhile (g->thread_wanted) {\n"
         "\t\tsleep_us(1000);\n"
         "\t\tsmp2p_poll(g->rp, &last, &gave_up);\n"
         "\t\tfor (;;) {",
         "extern bool vayu_cpufreq_display_is_off(void);\n"
         "static int32_t glink_idle_ms_arg = -1;\n\n"
         "static void\nglink_thread(void *parameter, __unused wait_result_t result)\n{\n"
         "\tstruct vayu_glink *g = parameter;\n"
         "\tstruct smp2p last, prev;\n"
         "\tbool gave_up = false;\n"
         "\tuint32_t idle_passes = 0;\n"
         "\tuint32_t last_tx = __atomic_load_n(&g->tx_seq, __ATOMIC_ACQUIRE);\n\n"
         "\tif (glink_idle_ms_arg < 0) {\n"
         "\t\tuint32_t v = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) v = 10;\n"
         "\t\tPE_parse_boot_argn(\"vayu_glink_idle_ms\", &v, sizeof(v));\n"
         "\t\tif (v > 50) v = 50;\n"
         "\t\tglink_idle_ms_arg = (int32_t)v;\n"
         "\t}\n"
         "\tbzero(&last, sizeof(last));\n"
         "\ttheir_words(g->rp, &last);\n"
         "\twhile (g->thread_wanted) {\n"
         "\t\tuint32_t us = 1000;\n"
         "\t\tif (glink_idle_ms_arg > 1 && idle_passes >= 100 && now_us() >= 90ULL * 1000000ULL) {\n"
         "\t\t\tuint32_t ms = (uint32_t)glink_idle_ms_arg;\n"
         "\t\t\tif (vayu_cpufreq_display_is_off() && ms < 25) ms = 25;\n"
         "\t\t\tus = ms * 1000u;\n"
         "\t\t}\n"
         "\t\tsleep_us(us);\n"
         "\t\tprev = last;\n"
         "\t\tsmp2p_poll(g->rp, &last, &gave_up);\n"
         "\t\tbool active = (memcmp(&prev, &last, sizeof(last)) != 0);\n"
         "\t\tuint32_t cur_tx = __atomic_load_n(&g->tx_seq, __ATOMIC_ACQUIRE);\n"
         "\t\tif (cur_tx != last_tx) { last_tx = cur_tx; active = true; }\n"
         "\t\tfor (;;) {"),
        ("pas_glink_mark_active",
         "active = true;\n\t\t\tif (from->input != NULL) {",
         "\t\t\tif (packet == NULL) {\n"
         "\t\t\t\tbreak;\n"
         "\t\t\t}\n"
         "\t\t\tif (from->input != NULL) {",
         "\t\t\tif (packet == NULL) {\n"
         "\t\t\t\tbreak;\n"
         "\t\t\t}\n"
         "\t\t\tactive = true;\n"
         "\t\t\tif (from->input != NULL) {"),
        ("pas_glink_update_idle",
         "if (active) {\n\t\t\tidle_passes = 0;",
         "\t\tif (g->tick != NULL) {\n"
         "\t\t\tg->tick(g->tick_context);\n"
         "\t\t}\n"
         "\t}\n"
         "\tg->thread_runs = false;",
         "\t\tif (g->tick != NULL) {\n"
         "\t\t\tg->tick(g->tick_context);\n"
         "\t\t}\n"
         "\t\tif (active) {\n"
         "\t\t\tidle_passes = 0;\n"
         "\t\t} else if (idle_passes < 1000) {\n"
         "\t\t\tidle_passes++;\n"
         "\t\t}\n"
         "\t}\n"
         "\tg->thread_runs = false;"),
    ], check_only)

    # hakios.battery.c: fix dead/recursive vayu_chg_init() + add vayu_chg_sdp_cap=1 (500 mA cap on pure SDP)
    p_bat = resolve_kpath(kdir, "bsd/dev", "hakios.battery.c")
    patch_file(p_bat, [
        ("bat_chg_sdp_cap_field",
         "bool sdp_cap;",
         "\tint max_ma;                             /* vayu_chg_max_ma, clamped: 0 while the module is off */",
         "\tint max_ma;                             /* vayu_chg_max_ma, clamped: 0 while the module is off */\n"
         "\tbool sdp_cap;                           /* f38: vayu_chg_sdp_cap=1: cap pure SDP at 500 mA */"),
        ("bat_fix_recursive_chg_init",
         "/* f38: vayu_chg_init() moved out of chg_alarm_stage() to hakios_battery_init() */",
         "\tvayu_chg_init();                        /* vayu_chg_enable=1: the charger's input limit (default 0: nothing) */",
         "\t/* f38: vayu_chg_init() moved out of chg_alarm_stage() to hakios_battery_init() */"),
        ("bat_sdp_cap_poll",
         "/* f38: vayu_chg_sdp_cap=1 caps pure SDP (bit 0, no CDP/DCP) to 500 mA */",
         "\tif (icl < target) {\n"
         "\t\tif (!chg_put(CHG_USBIN_ID, CHG_USBIN_ICL_CFG, 0xff, target, \"the input limit\")) {\n"
         "\t\t\treturn;\n"
         "\t\t}\n"
         "\t}",
         "\t/* f38: vayu_chg_sdp_cap=1 caps pure SDP (bit 0, no CDP/DCP) to 500 mA */\n"
         "\t{\n"
         "\t\tuint8_t eff_target = target;\n"
         "\t\tbool is_pure_sdp = ((apsd & 0x01u) != 0) && ((apsd & 0x0cu) == 0);\n"
         "\t\tif (chg.sdp_cap && is_pure_sdp && eff_target > (500u / CHG_STEP_MA)) {\n"
         "\t\t\teff_target = (uint8_t)(500u / CHG_STEP_MA);\n"
         "\t\t}\n"
         "\t\tif (icl != eff_target && (icl < eff_target || (chg.sdp_cap && is_pure_sdp))) {\n"
         "\t\t\tif (!chg_put(CHG_USBIN_ID, CHG_USBIN_ICL_CFG, 0xff, eff_target, \"the input limit\")) {\n"
         "\t\t\t\treturn;\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t}"),
        ("bat_sdp_cap_init",
         "PE_parse_boot_argn(\"vayu_chg_sdp_cap\"",
         "\tchg.smb_temp = chg.conn_temp = -1;\n"
         "\tprintf(\"vayu-chg: vayu_chg_enable=1: the input limit raised to %u mA",
         "\t{\n"
         "\t\tuint32_t sc = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) sc = 1;\n"
         "\t\tPE_parse_boot_argn(\"vayu_chg_sdp_cap\", &sc, sizeof(sc));\n"
         "\t\tchg.sdp_cap = sc != 0;\n"
         "\t}\n"
         "\tchg.smb_temp = chg.conn_temp = -1;\n"
         "\tprintf(\"vayu-chg: vayu_chg_enable=1%s: the input limit raised to %u mA",),
        ("bat_sdp_cap_init_fmt",
         "chg.sdp_cap ? \" vayu_chg_sdp_cap=1\" : \"\",",
         "\t    \"safety timer, no GPIO, no flash\\n\", (uint32_t)chg.max_ma, chg.icl_uefi * CHG_STEP_MA,",
         "\t    \"safety timer, no GPIO, no flash\\n\", chg.sdp_cap ? \" vayu_chg_sdp_cap=1\" : \"\",\n"
         "\t    (uint32_t)chg.max_ma, chg.icl_uefi * CHG_STEP_MA,"),
        ("bat_wire_vayu_chg_init",
         "vayu_chg_init();                /* f38: safer USBIN-only charger",
         "\tcharge_init();                  /* vayu_chg_enable=1: the charger's own thread (nothing without it) */",
         "\t{\n"
         "\t\tuint32_t sc = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) sc = 1;\n"
         "\t\tPE_parse_boot_argn(\"vayu_chg_sdp_cap\", &sc, sizeof(sc));\n"
         "\t\tif (sc != 0) {\n"
         "\t\t\tvayu_chg_init();                /* f38: safer USBIN-only charger with SDP 500 mA cap & quiesce restore */\n"
         "\t\t} else {\n"
         "\t\t\tcharge_init();\n"
         "\t\t}\n"
         "\t}"),
    ], check_only)

    p_adr = resolve_kpath(kdir, "bsd/dev", "vayu_adreno.c")
    patch_file(p_adr, [
        ("adreno_f38_gpu_idle",
         "PE_parse_boot_argn(\"vayu_mac_f38\", &f38_idle",
         "\tPE_parse_boot_argn(\"vayu_gpu_idle\", &idle, sizeof(idle));",
         "\t{\n"
         "\t\tuint32_t f38_idle = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38_idle, sizeof(f38_idle)) && f38_idle != 0) idle = 1;\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_gpu_idle\", &idle, sizeof(idle));"),
    ], check_only)


# ================================================================================================
# 3. Wi-Fi roaming + AWDL (awdl0) + Bluetooth 0xfce9 -> legacy LE adv bridge
# ================================================================================================
def patch_wifi_bt(kdir, awdl_src, check_only):
    print("[3/6] Wi-Fi roaming + AWDL (awdl0) + Bluetooth 0xfce9 bridge ...")

    # Install vayu_wifi_awdl.h and vayu_wifi_awdl.c (adapted for mac13_k vayu_scan_tx_frame + vayu_mac_f38)
    copy_if_changed(
        os.path.join(awdl_src, "vayu_wifi_awdl.h"),
        resolve_kpath(kdir, "bsd/sys", "vayu_wifi_awdl.h"),
        check_only=check_only,
    )

    def adapt_awdl_c(src):
        src = src.replace(
            "vayu_scan_tx_frame_vdev(f80211, (uint32_t)(p - f80211), true, 0)",
            "vayu_scan_tx_frame(f80211, (uint32_t)(p - f80211), true)",
        )
        src = src.replace(
            'awdl.boot_checked = (PE_parse_boot_argn("vayu_wifi_awdl", &v, sizeof(v)) && v != 0) ? (int)v : 0;',
            'uint32_t f38 = 0;\n'
            '\t\tif (PE_parse_boot_argn("vayu_mac_f38", &f38, sizeof(f38)) && f38 != 0) v = 1;\n'
            '\t\t(void)PE_parse_boot_argn("vayu_wifi_awdl", &v, sizeof(v));\n'
            '\t\tawdl.boot_checked = v != 0 ? (int)v : 0;',
        )
        src = src.replace(
            'if (PE_parse_boot_argn("vayu_f37", &f37, sizeof(f37)) && f37 != 0) v = 1;',
            'if (PE_parse_boot_argn("vayu_mac_f38", &f37, sizeof(f37)) && f37 != 0) v = 1;',
        )
        return src

    copy_if_changed(
        os.path.join(awdl_src, "vayu_wifi_awdl.c"),
        resolve_kpath(kdir, "bsd/dev", "vayu_wifi_awdl.c"),
        transform=adapt_awdl_c,
        check_only=check_only,
    )

    # hakios.wlan.cpp: publish IO80211P2PInterface for awdl0 (macOS Finder AirDrop / sharingd)
    p_wlan = resolve_kpath(kdir, "iokit/Kernel", "hakios.wlan.cpp")
    patch_file(p_wlan, [
        ("wlan_awdl_decls",
         "extern \"C\" bool HakiosWLANAWDLStart",
         "extern \"C\" void HakiosEthernetStart(const char * interface, const uint8_t * address);",
         "extern \"C\" void HakiosEthernetStart(const char * interface, const uint8_t * address);\n"
         "extern \"C\" bool HakiosWLANAWDLStart(const char * interface, const uint8_t * address);\n"
         "extern \"C\" void HakiosWLANAWDLStop(void);"),
        ("wlan_awdl_impl",
         "class IO80211P2PInterface",
         "/* Once, when a wired interface exists (named enN, N one digit). */",
         "class IO80211P2PInterface : public IONetworkInterface\n{\n"
         "\tOSDeclareDefaultStructors(IO80211P2PInterface);\n};\n"
         "OSDefineMetaClassAndStructors(IO80211P2PInterface, IONetworkInterface);\n\n"
         "static IO80211P2PInterface * gAWDLIface;\n\n"
         "bool\nHakiosWLANAWDLStart(const char * interface, const uint8_t * address)\n{\n"
         "\tIOService * platform = IOService::getPlatform();\n"
         "\tIO80211P2PInterface * p2p;\n"
         "\tOSData * mac;\n"
         "\tOSNumber * number;\n"
         "\tif (gAWDLIface != NULL) return true;\n"
         "\tp2p = OSTypeAlloc(IO80211P2PInterface);\n"
         "\tif (platform == NULL || p2p == NULL || !p2p->init()) { OSSafeReleaseNULL(p2p); return false; }\n"
         "\tif (address != NULL && (mac = OSData::withBytes(address, 6)) != NULL) {\n"
         "\t\tp2p->setProperty(\"IOMACAddress\", mac); mac->release();\n"
         "\t}\n"
         "\tp2p->setProperty(\"IOInterfaceName\", interface);\n"
         "\tp2p->setProperty(\"BSD Name\", interface);\n"
         "\tp2p->setProperty(\"IOInterfaceNamePrefix\", \"awdl\");\n"
         "\tif ((number = OSNumber::withNumber(6ULL, 32)) != NULL) { p2p->setProperty(\"IOInterfaceType\", number); number->release(); }\n"
         "\tif ((number = OSNumber::withNumber(0ULL, 32)) != NULL) { p2p->setProperty(\"IOInterfaceUnit\", number); number->release(); }\n"
         "\tp2p->setProperty(\"IOBuiltin\", true);\n"
         "\tp2p->setProperty(\"IO80211InterfaceRole\", \"AWDL\");\n"
         "\tif (publish(p2p, platform, \"HakiosAWDL\") == NULL) return false;\n"
         "\tgAWDLIface = p2p;\n"
         "\tIOLog(\"HakiosWLAN: %s published (IO80211P2PInterface, role AWDL)\\n\", interface);\n"
         "\treturn true;\n"
         "}\n\n"
         "void\nHakiosWLANAWDLStop(void)\n{\n"
         "\tif (gAWDLIface != NULL) { gAWDLIface->terminate(); OSSafeReleaseNULL(gAWDLIface); }\n"
         "}\n\n"
         "/* Once, when a wired interface exists (named enN, N one digit). */"),
    ], check_only)

    # vayu_wifi_scan.h / .c
    p_sc_h = resolve_kpath(kdir, "bsd/sys", "vayu_wifi_scan.h")
    patch_file(p_sc_h, [
        ("scan_h_consec_fail",
         "vayu_scan_tx_consec_fail(void);",
         "void vayu_scan_tx_stats(uint32_t wmi_credits, uint32_t queued);\n\n#endif /* _SYS_VAYU_WIFI_SCAN_H_ */",
         "void vayu_scan_tx_stats(uint32_t wmi_credits, uint32_t queued);\n"
         "uint32_t vayu_scan_tx_consec_fail(void);\n"
         "void vayu_scan_tx_consec_fail_reset(void);\n\n#endif /* _SYS_VAYU_WIFI_SCAN_H_ */"),
    ], check_only)

    p_sc = resolve_kpath(kdir, "bsd/dev", "vayu_wifi_scan.c")
    patch_file(p_sc, [
        ("scan_c_awdl_inc",
         "#include <sys/vayu_wifi_awdl.h>",
         "#include <sys/vayu_wifi_scan.h>",
         "#include <sys/vayu_wifi_scan.h>\n#include <sys/vayu_wifi_awdl.h>"),
        ("scan_c_consec_vars",
         "static volatile uint32_t tx_consec_fail;",
         "static uint32_t tx_sent, tx_done, tx_fail;\nstatic uint32_t tx_status[8];",
         "static uint32_t tx_sent, tx_done, tx_fail;\n"
         "static volatile uint32_t tx_consec_fail;\n"
         "static bool scan_roam_fix;\n"
         "static uint32_t tx_status[8];\n"
         "extern void vayu_sta_note_tx_ok(void);"),
        ("scan_c_reset_roam_fix",
         "scan_roam_fix = (rf != 0);",
         "\tPE_parse_boot_argn(\"vayu_wifi_scan\", &mode, sizeof(mode));",
         "\tPE_parse_boot_argn(\"vayu_wifi_scan\", &mode, sizeof(mode));\n"
         "\t{\n"
         "\t\tuint32_t rf = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) rf = 1;\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_roam_fix\", &rf, sizeof(rf));\n"
         "\t\tscan_roam_fix = (rf != 0);\n"
         "\t\ttx_consec_fail = 0;\n"
         "\t}"),
        ("scan_c_awdl_rx_data",
         "vayu_awdl_rx_data(f, len, decap, hdr)",
         "\t} else {\n"
         "\t\tvayu_net_rx_80211(f, len, decap, hdr);\n"
         "\t}",
         "\t} else if (vayu_awdl_rx_data(f, len, decap, hdr) == 0) {\n"
         "\t\tvayu_net_rx_80211(f, len, decap, hdr);\n"
         "\t}"),
        ("scan_c_rx_reset_consec",
         "tx_consec_fail = 0;\n\t\thtt_in_ord",
         "\tif (p[0] == T2H_RX_IN_ORD_PADDR_IND && len >= 8 && sc.htt_va != 0 && sc.ring_n != 0) {\n"
         "\t\thtt_in_ord(p, len, true);\n"
         "\t\tsc.in_ord_parsed = true;\n"
         "\t}",
         "\tif (p[0] == T2H_RX_IN_ORD_PADDR_IND && len >= 8 && sc.htt_va != 0 && sc.ring_n != 0) {\n"
         "\t\ttx_consec_fail = 0;\n"
         "\t\thtt_in_ord(p, len, true);\n"
         "\t\tsc.in_ord_parsed = true;\n"
         "\t}"),
        ("scan_c_tx_compl_track",
         "vayu_scan_tx_consec_fail(void)",
         "\tif (st != 0) {\n"
         "\t\ttx_fail += n;\n"
         "\t\tif (tx_fail <= 4 && slog != NULL) {\n"
         "\t\t\tslog(\"vayu-wifi: W25 tx: ERROR %u completion(s) status %u\\n\", n, st);\n"
         "\t\t}\n"
         "\t}\n}",
         "\tif (st != 0) {\n"
         "\t\ttx_fail += n;\n"
         "\t\ttx_consec_fail += n;\n"
         "\t\tif (tx_fail <= 4 && slog != NULL) {\n"
         "\t\t\tslog(\"vayu-wifi: W25 tx: ERROR %u completion(s) status %u\\n\", n, st);\n"
         "\t\t}\n"
         "\t} else if (n != 0) {\n"
         "\t\ttx_consec_fail = 0;\n"
         "\t\tvayu_sta_note_tx_ok();\n"
         "\t}\n}\n\n"
         "uint32_t\nvayu_scan_tx_consec_fail(void)\n{\n\treturn tx_consec_fail;\n}\n\n"
         "void\nvayu_scan_tx_consec_fail_reset(void)\n{\n\ttx_consec_fail = 0;\n}"),
        ("scan_c_prune_stale",
         "pruned %u stale BSSID(s)",
         "\tlck_mtx_lock(&bss_lock);\n"
         "\tsc.started = sc.done = false;\n"
         "\tsc.done_event = sc.done_reason = 0;\n"
         "\tsc.frames = sc.beacons = sc.probe_resp = sc.bad = sc.other_mgmt = 0;\n"
         "\tsc.logged = 0;\n"
         "\tsc.scan_events = sc.foreign = 0;\n"
         "\tlck_mtx_unlock(&bss_lock);\n"
         "\tif (scan_start_send(o, freqs, n) != 0) {\n"
         "\t\treturn -1;\n"
         "\t}\n"
         "\tw = o->wait(scan_started, 2000);\n"
         "\tif (w > 0 && !sc.done) {\n"
         "\t\tw = o->wait(scan_done, SCAN_WAIT_MS);\n"
         "\t}\n"
         "\tif (w <= 0 && !sc.done) {\n"
         "\t\to->log(\"vayu-wifi: W25r scan: %s (started %u)\\n\", w < 0 ? \"stopped (CE stage abort)\" :\n"
         "\t\t    \"not completed in time\", sc.started ? 1 : 0);\n"
         "\t}\n"
         "\t(void)o->wait(NULL, 200);\n"
         "\to->log(\"vayu-wifi: W25r scan: done: %u beacons, %u unique BSSIDs, end %#x reason %u\\n\",\n"
         "\t    sc.beacons, sc.nbss, sc.done_event, sc.done_reason);\n"
         "\treturn sc.done && sc.done_event == SCAN_EV_COMPLETED ? 0 : -1;",
         "\tuint64_t scan_started_ms = scan_now_ms();\n"
         "\tlck_mtx_lock(&bss_lock);\n"
         "\tsc.started = sc.done = false;\n"
         "\tsc.done_event = sc.done_reason = 0;\n"
         "\tsc.frames = sc.beacons = sc.probe_resp = sc.bad = sc.other_mgmt = 0;\n"
         "\tsc.logged = 0;\n"
         "\tsc.scan_events = sc.foreign = 0;\n"
         "\tlck_mtx_unlock(&bss_lock);\n"
         "\tif (scan_start_send(o, freqs, n) != 0) {\n"
         "\t\treturn -1;\n"
         "\t}\n"
         "\tw = o->wait(scan_started, 2000);\n"
         "\tif (w > 0 && !sc.done) {\n"
         "\t\tw = o->wait(scan_done, SCAN_WAIT_MS);\n"
         "\t}\n"
         "\tif (w <= 0 && !sc.done) {\n"
         "\t\to->log(\"vayu-wifi: W25r scan: %s (started %u)\\n\", w < 0 ? \"stopped (CE stage abort)\" :\n"
         "\t\t    \"not completed in time\", sc.started ? 1 : 0);\n"
         "\t}\n"
         "\t(void)o->wait(NULL, 200);\n"
         "\tif (scan_roam_fix && sc.done && sc.done_event == SCAN_EV_COMPLETED) {\n"
         "\t\tuint32_t keep = 0, pruned = 0;\n"
         "\t\tlck_mtx_lock(&bss_lock);\n"
         "\t\tfor (i = 0; i < sc.nbss; i++) {\n"
         "\t\t\tif (sc.bss[i].seen_ms >= scan_started_ms) {\n"
         "\t\t\t\tif (keep != i) sc.bss[keep] = sc.bss[i];\n"
         "\t\t\t\tkeep++;\n"
         "\t\t\t} else {\n"
         "\t\t\t\tpruned++;\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tsc.nbss = keep;\n"
         "\t\tlck_mtx_unlock(&bss_lock);\n"
         "\t\tif (pruned != 0) o->log(\"vayu-wifi: W25r scan: pruned %u stale BSSID(s), %u fresh (roam_fix)\\n\", pruned, keep);\n"
         "\t}\n"
         "\to->log(\"vayu-wifi: W25r scan: done: %u beacons, %u unique BSSIDs, end %#x reason %u\\n\",\n"
         "\t    sc.beacons, sc.nbss, sc.done_event, sc.done_reason);\n"
         "\treturn sc.done && sc.done_event == SCAN_EV_COMPLETED ? 0 : -1;"),
    ], check_only)

    # vayu_wifi_wmi.c: AWDL WMI RX hook
    p_wmi = resolve_kpath(kdir, "bsd/dev", "vayu_wifi_wmi.c")
    patch_file(p_wmi, [
        ("wmi_awdl_inc",
         "#include <sys/vayu_wifi_awdl.h>",
         "#include <sys/vayu_wifi_wmi.h>",
         "#include <sys/vayu_wifi_wmi.h>\n#include <sys/vayu_wifi_awdl.h>"),
        ("wmi_awdl_rx",
         "vayu_awdl_wmi_rx(id, d + 4, len - 4)",
         "\tvayu_sta_wmi_rx(id, d + 4, len - 4);",
         "\tif (vayu_awdl_wmi_rx(id, d + 4, len - 4) != 0) {\n"
         "\t\twmi.other++;\n"
         "\t\treturn;\n"
         "\t}\n"
         "\tvayu_sta_wmi_rx(id, d + 4, len - 4);"),
    ], check_only)

    # vayu_wifi_htc_connect.c: idle poll step + AWDL hooks
    p_htcc = resolve_kpath(kdir, "bsd/dev", "vayu_wifi_htc_connect.c")
    patch_file(p_htcc, [
        ("htcc_awdl_inc",
         "#include <sys/vayu_wifi_awdl.h>",
         "#include <sys/vayu_wifi_sta.h>",
         "#include <sys/vayu_wifi_sta.h>\n#include <sys/vayu_wifi_awdl.h>"),
        ("htcc_idle_step",
         "htcc_idle_step_ms(void)",
         "static bool htcc_stopped;       /* poll() said stop: the CE block may be down, no reads */\n\n"
         "static bool\nhtcc_wait(bool (*done)(void), uint32_t ms)\n{\n"
         "\tuint32_t waited;\n\n"
         "\tfor (waited = 0; waited < ms; waited++) {\n"
         "\t\tif (!htcc_ops->poll()) {\n"
         "\t\t\thtcc_stopped = true;\n"
         "\t\t\treturn false;\n"
         "\t\t}\n"
         "\t\tif (done != NULL && done()) {\n"
         "\t\t\treturn true;\n"
         "\t\t}\n"
         "\t\thtcc_ops->delay_ms(1);\n"
         "\t}\n"
         "\treturn done == NULL;\n}",
         "static bool htcc_stopped;       /* poll() said stop: the CE block may be down, no reads */\n"
         "static int32_t htcc_idle_ms_arg = -1;\n"
         "extern bool vayu_cpufreq_display_is_off(void);\n\n"
         "static uint32_t\nhtcc_idle_step_ms(void)\n{\n"
         "\tif (htcc_idle_ms_arg < 0) {\n"
         "\t\tuint32_t v = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) v = 20;\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_poll_idle_ms\", &v, sizeof(v));\n"
         "\t\tif (v > 100) v = 100;\n"
         "\t\thtcc_idle_ms_arg = (int32_t)v;\n"
         "\t}\n"
         "\tif (htcc_idle_ms_arg <= 1) return 1;\n"
         "\tif (vayu_cpufreq_display_is_off() && !vayu_net_linked()) {\n"
         "\t\treturn (uint32_t)(htcc_idle_ms_arg < 50 ? 50 : htcc_idle_ms_arg);\n"
         "\t}\n"
         "\treturn (uint32_t)htcc_idle_ms_arg;\n"
         "}\n\n"
         "static bool\nhtcc_wait(bool (*done)(void), uint32_t ms)\n{\n"
         "\tuint32_t waited = 0;\n"
         "\twhile (waited < ms) {\n"
         "\t\tuint32_t step = 1;\n"
         "\t\tif (!htcc_ops->poll()) { htcc_stopped = true; return false; }\n"
         "\t\tif (done != NULL && done()) return true;\n"
         "\t\tif (done == NULL) {\n"
         "\t\t\tstep = htcc_idle_step_ms();\n"
         "\t\t\tif (step > ms - waited) step = ms - waited;\n"
         "\t\t}\n"
         "\t\thtcc_ops->delay_ms(step);\n"
         "\t\twaited += step;\n"
         "\t}\n"
         "\treturn done == NULL;\n}"),
        ("htcc_awdl_ops_and_reset",
         "vayu_awdl_set_scan_ops(&sops);",
         "\t(void)vayu_sta_run(&sops);\n}",
         "\tvayu_awdl_set_scan_ops(&sops);\n\t(void)vayu_sta_run(&sops);\n}"),
        ("htcc_awdl_reset",
         "vayu_awdl_reset(ops->log);",
         "\t\tvayu_sta_reset(ops->log);",
         "\t\tvayu_sta_reset(ops->log);\n\t\tvayu_awdl_reset(ops->log);"),
    ], check_only)

    # vayu_wifi_sta.h / .c: roam_fix + reconn + ps + out_save + AWDL poll/stop
    p_sta_h = resolve_kpath(kdir, "bsd/sys", "vayu_wifi_sta.h")
    patch_file(p_sta_h, [
        ("sta_h_note_tx_ok",
         "vayu_sta_note_tx_ok(void);",
         "bool vayu_sta_serving(void);\n\n#endif /* _SYS_VAYU_WIFI_STA_H_ */",
         "bool vayu_sta_serving(void);\n"
         "void vayu_sta_note_tx_ok(void);\n\n#endif /* _SYS_VAYU_WIFI_STA_H_ */"),
    ], check_only)

    p_sta = resolve_kpath(kdir, "bsd/dev", "vayu_wifi_sta.c")
    patch_file(p_sta, [
        ("sta_c_inc_and_defs",
         "#define EV_ROAM                 0xb001U",
         "#include <sys/vayu_wifi_sta.h>\n#include <sys/vayu_wifi_smmu.h>",
         "#include <sys/vayu_wifi_sta.h>\n#include <sys/vayu_wifi_smmu.h>\n#include <sys/vayu_wifi_awdl.h>\n"
         "extern bool vayu_cpufreq_display_is_off(void);\n"
         "#define EV_ROAM                 0xb001U\n"
         "#define ROAM_REASON_BEACON_MISS 2U\n"
         "#define RECONN_WAIT_MS          30000U\n"
         "#define RECONN_SCREEN_OFF_MS    180000U\n"
         "static bool sta_roam_fix, sta_reconn_on, sta_ps_on, sta_out_save, sta_was_disp_off;\n"
         "static uint64_t sta_last_heard_ms, sta_reconn_next_ms;\n"
         "static bool sta_reconn_known;\n"
         "static struct hakios_sta_join sta_reconn_saved;\n\n"
         "static uint64_t\nsta_now_ms(void)\n{\n"
         "\tuint64_t ns;\n\tabsolutetime_to_nanoseconds(mach_absolute_time(), &ns);\n\treturn ns / 1000000ULL;\n}\n\n"
         "void\nvayu_sta_note_tx_ok(void)\n{\n"
         "\tif (sta_roam_fix) sta_last_heard_ms = sta_now_ms();\n}"),
        ("sta_c_parse_flags",
         "PE_parse_boot_argn(\"vayu_wifi_roam_fix\"",
         "\tPE_parse_boot_argn(\"vayu_wifi_join\", &mode, sizeof(mode));",
         "\t{\n"
         "\t\tuint32_t f38 = 0, rf = 0, rc = 0, ps = 0, osav = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
         "\t\t\trf = 1; rc = 1; ps = 1; osav = 1;\n"
         "\t\t}\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_roam_fix\", &rf, sizeof(rf));\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_reconn\", &rc, sizeof(rc));\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_ps\", &ps, sizeof(ps));\n"
         "\t\tPE_parse_boot_argn(\"vayu_wifi_out_save\", &osav, sizeof(osav));\n"
         "\t\tsta_roam_fix = rf != 0;\n"
         "\t\tsta_reconn_on = rc != 0;\n"
         "\t\tsta_ps_on = ps != 0;\n"
         "\t\tsta_out_save = osav != 0;\n"
         "\t\tsta_was_disp_off = false;\n"
         "\t\tsta_reconn_known = false;\n"
         "\t\tsta_last_heard_ms = sta_now_ms();\n"
         "\t}\n"
         "\tPE_parse_boot_argn(\"vayu_wifi_join\", &mode, sizeof(mode));"),
        ("sta_c_wmi_events",
         "case EV_ROAM:",
         "\tcase EV_VDEV_STOPPED:\n"
         "\t\t(void)first_tlv(p, len, v, 1);\n"
         "\t\tst.stopped = true;\n"
         "\t\ttlog(\"vayu-wifi: w23: VDEV_STOPPED vdev %u\\n\", v[0]);\n"
         "\t\tbreak;",
         "\tcase EV_VDEV_STOPPED:\n"
         "\t\t(void)first_tlv(p, len, v, 1);\n"
         "\t\tst.stopped = true;\n"
         "\t\tif (sta_roam_fix && st.state == ST_WINDOW) { st.ap_left = true; st.ap_reason = 3; }\n"
         "\t\ttlog(\"vayu-wifi: w23: VDEV_STOPPED vdev %u (state %u)\\n\", v[0], st.state);\n"
         "\t\tbreak;\n"
         "\tcase EV_ROAM:\n"
         "\t\tl = first_tlv(p, len, v, 2);\n"
         "\t\tif (l >= 8 && sta_roam_fix && st.state == ST_WINDOW && v[0] == 0 && v[1] == ROAM_REASON_BEACON_MISS) {\n"
         "\t\t\tst.ap_left = true; st.ap_reason = 4;\n"
         "\t\t\ttlog(\"vayu-wifi: w23: ROAM_EVENT beacon miss -> link lost\\n\");\n"
         "\t\t}\n"
         "\t\tbreak;"),
        ("sta_c_kickout",
         "if (sta_roam_fix && st.state == ST_WINDOW) { st.ap_left = true; st.ap_reason = 4; }",
         "\tcase EV_PEER_STA_KICKOUT:\n"
         "\t\tst.w_kickout++;\n"
         "\t\ttlog(\"vayu-wifi: w23: PEER_STA_KICKOUT (state %u)\\n\", st.state);\n"
         "\t\tbreak;",
         "\tcase EV_PEER_STA_KICKOUT:\n"
         "\t\tst.w_kickout++;\n"
         "\t\tif (sta_roam_fix && st.state == ST_WINDOW) { st.ap_left = true; st.ap_reason = 4; }\n"
         "\t\ttlog(\"vayu-wifi: w23: PEER_STA_KICKOUT (state %u)\\n\", st.state);\n"
         "\t\tbreak;"),
        ("sta_c_ps_mode",
         "/* f38: vayu_wifi_ps=1 enables WMI STA power save */",
         "static int\nps_off(const struct vayu_scan_ops *o)\n{\n"
         "\tuint8_t m[4 + 12], *p = put_tlv(m + 4, TAG_STA_PS_MODE, 8);\n\n"
         "\tp = put32(p, 0);\n"
         "\t(void)put32(p, 0);\n"
         "\treturn wmi_cmd(o, m, CMD_STA_PS_MODE, sizeof(m));\n}",
         "static int\nps_off(const struct vayu_scan_ops *o)\n{\n"
         "\tuint8_t m[4 + 12], *p = put_tlv(m + 4, TAG_STA_PS_MODE, 8);\n"
         "\t/* f38: vayu_wifi_ps=1 enables WMI STA power save */\n"
         "\tp = put32(p, 0);\n"
         "\t(void)put32(p, sta_ps_on ? 1u : 0u);\n"
         "\treturn wmi_cmd(o, m, CMD_STA_PS_MODE, sizeof(m));\n}"),
        ("sta_c_save_reconn_on_join",
         "sta_reconn_saved = *what;",
         "\terr = sta_join_do(o);\n"
         "\treturn err == 0 ? 0 : -err;",
         "\terr = sta_join_do(o);\n"
         "\tif (err == 0) {\n"
         "\t\tsta_last_heard_ms = sta_now_ms();\n"
         "\t\tvayu_scan_tx_consec_fail_reset();\n"
         "\t\tif (sta_reconn_on) { sta_reconn_saved = *what; sta_reconn_known = true; }\n"
         "\t}\n"
         "\treturn err == 0 ? 0 : -err;"),
        ("sta_c_loop_roam_reconn_awdl",
         "vayu_awdl_poll(o);",
         "\t\tif (vayu_net_linked() && st.ap_left) {\n"
         "\t\t\to->log(\"vayu-wifi: W25r station: the AP is gone (reason %u), the link is down\\n\", st.ap_reason);\n"
         "\t\t\tvayu_net_stop();\n"
         "\t\t\tjoin_finish(o, true, true, true, true);\n"
         "\t\t}\n"
         "\t\t(void)vayu_net_poll();",
         "\t\t{\n"
         "\t\t\tuint64_t now = sta_now_ms();\n"
         "\t\t\tif (sta_out_save) {\n"
         "\t\t\t\tbool disp_off = vayu_cpufreq_display_is_off();\n"
         "\t\t\t\tif (!disp_off && sta_was_disp_off && sta_reconn_on && sta_reconn_known && !vayu_net_linked() && sta_reconn_next_ms > now) {\n"
         "\t\t\t\t\tsta_reconn_next_ms = now;\n"
         "\t\t\t\t}\n"
         "\t\t\t\tsta_was_disp_off = disp_off;\n"
         "\t\t\t}\n"
         "\t\t\tif (vayu_net_linked() && (st.ap_left || (sta_roam_fix && vayu_scan_tx_consec_fail() >= 8 && now >= sta_last_heard_ms + 3000ULL))) {\n"
         "\t\t\t\to->log(\"vayu-wifi: W25r station: link lost (ap_left=%u tx_fail=%u)\\n\", st.ap_left ? 1u : 0u, vayu_scan_tx_consec_fail());\n"
         "\t\t\t\tvayu_net_stop();\n"
         "\t\t\t\tjoin_finish(o, true, true, true, true);\n"
         "\t\t\t\tst.ap_left = false;\n"
         "\t\t\t\tvayu_scan_tx_consec_fail_reset();\n"
         "\t\t\t\tif (sta_reconn_on && sta_reconn_known) {\n"
         "\t\t\t\t\tsta_reconn_next_ms = now + 2000ULL;\n"
         "\t\t\t\t}\n"
         "\t\t\t} else if (!vayu_net_linked() && sta_reconn_on && sta_reconn_known && now >= sta_reconn_next_ms) {\n"
         "\t\t\t\tuint32_t wait_ms = (sta_out_save && vayu_cpufreq_display_is_off()) ? RECONN_SCREEN_OFF_MS : RECONN_WAIT_MS;\n"
         "\t\t\t\tif (vayu_scan_again(o) == 0 && sta_join_request(o, &sta_reconn_saved) == 0) {\n"
         "\t\t\t\t\to->log(\"vayu-wifi: W25r reconn: rejoined saved SSID\\n\");\n"
         "\t\t\t\t} else {\n"
         "\t\t\t\t\tsta_reconn_next_ms = sta_now_ms() + wait_ms;\n"
         "\t\t\t\t}\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\tvayu_awdl_poll(o);\n"
         "\t\t(void)vayu_net_poll();"),
        ("sta_c_awdl_stop",
         "vayu_awdl_stop(o);",
         "\tvayu_rsn_stop();\n\to->log(\"vayu-wifi: W25r station: the run is over\\n\");",
         "\tvayu_awdl_stop(o);\n\tvayu_rsn_stop();\n\to->log(\"vayu-wifi: W25r station: the run is over\\n\");"),
    ], check_only)

    # vayu_wifi_net.c: sta_power(false) leaves active link under roam_fix
    p_net = resolve_kpath(kdir, "bsd/dev", "vayu_wifi_net.c")
    patch_file(p_net, [
        ("net_sta_power_leave",
         "/* f38: roam_fix power-off leaves active link */",
         "static int\nsta_power(bool on)\n{\n"
         "\tnet.log(\"vayu-wifi: W25 sta: power %u (taken; the radio is up)\\n\", on ? 1 : 0);\n"
         "\treturn 0;\n}",
         "static int\nsta_power(bool on)\n{\n"
         "\t/* f38: roam_fix power-off leaves active link */\n"
         "\tuint32_t rf = 0, f38 = 0;\n"
         "\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) rf = 1;\n"
         "\tPE_parse_boot_argn(\"vayu_wifi_roam_fix\", &rf, sizeof(rf));\n"
         "\tif (rf != 0 && !on && net.linked && vayu_sta_serving()) {\n"
         "\t\tnet.log(\"vayu-wifi: W25 sta: power 0 -> leaving active link (roam_fix)\\n\");\n"
         "\t\t(void)vayu_sta_ask_leave();\n"
         "\t\treturn 0;\n"
         "\t}\n"
         "\tnet.log(\"vayu-wifi: W25 sta: power %u (taken; the radio is up)\\n\", on ? 1 : 0);\n"
         "\treturn 0;\n}"),
    ], check_only)

    # vayu_bt.c + vayu_bt_adv_bridge.h (0xfce9 -> legacy LE adv bridge)
    copy_if_changed(
        os.path.join(SCRIPT_DIR, "vayu_bt_adv_bridge.h"),
        resolve_kpath(kdir, "bsd/sys", "vayu_bt_adv_bridge.h"),
        check_only=check_only,
    )
    p_bt = resolve_kpath(kdir, "bsd/dev", "vayu_bt.c")
    patch_file(p_bt, [
        ("bt_adv_bridge_inc_vars",
         "static vayu_bt_adv_bridge_t g_adv_bridge;",
         "static uint32_t g_randaddr_mode;        /* vayu_bt_randaddr: 0 off, 1/2 0xfd48 -> real 0x2005 */",
         "#include <sys/vayu_bt_adv_bridge.h>\n"
         "static uint32_t g_randaddr_mode;        /* vayu_bt_randaddr: 0 off, 1/2 0xfd48 -> real 0x2005 */\n"
         "static bool g_adv_bridge_enabled;       /* f38: vayu_bt_adv_bridge=1 (0xfce9 -> legacy LE adv) */\n"
         "static vayu_bt_adv_bridge_t g_adv_bridge;"),
        ("bt_adv_bridge_rx",
         "vayu_bt_adv_bridge_rx_byte(&g_adv_bridge",
         "\t\tif (bt_h4_rx_byte(bytes[i], wake_ack)) {\n"
         "\t\t\tif (g_randaddr_pending || g_randaddr_held != 0) {\n"
         "\t\t\t\tkept = bt_randaddr_rx_byte(bytes[i], boundary, out, kept);\n"
         "\t\t\t} else {\n"
         "\t\t\t\tout[kept++] = bytes[i];\n"
         "\t\t\t}\n"
         "\t\t}",
         "\t\tif (bt_h4_rx_byte(bytes[i], wake_ack)) {\n"
         "\t\t\tif (g_randaddr_pending || g_randaddr_held != 0) {\n"
         "\t\t\t\tkept = bt_randaddr_rx_byte(bytes[i], boundary, out, kept);\n"
         "\t\t\t} else if (g_adv_bridge_enabled && (g_adv_bridge.hide_count != 0 || g_adv_bridge.rx_held != 0)) {\n"
         "\t\t\t\tuint32_t out_n = kept;\n"
         "\t\t\t\tvayu_bt_adv_bridge_rx_byte(&g_adv_bridge, bytes[i], boundary, out, BT_TTY_IO_SIZE + 8, &out_n);\n"
         "\t\t\t\tkept = out_n;\n"
         "\t\t\t} else {\n"
         "\t\t\t\tout[kept++] = bytes[i];\n"
         "\t\t\t}\n"
         "\t\t}"),
        ("bt_adv_bridge_tx",
         "vayu_bt_adv_bridge_tx(&g_adv_bridge",
         "\t\t\tif (!tx->streaming && bt_randaddr_tx(tx, out, out_len)) {\n"
         "\t\t\t\t/* sent as a real 0x2005; the answer comes from the RX side */\n"
         "\t\t\t} else if (!tx->streaming &&",
         "\t\t\tif (!tx->streaming && bt_randaddr_tx(tx, out, out_len)) {\n"
         "\t\t\t\tif (g_adv_bridge_enabled && tx->got == 11) vayu_bt_adv_bridge_note_rand_addr(&g_adv_bridge, tx->pkt + 5);\n"
         "\t\t\t} else if (!tx->streaming && g_adv_bridge_enabled) {\n"
         "\t\t\t\tuint8_t br_out[VAYU_BT_ADV_OUT_MAX];\n"
         "\t\t\t\tuint32_t br_len = 0;\n"
         "\t\t\t\tif (vayu_bt_adv_bridge_tx(&g_adv_bridge, tx->pkt, tx->got, br_out, sizeof(br_out), &br_len)) {\n"
         "\t\t\t\t\tif (br_len != 0) bt_vsc_tx_emit(out, out_len, br_out, br_len);\n"
         "\t\t\t\t\tbt_vsc_answer(VAYU_BT_ADV_OPCODE_FCE9, BT_VSC_CC, 0, 0, NULL);\n"
         "\t\t\t\t} else if (bt_vsc_tx_filter(tx->pkt, tx->got) == BT_VSC_PASS) {\n"
         "\t\t\t\t\tbt_vsc_tx_emit(out, out_len, tx->pkt, tx->got);\n"
         "\t\t\t\t}\n"
         "\t\t\t} else if (!tx->streaming &&"),
        ("bt_adv_bridge_parse",
         "PE_parse_boot_argn(\"vayu_bt_adv_bridge\"",
         "\tif (PE_parse_boot_argn(\"vayu_bt_randaddr\", &value, sizeof(value))) {\n"
         "\t\tg_randaddr_mode = value > 2 ? 2 : value;\n"
         "\t}",
         "\tif (PE_parse_boot_argn(\"vayu_bt_randaddr\", &value, sizeof(value))) {\n"
         "\t\tg_randaddr_mode = value > 2 ? 2 : value;\n"
         "\t}\n"
         "\t{\n"
         "\t\tuint32_t br = 0, f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) br = 1;\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_bt_adv_bridge\", &br, sizeof(br));\n"
         "\t\tg_adv_bridge_enabled = br != 0;\n"
         "\t\tif (g_adv_bridge_enabled) {\n"
         "\t\t\tvayu_bt_adv_bridge_init(&g_adv_bridge);\n"
         "\t\t\tprintf(\"vayu-bt: f38: vayu_bt_adv_bridge=1 (0xfce9 -> legacy LE 0x2005/0x2006/0x2008/0x200a)\\n\");\n"
         "\t\t}\n"
         "\t}"),
    ], check_only)


# ================================================================================================
# 4. Metal / 120 Hz -> hakios.gpu.cpp + vayu_gpu_fair.h, vayu_vsync.h/.c, vayu_nvt.c, HakiosMetalCA.m
# ================================================================================================
def patch_metal_120hz(kdir, gpu_fair_src, metal_file, check_only):
    print("[4/6] Metal / 120 Hz smoothness (gpu_fair + sel_flush + fps_fix2 + NEON blur) ...")
    copy_if_changed(
        gpu_fair_src,
        resolve_kpath(kdir, "iokit/Kernel", "vayu_gpu_fair.h"),
        check_only=check_only,
    )

    p_gpu = resolve_kpath(kdir, "iokit/Kernel", "hakios.gpu.cpp")
    patch_file(p_gpu, [
        ("gpu_fair_inc_and_global",
         "static vayu_gpu_fair gGPUFair;",
         "#define MSM_BO_GPU_READONLY     0x00000002",
         "#define MSM_BO_GPU_READONLY     0x00000002\n"
         "#define MSM_SUBMIT_BO_READ      0x00000001\n"
         "#define MSM_SUBMIT_BO_WRITE     0x00000002\n"
         "#include \"vayu_gpu_fair.h\"\n"
         "static vayu_gpu_fair gGPUFair;\n"
         "static uint64_t gpuFairNow(void * ctx) { uint64_t ns = 0; (void)ctx; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns; }\n"
         "static int gpuFairDone(uint32_t fence, void * ctx) { (void)ctx; return hakios_gpu_done(fence) ? 1 : 0; }"),
        ("gpu_fair_start_init",
         "vayu_gpu_fair_init(&gGPUFair",
         "\tgGPULock = IOLockAlloc();",
         "\tgGPULock = IOLockAlloc();\n"
         "\t{\n"
         "\t\tuint32_t f38 = 0, fair_ms = 0, sel_flush = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) { fair_ms = 30; sel_flush = 1; }\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_gpu_fair_ms\", &fair_ms, sizeof(fair_ms));\n"
         "\t\t(void)PE_parse_boot_argn(\"vayu_gpu_sel_flush\", &sel_flush, sizeof(sel_flush));\n"
         "\t\tvayu_gpu_fair_init(&gGPUFair, fair_ms, sel_flush != 0 ? 1 : 0, gpuFairNow, gpuFairDone, NULL);\n"
         "\t\tif (vayu_gpu_fair_on(&gGPUFair)) {\n"
         "\t\t\tIOLog(\"HakiosGPU: f38: vayu_gpu_fair_ms=%u vayu_gpu_sel_flush=%d (WindowServer exempt)\\n\", gGPUFair.fair_ms, gGPUFair.sel_flush);\n"
         "\t\t}\n"
         "\t}"),
        ("gpu_buf_fair_flush_field",
         "vayu_gpu_fair_flush             fair_flush;",
         "\tuint32_t                        lead;           /* bytes of its first GPU page before its memory: `address` is past them */",
         "\tuint32_t                        lead;           /* bytes of its first GPU page before its memory: `address` is past them */\n"
         "\tvayu_gpu_fair_flush             fair_flush;"),
        ("gpu_client_fair_field",
         "vayu_gpu_fair_client    fFair;",
         "\ttask_t                  fTask;",
         "\ttask_t                  fTask;\n"
         "\tvayu_gpu_fair_client    fFair;"),
        ("gpu_client_init_fair",
         "vayu_gpu_fair_client_init(&fFair",
         "\tfTask = owningTask;",
         "\tfTask = owningTask;\n"
         "\t{\n"
         "\t\tchar pname[VAYU_GPU_FAIR_NAME_MAX] = { 0 };\n"
         "\t\tproc_selfname(pname, sizeof(pname));\n"
         "\t\tvayu_gpu_fair_client_init(&fFair, pname);\n"
         "\t}"),
        ("gpu_submit_fair_wait",
         "vayu_gpu_fair_wait_ms(&gGPUFair",
         "\tIOLockLock(gGPULock);\n"
         "\t/*\n"
         "\t * The GPU reads memory and writes memory.",
         "\tIOLockLock(gGPULock);\n"
         "\tif (gGPUFair.fair_ms != 0) {\n"
         "\t\tuint32_t waitFence = 0;\n"
         "\t\tuint32_t waitMs = vayu_gpu_fair_wait_ms(&gGPUFair, &fFair, &waitFence);\n"
         "\t\tif (waitMs != 0 && waitFence != 0) {\n"
         "\t\t\tuint64_t w0 = mach_absolute_time(), wns = 0;\n"
         "\t\t\tIOLockUnlock(gGPULock);\n"
         "\t\t\t(void)gpuWaitFree(waitFence, waitMs);\n"
         "\t\t\tIOLockLock(gGPULock);\n"
         "\t\t\tabsolutetime_to_nanoseconds(mach_absolute_time() - w0, &wns);\n"
         "\t\t\tvayu_gpu_fair_waited(&gGPUFair, wns);\n"
         "\t\t}\n"
         "\t}\n"
         "\t/*\n"
         "\t * The GPU reads memory and writes memory."),
        ("gpu_submit_sel_flush",
         "vayu_gpu_fair_skip_flush(&gGPUFair",
         "\t\thakios_gpu_to_memory(b->kernel, pushLength(b));\n"
         "\t\tgGPUStat.flushed += pushLength(b);",
         "\t\t{\n"
         "\t\t\tint ro = ((b->flags & MSM_BO_GPU_READONLY) != 0) ||\n"
         "\t\t\t    ((bos[i].flags & MSM_SUBMIT_BO_WRITE) == 0 && (bos[i].flags & MSM_SUBMIT_BO_READ) != 0);\n"
         "\t\t\tint changed = b->seen ? 1 : 0;\n"
         "\t\t\tif (vayu_gpu_fair_skip_flush(&gGPUFair, &b->fair_flush, ro, changed, pushLength(b))) {\n"
         "\t\t\t\tcontinue;\n"
         "\t\t\t}\n"
         "\t\t}\n"
         "\t\thakios_gpu_to_memory(b->kernel, pushLength(b));\n"
         "\t\tgGPUStat.flushed += pushLength(b);"),
        ("gpu_submit_fair_record",
         "vayu_gpu_fair_submitted(&gGPUFair",
         "\trequest->fence = hakios_gpu_submit(addresses, words, count);",
         "\trequest->fence = hakios_gpu_submit(addresses, words, count);\n"
         "\tif (vayu_gpu_fair_on(&gGPUFair)) {\n"
         "\t\tuint64_t sub_ns = 0;\n"
         "\t\tchar fline[VAYU_GPU_FAIR_LINE_MAX];\n"
         "\t\tabsolutetime_to_nanoseconds(mach_absolute_time() - began, &sub_ns);\n"
         "\t\tvayu_gpu_fair_submitted(&gGPUFair, &fFair, request->fence, (uint32_t)(sub_ns / 1000u));\n"
         "\t\tif (vayu_gpu_fair_log(&gGPUFair, fline, sizeof(fline))) {\n"
         "\t\t\tIOLog(\"%s\", fline);\n"
         "\t\t}\n"
         "\t}"),
    ], check_only)

    # vayu_vsync.h/.c + vayu_nvt.c (vayu_fps_fix2=1 using self-contained vayu_vsync_grid)
    p_vs_h = resolve_kpath(kdir, "bsd/sys", "vayu_vsync.h")
    patch_file(p_vs_h, [
        ("vsync_h_grid_decl",
         "bool vayu_vsync_grid(uint64_t *next_abs, uint64_t *frame_abs);",
         "bool vayu_vsync_arm(void);        /* one frame in absolute-time units; 0 until step 2 armed */",
         "bool vayu_vsync_arm(void);        /* one frame in absolute-time units; 0 until step 2 armed */\n"
         "bool vayu_vsync_grid(uint64_t *next_abs, uint64_t *frame_abs);"),
    ], check_only)

    p_vs_c = resolve_kpath(kdir, "bsd/dev", "vayu_vsync.c")
    patch_file(p_vs_c, [
        ("vsync_c_grid_impl",
         "vayu_vsync_grid(uint64_t *next_abs, uint64_t *frame_abs)",
         "uint64_t\nvayu_vsync_frame(void)\n{\n"
         "\treturn os_atomic_load(&panel_armed, acquire) ? panel_frame_abs : 0;\n}",
         "uint64_t\nvayu_vsync_frame(void)\n{\n"
         "\treturn os_atomic_load(&panel_armed, acquire) ? panel_frame_abs : 0;\n}\n\n"
         "bool\nvayu_vsync_grid(uint64_t *next_abs, uint64_t *frame_abs)\n{\n"
         "\tuint64_t f = vayu_vsync_frame();\n"
         "\tif (f == 0) return false;\n"
         "\tuint64_t n = vayu_vsync_next(mach_absolute_time());\n"
         "\tif (n == 0) return false;\n"
         "\tif (next_abs != NULL) *next_abs = n;\n"
         "\tif (frame_abs != NULL) *frame_abs = f;\n"
         "\treturn true;\n}"),
    ], check_only)

    p_nvt = resolve_kpath(kdir, "bsd/dev", "vayu_nvt.c")
    patch_file(p_nvt, [
        ("nvt_fps_fix2_helper",
         "static uint32_t vayu_fps_fix2;",
         "static uint32_t touch_hz = 240; /* boot arg touch_hz=N: sample at N Hz (0: touch_poll_us) */",
         "extern bool vayu_vsync_arm(void);\n"
         "extern bool vayu_vsync_grid(uint64_t *next_abs, uint64_t *frame_abs);\n"
         "static uint32_t touch_hz = 240; /* boot arg touch_hz=N: sample at N Hz (0: touch_poll_us) */\n"
         "static uint32_t vayu_fps_fix2;\n\n"
         "static uint64_t\nnvt_on_refresh_grid(uint64_t after, uint64_t want, uint64_t period)\n{\n"
         "\tuint64_t refresh = 0, frame = 0, base, from, at, step;\n"
         "\tif (!vayu_vsync_grid(&refresh, &frame) || frame == 0 || period == 0) return want;\n"
         "\tif (period <= frame) {\n"
         "\t\tuint64_t looks = (frame + period / 2) / period;\n"
         "\t\tstep = frame / (looks != 0 ? looks : 1);\n"
         "\t} else {\n"
         "\t\tuint64_t frames = (period + frame / 2) / frame;\n"
         "\t\tstep = frame * (frames != 0 ? frames : 1);\n"
         "\t}\n"
         "\tbase = (refresh > frame ? refresh - frame : refresh) + frame / 8u;\n"
         "\tfrom = after + step / 2u;\n"
         "\tat = (from <= base) ? base : (base + ((from - base + step - 1u) / step) * step);\n"
         "\tif (want > at && want - at > step / 2u) at += step;\n"
         "\treturn at;\n}"),
        ("nvt_fps_fix2_parse",
         "PE_parse_boot_argn(\"vayu_fps_fix2\"",
         "\tif (PE_parse_boot_argn(\"touch_hz\", &touch_hz, sizeof(touch_hz))) {",
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) vayu_fps_fix2 = 1;\n"
         "\t\tPE_parse_boot_argn(\"vayu_fps_fix2\", &vayu_fps_fix2, sizeof(vayu_fps_fix2));\n"
         "\t\tif (vayu_fps_fix2 != 0) {\n"
         "\t\t\t(void)vayu_vsync_arm();\n"
         "\t\t\tprintf(\"nvt: f38: vayu_fps_fix2=1: touch looks locked onto hardware 120 Hz INTF1 grid\\n\");\n"
         "\t\t}\n"
         "\t}\n"
         "\tif (PE_parse_boot_argn(\"touch_hz\", &touch_hz, sizeof(touch_hz))) {"),
        ("nvt_fps_fix2_pace",
         "next = nvt_on_refresh_grid(after, next, period);",
         "\t\t\t} else {\n"
         "\t\t\t\tnext += period;\n"
         "\t\t\t}",
         "\t\t\t} else {\n"
         "\t\t\t\tnext += period;\n"
         "\t\t\t\tif (vayu_fps_fix2 != 0) {\n"
         "\t\t\t\t\tnext = nvt_on_refresh_grid(after, next, period);\n"
         "\t\t\t\t}\n"
         "\t\t\t}"),
    ], check_only)

    # HakiosMetalCA.m: NEON separable blur (vayu_metal_neon_blur=1)
    if metal_file and os.path.exists(metal_file):
        copy_if_changed(
            os.path.join(SCRIPT_DIR, "vayu_metal_neon_blur.h"),
            os.path.join(os.path.dirname(metal_file), "vayu_metal_neon_blur.h"),
            check_only=check_only,
        )
        patch_file(metal_file, [
            ("metal_neon_blur_inc",
             "#include \"vayu_metal_neon_blur.h\"",
             "@interface HakiosMetalDevice : _MTLDevice {",
             "#include \"vayu_metal_neon_blur.h\"\n"
             "static BOOL hm_neon_blur_enabled(void) {\n"
             "\tstatic int cached = -1;\n"
             "\tif (cached < 0) {\n"
             "\t\tchar args[4096] = {0}; size_t sz = sizeof(args) - 1;\n"
             "\t\tif (sysctlbyname(\"kern.bootargs\", args, &sz, NULL, 0) == 0) {\n"
             "\t\t\tif (strstr(args, \"vayu_metal_neon_blur=0\") != NULL) cached = 0;\n"
             "\t\t\telse if (strstr(args, \"vayu_metal_neon_blur=1\") != NULL || strstr(args, \"vayu_mac_f38=1\") != NULL) cached = 1;\n"
             "\t\t\telse cached = 0;\n"
             "\t\t} else cached = 0;\n"
             "\t}\n"
             "\treturn cached != 0;\n"
             "}\n\n"
             "@interface HakiosMetalDevice : _MTLDevice {"),
            ("metal_neon_blur_dispatch",
             "vayu_metal_is_blur_kernel(kname)",
             "\thakios_metal_cb_set_threadgroup_length(cb, (unsigned)_threadgroupLength);",
             "\tif (hm_neon_blur_enabled() && args == nil && _highestTexture >= 2 && _textures[0] != nil && _textures[1] != nil) {\n"
             "\t\tconst char *kname = hakios_metal_kernel_name([_pipeline hakiosKernel]);\n"
             "\t\tif (vayu_metal_is_blur_kernel(kname) && [_textures[0] storageMode] == MTLStorageModeShared &&\n"
             "\t\t    [_textures[1] storageMode] == MTLStorageModeShared &&\n"
             "\t\t    [_textures[0] width] == [_textures[1] width] && [_textures[0] height] == [_textures[1] height] &&\n"
             "\t\t    ([_textures[0] pixelFormat] == MTLPixelFormatBGRA8Unorm || [_textures[0] pixelFormat] == MTLPixelFormatRGBA8Unorm)) {\n"
             "\t\t\tNSUInteger bw = [_textures[0] width], bh = [_textures[0] height], stride = bw * 4u;\n"
             "\t\t\tuint8_t *sbuf = (uint8_t *)malloc(stride * bh * 3u);\n"
             "\t\t\tif (sbuf != NULL) {\n"
             "\t\t\t\tuint8_t *dbuf = sbuf + stride * bh, *tmp = dbuf + stride * bh;\n"
             "\t\t\t\t[(id<MTLTexture>)_textures[0] getBytes:sbuf bytesPerRow:stride fromRegion:MTLRegionMake2D(0, 0, bw, bh) mipmapLevel:0];\n"
             "\t\t\t\tif (vayu_neon_blur_rgba8(sbuf, (uint32_t)stride, dbuf, (uint32_t)stride, tmp, (uint32_t)bw, (uint32_t)bh, 4u, 3u, true) == 0) {\n"
             "\t\t\t\t\t[(id<MTLTexture>)_textures[1] replaceRegion:MTLRegionMake2D(0, 0, bw, bh) mipmapLevel:0 withBytes:dbuf bytesPerRow:stride];\n"
             "\t\t\t\t\tfree(sbuf);\n"
             "\t\t\t\t\treturn;\n"
             "\t\t\t\t}\n"
             "\t\t\t\tfree(sbuf);\n"
             "\t\t\t}\n"
             "\t\t}\n"
             "\t}\n"
             "\thakios_metal_cb_set_threadgroup_length(cb, (unsigned)_threadgroupLength);"),
        ], check_only)


# ================================================================================================
# 5. Camera (cam_fake_last_read fix) + CMIO + App Store (sapd=2 macOS slice)
# ================================================================================================
def patch_camera_and_sapd(kdir, sapd_dir, check_only):
    print("[5/6] Camera cam_fake_last_read fix + App Store sapd macOS slice ...")
    p_cam = resolve_kpath(kdir, "bsd/dev", "vayu_camera.c")
    patch_file(p_cam, [
        ("cam_idle_fix_flag",
         "static uint32_t g_cam_idle_fix;",
         "static uint64_t cam_fake_last_read, cam_fake_frames_done, cam_fake_frames_given, cam_fake_reads;",
         "static uint64_t cam_fake_last_read, cam_fake_frames_done, cam_fake_frames_given, cam_fake_reads;\n"
         "static uint32_t g_cam_idle_fix;         /* f38: vayu_cam_idle_fix=1: refresh cam_fake_last_read after src->start() */"),
        ("cam_idle_fix_refresh_after_start",
         "/* f38: src->start() takes >1000ms on real I2C bring-up; refresh cam_fake_last_read after start */",
         "\tif (!src->start(s, lines, gain, frame_lines)) {\n"
         "\t\tfailed = true;\n"
         "\t\tcam_fake_failed_why = \"the bring-up failed\";\n"
         "\t}\n\n"
         "\twhile (!failed && cam_fake_open && cam_fake_switch_to == 0 && !cam_fake_broken) {\n"
         "\t\tstruct cam_frame_out out;\n"
         "\t\tint p = -1, rc;\n\n"
         "\t\tlck_mtx_lock(&cam_fake_lock);\n"
         "\t\tif (cam_fake_ms() - cam_fake_last_read > CAM_FAKE_IDLE_MS) {",
         "\tif (!src->start(s, lines, gain, frame_lines)) {\n"
         "\t\tfailed = true;\n"
         "\t\tcam_fake_failed_why = \"the bring-up failed\";\n"
         "\t} else if (g_cam_idle_fix != 0) {\n"
         "\t\t/* f38: src->start() takes >1000ms on real I2C bring-up; refresh cam_fake_last_read after start */\n"
         "\t\tlck_mtx_lock(&cam_fake_lock);\n"
         "\t\tcam_fake_last_read = cam_fake_ms();\n"
         "\t\tlck_mtx_unlock(&cam_fake_lock);\n"
         "\t}\n\n"
         "\twhile (!failed && cam_fake_open && cam_fake_switch_to == 0 && !cam_fake_broken) {\n"
         "\t\tstruct cam_frame_out out;\n"
         "\t\tint p = -1, rc;\n"
         "\t\tuint64_t now_ms;\n\n"
         "\t\tlck_mtx_lock(&cam_fake_lock);\n"
         "\t\tnow_ms = cam_fake_ms();\n"
         "\t\tif (g_cam_idle_fix != 0 ? (now_ms > cam_fake_last_read && now_ms - cam_fake_last_read > CAM_FAKE_IDLE_MS) :\n"
         "\t\t    (now_ms - cam_fake_last_read > CAM_FAKE_IDLE_MS)) {"),
        ("cam_idle_fix_open_and_write",
         "if (g_cam_idle_fix != 0) cam_fake_last_read = cam_fake_ms();",
         "\tcam_fake_opens++;\n"
         "\tcam_fake_open = true;",
         "\tcam_fake_opens++;\n"
         "\tcam_fake_open = true;\n"
         "\tif (g_cam_idle_fix != 0) cam_fake_last_read = cam_fake_ms();"),
        ("cam_idle_fix_parse",
         "PE_parse_boot_argn(\"vayu_cam_idle_fix\"",
         "\tcam_fake_dev_made = major >= 0 &&",
         "\t{\n"
         "\t\tuint32_t f38 = 0;\n"
         "\t\tif (PE_parse_boot_argn(\"vayu_mac_f38\", &f38, sizeof(f38)) && f38 != 0) g_cam_idle_fix = 1;\n"
         "\t\tPE_parse_boot_argn(\"vayu_cam_idle_fix\", &g_cam_idle_fix, sizeof(g_cam_idle_fix));\n"
         "\t}\n"
         "\tcam_fake_dev_made = major >= 0 &&"),
    ], check_only)

    if sapd_dir and os.path.isdir(sapd_dir):
        p_ml = os.path.join(sapd_dir, "vayu_mescal_logic.h")
        if os.path.exists(p_ml):
            patch_file(p_ml, [
                ("sapd_macos_compat_guard",
                 "#if defined(TARGET_OS_OSX) && TARGET_OS_OSX",
                 "\tp.compat = vayu_boot_arg_long(bootargs, \"sapd_compat\", &x) ? (x != 0) : (p.buy != 0);",
                 "#if defined(TARGET_OS_OSX) && TARGET_OS_OSX\n"
                 "\t/* f38: on macOS 13.4 never force iOS-16 externalVersionId downgrades unless sapd_compat=1 */\n"
                 "\tp.compat = vayu_boot_arg_long(bootargs, \"sapd_compat\", &x) ? (x != 0) : 0;\n"
                 "#else\n"
                 "\tp.compat = vayu_boot_arg_long(bootargs, \"sapd_compat\", &x) ? (x != 0) : (p.buy != 0);\n"
                 "#endif"),
            ], check_only)

        p_bs = os.path.join(sapd_dir, "build-store.sh")
        if os.path.exists(p_bs):
            patch_file(p_bs, [
                ("sapd_build_macos13_slice",
                 "build_macos13()",
                 "\tbuild_arch arm64 i16\n\tbuild_arch arm64e i27",
                 "\tbuild_arch arm64 i16\n"
                 "\tbuild_arch arm64e i27\n"
                 "\tbuild_macos13() {\n"
                 "\t\t[ -n \"${MACOS_SDK:-}\" ] && [ -d \"$MACOS_SDK\" ] || return 0\n"
                 "\t\tlocal dir=\"$OUT/macos13\"\n"
                 "\t\tmkdir -p \"$dir\"\n"
                 "\t\tlog \"macos13: wrapper (arm64-apple-macos13.4)\"\n"
                 "\t\t\"$cc\" -target arm64-apple-macos13.4 -isysroot \"$MACOS_SDK\" \\\n"
                 "\t\t\t-O2 -Wall -Wextra -Werror -Wno-unused-parameter -fno-common \\\n"
                 "\t\t\t-o \"$dir/vayu_sapd_wrap\" \"$SRC_WRAP\"\n"
                 "\t\tlog \"macos13: libhakios-mescal-full.dylib (arm64-apple-macos13.4)\"\n"
                 "\t\t\"$cc\" -target arm64-apple-macos13.4 -isysroot \"$MACOS_SDK\" \\\n"
                 "\t\t\t-O2 -Wall -Wextra -Werror -Wno-unused-parameter -fno-common \\\n"
                 "\t\t\t-dynamiclib -fobjc-arc -framework Foundation -framework Security -lz \\\n"
                 "\t\t\t-install_name \"/redwood/lib/libhakios-mescal-full.dylib\" \\\n"
                 "\t\t\t\"${link_flags[@]}\" -o \"$dir/libhakios-mescal-full.dylib\" \"$SRC_MESCAL\"\n"
                 "\t\tif [ -n \"${LDID:-}\" ]; then \"$LDID\" -S \"$dir/vayu_sapd_wrap\"; \"$LDID\" -S \"$dir/libhakios-mescal-full.dylib\"; fi\n"
                 "\t}\n"
                 "\tbuild_macos13"),
            ], check_only, check_braces=False)


# ================================================================================================
# 6. macOS 13.4 userland profile (mkjobs-macos.py): opt-in `aqua-f38` profile
# ================================================================================================
def patch_mac13_userland(uldir, check_only):
    print("[6/6] macOS 13.4 userland profile (mkjobs-macos.py aqua-f38) ...")
    if not uldir or not os.path.isdir(uldir):
        print("  [SKIP] --uldir not provided")
        return
    p_mk = os.path.join(uldir, "mkjobs-macos.py")
    if not os.path.exists(p_mk):
        print("  [SKIP] mkjobs-macos.py not found in uldir")
        return

    patch_file(p_mk, [
        ("mkjobs_f38_helpers",
         "def bt_f38(prefix):",
         "def vnc(job):",
         "def bt_f38(prefix):\n"
         "    def edit(job):\n"
         "        env = dict(BT_HCI_TRANSPORT='H4:POSIX:com.apple.uart.sk.bluetooth,115200',\n"
         "                   DYLD_INSERT_LIBRARIES=f'{prefix}/lib/libbt_mac_kc.dylib')\n"
         "        job.setdefault('EnvironmentVariables', {}).update(env)\n"
         "        console(job)\n"
         "    return edit\n\n\n"
         "def mescal_f38(prefix):\n"
         "    def edit(job):\n"
         "        job.setdefault('EnvironmentVariables', {})['DYLD_INSERT_LIBRARIES'] = (\n"
         "            f'{prefix}/lib/libhakios-mescal-full.dylib'\n"
         "        )\n"
         "    return edit\n\n\n"
         "def vnc(job):"),
        ("mkjobs_f38_jobs",
         "'bluetoothd-f38':",
         "        'screensharing-agent': (AGENTS, 'com.apple.screensharing.agent.plist', None),\n    }",
         "        'screensharing-agent': (AGENTS, 'com.apple.screensharing.agent.plist', None),\n"
         "        # f38 opt-in flagship macOS 13.4 daemons/agents (AirDrop, Camera CMIO, App Store sapd)\n"
         "        'bluetoothd-f38': (DAEMONS, 'com.apple.bluetoothd.plist', bt_f38(prefix)),\n"
         "        'mDNSResponder-f38': (DAEMONS, 'com.apple.mDNSResponder.plist', None),\n"
         "        'VDCAssistant-f38': (DAEMONS, 'com.apple.cmio.VDCAssistant.plist', None),\n"
         "        'sapd-f38': (DAEMONS, None, None),\n"
         "        'sharingd-f38': (AGENTS, 'com.apple.sharingd.plist', None),\n"
         "        'appstored-f38': (AGENTS, 'com.apple.appstored.plist', mescal_f38(prefix)),\n"
         "        'storeaccountd-f38': (AGENTS, 'com.apple.storeaccountd.plist', mescal_f38(prefix)),\n"
         "        'akd-f38': (AGENTS, 'com.apple.akd.plist', mescal_f38(prefix)),\n"
         "        'amsaccountsd-f38': (AGENTS, 'com.apple.amsaccountsd.plist', mescal_f38(prefix)),\n    }"),
        ("mkjobs_f38_profile",
         "'aqua-f38':",
         "    'aqua': BASE + AQUA_DAEMONS + ['WindowServer'] + AQUA_AGENTS,\n}",
         "    'aqua': BASE + AQUA_DAEMONS + ['WindowServer'] + AQUA_AGENTS,\n"
         "    'aqua-f38': BASE + AQUA_DAEMONS + ['WindowServer', 'bluetoothd-f38', 'mDNSResponder-f38',\n"
         "                                       'VDCAssistant-f38', 'sapd-f38'] +\n"
         "                AQUA_AGENTS + ['sharingd-f38', 'appstored-f38', 'storeaccountd-f38',\n"
         "                               'akd-f38', 'amsaccountsd-f38'],\n}"),
        ("mkjobs_f38_our_job",
         "if name == 'sapd-f38':",
         "    if name == 'hakiologin':",
         "    if name == 'sapd-f38':\n"
         "        return {'Label': 'com.hakios.sapd', 'ProgramArguments': [f'{prefix}/bin/sapd'],\n"
         "                'RunAtLoad': True, 'KeepAlive': True, 'UserName': 'root',\n"
         "                'ProcessType': 'Background', 'JetsamProperties': {'JetsamMemoryLimit': 256},\n"
         "                'StandardOutPath': '/private/var/log/sapd.log',\n"
         "                'StandardErrorPath': '/private/var/log/sapd.log'}\n"
         "    if name == 'hakiologin':"),
    ], check_only, check_braces=False)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--kdir", required=True, help="Target mac13_k directory or XNU tree root (NEVER ctx/ directly!)")
    ap.add_argument("--uldir", default=None, help="Optional target mac13_ul directory")
    ap.add_argument("--metal", default=None, help="Optional target HakiosMetalCA.m path")
    ap.add_argument("--sapd", default=None, help="Optional target i16_sapd/f11b_store directory")
    ap.add_argument("--awdl-src", default=DEFAULT_AWDL_SRC, help="Source dir containing vayu_wifi_awdl.c/.h")
    ap.add_argument("--gpu-fair-src", default=DEFAULT_GPU_FAIR_SRC, help="Source path to vayu_gpu_fair.h")
    ap.add_argument("--check", action="store_true", help="Dry-run verification without modifying files")
    args = ap.parse_args()

    # Safety guardrail: refuse to patch read-only ctx/ directory!
    for p in (args.kdir, args.uldir, args.metal, args.sapd):
        if p and "/f38-work/ctx" in os.path.abspath(p):
            sys.exit(f"REFUSED: {p} is inside read-only ctx/!")

    patch_usb(args.kdir, args.check)
    patch_power_thermal(args.kdir, args.check)
    patch_wifi_bt(args.kdir, args.awdl_src, args.check)
    patch_metal_120hz(args.kdir, args.gpu_fair_src, args.metal, args.check)
    patch_camera_and_sapd(args.kdir, args.sapd, args.check)
    patch_mac13_userland(args.uldir, args.check)
    print("\n[DONE] apply_n10_mac13.py completed cleanly!")


if __name__ == "__main__":
    main()
