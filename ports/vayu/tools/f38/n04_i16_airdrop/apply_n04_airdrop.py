#!/usr/bin/env python3
"""
apply_n04_airdrop.py -- Idempotent patcher for HakiOS iOS 16.5 native AirDrop (round f38).

All changes are strictly opt-in behind default-off (=0) boot-args:
  - vayu_airdrop_f38=1   : umbrella enabling all 3 sub-flags below (each remains overridable to 0)
  - vayu_bt_adv_bridge=1 : BLE Continuity 0xfce9/0xfd54 -> legacy HCI 0x2006/0x2008/0x2009/0x200a
                           (=2 also answers 0xfd48 with status 0 + instance 0)
  - vayu_awdl_tx=1       : AWDL WMI_MGMT_TX 64B preview + 0x7006 completion tracking, spec 71B Sync
                           TLV + Election v2 (0x17) + OPCLASS chanseq, DECAP_NATIVE_WIFI (1) RX fix,
                           IFEF_AWDL + in6_domifattach (fe80::), SIOCGIFMEDIA, stack-safe TX
  - vayu_sharingd_fix=1  : init.c bindfs MNT_UNION LaunchDaemons overlay deduplicating
                           com.apple.private.alloy.nearby-idswake (sharingd vs rapportd EPERM)
                           and keeping com.apple.mDNSResponder.reloaded alive for _airdrop._tcp

Usage:
  python3 apply_n04_airdrop.py [--tree DIR] [--ul DIR] [--check]

Tested idempotently on a copy in /tmp/n04_test/. Zero secrets.
"""
import argparse
import os
import shutil
import sys

DEFAULT_TREE = "/mnt/rb3/hakios-spill/i16-f12/tree"
DEFAULT_UL = "/mnt/rb3/hakios-spill/i16-f12/ul/userland/src"
SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))


def copy_header(src_name, dst_path, check_only):
    src_path = os.path.join(SCRIPT_DIR, src_name)
    if not os.path.isfile(src_path):
        raise SystemExit(f"ERROR: missing source header {src_path}")
    src_bytes = open(src_path, "rb").read()
    if os.path.isfile(dst_path) and open(dst_path, "rb").read() == src_bytes:
        print(f"  [SKIP] {dst_path} (already up to date)")
        return
    if check_only:
        print(f"  [CHECK] would install {dst_path} ({len(src_bytes)} bytes)")
        return
    os.makedirs(os.path.dirname(dst_path), exist_ok=True)
    shutil.copyfile(src_path, dst_path)
    print(f"  [INST] {dst_path} ({len(src_bytes)} bytes)")


def patch_file(path, edits, check_only):
    if not os.path.isfile(path):
        raise SystemExit(f"ERROR: target file not found: {path}")
    orig = open(path, "r", encoding="utf-8").read()
    cur = orig
    applied = 0
    skipped = 0

    for tag, sentinel, old, new in edits:
        if sentinel in cur:
            skipped += 1
            continue
        cnt = cur.count(old)
        if cnt != 1:
            raise SystemExit(f"ERROR: {path} [{tag}]: expected 1 match, got {cnt}")
        nxt = cur.replace(old, new, 1)
        ob = cur.count("{") - cur.count("}")
        nb = nxt.count("{") - nxt.count("}")
        if ob != nb:
            raise SystemExit(f"ERROR: {path} [{tag}]: brace balance drift ({ob} -> {nb})")
        cur = nxt
        applied += 1

    if applied == 0:
        print(f"  [SKIP] {path} ({skipped} edit(s) already applied)")
        return
    if check_only:
        print(f"  [CHECK] {path}: {applied} edit(s) ready, {skipped} already present")
        return
    open(path, "w", encoding="utf-8").write(cur)
    print(f"  [OK]   {path}: {applied} edit(s) applied, {skipped} skipped")


def build_bt_edits():
    return [
        (
            "bt_include_adv_bridge",
            "vayu_bt_adv_bridge.h",
            "#include <sys/vayu_bt_leinit.h>\n",
            "#include <sys/vayu_bt_leinit.h>\n#include <sys/vayu_bt_adv_bridge.h>\n",
        ),
        (
            "bt_adv_bridge_state",
            "g_adv_bridge_mode",
            "static struct vayu_bt_leinit_rx g_leinit_rx;\n",
            "static struct vayu_bt_leinit_rx g_leinit_rx;\n"
            "static uint32_t g_adv_bridge_mode;      /* vayu_bt_adv_bridge=1|2 (or vayu_airdrop_f38=1) */\n"
            "static struct vayu_bt_adv_bridge g_adv_bridge;\n"
            "static volatile bool g_adv_bridge_reset_pending;\n"
            "static uint32_t g_adv_bridge_logs;\n",
        ),
        (
            "bt_ble_fix_allow_randaddr2",
            "N04_AIRDROP_F38_RANDADDR2",
            "\t\t\tif (g_randaddr_mode == 0 || g_randaddr_mode == 2) {\n"
            "\t\t\t\tg_randaddr_mode = 1;    /* honest mode 1: translate 0xfd48 -> 0x2005, no fake inst */\n"
            "\t\t\t}\n",
            "\t\t\tif (g_adv_bridge_mode >= 2) {\n"
            "\t\t\t\t/* N04_AIRDROP_F38_RANDADDR2: mode 2 returns instance 0 for 0xfd48 */\n"
            "\t\t\t\tg_randaddr_mode = 2;\n"
            "\t\t\t} else if (g_randaddr_mode == 0 || g_randaddr_mode == 2) {\n"
            "\t\t\t\tg_randaddr_mode = 1;    /* honest mode 1: translate 0xfd48 -> 0x2005, no fake inst */\n"
            "\t\t\t}\n",
        ),
        (
            "bt_kctl_disconnect_reset_bridge",
            "g_adv_bridge_reset_pending = true;",
            "\t\tg_leinit_reset_pending = true; /* the io thread resets at its next clean boundary */\n",
            "\t\tg_leinit_reset_pending = true; /* the io thread resets at its next clean boundary */\n"
            "\t\tg_adv_bridge_reset_pending = true;\n",
        ),
        (
            "bt_rx_filter_adv_bridge",
            "vayu_bt_adv_bridge_rx_filter",
            "\tif (g_leinit_rx.active) {\n",
            "\tif (g_adv_bridge_mode != 0 && (vayu_bt_adv_bridge_has_pending(&g_adv_bridge) || g_adv_bridge.rx_held != 0)) {\n"
            "\t\tuint8_t ab_evts = 0;\n"
            "\t\tuint8_t ab_filtered[BT_TTY_IO_SIZE + 8];\n"
            "\t\tkept = (uint32_t)vayu_bt_adv_bridge_rx_filter(&g_adv_bridge, out, kept,\n"
            "\t\t    ab_filtered, sizeof(ab_filtered), &ab_evts);\n"
            "\t\tmemcpy(out, ab_filtered, kept);\n"
            "\t\tg_ble_adv_on = g_adv_bridge.hw_adv_on;\n"
            "\t\tif (ab_evts != 0 && g_adv_bridge_logs < 64) {\n"
            "\t\t\tg_adv_bridge_logs++;\n"
            "\t\t\tprintf(\"vayu-bt: adv_bridge: controller CC %#06x status %#x (real, hidden; adv=%u ok=%u err=%u)\\n\",\n"
            "\t\t\t    (unsigned)g_adv_bridge.last_cc_opcode, (unsigned)g_adv_bridge.last_cc_status,\n"
            "\t\t\t    g_adv_bridge.hw_adv_on ? 1u : 0u, (unsigned)g_adv_bridge.rx_cc_ok,\n"
            "\t\t\t    (unsigned)g_adv_bridge.rx_cc_err);\n"
            "\t\t}\n"
            "\t}\n"
            "\tif (g_leinit_rx.active) {\n",
        ),
        (
            "bt_randaddr_pause_adv",
            "vayu_bt_adv_bridge_before_randaddr",
            "\tmemcpy(g_randaddr_addr, tx->pkt + 5, 6);\n"
            "\tmemcpy(cmd + 4, g_randaddr_addr, 6);\n"
            "\tg_randaddr_pending = true;\n"
            "\tg_randaddr_sent_us = bt_now_us();\n"
            "\tbt_vsc_tx_emit(out, out_len, cmd, sizeof(cmd));\n",
            "\tmemcpy(g_randaddr_addr, tx->pkt + 5, 6);\n"
            "\tmemcpy(cmd + 4, g_randaddr_addr, 6);\n"
            "\tif (g_adv_bridge_mode != 0) {\n"
            "\t\tuint8_t pause_buf[16];\n"
            "\t\tuint32_t pause_len = 0;\n"
            "\t\tif (vayu_bt_adv_bridge_before_randaddr(&g_adv_bridge, g_randaddr_addr,\n"
            "\t\t    pause_buf, &pause_len, sizeof(pause_buf)) && pause_len != 0) {\n"
            "\t\t\tbt_vsc_tx_emit(out, out_len, pause_buf, pause_len);\n"
            "\t\t\tg_ble_adv_on = g_adv_bridge.hw_adv_on;\n"
            "\t\t}\n"
            "\t}\n"
            "\tg_randaddr_pending = true;\n"
            "\tg_randaddr_sent_us = bt_now_us();\n"
            "\tbt_vsc_tx_emit(out, out_len, cmd, sizeof(cmd));\n",
        ),
        (
            "bt_tx_feed_adv_bridge",
            "vayu_bt_adv_bridge_handle_cmd",
            "\t\t\tif (!tx->streaming && bt_randaddr_tx(tx, out, out_len)) {\n"
            "\t\t\t\t/* sent as a real 0x2005; the answer comes from the RX side */\n"
            "\t\t\t} else if (!tx->streaming &&\n"
            "\t\t\t    bt_vsc_tx_filter(tx->pkt, tx->got) == BT_VSC_PASS) {\n"
            "\t\t\t\tbt_vsc_tx_emit(out, out_len, tx->pkt, tx->got);\n"
            "\t\t\t}\n",
            "\t\t\tif (!tx->streaming && g_adv_bridge_mode != 0) {\n"
            "\t\t\t\tuint8_t ab_cmds[VAYU_BT_ADV_OUT_MAX];\n"
            "\t\t\t\tuint32_t ab_len = 0;\n"
            "\t\t\t\tuint8_t ab_res = vayu_bt_adv_bridge_handle_cmd(&g_adv_bridge,\n"
            "\t\t\t\t    tx->pkt, tx->got, ab_cmds, &ab_len, sizeof(ab_cmds));\n"
            "\t\t\t\tif ((ab_res & VAYU_BT_ADV_RES_ACK_OK) != 0) {\n"
            "\t\t\t\t\tuint16_t ab_op = bt_le16(tx->pkt + 1);\n"
            "\t\t\t\t\tif ((ab_res & VAYU_BT_ADV_RES_EMITTED) != 0 && ab_len != 0) {\n"
            "\t\t\t\t\t\tbt_vsc_tx_emit(out, out_len, ab_cmds, ab_len);\n"
            "\t\t\t\t\t\tg_ble_adv_on = g_adv_bridge.hw_adv_on;\n"
            "\t\t\t\t\t\tif (g_adv_bridge_logs < 64) {\n"
            "\t\t\t\t\t\t\tg_adv_bridge_logs++;\n"
            "\t\t\t\t\t\t\tprintf(\"vayu-bt: adv_bridge: %#06x/sub %#04x -> %uB legacy LE HCI \"\n"
            "\t\t\t\t\t\t\t    \"(adv=%u ad_len=%u continuity=%s)\\n\",\n"
            "\t\t\t\t\t\t\t    (unsigned)ab_op, tx->got > 4 ? (unsigned)tx->pkt[4] : 0u,\n"
            "\t\t\t\t\t\t\t    (unsigned)ab_len, g_adv_bridge.hw_adv_on ? 1u : 0u,\n"
            "\t\t\t\t\t\t\t    (unsigned)g_adv_bridge.adv_data_len,\n"
            "\t\t\t\t\t\t\t    g_adv_bridge.last_continuity_type >= 0 ?\n"
            "\t\t\t\t\t\t\t    bt_continuity_name(g_adv_bridge.last_continuity_type) : \"none\");\n"
            "\t\t\t\t\t\t}\n"
            "\t\t\t\t\t}\n"
            "\t\t\t\t\t/* Empty CC status 0 satisfies _BCM_SubOpcodeChecker (bcm_vsc.c) */\n"
            "\t\t\t\t\tbt_vsc_answer(ab_op, BT_VSC_CC, 0, 0, NULL);\n"
            "\t\t\t\t\ttx->got = 0;\n"
            "\t\t\t\t\ttx->want = 0;\n"
            "\t\t\t\t\ttx->streaming = false;\n"
            "\t\t\t\t\tcontinue;\n"
            "\t\t\t\t}\n"
            "\t\t\t\tvayu_bt_adv_bridge_note_host_cmd(&g_adv_bridge, tx->pkt, tx->got);\n"
            "\t\t\t}\n"
            "\t\t\tif (!tx->streaming && bt_randaddr_tx(tx, out, out_len)) {\n"
            "\t\t\t\t/* sent as a real 0x2005; the answer comes from the RX side */\n"
            "\t\t\t} else if (!tx->streaming &&\n"
            "\t\t\t    bt_vsc_tx_filter(tx->pkt, tx->got) == BT_VSC_PASS) {\n"
            "\t\t\t\tbt_vsc_tx_emit(out, out_len, tx->pkt, tx->got);\n"
            "\t\t\t}\n",
        ),
        (
            "bt_io_thread_reset_bridge",
            "g_adv_bridge_reset_pending = false;",
            "\t\tif (g_leinit_reset_pending) {\n",
            "\t\tif (g_adv_bridge_reset_pending) {\n"
            "\t\t\tg_adv_bridge_reset_pending = false;\n"
            "\t\t\tvayu_bt_adv_bridge_reset(&g_adv_bridge, (uint8_t)g_adv_bridge_mode);\n"
            "\t\t}\n"
            "\t\tif (g_leinit_reset_pending) {\n",
        ),
        (
            "bt_io_thread_use_vsc_path_tty",
            "g_adv_bridge_mode == 0) {\n\t\t\t\t\tfor (uint32_t i = 0; i < queued; i++) {\n\t\t\t\t\t\tbt_h4_tx_byte(in[i], \"tty\");",
            "\t\t\t\tif (g_vsc_mode == 0 && !g_leinit_enabled && g_randaddr_mode == 0 && g_olympic_all_bytes == 0) {\n"
            "\t\t\t\t\tfor (uint32_t i = 0; i < queued; i++) {\n"
            "\t\t\t\t\t\tbt_h4_tx_byte(in[i], \"tty\");",
            "\t\t\t\tif (g_vsc_mode == 0 && !g_leinit_enabled && g_randaddr_mode == 0 && g_olympic_all_bytes == 0 && g_adv_bridge_mode == 0) {\n"
            "\t\t\t\t\tfor (uint32_t i = 0; i < queued; i++) {\n"
            "\t\t\t\t\t\tbt_h4_tx_byte(in[i], \"tty\");",
        ),
        (
            "bt_io_thread_use_vsc_path_kctl",
            "g_adv_bridge_mode == 0) {\n\t\t\t\t\tfor (uint32_t i = 0; i < queued; i++) {\n\t\t\t\t\t\tbt_h4_tx_byte(in[i], \"kctl\");",
            "\t\t\t\tif (g_vsc_mode == 0 && !g_leinit_enabled && g_randaddr_mode == 0 && g_olympic_all_bytes == 0) {\n"
            "\t\t\t\t\tfor (uint32_t i = 0; i < queued; i++) {\n"
            "\t\t\t\t\t\tbt_h4_tx_byte(in[i], \"kctl\");",
            "\t\t\t\tif (g_vsc_mode == 0 && !g_leinit_enabled && g_randaddr_mode == 0 && g_olympic_all_bytes == 0 && g_adv_bridge_mode == 0) {\n"
            "\t\t\t\t\tfor (uint32_t i = 0; i < queued; i++) {\n"
            "\t\t\t\t\t\tbt_h4_tx_byte(in[i], \"kctl\");",
        ),
        (
            "bt_init_parse_adv_bridge",
            "vayu-bt: adv_bridge: mode %u",
            "\tvalue = 0;\n"
            "\tif (PE_parse_boot_argn(\"vayu_bt_randaddr\", &value, sizeof(value))) {\n"
            "\t\tg_randaddr_mode = value > 2 ? 2 : value;\n"
            "\t}\n",
            "\tvalue = 0;\n"
            "\tif (PE_parse_boot_argn(\"vayu_bt_randaddr\", &value, sizeof(value))) {\n"
            "\t\tg_randaddr_mode = value > 2 ? 2 : value;\n"
            "\t}\n"
            "\t{\n"
            "\t\tuint32_t f38 = 0, ab = 0;\n"
            "\t\tif (PE_parse_boot_argn(\"vayu_airdrop_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
            "\t\t\tab = 1;\n"
            "\t\t}\n"
            "\t\tPE_parse_boot_argn(\"vayu_bt_adv_bridge\", &ab, sizeof(ab));\n"
            "\t\tg_adv_bridge_mode = ab > 2 ? 2 : ab;\n"
            "\t\tvayu_bt_adv_bridge_reset(&g_adv_bridge, (uint8_t)g_adv_bridge_mode);\n"
            "\t\tif (g_adv_bridge_mode != 0) {\n"
            "\t\t\tif (g_adv_bridge_mode >= 2 && g_randaddr_mode < 2) {\n"
            "\t\t\t\tg_randaddr_mode = 2;\n"
            "\t\t\t}\n"
            "\t\t\tprintf(\"vayu-bt: adv_bridge: mode %u (0xfce9/0xfd54 -> legacy LE 0x2006/0x2008/0x200a; \"\n"
            "\t\t\t    \"vayu_airdrop_f38=%u)\\n\", (unsigned)g_adv_bridge_mode, (unsigned)f38);\n"
            "\t\t}\n"
            "\t}\n",
        ),
    ]


def build_awdl_edits():
    return [
        (
            "awdl_includes_proto_ipv6",
            "vayu_wifi_awdl_proto.h",
            "#include <net/if_types.h>\n"
            "#include <net/kpi_interface.h>\n"
            "#include <sys/vayu_wifi_awdl.h>\n",
            "#include <net/if_media.h>\n"
            "#include <net/if_types.h>\n"
            "#include <net/kpi_interface.h>\n"
            "#include <netinet6/in6_var.h>\n"
            "#include <sys/vayu_wifi_awdl.h>\n"
            "#include <sys/vayu_wifi_awdl_proto.h>\n",
        ),
        (
            "awdl_mgmt_frame_max_64_and_compl",
            "AWDL_EV_MGMT_TX_COMPL",
            "#define AWDL_EV_MGMT_RX         0x7001U\n"
            "#define AWDL_CMD_MGMT_TX_SEND   0x7008U\n"
            "#define AWDL_TAG_ARRAY_BYTE     0x11U\n"
            "#define AWDL_TAG_MGMT_RX_HDR    0x2cU\n"
            "#define AWDL_TAG_MGMT_TX        0x1a6U\n\n"
            "#define AWDL_MGMT_SLOTS         8U\n"
            "#define AWDL_MGMT_SLOT_SZ       512U\n"
            "#define AWDL_MGMT_FRAME_MAX     384U\n",
            "#define AWDL_EV_MGMT_RX         0x7001U\n"
            "#define AWDL_EV_MGMT_TX_COMPL   0x7006U\n"
            "#define AWDL_CMD_MGMT_TX_SEND   0x7008U\n"
            "#define AWDL_TAG_ARRAY_BYTE     0x11U\n"
            "#define AWDL_TAG_MGMT_RX_HDR    0x2cU\n"
            "#define AWDL_TAG_MGMT_TX        0x1a6U\n"
            "#define AWDL_DESC_TAG_MASK      0xff000000U\n"
            "#define AWDL_DESC_TAG_MAGIC     0x5a000000U\n\n"
            "#define AWDL_MGMT_SLOTS         8U\n"
            "#define AWDL_MGMT_SLOT_SZ       512U\n"
            "#define AWDL_MGMT_FRAME_MAX     64U     /* WMI_TLV_MGMT_TX_FRAME_MAX_LEN on WCN3990 */\n",
        ),
        (
            "awdl_tx_lock_and_state_fields",
            "N04_AIRDROP_F38_AWDL_STATE",
            "static LCK_GRP_DECLARE(awdl_mgmt_lck_grp, \"vayu-wifi-awdl-mgmt\");\n"
            "static LCK_MTX_DECLARE(awdl_mgmt_lock, &awdl_mgmt_lck_grp);\n",
            "static LCK_GRP_DECLARE(awdl_mgmt_lck_grp, \"vayu-wifi-awdl-mgmt\");\n"
            "static LCK_MTX_DECLARE(awdl_mgmt_lock, &awdl_mgmt_lck_grp);\n"
            "static LCK_GRP_DECLARE(awdl_tx_lck_grp, \"vayu-wifi-awdl-tx\");\n"
            "static LCK_MTX_DECLARE(awdl_tx_lock, &awdl_tx_lck_grp);\n"
            "/* N04_AIRDROP_F38_AWDL_STATE: stack-safe static TX/RX staging + vayu_awdl_tx gate */\n"
            "static uint8_t awdl_eth_tx_buf[VAYU_AWDL_MTU + ETHER_HDR_LEN + 16];\n"
            "static uint8_t awdl_80211_tx_buf[40 + VAYU_AWDL_MTU + 16];\n"
            "static int32_t awdl_tx_gate = -1;\n"
            "static bool awdl_ipv6_ready;\n"
            "static uint32_t awdl_mgmt_tx_ok;\n"
            "static uint32_t awdl_mgmt_tx_fail;\n"
            "static struct awdl_proto_state awdl_proto;\n"
            "\n"
            "static bool\n"
            "awdl_tx_enabled(void)\n"
            "{\n"
            "\tif (awdl_tx_gate < 0) {\n"
            "\t\tuint32_t v = 0, f38 = 0;\n"
            "\t\tif (PE_parse_boot_argn(\"vayu_airdrop_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
            "\t\t\tv = 1;\n"
            "\t\t}\n"
            "\t\tPE_parse_boot_argn(\"vayu_awdl_tx\", &v, sizeof(v));\n"
            "\t\tawdl_tx_gate = (v != 0) ? 1 : 0;\n"
            "\t}\n"
            "\treturn awdl_tx_gate > 0;\n"
            "}\n",
        ),
        (
            "awdl_enabled_umbrella",
            "N04_AIRDROP_F38_AWDL_UMBRELLA",
            "bool\n"
            "vayu_awdl_enabled(void)\n"
            "{\n"
            "\tif (awdl.boot_checked < 0) {\n"
            "\t\tuint32_t v = 0;\n"
            "\t\tawdl.boot_checked = (PE_parse_boot_argn(\"vayu_wifi_awdl\", &v, sizeof(v)) && v != 0) ? (int)v : 0;\n"
            "\t}\n"
            "\treturn awdl.boot_checked != 0;\n"
            "}\n",
            "bool\n"
            "vayu_awdl_enabled(void)\n"
            "{\n"
            "\tif (awdl.boot_checked < 0) {\n"
            "\t\t/* N04_AIRDROP_F38_AWDL_UMBRELLA */\n"
            "\t\tuint32_t v = 0, f38 = 0;\n"
            "\t\tif (PE_parse_boot_argn(\"vayu_airdrop_f38\", &f38, sizeof(f38)) && f38 != 0) {\n"
            "\t\t\tv = 1;\n"
            "\t\t}\n"
            "\t\tPE_parse_boot_argn(\"vayu_wifi_awdl\", &v, sizeof(v));\n"
            "\t\tawdl.boot_checked = (v != 0) ? (int)v : 0;\n"
            "\t}\n"
            "\treturn awdl.boot_checked != 0;\n"
            "}\n",
        ),
        (
            "awdl_mgmt_tx_desc_tag_and_len",
            "desc_id = AWDL_DESC_TAG_MAGIC |",
            "\tbuf_len = ((len < AWDL_MGMT_FRAME_MAX ? len : AWDL_MGMT_FRAME_MAX) + 3U) & ~3U;\n"
            "\tawdl.desc++;\n"
            "\tslot = awdl.desc % AWDL_MGMT_SLOTS;\n"
            "\td = (volatile uint8_t *)(awdl.mgmt_va + slot * AWDL_MGMT_SLOT_SZ);\n"
            "\tfor (i = 0; i < AWDL_MGMT_SLOT_SZ; i++) {\n"
            "\t\td[i] = 0;\n"
            "\t}\n"
            "\tfor (i = 0; i < len; i++) {\n"
            "\t\td[i] = f[i];\n"
            "\t}\n"
            "\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
            "\tpa = awdl.mgmt_pa + slot * AWDL_MGMT_SLOT_SZ;\n\n"
            "\tp = m;\n"
            "\tp = awdl_put32(p, AWDL_CMD_MGMT_TX_SEND);\n"
            "\tp = awdl_put32(p, (AWDL_TAG_MGMT_TX << 16) | 28U);\n"
            "\tp = awdl_put32(p, 0U);                  /* vdev 0 (shared radio STA vdev) */\n"
            "\tp = awdl_put32(p, awdl.desc);           /* desc_id */\n"
            "\tp = awdl_put32(p, chanfreq);            /* social channel frequency (MHz) or 0 */\n"
            "\tp = awdl_put32(p, (uint32_t)pa);\n"
            "\tp = awdl_put32(p, (uint32_t)(pa >> 32));\n"
            "\tp = awdl_put32(p, len);\n"
            "\tp = awdl_put32(p, len < AWDL_MGMT_FRAME_MAX ? len : AWDL_MGMT_FRAME_MAX);\n"
            "\tp = awdl_put32(p, (AWDL_TAG_ARRAY_BYTE << 16) | buf_len);\n"
            "\tmemset(p, 0, buf_len);\n"
            "\tmemcpy(p, f, len < AWDL_MGMT_FRAME_MAX ? len : AWDL_MGMT_FRAME_MAX);\n"
            "\tp += buf_len;\n",
            "\tuint32_t preview = len < AWDL_MGMT_FRAME_MAX ? len : AWDL_MGMT_FRAME_MAX;\n"
            "\tuint32_t desc_id;\n"
            "\tbuf_len = (preview + 3U) & ~3U;\n"
            "\tawdl.desc++;\n"
            "\tdesc_id = AWDL_DESC_TAG_MAGIC | (awdl.desc & 0x00ffffffU);\n"
            "\tslot = awdl.desc % AWDL_MGMT_SLOTS;\n"
            "\td = (volatile uint8_t *)(awdl.mgmt_va + slot * AWDL_MGMT_SLOT_SZ);\n"
            "\tfor (i = 0; i < AWDL_MGMT_SLOT_SZ; i++) {\n"
            "\t\td[i] = i < len ? f[i] : 0;\n"
            "\t}\n"
            "\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n"
            "\tpa = awdl.mgmt_pa + slot * AWDL_MGMT_SLOT_SZ;\n\n"
            "\tp = m;\n"
            "\tp = awdl_put32(p, AWDL_CMD_MGMT_TX_SEND);\n"
            "\tp = awdl_put32(p, (AWDL_TAG_MGMT_TX << 16) | 28U);\n"
            "\tp = awdl_put32(p, 0U);                  /* vdev 0 (shared radio STA vdev) */\n"
            "\tp = awdl_put32(p, desc_id);             /* tagged desc_id for 0x7006 matching */\n"
            "\tp = awdl_put32(p, chanfreq);            /* social channel frequency (MHz) or 0 */\n"
            "\tp = awdl_put32(p, (uint32_t)pa);\n"
            "\tp = awdl_put32(p, (uint32_t)(pa >> 32));\n"
            "\tp = awdl_put32(p, len);\n"
            "\tp = awdl_put32(p, buf_len);             /* 4-byte padded inline preview <= 64B */\n"
            "\tp = awdl_put32(p, (AWDL_TAG_ARRAY_BYTE << 16) | buf_len);\n"
            "\tmemset(p, 0, buf_len);\n"
            "\tmemcpy(p, f, preview);\n"
            "\tp += buf_len;\n",
        ),
        (
            "awdl_reset_proto_state",
            "memset(&awdl_proto, 0, sizeof(awdl_proto));",
            "\tmemset(awdl.peers, 0, sizeof(awdl.peers));\n"
            "\tawdl_derive_mac(NULL);\n",
            "\tmemset(awdl.peers, 0, sizeof(awdl.peers));\n"
            "\tmemset(&awdl_proto, 0, sizeof(awdl_proto));\n"
            "\tawdl_mgmt_tx_ok = 0;\n"
            "\tawdl_mgmt_tx_fail = 0;\n"
            "\tawdl_derive_mac(NULL);\n",
        ),
        (
            "awdl_build_af_use_proto",
            "awdl_proto_build_af(&awdl_proto",
            "\tif (cap < 256) {\n"
            "\t\treturn 0;\n"
            "\t}\n",
            "\tif (awdl_tx_enabled()) {\n"
            "\t\tuint32_t n;\n"
            "\t\tlck_mtx_lock(&awdl_lock);\n"
            "\t\tmemcpy(awdl_proto.mac, awdl.mac, 6);\n"
            "\t\tmemcpy(awdl_proto.master_addr, awdl.master_addr, 6);\n"
            "\t\tmemcpy(awdl_proto.sync_addr, awdl.is_master ? awdl.mac : awdl.master_addr, 6);\n"
            "\t\tawdl_proto.chan = awdl.chan;\n"
            "\t\tawdl_proto.freq = awdl.freq;\n"
            "\t\tawdl_proto.is_master = awdl.is_master;\n"
            "\t\tawdl_proto.self_metric = awdl.self_metric;\n"
            "\t\tawdl_proto.master_metric = awdl.master_metric;\n"
            "\t\tawdl_proto.self_counter = awdl.self_counter;\n"
            "\t\tawdl_proto.master_counter = awdl.master_counter;\n"
            "\t\tawdl_proto.distance = awdl.distance;\n"
            "\t\tawdl_proto.election_id = awdl.election_id;\n"
            "\t\tawdl_proto.aw_seq = (uint16_t)(aw_seq - 1U);\n"
            "\t\tn = awdl_proto_build_af(&awdl_proto, buf, cap, subtype, awdl_now_tu());\n"
            "\t\tawdl.aw_seq = awdl_proto.aw_seq;\n"
            "\t\tlck_mtx_unlock(&awdl_lock);\n"
            "\t\treturn n;\n"
            "\t}\n"
            "\tif (cap < 256) {\n"
            "\t\treturn 0;\n"
            "\t}\n",
        ),
        (
            "awdl_parse_af_elec_v2",
            "awdl_proto_parse_af(f, flen",
            "\t/* 24B 802.11 header + 4B vendor OUI + 12B AWDL fixed header = 40B minimum */\n"
            "\tif (flen < 40) return false;\n",
            "\t/* 24B 802.11 header + 4B vendor OUI + 12B AWDL fixed header = 40B minimum */\n"
            "\tif (flen < 40) return false;\n"
            "\tif (awdl_tx_enabled()) {\n"
            "\t\tstruct awdl_proto_parsed_af paf;\n"
            "\t\tif (!awdl_proto_parse_af(f, flen, awdl.chan, &paf)) return false;\n"
            "\t\tnow = awdl_now_ms();\n"
            "\t\tlck_mtx_lock(&awdl_lock);\n"
            "\t\tawdl.af_rx++;\n"
            "\t\tmemcpy(awdl_proto.mac, awdl.mac, 6);\n"
            "\t\tawdl_proto.self_metric = awdl.self_metric;\n"
            "\t\tawdl_proto.self_counter = awdl.self_counter;\n"
            "\t\tuint32_t act_peers = 0;\n"
            "\t\tbool is_new = awdl_proto_peer_update(&awdl_proto, &paf, rssi, now, &act_peers);\n"
            "\t\tmemcpy(awdl.master_addr, awdl_proto.master_addr, 6);\n"
            "\t\tawdl.master_metric = awdl_proto.master_metric;\n"
            "\t\tawdl.master_counter = awdl_proto.master_counter;\n"
            "\t\tawdl.distance = awdl_proto.distance;\n"
            "\t\tawdl.is_master = awdl_proto.is_master;\n"
            "\t\tfor (unsigned i = 0; i < VAYU_AWDL_MAX_PEERS; i++) {\n"
            "\t\t\tawdl.peers[i].used = awdl_proto.peers[i].used;\n"
            "\t\t\tmemcpy(awdl.peers[i].mac, awdl_proto.peers[i].mac, 6);\n"
            "\t\t\tmemcpy(awdl.peers[i].master_addr, awdl_proto.peers[i].master_addr, 6);\n"
            "\t\t\tawdl.peers[i].master_metric = awdl_proto.peers[i].master_metric;\n"
            "\t\t\tawdl.peers[i].self_metric = awdl_proto.peers[i].self_metric;\n"
            "\t\t\tawdl.peers[i].master_counter = awdl_proto.peers[i].master_counter;\n"
            "\t\t\tawdl.peers[i].distance = awdl_proto.peers[i].distance;\n"
            "\t\t\tawdl.peers[i].rssi = awdl_proto.peers[i].rssi;\n"
            "\t\t\tawdl.peers[i].channel = awdl_proto.peers[i].channel;\n"
            "\t\t\tawdl.peers[i].version = awdl_proto.peers[i].version;\n"
            "\t\t\tawdl.peers[i].device_class = awdl_proto.peers[i].device_class;\n"
            "\t\t\tawdl.peers[i].last_ms = awdl_proto.peers[i].last_ms;\n"
            "\t\t}\n"
            "\t\tif (is_new && awdl.log != NULL) {\n"
            "\t\t\tawdl.log(\"vayu-wifi: awdl: peer discovered xx:xx:xx:xx:%02x:%02x ch=%u rssi=%d metric=%u v2=%u (peers=%u)\\n\",\n"
            "\t\t\t    paf.sa[4], paf.sa[5], paf.channel, (int)rssi, paf.master_metric,\n"
            "\t\t\t    paf.has_elec_v2 ? 1u : 0u, act_peers);\n"
            "\t\t}\n"
            "\t\tlck_mtx_unlock(&awdl_lock);\n"
            "\t\treturn true;\n"
            "\t}\n",
        ),
        (
            "awdl_wmi_rx_compl_tracking",
            "if (event_id == AWDL_EV_MGMT_TX_COMPL && awdl_tx_enabled())",
            "\tif (!awdl.on || event_id != AWDL_EV_MGMT_RX || p == NULL || len < 8) {\n"
            "\t\treturn 0;\n"
            "\t}\n",
            "\tif (!awdl.on || p == NULL || len < 8) {\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\tif (event_id == AWDL_EV_MGMT_TX_COMPL && awdl_tx_enabled()) {\n"
            "\t\t/* WMI_TLV_MGMT_TX_COMPLETION_EVENTID: TLV header (4B) + desc_id(0), pdev(4), status(8) */\n"
            "\t\tuint32_t tlen = awdl_rd16(p);\n"
            "\t\tif (len >= 16 && tlen >= 12) {\n"
            "\t\t\tuint32_t desc_id = awdl_rd32(p + 4);\n"
            "\t\t\tuint32_t status = awdl_rd32(p + 12);\n"
            "\t\t\tif ((desc_id & AWDL_DESC_TAG_MASK) == AWDL_DESC_TAG_MAGIC) {\n"
            "\t\t\t\tif (status == 0) awdl_mgmt_tx_ok++;\n"
            "\t\t\t\telse awdl_mgmt_tx_fail++;\n"
            "\t\t\t\treturn 1;\n"
            "\t\t\t}\n"
            "\t\t}\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\tif (event_id != AWDL_EV_MGMT_RX) {\n"
            "\t\treturn 0;\n"
            "\t}\n",
        ),
        (
            "awdl_ifnet_output_stack_safe_and_en0_safe",
            "awdl_proto_encap_eth",
            "static errno_t\n"
            "awdl_ifnet_output(ifnet_t ifp, mbuf_t m)\n"
            "{\n"
            "\tuint8_t eth[VAYU_AWDL_MTU + ETHER_HDR_LEN + 16];\n"
            "\tuint8_t f80211[24 + 8 + 8 + VAYU_AWDL_MTU + 16];\n"
            "\tsize_t len;\n"
            "\tuint16_t etype, dseq;\n"
            "\tuint8_t *p;\n"
            "\tint rc;\n\n"
            "\tif (m == NULL) return 0;\n"
            "\tlen = mbuf_pkthdr_len(m);\n"
            "\tif (!awdl.on || !awdl.up || len < ETHER_HDR_LEN || len > VAYU_AWDL_MTU + ETHER_HDR_LEN) {\n"
            "\t\tawdl.data_drop++;\n"
            "\t\tmbuf_freem(m);\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\tif (mbuf_copydata(m, 0, len, eth) != 0) {\n"
            "\t\tawdl.data_drop++;\n"
            "\t\tmbuf_freem(m);\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\tbpf_tap_out(ifp, DLT_EN10MB, m, NULL, 0);\n"
            "\tmbuf_freem(m);\n\n"
            "\t/*\n"
            "\t * Encapsulate into 802.11 AWDL Data frame:\n"
            "\t *  - 24B 802.11 Data header: ToDS=0/FromDS=0, addr1=DA, addr2=awdl_mac, addr3=00:25:00:ff:94:73\n"
            "\t *  - 8B Apple AWDL LLC/SNAP: aa aa 03 00 17 f2 08 00\n"
            "\t *  - 8B AWDL Data header: 03 04 <seq LE16> 00 00 <ethertype BE16>\n"
            "\t *  - Payload (IPv6 packet, etc.)\n"
            "\t */\n"
            "\tetype = (uint16_t)(((uint16_t)eth[12] << 8) | eth[13]);\n"
            "\tlck_mtx_lock(&awdl_lock);\n"
            "\tdseq = ++awdl.data_seq;\n"
            "\tmemset(f80211, 0, 40);\n"
            "\tf80211[0] = 0x08; f80211[1] = 0x00;     /* Data frame, IBSS/P2P (ToDS=0 FromDS=0) */\n"
            "\tmemcpy(f80211 + 4, eth, 6);             /* addr1 = DA (multicast ff02::fb or peer MAC) */\n"
            "\tmemcpy(f80211 + 10, awdl.mac, 6);       /* addr2 = SA */\n"
            "\tmemcpy(f80211 + 16, awdl_bssid_const, 6); /* addr3 = 00:25:00:ff:94:73 */\n"
            "\tlck_mtx_unlock(&awdl_lock);\n\n"
            "\tp = f80211 + 24;\n"
            "\tmemcpy(p, awdl_snap_hdr, 8);\n"
            "\tp += 8;\n"
            "\tp[0] = 0x03; p[1] = 0x04;               /* AWDL Data header type/version */\n"
            "\tp[2] = (uint8_t)dseq; p[3] = (uint8_t)(dseq >> 8);\n"
            "\tp[4] = 0x00; p[5] = 0x00;\n"
            "\tp[6] = (uint8_t)(etype >> 8); p[7] = (uint8_t)etype;\n"
            "\tp += 8;\n"
            "\tmemcpy(p, eth + ETHER_HDR_LEN, len - ETHER_HDR_LEN);\n"
            "\tp += (len - ETHER_HDR_LEN);\n\n"
            "\t/* Transmit clear over HTT data ring on vdev 0 (honest count on error/unassociated). */\n"
            "\trc = vayu_scan_tx_frame_vdev(f80211, (uint32_t)(p - f80211), true, 0);\n"
            "\tif (rc == 0) {\n"
            "\t\tawdl.data_tx++;\n"
            "\t} else {\n"
            "\t\tawdl.data_drop++;\n"
            "\t}\n"
            "\treturn 0;\n"
            "}\n",
            "static errno_t\n"
            "awdl_ifnet_output(ifnet_t ifp, mbuf_t m)\n"
            "{\n"
            "\tsize_t len;\n"
            "\tuint32_t flen;\n"
            "\tbool is_mcast, has_peer;\n"
            "\tint rc;\n\n"
            "\tif (m == NULL) return 0;\n"
            "\tlen = mbuf_pkthdr_len(m);\n"
            "\tif (!awdl.on || !awdl.up || len <= ETHER_HDR_LEN || len > VAYU_AWDL_MTU + ETHER_HDR_LEN) {\n"
            "\t\tawdl.data_drop++;\n"
            "\t\tmbuf_freem(m);\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\tbpf_tap_out(ifp, DLT_EN10MB, m, NULL, 0);\n"
            "\tlck_mtx_lock(&awdl_tx_lock);\n"
            "\tif (mbuf_copydata(m, 0, len, awdl_eth_tx_buf) != 0) {\n"
            "\t\tlck_mtx_unlock(&awdl_tx_lock);\n"
            "\t\tawdl.data_drop++;\n"
            "\t\tmbuf_freem(m);\n"
            "\t\treturn 0;\n"
            "\t}\n\n"
            "\tis_mcast = (awdl_eth_tx_buf[0] & 0x01U) != 0;\n"
            "\tlck_mtx_lock(&awdl_lock);\n"
            "\thas_peer = false;\n"
            "\tfor (unsigned i = 0; i < VAYU_AWDL_MAX_PEERS; i++) {\n"
            "\t\tif (awdl.peers[i].used) { has_peer = true; break; }\n"
            "\t}\n"
            "\tmemcpy(awdl_proto.mac, awdl.mac, 6);\n"
            "\tawdl_proto.data_seq = awdl.data_seq;\n"
            "\tflen = awdl_proto_encap_eth(&awdl_proto, awdl_eth_tx_buf, (uint32_t)len,\n"
            "\t    awdl_80211_tx_buf, (uint32_t)sizeof(awdl_80211_tx_buf));\n"
            "\tawdl.data_seq = awdl_proto.data_seq;\n"
            "\tlck_mtx_unlock(&awdl_lock);\n\n"
            "\tif (flen == 0 || !awdl_tx_enabled()) {\n"
            "\t\tlck_mtx_unlock(&awdl_tx_lock);\n"
            "\t\tawdl.data_drop++;\n"
            "\t\tmbuf_freem(m);\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\t/* Protect en0 STA roam_fix: do not inject unicast HTT TX when no AWDL peer is active. */\n"
            "\tif (!has_peer && !is_mcast) {\n"
            "\t\tlck_mtx_unlock(&awdl_tx_lock);\n"
            "\t\tawdl.data_drop++;\n"
            "\t\tmbuf_freem(m);\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\trc = vayu_scan_tx_frame_vdev(awdl_80211_tx_buf, flen, true, 0);\n"
            "\tlck_mtx_unlock(&awdl_tx_lock);\n"
            "\tmbuf_freem(m);\n"
            "\tif (rc == 0) {\n"
            "\t\tawdl.data_tx++;\n"
            "\t} else {\n"
            "\t\tawdl.data_drop++;\n"
            "\t}\n"
            "\treturn 0;\n"
            "}\n",
        ),
        (
            "awdl_rx_data_native_wifi_fix",
            "awdl_proto_decap_80211",
            "int\n"
            "vayu_awdl_rx_data(const uint8_t *f, uint32_t len, uint32_t decap, uint32_t hdr)\n"
            "{\n"
            "\tconst uint8_t *da, *sa, *body;\n"
            "\tuint32_t blen;\n"
            "\tuint16_t etype;\n"
            "\tmbuf_t m = NULL;\n"
            "\tuint8_t *out;\n"
            "\tstruct ifnet_stat_increment_param stats;\n\n"
            "\tif (!awdl.on || !awdl.attached || awdl.ifp == NULL || f == NULL) {\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\tif (decap != 0 || hdr < 24 || len < hdr + 16) {\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\t/* Match Apple AWDL BSSID (addr3) OR Apple AWDL LLC/SNAP (aa:aa:03:00:17:f2:08:00) */\n"
            "\tif (memcmp(f + hdr, awdl_snap_hdr, 8) != 0) {\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\t/* AWDL Data header: 8B starting at f + hdr + 8; ethertype at +14..+15 (BE16) */\n"
            "\tbody = f + hdr + 16;\n"
            "\tblen = len - (hdr + 16);\n"
            "\tif (blen == 0 || blen > VAYU_AWDL_MTU) {\n"
            "\t\treturn 1;\n"
            "\t}\n"
            "\tda = f + 4;\n"
            "\tsa = f + 10;\n"
            "\tetype = (uint16_t)(((uint16_t)f[hdr + 14] << 8) | f[hdr + 15]);\n\n"
            "\tif (mbuf_allocpacket(MBUF_DONTWAIT, ETHER_HDR_LEN + blen, NULL, &m) != 0 || m == NULL) {\n"
            "\t\tawdl.data_drop++;\n"
            "\t\treturn 1;\n"
            "\t}\n"
            "\tout = mbuf_data(m);\n"
            "\tmemcpy(out, da, 6);\n"
            "\tmemcpy(out + 6, sa, 6);\n"
            "\tout[12] = (uint8_t)(etype >> 8);\n"
            "\tout[13] = (uint8_t)etype;\n"
            "\tmemcpy(out + ETHER_HDR_LEN, body, blen);\n",
            "int\n"
            "vayu_awdl_rx_data(const uint8_t *f, uint32_t len, uint32_t decap, uint32_t hdr)\n"
            "{\n"
            "\tstatic uint8_t rx_eth[ETHER_HDR_LEN + VAYU_AWDL_MTU + 16];\n"
            "\tuint32_t elen, blen;\n"
            "\tuint16_t etype = 0, dseq = 0;\n"
            "\tmbuf_t m = NULL;\n"
            "\tuint8_t *out;\n"
            "\tstruct ifnet_stat_increment_param stats;\n\n"
            "\tif (!awdl.on || !awdl.attached || awdl.ifp == NULL || f == NULL) {\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\t/* Accept DECAP_RAW (0), DECAP_NATIVE_WIFI (1 -- WCN3990 default!), and DECAP_8023 (3). */\n"
            "\telen = awdl_proto_decap_80211(f, len, decap, hdr, rx_eth, (uint32_t)sizeof(rx_eth), &etype, &dseq);\n"
            "\tif (elen <= ETHER_HDR_LEN) {\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\tblen = elen - ETHER_HDR_LEN;\n"
            "\tif (mbuf_allocpacket(MBUF_DONTWAIT, elen, NULL, &m) != 0 || m == NULL) {\n"
            "\t\tawdl.data_drop++;\n"
            "\t\treturn 1;\n"
            "\t}\n"
            "\tout = mbuf_data(m);\n"
            "\tmemcpy(out, rx_eth, elen);\n",
        ),
        (
            "awdl_ifnet_ioctl_media",
            "SIOCGIFMEDIA64",
            "\tcase SIOCSIFMTU: {\n"
            "\t\tstruct ifreq *ifr = (struct ifreq *)data;\n"
            "\t\tif (ifr != NULL && ifr->ifr_mtu >= 1280 && ifr->ifr_mtu <= ETHERMTU) {\n"
            "\t\t\tifnet_set_mtu(ifp, (u_int32_t)ifr->ifr_mtu);\n"
            "\t\t\treturn 0;\n"
            "\t\t}\n"
            "\t\treturn EINVAL;\n"
            "\t}\n"
            "\tdefault:\n",
            "\tcase SIOCGIFMEDIA32:\n"
            "\tcase SIOCGIFMEDIA64: {\n"
            "\t\tconst int media[] = { IFM_IEEE80211 | IFM_AUTO };\n"
            "\t\tstruct ifmediareq *mr = (struct ifmediareq *)data;\n"
            "\t\tuser_addr_t list = (cmd == SIOCGIFMEDIA64) ? ((struct ifmediareq64 *)mr)->ifmu_ulist :\n"
            "\t\t    CAST_USER_ADDR_T(((struct ifmediareq32 *)mr)->ifmu_ulist);\n"
            "\t\tmr->ifm_active = mr->ifm_current = media[0];\n"
            "\t\tmr->ifm_mask = 0;\n"
            "\t\tmr->ifm_status = IFM_AVALID | (awdl.up ? IFM_ACTIVE : 0);\n"
            "\t\terrno_t merr = 0;\n"
            "\t\tif (list != USER_ADDR_NULL && mr->ifm_count > 0) {\n"
            "\t\t\tmerr = copyout(media, list, sizeof(media));\n"
            "\t\t}\n"
            "\t\tmr->ifm_count = 1;\n"
            "\t\treturn merr;\n"
            "\t}\n"
            "\tcase SIOCGIFDEVMTU: {\n"
            "\t\tstruct ifreq *ifr = (struct ifreq *)data;\n"
            "\t\tifr->ifr_devmtu.ifdm_current = ifnet_mtu(ifp);\n"
            "\t\tifr->ifr_devmtu.ifdm_max = ETHERMTU;\n"
            "\t\tifr->ifr_devmtu.ifdm_min = 1280;\n"
            "\t\treturn 0;\n"
            "\t}\n"
            "\tcase SIOCSIFMTU: {\n"
            "\t\tstruct ifreq *ifr = (struct ifreq *)data;\n"
            "\t\tif (ifr != NULL && ifr->ifr_mtu >= 1280 && ifr->ifr_mtu <= ETHERMTU) {\n"
            "\t\t\tifnet_set_mtu(ifp, (u_int32_t)ifr->ifr_mtu);\n"
            "\t\t\treturn 0;\n"
            "\t\t}\n"
            "\t\treturn EINVAL;\n"
            "\t}\n"
            "\tdefault:\n",
        ),
        (
            "awdl_iface_create_eflags_and_ipv6",
            "in6_domifattach(ifp)",
            "\t(void)ifnet_set_lladdr(ifp, awdl.mac, ETHER_ADDR_LEN);\n\n"
            "\terr = ifnet_attach(ifp, NULL);\n"
            "\tif (err != 0) {\n"
            "\t\tifnet_release(ifp);\n"
            "\t\treturn err;\n"
            "\t}\n"
            "\tbpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);\n",
            "\t(void)ifnet_set_lladdr(ifp, awdl.mac, ETHER_ADDR_LEN);\n"
            "\tif (awdl_tx_enabled()) {\n"
            "\t\t/* Native AWDL eflag + ensure IPv6 fe80:: link-local is enabled (even with vayu_ipv4_only=1 on en0) */\n"
            "\t\t(void)ifnet_set_eflags(ifp, IFEF_AWDL, IFEF_AWDL | IFEF_IPV6_DISABLED | IFEF_NOAUTOIPV6LL);\n"
            "\t}\n\n"
            "\terr = ifnet_attach(ifp, NULL);\n"
            "\tif (err != 0) {\n"
            "\t\tifnet_release(ifp);\n"
            "\t\treturn err;\n"
            "\t}\n"
            "\tbpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);\n"
            "\tif (awdl_tx_enabled()) {\n"
            "\t\terrno_t v6err = in6_domifattach(ifp);\n"
            "\t\tawdl_ipv6_ready = (v6err == 0 || v6err == EEXIST);\n"
            "\t\tif (awdl.log != NULL) {\n"
            "\t\t\tawdl.log(\"vayu-wifi: awdl0: IFEF_AWDL + PF_INET6 (fe80::) attach: %d (%s)\\n\",\n"
            "\t\t\t    v6err, awdl_ipv6_ready ? \"ready\" : \"err\");\n"
            "\t\t}\n"
            "\t}\n",
        ),
        (
            "awdl_poll_tx_gate",
            "if (!awdl_tx_enabled()) return;",
            "\tflen = awdl_build_action_frame(frame, sizeof(frame), subtype);\n"
            "\tif (flen != 0 && awdl_mgmt_tx(frame, flen, freq) == 0) {\n",
            "\tif (!awdl_tx_enabled()) return;\n"
            "\t/* When en0 STA is already on the same social channel, chanfreq=0 avoids off-channel dwell. */\n"
            "\tflen = awdl_build_action_frame(frame, sizeof(frame), subtype);\n"
            "\tif (flen != 0 && awdl_mgmt_tx(frame, flen, freq) == 0) {\n",
        ),
        (
            "awdl_ctl_sysctl_diag",
            "tx_ok=%u tx_fail=%u",
            "\t\tsnprintf(buf, sizeof(buf),\n"
            "\t\t    \"on=%u up=%u ch=%u role=%s peers=%u psf_tx=%u mif_tx=%u af_rx=%u tx=%u rx=%u drop=%u err=%u mac=..%02x:%02x\",\n"
            "\t\t    st.enabled ? 1 : 0, st.up ? 1 : 0, st.chan,\n"
            "\t\t    st.is_master ? \"master\" : \"slave\",\n"
            "\t\t    st.peer_count, st.psf_tx, st.mif_tx, st.af_rx,\n"
            "\t\t    st.data_tx, st.data_rx, st.data_drop, st.mgmt_tx_err,\n"
            "\t\t    st.mac[4], st.mac[5]);\n",
            "\t\tsnprintf(buf, sizeof(buf),\n"
            "\t\t    \"on=%u up=%u txen=%u v6=%u ch=%u role=%s peers=%u psf=%u mif=%u tx_ok=%u tx_fail=%u af_rx=%u tx=%u rx=%u drop=%u mac=..%02x:%02x\",\n"
            "\t\t    st.enabled ? 1 : 0, st.up ? 1 : 0, awdl_tx_enabled() ? 1 : 0, awdl_ipv6_ready ? 1 : 0,\n"
            "\t\t    st.chan, st.is_master ? \"master\" : \"slave\",\n"
            "\t\t    st.peer_count, st.psf_tx, st.mif_tx, awdl_mgmt_tx_ok, awdl_mgmt_tx_fail, st.af_rx,\n"
            "\t\t    st.data_tx, st.data_rx, st.data_drop, st.mac[4], st.mac[5]);\n",
        ),
    ]


def build_wifi_edits():
    return [
        (
            "wifi_log_airdrop_f38_bootargs",
            "vayu_airdrop_f38",
            "\tif (vayu_ap_mode != 0) {\n"
            "\t\tsay(\"vayu-wifi: ap: vayu_wifi_ap=%u (WCN3990 SoftAP vdev %u)\\n\", vayu_ap_mode, VAYU_AP_VDEV_ID);\n"
            "\t}\n",
            "\tif (vayu_ap_mode != 0) {\n"
            "\t\tsay(\"vayu-wifi: ap: vayu_wifi_ap=%u (WCN3990 SoftAP vdev %u)\\n\", vayu_ap_mode, VAYU_AP_VDEV_ID);\n"
            "\t}\n"
            "\t{\n"
            "\t\tuint32_t f38 = 0, awdl_tx = 0;\n"
            "\t\tPE_parse_boot_argn(\"vayu_airdrop_f38\", &f38, sizeof(f38));\n"
            "\t\tawdl_tx = f38 != 0 ? 1U : 0U;\n"
            "\t\tPE_parse_boot_argn(\"vayu_awdl_tx\", &awdl_tx, sizeof(awdl_tx));\n"
            "\t\tif (f38 != 0 || awdl_tx != 0) {\n"
            "\t\t\tsay(\"vayu-wifi: awdl: f38=%u awdl_tx=%u (64B WMI mgmt, 71B Sync TLV, Election v2, DECAP_NATIVE_WIFI, IPv6 fe80::)\\n\",\n"
            "\t\t\t    f38, awdl_tx);\n"
            "\t\t}\n"
            "\t}\n",
        ),
    ]


def build_init_edits():
    helper = (
        "/* ---- n04 AirDrop f38 (vayu_sharingd_fix=1 / vayu_airdrop_f38=1, default 0) ---------------- */\n"
        "#include \"vayu_airdrop_plist.h\"\n\n"
        "static int\n"
        "airdrop_write_file(const char *path, const char *data, size_t len)\n"
        "{\n"
        "\tint fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);\n"
        "\tif (fd < 0) return -1;\n"
        "\tssize_t w = write(fd, data, len);\n"
        "\tclose(fd);\n"
        "\t(void)chmod(path, 0644);\n"
        "\treturn (w == (ssize_t)len) ? 0 : -1;\n"
        "}\n\n"
        "static void\n"
        "airdrop_daemons_prepare(void)\n"
        "{\n"
        "\tstatic char in_buf[32768], out_buf[32768], tmp_buf[32768];\n"
        "\tconst char *overlay = \"/private/var/run/hakios_airdrop_ld\";\n"
        "\tconst char *ld_dir = \"/System/Library/LaunchDaemons\";\n"
        "\tint f38 = boot_number(\"vayu_airdrop_f38\", 0);\n"
        "\tint fix = boot_number(\"vayu_sharingd_fix\", f38 != 0 ? 1 : 0);\n"
        "\tint patched = 0;\n\n"
        "\tif (fix == 0) {\n"
        "\t\treturn;\n"
        "\t}\n"
        "\tprintf(\"\\n-- AirDrop LaunchDaemons overlay (vayu_sharingd_fix=%d vayu_airdrop_f38=%d) --\\n\", fix, f38);\n"
        "\t(void)mkdir(\"/private/var/run\", 0755);\n"
        "\t(void)mkdir(overlay, 0755);\n\n"
        "\t/* 1. com.apple.rapportd.plist: drop duplicate com.apple.private.alloy.nearby-idswake */\n"
        "\t{\n"
        "\t\tssize_t n = read_whole(join(ld_dir, \"/com.apple.rapportd.plist\", \"\"), in_buf, sizeof(in_buf) - 1);\n"
        "\t\tbool chg = false;\n"
        "\t\tif (n > 0) {\n"
        "\t\t\tin_buf[n] = 0;\n"
        "\t\t\tsize_t out_n = vayu_plist_remove_dict_key(in_buf, (size_t)n,\n"
        "\t\t\t    \"com.apple.private.alloy.nearby-idswake\", out_buf, sizeof(out_buf), &chg);\n"
        "\t\t\tif (out_n > 0 && chg && airdrop_write_file(join(overlay, \"/com.apple.rapportd.plist\", \"\"), out_buf, out_n) == 0) {\n"
        "\t\t\t\tprintf(\"  rapportd.plist: removed duplicate nearby-idswake MachService\\n\");\n"
        "\t\t\t\tpatched++;\n"
        "\t\t\t} else {\n"
        "\t\t\t\tprintf(\"  rapportd.plist: unchanged (xml=%d chg=%d)\\n\", vayu_pl_is_xml(in_buf, (size_t)n) ? 1 : 0, chg ? 1 : 0);\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n\n"
        "\t/* 2. com.apple.sharingd.plist: ensure sole ownership of com.apple.private.alloy.nearby-idswake */\n"
        "\t{\n"
        "\t\tssize_t n = read_whole(join(ld_dir, \"/com.apple.sharingd.plist\", \"\"), in_buf, sizeof(in_buf) - 1);\n"
        "\t\tbool chg = false;\n"
        "\t\tif (n > 0) {\n"
        "\t\t\tin_buf[n] = 0;\n"
        "\t\t\tsize_t out_n = vayu_plist_ensure_mach_service(in_buf, (size_t)n,\n"
        "\t\t\t    \"com.apple.private.alloy.nearby-idswake\", out_buf, sizeof(out_buf), &chg);\n"
        "\t\t\tif (out_n > 0 && chg && airdrop_write_file(join(overlay, \"/com.apple.sharingd.plist\", \"\"), out_buf, out_n) == 0) {\n"
        "\t\t\t\tprintf(\"  sharingd.plist: granted com.apple.private.alloy.nearby-idswake ownership\\n\");\n"
        "\t\t\t\tpatched++;\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n\n"
        "\t/* 3. com.apple.mDNSResponder.reloaded.plist: KeepAlive=true, EnablePressuredExit=false, no EnableTransactions */\n"
        "\t{\n"
        "\t\tssize_t n = read_whole(join(ld_dir, \"/com.apple.mDNSResponder.reloaded.plist\", \"\"), in_buf, sizeof(in_buf) - 1);\n"
        "\t\tbool c1 = false, c2 = false, c3 = false, c4 = false;\n"
        "\t\tif (n > 0) {\n"
        "\t\t\tin_buf[n] = 0;\n"
        "\t\t\tsize_t n1 = vayu_plist_set_root_key(in_buf, (size_t)n, \"KeepAlive\", \"<true/>\", out_buf, sizeof(out_buf), &c1);\n"
        "\t\t\tsize_t n2 = n1 > 0 ? vayu_plist_set_root_key(out_buf, n1, \"EnablePressuredExit\", \"<false/>\", tmp_buf, sizeof(tmp_buf), &c2) : 0;\n"
        "\t\t\tsize_t n3 = n2 > 0 ? vayu_plist_remove_dict_key(tmp_buf, n2, \"EnableTransactions\", out_buf, sizeof(out_buf), &c3) : 0;\n"
        "\t\t\tsize_t n4 = n3 > 0 ? vayu_plist_set_root_key(out_buf, n3, \"ThrottleInterval\", \"<integer>2</integer>\", tmp_buf, sizeof(tmp_buf), &c4) : 0;\n"
        "\t\t\tif (n4 > 0 && (c1 || c2 || c3 || c4) &&\n"
        "\t\t\t    airdrop_write_file(join(overlay, \"/com.apple.mDNSResponder.reloaded.plist\", \"\"), tmp_buf, n4) == 0) {\n"
        "\t\t\t\tprintf(\"  mDNSResponder.reloaded.plist: KeepAlive=true EnablePressuredExit=false ThrottleInterval=2\\n\");\n"
        "\t\t\t\tpatched++;\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}\n\n"
        "\tif (patched > 0) {\n"
        "\t\tif (mount(\"bindfs\", ld_dir, MNT_RDONLY | MNT_UNION, (void *)overlay) == 0) {\n"
        "\t\t\tprintf(\"  mounted union overlay (%d plist(s)) on %s\\n\", patched, ld_dir);\n"
        "\t\t} else {\n"
        "\t\t\tprintf(\"  bindfs union overlay on %s failed: %s\\n\", ld_dir, strerror(errno));\n"
        "\t\t}\n"
        "\t}\n"
        "}\n\n"
    )
    return [
        (
            "init_airdrop_daemons_prepare_def",
            "airdrop_daemons_prepare",
            "int\nmain(int argc, char **argv, char **envp)\n",
            helper + "int\nmain(int argc, char **argv, char **envp)\n",
        ),
        (
            "init_call_airdrop_daemons_prepare",
            "\tairdrop_daemons_prepare();\n",
            "\thotspot_prepare();\n",
            "\thotspot_prepare();\n\tairdrop_daemons_prepare();\n",
        ),
    ]


def main():
    ap = argparse.ArgumentParser(description="Apply HakiOS iOS 16.5 AirDrop f38 (n04) patches idempotently.")
    ap.add_argument("--tree", default=DEFAULT_TREE, help="Path to XNU kernel tree")
    ap.add_argument("--ul", default=DEFAULT_UL, help="Path to userland/src directory")
    ap.add_argument("--check", action="store_true", help="Verify anchors without writing")
    args = ap.parse_args()

    print(f"n04_i16_airdrop patcher (tree={args.tree}, ul={args.ul}, check={args.check})")

    # 1. Install pure-C headers
    copy_header("vayu_bt_adv_bridge.h", os.path.join(args.tree, "bsd/sys/vayu_bt_adv_bridge.h"), args.check)
    copy_header("vayu_wifi_awdl_proto.h", os.path.join(args.tree, "bsd/sys/vayu_wifi_awdl_proto.h"), args.check)
    copy_header("vayu_airdrop_plist.h", os.path.join(args.ul, "vayu_airdrop_plist.h"), args.check)

    # 2. Patch kernel + init sources
    patch_file(os.path.join(args.tree, "bsd/dev/vayu_bt.c"), build_bt_edits(), args.check)
    patch_file(os.path.join(args.tree, "bsd/dev/vayu_wifi_awdl.c"), build_awdl_edits(), args.check)
    patch_file(os.path.join(args.tree, "bsd/dev/vayu_wifi.c"), build_wifi_edits(), args.check)
    patch_file(os.path.join(args.ul, "init.c"), build_init_edits(), args.check)

    print("DONE.")


if __name__ == "__main__":
    main()
