/*
 * Bluetooth's UART on the POCO X3 Pro (vayu, SM8150): Phase 1, steps 1..9 -- a read-only look,
 * the GENI UART in FIFO mode at 2400 8N1, the pins, the rails, the QCA power pulses, the SoC
 * version, HCI, the QCA firmware download at 115200 with HCI again, and then the H4 tty and the
 * kernel control that iOS's bluetoothd uses (/dev/cu.bluetooth or "com.vayu.bt.uart"), with a
 * trace of every HCI packet.
 *
 * Step 1 writes no configuration register: every access is a 32-bit load, except the PMIC
 * arbiter's read-command word in its observer channel -- the same store vayu_camera.c and
 * vayu_haptic.c make and the only way to read a PMIC register at all. It prints the QUP wrapper
 * 2 version, the wrapper's two AHB halt registers and the SE3 branch, SE3's RCG and its eight
 * DFS levels, the SE's GENI/UART registers and FIFO depths, GPIO 43-46, and a readout of the
 * four PMIC regulators the Bluetooth part uses.
 *
 * Steps 2..8 are the first parts of this file that write anything:
 *   (a) SE3 registers inside 0x00c8c000..0x00c8cfff only, never offset 0x1000 or above (an SE's
 *       0x2000+ window is TrustZone-only and a read there hangs);
 *   (b) RPMh VRM votes through vayu_rpmh_send() for ldoa7, ldoc2 and ldoc11 only.
 * XNU writes no TLMM and no GCC register here: those are read only, as everywhere else in this
 * tree (the loader does the pin muxing and the SE3/AHB clock votes, vayu_bt_loader=2). The one
 * exception is opt-in: vayu_bt_baud=3000000 rewrites SE3's own RCG (see the boot-args).
 *
 * Step 9 is the hand-over to iOS: one struct tty (ttymalloc) behind two devfs nodes on one dev_t,
 * /dev/cu.bluetooth and /dev/uart.bluetooth, the kernel control "com.vayu.bt.uart" (a
 * PF_SYSTEM/SOCK_STREAM kernel control for bluetoothd's H4:POSIX driver), and one kernel thread
 * that from then on owns the SE -- it drains the tty's output queue and the kctl TX ring into
 * bt_tx_quiet() and feeds bt_rx() bytes to the line discipline through l_rint and to the kctl
 * client with ctl_enqueuedata(). Steps 1..8 used the SE from this probe's thread; after step 9
 * no other path in this file calls bt_tx() or bt_rx(). The tty stays raw at 115200 whatever
 * speed userland asks for: the UART's dividers are never touched by the tty; the kctl's
 * termios is answered and stored, not applied. An opt-in shim (vayu_bt_vsc=1|2) sits between
 * t_outq/the kctl ring and bt_tx_quiet(): it reassembles complete H4 packets, answers a selected
 * vendor opcode (OGF 0x3f) with a synthetic event, and passes everything else, including every
 * standard command, to the controller unchanged. Mode 1 uses bt_vsc_rules; mode 2 also answers an
 * unlisted vendor opcode with a Command Complete status 0, and 0xfd1b (factory cal read) with a
 * body of vayu_bt_vsc_cal zero bytes because its byte-stream callback rejects an empty reply.
 *
 * Run 031412, the first hardware run, found (and this file now assumes):
 *   - SE3's RCG is not in DFS: the DFS word (cmd + 0x14) reads 0x8020, bit 0 clear, and all
 *     eight DFSR/M/N words read 0. The bt2 loader programs the RCG itself to 7 372 800 Hz
 *     (cfg source 6, hid 1, mode 2; M 384, N ~(15625 - 384)). Step 1 reads the one rate from
 *     the RCG's CFG (cmd + 4), M (cmd + 8) and N (cmd + 0xc), stores it as level 0 and marks
 *     levels 1..7 invalid; the eight DFSR lines are printed only when DFS is on.
 *   - The PMIC LDOs are not readable through the apps arbiter: ppids 0x1d, 0x46, 0x441 and
 *     0x44a answer "no channel of the arbiter". Step 4 treats such a rail as unknown, votes it
 *     (with vayu_bt_rails=1) and no longer stops on a readout failure; S4A is only read.
 *   - Step 2 worked: the GENI UART came up at 2400 baud with divider 250 from 19.2 MHz; the
 *     FIFO depths are TX 16 words and RX 32 words.
 *
 * The facts, with their sources:
 *
 *   the node    stock vayu.dts:23389-23405 "qcom,qup_uart@0xc8c000", compatible
 *               "qcom,msm-geni-serial-hs", alias hsuart0 (:27591). Its wrapper is
 *               "qcom,qupv3-geni-se" at 0xcc0000 (:23650-23662): QUP wrapper 2, SE3
 *               (docs/research/VAYU_BT_PHASE0.md §1). SE registers: 0xc8c000, 0x4000 bytes.
 *               The wrapper's own version is QUPV3_HW_VER at 0x00cc0004 (vendor
 *               qcom-geni-se.h; vayu_qup_spi.c reads it through s_ahb).
 *   the GENI    the geni-se/msm_geni_serial offsets: 0x020 GENI_FORCE_DEFAULT_REG, 0x024
 *               GENI_OUTPUT_CTRL, 0x028 GENI_CGC_CTRL, 0x040 SE_GENI_STATUS (bit0 M command
 *               active, bit12 S command active), 0x048/0x04c SER_M/S_CLK_CFG, 0x064
 *               IF_DISABLE_RO, 0x068 FW_REVISION_RO (bits 15:8 = protocol: 1 SPI, 2 UART,
 *               3 I2C; geni-se.h:36,180-181), 0x07c CLK_SEL, 0x22c UART_LOOPBACK_CFG, 0x258
 *               DMA_MODE_EN, 0x25c TX_TRANS_CFG, 0x260/0x264 TX packing, 0x268 TX word len,
 *               0x26c TX stop bit, 0x270 TX trans len, 0x280 RX trans cfg, 0x284/0x288 RX
 *               packing, 0x28c RX word len, 0x294 RX stale count, 0x2a4/0x2a8 parity, 0x2ac
 *               MANUAL_RFR, 0x600/0x604 M command, 0x610..0x618 M IRQ, 0x630/0x634 S command,
 *               0x640..0x648 S IRQ, 0x700/0x780 TX/RX FIFO, 0x800/0x804 FIFO status, 0x80c/
 *               0x810/0x814 watermarks, 0xc44/0xd44 DMA IRQ clear, 0xe18 SE_GSI_EVENT_EN,
 *               0xe1c SE_IRQ_EN, 0xe24/0xe28 HW_PARAM_0/1, 0xe30 SE_DMA_GENERAL_CFG (vendor
 *               drivers/tty/serial/msm_geni_serial.c and drivers/platform/msm/qcom-geni-se.h,
 *               Xiaomi_Kernel_OpenSource vayu-r-oss; the same offsets as bsd/dev/vayu_qup_spi.c).
 *               UART_START_TX is M opcode 1 ([31:27]); S UART_START_READ is opcode 1 with
 *               UART_PARAM_RFR_OPEN 0x80, i.e. 0x08000080. Packing for 8-bit chars, four per
 *               word LSB first: 0x0004380e / 0x000c3e0e. Oversampling is 32, so a baud rate
 *               asks the RCG for baud * 32; the stale count is 10 * 16 = 0xa0.
 *   the clocks  GCC at 0x100000 (as vayu_qup_spi.c GCC_PHYS). The vote word at 0x52014 has
 *               bit 1 for wrap 2 s_ahb and bit 2 for wrap 2 m_ahb (vayu_qup_spi.c:79-81) and
 *               bit 7 for wrap 2 SE3 (gcc-sm8150.c:2453-2458; VAYU_BT_PHASE0.md §1). A
 *               branch's halt register shows bit 31 while its clock is off
 *               (vayu_qup_spi.c:92): wrapper s_ahb 0x1e008 and m_ahb 0x1e004
 *               (vayu_qup_spi.c:84-85), SE3's own branch 0x1e4d4 (gcc-sm8150.c:2454).
 *               SE3's RCG is at cmd 0x1e4d8, cfg 0x1e4dc (cmd + 4, as vayu_qup_spi.c:88;
 *               gcc-sm8150.c:731-732), its DFS word at cmd + 0x14 (as vayu_qup_spi.c:89) and
 *               its DFS table at cmd + 0x1c (DFSR), cmd + 0x5c (M) and cmd + 0x9c (N), one
 *               entry every 4 bytes for eight levels (vendor gcc-sm8150.c:4188 and
 *               clk-rcg2.c). DFSR: source [10:8], hid [4:0], mode [13:12]. gcc_parent_map_0:
 *               source 0 = XO 19 200 000, 1 = GPLL0 600 MHz, 6 = GPLL0_EVEN 300 MHz; any other
 *               source is unknown here and that level is skipped. Rate = parent; if hid != 0
 *               the rate is rate * 2 / (hid + 1); if mode != 0, m = M & 0xffff,
 *               n = ((~N) & 0xffff) + m and rate = rate * m / n. The expected rate for
 *               7 372 800 Hz is GPLL0_EVEN with m 384, n 15625. With DFS off the same fields
 *               come from CFG (cmd + 4), M (cmd + 8) and N (cmd + 0xc), and that one rate is
 *               level 0.
 *   the pins    mainline pinctrl-sm8150.c:1356-1359: GPIO 43-46 are in the EAST tile and
 *               function 1 is "qup13". The tile is at 0x03500000 (sm8150.dtsi:2381-2385),
 *               with one 0x1000-byte block per pin (ctl_reg = 0x1000 * id); cfg is at +0x0
 *               and io at +0x4, as the other vayu drivers read the TLMM. GPIO43 = CTS,
 *               44 = RTS, 45 = TX, 46 = RX (stock vayu.dts:11537-11620; the phone's live DT
 *               recovery-live.dts:11524-11600), so their cfg registers are
 *               0x0352b000 .. 0x0352e000: one 0x4000-byte mapping at 0x0352b000, which
 *               bsd/sys/vayu_sm8150_tlmm.h gives (the four pins' rows there). Cfg bits,
 *               as vayu_audio.c's show_pins() decodes them: 1:0 pull, 5:2 function, 8:6 drive
 *               ((n + 1) * 2 mA), 9 output enable; io bit 0 is the input level and bit 1 the
 *               output value.
 *   the rails   stock vayu.dts and the phone's live DT recovery-live.dts:27906-27918:
 *               pm8150 S4A (ppid 0x01d) is vddio 1.8 V; pm8150 L7A (0x046) is the Bluetooth
 *               vdd-core/xtal rail, 1.8 V (RPMh ldoa7); pm8150l L2C (0x441) is vdd-pa,
 *               1.304 V (ldoc2); pm8150l L11C (0x44a) is vdd-ldo, 3.312 V (ldoc11). The
 *               regulator registers, read through the SPMI arbiter's observer: 0x04-0x05
 *               type/subtype, 0x08 status1 (bit7 VREG_OK, a hypothesis), 0x40-0x41 vset in
 *               mV little-endian, 0x45 mode, 0x46 en_ctl (bit7 enabled). "On" here is
 *               en_ctl bit7 or status1 bit7. RPMh (vendor rpmh-regulator.c): the command
 *               database address of a resource, +0 voltage in mV, +4 enable 1/0, +8 mode
 *               (PMIC5 LDO: 7 = HPM). One vayu_rpmh_send() per rail with three commands.
 *   the power   the QCA in-band wake/sleep handshake of upstream hci_qca.c
 *               (qca_regulator_init / qca_send_power_pulse) and vendor bluetooth-power.c:
 *               0xc0 at 2400 baud, then 0xfc at 115200; 0xfd/0xfc/0xfe are the in-band sleep
 *               bytes. The version request 01 00 fc 01 19 and the 0xff/00 02 answer are
 *               btqca.c's qca_read_soc_version / qca_soc_ver.
 *   the download  upstream btqca.c qca_tlv_check_data / qca_tlv_send_segment and
 *               qca_tlv_dnld_mode: the rampatch is a type 1 TLV whose header carries
 *               total_size (le32 @4), data_length (@8), format (@12), signature (@13),
 *               download_mode (@14), product_id (le16 @16), rom_build (le16 @18),
 *               patch_version (le16 @20) and entry (le32 @24). Its data goes out as H4
 *               01 00 fc (seg + 2) 1e seg, at most 243 bytes a segment; NONE (0) and CC (2)
 *               acknowledge every segment, VSE (1) and VSE_CC (3) only the last. The ack is
 *               the vendor event 04 ff 03 00 04 00: cresp 0x00, rtype 0x04, result. The NVM
 *               is a multi TLV (type 4) around a type 2 set whose tags are id le16, len le16,
 *               8 reserved bytes and len data bytes; tag 17 (HCI) normally gets data[0] |= 0x80
 *               (in-band sleep) and data[2] = 0 (QCA_BAUDRATE_115200), tag 27 (deep sleep)
 *               data[0] |= 0x01, and tag 2 is the BD address. vayu_bt_ibs=0 (the default) clears
 *               those two bits instead, so the controller should never start the 0xfd/0xfe
 *               handshake (a hypothesis; the RX framer filters those bytes either way).
 *               For crnv21.bin, tag 17's data at file offset 55 are 82 01 11 08 04 14 28 02 15
 *               before the patch, 82 01 00 08 04 14 28 02 15 with IBS on, and 02 01 00 08 04 14
 *               28 02 15 with vayu_bt_ibs=0.
 *   the tty     iOS 16.5's bluetoothd reads BT_HCI_TRANSPORT (one transport name, e.g.
 *               H4; userland-mgr from its strings), probes access("/dev/cu.bluetooth") and then "/dev/uart.bluetooth",
 *               opens the tty, does tcgetattr / cfmakeraw / cfsetspeed / tcsetattr (TIOCGETA
 *               0x40487413, TIOCSETA 0x80487414) and reads it through EVFILT_READ. It speaks
 *               plain H4: 01 command, 02 ACL, 03 SCO, 04 event.
 *   the kctl    iOS 16.5's bluetoothd POSIX HCI driver (FUN_10006669c) does not open the tty.
 *               With BT_HCI_TRANSPORT=H4:POSIX:<name>,<baud> it makes socket(AF_SYSTEM 32,
 *               SOCK_STREAM 1, SYSPROTO_CONTROL 2), ioctl(CTLIOCGINFO 0xc0644e03,
 *               {ctl_name = name}), connect(sockaddr_ctl{sc_len 32, sc_family 32,
 *               ss_sysaddr 2, sc_id, sc_unit = 0}), getsockopt(2, TIOCGETA 0x40487413,
 *               &termios, &len = 0x48), cfmakeraw/cfsetspeed, setsockopt(2, TIOCSETA
 *               0x80487414, &termios, 0x48) and then reads/writes plain H4 on the socket. The
 *               kernel control is "com.vayu.bt.uart": CTL_FLAG_REG_SOCK_STREAM, 16 KB each
 *               way, no CTL_FLAG_PRIVILEGED (bluetoothd runs as mobile), one client at a time.
 *               The termios is answered and stored, never applied to the UART.
 *   the blue    bluetoothd asks BlueTool to power the controller before it uses HCI. Until
 *               that daemon exists, a stand-in that answers result = 0 (an XPC dictionary whose
 *               "result" key is an int64 0) is enough (FUN_1002722c8 in the 16.5 decompile; the
 *               request itself is not needed by this driver).
 *   the kqueue  a character device reaches EVFILTID_TTY only when d_type == D_TTY *and*
 *               cdevsw_flags[major] has CDEVSW_SELECT_KQUEUE: spec_kqfilter (spec_vnops.c:831-
 *               885) reads that flag at :863 and takes the tty path at :872; only
 *               cdevsw_setkqueueok (bsd_stubs.c:287-305) sets it, cdevsw_add does not. Without
 *               it the knote falls to EVFILTID_SPEC, whose attach refuses a plain EVFILT_READ
 *               without NOTE_LOWAT=1 (spec_vnops.c:3022-3027). filt_ttyattach (tty.c:3368-3415)
 *               then calls the driver's d_select with FREAD|FMARK and expects the selrecord on
 *               tp->t_rsel/t_wsel, which ttyselect (tty.c:1532-1593) makes even when data is
 *               ready; that is why d_select is ttyselect() under tty_lock.
 *
 * Boot-args (all parsed with PE_parse_boot_argn):
 *   vayu_bt=N         0/absent: nothing. Steps run in order 1..N (at most 9) and stop at the
 *                     first failure.
 *   vayu_bt_wait=S    seconds to sleep before step 1, default 20 (lets touch/boot finish their
 *                     RPMh TCS 0 use).
 *   vayu_bt_rails=0|1 default 1: step 4 votes the rails that the PMIC readout shows off or
 *                     cannot read; 0 never votes (and stops if a readable rail is off).
 *   vayu_bt_cts=0|1   default 0: 1 honours CTS (TX_TRANS_CFG bit 1 cleared), 0 ignores it
 *                     (steps 5..7).
 *   vayu_bt_fw_cts=0|1 default 1: step 8 honours CTS for the download; 0 ignores it.
 *   vayu_bt_ibs=0|1   default 0: 0 patches the NVM's tag 17 with in-band sleep off (bit 7
 *                     cleared) and tag 27 with deep sleep off (bit 0 cleared); 1 leaves both on,
 *                     as upstream btqca does. The RX framer filters 0xfd/0xfe/0xfc either way.
 *   vayu_bt_leinit=0|1 default 0: before the first kctl LE Set Scan Parameters with a random
 *                     own-address type, send real LE Set Scan Enable(0) and LE Set Random Address
 *                     derived from NVM once, hiding only their two replies. The original scan
 *                     result is never synthesized or changed.
 *   vayu_bt_leanswer=0|1 default 0: answer LE Read Advertising TX Power (0x2007), LE Set Scan
 *                     Parameters (0x200b) and LE Set Scan Enable (0x200c) locally with a Command
 *                     Complete status 0 when the controller refuses them with 0x0c. The
 *                     controller's real result is logged first; this only lets iOS's stack leave
 *                     the reason-712 restart loop.
 *   vayu_bt_lelegacy=0|1 default 0: clear LE feature bits 12 (Extended Advertising) and 13
 *                     (Periodic Advertising) in the controller's LE Read Local Supported Features
 *                     answer (0x2003), so bluetoothd does not send LE Read Periodic Advertiser
 *                     List Size (0x204a). That is an extended advertising command, and after one
 *                     the controller refuses the legacy ones (0x2007/0x200b/0x200c) with Command
 *                     Disallowed until HCI_Reset (Core 5.x Vol 4 Part E 3.1.1). Every command still
 *                     goes to the controller and every answer is its own; forces leanswer off.
 *   vayu_bt_randaddr=0|1|2 default 0: bluetoothd never sends LE Set Random Address (0x2005); it
 *                     hands its random address to Broadcom VSC 0xfd48 (_BCM_CreateMultipleAdv-
 *                     Instance: type u8 + 6 address bytes, HCI little-endian), which Qualcomm does
 *                     not know, so LE Set Scan Enable with own address type 1 gets 0x12. With 1 or 2,
 *                     a 0xfd48 with type 1 is sent to the controller as a real 0x2005 with the same
 *                     6 bytes; its Command Complete is hidden and answered as 0xfd48. A non-zero
 *                     controller status is passed through. Status 0: mode 1 answers 0xfd48 with
 *                     0x01 as before (multi-adv unavailable: an empty status-0 CC asserts in
 *                     bluetoothd's parser, bcm_vsc.c:642), mode 2 with status 0 + instance 0.
 *   vayu_bt_le_trace=0|1|2 default 0: what the host asks of the LE controller and what the
 *                     controller really answers, for the commands AirDrop's discovery stands on.
 *                     1 traces the ones that decide it (0x2001..0x200c, 0x201c, 0x201f, 0x2036,
 *                     0x2037, 0x2039, 0x2042, 0x204a), 2 every LE command (OGF 0x08). It reads
 *                     packets only: no answer is replaced, no command is added, and no payload is
 *                     printed -- an Apple Continuity advertisement carries a truncated hash of the
 *                     sender's Apple ID. The one derived line says whether an LE Set Advertising
 *                     Data (0x2008) or an LE Set Extended Advertising Data (0x2037) carries AD
 *                     0xFF with the Apple company id 0x004C, and which Continuity type it names:
 *                     that is the difference between "iOS never asked the chip to advertise
 *                     AirDrop" and "it did, and the chip is the only thing left to blame". Off
 *                     by default: it is a line per command on a path bluetoothd walks at every
 *                     start.
 *   vayu_bt_le_probe=0|1 default 0: after step 8's HCI_Reset, ask the controller what it can do
 *                     in LE and print its own answers -- LE Read Buffer Size (0x2002), LE Read
 *                     Local Supported Features (0x2003), LE Read Supported States (0x201c), LE
 *                     Read Advertising Channel TX Power (0x2007), then one advertising set with an
 *                     empty payload (0x2006/0x2008/0x200a, enabled and disabled again) and one
 *                     passive scan (0x200b/0x200c). Nothing is synthesized and nothing is answered
 *                     for the chip: this is the experiment that separates "the controller refuses
 *                     LE scanning" (its own status byte says so) from "bluetoothd's Broadcom-
 *                     shaped sequence left it in a state that refuses". It runs before step 9, so
 *                     bluetoothd cannot see it, and the set and the scan it opened are closed
 *                     again before the hand-over. Off by default: it changes the LE state.
 *   vayu_bt_vsc_truth=0|1|2 default 0: how honest vayu_bt_vsc's synthetic answers are. 1 makes
 *                     mode 2's catch-all answer an unlisted vendor opcode with status 0x01
 *                     (Unknown HCI Command) instead of 0 -- what a Qualcomm part says for a
 *                     Broadcom-only opcode. 2 also answers 0xfce9 (BD_VSC_LE_META_*, Broadcom's
 *                     ADV_PCF advertising offload) with 0x01. That is the only way a run can find
 *                     out whether bluetoothd has a standard-HCI fallback for AirDrop's advertising
 *                     at all: with 0 it is told the offload exists and never tries. The risk is
 *                     the one the table entries exist to avoid -- a caller that cannot parse a
 *                     refusal -- which is why this is an experiment and not the default.
 *   vayu_bt_dt=0|1    default 0: 1 publishes the "marconi-bt" and "bluetooth" services under the
 *                     platform with local-mac-address/transport-encoding/transport-speed (S10).
 *                     0 publishes nothing. Measured 2026-11-02 (BT10/BT11 runs vs the 214653 run of
 *                     the ufs line): with the service present bluetoothd takes the Apple bring-up
 *                     path -- it opens the com.apple.BlueTool XPC right after the POSIX driver is
 *                     made and only opens the HCI transport after that boot script answers; the
 *                     script cannot run on this root yet (the S10 runs answered "permission
 *                     denied" / timed out), so no transport and no LE reports. Without the service
 *                     bluetoothd opens com.vayu.bt.uart at once (214653: kctl connect by pid 22,
 *                     real LE reports). 0 keeps the proven path and the address from
 *                     wlan.debug.generate-mac / BT_DEVICE_ADDRESS / the BTServer plist.
 *   vayu_bt_vsc=0|1|2 default 0: the outbound vendor-command shim in step 9. 0 leaves every
 *                     byte alone; 1 answers the host commands (type 0x01) in bt_vsc_rules and
 *                     passes every other vendor opcode (OGF 0x3f) to the controller; 2 passes
 *                     nothing unlisted and answers it with a Command Complete status 0. A
 *                     standard command (OGF != 0x3f) always goes to the chip unchanged.
 *   vayu_bt_vsc_cal=N default 8: how many zero bytes the 0xfd1b (BD_VSC_FACTORY_CAL_READ_TABLE)
 *                     Command Complete carries. bluetoothd's byte-stream wrapper calls the
 *                     calibration callback only when the reply body is longer than one byte, so
 *                     the old empty answer stalled 15 s (VSCommandStall, reason 3602). 0 restores
 *                     the old empty answer (the experiment's control).
 *   vayu_bt_vsc_dup=N default 0 (off), 1..16 (16 is upstream's): 0xfce2 sub-command 0x36
 *                     (BT_VSC_OLYMPIC_SET_RETAIN_LE_SCAN_DUPLICATES_ON_START) is answered with CC
 *                     status 0 and N zero bytes instead of the empty catch-all body (which makes
 *                     bluetoothd stall 15 s, disconnect kctl and exit(1)). Needs vayu_bt_vsc=1|2.
 *                     Defaults to 16 when vayu_bt_a2dp=1 or vayu_bt_sco_mic=1 unless overridden.
 *   vayu_bt_vsc_olympic_all=N default 0 (off), 1..8 (try 8): every 0xfce2 (Olympic) sub-command
 *                     is answered with CC status 0 and N bytes, the sub-command echoed first, then
 *                     zeros, as the OnePlus 6T's driver does for the same controller -- except
 *                     0x0d, which keeps its own known 8-byte answer. Overrides vayu_bt_vsc_olympic;
 *                     works with vayu_bt_vsc=0 too (then only 0xfce2 is looked at). An experiment.
 *   vayu_bt_vsc_fill=N default 0: how many zero bytes mode 2's catch-all Command Complete carries
 *                     for a vendor opcode neither the table nor a sub-opcode rule answers. 0 is the
 *                     old empty body and the default: k19/k18 ran with it and every vendor command
 *                     bluetoothd sends at start completed. It is NOT enough for two commands, so
 *                     the table now carries their bodies itself (0xfd1b: 8 bytes,
 *                     0xfce2/0x0d = BD_VSC_OLYMPIC_READ_PROFILING_STATS: 8 bytes). A global
 *                     non-zero fill was k20: it made 0xfce9's reply body non-empty, bluetoothd's
 *                     _BCM_SubOpcodeChecker read the first byte (0x00) instead of the sub-opcode it
 *                     expects (0x01) and dropped the Command Complete -> 15 s timeout, reason 3602.
 *                     Keep 0 unless the log of the run says a specific opcode needs a body.
 *   vayu_bt_keep=0|1  default 0: 1 leaves rails, clock and RX running at the end; 0 cancels the
 *                     S command. Step 9 always behaves as 1: the tty and the kctl need both.
 *   vayu_bt_giveback=0|1  default 0: 1 also votes "enable 0" for the rails this run turned on (same
 *                     RPMh client as UEFI: off by default).
 *   vayu_bt_baud=N    default 115200 (off): 3000000 moves the wire to 3 Mbit/s at the start of step
 *                     8, before the firmware, as Linux's hci_qca.c qca_set_speed() does for the
 *                     WCN399x and as the 6T (xreactx/oneplus-6t-upstream bt6t uart_fast) and renoir
 *                     (janhurn9400 7287928f1) ports do for A2DP, which 115200 cannot carry: RFR held
 *                     not ready, EDL 0xfc48 with QCA_BAUDRATE_3000000 (0x0e), 10 ms, then the SE3
 *                     RCG from 7 372 800 Hz to 96 MHz (GPLL0 even x 8/25, sys/vayu_bt_baud.h) and
 *                     the serial divider 1, RFR back, and Read_Local_Version at the new rate. No
 *                     Command Complete there: the RCG and the divider go back to 115200 and the
 *                     same check runs again (the step stops only if the controller then does not
 *                     answer either). The NVM's tag 17 rate byte is the wire's code, so the patched
 *                     firmware stays where the wire is. This is the one GCC write of this file,
 *                     SE3's own RCG (M, N, D, CFG, CMD) and only while DFS is off, the way the
 *                     loader writes it. bluetoothd is still told 115200 (its termios and the DT's
 *                     transport-speed are never applied to the UART). At 3 Mbit/s the RX FIFO's 32
 *                     words hold 0.43 ms of the wire, not the 11 ms the idle backoff of 16 ms
 *                     assumes, so with the wire above 1 Mbit/s the io thread's backoff stops at 1 ms
 *                     (bt_poll_max_us(); 115200 keeps the old cap, byte for byte).
 *
 *   vayu_bt_ssp_fix=0|1 default 0 (off): the host's half of a secure simple pairing. A run in the field
 *                     stopped after the controller's User Confirmation Request (event 0x33): no
 *                     0x042c/0x042d ever left the host and the controller finished with Simple Pairing
 *                     Complete status 0x05. With 1 this file answers the controller's pairing events in
 *                     the HCI's own words (Core 5.x Vol 4 Part E): 0x31 IO Capability Request -> 0x042b,
 *                     0x17 Link Key Request -> 0x040b with the key kept from 0x18 (or 0x040c),
 *                     0x33 -> 0x042c/0x042d, 0x34 -> 0x042e/0x042f, 0x16 PIN Code Request ->
 *                     0x040d/0x040e. An answer is queued and written to the SE by the io thread after
 *                     the turn's own host bytes; a host that answers for itself keeps its answer (the
 *                     same opcode for the same peer takes the queued one out of the way). The events
 *                     still reach bluetoothd unchanged, nothing is held back, and the poll stays at 1 ms
 *                     while a confirmation is owed or the exchange was live in the last 250 ms
 *                     (bt_ssp_tight(): the idle cap is longer than the RX FIFO's own buffer). Peers'
 *                     addresses and key material never appear in a line. 0: no answer is made and no
 *                     table is kept; the only line that differs is 0x18's key in the H4 trace, which
 *                     bt_hex_key_masked() hides either way (a run's log is not the place for a key).
 *   vayu_bt_ssp_io=N   default 1 (DisplayYesNo): the IO_Capability of 0x042b, read only with ssp_fix=1.
 *   vayu_bt_ssp_auth=N default 5 (MITM, general bonding): Authentication_Requirements of 0x042b.
 *   vayu_bt_ssp_keys=N default 8: link keys kept from 0x18; 0 keeps none.
 *   vayu_bt_ssp_passkey=N default none: the passkey of 0x042e; without one 0x042f is sent.
 *   vayu_bt_ssp_pin=NNNN default none: the PIN of a legacy peer (0x040d); without one 0x040e; it is
 *                     never printed.
 *   vayu_bt_ssp_mode=0|1 default 0 (off): after step 8 the controller is asked for its simple pairing mode
 *                     (Read_Simple_Pairing_Mode, 0x0c55, the opcode the pair is often quoted the other way
 *                     round) and, when it is off, Write_Simple_Pairing_Mode (0x0c56) turns it on -- for a run
 *                     that speaks HCI without bluetoothd (userland/src/vayu_bt_probe.c,
 *                     userland/src/bt_tester.c), which start their pairing in that mode. bluetoothd's own HCI
 *                     initialisation turns it on, so a run with it alive sees only the line. 0: not one
 *                     command of this is sent and the controller is left exactly as the base left it.
 *   vayu_bt_ssp_reject=N default 0: refuse the first N confirmations with 0x042d (a pairing the host
 *                     must be able to see fail).
 *
 *   vayu_bt_a2dp=1    default 0 (off): A2DP and HFP's links read from the H4 stream, and the route
 *                     they open published to the audio side (sys/vayu_bt_audio.h, vayu_bt_audio_state();
 *                     vayu_audio.c then keeps the local amplifiers quiet, and with its own
 *                     vayu_bt_sco=1 moves the DSP's playback to the port that feeds the controller).
 *                     The encoded A2DP stream stays bluetoothd's either way. L2CAP's
 *                     signalling names every channel (PSM 0x0019 AVDTP, 0x0017 AVCTP, 0x0003 RFCOMM,
 *                     0x0001 SDP); on an AVDTP channel the AVDTP signal is named (Discover, Get
 *                     Capabilities, Set Configuration, Open, Start, Suspend, Close) and its SBC
 *                     capability decoded (44.1 kHz and 48 kHz, per A2DP's SBC capability bitmap); on
 *                     the AVDTP transport channel the RTP header and the SBC frame header are decoded
 *                     (sampling frequency 44.1/48 kHz, channel mode, block length, subbands, bitpool),
 *                     the packets and bytes of the last second are counted, and the result is compared
 *                     with what the wire carries at the rate it runs at (8N1: 10 bits a byte, so
 *                     115200 carries 115 kbit/s, 3000000 carries 3000). The controller's 0x03
 *                     Connection Complete, 0x2c Synchronous Connection Complete (its air mode and both
 *                     packet lengths) and 0x05 Disconnection Complete are followed, the host's
 *                     0x0428/0x043d synchronous setup is decoded into the PCM rate it asks for, and
 *                     while a stream or a synchronous link is up the poll stays at 1 ms (an ACL stream
 *                     of ~350 kbit/s and SCO's 7.5/15 ms packets do not fit a 16 ms backoff). 0: none
 *                     of it is parsed, no line is added.
 *
 *   bsd/userland/src/vayu_bt_probe.c (built into /redwood/bin by userland/build.sh) asks the
 *   controller the questions a pairing and a stream start with -- Read_Local_Version, Read_BD_ADDR,
 *   Read_Local_Supported_Features/Commands, a 3 s BR/EDR inquiry, an LE scan, and a burst at 3 Mbit/s --
 *   so a run says whether the wire, the scan and the pairing work without bluetoothd in the way. It
 *   writes no flash, no PMIC and no GPIO, and it refuses to run while bluetoothd holds the control.
 *
 *   vayu_bt_nv_mac=1  default 0 (off): the phone's own BD address in the NVM's tag 2 before it is sent in step 8, and
 *                     in the early "marconi-bt"/"bluetooth" publish (vayu_bt_dt=1). It is read from fw/bt_mac
 *                     (hakios_image_file(): the RAM disk's fw/, or /private/var/hakios/fw/ with fw_var=1): text,
 *                     the first 12 hex digits in the order the box and Android's Settings print them
 *                     (AA:BB:CC:DD:EE:FF; ':' '-' and spaces ignored, an optional "name=" before them). The
 *                     stock crnv21.bin's tag 2 is all zeros (bt_dt_publish_early() below), and the factory address
 *                     is not in anything of the phone that can be read offline: persist has no bluetooth/ entry
 *                     and the modem's NV (item 447, in modemst1/modemst2/fsg) is encrypted (IMGEFS headers,
 *                     8.0 bits/byte; the backup of 2026-11-17). No file, no valid address (zero, all ones, a
 *                     group address): the NVM is sent as before and that is said. With it on, no line carries
 *                     more of any BD address than its first three octets (the maker's part).
 *
 * What userland must run after step 9:
 *
 *     BT_HCI_TRANSPORT=H4:POSIX:com.vayu.bt.uart,115200 bluetoothd
 *
 * That is bluetoothd's own POSIX driver: it looks the kernel control's name up with CTLIOCGINFO,
 * connects a PF_SYSTEM/SOCK_STREAM socket to it, gets and sets the termios with TIOCGETA and
 * TIOCSETA, and then speaks plain H4 on the socket. Plain BT_HCI_TRANSPORT=H4 BT_BAUDRATE=115200
 * still goes through the tty. bluetoothd also asks BlueTool to power the controller; a stand-in
 * that answers result = 0 (an XPC dictionary whose "result" key is an int64 0) is enough
 * (FUN_1002722c8). The nodes are 0666 root:wheel, and /dev/uart.bluetooth is the same dev_t.
 *
 * And when bluetoothd is what has to be left out (a pairing that never answered, a stream to measure),
 * the same control or the tty serves userland/src/vayu_bt_probe.c: it asks Read_Local_Version,
 * Read_BD_ADDR, the features and the buffers, runs a three-second BR/EDR inquiry and a three-second LE
 * scan, and measures the wire's rate with 64 Read_BD_ADDR commands. It refuses to run while bluetoothd
 * holds the transport -- one H4 speaker at a time -- and it writes nothing of the phone's.
 * The SE is only touched when the wrapper's AHB path runs: m_ahb's halt bit clear, and s_ahb
 * either clear or hardware-gated (bit 1 HW_CTL; bit 31 stays set while an idle hardware-gated
 * branch has its bus off, as the loader and vayu_qup_spi.c treat it). Every wait has a timeout,
 * and on one the relevant registers are printed and the step chain stops; nothing spins forever
 * and nothing panics. The probe runs in a kernel thread, like vayu_haptic_init(), so a slow
 * register does not hold up boot. All sleeps are delay() based, as this file may not use IOSleep.
 *
 * From other HakiOS ports (APSL 2.0, as this file): vayu_bt_baud=3000000 follows xreactx/hakios-xnu-kernel,
 * branch oneplus-6t-upstream, commit 0e5e7bd6a05c (bt6t: the UART at 3 Mbit/s), and janhurn9400/hackios-xnu-kernel,
 * branch renoir, commit 7287928f164b (Bluetooth audio at that rate); the sequence is Linux's hci_qca.c qca_set_speed().
 */

#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/kernel.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/kern_control.h>
#include <sys/mbuf.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/tty.h>
#include <sys/ttycom.h>
#include <sys/uio.h>
#include <sys/vayu_bt.h>
#include <sys/vayu_bt_audio.h>
#include <sys/vayu_bt_leinit.h>
#include <sys/vayu_bt_continuity.h>
#include <sys/vayu_bt_adv_bridge.h>
#include <sys/vayu_bt_airdrop_f47_logic.h> /* F47_02_AIRDROP_BLE_TX */
#include <sys/vayu_bt_baud.h>
#include <sys/vayu_pas.h>
#include <sys/vayu_sm8150_tlmm.h>

/*
 * Every line of this file also goes into the loader's log (vayu_camera.c's cam_printf): test sessions return
 * the loader's log, and the kernel message buffer (128 KB) has long wrapped by then, so plain printf lines
 * (the "vayu-bt: vsc:" answers among them) were missing from 231946 and 003059. The console printf only with
 * interrupts on (not on the way out: loader_return runs with interrupts off).
 */
extern void loader_log_putc(char c);
extern boolean_t ml_get_interrupts_enabled(void);
static int bt_printf(const char *format, ...) __printflike(1, 2);
#define printf bt_printf

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void delay(int usec);
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern bool vayu_bt_dt_publish(const uint8_t *mac, uint32_t transport, uint32_t speed);

/* step 8 publishes the controller's own address; S10's helpers are at the probe (see there) */
static void bt_dt_publish(const uint8_t addr[6], const char *source);

/* ---- the blocks ------------------------------------------------------------------------------- */

#define GCC_PHYS                0x00100000UL    /* vayu_qup_spi.c:60 (GCC_PHYS) */
#define GCC_SIZE                0x80000UL       /* vayu_qup_spi.c:61 */

#define QUP_SE_PHYS             0x00C8C000UL    /* stock vayu.dts:23389-23405, qcom,qup_uart@0xc8c000 */
#define QUP_SE_SIZE             0x4000UL        /* its "reg" there: 0xc8c000, 0x4000 */

#define QUP_WRAPPER_PHYS        0x00CC0000UL    /* qcom,qupv3_2_geni_se@cc0000 */
#define QUP_WRAPPER_SIZE        0x1000UL        /* its version register only, 0x00cc0004 */

#define TLMM_BT_SIZE            0x4000UL        /* pins 43..46, one 0x1000 block each */
#define TLMM_PIN_STRIDE         VAYU_TLMM_PIN_STRIDE     /* ctl_reg = 0x1000 * id: sys/vayu_sm8150_tlmm.h */

/* ---- GCC: the wrapper's AHB branches, SE3's branch and its RCG --------------------------------- */

#define GCC_QUPV3_VOTE          0x52014         /* the wrap 2 vote word: vayu_qup_spi.c:79 */
#define GCC_VOTE_S_AHB          (1u << 1)       /* gcc_qupv3_wrap_2_s_ahb_clk: vayu_qup_spi.c:80 */
#define GCC_VOTE_M_AHB          (1u << 2)       /* gcc_qupv3_wrap_2_m_ahb_clk: vayu_qup_spi.c:81 */
#define GCC_VOTE_SE3            (1u << 7)       /* wrap2_s3: gcc-sm8150.c:2453-2458, VAYU_BT_PHASE0.md §1 */

#define GCC_WRAP2_S_AHB_HALT    0x1e008         /* vayu_qup_spi.c:84 */
#define GCC_WRAP2_M_AHB_HALT    0x1e004         /* vayu_qup_spi.c:85 */
#define GCC_WRAP2_S3_HALT       0x1e4d4         /* gcc-sm8150.c:2454 */
#define GCC_WRAP2_S3_CMD        0x1e4d8         /* gcc-sm8150.c:731-732 */
#define GCC_WRAP2_S3_CFG        (GCC_WRAP2_S3_CMD + 0x4)   /* cfg = cmd + 4: vayu_qup_spi.c:88 */
#define GCC_WRAP2_S3_RCG_M      (GCC_WRAP2_S3_CMD + 0x8)   /* the RCG's one M (not a DFS level) */
#define GCC_WRAP2_S3_RCG_N      (GCC_WRAP2_S3_CMD + 0xc)   /* the RCG's one N (not a DFS level) */
#define GCC_WRAP2_S3_RCG_D      (GCC_WRAP2_S3_CMD + 0x10)  /* its D: the loader's "bt se3 rcg d" */
#define GCC_CMD_UPDATE          (1u << 0)       /* CMD_UPDATE: cleared when the RCG has taken M/N/D/CFG */
#define GCC_WRAP2_S3_DFS        (GCC_WRAP2_S3_CMD + 0x14)  /* as vayu_qup_spi.c:89 */

#define GCC_WRAP2_S3_DFSR(n)    (GCC_WRAP2_S3_CMD + 0x1c + 4u * (n))  /* vendor gcc-sm8150.c:4188 */
#define GCC_WRAP2_S3_M(n)       (GCC_WRAP2_S3_CMD + 0x5c + 4u * (n))  /* clk-rcg2.c: M of level n */
#define GCC_WRAP2_S3_N(n)       (GCC_WRAP2_S3_CMD + 0x9c + 4u * (n))  /* clk-rcg2.c: N of level n */
#define GCC_DFS_LEVELS          8

#define GCC_DFSR_SRC_SHFT       8               /* DFSR [10:8] parent */
#define GCC_DFSR_SRC_MASK       0x7u
#define GCC_DFSR_HID_SHFT       0               /* DFSR [4:0] hid */
#define GCC_DFSR_HID_MASK       0x1fu
#define GCC_DFSR_MODE_SHFT      12              /* DFSR [13:12] mode */
#define GCC_DFSR_MODE_MASK      0x3u
#define GCC_DFSR_DFS_EN         (1u << 0)       /* not in DFSR: the DFS word's enable */

#define GCC_HALT_BIT            (1u << 31)      /* a branch's "clock is off" bit: vayu_qup_spi.c:92 */
#define GCC_CBCR_HW_CTL         (1u << 1)       /* s_ahb is hardware-gated: vayu_qup_spi.c:102 */
#define GCC_CMD_ROOT_OFF        (1u << 31)      /* RCG cmd root off: vayu_qup_spi.c:96 */
#define GCC_CFG_SRC_MASK        (0x7u << 8)     /* CFG source [10:8]: vayu_qup_spi.c:97 */
#define GCC_CFG_SRC_SHFT        8
#define GCC_CFG_DIV_MASK        0x1fu           /* CFG divider [4:0]: vayu_qup_spi.c:98 */

/* gcc_parent_map_0 (vendor gcc-sm8150.c and clk-rcg2.c): the three parents known here. */
#define GCC_PARENT_XO           0
#define GCC_PARENT_GPLL0        1
#define GCC_PARENT_GPLL0_EVEN   6
#define GCC_XO_HZ               19200000ull
#define GCC_GPLL0_HZ            600000000ull
#define GCC_GPLL0_EVEN_HZ       300000000ull

#define QUPV3_HW_VER            0x004           /* inside the wrapper at 0xcc0000: qcom-geni-se.h */

/* ---- GENI / SE registers (offsets inside qcom,qup_uart@0xc8c000) -------------------------------- */

#define GENI_FORCE_DEFAULT_REG  0x020
#define GENI_OUTPUT_CTRL        0x024
#define GENI_CGC_CTRL           0x028
#define SE_GENI_STATUS          0x040
#define GENI_SER_M_CLK_CFG      0x048
#define GENI_SER_S_CLK_CFG      0x04c
#define GENI_IF_DISABLE_RO      0x064
#define GENI_FW_REVISION_RO     0x068
#define SE_GENI_CLK_SEL         0x07c
#define SE_UART_LOOPBACK_CFG    0x22c
#define SE_GENI_DMA_MODE_EN     0x258
#define SE_UART_TX_TRANS_CFG    0x25c
#define SE_UART_TX_PACKING_CFG0 0x260
#define SE_UART_TX_PACKING_CFG1 0x264
#define SE_UART_TX_WORD_LEN     0x268
#define SE_UART_TX_STOP_BIT_LEN 0x26c
#define SE_UART_TX_TRANS_LEN    0x270
#define SE_UART_RX_TRANS_CFG    0x280
#define SE_UART_RX_PACKING_CFG0 0x284
#define SE_UART_RX_PACKING_CFG1 0x288
#define SE_UART_RX_WORD_LEN     0x28c
#define SE_UART_RX_STALE_CNT    0x294
#define SE_UART_TX_PARITY_CFG   0x2a4
#define SE_UART_RX_PARITY_CFG   0x2a8
#define SE_UART_MANUAL_RFR      0x2ac
#define SE_GENI_M_CMD0          0x600
#define SE_GENI_M_CMD_CTRL_REG  0x604
#define SE_GENI_M_IRQ_STATUS    0x610
#define SE_GENI_M_IRQ_EN        0x614
#define SE_GENI_M_IRQ_CLEAR     0x618
#define SE_GENI_S_CMD0          0x630
#define SE_GENI_S_CMD_CTRL_REG  0x634
#define SE_GENI_S_IRQ_STATUS    0x640
#define SE_GENI_S_IRQ_EN        0x644
#define SE_GENI_S_IRQ_CLEAR     0x648
#define SE_GENI_TX_FIFOn        0x700
#define SE_GENI_RX_FIFOn        0x780
#define SE_GENI_TX_FIFO_STATUS  0x800
#define SE_GENI_RX_FIFO_STATUS  0x804
#define SE_GENI_TX_WATERMARK    0x80c
#define SE_GENI_RX_WATERMARK    0x810
#define SE_GENI_RX_RFR_WATERMARK 0x814
#define SE_DMA_TX_IRQ_CLR       0xc44
#define SE_DMA_RX_IRQ_CLR       0xd44
#define SE_GSI_EVENT_EN         0xe18
#define SE_IRQ_EN               0xe1c
#define SE_HW_PARAM_0           0xe24
#define SE_HW_PARAM_1           0xe28
#define SE_DMA_GENERAL_CFG      0xe30

/* SE_GENI_STATUS */
#define SE_STATUS_M_ACTIVE      (1u << 0)       /* M_GENI_CMD_ACTIVE */
#define SE_STATUS_S_ACTIVE      (1u << 12)      /* S_GENI_CMD_ACTIVE */

/* SER_M/S_CLK_CFG */
#define SER_CLK_EN              (1u << 0)
#define SER_CLK_DIV_SHFT        4               /* [15:4] divider */
#define SER_CLK_DIV_MASK        0xfffu

/* GENI_IF_DISABLE_RO */
#define IF_DISABLE_FIFO         (1u << 0)       /* FIFO_IF_DISABLE */

/* GENI_FW_REVISION_RO: [15:8] is the protocol the SE's loaded firmware speaks */
#define FW_REV_PROTOCOL_MSK     (0xffu << 8)    /* geni-se.h:36,180-181 */
#define FW_REV_PROTOCOL_SHFT    8
#define FW_REV_VERSION_MSK      0xffu
#define SE_PROTO_SPI            1               /* geni-se.h:36 */
#define SE_PROTO_UART           2
#define SE_PROTO_I2C            3

/* SE_IRQ_EN and the DMA CGC default of geni_se_init() */
#define SE_IRQ_BITS             0xfu
#define DMA_CGC_DEFAULT         0xfu
#define GENI_CGC_DEFAULT        0x7fu
#define GENI_OUTPUT_DEFAULT     0x7fu

/* SE_GENI_M/S_CMD_CTRL_REG */
#define GENI_CMD_CANCEL         (1u << 2)       /* M_GENI_CMD_CANCEL */
#define GENI_CMD_ABORT          (1u << 1)       /* M_GENI_CMD_ABORT */

/* M/S IRQ status, same low bits on both sides */
#define GENI_IRQ_CMD_DONE       (1u << 0)
#define GENI_IRQ_CMD_CANCEL     (1u << 4)
#define GENI_IRQ_CMD_ABORT      (1u << 5)
#define GENI_IRQ_RX_WM          (1u << 26)
#define GENI_IRQ_RX_LAST        (1u << 27)
#define GENI_IRQ_TX_WM          (1u << 30)

/* M/S command opcodes */
#define M_OPCODE_START_TX       (1u << 27)      /* UART_START_TX = 1 */
#define S_CMD_START_READ        0x08000080u     /* UART_START_READ, UART_PARAM_RFR_OPEN 0x80 */

/* TX_TRANS_CFG */
#define TX_TRANS_PARITY_EN      (1u << 0)
#define TX_TRANS_CTS_MASK       (1u << 1)       /* 1: ignore CTS */

/* FIFO status */
#define TX_FIFO_WC_MASK         0x0fffffffu     /* [27:0] */
#define RX_FIFO_WC_MASK         0x01ffffffu     /* [24:0] */
#define RX_FIFO_LAST            (1u << 31)
#define RX_FIFO_LBV_SHFT        28              /* [30:28] RX_LAST_BYTE_VALID */
#define RX_FIFO_LBV_MASK        0x7u

/* SE_HW_PARAM_0/1 */
#define FIFO_DEPTH_SHFT         16              /* [21:16] depth in words */
#define FIFO_DEPTH_MASK         0x3fu
#define TX_FIFO_WIDTH_SHFT      24              /* [29:24] width in bits */
#define TX_FIFO_WIDTH_MASK      0x3fu

/* UART configuration for this file */
#define UART_WORD_LEN           8
#define UART_STALE_CNT          0xa0            /* 10 * 16 */
#define UART_OVERSAMPLING       32
#define UART_MAX_DIV            4095u

/* ---- PMIC arbiter (the read path of vayu_camera.c / vayu_haptic.c) ------------------------------ */

#define ARB_CORE_PHYS           0x0c440000UL    /* the version, and which peripheral each channel is */
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x0c40a000UL    /* which system may write through each channel */
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0e600000UL    /* reads: 0x80 per channel for our system (the first) */
#define ARB_OBSERVER_SIZE       0x10000UL
#define ARB_SYSTEM              0               /* who we are to the arbiter: the DT's "qcom,ee" */

#define ARB_VERSION             0x000
#define ARB_VERSION_5           0x50000000u
#define ARB_VERSION_7           0x70000000u
#define ARB_FEATURES            0x004
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))       /* [19:8] slave and peripheral */
#define ARB_OWNER(n)            (0x700 + 4 * (n))       /* [2:0] the system that may write through channel n */
#define ARB_MAX_CHANNELS        512

#define CHANNEL_COMMAND         0x00
#define CHANNEL_STATUS          0x08
#define OBSERVER_DATA0          0x18
#define OBSERVER_DATA1          0x1c
#define STATUS_DONE             0x1
#define STATUS_FAILURE          0x2
#define STATUS_DENIED           0x4
#define STATUS_DROPPED          0x8
#define COMMAND_READ            (1u << 27)      /* "extended register read long" */
#define TRANSFER_TIMEOUT_US     2000
#define DROPPED                 "the transfer was dropped"

/* The PMIC regulator registers (vendor regulator core, as the camera survey reads them). */
#define PMIC_REG_TYPE           0x04
#define PMIC_REG_STATUS1        0x08
#define PMIC_REG_VSET           0x40
#define PMIC_REG_MODE           0x45
#define PMIC_REG_EN_CTL         0x46
#define PMIC_STATUS1_VREG_OK    (1u << 7)       /* a hypothesis, as the task says */
#define PMIC_EN_CTL_ENABLED     (1u << 7)

/* ---- TLMM pin registers, as vayu_audio.c's show_pins() decodes them ----------------------------- */

#define TLMM_CFG_PULL_MASK      0x3u            /* cfg [1:0] pull */
#define TLMM_CFG_FUNC_SHFT      2               /* cfg [5:2] function */
#define TLMM_CFG_FUNC_MASK      0xfu
#define TLMM_CFG_FUNC_QUP13     1
#define TLMM_CFG_DRIVE_SHFT     6               /* cfg [8:6] drive: (n + 1) * 2 mA */
#define TLMM_CFG_DRIVE_MASK     0x7u
#define TLMM_CFG_OE_SHFT        9               /* cfg [9] output enable */
#define TLMM_IO_IN              (1u << 0)       /* io [0] input level */

/* ---- the rails --------------------------------------------------------------------------------- */

struct peripheral {
	const char *name;
	uint16_t id;            /* slave << 8 | peripheral */
	uint16_t channel;
	bool found;
};

struct bt_rail {
	const char *id;         /* the RPMh resource name; NULL: read only, we may not vote it */
	const char *name;       /* for the log */
	uint16_t ppid;          /* sid << 8 | peripheral */
	uint32_t mv;            /* the voltage to vote, in mV */
	struct peripheral pmic;
	uint32_t addr;          /* vayu_rpmh_address(id), looked up when it is voted */
	bool voted_on;          /* this run turned it on: the end gives it back */
	bool known;             /* the last readout answered: on/off is meaningful */
	bool on;                /* en_ctl bit7 or status1 bit7, from the last readout */
	uint8_t status1, mode, en_ctl;
	uint16_t vset;
};

static struct bt_rail bt_rails[] = {
	/* pm8150 S4A: vddio 1.8 V. Shared I/O; no RPMh name of ours, so it is only read. */
	{ .id = NULL, .name = "pm8150 S4A (vddio 1.8 V)", .ppid = 0x01d, .mv = 1800 },
	/* pm8150 L7A: the Bluetooth vdd-core/xtal rail, 1.8 V, RPMh ldoa7. */
	{ .id = "ldoa7", .name = "pm8150 L7A (BT vdd-core/xtal 1.8 V)", .ppid = 0x046, .mv = 1800 },
	/* pm8150l L2C: vdd-pa 1.304 V, RPMh ldoc2. */
	{ .id = "ldoc2", .name = "pm8150l L2C (vdd-pa 1.304 V)", .ppid = 0x441, .mv = 1304 },
	/* pm8150l L11C: vdd-ldo 3.312 V, RPMh ldoc11. */
	{ .id = "ldoc11", .name = "pm8150l L11C (vdd-ldo 3.312 V)", .ppid = 0x44a, .mv = 3312 },
};

#define BT_RAIL_COUNT   (sizeof(bt_rails) / sizeof(bt_rails[0]))

/* ---- state ------------------------------------------------------------------------------------- */

static vm_offset_t gcc_va, se_va, wrapper_va, tlmm_va;
static vm_offset_t arb_core, arb_cnfg, arb_observer;
static bool arb_ready, arb_tried;

static uint32_t g_level = 0;
static uint32_t g_wait_s = 20;
static bool g_rails = true;
static bool g_cts = false;
static bool g_fw_cts = true;
static bool g_keep = false;
static bool g_giveback = false;
static bool g_ibs = false;              /* vayu_bt_ibs: 0 keeps the NVM's in-band/deep sleep off */
static bool g_leinit_enabled;           /* vayu_bt_leinit=1: real LE disable+random before first 0x200b */
static bool g_leanswer_enabled;         /* vayu_bt_leanswer=1: answer 0x2007/0x200b locally */
static bool g_lelegacy_enabled;         /* vayu_bt_lelegacy=1: hide ext/periodic adv LE features */
static uint32_t g_lelegacy_cc_logged, g_lelegacy_adv_reports;
static bool g_airpods_mode;             /* f40 N06: vayu_bt_airpods=1 (default 0) */
static uint32_t g_le_ext_adv_reports;   /* f40 N06: 0x3e subevent 0x0d counter */
static uint32_t g_le_airpods_reports;   /* f40 N06: Continuity 0x07 counter */
static uint32_t g_le_trace;             /* vayu_bt_le_trace: 0 off, 1 the LE commands AirDrop needs, 2 all */
static bool g_le_probe;                 /* vayu_bt_le_probe=1: the LE capability probe after step 8 */
static uint32_t g_vsc_truth;            /* vayu_bt_vsc_truth: 0 off, 1 an unlisted opcode answers 0x01, 2 also 0xfce9 */
static uint32_t g_le_trace_lines;       /* per-command lines the tracer has printed */
static uint32_t g_le_apple_lines;       /* AD 0xFF 0x004C lines printed */
#define BT_LE_TRACE_MAX         128     /* per-command lines of the tracer in one run */
#define BT_LE_APPLE_MAX         16      /* AD 0xFF 0x004C lines in one run */
#define BT_VSC_UNKNOWN          0x01    /* HCI status: Unknown HCI Command, a non-Broadcom part's answer */
static uint32_t g_randaddr_mode;        /* vayu_bt_randaddr: 0 off, 1/2 0xfd48 -> real 0x2005 */
static bool g_nv_mac;                   /* vayu_bt_nv_mac=1: the phone's own BD address from fw/bt_mac into tag 2 */
static bool g_nv_mac_valid;             /* fw/bt_mac was read and holds an address */
static uint8_t g_nv_mac_addr[6];        /* that address in HCI order (the least significant octet first) */
static void bt_addr_say(const char *what, const uint8_t a[6]);
static volatile bool g_randaddr_reset_pending;
static bool g_randaddr_pending;         /* a real 0x2005 is out; its CC becomes the 0xfd48 answer */
static uint64_t g_randaddr_sent_us;
static uint8_t g_randaddr_addr[6];
static uint8_t g_randaddr_hold[8];      /* RX bytes held while they may be the 0x2005 CC */
static uint32_t g_randaddr_held;
static uint32_t g_le_cmd_logged;        /* kctl 0x200b/0x200c/0x2005/0xfd48 parameter lines */
#define BT_RANDADDR_TIMEOUT_US  2000000ull
#define BT_LE_CMD_LOG_MAX       256
static bool g_leinit_sent, g_leinit_addr_valid;
static volatile bool g_leinit_reset_pending;
static uint8_t g_leinit_random_addr[6];
static struct vayu_bt_leinit_rx g_leinit_rx;
static uint32_t g_adv_bridge_mode;      /* vayu_bt_adv_bridge=1|2 (or vayu_airdrop_f38=1) */
static struct vayu_bt_adv_bridge g_adv_bridge;
static volatile bool g_adv_bridge_reset_pending;
static uint32_t g_adv_bridge_logs;
static struct vayu_f47_bridge g_f47_bridge; /* F47_02_AIRDROP_BLE_TX */
static volatile bool g_f47_reset_pending;
static uint32_t g_f47_logs;
static uint32_t g_fw_rom = 0x21;        /* step 6's fw_rom: the crbtfw/crnv names; default 0x21 */

static bool g_step8_done = false;       /* "step 8 done" was printed: step 9 may run */
static bool g_step9_ok = false;         /* the tty/kctl are up: bt_finish() leaves everything running */
static bool g_ssp_mode = false;         /* vayu_bt_ssp_mode=1: write Simple Pairing mode on when it is off */
/*
 * A connect or a tty open asks the io thread for a clean H4 start. Set from another thread and
 * resolved in the io thread, where the framer lives (g_h4_rx is only ever read there).
 */
static volatile bool g_rx_fresh_request;
static volatile bool g_inject_reset_pending;    /* the client went away: its answers are not the next one's */
static volatile bool g_a2dp_reset_pending;      /* the client went away: forget stale ACL/SCO/A2DP state */

static bool g_rx_running = false;
static uint32_t g_baud = 2400;
static uint32_t g_fast_baud;            /* vayu_bt_baud=3000000: the wire's rate from step 8 on (0: 115200) */
static uint32_t g_tx_depth, g_rx_depth, g_tx_width;

static uint64_t g_dfs_rate[GCC_DFS_LEVELS];
static bool g_dfs_valid[GCC_DFS_LEVELS];

static uint32_t g_arb_channels;

/* vayu_bt_ble_fix=1 (default 0): deterministic legacy-LE CoreBluetooth + AirDrop Continuity mode. */
static bool g_ble_fix;
static bool g_ble_fix_loaded;
static bool g_ble_session_started;
static bool g_ble_scan_on;
static bool g_ble_adv_on;
static bool g_ble_rand_set;
static uint32_t g_ble_reconnects;
static uint32_t g_ble_ext_refused;
static uint32_t g_ble_fce9_refused;
static bool g_sc_done;
static bool g_lf_done;
static uint32_t g_inject_dropped;

static bool
bt_ble_fix_enabled(void)
{
	uint32_t value = 0;

	if (!g_ble_fix_loaded) {
		g_ble_fix = (PE_parse_boot_argn("vayu_bt_ble_fix", &value, sizeof(value)) && value != 0) ||
		    (PE_parse_boot_argn("vayu_bt_ble_pay", &value, sizeof(value)) && value != 0);
		g_ble_fix_loaded = true;
		if (g_ble_fix) {
			g_leinit_enabled = true;        /* real Scan Enable(0) + Random Address before 0x200b */
			g_lelegacy_enabled = true;      /* keep bluetoothd on legacy adv/scan HCI */
			g_leanswer_enabled = false;     /* lelegacy requires real controller replies */
			if (g_adv_bridge_mode >= 2) {
				/* N04_AIRDROP_F38_RANDADDR2: mode 2 returns instance 0 for 0xfd48 */
				g_randaddr_mode = 2;
			} else if (g_randaddr_mode == 0 || g_randaddr_mode == 2) {
				g_randaddr_mode = 1;    /* honest mode 1: translate 0xfd48 -> 0x2005, no fake inst */
			}
			printf("vayu-bt: ble_pay/fix: on (leinit=1 lelegacy=1 randaddr=%u; 64KB kctl, "
			    "RFR backpressure, H4-safe inject, 1ms poll, 64B TX chunk, LTK-masked)\n",
			    (unsigned)g_randaddr_mode);
		}
	}
	return g_ble_fix;
}

static bool
bt_ble_fix_ext_opcode(uint16_t opcode)
{
	switch (opcode) {
	case 0x2036: case 0x2037: case 0x2038: case 0x2039:
	case 0x203a: case 0x203b: case 0x203c: case 0x203d:
	case 0x203e: case 0x203f: case 0x2040: case 0x2041: case 0x2042:
		return true;
	default:
		return false;
	}
}

/* ---- small helpers ----------------------------------------------------------------------------- */

/* One 32-bit load, as before. */
static inline uint32_t
bt_rd(vm_offset_t base, uint32_t offset)
{
	return *(volatile uint32_t *)(base + offset);
}

/* One 32-bit store. Used for the SE (through bt_se_wr) and for the arbiter's read command only. */
static inline void
bt_wr(vm_offset_t base, uint32_t offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
}

static uint64_t
bt_now_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000;
}

/* IOSleep is not available here: a millisecond sleep is delay(us), in chunks that fit an int. */
static void
bt_sleep_ms(uint64_t ms)
{
	while (ms != 0) {
		uint32_t chunk = ms > 1000 ? 1000 : (uint32_t)ms;

		delay((int)(chunk * 1000));
		ms -= chunk;
	}
}

static void
bt_hex(char *out, size_t size, const uint8_t *bytes, uint32_t count)
{
	size_t at = 0;

	out[0] = 0;
	for (uint32_t i = 0; i < count && at + 4 < size; i++) {
		at += (size_t)snprintf(out + at, size - at, "%s%02x", i != 0 ? " " : "", (unsigned)bytes[i]);
	}
}

/* One line per 32 bytes at most, as the rules ask. */
static void
bt_dump_counted(const char *what, const uint8_t *bytes, uint32_t count)
{
	if (count == 0) {
		printf("vayu-bt: %s: 0 bytes\n", what);
		return;
	}
	for (uint32_t off = 0; off < count; off += 32) {
		char hex[3 * 32 + 1];
		uint32_t chunk = count - off > 32 ? 32 : count - off;

		bt_hex(hex, sizeof(hex), bytes + off, chunk);
		if (off == 0) {
			printf("vayu-bt: %s: %u bytes: %s\n", what, count, hex);
		} else {
			printf("vayu-bt: %s: ... %s\n", what, hex);
		}
	}
}

static const char *
bt_protocol_name(uint32_t protocol)
{
	switch (protocol) {
	case SE_PROTO_SPI:
		return "SPI";
	case SE_PROTO_UART:
		return "UART";
	case SE_PROTO_I2C:
		return "I2C";
	default:
		return "none/unknown";
	}
}

/* ---- GCC DFS read, read-only ------------------------------------------------------------------- */

/*
 * The state of one branch, as the loader reads it (xnuloader/loader.c nvt_gcc_branch_on) and as
 * vayu_qup_spi.c does: s_ahb is hardware-gated, so bit 31 stays set while its bus is idle and
 * bit 1 (HW_CTL) says "the clock will run when the bus moves". A hardware-gated s_ahb counts as
 * running; an m_ahb or SE3 with bit 31 set does not.
 */
static const char *
bt_branch_state(uint32_t value, bool hwcg)
{
	if (hwcg && (value & GCC_CBCR_HW_CTL) != 0) {
		return "hw-gated";
	}
	return (value & GCC_HALT_BIT) != 0 ? "OFF" : "on";
}

/* The wrapper 2 AHB path: m_ahb on, and s_ahb on or hardware-gated. */
static bool
bt_ahb_on(void)
{
	uint32_t s_ahb = bt_rd(gcc_va, GCC_WRAP2_S_AHB_HALT);
	uint32_t m_ahb = bt_rd(gcc_va, GCC_WRAP2_M_AHB_HALT);

	return ((s_ahb & GCC_HALT_BIT) == 0 || (s_ahb & GCC_CBCR_HW_CTL) != 0) &&
	       (m_ahb & GCC_HALT_BIT) == 0;
}

/*
 * The rate of one DFS level, from its DFSR, M and N words. Returns 0 and *valid = false when the
 * parent is not one of gcc_parent_map_0's three known sources.
 */
static uint64_t
bt_dfs_rate(uint32_t dfsr, uint32_t mreg, uint32_t nreg, bool *valid)
{
	uint32_t src = (dfsr >> GCC_DFSR_SRC_SHFT) & GCC_DFSR_SRC_MASK;
	uint32_t hid = (dfsr >> GCC_DFSR_HID_SHFT) & GCC_DFSR_HID_MASK;
	uint32_t mode = (dfsr >> GCC_DFSR_MODE_SHFT) & GCC_DFSR_MODE_MASK;
	uint64_t rate;

	*valid = false;
	switch (src) {
	case GCC_PARENT_XO:
		rate = GCC_XO_HZ;
		break;
	case GCC_PARENT_GPLL0:
		rate = GCC_GPLL0_HZ;
		break;
	case GCC_PARENT_GPLL0_EVEN:
		rate = GCC_GPLL0_EVEN_HZ;
		break;
	default:
		return 0;
	}
	if (hid != 0) {
		rate = rate * 2 / (hid + 1);
	}
	if (mode != 0) {
		uint32_t m = mreg & 0xffffu;
		uint32_t n = ((~nreg) & 0xffffu) + m;

		if (m == 0 || n == 0) {
			return 0;
		}
		rate = rate * m / n;
	}
	*valid = true;
	return rate;
}

/* ---- the PMIC arbiter, read only --------------------------------------------------------------- */

static void
bt_arb_lock(void)
{
	hakios_spmi_lock();
}

static void
bt_arb_unlock(void)
{
	hakios_spmi_unlock();
}

static const char *
bt_arb_wait(vm_offset_t channel)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status;

	nanoseconds_to_absolutetime(TRANSFER_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		status = bt_rd(channel, CHANNEL_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	return !(status & STATUS_DONE) ? "no answer from the arbiter" :
	       (status & STATUS_DENIED) ? "the arbiter refuses" :
	       (status & STATUS_FAILURE) ? "the transfer failed" :
	       (status & STATUS_DROPPED) ? DROPPED : NULL;
}

static const char *bt_spmi_read_once(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count);

/* A dropped transfer is asked for again, twice at most (the buttons' driver sees one now and then). */
static const char *
bt_spmi_read(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem = NULL;

	for (int tries = 0; tries < 3; tries++) {
		if ((problem = bt_spmi_read_once(p, reg, bytes, count)) == NULL || strcmp(problem, DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

/*
 * The arbiter's read command: the one store this file makes outside the SE. It does not change a
 * PMIC register, it is how an observer read is asked for (as vayu_camera.c and vayu_haptic.c do).
 */
static const char *
bt_spmi_read_once(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t channel;
	const char *problem;
	uint32_t data[2];

	if (!p->found) {
		return "no channel";
	}
	channel = arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * p->channel;
	bt_arb_lock();
	bt_wr(channel, CHANNEL_COMMAND, COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
	problem = bt_arb_wait(channel);
	data[0] = bt_rd(channel, OBSERVER_DATA0);
	data[1] = count > 4 ? bt_rd(channel, OBSERVER_DATA1) : 0;
	bt_arb_unlock();
	if (problem != NULL) {
		return problem;
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
	}
	return NULL;
}

/* Which channel is that ppid's; the first, unless a later one is ours to write through. */
static void
bt_find_channel(struct bt_rail *r)
{
	bool found = false;

	r->pmic.name = r->name;
	r->pmic.id = r->ppid;
	r->pmic.found = false;
	for (uint32_t n = 0; n < g_arb_channels; n++) {
		uint32_t map = bt_rd(arb_core, ARB_CHANNEL(n));
		uint32_t owner = 0xff;

		if (map == 0 || ((map >> 8) & 0xfff) != r->ppid) {
			continue;
		}
		if (arb_cnfg != 0) {
			owner = bt_rd(arb_cnfg, ARB_OWNER(n)) & 7;
		}
		if (!found || owner == ARB_SYSTEM) {
			r->pmic.found = true;
			r->pmic.channel = (uint16_t)n;
			found = true;
		}
		if (owner == ARB_SYSTEM) {
			break;
		}
	}
	if (!found) {
		printf("vayu-bt: pmic %s (ppid %#x): no channel of the arbiter\n", r->name,
		    (unsigned)r->ppid);
	}
}

static bool
bt_arb_setup(void)
{
	uint32_t version, channels;

	if (arb_ready) {
		return true;
	}
	if (arb_tried) {
		return false;
	}
	arb_tried = true;
	arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_cnfg = ml_io_map(ARB_CNFG_PHYS, ARB_CNFG_SIZE);
	arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	if (arb_core == 0 || arb_observer == 0) {
		printf("vayu-bt: pmic: cannot map the arbiter (core %#lx, observer %#lx): no readout\n",
		    (unsigned long)arb_core, (unsigned long)arb_observer);
		return false;
	}
	version = bt_rd(arb_core, ARB_VERSION);
	if (version < ARB_VERSION_5 || version >= ARB_VERSION_7) {
		printf("vayu-bt: pmic: the arbiter version %#x is not version 5: no readout\n", version);
		return false;
	}
	channels = bt_rd(arb_core, ARB_FEATURES) & 0x7ffu;
	if (channels == 0 || channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}
	g_arb_channels = channels;
	printf("vayu-bt: pmic: arbiter version %#x, %u channels%s\n", version, channels,
	    arb_cnfg == 0 ? " (the owner map is not readable)" : "");
	for (unsigned i = 0; i < BT_RAIL_COUNT; i++) {
		bt_find_channel(&bt_rails[i]);
	}
	arb_ready = true;
	return true;
}

static bool
bt_pmic_read(struct bt_rail *r)
{
	uint8_t type[2], status1, vset[2], mode, en;
	const char *problem;

	r->known = false;
	if (!arb_ready || !r->pmic.found) {
		printf("vayu-bt: pmic %s (ppid %#x): %s\n", r->name, (unsigned)r->ppid,
		    arb_ready ? "no channel" : "the arbiter is not readable");
		return false;
	}
	problem = bt_spmi_read(&r->pmic, PMIC_REG_TYPE, type, 2);
	if (problem == NULL) {
		problem = bt_spmi_read(&r->pmic, PMIC_REG_STATUS1, &status1, 1);
	}
	if (problem == NULL) {
		problem = bt_spmi_read(&r->pmic, PMIC_REG_VSET, vset, 2);
	}
	if (problem == NULL) {
		problem = bt_spmi_read(&r->pmic, PMIC_REG_MODE, &mode, 1);
	}
	if (problem == NULL) {
		problem = bt_spmi_read(&r->pmic, PMIC_REG_EN_CTL, &en, 1);
	}
	if (problem != NULL) {
		printf("vayu-bt: pmic %s (ppid %#x, channel %u): %s\n", r->name, (unsigned)r->ppid,
		    (unsigned)r->pmic.channel, problem);
		return false;
	}
	r->status1 = status1;
	r->vset = (uint16_t)(vset[0] | (vset[1] << 8));
	r->mode = mode;
	r->en_ctl = en;
	r->on = (en & PMIC_EN_CTL_ENABLED) != 0 || (status1 & PMIC_STATUS1_VREG_OK) != 0;
	r->known = true;
	printf("vayu-bt: pmic %s (ppid %#x, channel %u): type %u sub %u, status1 %#x (vreg ok %u), "
	    "vset %u mV, mode %#x, en_ctl %#x (enabled %u): %s\n", r->name, (unsigned)r->ppid,
	    (unsigned)r->pmic.channel, (unsigned)type[0], (unsigned)type[1], (unsigned)status1,
	    (status1 & PMIC_STATUS1_VREG_OK) ? 1 : 0, (unsigned)r->vset, (unsigned)mode,
	    (unsigned)en, (en & PMIC_EN_CTL_ENABLED) ? 1 : 0, r->on ? "on" : "off");
	return true;
}

static bool
bt_pmic_survey(void)
{
	bool all = true;

	if (!bt_arb_setup()) {
		return false;
	}
	for (unsigned i = 0; i < BT_RAIL_COUNT; i++) {
		if (!bt_pmic_read(&bt_rails[i])) {
			all = false;
		}
	}
	return all;
}

/* ---- the pins, read-only ------------------------------------------------------------------------ */

static bool
bt_tlmm_ready(void)
{
	uint32_t phys;

	if (tlmm_va == 0) {
		/* the four pins' 0x4000 window starts at CTS's cfg register (sys/vayu_sm8150_tlmm.h) */
		phys = vayu_tlmm_pin_phys(VAYU_TLMM_GPIO_BT_CTS);
		if (phys != 0) {
			tlmm_va = ml_io_map((vm_offset_t)phys, TLMM_BT_SIZE);
		}
	}
	if (tlmm_va == 0) {
		printf("vayu-bt: cannot map the TLMM window of pins 43-46: the pins are not read\n");
		return false;
	}
	return true;
}

/*
 * One mapping covers pins 43..46. In each 0x1000-byte block the cfg register is at +0x0 and
 * the io register at +0x4 (pinctrl-sm8150.c ctl_reg, and as vayu_qup_spi.c reads TLMM).
 * Returns true when all four are function 1 (qup13).
 */
static bool
bt_pins(void)
{
	static const char *const names[] = { "CTS", "RTS", "TX", "RX" };   /* GPIO 43..46: stock vayu.dts:11537-11620 */
	bool all = true;

	if (!bt_tlmm_ready()) {
		return false;
	}
	for (uint32_t i = 0; i < 4; i++) {
		uint32_t pin = 43 + i;
		uint32_t cfg = bt_rd(tlmm_va, TLMM_PIN_STRIDE * i);
		uint32_t io = bt_rd(tlmm_va, TLMM_PIN_STRIDE * i + 4);
		uint32_t function = (cfg >> TLMM_CFG_FUNC_SHFT) & TLMM_CFG_FUNC_MASK;
		uint32_t drive = (cfg >> TLMM_CFG_DRIVE_SHFT) & TLMM_CFG_DRIVE_MASK;

		printf("vayu-bt: gpio%u (%s): cfg %#x: function %u%s, pull %u, %u mA, oe %u; io %#x (in %u)\n",
		    pin, names[i], cfg, function, function == TLMM_CFG_FUNC_QUP13 ? " (qup13)" : "",
		    cfg & TLMM_CFG_PULL_MASK, (drive + 1) * 2, (cfg >> TLMM_CFG_OE_SHFT) & 1, io,
		    io & TLMM_IO_IN);
		if (function != TLMM_CFG_FUNC_QUP13) {
			all = false;
		}
	}
	return all;
}

/* CTS is GPIO 43's input bit; -1 when the pin cannot be read. */
static int
bt_cts_level(void)
{
	if (!bt_tlmm_ready()) {
		return -1;
	}
	return (bt_rd(tlmm_va, 4) & TLMM_IO_IN) != 0;
}

static void
bt_report_cts(const char *when)
{
	int cts = bt_cts_level();

	if (cts < 0) {
		printf("vayu-bt: %s is not readable\n", when);
	} else {
		printf("vayu-bt: %s is %s\n", when, cts != 0 ? "high" : "low");
	}
}

/* ---- the SE: mapping, guarded reads and logged writes ------------------------------------------- */

static bool
bt_se_ready(void)
{
	if (se_va != 0) {
		return true;
	}
	se_va = ml_io_map(QUP_SE_PHYS, QUP_SE_SIZE);
	if (se_va == 0) {
		printf("vayu-bt: cannot map the SE at 0xc8c000\n");
		return false;
	}
	return true;
}

/*
 * Offsets 0x0000..0x0fff only. An SE's 0x2000+ window is TrustZone-only; a read there hangs the
 * CPU, so the guard refuses it before any access.
 */
static uint32_t
bt_se_rd(uint32_t offset)
{
	if (offset >= 0x1000u || se_va == 0) {
		printf("vayu-bt: refusing an SE read at %#x (outside 0x0000..0x0fff)\n", offset);
		return 0xffffffffu;
	}
	return bt_rd(se_va, offset);
}

/*
 * Every state-changing SE write is printed before it is made, as the rules ask, except the TX
 * FIFO feed (one tx line per command is enough) and the firmware segments' quiet path, which
 * uses bt_wr directly as step 8 asks.
 */
static void
bt_se_wr(uint32_t offset, uint32_t value, const char *what)
{
	if (offset >= 0x1000u || se_va == 0) {
		printf("vayu-bt: refusing an SE write at %#x = %#x (%s)\n", offset, value, what);
		return;
	}
	printf("vayu-bt: write se %#x = %#x (%s)\n", offset, value, what);
	bt_wr(se_va, offset, value);
}

static void
bt_se_update(uint32_t offset, uint32_t bits, bool set, const char *what)
{
	uint32_t value = bt_se_rd(offset);

	value = set ? value | bits : value & ~bits;
	bt_se_wr(offset, value, what);
}

/* Wait for ((value & mask) != 0) == set; false on timeout. *last is the final read. */
static bool
bt_se_wait(uint32_t offset, uint32_t mask, bool set, uint32_t timeout_us, uint32_t *last)
{
	uint64_t deadline = bt_now_us() + timeout_us;
	uint32_t value;

	for (;;) {
		value = bt_se_rd(offset);
		if (((value & mask) != 0) == set) {
			if (last != NULL) {
				*last = value;
			}
			return true;
		}
		if (bt_now_us() >= deadline) {
			if (last != NULL) {
				*last = value;
			}
			return false;
		}
		delay(10);
	}
}

/*
 * The cancel/abort dance of geni_se_cancel_s_cmd()/geni_se_abort_s_cmd(): write cancel, wait for
 * its IRQ bit up to 10 ms, else write abort and wait for that. A command that finished on its own
 * (its STATUS active bit clear) counts as done.
 */
static bool
bt_cancel_wait(uint32_t irq_offset, uint32_t irq_bit, uint32_t status_bit, uint32_t *irq)
{
	uint64_t deadline = bt_now_us() + 10000;
	uint32_t value;

	for (;;) {
		value = bt_se_rd(irq_offset);
		if ((value & irq_bit) != 0 || (bt_se_rd(SE_GENI_STATUS) & status_bit) == 0) {
			*irq = value;
			return true;
		}
		if (bt_now_us() >= deadline) {
			*irq = value;
			return false;
		}
		delay(10);
	}
}

static bool
bt_cancel_side(const char *side, uint32_t status_bit, uint32_t ctrl_offset, uint32_t irq_offset,
    uint32_t clear_offset)
{
	uint32_t irq = 0;

	printf("vayu-bt: %s command active: cancel it\n", side);
	bt_se_wr(ctrl_offset, GENI_CMD_CANCEL, "cancel");
	if (!bt_cancel_wait(irq_offset, GENI_IRQ_CMD_CANCEL, status_bit, &irq)) {
		printf("vayu-bt: %s cancel did not complete: status %#x, irq %#x; abort\n", side,
		    bt_se_rd(SE_GENI_STATUS), irq);
		bt_se_wr(ctrl_offset, GENI_CMD_ABORT, "abort");
		if (!bt_cancel_wait(irq_offset, GENI_IRQ_CMD_ABORT, status_bit, &irq)) {
			printf("vayu-bt: %s abort did not complete: status %#x, irq %#x\n", side,
			    bt_se_rd(SE_GENI_STATUS), irq);
			bt_se_wr(clear_offset, 0xffffffffu, "clear the IRQs");
			return false;
		}
	}
	bt_se_wr(clear_offset, 0xffffffffu, "clear the IRQs");
	return true;
}

static bool
bt_cancel_m(void)
{
	return bt_cancel_side("M", SE_STATUS_M_ACTIVE, SE_GENI_M_CMD_CTRL_REG, SE_GENI_M_IRQ_STATUS,
	    SE_GENI_M_IRQ_CLEAR);
}

static bool
bt_cancel_s(void)
{
	return bt_cancel_side("S", SE_STATUS_S_ACTIVE, SE_GENI_S_CMD_CTRL_REG, SE_GENI_S_IRQ_STATUS,
	    SE_GENI_S_IRQ_CLEAR);
}

static bool
bt_cancel_active(void)
{
	if ((bt_se_rd(SE_GENI_STATUS) & SE_STATUS_M_ACTIVE) != 0 && !bt_cancel_m()) {
		return false;
	}
	if ((bt_se_rd(SE_GENI_STATUS) & SE_STATUS_S_ACTIVE) != 0 && !bt_cancel_s()) {
		return false;
	}
	return true;
}

static bool
bt_read_fifo_params(void)
{
	uint32_t hw0 = bt_se_rd(SE_HW_PARAM_0);
	uint32_t hw1 = bt_se_rd(SE_HW_PARAM_1);

	g_tx_depth = (hw0 >> FIFO_DEPTH_SHFT) & FIFO_DEPTH_MASK;
	g_tx_width = (hw0 >> TX_FIFO_WIDTH_SHFT) & TX_FIFO_WIDTH_MASK;
	g_rx_depth = (hw1 >> FIFO_DEPTH_SHFT) & FIFO_DEPTH_MASK;
	if (g_tx_depth == 0 || g_rx_depth < 2) {
		printf("vayu-bt: the FIFO depths read as tx %u words, rx %u words: stopping\n",
		    g_tx_depth, g_rx_depth);
		return false;
	}
	return true;
}

/* ---- baud rate: a DFS level and an integer divider ---------------------------------------------- */

static bool bt_start_rx(void);

static bool
bt_set_baud(uint32_t baud)
{
	uint64_t desired = (uint64_t)baud * UART_OVERSAMPLING;
	uint64_t rate = 0;
	uint32_t level = 0, divider;

	for (uint32_t i = 0; i < GCC_DFS_LEVELS; i++) {
		if (!g_dfs_valid[i] || g_dfs_rate[i] < desired || g_dfs_rate[i] % desired != 0) {
			continue;
		}
		if (rate == 0 || g_dfs_rate[i] < rate) {
			rate = g_dfs_rate[i];
			level = i;
		}
	}
	if (rate == 0) {
		printf("vayu-bt: baud %u: no DFS level is a multiple of %llu Hz: stopping\n", baud,
		    (unsigned long long)desired);
		return false;
	}
	divider = (uint32_t)(rate / desired);
	if (divider < 1 || divider > UART_MAX_DIV) {
		printf("vayu-bt: baud %u: the divider %u is outside 1..%u: stopping\n", baud, divider,
		    UART_MAX_DIV);
		return false;
	}
	if (g_rx_running && !bt_cancel_s()) {
		return false;
	}
	bt_se_wr(SE_GENI_CLK_SEL, level, "CLK_SEL: the DFS level");
	bt_se_wr(GENI_SER_M_CLK_CFG, (divider << SER_CLK_DIV_SHFT) | SER_CLK_EN, "M clock divider");
	bt_se_wr(GENI_SER_S_CLK_CFG, (divider << SER_CLK_DIV_SHFT) | SER_CLK_EN, "S clock divider");
	printf("vayu-bt: baud %u: dfs level %u (%llu Hz), divider %u\n", baud, level,
	    (unsigned long long)rate, divider);
	g_baud = baud;
	if (g_rx_running) {
		(void)bt_start_rx();
	}
	return true;
}

/* ---- RX and TX, polled (nothing routes the GIC interrupt) --------------------------------------- */

static bool
bt_start_rx(void)
{
	bt_se_wr(SE_GENI_S_IRQ_CLEAR, 0xffffffffu, "clear S IRQs");
	bt_se_wr(SE_GENI_S_CMD0, S_CMD_START_READ, "UART_START_READ, RFR open");
	g_rx_running = true;
	return true;
}

/*
 * Drain the RX FIFO into buf (at most max bytes kept) for timeout_us. The FIFO is always drained
 * completely: a word beyond max is dropped, not left to block the next read.
 */
static uint32_t
bt_rx(uint8_t *buf, uint32_t max, uint32_t timeout_us)
{
	uint64_t deadline = bt_now_us() + timeout_us;
	uint32_t got = 0;

	do {
		uint32_t status = bt_se_rd(SE_GENI_RX_FIFO_STATUS);
		uint32_t words = status & RX_FIFO_WC_MASK;

		if (words > 256) {
			/* A bus error can read as all ones; do not try to drain 33 million words. */
			printf("vayu-bt: rx_fifo_status %#x has an impossible word count %u: reading 256\n",
			    status, words);
			words = 256;
		}
		if (words != 0) {
			bool last = (status & RX_FIFO_LAST) != 0;
			uint32_t lbv = (status >> RX_FIFO_LBV_SHFT) & RX_FIFO_LBV_MASK;
			uint32_t bytes = 4 * (words - 1) + ((last && lbv != 0) ? lbv : 4);

			for (uint32_t w = 0; w < words; w++) {
				uint32_t word = bt_se_rd(SE_GENI_RX_FIFOn);

				for (uint32_t k = 0; k < 4; k++) {
					if (4 * w + k >= bytes) {
						break;
					}
					if (got < max) {
						buf[got++] = (uint8_t)(word >> (8 * k));
					}
				}
			}
			/* an IRQ acknowledge, not configuration: not printed (it would be one line per drain) */
			bt_wr(se_va, SE_GENI_S_IRQ_CLEAR, bt_se_rd(SE_GENI_S_IRQ_STATUS));
		} else {
			delay(200);
		}
	} while (bt_now_us() < deadline);
	return got;
}

/*
 * The TX half: wait for the M command to be idle, clear its IRQs, set the length, start it and
 * feed the FIFO. Up to 4 * tx_depth bytes fit the FIFO at once; longer writes (the firmware's
 * 243-byte segments) start the command first and, before every word, wait until the FIFO count
 * is below its depth, 1 ms at most per word. The FIFO feed itself is never logged word by word.
 * quiet: no tx line and no write lines at all (bt_wr directly), as the firmware segments ask; a
 * failure still prints.
 */
static bool
bt_tx_words(const uint8_t *bytes, uint32_t count, bool quiet)
{
	uint32_t words, status = 0, irq = 0;
	uint64_t extra;
	bool long_write = count > 4 * g_tx_depth;

	if (count == 0) {
		return true;
	}
	if (!quiet) {
		char hex[3 * 32 + 1];
		uint32_t shown = count > 32 ? 32 : count;

		bt_hex(hex, sizeof(hex), bytes, shown);
		printf("vayu-bt: tx %u bytes: %s%s\n", count, hex, count > shown ? " ..." : "");
	}
	if (!bt_se_wait(SE_GENI_STATUS, SE_STATUS_M_ACTIVE, false, 10000, &status)) {
		printf("vayu-bt: tx: the M command stays active: status %#x, m_irq %#x, tx_fifo %#x\n",
		    status, bt_se_rd(SE_GENI_M_IRQ_STATUS), bt_se_rd(SE_GENI_TX_FIFO_STATUS));
		return false;
	}
	if (quiet) {
		bt_wr(se_va, SE_GENI_M_IRQ_CLEAR, 0xffffffffu);
		bt_wr(se_va, SE_UART_TX_TRANS_LEN, count);
		bt_wr(se_va, SE_GENI_M_CMD0, M_OPCODE_START_TX);
	} else {
		bt_se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu, "clear M IRQs");
		bt_se_wr(SE_UART_TX_TRANS_LEN, count, "TX length");
		bt_se_wr(SE_GENI_M_CMD0, M_OPCODE_START_TX, "UART_START_TX");
	}
	words = (count + 3) / 4;
	for (uint32_t w = 0; w < words; w++) {
		uint32_t word = 0;

		if (long_write) {
			uint64_t deadline = bt_now_us() + 100000;   /* 100 ms: CTS may hold TX while the controller writes the patch */

			for (;;) {
				uint32_t txf = bt_se_rd(SE_GENI_TX_FIFO_STATUS);

				if ((txf & TX_FIFO_WC_MASK) < g_tx_depth) {
					break;
				}
				if (bt_now_us() >= deadline) {
					printf("vayu-bt: tx: the TX FIFO stays full before word %u of "
					    "%u: status %#x, m_irq %#x, tx_fifo %#x\n", w + 1, words,
					    bt_se_rd(SE_GENI_STATUS), bt_se_rd(SE_GENI_M_IRQ_STATUS), txf);
					if (quiet) {
						bt_wr(se_va, SE_GENI_M_IRQ_CLEAR,
						    bt_se_rd(SE_GENI_M_IRQ_STATUS));
					} else {
						bt_se_wr(SE_GENI_M_IRQ_CLEAR,
						    bt_se_rd(SE_GENI_M_IRQ_STATUS),
						    "clear the M IRQs that were set");
					}
					(void)bt_cancel_m();
					return false;
				}
				delay(10);
			}
		}
		for (uint32_t k = 0; k < 4; k++) {
			uint32_t at = 4 * w + k;

			if (at < count) {
				word |= (uint32_t)bytes[at] << (8 * k);
			}
		}
		/*
		 * The FIFO feed is not logged word by word in either path: the one tx line above is
		 * the command's line.
		 */
		bt_wr(se_va, SE_GENI_TX_FIFOn, word);
	}
	extra = (uint64_t)2 * (10ull * count * 1000000ull / g_baud);
	if (!bt_se_wait(SE_GENI_M_IRQ_STATUS, GENI_IRQ_CMD_DONE, true,
	    (uint32_t)(20000ull + extra), &irq)) {
		printf("vayu-bt: tx timeout: status %#x, m_irq %#x, tx_fifo_status %#x, m_clk_cfg %#x\n",
		    bt_se_rd(SE_GENI_STATUS), irq, bt_se_rd(SE_GENI_TX_FIFO_STATUS),
		    bt_se_rd(GENI_SER_M_CLK_CFG));
		if (quiet) {
			bt_wr(se_va, SE_GENI_M_IRQ_CLEAR, irq);
		} else {
			bt_se_wr(SE_GENI_M_IRQ_CLEAR, irq, "clear the M IRQs that were set");
		}
		(void)bt_cancel_m();
		return false;
	}
	if (quiet) {
		bt_wr(se_va, SE_GENI_M_IRQ_CLEAR, irq);
	} else {
		bt_se_wr(SE_GENI_M_IRQ_CLEAR, irq, "clear the M IRQs that were set");
	}
	return true;
}

static bool
bt_tx(const uint8_t *bytes, uint32_t count)
{
	return bt_tx_words(bytes, count, false);
}

/* The firmware's path: no tx line, no per-write lines. */
static bool
bt_tx_quiet(const uint8_t *bytes, uint32_t count)
{
	return bt_tx_words(bytes, count, true);
}

/* ---- H4: find one complete event in what the controller has said --------------------------------- */

struct bt_h4 {
	uint8_t data[512];
	uint32_t got;
	uint32_t off;           /* where the event starts in data */
	uint32_t len;           /* 3 + the length byte */
	bool found;
};

/*
 * The first complete H4 event ("04 code len payload..."), skipping leading 0xfd/0xfc/0xfe (the
 * in-band sleep bytes) and any other byte. A 0x04 without its whole event means "need more".
 */
static bool
bt_h4_find(const uint8_t *bytes, uint32_t count, uint32_t *off, uint32_t *len)
{
	for (uint32_t i = 0; i < count; i++) {
		uint32_t total;

		if (bytes[i] != 0x04) {
			continue;
		}
		if (i + 3 > count) {
			return false;
		}
		total = 3u + bytes[i + 2];
		if (i + total > count) {
			return false;
		}
		*off = i;
		*len = total;
		return true;
	}
	return false;
}

static uint16_t
bt_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t
bt_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t
bt_le24(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

/*
 * Collect until one complete H4 event that matches is there or timeout_ms passes. The caller has
 * already sent the command. want_event: 0 for any event, else the event code (0xff for the
 * download's vendor ack). want_opcode as in bt_h4_xfer.
 */
static void
bt_h4_collect(uint8_t want_event, uint16_t want_opcode, uint32_t timeout_ms, struct bt_h4 *h4)
{
	uint64_t deadline;
	uint32_t from = 0;      /* events before this offset were stepped over already */

	h4->got = 0;
	h4->off = 0;
	h4->len = 0;
	h4->found = false;
	deadline = bt_now_us() + (uint64_t)timeout_ms * 1000;
	for (;;) {
		/*
		 * An event that is not the one wanted (a vendor event, another opcode's answer) is
		 * logged and stepped over; the search goes on after it.
		 */
		while (bt_h4_find(h4->data + from, h4->got - from, &h4->off, &h4->len)) {
			const uint8_t *event = h4->data + from + h4->off;

			h4->off += from;
			if ((want_event == 0 || event[1] == want_event) &&
			    (want_opcode == 0 ||
			    (event[1] == 0x0e && event[2] >= 3 && bt_le16(event + 4) == want_opcode))) {
				h4->found = true;
				return;
			}
			bt_dump_counted("an event that is not the answer (stepped over)", event, h4->len);
			from = h4->off + h4->len;
		}
		{
			uint64_t now = bt_now_us();
			uint32_t slice;

			if (now >= deadline || h4->got >= sizeof(h4->data)) {
				return;
			}
			slice = (uint32_t)(deadline - now);
			if (slice > 10000) {
				slice = 10000;
			}
			h4->got += bt_rx(h4->data + h4->got, (uint32_t)(sizeof(h4->data) - h4->got), slice);
		}
	}
}

/*
 * Send one HCI command and collect until one complete H4 event is there or timeout_ms passes.
 * False only when the command could not be sent; h4->found says whether an event came. drain:
 * drop and log whatever the step before left in the RX FIFO first (the firmware segments set it
 * off, so the ack of the segment before is never thrown away).
 */
static bool
bt_h4_xfer(const uint8_t *command, uint32_t count, uint16_t want_opcode, uint32_t timeout_ms,
    struct bt_h4 *h4, bool drain)
{
	if (drain) {
		/* Whatever is still in the RX FIFO belongs to the step before: log it and drop it. */
		uint8_t stale[64];
		uint32_t n = bt_rx(stale, sizeof(stale), 2000);

		if (n != 0) {
			bt_dump_counted("rx left over before this command (dropped)", stale, n);
		}
	}
	if (!bt_tx(command, count)) {
		return false;
	}
	bt_h4_collect(0, want_opcode, timeout_ms, h4);
	return true;
}

/* The bytes skipped before the event, when there are any. */
static void
bt_h4_skipped(const char *what, const struct bt_h4 *h4)
{
	if (h4->found && h4->off != 0) {
		bt_dump_counted(what, h4->data, h4->off);
	}
}

/* One Command Complete for opcode: payload[0] = num, [1..2] = opcode, [3] = status. */
static bool
bt_cmd_complete(const struct bt_h4 *h4, uint16_t opcode, const uint8_t **payload, uint32_t *plen)
{
	const uint8_t *event;

	if (!h4->found) {
		return false;
	}
	event = h4->data + h4->off;
	if (event[1] != 0x0e || event[2] < 4) {
		return false;
	}
	if (bt_le16(event + 4) != opcode) {
		return false;
	}
	*payload = event + 3;
	*plen = event[2];
	return true;
}

/*
 * vayu_bt_le_probe=1: what the controller itself says about LE, once the firmware is in.
 *
 * Every status printed here is a byte the controller sent: nothing is answered for it and no payload
 * is ever built.  An advertisement this host invented would be a fake, and a fake AirDrop payload is
 * the one thing this file must not have.
 */
static int
bt_le_probe_cmd(uint16_t opcode, const uint8_t *params, uint32_t nparams, uint8_t *out,
    uint32_t out_max, uint32_t *out_len)
{
	uint8_t command[4 + 32];
	struct bt_h4 h4;
	const uint8_t *answer = NULL;
	uint32_t alen = 0, i;

	if (nparams > 32) {
		return -1;
	}
	command[0] = 0x01;                              /* H4: command */
	command[1] = (uint8_t)opcode;
	command[2] = (uint8_t)(opcode >> 8);
	command[3] = (uint8_t)nparams;
	for (i = 0; i < nparams; i++) {
		command[4 + i] = params[i];
	}
	if (!bt_h4_xfer(command, 4 + nparams, opcode, 500, &h4, true) ||
	    !bt_cmd_complete(&h4, opcode, &answer, &alen) || alen < 4) {
		return -1;
	}
	if (out != NULL && out_len != NULL) {
		*out_len = alen - 4 < out_max ? alen - 4 : out_max;
		for (i = 0; i < *out_len; i++) {
			out[i] = answer[4 + i];
		}
	}
	return answer[3];
}

static void
bt_le_probe_say(const char *what, int status, const uint8_t *answer, uint32_t n)
{
	uint32_t i;

	printf("vayu-bt: le probe: %s: status %d", what, status);
	for (i = 0; i < n && i < 12; i++) {
		printf(" %02x", answer[i]);
	}
	printf("\n");
}

static void
bt_le_probe(void)
{
	static const uint8_t adv_params[15] = {
		0x00, 0x08,             /* interval min 0x0800 = 1.28 s */
		0x00, 0x08,             /* interval max */
		0x03,                   /* ADV_NONCONN_IND: heard by everybody, connects to nobody */
		0x00,                   /* own address type: public */
		0x00,                   /* peer address type */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x07,                   /* all three advertising channels */
		0x00                    /* filter policy: process all */
	};
	static const uint8_t adv_data[1] = { 0x00 };    /* Advertising_Data_Length = 0: nothing */
	static const uint8_t adv_on[1] = { 0x01 };
	static const uint8_t adv_off[1] = { 0x00 };
	static const uint8_t scan_params[7] = { 0x00, 0x60, 0x00, 0x30, 0x00, 0x00, 0x00 };
	static const uint8_t scan_on[2] = { 0x01, 0x00 };
	static const uint8_t scan_off[1] = { 0x00 };
	uint8_t answer[16];
	uint32_t n = 0;
	int status;

	printf("vayu-bt: le probe: the controller's own answers; nothing here is synthesized\n");
	status = bt_le_probe_cmd(0x2002, NULL, 0, answer, sizeof(answer), &n);
	bt_le_probe_say("LE Read Buffer Size", status, answer, n);
	status = bt_le_probe_cmd(0x2003, NULL, 0, answer, sizeof(answer), &n);
	bt_le_probe_say("LE Read Local Supported Features", status, answer, n);
	status = bt_le_probe_cmd(0x201c, NULL, 0, answer, sizeof(answer), &n);
	bt_le_probe_say("LE Read Supported States", status, answer, n);
	printf("vayu-bt: le probe: LE_Supported_States is the 8-byte bitmap of Core 5.x Vol 4 Part E\n");
	printf("vayu-bt: le probe: 7.8.27: bits 0..8 are the nine single states (non-connectable,\n");
	printf("vayu-bt: le probe: scannable, connectable and directed advertising, passive scan, active\n");
	printf("vayu-bt: le probe: scan, initiating, connection as master, connection as slave); a later\n");
	printf("vayu-bt: le probe: bit is set when a combination of them is supported\n");
	status = bt_le_probe_cmd(0x2007, NULL, 0, answer, sizeof(answer), &n);
	bt_le_probe_say("LE Read Advertising Channel TX Power", status, answer, n);

	status = bt_le_probe_cmd(0x2006, adv_params, sizeof(adv_params), NULL, 0, NULL);
	printf("vayu-bt: le probe: LE Set Advertising Parameters: status %d\n", status);
	status = bt_le_probe_cmd(0x2008, adv_data, sizeof(adv_data), NULL, 0, NULL);
	printf("vayu-bt: le probe: LE Set Advertising Data (empty): status %d\n", status);
	status = bt_le_probe_cmd(0x200a, adv_on, sizeof(adv_on), NULL, 0, NULL);
	printf("vayu-bt: le probe: LE Set Advertising Enable(1): status %d%s\n", status,
	    status == 0 ? " -- the controller is advertising an empty set" : "");
	bt_sleep_ms(200);
	status = bt_le_probe_cmd(0x200a, adv_off, sizeof(adv_off), NULL, 0, NULL);
	printf("vayu-bt: le probe: LE Set Advertising Enable(0): status %d\n", status);

	status = bt_le_probe_cmd(0x200b, scan_params, sizeof(scan_params), NULL, 0, NULL);
	printf("vayu-bt: le probe: LE Set Scan Parameters (passive, 60/30 ms): status %d\n", status);
	status = bt_le_probe_cmd(0x200c, scan_on, sizeof(scan_on), NULL, 0, NULL);
	printf("vayu-bt: le probe: LE Set Scan Enable(1): status %d%s\n", status,
	    status == 0 ? " -- this is the status bluetoothd's own 0x200c needs" : "");
	{
		uint8_t heard[256];
		uint32_t got = bt_rx(heard, sizeof(heard), 300000), reports = 0, i;

		for (i = 0; i + 4 <= got; i++) {
			if (heard[i] == 0x04 && heard[i + 1] == 0x3e && heard[i + 3] == 0x02) {
				reports++;
			}
		}
		printf("vayu-bt: le probe: %u advertising report(s) in 300 ms of scanning, %u byte(s)\n",
		    (unsigned)reports, (unsigned)got);
	}
	status = bt_le_probe_cmd(0x200c, scan_off, sizeof(scan_off), NULL, 0, NULL);
	printf("vayu-bt: le probe: LE Set Scan Enable(0): status %d\n", status);
}
/* ---- step 1: the read-only look ---------------------------------------------------------------- */

static bool
bt_step1(void)
{
	uint32_t vote, s_ahb, m_ahb, se3, cmd, cfg, dfs;
	bool ahb_on;

	printf("vayu-bt: step 1: a read-only look at QUP wrapper 2 SE3 (the Bluetooth UART) and GPIO 43-46\n");

	gcc_va = ml_io_map(GCC_PHYS, GCC_SIZE);
	if (gcc_va == 0) {
		printf("vayu-bt: cannot map GCC at 0x100000: nothing read\n");
		return false;
	}

	/*
	 * The vote and the two wrapper AHB halt registers first: they alone decide whether an
	 * SE register read can be made at all. Nothing in this block touches the SE.
	 */
	vote = bt_rd(gcc_va, GCC_QUPV3_VOTE);
	s_ahb = bt_rd(gcc_va, GCC_WRAP2_S_AHB_HALT);
	m_ahb = bt_rd(gcc_va, GCC_WRAP2_M_AHB_HALT);
	printf("vayu-bt: gcc vote 0x52014 = %#x: s_ahb %u m_ahb %u se3 %u\n", vote,
	    (vote & GCC_VOTE_S_AHB) ? 1 : 0, (vote & GCC_VOTE_M_AHB) ? 1 : 0,
	    (vote & GCC_VOTE_SE3) ? 1 : 0);

	se3 = bt_rd(gcc_va, GCC_WRAP2_S3_HALT);
	printf("vayu-bt: gcc s_ahb 0x1e008 = %#x (%s), m_ahb 0x1e004 = %#x (%s), se3 0x1e4d4 = %#x (%s)\n",
	    s_ahb, bt_branch_state(s_ahb, true), m_ahb, bt_branch_state(m_ahb, false), se3,
	    bt_branch_state(se3, false));

	cmd = bt_rd(gcc_va, GCC_WRAP2_S3_CMD);
	cfg = bt_rd(gcc_va, GCC_WRAP2_S3_CFG);
	dfs = bt_rd(gcc_va, GCC_WRAP2_S3_DFS);
	printf("vayu-bt: se3 rcg cmd %#x cfg %#x dfs %#x: source %u, divider %u, root %s\n", cmd, cfg, dfs,
	    (cfg & GCC_CFG_SRC_MASK) >> GCC_CFG_SRC_SHFT, cfg & GCC_CFG_DIV_MASK,
	    (cmd & GCC_CMD_ROOT_OFF) ? "off" : "on");
	printf("vayu-bt: se3 dfs word (cmd + 0x14) = %#x: enable %u\n", dfs, (dfs & GCC_DFSR_DFS_EN) ? 1 : 0);

	if ((dfs & GCC_DFSR_DFS_EN) == 0) {
		/*
		 * Run 031412: the loader programs the RCG itself and leaves DFS off, so every
		 * DFSR/M/N word reads 0. The RCG's CFG has a DFSR's layout; its M and N sit at
		 * cmd + 8 and cmd + 0xc. That one rate is level 0; the other levels do not exist.
		 */
		uint32_t m = bt_rd(gcc_va, GCC_WRAP2_S3_RCG_M);
		uint32_t n = bt_rd(gcc_va, GCC_WRAP2_S3_RCG_N);
		bool valid;

		g_dfs_rate[0] = bt_dfs_rate(cfg, m, n, &valid);
		g_dfs_valid[0] = valid;
		for (uint32_t i = 1; i < GCC_DFS_LEVELS; i++) {
			g_dfs_rate[i] = 0;
			g_dfs_valid[i] = false;
		}
		printf("vayu-bt: se3 rcg is not in DFS: its one rate is %llu Hz (cfg %#x m %#x n %#x)\n",
		    (unsigned long long)g_dfs_rate[0], cfg, m, n);
	} else {
		/* The eight DFS levels: one line each, as geni's RCG keeps them. */
		for (uint32_t i = 0; i < GCC_DFS_LEVELS; i++) {
			uint32_t dfsr = bt_rd(gcc_va, GCC_WRAP2_S3_DFSR(i));
			uint32_t m = bt_rd(gcc_va, GCC_WRAP2_S3_M(i));
			uint32_t n = bt_rd(gcc_va, GCC_WRAP2_S3_N(i));
			uint32_t src = (dfsr >> GCC_DFSR_SRC_SHFT) & GCC_DFSR_SRC_MASK;
			uint32_t hid = (dfsr >> GCC_DFSR_HID_SHFT) & GCC_DFSR_HID_MASK;
			uint32_t mode = (dfsr >> GCC_DFSR_MODE_SHFT) & GCC_DFSR_MODE_MASK;
			bool valid;

			g_dfs_rate[i] = bt_dfs_rate(dfsr, m, n, &valid);
			g_dfs_valid[i] = valid;
			printf("vayu-bt: dfs level %u: dfsr %#x m %#x n %#x: src %u hid %u mode %u = %llu Hz%s\n",
			    i, dfsr, m, n, src, hid, mode, (unsigned long long)g_dfs_rate[i],
			    valid ? "" : " (source unknown: level skipped)");
		}
	}

	ahb_on = ((s_ahb & GCC_HALT_BIT) == 0 || (s_ahb & GCC_CBCR_HW_CTL) != 0) &&
		 (m_ahb & GCC_HALT_BIT) == 0;
	if (ahb_on && (s_ahb & GCC_HALT_BIT) != 0) {
		printf("vayu-bt: wrapper 2 s_ahb is hardware-gated (%#x): it counts as running, "
		    "as the loader and vayu_qup_spi.c treat it\n", s_ahb);
	}

	wrapper_va = ml_io_map(QUP_WRAPPER_PHYS, QUP_WRAPPER_SIZE);
	if (wrapper_va == 0) {
		printf("vayu-bt: cannot map QUP wrapper 2 at 0xcc0000: QUPV3_HW_VER not read\n");
	} else if (!ahb_on) {
		printf("vayu-bt: qup wrapper 2 QUPV3_HW_VER 0xcc0004: not read while the wrapper AHB clock is off\n");
	} else {
		printf("vayu-bt: qup wrapper 2 QUPV3_HW_VER 0xcc0004 = %#x\n",
		    bt_rd(wrapper_va, QUPV3_HW_VER));
	}

	if (!ahb_on) {
		printf("vayu-bt: wrapper 2 AHB clock off (s_ahb %#x, m_ahb %#x): the SE is not read\n",
		    s_ahb, m_ahb);
	} else if (!bt_se_ready()) {
		printf("vayu-bt: cannot map the SE at 0xc8c000: it is not read\n");
	} else {
		uint32_t fw = bt_se_rd(GENI_FW_REVISION_RO);
		uint32_t status = bt_se_rd(SE_GENI_STATUS);
		uint32_t clk_sel = bt_se_rd(SE_GENI_CLK_SEL);
		uint32_t protocol = (fw & FW_REV_PROTOCOL_MSK) >> FW_REV_PROTOCOL_SHFT;
		uint32_t version = fw & FW_REV_VERSION_MSK;
		uint32_t mclk = bt_se_rd(GENI_SER_M_CLK_CFG);
		uint32_t sclk = bt_se_rd(GENI_SER_S_CLK_CFG);
		uint32_t if_dis = bt_se_rd(GENI_IF_DISABLE_RO);
		uint32_t dma = bt_se_rd(SE_GENI_DMA_MODE_EN);
		uint32_t mcmd = bt_se_rd(SE_GENI_M_CMD0);
		uint32_t mirq = bt_se_rd(SE_GENI_M_IRQ_STATUS);
		uint32_t men = bt_se_rd(SE_GENI_M_IRQ_EN);
		uint32_t scmd = bt_se_rd(SE_GENI_S_CMD0);
		uint32_t sirq = bt_se_rd(SE_GENI_S_IRQ_STATUS);
		uint32_t sen = bt_se_rd(SE_GENI_S_IRQ_EN);
		uint32_t txf = bt_se_rd(SE_GENI_TX_FIFO_STATUS);
		uint32_t rxf = bt_se_rd(SE_GENI_RX_FIFO_STATUS);
		uint32_t irqen = bt_se_rd(SE_IRQ_EN);
		uint32_t hw0 = bt_se_rd(SE_HW_PARAM_0);
		uint32_t hw1 = bt_se_rd(SE_HW_PARAM_1);

		g_tx_depth = (hw0 >> FIFO_DEPTH_SHFT) & FIFO_DEPTH_MASK;
		g_tx_width = (hw0 >> TX_FIFO_WIDTH_SHFT) & TX_FIFO_WIDTH_MASK;
		g_rx_depth = (hw1 >> FIFO_DEPTH_SHFT) & FIFO_DEPTH_MASK;

		printf("vayu-bt: se3 at 0xc8c000: fw revision %#x (protocol %u = %s, version %#x), "
		    "status %#x, clk_sel %#x\n", fw, protocol, bt_protocol_name(protocol), version, status,
		    clk_sel);
		printf("vayu-bt: the SE is loaded as UART: %s\n", protocol == SE_PROTO_UART ? "YES" : "NO");
		printf("vayu-bt: se3 status 0x040 = %#x: m command active %u, s command active %u\n",
		    status, (status & SE_STATUS_M_ACTIVE) ? 1 : 0, (status & SE_STATUS_S_ACTIVE) ? 1 : 0);
		printf("vayu-bt: se3 ser_m_clk_cfg 0x048 = %#x (enable %u, divider %u), "
		    "ser_s_clk_cfg 0x04c = %#x (enable %u, divider %u)\n", mclk, (mclk & SER_CLK_EN) ? 1 : 0,
		    (mclk >> SER_CLK_DIV_SHFT) & SER_CLK_DIV_MASK, sclk, (sclk & SER_CLK_EN) ? 1 : 0,
		    (sclk >> SER_CLK_DIV_SHFT) & SER_CLK_DIV_MASK);
		printf("vayu-bt: se3 if_disable_ro 0x064 = %#x: FIFO %s\n", if_dis,
		    (if_dis & IF_DISABLE_FIFO) ? "DISABLED" : "allowed");
		printf("vayu-bt: se3 fw_revision 0x068 = %#x (protocol %u = %s, version %#x), "
		    "clk_sel 0x07c = %#x (dfs level %u)\n", fw, protocol, bt_protocol_name(protocol),
		    version, clk_sel, clk_sel & 0x7u);
		printf("vayu-bt: se3 dma_mode_en 0x258 = %#x: %s\n", dma,
		    (dma & 1u) ? "DMA mode" : "FIFO mode");
		printf("vayu-bt: se3 m_cmd0 0x600 = %#x, m_irq_status 0x610 = %#x, m_irq_en 0x614 = %#x\n",
		    mcmd, mirq, men);
		printf("vayu-bt: se3 s_cmd0 0x630 = %#x, s_irq_status 0x640 = %#x, s_irq_en 0x644 = %#x\n",
		    scmd, sirq, sen);
		printf("vayu-bt: se3 tx_fifo_status 0x800 = %#x (%u words), rx_fifo_status 0x804 = %#x "
		    "(%u words, last %u, last byte valid %u)\n", txf, txf & TX_FIFO_WC_MASK, rxf,
		    rxf & RX_FIFO_WC_MASK, (rxf & RX_FIFO_LAST) ? 1 : 0,
		    (rxf >> RX_FIFO_LBV_SHFT) & RX_FIFO_LBV_MASK);
		printf("vayu-bt: se3 irq_en 0xe1c = %#x\n", irqen);
		printf("vayu-bt: se3 hw_param_0 0xe24 = %#x (tx depth %u words, width %u bits), "
		    "hw_param_1 0xe28 = %#x (rx depth %u words)\n", hw0,
		    (hw0 >> FIFO_DEPTH_SHFT) & FIFO_DEPTH_MASK,
		    (hw0 >> TX_FIFO_WIDTH_SHFT) & TX_FIFO_WIDTH_MASK, hw1,
		    (hw1 >> FIFO_DEPTH_SHFT) & FIFO_DEPTH_MASK);
	}

	(void)bt_pins();
	(void)bt_pmic_survey();

	printf("vayu-bt: step 1 done, nothing written\n");
	return true;
}

/* ---- step 2: the clock, the GENI UART at 2400 8N1 and RX ---------------------------------------- */

static bool
bt_step2(void)
{
	uint32_t halt, fw, protocol, if_dis;

	printf("vayu-bt: step 2: the SE3 clock, the GENI UART at 2400 8N1, RX running\n");
	if (gcc_va == 0) {
		printf("vayu-bt: step 2: step 1 did not map GCC: stopping\n");
		return false;
	}
	halt = bt_rd(gcc_va, GCC_WRAP2_S3_HALT);
	if ((halt & GCC_HALT_BIT) != 0) {
		printf("vayu-bt: step 2: the SE3 clock is off: run with the loader's vayu_bt_loader=2\n");
		return false;
	}
	printf("vayu-bt: step 2: the SE3 clock is on (0x1e4d4 = %#x)\n", halt);

	/* The same AHB condition as step 1 (hardware-gated s_ahb counts as running). */
	if (!bt_ahb_on()) {
		printf("vayu-bt: step 2: the wrapper 2 AHB clock is off (s_ahb %#x, m_ahb %#x): "
		    "run with the loader's vayu_bt_loader=2\n",
		    bt_rd(gcc_va, GCC_WRAP2_S_AHB_HALT), bt_rd(gcc_va, GCC_WRAP2_M_AHB_HALT));
		return false;
	}
	if (!bt_se_ready()) {
		return false;
	}
	fw = bt_se_rd(GENI_FW_REVISION_RO);
	protocol = (fw & FW_REV_PROTOCOL_MSK) >> FW_REV_PROTOCOL_SHFT;
	if (protocol != SE_PROTO_UART) {
		printf("vayu-bt: step 2: the SE's firmware is protocol %u (%s), not UART: stopping\n",
		    protocol, bt_protocol_name(protocol));
		return false;
	}
	if_dis = bt_se_rd(GENI_IF_DISABLE_RO);
	if ((if_dis & IF_DISABLE_FIFO) != 0) {
		printf("vayu-bt: FIFO interface disabled by firmware: this SE needs GSI/DMA; stopping\n");
		return false;
	}
	if (!bt_read_fifo_params()) {
		return false;
	}
	if (!bt_cancel_active()) {
		printf("vayu-bt: step 2: a command would not cancel: stopping\n");
		return false;
	}

	/* vendor geni_se_init() + geni_se_select_fifo_mode() */
	bt_se_update(GENI_CGC_CTRL, GENI_CGC_DEFAULT, true, "GENI_CGC_CTRL |= 0x7f");
	bt_se_update(SE_DMA_GENERAL_CFG, DMA_CGC_DEFAULT, true, "SE_DMA_GENERAL_CFG |= 0xf");
	bt_se_wr(GENI_OUTPUT_CTRL, GENI_OUTPUT_DEFAULT, "GENI_OUTPUT_CTRL = 0x7f");
	bt_se_wr(GENI_FORCE_DEFAULT_REG, 1u, "GENI_FORCE_DEFAULT_REG = 1");
	bt_se_update(SE_IRQ_EN, SE_IRQ_BITS, true, "SE_IRQ_EN |= 0xf");
	bt_se_update(SE_GENI_DMA_MODE_EN, 1u, false, "SE_GENI_DMA_MODE_EN &= ~1 (FIFO)");
	bt_se_wr(SE_GSI_EVENT_EN, 0, "SE_GSI_EVENT_EN = 0");
	bt_se_wr(SE_GENI_RX_WATERMARK, g_rx_depth / 2, "RX watermark");
	bt_se_wr(SE_GENI_RX_RFR_WATERMARK, g_rx_depth - 2, "RX RFR watermark");
	bt_se_wr(SE_GENI_M_IRQ_CLEAR, 0xffffffffu, "clear M IRQs");
	bt_se_wr(SE_GENI_S_IRQ_CLEAR, 0xffffffffu, "clear S IRQs");
	bt_se_wr(SE_DMA_TX_IRQ_CLR, 0xffffffffu, "clear DMA TX IRQs");
	bt_se_wr(SE_DMA_RX_IRQ_CLR, 0xffffffffu, "clear DMA RX IRQs");

	/* vendor msm_geni_serial.c: four 8-bit chars per word, LSB first */
	bt_se_wr(SE_UART_TX_PACKING_CFG0, 0x0004380eu, "TX packing cfg0");
	bt_se_wr(SE_UART_TX_PACKING_CFG1, 0x000c3e0eu, "TX packing cfg1");
	bt_se_wr(SE_UART_RX_PACKING_CFG0, 0x0004380eu, "RX packing cfg0");
	bt_se_wr(SE_UART_RX_PACKING_CFG1, 0x000c3e0eu, "RX packing cfg1");
	bt_se_wr(SE_UART_RX_STALE_CNT, UART_STALE_CNT, "RX stale count 10 * 16");
	bt_se_wr(SE_UART_MANUAL_RFR, 0x80000000u, "manual RFR, ready");
	delay(10);
	bt_se_wr(SE_UART_MANUAL_RFR, 0x80000002u, "manual RFR, not ready during setup");
	bt_se_wr(SE_UART_LOOPBACK_CFG, 0, "no loopback");
	bt_se_wr(SE_UART_TX_TRANS_CFG, g_cts ? 0u : TX_TRANS_CTS_MASK,
	    g_cts ? "honour CTS" : "ignore CTS");
	bt_se_wr(SE_UART_RX_TRANS_CFG, 0, "RX trans cfg");
	bt_se_wr(SE_UART_TX_PARITY_CFG, 0, "no TX parity");
	bt_se_wr(SE_UART_RX_PARITY_CFG, 0, "no RX parity");
	bt_se_wr(SE_UART_TX_WORD_LEN, UART_WORD_LEN, "8-bit TX words");
	bt_se_wr(SE_UART_RX_WORD_LEN, UART_WORD_LEN, "8-bit RX words");
	bt_se_wr(SE_UART_TX_STOP_BIT_LEN, 0, "1 stop bit");

	if (!bt_set_baud(2400)) {
		return false;
	}
	bt_se_wr(SE_UART_MANUAL_RFR, 0, "hardware RFR");
	printf("vayu-bt: step 2: read back 0x048 %#x, 0x07c %#x, 0x25c %#x, 0x260 %#x, 0x294 %#x\n",
	    bt_se_rd(GENI_SER_M_CLK_CFG), bt_se_rd(SE_GENI_CLK_SEL), bt_se_rd(SE_UART_TX_TRANS_CFG),
	    bt_se_rd(SE_UART_TX_PACKING_CFG0), bt_se_rd(SE_UART_RX_STALE_CNT));
	(void)bt_start_rx();
	printf("vayu-bt: step 2 done: GENI UART at 2400 8N1, RX running\n");
	return true;
}

/* ---- step 3: the pins, read-only ---------------------------------------------------------------- */

static bool
bt_step3(void)
{
	printf("vayu-bt: step 3: the four Bluetooth pins (read only)\n");
	if (!bt_pins()) {
		static const char *const names[] = { "CTS", "RTS", "TX", "RX" };

		if (tlmm_va != 0) {
			for (uint32_t i = 0; i < 4; i++) {
				uint32_t cfg = bt_rd(tlmm_va, TLMM_PIN_STRIDE * i);
				uint32_t function = (cfg >> TLMM_CFG_FUNC_SHFT) & TLMM_CFG_FUNC_MASK;

				if (function != TLMM_CFG_FUNC_QUP13) {
					printf("vayu-bt: step 3: gpio%u (%s) is function %u, not 1 (qup13): "
					    "run with the loader's vayu_bt_loader=2\n", 43 + i, names[i],
					    function);
				}
			}
		}
		printf("vayu-bt: step 3: the pins are not right: stopping\n");
		return false;
	}
	printf("vayu-bt: step 3: all four pins are function 1 (qup13): OK\n");
	bt_report_cts("step 3: CTS (gpio43, io bit 0)");
	printf("vayu-bt: step 3 done: the pins are muxed to qup13\n");
	return true;
}

/* ---- step 4: the rails ------------------------------------------------------------------------- */

static bool
bt_step4(void)
{
	uint32_t voted = 0;
	bool readout_ok;

	printf("vayu-bt: step 4: the rails (a PMIC readout, then RPMh votes for the ones that are off "
	    "or unknown)\n");
	readout_ok = bt_pmic_survey();
	if (!readout_ok) {
		printf("vayu-bt: step 4: the PMIC readout did not answer for every rail: the ones it "
		    "did not answer for are unknown\n");
	}
	for (unsigned i = 0; i < BT_RAIL_COUNT; i++) {
		struct bt_rail *r = &bt_rails[i];

		if (!r->known) {
			if (r->id == NULL) {
				printf("vayu-bt: step 4: %s: state unknown (not readable from the apps "
				    "arbiter): not ours to vote, going on\n", r->name);
			} else if (g_rails) {
				printf("vayu-bt: step 4: %s: state unknown (not readable from the apps "
				    "arbiter): voting\n", r->name);
			} else {
				printf("vayu-bt: step 4: %s: state unknown (not readable from the apps "
				    "arbiter) and vayu_bt_rails=0: not voted, going on\n", r->name);
			}
			continue;
		}
		if (r->on) {
			continue;
		}
		if (r->id == NULL) {
			/* S4A: read only, no RPMh name of ours; it never stops the step. */
			printf("vayu-bt: step 4: %s reads off; not ours to vote, going on\n", r->name);
			continue;
		}
		if (!g_rails) {
			printf("vayu-bt: step 4: %s is off and vayu_bt_rails=0: stopping\n", r->name);
			return false;
		}
	}

	for (unsigned i = 0; i < BT_RAIL_COUNT; i++) {
		struct bt_rail *r = &bt_rails[i];
		uint32_t commands[3], values[3], addr;

		if ((r->known && r->on) || r->id == NULL) {
			continue;       /* a rail that is already on is never voted; S4A is only read */
		}
		addr = vayu_rpmh_address(r->id);
		if (addr == 0) {
			printf("vayu-bt: step 4: no cmd-db address for %s: stopping\n", r->id);
			return false;
		}
		r->addr = addr;
		commands[0] = addr;
		commands[1] = addr + 8;
		commands[2] = addr + 4;
		values[0] = r->mv;
		values[1] = 7;          /* PMIC5 LDO high power mode */
		values[2] = 1;          /* enable */
		printf("vayu-bt: step 4: vote %s (%s) on: %u mV, mode 7, enable 1 at %#x\n", r->id,
		    r->name, r->mv, addr);
		if (!vayu_rpmh_send(commands, values, 3, "vayu-bt")) {
			printf("vayu-bt: step 4: the vote for %s did not report done: stopping\n", r->id);
			return false;
		}
		r->voted_on = true;
		voted++;
	}

	if (voted != 0 && readout_ok) {
		bt_sleep_ms(5);
		printf("vayu-bt: step 4: the PMIC readout after the votes\n");
		if (!bt_pmic_survey()) {
			printf("vayu-bt: step 4: the PMIC readout after the votes did not answer\n");
		}
		for (unsigned i = 0; i < BT_RAIL_COUNT; i++) {
			if (bt_rails[i].voted_on && bt_rails[i].known && !bt_rails[i].on) {
				printf("vayu-bt: step 4: %s still reads off after the vote "
				    "(status1 %#x, en_ctl %#x)\n", bt_rails[i].name,
				    (unsigned)bt_rails[i].status1, (unsigned)bt_rails[i].en_ctl);
			}
		}
	} else if (voted != 0) {
		printf("vayu-bt: step 4: the readout after the votes is skipped: not readable from "
		    "the apps arbiter\n");
	}
	bt_sleep_ms(20);
	printf("vayu-bt: step 4 done: %u rail(s) turned on by us\n", voted);
	return true;
}

/* ---- step 5: the QCA power pulses --------------------------------------------------------------- */

static bool
bt_step5(void)
{
	static const uint8_t first = 0xc0, second = 0xfc;
	uint8_t rx[256];
	uint32_t got;
	bool sleep_byte = false;

	printf("vayu-bt: step 5: the power pulses (0xc0 at 2400 baud, then 0xfc at 115200)\n");
	bt_report_cts("step 5: CTS before the pulses");
	if (!bt_tx(&first, 1)) {
		printf("vayu-bt: step 5: the 0xc0 pulse was not sent: stopping\n");
		return false;
	}
	bt_sleep_ms(10);
	if (!bt_set_baud(115200)) {
		return false;
	}
	if (!bt_tx(&second, 1)) {
		printf("vayu-bt: step 5: the 0xfc pulse was not sent: stopping\n");
		return false;
	}
	bt_sleep_ms(100);
	got = bt_rx(rx, sizeof(rx), 50000);
	bt_dump_counted("rx after the pulses", rx, got);
	for (uint32_t i = 0; i < got; i++) {
		if (rx[i] == 0xfd || rx[i] == 0xfc || rx[i] == 0xfe) {
			sleep_byte = true;
		}
	}
	if (sleep_byte) {
		printf("vayu-bt: rx after the pulses: in-band sleep byte(s) seen (0xfd/0xfc/0xfe)\n");
	}
	bt_report_cts("step 5: CTS after the pulses");
	printf("vayu-bt: step 5 done: the pulses are out\n");
	return true;
}

/* ---- step 6: the SoC version ------------------------------------------------------------------- */

static bool
bt_step6(void)
{
	static const uint8_t command[5] = { 0x01, 0x00, 0xfc, 0x01, 0x19 };
	struct bt_h4 h4;
	const uint8_t *event, *payload;
	uint8_t code, len;

	printf("vayu-bt: step 6: the SoC version request\n");
	if (!bt_h4_xfer(command, sizeof(command), 0, 500, &h4, true)) {
		printf("vayu-bt: step 6: the request was not sent: stopping\n");
		return false;
	}
	bt_dump_counted("step 6: rx", h4.data, h4.got);
	bt_h4_skipped("step 6: skipped before the event", &h4);
	if (!h4.found) {
		printf("vayu-bt: step 6: no answer to the version request\n");
		return false;
	}
	event = h4.data + h4.off;
	code = event[1];
	len = event[2];
	payload = event + 3;

	if (code == 0xff && len >= 14 && payload[0] == 0x00 && payload[1] == 0x02) {
		uint32_t product_id = bt_le32(payload + 2);
		uint16_t patch_ver = bt_le16(payload + 6);
		uint16_t rom_ver = bt_le16(payload + 8);
		uint32_t soc_id = bt_le32(payload + 10);
		uint32_t soc_ver = (soc_id << 16) | rom_ver;
		uint32_t fw_rom;

		/*
		 * The file names follow the soc id, not upstream btqca's per-compatible rom formula: run
		 * 044646 answered soc id 0x40010224, rom 0x1001, for which the WCN3990 formula gives 0x01
		 * (no such file anywhere) and the WCN3998 one 0x21. INFERENCE (vendor libbt-vendor,
		 * Cherokee): 0x40010224 = 2.1 -> crbtfw21/crnv21, 0x40010214 = 2.0 -> crbtfw20/crnv20;
		 * both files sets are on the phone's bluetooth partition. Anything else: the WCN3990
		 * formula, printed as a guess.
		 */
		if (soc_id == 0x40010224u) {
			fw_rom = 0x21;
		} else if (soc_id == 0x40010214u) {
			fw_rom = 0x20;
		} else {
			fw_rom = ((soc_ver & 0xf00u) >> 4) | (soc_ver & 0xfu);
			printf("vayu-bt: step 6: soc id %#x is not in the table: fw_rom %#x is a guess\n", soc_id, fw_rom);
		}
		g_fw_rom = fw_rom;
		printf("vayu-bt: step 6: product id %#x, patch version %#x, rom version %#x, soc id %#x\n",
		    product_id, (unsigned)patch_ver, (unsigned)rom_ver, soc_id);
		printf("vayu-bt: step 6: soc version %#x, fw_rom %#x\n", soc_ver, fw_rom);
		printf("vayu-bt: step 6: firmware names crbtfw%02x.tlv / crnv%02x.bin\n",
		    fw_rom, fw_rom);
	} else if (code == 0x0e && len >= 4) {
		printf("vayu-bt: step 6: Command Complete opcode %#06x, status %#x\n",
		    (unsigned)bt_le16(payload + 1), (unsigned)payload[3]);
		if (len > 4) {
			bt_dump_counted("step 6: rest of the answer", payload + 4, len - 4);
		}
	} else {
		printf("vayu-bt: step 6: event %#x with %u payload bytes is not a version answer; raw above\n",
		    (unsigned)code, (unsigned)len);
	}
	printf("vayu-bt: step 6 done: the version request was answered\n");
	return true;
}

/* ---- step 7: HCI ------------------------------------------------------------------------------- */

static bool
bt_step7(void)
{
	static const uint8_t reset[4] = { 0x01, 0x03, 0x0c, 0x00 };   /* HCI_Reset */
	static const uint8_t version[4] = { 0x01, 0x01, 0x10, 0x00 }; /* Read_Local_Version */
	static const uint8_t bdaddr[4] = { 0x01, 0x09, 0x10, 0x00 };  /* Read_BD_ADDR */
	struct bt_h4 h4;
	const uint8_t *payload;
	uint32_t plen;
	uint8_t status;

	printf("vayu-bt: step 7: HCI\n");

	if (!bt_h4_xfer(reset, sizeof(reset), 0x0c03, 500, &h4, true)) {
		printf("vayu-bt: step 7: HCI_Reset was not sent: stopping\n");
		return false;
	}
	bt_h4_skipped("step 7: skipped before HCI_Reset", &h4);
	if (!bt_cmd_complete(&h4, 0x0c03, &payload, &plen)) {
		bt_dump_counted("step 7: the answer to HCI_Reset", h4.data, h4.got);
		printf("vayu-bt: step 7: no Command Complete for HCI_Reset: stopping\n");
		return false;
	}
	status = payload[3];
	printf("vayu-bt: HCI_Reset: Command Complete, status %#x\n", (unsigned)status);
	if (status != 0) {
		printf("vayu-bt: step 7: HCI_Reset was refused: stopping\n");
		return false;
	}

	if (!bt_h4_xfer(version, sizeof(version), 0x1001, 500, &h4, true)) {
		printf("vayu-bt: step 7: Read_Local_Version was not sent: stopping\n");
		return false;
	}
	bt_h4_skipped("step 7: skipped before Read_Local_Version", &h4);
	if (!bt_cmd_complete(&h4, 0x1001, &payload, &plen)) {
		bt_dump_counted("step 7: the answer to Read_Local_Version", h4.data, h4.got);
		printf("vayu-bt: step 7: no Command Complete for Read_Local_Version: stopping\n");
		return false;
	}
	if (plen < 12) {
		bt_dump_counted("step 7: the short answer to Read_Local_Version", h4.data, h4.got);
		printf("vayu-bt: step 7: Read_Local_Version answered only %u payload bytes: stopping\n",
		    plen);
		return false;
	}
	{
		uint16_t manufacturer = bt_le16(payload + 8);

		printf("vayu-bt: Read_Local_Version: status %#x, hci_ver %#x, hci_rev %#x, lmp_ver %#x, "
		    "manufacturer %u%s, lmp_subver %#x\n", (unsigned)payload[3], (unsigned)payload[4],
		    (unsigned)bt_le16(payload + 5), (unsigned)payload[7], (unsigned)manufacturer,
		    manufacturer == 29 ? " (Qualcomm)" : "", (unsigned)bt_le16(payload + 10));
	}

	if (!bt_h4_xfer(bdaddr, sizeof(bdaddr), 0x1009, 500, &h4, true)) {
		printf("vayu-bt: step 7: Read_BD_ADDR was not sent: stopping\n");
		return false;
	}
	bt_h4_skipped("step 7: skipped before Read_BD_ADDR", &h4);
	if (!bt_cmd_complete(&h4, 0x1009, &payload, &plen)) {
		bt_dump_counted("step 7: the answer to Read_BD_ADDR", h4.data, h4.got);
		printf("vayu-bt: step 7: no Command Complete for Read_BD_ADDR: stopping\n");
		return false;
	}
	if (plen < 10) {
		bt_dump_counted("step 7: the short answer to Read_BD_ADDR", h4.data, h4.got);
		printf("vayu-bt: step 7: Read_BD_ADDR answered only %u payload bytes: stopping\n", plen);
		return false;
	}
	if (payload[3] != 0) {
		printf("vayu-bt: Read_BD_ADDR: status %#x: stopping\n", (unsigned)payload[3]);
		return false;
	}
	bt_addr_say("Read_BD_ADDR", payload + 4);

	printf("vayu-bt: step 7 done: the controller answers HCI\n");
	return true;
}

/*
 * The controller's simple pairing mode, which the host's half of an SSP pairing depends on: 0x0c55
 * Read_Simple_Pairing_Mode answers it and 0x0c56 Write_Simple_Pairing_Mode sets it (OGF 0x03 Host Control, OCF
 * 0x0055 and 0x0056; HCI 4.1, Vol 4, Part E, 7.3.58 and 7.3.59). The pair is often quoted the other way round,
 * and a pairing that ends with "Simple Pairing not supported by Host" cannot be told from a missing 0x042c
 * without it.
 *
 * bluetoothd's own HCI initialisation turns the mode on, so a run with it alive has it on and only the line is
 * new. A run without bluetoothd needs the write: the two programs that speak HCI by themselves
 * (userland/src/vayu_bt_probe.c, userland/src/bt_tester.c) do not set the host's mode, and a controller left in
 * the other one answers their IO Capability Request with a failure. vayu_bt_ssp_mode=0 sends nothing at all.
 */
static void
bt_ssp_mode_report(void)
{
	static const uint8_t read_mode[4] = { 0x01, 0x55, 0x0c, 0x00 };
	static const uint8_t write_on[5] = { 0x01, 0x56, 0x0c, 0x01, 0x01 };
	struct bt_h4 h4;
	const uint8_t *payload = NULL;
	uint32_t plen = 0;

	if (!bt_h4_xfer(read_mode, sizeof(read_mode), 0x0c55, 500, &h4, true) ||
	    !bt_cmd_complete(&h4, 0x0c55, &payload, &plen)) {
		printf("vayu-bt: ssp mode: no answer to Read_Simple_Pairing_Mode (0x0c55)\n");
		return;
	}
	if (plen < 5 || payload[3] != 0) {
		printf("vayu-bt: ssp mode: Read_Simple_Pairing_Mode: status %#x, %u byte(s) of answer\n",
		    plen >= 4 ? (unsigned)payload[3] : 0, (unsigned)plen);
		return;
	}
	printf("vayu-bt: ssp mode: simple pairing is %s\n", payload[4] != 0 ? "on" :
	    "OFF (only bluetoothd's own HCI initialisation turns it on; vayu_bt_ssp_mode=1 writes it)");
	if (payload[4] != 0) {
		return;
	}
	if (!bt_h4_xfer(write_on, sizeof(write_on), 0x0c56, 500, &h4, true) ||
	    !bt_cmd_complete(&h4, 0x0c56, &payload, &plen)) {
		printf("vayu-bt: ssp mode: no answer to Write_Simple_Pairing_Mode (0x0c56)\n");
		return;
	}
	printf("vayu-bt: ssp mode: Write_Simple_Pairing_Mode 1: status %#x%s\n", plen >= 4 ? (unsigned)payload[3] : 0,
	    plen >= 4 && payload[3] == 0 ? "" : " (refused)");
}

/* ---- step 8: the QCA firmware download (upstream btqca.c) --------------------------------------- */
#define QCA_HCI_CC_OPCODE       0xfc00          /* QCA_HCI_CC_OPCODE */
#define QCA_TLV_PATCH_TYPE      0x1eu           /* QCA_TLV_PATCH_TYPE, the byte after the length */
#define QCA_SEGMENT_MAX         243             /* qca_tlv_send_segment's payload */
#define QCA_ACK_TIMEOUT_MS      1000u
#define QCA_TLV_TYPE_PATCH      1
#define QCA_TLV_TYPE_SINGLE     2
#define QCA_TLV_TYPE_MULTI      4
#define QCA_DNLD_MODE_NONE      0               /* qca_tlv_dnld_mode */
#define QCA_DNLD_MODE_VSE       1
#define QCA_DNLD_MODE_CC        2
#define QCA_DNLD_MODE_VSE_CC    3
#define QCA_TAG_ID_BD_ADDR      2
#define QCA_TAG_ID_HCI          17
#define QCA_TAG_ID_DEEP_SLEEP   27
#define QCA_TAG_HEADER          12              /* id le16, len le16, 8 reserved bytes */
#define QCA_BAUDRATE_115200     0x00
#define QCA_TAG_HCI_IBS         0x80            /* tag 17 data[0] bit 7: in-band sleep on */
#define QCA_TAG_DEEP_SLEEP_ON   0x01            /* tag 27 data[0] bit 0: deep sleep on */

/* The one extra line a TX timeout needs when CTS was honoured for the download. */
static void
bt_step8_tx_hint(void)
{
	if (g_fw_cts) {
		printf("vayu-bt: step 8: CTS honoured: retry with vayu_bt_fw_cts=0\n");
	}
}

/*
 * Wait for the answer to one firmware segment: one complete vendor event, 04 ff 03 00 04 00.
 * Events of another code are stepped over (and printed by the collector). False when no 0xff
 * event came or when cresp is not 0 or rtype is not 4 (the event is printed first); result != 0
 * is printed and the download goes on.
 */
static bool
bt_qca_ack(const char *what)
{
	struct bt_h4 h4;
	const uint8_t *event;

	bt_h4_collect(0xff, 0, QCA_ACK_TIMEOUT_MS, &h4);
	if (!h4.found) {
		printf("vayu-bt: step 8: %s: no vendor event 0xff in %u ms\n", what, QCA_ACK_TIMEOUT_MS);
		return false;
	}
	event = h4.data + h4.off;
	if (event[2] < 3) {
		bt_dump_counted("step 8: the short vendor event", event, h4.len);
		printf("vayu-bt: step 8: %s: the vendor event carries %u payload bytes, not 3: "
		    "stopping\n", what, (unsigned)event[2]);
		return false;
	}
	if (event[3] != 0x00 || event[4] != 0x04) {
		bt_dump_counted("step 8: the refused download ack", event, h4.len);
		printf("vayu-bt: step 8: %s: cresp %#x rtype %#x is not 00 04: stopping\n", what,
		    (unsigned)event[3], (unsigned)event[4]);
		return false;
	}
	if (event[5] != 0x00) {
		printf("vayu-bt: step 8: %s: the controller answered result %#x, going on\n", what,
		    (unsigned)event[5]);
	}
	return true;
}

/*
 * Whatever the controller said between two segments that need no ack. A complete event is
 * printed, so an error does not go unnoticed; a vendor event whose cresp is not 0 stops the
 * download. The RX FIFO is not drained-and-dropped before a segment: no ack may be lost.
 */
static bool
bt_qca_rx_between(void)
{
	uint8_t rx[256];
	uint32_t got, at = 0;

	got = bt_rx(rx, sizeof(rx), 0);
	while (at < got) {
		uint32_t off, len;
		const uint8_t *event;

		if (!bt_h4_find(rx + at, got - at, &off, &len)) {
			break;
		}
		event = rx + at + off;
		if (off != 0) {
			bt_dump_counted("rx between segments, before the event", rx + at, off);
		}
		bt_dump_counted("rx between segments", event, len);
		if (event[1] == 0xff && event[2] >= 3 && event[3] != 0x00) {
			printf("vayu-bt: step 8: between segments the controller answered cresp %#x: "
			    "stopping\n", (unsigned)event[3]);
			return false;
		}
		at += off + len;
	}
	if (at < got) {
		bt_dump_counted("rx between segments, no complete event", rx + at, got - at);
	}
	return true;
}

/*
 * One file in H4 segments of at most 243 bytes: 01 00 fc (seg + 2) 1e seg, then the bytes.
 * ack_each: wait for the ack after every segment (NONE, CC); ack_last: only after the last
 * (VSE, VSE_CC). progress: one line every that many segments (0: none).
 */
static bool
bt_qca_send(const char *what, const uint8_t *data, uint64_t size, bool ack_each, bool ack_last,
    uint32_t progress)
{
	uint8_t command[6 + QCA_SEGMENT_MAX];
	uint64_t off = 0, start = bt_now_us();
	uint32_t total = (uint32_t)((size + QCA_SEGMENT_MAX - 1) / QCA_SEGMENT_MAX);
	uint32_t sent = 0;

	while (off < size) {
		uint32_t seg = size - off > QCA_SEGMENT_MAX ? QCA_SEGMENT_MAX : (uint32_t)(size - off);
		bool last;

		command[0] = 0x01;
		command[1] = (uint8_t)(QCA_HCI_CC_OPCODE & 0xff);
		command[2] = (uint8_t)(QCA_HCI_CC_OPCODE >> 8);
		command[3] = (uint8_t)(seg + 2);
		command[4] = (uint8_t)QCA_TLV_PATCH_TYPE;
		command[5] = (uint8_t)seg;
		memcpy(command + 6, data + off, seg);
		if (!bt_tx_quiet(command, 6 + seg)) {
			printf("vayu-bt: step 8: %s segment %u/%u was not sent\n", what, sent + 1, total);
			bt_step8_tx_hint();
			return false;
		}
		off += seg;
		sent++;
		last = off >= size;
		if (ack_each || (ack_last && last)) {
			if (!bt_qca_ack(what)) {
				return false;
			}
		} else if (!bt_qca_rx_between()) {
			return false;
		}
		if (progress != 0 && sent % progress == 0) {
			printf("vayu-bt: %s %u/%u segments, %llu bytes, %llu ms\n", what, sent, total,
			    (unsigned long long)off, (unsigned long long)((bt_now_us() - start) / 1000));
		}
	}
	printf("vayu-bt: step 8: %s sent %u segments, %llu bytes in %llu ms\n", what, sent,
	    (unsigned long long)size, (unsigned long long)((bt_now_us() - start) / 1000));
	return true;
}

/*
 * vayu_bt_nv_mac=1: fw/bt_mac, text, the first 12 hex digits in the order people write an address (the most
 * significant octet first); ':' '-' '.' and white space between them are skipped, and an optional "name=" before
 * them (a line like Android's "Intf0MacAddress=..."). Kept in HCI order, as tag 2 and Read_BD_ADDR carry it.
 */
static void
bt_nv_mac_load(void)
{
	uint64_t size = 0;
	const uint8_t *text = hakios_image_file("fw", "bt_mac", &size, NULL);
	uint64_t start = 0, end = size < 256 ? size : 256;
	uint8_t addr[6] = { 0 };
	unsigned digits = 0;
	bool zero = true, ones = true;

	if (text == NULL || size == 0) {
		printf("vayu-bt: nv_mac: no fw/bt_mac: the NVM's tag 2 is sent as it is\n");
		return;
	}
	for (uint64_t i = 0; i < end && text[i] != '\n'; i++) {
		if (text[i] == '=') {
			start = i + 1;          /* (what came before it was a name) */
			break;
		}
	}
	for (uint64_t i = start; i < end && digits < 12; i++) {
		uint8_t c = text[i], v;

		if (c >= '0' && c <= '9') {
			v = c - '0';
		} else if (c >= 'a' && c <= 'f') {
			v = c - 'a' + 10;
		} else if (c >= 'A' && c <= 'F') {
			v = c - 'A' + 10;
		} else if (c == ':' || c == '-' || c == '.' || c == ' ' || c == '\t') {
			continue;
		} else {
			break;
		}
		addr[5 - digits / 2] |= (uint8_t)(v << ((digits & 1) ? 0 : 4));
		digits++;
	}
	for (unsigned i = 0; i < 6; i++) {
		zero = zero && addr[i] == 0;
		ones = ones && addr[i] == 0xff;
	}
	if (digits != 12 || zero || ones || (addr[5] & 0x01) != 0) {
		printf("vayu-bt: nv_mac: fw/bt_mac (%llu bytes) has no usable address (%u hex digits%s): the NVM's tag 2 "
		    "is sent as it is\n", (unsigned long long)size, digits, digits != 12 ? "" : zero || ones ?
		    ", all zeros or all ones" : ", a group address");
		return;
	}
	memcpy(g_nv_mac_addr, addr, 6);
	g_nv_mac_valid = true;
	printf("vayu-bt: nv_mac: fw/bt_mac: %02x:%02x:%02x:**:**:** (the phone's own, into the NVM's tag 2)\n",
	    (unsigned)addr[5], (unsigned)addr[4], (unsigned)addr[3]);
}

/* A BD address (HCI order) for the log: whole as before, or with vayu_bt_nv_mac=1 its maker's part only. */
static void
bt_addr_say(const char *what, const uint8_t a[6])
{
	if (g_nv_mac) {
		printf("vayu-bt: %s: %02x:%02x:%02x:**:**:**%s\n", what, (unsigned)a[5], (unsigned)a[4], (unsigned)a[3],
		    !g_nv_mac_valid ? "" : memcmp(a, g_nv_mac_addr, 6) == 0 ? " (the phone's own, from fw/bt_mac)" :
		    " (NOT the one of fw/bt_mac)");
		return;
	}
	printf("vayu-bt: %s: %02x:%02x:%02x:%02x:%02x:%02x\n", what, (unsigned)a[5], (unsigned)a[4], (unsigned)a[3],
	    (unsigned)a[2], (unsigned)a[1], (unsigned)a[0]);
}

/*
 * The NVM's tags (btqca.c qca_tlv_check_data): a multi TLV (type 4) around a type 2 set, or a
 * type 2 file itself. Each tag is id le16, len le16, 8 reserved bytes and len data bytes; the
 * walk stops at the inner set's end. Patch tag 17 (HCI: stay at 115200) and tag 27 (deep
 * sleep): with vayu_bt_ibs=1 both bits are set as upstream does, with 0 (the default) both are
 * cleared, so the controller keeps in-band sleep and deep sleep off; print tag 2 (the BD
 * address) as it is.
 */
static bool
bt_nvm_patch(uint8_t *data, uint64_t size)
{
	uint32_t at, end, tags = 0;
	bool hci = false, deep = false, nv_mac_put = false;

	if (size < 8) {
		printf("vayu-bt: step 8: the NVM is only %llu bytes: stopping\n",
		    (unsigned long long)size);
		return false;
	}
	switch (data[0]) {
	case QCA_TLV_TYPE_MULTI:
		if (data[4] != QCA_TLV_TYPE_SINGLE) {
			printf("vayu-bt: step 8: the NVM's inner TLV is type %u, not 2: stopping\n",
			    (unsigned)data[4]);
			return false;
		}
		at = 8;
		end = at + bt_le24(data + 5);
		break;
	case QCA_TLV_TYPE_SINGLE:
		at = 4;
		end = at + bt_le24(data + 1);
		break;
	default:
		printf("vayu-bt: step 8: the NVM's outer TLV is type %u, not 4 or 2: stopping\n",
		    (unsigned)data[0]);
		return false;
	}
	if (end > size) {
		printf("vayu-bt: step 8: the NVM's tag set ends at %u, past the file's %llu bytes: "
		    "stopping\n", end, (unsigned long long)size);
		return false;
	}
	while (at + QCA_TAG_HEADER <= end) {
		uint16_t id = bt_le16(data + at);
		uint16_t len = bt_le16(data + at + 2);
		uint8_t *tag = data + at + QCA_TAG_HEADER;

		if (at + QCA_TAG_HEADER + len > end) {
			printf("vayu-bt: step 8: nvm tag %u (%u bytes) runs past the tag set at %u: "
			    "stopping\n", (unsigned)id, (unsigned)len, end);
			return false;
		}
		tags++;
		switch (id) {
		case QCA_TAG_ID_BD_ADDR:
			if (len >= 6 && g_nv_mac_valid) {
				memcpy(tag, g_nv_mac_addr, 6);
				nv_mac_put = true;
				bt_addr_say("step 8: nvm tag 2 (BD address) <- fw/bt_mac", tag);
				g_leinit_addr_valid = vayu_bt_leinit_random_address(tag, g_leinit_random_addr);
			} else if (len >= 6 && g_nv_mac) {
				g_leinit_addr_valid = vayu_bt_leinit_random_address(tag, g_leinit_random_addr);
				printf("vayu-bt: nvm tag 2 (BD address): %02x:%02x:%02x:**:**:** (as it is)\n",
				    (unsigned)tag[0], (unsigned)tag[1], (unsigned)tag[2]);
			} else if (len >= 6) {
				g_leinit_addr_valid = vayu_bt_leinit_random_address(tag, g_leinit_random_addr);
				printf("vayu-bt: nvm tag 2 (BD address): %02x:%02x:%02x:%02x:%02x:%02x\n",
				    (unsigned)tag[0], (unsigned)tag[1], (unsigned)tag[2],
				    (unsigned)tag[3], (unsigned)tag[4], (unsigned)tag[5]);
			} else {
				bt_dump_counted("nvm tag 2 (BD address, short)", tag, len);
			}
			break;
		case QCA_TAG_ID_HCI:
			bt_dump_counted("nvm tag 17 (HCI) before", tag, len);
			if (len < 3) {
				printf("vayu-bt: step 8: nvm tag 17 is only %u bytes: not patched\n",
				    (unsigned)len);
				break;
			}
			tag[0] = g_ibs ? (tag[0] | QCA_TAG_HCI_IBS) : (tag[0] & (uint8_t)~QCA_TAG_HCI_IBS);
			/* the rate the wire is at now (vayu_bt_baud): the patched firmware stays there */
			tag[2] = g_baud == 3000000 ? VAYU_BT_QCA_BAUD_3000000 : QCA_BAUDRATE_115200;
			bt_dump_counted("nvm tag 17 (HCI) after", tag, len);
			hci = true;
			break;
		case QCA_TAG_ID_DEEP_SLEEP:
			bt_dump_counted("nvm tag 27 (deep sleep) before", tag, len);
			if (len < 1) {
				printf("vayu-bt: step 8: nvm tag 27 is empty: not patched\n");
				break;
			}
			tag[0] = g_ibs ? (tag[0] | QCA_TAG_DEEP_SLEEP_ON) :
			    (tag[0] & (uint8_t)~QCA_TAG_DEEP_SLEEP_ON);
			bt_dump_counted("nvm tag 27 (deep sleep) after", tag, len);
			deep = true;
			break;
		default:
			break;
		}
		at += QCA_TAG_HEADER + len;
	}
	printf("vayu-bt: step 8: nvm: %u tags; tag 17 %s, tag 27 %s; in-band sleep %s, deep sleep %s "
	    "(vayu_bt_ibs=%u)\n", tags, hci ? "patched" : "not found", deep ? "patched" : "not found",
	    g_ibs ? "on" : "off", g_ibs ? "on" : "off", g_ibs ? 1 : 0);
	if (g_nv_mac_valid && !nv_mac_put) {
		printf("vayu-bt: nv_mac: the NVM has no 6-byte tag 2: the phone's own address is NOT put\n");
	}
	return true;
}

/*
 * vayu_bt_baud: SE3's RCG to rate_hz (96 MHz or the loader's 7 372 800 Hz, sys/vayu_bt_baud.h), only
 * while DFS is off, as the loader writes it; then read back. True when the RCG runs at exactly that.
 */
static bool
bt_rcg_set(uint64_t rate_hz)
{
	uint32_t m, n, mreg, nreg, dreg, cfg, cmd = 0;
	uint64_t got;
	bool valid;

	if (gcc_va == 0 || (bt_rd(gcc_va, GCC_WRAP2_S3_DFS) & GCC_DFSR_DFS_EN) != 0) {
		printf("vayu-bt: baud: the SE3 RCG is %s: not written\n", gcc_va == 0 ? "not mapped" : "in DFS");
		return false;
	}
	if (!vayu_bt_rcg_mn(rate_hz, &m, &n) ||
	    !vayu_bt_rcg_words(m, n, bt_rd(gcc_va, GCC_WRAP2_S3_CFG), &mreg, &nreg, &dreg, &cfg)) {
		printf("vayu-bt: baud: no M/N for %llu Hz\n", (unsigned long long)rate_hz);
		return false;
	}
	bt_wr(gcc_va, GCC_WRAP2_S3_RCG_M, mreg);
	bt_wr(gcc_va, GCC_WRAP2_S3_RCG_N, nreg);
	bt_wr(gcc_va, GCC_WRAP2_S3_RCG_D, dreg);
	bt_wr(gcc_va, GCC_WRAP2_S3_CFG, cfg);
	bt_wr(gcc_va, GCC_WRAP2_S3_CMD, bt_rd(gcc_va, GCC_WRAP2_S3_CMD) | GCC_CMD_UPDATE);
	for (uint32_t i = 0; i < 100; i++) {
		cmd = bt_rd(gcc_va, GCC_WRAP2_S3_CMD);
		if ((cmd & GCC_CMD_UPDATE) == 0) {
			break;
		}
		delay(10);
	}
	got = bt_dfs_rate(bt_rd(gcc_va, GCC_WRAP2_S3_CFG), bt_rd(gcc_va, GCC_WRAP2_S3_RCG_M),
	    bt_rd(gcc_va, GCC_WRAP2_S3_RCG_N), &valid);
	printf("vayu-bt: baud: se3 rcg cmd %#x cfg %#x m %#x n %#x d %#x: %llu Hz%s\n", cmd,
	    bt_rd(gcc_va, GCC_WRAP2_S3_CFG), bt_rd(gcc_va, GCC_WRAP2_S3_RCG_M), bt_rd(gcc_va, GCC_WRAP2_S3_RCG_N),
	    bt_rd(gcc_va, GCC_WRAP2_S3_RCG_D), (unsigned long long)got,
	    (cmd & (GCC_CMD_UPDATE | GCC_CMD_ROOT_OFF)) != 0 ? ": UPDATE NOT TAKEN or root off" :
	    !valid || got != rate_hz ? ": NOT the rate asked for" : "");
	if ((cmd & (GCC_CMD_UPDATE | GCC_CMD_ROOT_OFF)) != 0 || !valid || got != rate_hz) {
		return false;
	}
	g_dfs_rate[0] = got;
	g_dfs_valid[0] = true;
	return true;
}

/* Read_Local_Version at the rate the wire is at now: does the controller answer there? */
static bool
bt_baud_check(const char *when)
{
	static const uint8_t version[4] = { 0x01, 0x01, 0x10, 0x00 };
	struct bt_h4 h4;
	const uint8_t *payload;
	uint32_t plen;

	if (!bt_h4_xfer(version, sizeof(version), 0x1001, 500, &h4, true)) {
		printf("vayu-bt: baud: %s: Read_Local_Version was not sent\n", when);
		return false;
	}
	if (!bt_cmd_complete(&h4, 0x1001, &payload, &plen) || plen < 4 || payload[3] != 0) {
		bt_dump_counted("baud: what came instead of Read_Local_Version's answer", h4.data, h4.got);
		printf("vayu-bt: baud: %s at %u baud: NO ANSWER\n", when, g_baud);
		return false;
	}
	printf("vayu-bt: baud: %s at %u baud: the controller answers (hci_ver %#x)\n", when, g_baud,
	    plen >= 5 ? (unsigned)payload[4] : 0u);
	return true;
}

/* The host side to the rate of clock_hz / divider, RX restarted on it. */
static bool
bt_baud_host(uint64_t clock_hz, uint32_t baud)
{
	if (g_rx_running) {
		if (!bt_cancel_s()) {
			return false;
		}
		g_rx_running = false;
	}
	if (!bt_rcg_set(clock_hz) || !bt_set_baud(baud)) {
		return false;
	}
	return bt_start_rx();
}

/*
 * vayu_bt_baud=3000000, at the start of step 8 (see the top). False only when the controller answers
 * at neither rate: then nothing else can be said to it.
 */
static bool
bt_uart_fast(void)
{
	uint8_t command[5], rx[64];
	uint32_t got;

	if (g_fast_baud == 0) {
		return true;
	}
	printf("vayu-bt: baud: vayu_bt_baud=%u: the wire to %u baud before the firmware (EDL 0xfc48 code %#x, "
	    "SE3 at 96 MHz)\n", g_fast_baud, g_fast_baud, (unsigned)vayu_bt_qca_baud_code(g_fast_baud));
	if (gcc_va == 0 || g_baud != 115200 || !g_dfs_valid[0] || g_dfs_rate[0] != 7372800ull ||
	    (bt_rd(gcc_va, GCC_WRAP2_S3_DFS) & GCC_DFSR_DFS_EN) != 0) {
		printf("vayu-bt: baud: the wire is at %u from %llu Hz (the RCG not the loader's 7372800 Hz, or in DFS): "
		    "it stays there\n", g_baud, (unsigned long long)g_dfs_rate[0]);
		return true;
	}
	/* (the controller holds what it has to say while the rates change: RFR not ready, as hci_qca.c) */
	bt_se_wr(SE_UART_MANUAL_RFR, 0x80000002u, "manual RFR, not ready during the rate change");
	(void)vayu_bt_set_baud_command(vayu_bt_qca_baud_code(g_fast_baud), command);
	if (!bt_tx(command, sizeof(command))) {
		bt_se_wr(SE_UART_MANUAL_RFR, 0, "hardware RFR");
		printf("vayu-bt: baud: 0xfc48 was not sent: the wire stays at 115200\n");
		return bt_baud_check("115200 kept");
	}
	bt_sleep_ms(10);
	if (bt_baud_host(96000000ull, g_fast_baud)) {
		/* B10 Patch 7: drain old-rate FIFO BEFORE releasing RFR so new-rate vendor event cannot race in. */
		got = bt_rx(rx, sizeof(rx), 0);
		if (got != 0) {
			bt_dump_counted("baud: what the old rate left in the RX FIFO", rx, got);
		}
		bt_se_wr(SE_UART_MANUAL_RFR, 0, "hardware RFR");
		/* (the vendor event the WCN3990 sends for the change: Linux's QCA_DROP_VENDOR_EVENT) */
		got = bt_rx(rx, sizeof(rx), 200000);
		bt_dump_counted("baud: rx after the change", rx, got);
		if (bt_baud_check("after 0xfc48")) {
			return true;
		}
	} else {
		bt_se_wr(SE_UART_MANUAL_RFR, 0, "hardware RFR");
	}
	printf("vayu-bt: baud: back to 115200 (the loader's 7372800 Hz, divider 2)\n");
	if (!bt_baud_host(7372800ull, 115200)) {
		printf("vayu-bt: baud: the host side did not go back to 115200: stopping\n");
		return false;
	}
	return bt_baud_check("back");
}

static bool
bt_step8(void)
{
	static const uint8_t reset[4] = { 0x01, 0x03, 0x0c, 0x00 };   /* HCI_Reset */
	static const uint8_t version[4] = { 0x01, 0x01, 0x10, 0x00 }; /* Read_Local_Version */
	static const uint8_t bdaddr[4] = { 0x01, 0x09, 0x10, 0x00 };  /* Read_BD_ADDR */
	char rampatch_name[24], nvm_name[24];
	const uint8_t *rampatch, *nvm;
	uint64_t rampatch_size = 0, nvm_size = 0, start = bt_now_us();
	uint8_t *patched = NULL;
	uint32_t total_size, data_length, entry, value;
	uint16_t product_id, rom_build, patch_version, lmp_subver = 0;
	uint8_t format, signature, download_mode;
	bool ack_each, ack_last, hci_reset_ok = false;
	struct bt_h4 h4;
	const uint8_t *payload;
	uint32_t plen;
	uint8_t status;

	printf("vayu-bt: step 8: the firmware download at %u 8N1 (%s)\n", g_baud,
	    g_fast_baud != 0 ? "vayu_bt_baud requested" : "no baud change");
	value = g_fw_cts ? 0u : TX_TRANS_CTS_MASK;
	bt_se_wr(SE_UART_TX_TRANS_CFG, value,
	    g_fw_cts ? "honour CTS for the download" : "ignore CTS for the download");
	printf("vayu-bt: step 8: TX_TRANS_CFG = %#x: CTS %s (vayu_bt_fw_cts=%u)\n", value,
	    g_fw_cts ? "honoured" : "ignored", g_fw_cts ? 1 : 0);
	if (!bt_uart_fast()) {
		return false;
	}

	snprintf(rampatch_name, sizeof(rampatch_name), "crbtfw%02x.tlv", g_fw_rom);
	snprintf(nvm_name, sizeof(nvm_name), "crnv%02x.bin", g_fw_rom);
	rampatch = hakios_image_file("fw", rampatch_name, &rampatch_size, NULL);
	if (rampatch == NULL) {
		printf("vayu-bt: step 8: no fw/%s in the image: stopping\n", rampatch_name);
		return false;
	}
	nvm = hakios_image_file("fw", nvm_name, &nvm_size, NULL);
	if (nvm == NULL) {
		printf("vayu-bt: step 8: no fw/%s in the image: stopping\n", nvm_name);
		return false;
	}
	printf("vayu-bt: step 8: fw/%s: %llu bytes, fw/%s: %llu bytes\n", rampatch_name,
	    (unsigned long long)rampatch_size, nvm_name, (unsigned long long)nvm_size);

	/* (a) the rampatch header, checked as qca_tlv_check_data() does */
	if (rampatch_size < 28) {
		printf("vayu-bt: step 8: %s is only %llu bytes, too short for a rampatch header: "
		    "stopping\n", rampatch_name, (unsigned long long)rampatch_size);
		return false;
	}
	if (rampatch[0] != QCA_TLV_TYPE_PATCH || bt_le24(rampatch + 1) != rampatch_size - 4) {
		printf("vayu-bt: step 8: %s is not a rampatch (type %u, length %u, %llu bytes): "
		    "stopping\n", rampatch_name, (unsigned)rampatch[0], bt_le24(rampatch + 1),
		    (unsigned long long)rampatch_size);
		return false;
	}
	total_size = bt_le32(rampatch + 4);
	data_length = bt_le32(rampatch + 8);
	format = rampatch[12];
	signature = rampatch[13];
	download_mode = rampatch[14];
	product_id = bt_le16(rampatch + 16);
	rom_build = bt_le16(rampatch + 18);
	patch_version = bt_le16(rampatch + 20);
	entry = bt_le32(rampatch + 24);
	printf("vayu-bt: step 8: rampatch header: total_size %u, data_length %u, format %#x, "
	    "signature %#x, download_mode %u, product_id %#x, rom_build %#x, patch_version %#x, "
	    "entry %#x\n", total_size, data_length, (unsigned)format, (unsigned)signature,
	    (unsigned)download_mode, (unsigned)product_id, (unsigned)rom_build,
	    (unsigned)patch_version, entry);
	if (download_mode > QCA_DNLD_MODE_VSE_CC) {
		printf("vayu-bt: step 8: download_mode %u is not 0..3: stopping\n",
		    (unsigned)download_mode);
		return false;
	}
	ack_each = download_mode == QCA_DNLD_MODE_NONE || download_mode == QCA_DNLD_MODE_CC;
	ack_last = download_mode == QCA_DNLD_MODE_VSE || download_mode == QCA_DNLD_MODE_VSE_CC;
	printf("vayu-bt: step 8: rampatch download mode %u: an ack %s\n",
	    (unsigned)download_mode, ack_each ? "after every segment" : "only after the last segment");
	if (!bt_qca_send("rampatch", rampatch, rampatch_size, ack_each, ack_last, 100)) {
		return false;
	}
	bt_sleep_ms(10);

	/* (d, e) the NVM, copied so that its tags can be patched, then sent */
	if (nvm_size == 0) {
		printf("vayu-bt: step 8: fw/%s is empty: stopping\n", nvm_name);
		return false;
	}
	patched = kalloc_data((vm_size_t)nvm_size, Z_WAITOK);
	if (patched == NULL) {
		printf("vayu-bt: step 8: no memory for the %llu-byte NVM: stopping\n",
		    (unsigned long long)nvm_size);
		return false;
	}
	memcpy(patched, nvm, (size_t)nvm_size);
	if (!bt_nvm_patch(patched, nvm_size)) {
		kfree_data(patched, (vm_size_t)nvm_size);
		return false;
	}
	printf("vayu-bt: step 8: nvm download mode NONE: an ack after every segment\n");
	if (!bt_qca_send("nvm", patched, nvm_size, true, false, 5)) {
		kfree_data(patched, (vm_size_t)nvm_size);
		return false;
	}
	kfree_data(patched, (vm_size_t)nvm_size);

	/* (f) HCI again */
	printf("vayu-bt: step 8: HCI again\n");
	if (!bt_h4_xfer(reset, sizeof(reset), 0x0c03, 500, &h4, true)) {
		printf("vayu-bt: step 8: HCI_Reset was not sent\n");
		bt_step8_tx_hint();
		return false;
	}
	bt_h4_skipped("step 8: skipped before HCI_Reset", &h4);
	if (!bt_cmd_complete(&h4, 0x0c03, &payload, &plen)) {
		bt_dump_counted("step 8: the answer to HCI_Reset", h4.data, h4.got);
		printf("vayu-bt: step 8: no Command Complete for HCI_Reset\n");
		return false;
	}
	status = payload[3];
	printf("vayu-bt: HCI_Reset: Command Complete, status %#x\n", (unsigned)status);
	if (status != 0) {
		printf("vayu-bt: step 8: HCI_Reset was refused: stopping\n");
		return false;
	}
	hci_reset_ok = true;

	if (!bt_h4_xfer(version, sizeof(version), 0x1001, 500, &h4, true)) {
		printf("vayu-bt: step 8: Read_Local_Version was not sent\n");
		bt_step8_tx_hint();
		return false;
	}
	bt_h4_skipped("step 8: skipped before Read_Local_Version", &h4);
	if (!bt_cmd_complete(&h4, 0x1001, &payload, &plen)) {
		bt_dump_counted("step 8: the answer to Read_Local_Version", h4.data, h4.got);
		printf("vayu-bt: step 8: no Command Complete for Read_Local_Version\n");
		return false;
	}
	if (plen < 12) {
		bt_dump_counted("step 8: the short answer to Read_Local_Version", h4.data, h4.got);
		printf("vayu-bt: step 8: Read_Local_Version answered only %u payload bytes: stopping\n",
		    plen);
		return false;
	}
	{
		uint16_t manufacturer = bt_le16(payload + 8);

		lmp_subver = bt_le16(payload + 10);
		printf("vayu-bt: Read_Local_Version: status %#x, hci_ver %#x, hci_rev %#x, lmp_ver %#x, "
		    "manufacturer %u%s, lmp_subver %#x\n", (unsigned)payload[3], (unsigned)payload[4],
		    (unsigned)bt_le16(payload + 5), (unsigned)payload[7], (unsigned)manufacturer,
		    manufacturer == 29 ? " (Qualcomm)" : "", (unsigned)lmp_subver);
	}
	printf("vayu-bt: lmp_subver %#x (rampatch patch_version %#x)\n", (unsigned)lmp_subver,
	    (unsigned)patch_version);

	if (!bt_h4_xfer(bdaddr, sizeof(bdaddr), 0x1009, 500, &h4, true)) {
		printf("vayu-bt: step 8: Read_BD_ADDR was not sent\n");
		bt_step8_tx_hint();
		return false;
	}
	bt_h4_skipped("step 8: skipped before Read_BD_ADDR", &h4);
	if (!bt_cmd_complete(&h4, 0x1009, &payload, &plen)) {
		bt_dump_counted("step 8: the answer to Read_BD_ADDR", h4.data, h4.got);
		printf("vayu-bt: step 8: no Command Complete for Read_BD_ADDR\n");
		return false;
	}
	if (plen < 10) {
		bt_dump_counted("step 8: the short answer to Read_BD_ADDR", h4.data, h4.got);
		printf("vayu-bt: step 8: Read_BD_ADDR answered only %u payload bytes: stopping\n", plen);
		return false;
	}
	if (payload[3] != 0) {
		printf("vayu-bt: Read_BD_ADDR: status %#x: stopping\n", (unsigned)payload[3]);
		return false;
	}
	bt_addr_say("Read_BD_ADDR", payload + 4);
	/* the controller's own answer wins over the NVM file the early publish read */
	bt_dt_publish(payload + 4, "the controller's Read_BD_ADDR");

	printf("vayu-bt: step 8: %llu ms in all\n",
	    (unsigned long long)((bt_now_us() - start) / 1000));
	/*
	 * The vendor's check that the patch took: the EDL version request again (run 050558: lmp_subver
	 * stayed 0x2be while hci/lmp_ver went 0x8 -> 0xa). Before the download patch_ver was 0x6699.
	 */
	{
		static const uint8_t edl_version[5] = { 0x01, 0x00, 0xfc, 0x01, 0x19 };

		if (bt_h4_xfer(edl_version, sizeof(edl_version), 0, 500, &h4, true) && h4.found) {
			const uint8_t *ev = h4.data + h4.off;

			if (ev[1] == 0xff && ev[2] >= 14 && ev[3] == 0x00 && ev[4] == 0x02) {
				printf("vayu-bt: step 8: version after the download: patch version %#x, rom version "
				    "%#x, soc id %#x (rampatch patch_version %#x)\n", (unsigned)bt_le16(ev + 9),
				    (unsigned)bt_le16(ev + 11), bt_le32(ev + 13), (unsigned)patch_version);
			} else {
				bt_dump_counted("step 8: the answer to the version request after the download", ev,
				    h4.len);
			}
		} else {
			printf("vayu-bt: step 8: no answer to the version request after the download\n");
		}
	}

	if (hci_reset_ok) {
		printf("vayu-bt: step 8 done: firmware %s + %s loaded, the controller answers HCI\n",
		    rampatch_name, nvm_name);
		if (g_ssp_mode) {
			bt_ssp_mode_report();   /* (vayu_bt_ssp_mode=0: not one command of this is sent) */
		}
		if (g_le_probe) {
			bt_le_probe();          /* vayu_bt_le_probe=1: the chip's own LE answers, before step 9 */
		}
		g_step8_done = true;
	}
	return true;
}

/* ---- step 9: the H4 tty and kernel control for bluetoothd -------------------------------------- */

/*
 * One tty, two names, one dev_t. Its line discipline is TTYDISC, i.e. linesw[0] (tty_conf.c:102-
 * 112): ttyopen/ttylclose/ttread/ttwrite for open/close/read/write, ttwwakeup as l_start, ttymodem
 * as l_modem, and l_noioctl, which answers ENOTTY for everything so ttioctl_locked() handles the
 * termios commands. bluetoothd's tcgetattr/tcsetattr are TIOCGETA 0x40487413 and TIOCSETA
 * 0x80487414, both of which that path knows (tty.c:1136-1149, 1174-1240).
 *
 * d_type is D_TTY, but that alone does not make EVFILT_READ work: spec_kqfilter() (spec_vnops.c:
 * 831-885) reads cdevsw_flags[major] at :863 and takes the tty filter only when
 * CDEVSW_SELECT_KQUEUE is there and d_type is D_TTY (:872). cdevsw_add() does not set that flag;
 * cdevsw_setkqueueok() (bsd_stubs.c:287-305) does. Without it the knote would be EVFILTID_SPEC,
 * whose attach refuses a plain EVFILT_READ without NOTE_LOWAT=1 (spec_vnops.c:3022-3027).
 */

#define BT_TTY_BAUD             115200
#define BT_TTY_IO_SIZE          256             /* one poll's worth each way */
#define BT_TTY_POLL_US          1000            /* delay() when neither direction moved a byte, while busy */
#define BT_TTY_POLL_MAX_US      16000           /* idle backoff cap: the poll interval doubles up to 16 ms */
#define BT_TTY_IDLE_TURNS       64              /* idle turns at 1 ms before the backoff starts (~64 ms) */
#define BT_TTY_IOCTLS           32              /* distinct command numbers remembered */
#define BT_TTY_NAME_LEN         64

static struct tty *g_tty;
static struct tty *g_tty_table[1];      /* d_ttys, as ttselect() would expect */
static void *g_tty_cu_node, *g_tty_uart_node;
static int g_tty_major = -1;
static volatile bool g_tty_io_stop = false;    /* the io thread's only way out; nothing asks yet */
static volatile bool g_tty_tx_wanted = false;
static uint32_t g_tty_speed_asked = 0;
static u_long g_tty_ioctls[BT_TTY_IOCTLS];
static uint32_t g_tty_ioctls_seen = 0;

/* Used by bt_tty_close() before its definition below. */
static int bt_tty_stop(struct tty *tp, int rw);

/*
 * t_param: called from ttioctl_locked() with the tty lock held (tty.c:1219) for every TIOCSETA*.
 * The GENI dividers are never touched from here: step 8 left the UART at 115200 8N1 and that is
 * what the controller and bluetoothd both use. The requested speed is logged once per change, not
 * once per tcsetattr.
 */
static int
bt_tty_param(__unused struct tty *tp, struct termios *t)
{
	uint32_t speed = (uint32_t)(t->c_ospeed != 0 ? t->c_ospeed : t->c_ispeed);

	if (speed != g_tty_speed_asked) {
		g_tty_speed_asked = speed;
		printf("vayu-bt: tty: speed %u asked; the UART stays at 115200\n", speed);
	}
	return 0;
}

/*
 * t_oproc: ttstart()/ttwrite()/ttywait() call this with the tty lock held (tty.c:1859-1866,
 * tty.c:2515, tty.c:1661). It must not transmit and must not sleep: it only tells the io thread
 * that t_outq has something. The thread polls every millisecond anyway, so the flag is a hint.
 */
static void
bt_tty_oproc(__unused struct tty *tp)
{
	g_tty_tx_wanted = true;
}

/* True the first time this command number is seen; the small table's races only duplicate a line. */
static bool
bt_tty_ioctl_first(u_long cmd)
{
	for (uint32_t i = 0; i < g_tty_ioctls_seen; i++) {
		if (g_tty_ioctls[i] == cmd) {
			return false;
		}
	}
	if (g_tty_ioctls_seen < BT_TTY_IOCTLS) {
		g_tty_ioctls[g_tty_ioctls_seen++] = cmd;
		return true;
	}
	return false;
}

static void
bt_tty_log(const char *what)
{
	char name[BT_TTY_NAME_LEN];

	name[0] = 0;
	proc_selfname(name, sizeof(name));
	printf("vayu-bt: tty: %s by pid %d (%s)\n", what, proc_selfpid(), name);
}

/*
 * As ptsopen (tty_dev.c:258-309): first open sets the termios defaults and the water marks, then
 * l_modem(tp, 1) brings carrier on, then l_open (ttyopen) marks the tty open and, because CLOCAL,
 * connected. The cfmakeraw equivalent is here, not in the io thread: iflag/oflag/lflag 0 and
 * CS8|CREAD|CLOCAL, with both speeds 115200, as the userland side expects.
 */
static int
bt_tty_open(dev_t dev, int flag, __unused int devtype, __unused proc_t p)
{
	struct tty *tp = g_tty;
	int error = 0;

	if (tp == NULL) {
		return ENXIO;
	}
	tty_lock(tp);
	if ((tp->t_state & TS_ISOPEN) == 0) {
		termioschars(&tp->t_termios);           /* the default control chars: tty_dev.c:274 */
		tp->t_iflag = 0;
		tp->t_oflag = 0;
		tp->t_lflag = 0;
		tp->t_cflag = CS8 | CREAD | CLOCAL;
		tp->t_ispeed = tp->t_ospeed = BT_TTY_BAUD;
		ttsetwater(tp);                         /* as ptsopen: would be done in xxparam() */
	} else if ((tp->t_state & TS_XCLUDE) && !kauth_cred_issuser(kauth_cred_get())) {   /* ptsopen: suser() != 0 */
		error = EBUSY;
		goto out;
	}
	if (tp->t_oproc != NULL) {                      /* the controller is still here */
		(void)(*linesw[tp->t_line].l_modem)(tp, 1);
	}
	while ((tp->t_state & TS_CARR_ON) == 0) {
		if (flag & FNONBLOCK) {
			break;
		}
		error = ttysleep(tp, TSA_CARR_ON(tp), TTIPRI | PCATCH, __FUNCTION__, 0);
		if (error != 0) {
			goto out;
		}
	}
	error = (*linesw[tp->t_line].l_open)(dev, tp);
	if (error == 0) {
		bt_tty_log("open");
		/* the tty's reader is a new H4 parser too: start it at a packet boundary */
		g_rx_fresh_request = true;
		printf("vayu-bt: tty: raw 8N1 at %u, carrier on, /dev/cu.bluetooth and "
		    "/dev/uart.bluetooth\n", (unsigned)BT_TTY_BAUD);
	}
out:
	tty_unlock(tp);
	return error;
}

/* As ptsclose (tty_dev.c:312-368): l_close, ttyclose, then a flush; the tty itself stays. */
static int
bt_tty_close(__unused dev_t dev, int flag, __unused int mode, __unused proc_t p)
{
	struct tty *tp = g_tty;
	int error;

	if (tp == NULL) {
		return ENXIO;
	}
	bt_tty_log("close");
	tty_lock(tp);
	error = (*linesw[tp->t_line].l_close)(tp, flag);
	(void)ttyclose(tp);
	(void)bt_tty_stop(tp, FREAD | FWRITE);
	tty_unlock(tp);
	return error;
}

static int
bt_tty_read(__unused dev_t dev, struct uio *uio, int flag)
{
	struct tty *tp = g_tty;
	int error;

	if (tp == NULL) {
		return ENXIO;
	}
	tty_lock(tp);
	if (tp->t_oproc == NULL) {
		error = EIO;
	} else {
		error = (*linesw[tp->t_line].l_read)(tp, uio, flag);
	}
	tty_unlock(tp);
	return error;
}

static int
bt_tty_write(__unused dev_t dev, struct uio *uio, int flag)
{
	struct tty *tp = g_tty;
	int error;

	if (tp == NULL) {
		return ENXIO;
	}
	tty_lock(tp);
	if (tp->t_oproc == NULL) {
		error = EIO;
	} else {
		error = (*linesw[tp->t_line].l_write)(tp, uio, flag);
	}
	tty_unlock(tp);
	return error;
}

/*
 * As ptyioctl (tty_dev.c:932-1152): the line discipline's l_ioctl first, ttioctl_locked() when
 * it answers ENOTTY, all under the tty lock. Every command number is printed the first time it
 * is seen; an error's value is printed with it (a TIOCMGET on a tty with no modem lines is one).
 */
static int
bt_tty_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, int flag, struct proc *p)
{
	struct tty *tp = g_tty;
	int error;

	if (tp == NULL) {
		return ENXIO;
	}
	if (bt_tty_ioctl_first(cmd)) {
		printf("vayu-bt: tty: ioctl %#lx\n", cmd);
	}
	tty_lock(tp);
	error = (*linesw[tp->t_line].l_ioctl)(tp, cmd, data, flag, p);
	if (error == ENOTTY) {
		error = ttioctl_locked(tp, cmd, data, flag, p);
	}
	tty_unlock(tp);
	if (error != 0) {
		printf("vayu-bt: tty: ioctl %#lx: %d\n", cmd, error);
	}
	return error;
}

/* d_stop: ttystop() calls this with the tty lock held (tty.c:1690-1700); there is nothing to stop. */
static int
bt_tty_stop(__unused struct tty *tp, __unused int rw)
{
	return 0;
}

static int
bt_tty_reset(__unused int uban)
{
	return 0;
}

/*
 * d_select: ttyselect() is called with the lock held (tty.c:1532-1593). Its FMARK path matters
 * here: filt_ttyattach() (tty.c:3368-3415) selects our device with FREAD|FMARK and needs the
 * selrecord on tp->t_rsel even when data is already there, or the knote cannot attach.
 */
static int
bt_tty_select(__unused dev_t dev, int rw, void *wql, proc_t p)
{
	struct tty *tp = g_tty;
	int retval;

	if (tp == NULL) {
		return ENXIO;
	}
	tty_lock(tp);
	retval = ttyselect(tp, rw, wql, p);
	tty_unlock(tp);
	return retval;
}

static const struct cdevsw bt_tty_cdevsw = {
	.d_open = bt_tty_open, .d_close = bt_tty_close, .d_read = bt_tty_read,
	.d_write = bt_tty_write, .d_ioctl = bt_tty_ioctl, .d_stop = bt_tty_stop,
	.d_reset = bt_tty_reset, .d_ttys = g_tty_table, .d_select = bt_tty_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = D_TTY
};

/* ---- the kernel control: bluetoothd's H4:POSIX transport -------------------------------------- */

/*
 * bluetoothd's POSIX HCI driver (16.5, FUN_10006669c) never opens /dev/cu.bluetooth: with
 * BT_HCI_TRANSPORT=H4:POSIX:<name>,<baud> it finds a kernel control by name (CTLIOCGINFO), connects
 * a PF_SYSTEM/SOCK_STREAM socket to it, gets and sets a termios through getsockopt/setsockopt
 * (TIOCGETA 0x40487413, TIOCSETA 0x80487414), then reads and writes plain H4 on the socket. This
 * control is that name: "com.vayu.bt.uart". As network_agent.c:240-270 and tcp_ccdbg.c:150-170 do,
 * ctl_register() takes a struct kern_ctl_reg (bsd/sys/kern_control.h); CTL_FLAG_REG_SOCK_STREAM
 * selects a stream socket, and CTL_FLAG_PRIVILEGED is deliberately absent because bluetoothd runs
 * as mobile. One client at a time.
 *
 * The send callback copies the mbuf chain into a 16 KB TX ring that the step 9 io thread drains
 * through the same H4 framer as t_outq. Until that thread starts, bytes a client sent wait here
 * (bluetoothd may connect before the firmware is in). Like the tty nodes, the control is made
 * when the probe starts, not in step 9. RX bytes the framer keeps go to the client with
 * ctl_enqueuedata() and to the tty when it is open.
 */

#define BT_KCTL_NAME            "com.vayu.bt.uart"
#define BT_KCTL_SEND_SIZE       (64 * 1024)     /* ctl_sendsize: client -> kernel (M08 BLE GATT) */
#define BT_KCTL_RECV_SIZE       (64 * 1024)     /* ctl_recvsize: kernel -> client (M08 BLE GATT) */
#define BT_KCTL_TX_SIZE         (64 * 1024)     /* the send callback's ring */
#define BT_KCTL_IO_SIZE         256             /* bytes the io thread drains in one turn */
#define BT_BLE_PAY_IO_CHUNK     64              /* keeps RX FIFO drained during GATT TX */
#define BT_KCTL_LOG_EVERY       100             /* drops/ENOBUFS: the first and every this many */
#define BT_KCTL_UNKNOWN_OPTS    16              /* distinct unknown optnames remembered */
#define BT_KCTL_CONNECT_WAIT_S  40              /* a connect before step 9 waits at most this long */

/* setsockopt's int makes TIOCSETA* negative: compare these as uint32_t. */
#define BT_KCTL_TIOCGETA        0x40487413u     /* TIOCGETA (ttycom.h:108) */
#define BT_KCTL_TIOCSETA        0x80487414u     /* TIOCSETA (ttycom.h:109) */
#define BT_KCTL_TIOCSETAW       0x80487415u     /* TIOCSETAW (ttycom.h:110) */
#define BT_KCTL_TIOCSETAF       0x80487416u     /* TIOCSETAF (ttycom.h:111) */

/* The kernel-side termios is 72 bytes (four 8-byte flags, c_cc[20], two 8-byte speeds). */
_Static_assert(sizeof(struct termios) == 72, "the kctl TIOCGETA answer is 72 bytes");
_Static_assert(BT_KCTL_TIOCGETA == (uint32_t)TIOCGETA, "the kctl getopt name is TIOCGETA");
_Static_assert(BT_KCTL_TIOCSETA == (uint32_t)TIOCSETA, "the kctl setopt name is TIOCSETA");
_Static_assert(BT_KCTL_TIOCSETAW == (uint32_t)TIOCSETAW, "the kctl setopt name is TIOCSETAW");
_Static_assert(BT_KCTL_TIOCSETAF == (uint32_t)TIOCSETAF, "the kctl setopt name is TIOCSETAF");

static LCK_GRP_DECLARE(kctl_lck_grp, "vayu-bt-kctl");
static LCK_MTX_DECLARE(kctl_lock, &kctl_lck_grp);

static kern_ctl_ref g_kctl_ctlref[2];   /* [0] BT_KCTL_NAME, [1] the POSIX driver's default name */
static kern_ctl_ref g_kctl_ref;         /* the one connected client's ref */
static uint32_t g_kctl_unit;
static bool g_kctl_connected;

/* Raw, CS8|CREAD|CLOCAL, 115200: what TIOCGETA answers before bluetoothd's first TIOCSETA*. */
static struct termios g_kctl_termios = {
	.c_iflag = 0,
	.c_oflag = 0,
	.c_cflag = CS8 | CREAD | CLOCAL,
	.c_lflag = 0,
	.c_ispeed = BT_TTY_BAUD,
	.c_ospeed = BT_TTY_BAUD,
};

struct bt_kctl_tx {
	uint8_t buf[BT_KCTL_TX_SIZE];
	uint32_t head;                  /* the next byte to send */
	uint32_t tail;                  /* the next free byte */
	uint32_t count;
	uint32_t drops;                 /* drop events, not bytes */
	uint64_t dropped;               /* bytes the ring could not take */
};

static struct bt_kctl_tx g_kctl_tx;

struct bt_kctl_drop {
	bool log;
	uint64_t now;
	uint32_t events;
	uint64_t bytes;
};

static uint32_t g_kctl_rx_enobufs;
static uint64_t g_kctl_rx_enobuf_bytes;
static uint32_t g_kctl_rx_nodest;
static uint64_t g_kctl_rx_nodest_bytes;

static u_int32_t g_kctl_unknown_get[BT_KCTL_UNKNOWN_OPTS];
static u_int32_t g_kctl_unknown_set[BT_KCTL_UNKNOWN_OPTS];
static uint32_t g_kctl_unknown_get_seen;
static uint32_t g_kctl_unknown_set_seen;

static uint32_t
bt_kctl_termios_speed(const struct termios *t)
{
	return (uint32_t)(t->c_ospeed != 0 ? t->c_ospeed : t->c_ispeed);
}

/* Under kctl_lock, with room for all of it (bt_kctl_send() checked the whole chain). */
static void
bt_kctl_tx_put_locked(const uint8_t *bytes, uint32_t count)
{
	uint32_t first = BT_KCTL_TX_SIZE - g_kctl_tx.tail;

	if (first > count) {
		first = count;
	}
	memcpy(&g_kctl_tx.buf[g_kctl_tx.tail], bytes, first);
	if (count > first) {
		memcpy(&g_kctl_tx.buf[0], bytes + first, count - first);
	}
	g_kctl_tx.tail = (g_kctl_tx.tail + count) % BT_KCTL_TX_SIZE;
	g_kctl_tx.count += count;
}

/* The io thread's side of the ring: at most max bytes, in order, under the same lock. */
static uint32_t
bt_kctl_tx_drain(uint8_t *out, uint32_t max)
{
	uint32_t count, first;

	lck_mtx_lock(&kctl_lock);
	count = g_kctl_tx.count < max ? g_kctl_tx.count : max;
	if (count != 0) {
		first = BT_KCTL_TX_SIZE - g_kctl_tx.head;
		if (first > count) {
			first = count;
		}
		memcpy(out, &g_kctl_tx.buf[g_kctl_tx.head], first);
		if (count > first) {
			memcpy(out + first, &g_kctl_tx.buf[0], count - first);
		}
		g_kctl_tx.head = (g_kctl_tx.head + count) % BT_KCTL_TX_SIZE;
		g_kctl_tx.count -= count;
	}
	lck_mtx_unlock(&kctl_lock);
	return count;
}

static errno_t
bt_kctl_connect(kern_ctl_ref kctlref, struct sockaddr_ctl *sac, void **unitinfo)
{
	char name[BT_TTY_NAME_LEN];
	uint32_t busy_unit;

	*unitinfo = NULL;

	/*
	 * bluetoothd opens this transport as soon as it starts, which on this port is about 20 s
	 * before step 9 has the firmware in (vayu_bt_wait + the rampatch transfer, d12b:13098:
	 * step 9 at +24 s, connect at +2 s). Its first HCI_Reset then waits in the ring longer
	 * than the stack's 10 s HCI timeout: "HCI expected event 14 with opcode OI_DHCI_RESET_OPCODE
	 * (0x00000C03) timedout" and "HCI initialization failed" (d12b:7814, 11178, reason=108).
	 * The connect is the only place that can hold it back: ctl_connect() drops the socket lock
	 * around this callback (bsd/kern/kern_control.c, "socket_unlock(so, 0); error =
	 * (*kcb->kctl->connect)(...)"), so sleeping here waits only bluetoothd's own thread.
	 * The wait is bounded: if step 9 never comes, the client gets the transport as before.
	 */
	if (!g_step9_ok) {
		uint32_t waited = 0;

		proc_selfname(name, sizeof(name));
		printf("vayu-bt: kctl: connect unit %u by pid %d (%s) waits for step 9\n",
		    (unsigned)sac->sc_unit, proc_selfpid(), name);
		while (!g_step9_ok && waited < BT_KCTL_CONNECT_WAIT_S) {
			tsleep(&g_step9_ok, PRIBIO, "vayu-bt9", hz);
			waited++;
		}
		printf("vayu-bt: kctl: step 9 %s after %u s of waiting\n",
		    g_step9_ok ? "reached" : "still not reached", (unsigned)waited);
	}

	lck_mtx_lock(&kctl_lock);
	if (g_kctl_connected) {
		if (g_kctl_ref == kctlref && g_kctl_unit == sac->sc_unit) {
			/* The same socket connected again: not a second client. */
			lck_mtx_unlock(&kctl_lock);
			printf("vayu-bt: kctl: connect unit %u repeated; already connected\n",
			    (unsigned)sac->sc_unit);
			return 0;
		}
		busy_unit = g_kctl_unit;
		lck_mtx_unlock(&kctl_lock);
		printf("vayu-bt: kctl: connect unit %u refused: unit %u has the client (EBUSY)\n",
		    (unsigned)sac->sc_unit, (unsigned)busy_unit);
		return EBUSY;
	}
	g_kctl_ref = kctlref;
	g_kctl_unit = sac->sc_unit;
	g_kctl_connected = true;
	lck_mtx_unlock(&kctl_lock);

	/* Its parser starts at the first byte it is given: give it a packet boundary (see above). */
	g_rx_fresh_request = true;
	if (bt_ble_fix_enabled()) {
		if (g_ble_session_started) {
			g_ble_reconnects++;
		}
		g_ble_session_started = true;
		g_ble_scan_on = false;
		g_ble_adv_on = false;
		g_ble_rand_set = false;
		printf("vayu-bt: ble_fix: new bluetoothd session (reconnects %u): LE state cleared\n",
		    (unsigned)g_ble_reconnects);
	}

	name[0] = 0;
	proc_selfname(name, sizeof(name));
	printf("vayu-bt: kctl: connect unit %u by pid %d (%s)\n", (unsigned)sac->sc_unit,
	    proc_selfpid(), name);
	return 0;
}

static errno_t
bt_kctl_disconnect(kern_ctl_ref kctlref, u_int32_t unit, __unused void *unitinfo)
{
	uint32_t queued = 0;
	bool ours = false;

	lck_mtx_lock(&kctl_lock);
	/* A refused second connect also reaches here: only the client's own unit is forgotten. */
	if (g_kctl_connected && g_kctl_ref == kctlref && g_kctl_unit == unit) {
		queued = g_kctl_tx.count;
		g_kctl_tx.head = g_kctl_tx.tail = g_kctl_tx.count = 0;
		g_kctl_ref = NULL;
		g_kctl_unit = 0;
		g_kctl_connected = false;
		ours = true;
	}
	lck_mtx_unlock(&kctl_lock);

	if (ours) {
		g_leinit_reset_pending = true; /* the io thread resets at its next clean boundary */
		g_adv_bridge_reset_pending = true;
		g_f47_reset_pending = true;
		g_randaddr_reset_pending = true;
		g_inject_reset_pending = true;  /* answers queued for this client are not the next one's */
		g_a2dp_reset_pending = true;    /* forget stale ACL/SCO/A2DP link state across restarts */
		if (bt_ble_fix_enabled()) {
			g_ble_scan_on = false;
			g_ble_adv_on = false;
			g_ble_rand_set = false;
			g_sc_done = false;
			g_lf_done = false;
		}
		printf("vayu-bt: kctl: disconnect unit %u\n", (unsigned)unit);
		if (queued != 0) {
			printf("vayu-bt: kctl: %u bytes queued by unit %u were dropped at disconnect\n",
			    (unsigned)queued, (unsigned)unit);
		}
	}
	return 0;
}

/* The send callback owns the mbuf chain: copy it, then mbuf_freem() it, as kern_control.h says. */
static errno_t
bt_kctl_send(__unused kern_ctl_ref kctlref, u_int32_t unit, __unused void *unitinfo,
    mbuf_t m, __unused int flags)
{
	struct bt_kctl_drop drop = { .log = false };
	uint64_t count = 0;
	errno_t error = 0;

	if (m == NULL) {
		return 0;
	}
	for (mbuf_t n = m; n != NULL; n = mbuf_next(n)) {
		if (mbuf_data(n) != NULL) {
			count += mbuf_len(n);
		}
	}
	lck_mtx_lock(&kctl_lock);
	/* A send still in flight when the client disconnects must not seed a later client's ring. */
	if (!g_kctl_connected || g_kctl_unit != unit) {
		lck_mtx_unlock(&kctl_lock);
		mbuf_freem(m);
		return 0;
	}
	if (count > BT_KCTL_TX_SIZE - g_kctl_tx.count) {
		/* the whole write or none of it: a suffix dropped in the middle of an HCI packet corrupts the H4 stream */
		error = ENOBUFS;
		g_kctl_tx.drops++;
		g_kctl_tx.dropped += count;
		if (g_kctl_tx.drops == 1 || g_kctl_tx.drops % BT_KCTL_LOG_EVERY == 0) {
			drop.log = true;
			drop.now = count;
			drop.events = g_kctl_tx.drops;
			drop.bytes = g_kctl_tx.dropped;
		}
	} else {
		for (mbuf_t n = m; n != NULL; n = mbuf_next(n)) {
			const uint8_t *data = (const uint8_t *)mbuf_data(n);
			uint32_t len = (uint32_t)mbuf_len(n);

			if (data != NULL && len != 0) {
				bt_kctl_tx_put_locked(data, len);
			}
		}
	}
	lck_mtx_unlock(&kctl_lock);
	mbuf_freem(m);

	if (drop.log) {
		printf("vayu-bt: kctl: TX ring full: %llu byte(s) refused whole (ENOBUFS), %u drops and %llu bytes "
		    "in all\n", (unsigned long long)drop.now, (unsigned)drop.events,
		    (unsigned long long)drop.bytes);
	}
	return error;
}

static void
bt_kctl_unknown_opt(bool get, int opt)
{
	uint32_t value = (uint32_t)opt;
	u_int32_t *table = get ? g_kctl_unknown_get : g_kctl_unknown_set;
	uint32_t *seen = get ? &g_kctl_unknown_get_seen : &g_kctl_unknown_set_seen;
	bool first = false;

	lck_mtx_lock(&kctl_lock);
	for (uint32_t i = 0; i < *seen; i++) {
		if (table[i] == value) {
			lck_mtx_unlock(&kctl_lock);
			return;
		}
	}
	if (*seen < BT_KCTL_UNKNOWN_OPTS) {
		table[(*seen)++] = value;
		first = true;
	}
	lck_mtx_unlock(&kctl_lock);

	if (first) {
		printf("vayu-bt: kctl: %s optname %#x is not handled: ENOPROTOOPT\n",
		    get ? "get" : "set", value);
	}
}

/* TIOCGETA: the current termios, never the UART's. bluetoothd passes a 72-byte buffer. */
static errno_t
bt_kctl_getopt(__unused kern_ctl_ref kctlref, __unused u_int32_t unit, __unused void *unitinfo,
    int opt, void *data, size_t *len)
{
	uint32_t name = (uint32_t)opt;

	if (name != BT_KCTL_TIOCGETA) {
		bt_kctl_unknown_opt(true, opt);
		return ENOPROTOOPT;
	}
	if (len == NULL) {
		return EINVAL;
	}
	if (data == NULL) {
		*len = sizeof(struct termios);
		return 0;
	}
	if (*len < sizeof(struct termios)) {
		*len = sizeof(struct termios);
		return EINVAL;
	}
	lck_mtx_lock(&kctl_lock);
	memcpy(data, &g_kctl_termios, sizeof(struct termios));
	lck_mtx_unlock(&kctl_lock);
	*len = sizeof(struct termios);
	return 0;
}

/*
 * TIOCSETA/TIOCSETAW/TIOCSETAF: store the termios and log the speed and c_cflag once per change.
 * The UART keeps its dividers at 115200; the CRTSCTS bit is only a promise that CTS is honoured.
 */
static errno_t
bt_kctl_setopt(__unused kern_ctl_ref kctlref, __unused u_int32_t unit, __unused void *unitinfo,
    int opt, void *data, size_t len)
{
	uint32_t name = (uint32_t)opt;
	struct termios t;
	uint32_t speed;
	bool changed;

	if (name != BT_KCTL_TIOCSETA && name != BT_KCTL_TIOCSETAW && name != BT_KCTL_TIOCSETAF) {
		bt_kctl_unknown_opt(false, opt);
		return ENOPROTOOPT;
	}
	if (data == NULL || len < sizeof(struct termios)) {
		return EINVAL;
	}
	memcpy(&t, data, sizeof(struct termios));
	speed = bt_kctl_termios_speed(&t);

	lck_mtx_lock(&kctl_lock);
	changed = t.c_cflag != g_kctl_termios.c_cflag ||
	    t.c_ispeed != g_kctl_termios.c_ispeed || t.c_ospeed != g_kctl_termios.c_ospeed;
	memcpy(&g_kctl_termios, &t, sizeof(struct termios));
	lck_mtx_unlock(&kctl_lock);

	if (changed) {
		printf("vayu-bt: kctl: termios speed %u cflag %#lx (the UART stays at 115200, CTS "
		    "honoured)\n", (unsigned)speed, (unsigned long)t.c_cflag);
	}
	return 0;
}

/*
 * Deliver framer-kept RX bytes to the connected client. Returns true when there was a client,
 * whether or not ctl_enqueuedata() took the bytes: an ENOBUFS is counted and logged here, so
 * the io thread does not count the same bytes as having no reader.
 */
static bool
bt_kctl_rx_to_client(const uint8_t *bytes, uint32_t count)
{
	errno_t error;
	uint32_t events = 0;
	uint64_t lost = 0;
	bool log = false;

	/*
	 * The lock is held across ctl_enqueuedata() so a disconnect cannot clear the client (or a
	 * new connect reuse its unit) between the check and the enqueue. The callbacks are always
	 * invoked with the socket lock dropped, so kctl_lock -> ctl/socket lock is the only order.
	 */
	for (uint32_t waits = 0; ; waits++) {
		lck_mtx_lock(&kctl_lock);
		if (!g_kctl_connected) {
			lck_mtx_unlock(&kctl_lock);
			return false;
		}
		error = ctl_enqueuedata(g_kctl_ref, g_kctl_unit, (void *)bytes, count, 0);
		if (error == 0) {
			lck_mtx_unlock(&kctl_lock);
			break;
		}
		if (!bt_ble_fix_enabled() || error != ENOBUFS || waits >= 2000) {
			g_kctl_rx_enobufs++;
			g_kctl_rx_enobuf_bytes += count;
			if (g_kctl_rx_enobufs == 1 || g_kctl_rx_enobufs % BT_KCTL_LOG_EVERY == 0) {
				events = g_kctl_rx_enobufs;
				lost = g_kctl_rx_enobuf_bytes;
				log = true;
			}
			lck_mtx_unlock(&kctl_lock);
			break;
		}
		lck_mtx_unlock(&kctl_lock);
		delay(1000);
	}

	if (log) {
		printf("vayu-bt: kctl: RX %u bytes: ctl_enqueuedata failed: %d%s; %llu bytes lost "
		    "in %u events\n", (unsigned)count, error, error == ENOBUFS ? " (ENOBUFS)" : "",
		    (unsigned long long)lost, (unsigned)events);
	}
	return true;
}

/* No client and no open tty: say so, or the controller's bytes would vanish without a trace. */
static void
bt_kctl_rx_no_reader(uint32_t count)
{
	uint32_t events = 0;
	uint64_t lost = 0;
	bool log = false;

	lck_mtx_lock(&kctl_lock);
	g_kctl_rx_nodest++;
	g_kctl_rx_nodest_bytes += count;
	if (g_kctl_rx_nodest == 1 || g_kctl_rx_nodest % BT_KCTL_LOG_EVERY == 0) {
		events = g_kctl_rx_nodest;
		lost = g_kctl_rx_nodest_bytes;
		log = true;
	}
	lck_mtx_unlock(&kctl_lock);
	if (log) {
		printf("vayu-bt: kctl: RX %u bytes had no reader (no client, tty closed); %llu bytes "
		    "lost in %u events\n", (unsigned)count, (unsigned long long)lost,
		    (unsigned)events);
	}
}

/*
 * The one way bytes go toward the host, used by the controller's real RX and by the synthetic
 * answers of the VSC shim: the kctl client gets a copy and, while the tty is open, the line
 * discipline gets every byte. The kctl copy is made first and outside the tty lock, as before.
 */
static void
bt_deliver_to_host(const uint8_t *bytes, uint32_t count)
{
	struct tty *tp = g_tty;
	bool client = bt_kctl_rx_to_client(bytes, count);
	bool tty_open = false;

	if (tp != NULL) {
		tty_lock(tp);
		/*
		 * Nothing goes to the line discipline before the first open or after the last
		 * close: those bytes would be read as stale events. The kctl client, if any,
		 * has its copy already.
		 */
		if ((tp->t_state & TS_ISOPEN) != 0) {
			for (uint32_t i = 0; i < count; i++) {
				(*linesw[tp->t_line].l_rint)(bytes[i], tp);
			}
			tty_open = true;
		}
		tty_unlock(tp);
	}
	if (!client && !tty_open) {
		bt_kctl_rx_no_reader(count);
	}
}

/* The probe-start registration (vayu_bt >= 9), modelled on netagent_register_control() but
 * without CTL_FLAG_PRIVILEGED: bluetoothd runs as mobile. Two names, one backend: BT_KCTL_NAME for
 * the launchd environment (BT_HCI_TRANSPORT=H4:POSIX:com.vayu.bt.uart,115200) and BT_KCTL_ALIAS_NAME
 * for the device-tree transport, where the POSIX driver takes its default name and bluetoothd is
 * started with no BT_HCI_TRANSPORT at all (disassembly 2026-11-02: "com.apple.uart.sk.bluetooth").
 * Only one of them is ever connected (one bluetoothd). */
#define BT_KCTL_ALIAS_NAME      "com.apple.uart.sk.bluetooth"

static bool
bt_kctl_register(const char *name, kern_ctl_ref *ref)
{
	struct kern_ctl_reg reg;
	errno_t error;

	bzero(&reg, sizeof(reg));
	strlcpy(reg.ctl_name, name, sizeof(reg.ctl_name));
	reg.ctl_name[sizeof(reg.ctl_name) - 1] = 0;
	reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM;
	reg.ctl_sendsize = BT_KCTL_SEND_SIZE;
	reg.ctl_recvsize = BT_KCTL_RECV_SIZE;
	reg.ctl_connect = bt_kctl_connect;
	reg.ctl_disconnect = bt_kctl_disconnect;
	reg.ctl_send = bt_kctl_send;
	reg.ctl_setopt = bt_kctl_setopt;
	reg.ctl_getopt = bt_kctl_getopt;

	error = ctl_register(&reg, ref);
	if (error != 0) {
		printf("vayu-bt: kctl: ctl_register(\"%s\") failed: %d\n", name, error);
		*ref = NULL;
		return false;
	}
	printf("vayu-bt: kctl: \"%s\" registered (SOCK_STREAM, %u bytes each way, no root)\n",
	    name, (unsigned)BT_KCTL_SEND_SIZE);
	return true;
}

static bool
bt_kctl_create(void)
{
	bool first = bt_kctl_register(BT_KCTL_NAME, &g_kctl_ctlref[0]);

	/* the alias is an addition: its failure leaves the environment path as it was */
	(void)bt_kctl_register(BT_KCTL_ALIAS_NAME, &g_kctl_ctlref[1]);
	if (first) {
		printf("vayu-bt: kctl: bluetoothd: BT_HCI_TRANSPORT=H4:POSIX:%s,115200, or nothing at all "
		    "(the device-tree transport, \"%s\")\n", BT_KCTL_NAME, BT_KCTL_ALIAS_NAME);
	}
	return first;
}

/* ---- step 9's H4 framer: packet boundaries, the trace, and the sleep bytes ---------------------- */

#define BT_H4_CMD               0x01            /* host -> controller, hdr opcode le16 + len u8 */
#define BT_H4_ACL               0x02            /* hdr handle le16 + len le16 */
#define BT_H4_SCO               0x03            /* hdr handle le16 + len u8 */
#define BT_H4_EVT               0x04            /* hdr code + len u8 */
#define BT_H4_WAKE_IND          0xfd            /* hci_qca.c's in-band sleep bytes, at a boundary */
#define BT_H4_SLEEP_IND         0xfe
#define BT_H4_WAKE_ACK          0xfc
#define BT_H4_HDR_MAX           4
#define BT_H4_EVENT_BODY        64              /* the whole of the longest packet acted on: 0x18 is 25, 0x2c is 22 */
#define BT_H4_FIRST             16              /* bytes of a packet the trace shows */
#define BT_H4_TRACE_PACKETS     200             /* per direction: one line each */
#define BT_H4_SUMMARY_EVERY     500             /* then one summary line every this many packets */
#define BT_H4_SLEEP_LOGGED      10              /* the first 10 in-band bytes of each kind */
#define BT_H4_STRAY_LOGGED      10              /* the first 10 unexpected boundary bytes */

struct bt_h4_framer {
	bool in_packet;
	uint8_t type;
	uint8_t hdr[BT_H4_HDR_MAX];
	uint8_t first[BT_H4_FIRST];
	uint8_t ev[BT_H4_EVENT_BODY];   /* type, header and payload, for the sections that decode a packet */
	uint32_t hdr_len, hdr_got;
	uint32_t payload_len, payload_got;
	uint32_t first_len;
	uint32_t ev_len;
};

struct bt_h4_way {
	struct bt_h4_framer framer;
	uint32_t packets;
	uint64_t bytes;
	uint32_t strays;
	uint32_t strays_logged;
	const char *source;             /* TX only: "tty" or "kctl", from the packet's first byte */
	bool synthetic;                 /* this way only traces a shim answer, not controller bytes */
};

static struct bt_h4_way g_h4_tx, g_h4_rx;
/*
 * A new client (bluetoothd after a restart, or the tty) starts its own H4 parser at the first byte
 * it is given. If the framer is inside a packet at that moment, that first byte is payload: skip
 * to the next packet boundary (the constant says why).
 */
static bool g_rx_fresh_start;
static uint32_t g_h4_ibs_count[3], g_h4_ibs_logged[3];
static const char *const g_h4_ibs_name[3] = { "WAKE_IND", "SLEEP_IND", "WAKE_ACK" };

/* bt_h4_done() calls these two for every complete packet; their sections come after the framer. */
static void bt_ssp_packet(const struct bt_h4_way *way, bool tx);
static void bt_audio_packet(const struct bt_h4_way *way, bool tx);
static void bt_h4_tx_byte(uint8_t byte, const char *source);

/*
 * The 16 key bytes of a Link Key Notification (0x18) sit at event byte 9 (status, then the peer's
 * address, then the key: Core 5.x Vol 4 Part E 7.7.24). A run's log is not the place for a link
 * key, so bt_hex_key_masked() prints those bytes as ".." whether or not vayu_bt_ssp_fix is on; the
 * peer's address, the HCI version and every other packet are unchanged.
 */
static void
bt_hex_key_masked(char *out, size_t size, const uint8_t *bytes, uint32_t count)
{
	static const uint32_t key_at = 3 + 6;
	uint32_t key_end = key_at + 16;
	size_t used = 0;

	if (count >= 6 && bytes[0] == BT_H4_CMD) {
		uint16_t op = (uint16_t)bytes[1] | ((uint16_t)bytes[2] << 8);
		if (op == 0x201a || op == 0x2019) {
			uint32_t m_at = 6;
			uint32_t m_end = (op == 0x201a) ? 22 : 14;
			out[0] = 0;
			for (uint32_t i = 0; i < count && used + 4 < size; i++) {
				bool hidden = i >= m_at && i < m_end;
				used += (size_t)snprintf(out + used, size - used, hidden ? "%s.." : "%s%02x",
				    i != 0 ? " " : "", (unsigned)bytes[i]);
			}
			return;
		}
	}
	if (count <= key_at || bytes[0] != BT_H4_EVT || bytes[1] != 0x18) {
		bt_hex(out, size, bytes, count);
		return;
	}
	out[0] = 0;
	for (uint32_t i = 0; i < count && used + 4 < size; i++) {
		bool hidden = i >= key_at && i < key_end;

		used += (size_t)snprintf(out + used, size - used, hidden ? "%s.." : "%s%02x",
		    i != 0 ? " " : "", (unsigned)bytes[i]);
	}
}

/* One line per packet: the direction and source, the type-specific header, the first 16 bytes. */
static void
bt_h4_trace(struct bt_h4_way *way, bool tx)
{
	struct bt_h4_framer *f = &way->framer;
	const char *source = tx && way->source != NULL ? way->source : "?";
	char hex[3 * BT_H4_FIRST + 1];

	bt_hex_key_masked(hex, sizeof(hex), f->first, f->first_len);
	switch (f->type) {
	case BT_H4_CMD: {
		uint16_t opcode = bt_le16(f->hdr);

		printf("vayu-bt: h4 > %s cmd %#06x len %u: %s\n", source, (unsigned)opcode,
		    (unsigned)f->payload_len, hex);
		break;
	}
	case BT_H4_ACL: {
		uint16_t handle = (uint16_t)(bt_le16(f->hdr) & 0x0fffu);

		if (tx) {
			printf("vayu-bt: h4 > %s acl handle %#x len %u\n", source,
			    (unsigned)handle, (unsigned)f->payload_len);
		} else {
			/* the first bytes too: an ACL nobody opened is otherwise unidentifiable */
			printf("vayu-bt: h4 < acl handle %#x len %u: %s\n", (unsigned)handle,
			    (unsigned)f->payload_len, hex);
		}
		break;
	}
	case BT_H4_SCO: {
		uint16_t handle = (uint16_t)(bt_le16(f->hdr) & 0x0fffu);

		if (tx) {
			printf("vayu-bt: h4 > %s sco handle %#x len %u\n", source,
			    (unsigned)handle, (unsigned)f->payload_len);
		} else {
			printf("vayu-bt: h4 < sco handle %#x len %u\n", (unsigned)handle,
			    (unsigned)f->payload_len);
		}
		break;
	}
	case BT_H4_EVT: {
		uint8_t code = f->hdr[0];

		printf("vayu-bt: h4 < evt %#04x len %u%s: %s", (unsigned)code,
		    (unsigned)f->payload_len, way->synthetic ? " (synthetic)" : "", hex);
		if (code == 0x0e && f->first_len >= 7) {
			/* num, opcode le16, status (HCI 4.1, Vol 4, Part E, 7.7.14) */
			printf(" for %#06x status %#x", (unsigned)bt_le16(f->first + 4),
			    (unsigned)f->first[6]);
		} else if (code == 0x0f && f->first_len >= 7) {
			/* status, num, opcode le16 (7.7.15) */
			printf(" status %#x for %#06x", (unsigned)f->first[3],
			    (unsigned)bt_le16(f->first + 5));
		}
		printf("\n");
		break;
	}
	default:
		break;
	}
}

static void
bt_h4_remember(struct bt_h4_framer *f, uint8_t byte)
{
	if (f->first_len < BT_H4_FIRST) {
		f->first[f->first_len++] = byte;
	}
	if (f->ev_len < BT_H4_EVENT_BODY) {
		f->ev[f->ev_len++] = byte;
	}
}

/*
/*
 * The LE commands AirDrop's discovery stands on: the advertising side (Bluetooth's own set, then
 * Bluetooth 5's extended one) and the scanning side.  This is the set a run has to show to answer
 * "did iOS ask this chip to advertise AirDrop, and did it ask it to scan".
 */
static bool
bt_le_interesting(uint16_t opcode)
{
	switch (opcode) {
	case 0x2001:            /* LE Set Event Mask */
	case 0x2002:            /* LE Read Buffer Size */
	case 0x2003:            /* LE Read Local Supported Features */
	case 0x2005:            /* LE Set Random Address */
	case 0x2006:            /* LE Set Advertising Parameters */
	case 0x2007:            /* LE Read Advertising Channel TX Power */
	case 0x2008:            /* LE Set Advertising Data */
	case 0x2009:            /* LE Set Scan Response Data */
	case 0x200a:            /* LE Set Advertising Enable */
	case 0x200b:            /* LE Set Scan Parameters */
	case 0x200c:            /* LE Set Scan Enable */
	case 0x201c:            /* LE Read Supported States */
	case 0x201f:            /* LE Set Advertising Set Random Address (5.0) */
	case 0x2036:            /* LE Set Extended Advertising Parameters */
	case 0x2037:            /* LE Set Extended Advertising Data */
	case 0x2039:            /* LE Set Extended Advertising Enable */
	case 0x2042:            /* LE Set Periodic Advertising Enable */
	case 0x204a:            /* LE Read Periodic Advertiser List Size */
		return true;
	default:
		return false;
	}
}

/*
 * AD type 0xFF (manufacturer specific) with the Apple company id 0x004C: the byte after it is the
 * Continuity type (0x05 AirDrop, 0x07 AirPods, 0x0C Handoff, 0x0F Nearby, 0x10 Nearby Info, 0x12
 * Find My, ...).  Nothing past that byte is read, let alone printed: an AirDrop advertisement carries
 * a truncated hash of the sender's Apple ID, and a log is not the place for it.
 */
static int
bt_apple_ad_type(const uint8_t *ad, uint32_t len)
{
	uint32_t i = 0;

	while (i + 2 <= len) {
		uint32_t alen = ad[i];

		if (alen == 0 || i + 1 + alen > len) {
			return -1;
		}
		if (ad[i + 1] == 0xff && alen >= 4 && ad[i + 2] == 0x4c && ad[i + 3] == 0x00) {
			return alen >= 5 ? ad[i + 4] : -1;
		}
		i += 1 + alen;
	}
	return -1;
}

static const char *
bt_continuity_name(int type)
{
	switch (type) {
	case 0x05: return "AirDrop";
	case 0x07: return "AirPods";
	case 0x09: return "AirPlay target";
	case 0x0a: return "AirPlay source";
	case 0x0b: return "MagicSwitch";
	case 0x0c: return "Handoff";
	case 0x0d: return "Tethering target";
	case 0x0e: return "Tethering source";
	case 0x0f: return "Nearby";
	case 0x10: return "Nearby info";
	case 0x12: return "Find My";
	default:   return "other";
	}
}

/*
 * vayu_bt_le_trace: the host's LE commands as they leave for the controller.  It reads them, never
 * changes them, and prints no payload beyond that one Continuity type byte.
 */
static void
bt_le_tx_event(const struct bt_h4_framer *f)
{
	const uint8_t *p, *ad = NULL;
	uint32_t have, len, adlen = 0;
	uint16_t opcode;
	int type;

	if (f->ev_len < 4 || f->ev[0] != BT_H4_CMD) {
		return;
	}
	opcode = bt_le16(f->ev + 1);
	if ((opcode >> 10) != 0x08 || (g_le_trace < 2 && !bt_le_interesting(opcode))) {
		return;
	}
	have = f->ev_len - 4;
	len = f->ev[3] < have ? f->ev[3] : have;
	p = f->ev + 4;
	if (g_le_trace_lines < BT_LE_TRACE_MAX) {
		g_le_trace_lines++;
		printf("vayu-bt: le trace: host %#06x, %u parameter(s)", (unsigned)opcode, (unsigned)len);
		if (opcode == 0x200a && len >= 1) {
			printf(", advertising %s", p[0] != 0 ? "ON" : "OFF");
		} else if (opcode == 0x200c && len >= 1) {
			printf(", scanning %s", p[0] != 0 ? "ON" : "OFF");
			if (len >= 2) {
				printf("%s", (p[1] & 0x01) != 0 ? ", active" : ", passive");
			}
		}
		printf("\n");
		if (g_le_trace_lines == BT_LE_TRACE_MAX) {
			printf("vayu-bt: le trace: %u lines printed; the rest of the run is counted only\n",
			    (unsigned)BT_LE_TRACE_MAX);
		}
	}
	/*
	 * The advertising data: 0x2008 is Advertising_Data_Length then the AD structures, 0x2037 is
	 * handle, operation, fragment preference, data length, then the structures.  Either way only
	 * an AD structure is looked for, and the buffer is never read past its own length.
	 */
	if (opcode == 0x2008 && len >= 2) {
		ad = p + 1;
		adlen = p[0] <= len - 1 ? p[0] : len - 1;
	} else if (opcode == 0x2037 && len >= 5) {
		ad = p + 4;
		adlen = p[3] <= len - 4 ? p[3] : len - 4;
	}
	if (ad == NULL) {
		return;
	}
	type = bt_apple_ad_type(ad, adlen);
	if (type >= 0 && g_le_apple_lines < BT_LE_APPLE_MAX) {
		g_le_apple_lines++;
		printf("vayu-bt: le trace: %#06x carries AD 0xFF company 0x004C type %#04x (%s): the "
		    "controller is asked for a real Apple Continuity advertisement\n",
		    (unsigned)opcode, (unsigned)type, bt_continuity_name(type));
	}
}

/*
 * vayu_bt_lelegacy=1 and vayu_bt_le_trace: the controller's real answers.  lelegacy logs only the
 * commands its own test is about; the tracer logs every LE answer and, for the two answers that
 * decide whether scanning is possible at all, prints the payload -- LE Read Local Supported Features
 * (0x2003) and LE Read Supported States (0x201c), neither of which is secret.
 */
static void
bt_le_rx_event(const struct bt_h4_framer *f)
{
	uint8_t code = f->hdr[0];

	if (code == 0x0e && f->first_len >= 7) {
		uint16_t opcode = bt_le16(f->first + 4);
		uint8_t status = f->first[6];

		if (g_le_trace != 0) {
			if (((opcode >> 10) == 0x08 || bt_le_interesting(opcode)) &&
			    g_le_trace_lines < BT_LE_TRACE_MAX) {
				g_le_trace_lines++;
				printf("vayu-bt: le trace: controller CC %#06x status %#x (real)",
				    (unsigned)opcode, (unsigned)status);
				if (status == 0 && (opcode == 0x2003 || opcode == 0x201c) && f->ev_len >= 15) {
					printf(", %02x %02x %02x %02x %02x %02x %02x %02x",
					    f->ev[7], f->ev[8], f->ev[9], f->ev[10], f->ev[11], f->ev[12],
					    f->ev[13], f->ev[14]);
				}
				printf("\n");
				if (g_le_trace_lines == BT_LE_TRACE_MAX) {
					printf("vayu-bt: le trace: %u lines printed; the rest of the run is "
					    "counted only\n", (unsigned)BT_LE_TRACE_MAX);
				}
			}
		} else if (g_lelegacy_enabled && (opcode == 0x2003 || opcode == 0x2007 ||
		    opcode == 0x200b || opcode == 0x200c || opcode == 0x204a || opcode == 0x2005 ||
		    (bt_ble_fix_enabled() && (opcode == 0x2006 || opcode == 0x2008 || opcode == 0x2009 || opcode == 0x200a))) &&
		    g_lelegacy_cc_logged < 128) {
			g_lelegacy_cc_logged++;
			printf("vayu-bt: lelegacy: controller CC %#06x status %#x (real)\n",
			    (unsigned)opcode, (unsigned)status);
		}
	} else if (code == 0x3e && f->first_len >= 4 && f->first[3] == 0x02) {
		g_lelegacy_adv_reports++;
		if (g_lelegacy_enabled && (g_lelegacy_adv_reports <= 10 ||
		    g_lelegacy_adv_reports % 100 == 0)) {
			char hex[3 * BT_H4_FIRST + 1];

			bt_hex(hex, sizeof(hex), f->first, f->first_len);
			printf("vayu-bt: lelegacy: LE Advertising Report #%u (real): %s\n",
			    (unsigned)g_lelegacy_adv_reports, hex);
		}
		if ((g_le_trace != 0 || g_airpods_mode) && f->ev_len >= 15) {
			/*
			 * Event 0x3e, subevent 0x02: Legacy Advertising Report. Only Continuity type names
			 * and public AirPods model IDs are logged -- NEVER raw MACs or payloads.
			 */
			struct vayu_bt_ext_adv_summary lsum;
			if (vayu_bt_legacy_adv_parse(f->ev, f->ev_len, &lsum)) {
				g_le_airpods_reports += lsum.cnt_airpods;
				if (lsum.first_ctype >= 0 && g_le_apple_lines < BT_LE_APPLE_MAX) {
					g_le_apple_lines++;
					if (lsum.first_ctype == VAYU_BT_CONT_TYPE_AIRPODS && lsum.first_airpods_id != 0U) {
						printf("vayu-bt: airpods: legacy 0x02 Continuity 0x07 (%s, model %#06x), "
						    "report #%u (airpods=%u)\n",
						    vayu_bt_airpods_model_name(lsum.first_airpods_id),
						    (unsigned)lsum.first_airpods_id, (unsigned)g_lelegacy_adv_reports,
						    (unsigned)g_le_airpods_reports);
					} else {
						printf("vayu-bt: le trace: an advertisement carries AD 0xFF company 0x004C"
						    " type %#04x (%s), report #%u\n", (unsigned)lsum.first_ctype,
						    bt_continuity_name(lsum.first_ctype), (unsigned)g_lelegacy_adv_reports);
					}
				}
			}
		}
	} else if (code == 0x3e && f->first_len >= 4 && f->first[3] == VAYU_BT_CONT_SUBEVT_EXT_ADV_RPT) {
		/* f40 N06: Core 5.x §7.7.65.13 Extended Advertising Report (0x3e/0x0d) -- ZERO MAC/payload logging */
		g_le_ext_adv_reports++;
		if ((g_le_trace != 0 || g_airpods_mode) && f->ev_len >= 5) {
			struct vayu_bt_ext_adv_summary xsum;
			if (vayu_bt_ext_adv_parse(f->ev, f->ev_len, &xsum)) {
				g_le_airpods_reports += xsum.cnt_airpods;
				if (xsum.first_ctype >= 0 && g_le_apple_lines < BT_LE_APPLE_MAX) {
					g_le_apple_lines++;
					if (xsum.first_ctype == VAYU_BT_CONT_TYPE_AIRPODS && xsum.first_airpods_id != 0U) {
						printf("vayu-bt: airpods: ext 0x0d Continuity 0x07 (%s, model %#06x), "
						    "ext_rpt #%u (airpods=%u)\n",
						    vayu_bt_airpods_model_name(xsum.first_airpods_id),
						    (unsigned)xsum.first_airpods_id, (unsigned)g_le_ext_adv_reports,
						    (unsigned)g_le_airpods_reports);
					} else {
						printf("vayu-bt: le trace: ext 0x0d carries AD 0xFF 0x004C type %#04x (%s), "
						    "ext_rpt #%u (parsed=%u)\n", (unsigned)xsum.first_ctype,
						    bt_continuity_name(xsum.first_ctype), (unsigned)g_le_ext_adv_reports,
						    (unsigned)xsum.reports_parsed);
					}
				}
			}
		}
	}
}

/* A packet is complete: count it, and trace it or (after the 200th) summarise it. */
static void
bt_h4_done(struct bt_h4_way *way, bool tx)
{
	struct bt_h4_framer *f = &way->framer;
	uint32_t total = 1 + f->hdr_len + f->payload_len;

	f->in_packet = false;
	way->packets++;
	way->bytes += total;
	if (g_le_trace != 0 && tx && !way->synthetic && f->type == BT_H4_CMD) {
		bt_le_tx_event(f);
	}
	if ((g_le_trace != 0 || g_lelegacy_enabled || g_airpods_mode) && !tx && !way->synthetic &&
	    f->type == BT_H4_EVT) {
		bt_le_rx_event(f);
	}
	/*
	 * The sections that act on a packet (vayu_bt_ssp_fix, vayu_bt_a2dp) see it whole here, before
	 * the trace and before anything reaches the host: they add lines and, for a pairing answer,
	 * bytes on the way back to the controller. Both return at once when their argument is 0.
	 */
	bt_ssp_packet(way, tx);
	bt_audio_packet(way, tx);
	if (way->packets <= BT_H4_TRACE_PACKETS) {
		bt_h4_trace(way, tx);
	} else if ((way->packets - BT_H4_TRACE_PACKETS) % BT_H4_SUMMARY_EVERY == 0) {
		printf("vayu-bt: h4: packets > %u (%llu bytes) < %u (%llu bytes); strays > %u < %u; "
		    "in-band 0xfd %u, 0xfe %u, 0xfc %u\n",
		    g_h4_tx.packets, (unsigned long long)g_h4_tx.bytes,
		    g_h4_rx.packets, (unsigned long long)g_h4_rx.bytes,
		    g_h4_tx.strays, g_h4_rx.strays,
		    g_h4_ibs_count[0], g_h4_ibs_count[1], g_h4_ibs_count[2]);
	}
}

static void
bt_h4_start(struct bt_h4_way *way, uint8_t type)
{
	struct bt_h4_framer *f = &way->framer;

	f->in_packet = true;
	f->type = type;
	f->hdr_len = type == BT_H4_ACL ? 4 : (type == BT_H4_EVT ? 2 : 3);
	f->hdr_got = 0;
	f->payload_len = 0;
	f->payload_got = 0;
	f->first_len = 0;
	f->ev_len = 0;
	bt_h4_remember(f, type);
}

/* One byte inside a packet: the header first (the lengths live there), then its payload. */
static void
bt_h4_byte(struct bt_h4_way *way, bool tx, uint8_t byte)
{
	struct bt_h4_framer *f = &way->framer;

	bt_h4_remember(f, byte);
	if (f->hdr_got < f->hdr_len) {
		f->hdr[f->hdr_got++] = byte;
		if (f->hdr_got < f->hdr_len) {
			return;
		}
		switch (f->type) {
		case BT_H4_ACL:
			f->payload_len = bt_le16(f->hdr + 2);
			break;
		case BT_H4_EVT:
			f->payload_len = f->hdr[1];
			break;
		default:                /* command and SCO carry one length byte */
			f->payload_len = f->hdr[2];
			break;
		}
		if (f->payload_len != 0) {
			return;
		}
	} else if (++f->payload_got < f->payload_len) {
		return;
	}
	bt_h4_done(way, tx);
}

/*
 * TX: the bytes pass through unchanged; the framer is only for the trace. A byte that is not a
 * packet type at a boundary is still sent, but cannot start a packet: count it and go on. source
 * is "tty" or "kctl" and is remembered at the packet's first byte for the trace line.
 */
static void
bt_h4_tx_byte(uint8_t byte, const char *source)
{
	struct bt_h4_way *way = &g_h4_tx;

	if (!way->framer.in_packet) {
		way->source = source;
		switch (byte) {
		case BT_H4_CMD:
		case BT_H4_ACL:
		case BT_H4_SCO:
		case BT_H4_EVT:
			bt_h4_start(way, byte);
			return;
		default:
			way->strays++;
			if (way->strays_logged < BT_H4_STRAY_LOGGED) {
				way->strays_logged++;
				printf("vayu-bt: h4 tx: byte %#x is not a packet type at a packet "
				    "boundary\n", (unsigned)byte);
			}
			return;
		}
	}
	bt_h4_byte(way, true, byte);
}

static int
bt_h4_ibs_kind(uint8_t byte)
{
	switch (byte) {
	case BT_H4_WAKE_IND:
		return 0;
	case BT_H4_SLEEP_IND:
		return 1;
	case BT_H4_WAKE_ACK:
		return 2;
	default:
		return -1;
	}
}

/*
 * RX: true means the byte belongs to the tty/kctl client. At a packet boundary 0xfd/0xfe/0xfc are
 * the in-band sleep bytes: counted, the first 10 of each logged, never delivered, and 0xfd asks
 * for a 0xfc outside the tty lock. Any other byte that is not a packet type is dropped and
 * counted. Inside a packet every byte is data, even one that looks like 0xfd.
 */
static bool
bt_h4_rx_byte(uint8_t byte, bool *wake_ack)
{
	struct bt_h4_way *way = &g_h4_rx;
	int kind;

	if (!way->framer.in_packet) {
		kind = bt_h4_ibs_kind(byte);
		if (kind >= 0) {
			g_h4_ibs_count[kind]++;
			if (g_h4_ibs_logged[kind] < BT_H4_SLEEP_LOGGED) {
				g_h4_ibs_logged[kind]++;
				printf("vayu-bt: h4 rx: in-band sleep byte %#x (%s), not delivered\n",
				    (unsigned)byte, g_h4_ibs_name[kind]);
			}
			if (byte == BT_H4_WAKE_IND) {
				*wake_ack = true;
			}
			return false;
		}
		switch (byte) {
		case BT_H4_CMD:
		case BT_H4_ACL:
		case BT_H4_SCO:
		case BT_H4_EVT:
			bt_h4_start(way, byte);
			return true;
		default:
			way->strays++;
			if (way->strays_logged < BT_H4_STRAY_LOGGED) {
				way->strays_logged++;
				printf("vayu-bt: h4 rx: unexpected byte %#x at a packet boundary\n",
				    (unsigned)byte);
			}
			return false;
		}
	}
	bt_h4_byte(way, false, byte);
	return true;
}

/*
 * vayu_bt_randaddr: the controller's answer to our 0x2005 is 04 0e 04 <n> 05 20 <status>. While
 * one is outstanding, an event that starts at a packet boundary is held until it either differs
 * from that prefix (then it goes to the host unchanged) or is complete (then it is replaced by
 * the 0xfd48 answer). At most 7 bytes are held, so out[] grows by at most 1 + the held bytes.
 */
static uint32_t
bt_randaddr_answer_fd48(uint8_t real_status, uint8_t *out, uint32_t kept)
{
	uint8_t status = real_status, nparams = 0;

	if (real_status == 0 && g_randaddr_mode == 1) {
		status = 0x01;          /* as the bt9 rule: multi-adv unavailable, no parser assert */
	} else if (real_status == 0) {
		nparams = 1;            /* mode 2: instance 0 for _BCM_CreateMultiAdvInstParser */
	}
	printf("vayu-bt: randaddr: fd48 -> 0x2005 %02x:%02x:%02x:%02x:%02x:%02x status %#x (real); "
	    "0xfd48 answered with status %#x%s\n",
	    g_randaddr_addr[5], g_randaddr_addr[4], g_randaddr_addr[3], g_randaddr_addr[2],
	    g_randaddr_addr[1], g_randaddr_addr[0], (unsigned)real_status, (unsigned)status,
	    nparams != 0 ? " + instance 0" : "");
	out[kept++] = BT_H4_EVT;
	out[kept++] = 0x0e;
	out[kept++] = (uint8_t)(4 + nparams);
	out[kept++] = 1;
	out[kept++] = 0x48;
	out[kept++] = 0xfd;
	out[kept++] = status;
	if (nparams != 0) {
		out[kept++] = 0;
	}
	g_randaddr_pending = false;
	if (g_adv_bridge_mode != 0 && g_adv_bridge.resume_adv_after_rand) {
		uint8_t resume_buf[32];
		uint32_t resume_len = 0;
		if (vayu_bt_adv_bridge_after_randaddr(&g_adv_bridge, real_status,
		    resume_buf, &resume_len, sizeof(resume_buf)) && resume_len != 0) {
			(void)bt_tx_quiet(resume_buf, resume_len);
			g_ble_adv_on = g_adv_bridge.hw_adv_on;
			if (g_adv_bridge_logs < 64) {
				g_adv_bridge_logs++;
				printf("vayu-bt: adv_bridge: resumed adv after 0x2005 status %#x (%uB -> adv=%u)\n",
				    (unsigned)real_status, (unsigned)resume_len, g_adv_bridge.hw_adv_on ? 1u : 0u);
			}
		}
	}
	return kept;
}

static uint32_t
bt_randaddr_rx_byte(uint8_t byte, bool boundary, uint8_t *out, uint32_t kept)
{
	static const uint8_t prefix[7] = { 0x04, 0x0e, 0x04, 0x00, 0x05, 0x20, 0x00 };

	if (g_randaddr_held == 0) {
		if (!g_randaddr_pending || !boundary || byte != BT_H4_EVT) {
			out[kept++] = byte;
			return kept;
		}
	}
	g_randaddr_hold[g_randaddr_held++] = byte;
	if (g_randaddr_held <= 6 && g_randaddr_held != 4 &&
	    g_randaddr_hold[g_randaddr_held - 1] != prefix[g_randaddr_held - 1]) {
		memcpy(out + kept, g_randaddr_hold, g_randaddr_held);
		kept += g_randaddr_held;
		g_randaddr_held = 0;
		return kept;
	}
	if (g_randaddr_held == 7) {
		g_randaddr_held = 0;
		kept = bt_randaddr_answer_fd48(byte, out, kept);
	}
	return kept;
}

/* The caller delivers what this returns: the bytes that belong to the tty/kctl client, unchanged. */
static uint32_t
bt_h4_rx_feed(const uint8_t *bytes, uint32_t count, uint8_t *out, bool *wake_ack)
{
	uint32_t kept = 0;

	for (uint32_t i = 0; i < count; i++) {
		bool boundary = !g_h4_rx.framer.in_packet;

		/*
		 * A client that has just connected or opened the tty starts its own H4 parser at
		 * this byte, but the controller's stream does not start here: the framer may be in
		 * the middle of a packet (the field: the first reads of every new bluetoothd are
		 * "discarding ACL packet ... Numbytes 48x" with a handle nobody opened). Parse the
		 * rest of that packet but do not hand it over: the next packet begins at the next
		 * boundary, and the client's parser starts where the controller's does.
		 */
		if (g_rx_fresh_start) {
			(void)bt_h4_rx_byte(bytes[i], wake_ack);
			if (!g_h4_rx.framer.in_packet) {
				g_rx_fresh_start = false;
			}
			continue;
		}
		if (bt_h4_rx_byte(bytes[i], wake_ack)) {
			if (g_randaddr_pending || g_randaddr_held != 0) {
				kept = bt_randaddr_rx_byte(bytes[i], boundary, out, kept);
			} else {
				out[kept++] = bytes[i];
			}
		}
	}
	if (g_adv_bridge_mode >= 2) { /* F47_02_AIRDROP_BLE_TX: framed H4 RX filter */
		uint8_t f47_evts = 0;
		uint8_t f47_filtered[BT_TTY_IO_SIZE + 8];
		kept = (uint32_t)vayu_f47_rx_filter(&g_f47_bridge, out, kept,
		    f47_filtered, sizeof(f47_filtered), &f47_evts);
		memcpy(out, f47_filtered, kept);
		g_ble_adv_on = g_f47_bridge.hw_adv_on;
		if (f47_evts != 0 && (g_adv_bridge_mode >= 3 || g_f47_bridge.last_cc_status != 0) && g_f47_logs < 64) {
			g_f47_logs++;
			printf("vayu-bt: f47_ble: controller CC %#06x status %#x (real, hidden; adv=%u ok=%u err=%u)\n",
			    (unsigned)g_f47_bridge.last_cc_opcode, (unsigned)g_f47_bridge.last_cc_status,
			    g_f47_bridge.hw_adv_on ? 1u : 0u, (unsigned)g_f47_bridge.rx_cc_ok,
			    (unsigned)g_f47_bridge.rx_cc_err);
		}
	} else if (g_adv_bridge_mode != 0) { /* f40 N06: always run framed H4 RX filter to keep packet boundaries locked */
		uint8_t ab_evts = 0;
		uint8_t ab_filtered[BT_TTY_IO_SIZE + 8];
		kept = (uint32_t)vayu_bt_adv_bridge_rx_filter(&g_adv_bridge, out, kept,
		    ab_filtered, sizeof(ab_filtered), &ab_evts);
		memcpy(out, ab_filtered, kept);
		g_ble_adv_on = g_adv_bridge.hw_adv_on;
		if (ab_evts != 0 && g_adv_bridge_logs < 64) {
			g_adv_bridge_logs++;
			printf("vayu-bt: adv_bridge: controller CC %#06x status %#x (real, hidden; adv=%u ok=%u err=%u)\n",
			    (unsigned)g_adv_bridge.last_cc_opcode, (unsigned)g_adv_bridge.last_cc_status,
			    g_adv_bridge.hw_adv_on ? 1u : 0u, (unsigned)g_adv_bridge.rx_cc_ok,
			    (unsigned)g_adv_bridge.rx_cc_err);
		}
	}
	if (g_leinit_rx.active) {
		uint8_t events = 0, scan_status = 0, random_status = 0;
		uint8_t filtered[BT_TTY_IO_SIZE + 8];

		/* Filter the stream accepted by the H4/IBS parser, not the raw UART
		 * bytes (which may include sleep/stray bytes or payload coincidences). */
		kept = vayu_bt_leinit_rx_filter(&g_leinit_rx, out, kept, filtered,
		    sizeof(filtered), &events, &scan_status, &random_status);
		memcpy(out, filtered, kept);
		if (g_leinit_rx.expired) {
			printf("vayu-bt: leinit: injected replies incomplete (seen %#x); stopped waiting\n",
			    g_leinit_rx.seen);
			g_leinit_rx.expired = false;
		}
		if (events & VAYU_BT_LEINIT_RX_SCAN_COMPLETE) {
			printf("vayu-bt: leinit: controller's Scan Enable(0) status %#x (hidden from bluetoothd)\n",
			    scan_status);
		}
		if (events & VAYU_BT_LEINIT_RX_RANDOM_COMPLETE) {
			printf("vayu-bt: leinit: controller's Set Random Address status %#x (hidden from bluetoothd)\n",
			    random_status);
		}
	}
	return kept;
}

/* ---- the vendor-specific command shim (vayu_bt_vsc) ------------------------------------------- */

#define BT_VSC_PASS             0               /* send the packet to the controller */
#define BT_VSC_CC               1               /* answer with a synthetic Command Complete */
#define BT_VSC_CS               2               /* answer with a synthetic Command Status */
#define BT_VSC_ANSWERED         3               /* bt_vsc_tx_filter: not sent, event queued */
#define BT_VSC_OGF              0x3f            /* vendor-specific OGF: opcode >> 10 */
#define BT_VSC_MAX              2048            /* the outbound reassembly buffer */
#define BT_VSC_MAX_PARAMS       251             /* 255 minus num, opcode and status in a CC */
#define BT_VSC_LOG_EVERY        50              /* one summary per this many vendor commands */
#define BT_VSC_OUT_SIZE         (BT_TTY_IO_SIZE + BT_VSC_MAX)

struct bt_vsc_rule {
	uint16_t opcode;                /* full 16-bit opcode, e.g. 0xfc18 */
	uint8_t action;                 /* BT_VSC_PASS, BT_VSC_CC, BT_VSC_CS */
	uint8_t status;                 /* the status byte to report (0 success, 1 unknown, ...) */
	uint8_t nparams;                /* bytes after the status in a CC, from params[] */
	const uint8_t *params;
	uint8_t subop;                  /* first payload byte, when has_subop */
	bool has_subop;                 /* one opcode can carry many sub-commands (0xfce2 does) */
	bool opt_in;                    /* has_subop rule: off until vayu_bt_vsc_olympic asks for it */
};

/* vayu_bt_vsc_cal: the body of the 0xfd1b answer; 0 leaves the old empty CC in place. */
#define BT_VSC_CAL_DEFAULT      8
static uint8_t g_cal_zeros[BT_VSC_MAX_PARAMS];
/* the body of the 0xfce2/0x0d (BD_VSC_OLYMPIC_READ_PROFILING_STATS) answer: four u16 */
static uint8_t g_prof_zeros[8];

static struct bt_vsc_rule bt_vsc_rules[] = {
	/*
	 * Filled in from the bt7 trace. The all-zero entry is only a placeholder until then: its
	 * opcode has OGF 0, and the filter looks only at OGF 0x3f, so it can never match.
	 */
	{ .opcode = 0x0000, .action = BT_VSC_PASS, .status = 0, .nparams = 0, .params = NULL },
	/*
	 * Run 150523 (bt7c): bluetoothd's init chain aborts (reason 108 = 0x6c) right after 0x0c31,
	 * because its next stage, 0x0c5b Write_Default_Erroneous_Data_Reporting, is gated on
	 * Supported_Commands octet 18 bit 3, which the Qualcomm controller leaves clear (decompile:
	 * FUN_10010b970 -> FUN_10010c8c4 returns 0x274 unsent; an Unknown Command answer aborts too).
	 * bt_sc_rewrite() sets that bit in the 0x1002 answer and this rule answers 0x0c5b itself.
	 * A standard (non-vendor) opcode is only ever acted on when it is listed here.
	 */
	{ .opcode = 0x0c5b, .action = BT_VSC_CC, .status = 0, .nparams = 0, .params = NULL },
	/*
	 * Run 231946 (combo3d, vsc=2): bluetoothd asserted at bcm_vsc.c:642 in its create-multi-adv
	 * reply parser (decompile: FUN_100126250, _BCM_CreateMultiAdvInstParser, sent as opcode 0x148 =
	 * 0xfd48 by FUN_10012d970). With status 0 it needs >= 1 payload byte (our empty CC asserts);
	 * with a non-zero status it skips the stream and calls back with 0xff. Run 205056 (vsc=1) shows
	 * the real Qualcomm answer to 0xfd48 is status 0x01 and bluetoothd did not assert on it: answer
	 * that, so multi-adv is simply unavailable. Mode 2's catch-all (status 0, no params) still
	 * covers every vendor command not listed here.
	 */
	{ .opcode = 0xfd48, .action = BT_VSC_CC, .status = 0x01, .nparams = 0, .params = NULL },
	/*
	 * 0xfd1b is BD_VSC_FACTORY_CAL_READ_TABLE (run 172358, merge21 after the BlueTool root
	 * fix: 01 1b fd 01 51 = read table 0x51). bluetoothd sends it right after 0xfd47 and
	 * waits 15 s, then "Invalid data size 0 (status=65535)", VSCommandStall and reason 3602.
	 * The cause is the empty body of mode 2's catch-all: Apple's byte-stream wrapper (16.5,
	 * the dispatcher that logs "Invalid data size %d": size = length - position, cmp #1 at
	 * 0x100125fa8, callback called at 0x1001260f8 only when size > 1) never calls the
	 * calibration callback for zero or one data bytes, so the command stays pending. A body
	 * of vayu_bt_vsc_cal zero bytes (default 8) is handed to that callback and the command
	 * completes; the table is zeros, which is wrong calibration data but not a stall.
	 */
	{ .opcode = 0xfd1b, .action = BT_VSC_CC, .status = 0, .nparams = BT_VSC_CAL_DEFAULT,
	    .params = g_cal_zeros },
	/*
	 * 0xfce9 is the LE_META family (one opcode, the sub-opcode is the first payload byte:
	 * 0x01 = BD_VSC_LE_META_ENA_FEATURES, 0x05 ADV_PCF_FEATURE_SEL, 0x07 ADD_ADV_MATCHING_RULE,
	 * 0x1e ADV_PCF_SERVICE_UUID, 0x32, 0x35, ...).  It needs a Command Complete with the status
	 * and NOTHING else.  bluetoothd 16.5 registers a sub-opcode filter for exactly this opcode
	 * (_BCM_SubOpcodeChecker, bcm_vsc.c, 0x1001261bc): if the reply body is non-empty it reads
	 * its first byte and compares it with the sub-opcode the command was registered under; a
	 * mismatch throws the answer away, the command is never completed and the 15 s wait ends in
	 * "timedout waiting for controller" + VSCommandStall + reason 3602.  An empty body skips the
	 * check (size <= position -> accept) and the status-only parser 0x100123340 completes it.
	 * Run G-K18-R21 (k19), 06:23:22.322: CC status 0 with 0 params -> "BD_VSC_LE_META_ENA_FEATURES
	 * completed with status 0" 3 ms later; run 072140 (k20), 07:22:30.321: CC status 0 with 8 zero
	 * params -> 15 s timeout at 07:22:45.322 and bluetoothd restarts, 13 times.  So this rule
	 * always answers with the status alone and vayu_bt_vsc_fill does not apply to it.
	 */
	{ .opcode = 0xfce9, .action = BT_VSC_CC, .status = 0, .nparams = 0, .params = NULL },
	/*
	 * 0xfce2/0x0d is BD_VSC_OLYMPIC_READ_PROFILING_STATS (kCBMsgIdLocalDeviceReadPowerProfile-
	 * StatisticsMsg -> _BCM_OlympicReadProfilingStats, bcm_vsc.c 0x100128004: payload 0d 00 00 00
	 * <flag>, ocf 0xe2).  Its reply parser, _BCM_ProfilingStatsEventParser at 0x1001238e0, reads
	 * FOUR u16 -- transmitting, receiving, sleep, others -- and asserts
	 * ByteStream_NumReadBytesAvail(*pBs) >= 2 before each of the four reads (bcm_vsc.c:138-141).
	 * The empty catch-all body of k19 aborted bluetoothd there; eight zero bytes satisfy all four
	 * checks and the call back reports 0/0/0/0.  Run 062247: "Sending: BD_VSC_OLYMPIC_READ_
	 * PROFILING_STATS" then "AssertFail bcm_vsc.c:138" 3 ms later (SIGABRT every ~32.5 s).
	 * Unlike the 0x15 test below this rule is always on: it is a known length, not an experiment.
	 */
	{ .opcode = 0xfce2, .action = BT_VSC_CC, .status = 0, .nparams = sizeof(g_prof_zeros),
	    .params = g_prof_zeros, .subop = 0x0d, .has_subop = 1 },
	/*
	 * 0xfce2 is one opcode for every Olympic sub-command; the sub-opcode is the first payload
	 * byte.  bt8 run 205056 shows bluetoothd sending three of them: 0x0b and 0x1c (handled, the
	 * caller does not wait) and 0x15 = BD_VSC_OLYMPIC_ANTENNA_PREF_B, which it waits 15 s for
	 * (log: "Sending: BD_VSC_OLYMPIC_ANTENNA_PREF_B" then "Invalid data size 0 (status=65535)"
	 * then "timedout waiting for controller" then reason=3602).
	 *
	 * The chip's own answer is a Command Complete status 0x01 with no parameters, and bluetoothd
	 * still times out on it: its VSC reply wrapper needs a non-empty body of a length this
	 * experiment does not know.  So this rule is OFF unless vayu_bt_vsc_olympic=N (N = number of
	 * zero bytes, 1..8) asks for it, and the answer is N zero bytes with status 0 -- a test of
	 * "the caller only wanted a success with data", not a known-good protocol answer.  With N
	 * unset (0) bt_vsc_find() never returns this entry, so the rule is as good as absent; it is
	 * here so that the experiment is one boot-arg away instead of another kernel build.
	 */
	{ .opcode = 0xfce2, .action = BT_VSC_CC, .status = 0, .nparams = 0, .params = NULL,
	    .subop = 0x15, .has_subop = 1, .opt_in = 1 },
	/*
	 * 0xfce2/0x36 is BT_VSC_OLYMPIC_SET_RETAIN_LE_SCAN_DUPLICATES_ON_START (payload 36 00 00 00 <flag>).
	 * The catch-all's empty Command Complete does not complete it: bluetoothd stalls 15 s
	 * (VSCommandStall), disconnects kctl, and exits(1) repeatedly. Answering with 16 zero bytes
	 * satisfies bluetoothd 16.5's byte-stream callback. Off unless vayu_bt_vsc_dup=N (or defaulted to
	 * 16 when vayu_bt_a2dp=1 / vayu_bt_sco_mic=1 is active).
	 */
	{ .opcode = 0xfce2, .action = BT_VSC_CC, .status = 0, .nparams = 0, .params = NULL,
	    .subop = 0x36, .has_subop = 1, .opt_in = 1 },
};

#define BT_VSC_RULE_COUNT       (sizeof(bt_vsc_rules) / sizeof(bt_vsc_rules[0]))

static uint32_t g_vsc_mode;             /* vayu_bt_vsc: 0 off, 1 table, 2 answer every VSC */
static uint32_t g_vsc_seen, g_vsc_passed, g_vsc_answered;
static uint32_t g_vsc_logged;           /* per-command vsc lines printed so far */
static uint8_t g_olympic_bytes;         /* vayu_bt_vsc_olympic: zero bytes in the 0x15 answer, 0 = rule off */
static uint8_t g_olympic_zeros[8];      /* the answer's body while g_olympic_bytes is set */
static uint8_t g_olympic_all_bytes;     /* vayu_bt_vsc_olympic_all: echoed sub-command + zeros, 0 = off */
static uint8_t g_dup_bytes;             /* vayu_bt_vsc_dup: zero bytes in the 0xfce2/0x36 answer, 0 = rule off */
static uint8_t g_dup_zeros[16];
/*
 * vayu_bt_vsc_fill=N: the body of mode 2's catch-all answer, N zero bytes (0 = the old empty body).
 * Run 062247: bluetoothd asks for kCBMsgIdLocalDeviceReadPowerProfileStatisticsMsg, sends
 * BD_VSC_OLYMPIC_READ_PROFILING_STATS and aborts in bcm_vsc.c:138 on
 * ByteStream_NumReadBytesAvail(*pBs) >= 2: the catch-all's Command Complete carried a status and
 * no data at all. That command is 0xfce2/0x0d and now has its own always-on rule (8 bytes), so the
 * catch-all does not have to carry a body for it. k20 answered EVERY unlisted vendor command with
 * 8 zeros and broke 0xfce9 (LE_META): its reply body must stay empty, otherwise bluetoothd's
 * sub-opcode filter rejects the answer (see the 0xfce9 rule above) and the command stalls 15 s.
 * The default is therefore 0, the k19/k18 behaviour that completed every command but the two the
 * table now handles. N (1..8) is still the experiment's knob for an unlisted opcode.
 */
#define BT_VSC_FILL_DEFAULT     0
static uint8_t g_vsc_fill = BT_VSC_FILL_DEFAULT;  /* vayu_bt_vsc_fill: zero bytes in the catch-all answer */
static uint8_t g_vsc_zeros[8];
static uint8_t g_cal_bytes = BT_VSC_CAL_DEFAULT;  /* vayu_bt_vsc_cal: body length of the 0xfd1b answer */
static bool g_bt_trace;                 /* vayu_bt_trace=1: every per-command vsc line, no cap */
#define BT_VSC_LOG_FIRST        64      /* without vayu_bt_trace: the first 64 decisions, then summaries only */

/*
 * The shim's per-command lines are on a hot path: bluetoothd restarts and resends dozens of vendor
 * commands per session, and each printed line costs loader-log ring space. Without vayu_bt_trace=1
 * only the first BT_VSC_LOG_FIRST decisions are printed; the summary every BT_VSC_LOG_EVERY stays.
 */
static bool
bt_vsc_verbose(void)
{
	if (g_bt_trace) {
		return true;
	}
	if (g_vsc_logged < BT_VSC_LOG_FIRST) {
		g_vsc_logged++;
		if (g_vsc_logged == BT_VSC_LOG_FIRST) {
			printf("vayu-bt: vsc: %u per-command lines printed; only summaries from now on (vayu_bt_trace=1 for all)\n",
			    (unsigned)BT_VSC_LOG_FIRST);
		}
		return true;
	}
	return false;
}
static bool g_vsc_oversize_logged;

/* Flush the "to UART" buffer: the io thread is the only caller. */
static void
bt_vsc_tx_flush(const uint8_t *bytes, uint32_t *count)
{
	if (*count == 0) {
		return;
	}
	if (!bt_tx_quiet(bytes, *count)) {
		printf("vayu-bt: vsc: %u bytes for the UART were not sent\n", (unsigned)*count);
	}
	*count = 0;
}

/* Append to the "to UART" buffer, flushing it first if the next piece would not fit. */
static void
bt_vsc_tx_emit(uint8_t *out, uint32_t *out_len, const uint8_t *bytes, uint32_t count)
{
	if (*out_len + count > BT_VSC_OUT_SIZE) {
		bt_vsc_tx_flush(out, out_len);
	}
	if (count > BT_VSC_OUT_SIZE) {
		/*
		 * A piece larger than the whole buffer cannot come from the io thread's 256-byte
		 * reads; send it rather than lose it.
		 */
		(void)bt_tx_quiet(bytes, count);
		return;
	}
	memcpy(out + *out_len, bytes, count);
	*out_len += count;
}

/*
 * A synthetic answer takes the same track as a controller event: bt_h4_trace() prints it as
 * "h4 < evt ... (synthetic)". A throw-away framer is used so g_h4_rx's packet, if the controller
 * stopped in the middle of one, is not disturbed.
 */
static void
bt_vsc_trace_synthetic(const uint8_t *event, uint32_t count)
{
	struct bt_h4_way way;

	if (count < 2 || event[0] != BT_H4_EVT) {
		return;
	}
	bzero(&way, sizeof(way));
	way.synthetic = true;
	bt_h4_start(&way, event[0]);
	for (uint32_t i = 1; i < count; i++) {
		bt_h4_byte(&way, false, event[i]);
	}
}

/* payload is pkt+4 (after type, opcode and length); a sub-opcode rule needs its first byte. */
static const struct bt_vsc_rule *
bt_vsc_find(uint16_t opcode, const uint8_t *payload, uint32_t payload_len)
{
	for (uint32_t i = 0; i < BT_VSC_RULE_COUNT; i++) {
		const struct bt_vsc_rule *rule = &bt_vsc_rules[i];

		if (rule->opcode != opcode) {
			continue;
		}
		if (!rule->has_subop) {
			return rule;
		}
		/* a sub-opcode rule matches only its own sub-opcode, so it never shadows a plain one */
		if (payload_len < 1 || payload[0] != rule->subop) {
			continue;
		}
		/* opt-in rules (0x15 and 0x36) stay off until their own knob is set */
		if (rule->opt_in && (rule->subop == 0x36 ? g_dup_bytes == 0 : g_olympic_bytes == 0)) {
			continue;
		}
		return rule;
	}
	return NULL;
}

#define BT_INJECT_SIZE          512             /* the answers waiting for a packet boundary */
#define BT_INJECT_STALL_US      100000          /* 100 ms: a packet that stopped mid-way holds nothing */

static uint8_t g_inject[BT_INJECT_SIZE];
static uint32_t g_inject_len;
static uint64_t g_inject_since_us;
static uint32_t g_inject_waiting;       /* calls that found the framer inside a packet */
static uint32_t g_inject_forced;        /* answers let out inside a packet (the stall above) */

static void bt_inject_flush(bool force);

/*
 * Synthetic answers -- vayu_bt_vsc's Command Completes and the 0xfd48 timeout answer -- are bytes
 * the controller never sent. bluetoothd reads the kctl socket as one H4 byte stream with one
 * parser; an answer put between two bytes of a real packet shifts that parser by the answer's
 * length and it does not find its place again. The field shows it: "invalid dataType 1" (0x01 is
 * num_hci_command_packets in 04 0e 04 01 ...), then "unknown packet type", then
 * OI_HCIIfc_DeviceHasBeenReset and reason=631 (d12b:18044-18253). So an answer is kept here until
 * the framer is between packets, where the controller's own packets also begin. bt_vsc_answer()
 * and bt_randaddr_poll() both run in the io thread, which is also the only reader of the buffer:
 * no lock is needed.
 */
static void
bt_inject_put(const uint8_t *bytes, uint32_t count)
{
	if (count == 0) {
		return;
	}
	if (count > sizeof(g_inject)) {
		bt_inject_flush(true);
		bt_deliver_to_host(bytes, count);
		return;
	}
	if (g_inject_len + count > sizeof(g_inject)) {
		bt_inject_flush(!bt_ble_fix_enabled());
		if (g_inject_len + count > sizeof(g_inject)) {
			g_inject_dropped += count;
			return;
		}
	}
	memcpy(g_inject + g_inject_len, bytes, count);
	if (g_inject_len == 0) {
		g_inject_since_us = bt_now_us();
	}
	g_inject_len += count;
}

/* force: the packet in flight has not moved for BT_INJECT_STALL_US; let the answers out anyway. */
static void
bt_inject_flush(bool force)
{
	uint32_t count = g_inject_len;

	if (count == 0) {
		return;
	}
	if (g_h4_rx.framer.in_packet && (!force || bt_ble_fix_enabled())) {
		g_inject_waiting++;
		if (g_inject_waiting == 1 || g_inject_waiting % 1000 == 0) {
			printf("vayu-bt: inject: the answers wait for a packet boundary (the "
			    "controller's packet is not complete; %u time(s) so far)\n",
			    (unsigned)g_inject_waiting);
		}
		return;
	}
	g_inject_len = 0;
	if (g_h4_rx.framer.in_packet) {
		g_inject_forced++;
		if (g_inject_forced == 1 || g_inject_forced % 10 == 0) {
			printf("vayu-bt: inject: %u answer(s) go out inside a packet: it has not moved "
			    "for %u ms\n", (unsigned)g_inject_forced,
			    (unsigned)(BT_INJECT_STALL_US / 1000));
		}
	}
	bt_deliver_to_host(g_inject, count);
}

/*
 * Build and enqueue one synthetic answer. A Command Complete is
 * 04 0e <4+nparams> 01 <op lo> <op hi> <status> <params...>: the length counts the one
 * num_hci_command_packets byte, the two opcode bytes and the status. A Command Status is
 * 04 0f 04 <status> 01 <op lo> <op hi>.
 */
static void
bt_vsc_answer(uint16_t opcode, uint8_t action, uint8_t status, uint8_t nparams,
    const uint8_t *params)
{
	uint8_t event[8 + BT_VSC_MAX_PARAMS];
	uint32_t count;
	bool verbose = bt_vsc_verbose();

	if (action == BT_VSC_CS) {
		event[0] = BT_H4_EVT;
		event[1] = 0x0f;                /* Command Status, HCI 4.1 7.7.15 */
		event[2] = 4;
		event[3] = status;
		event[4] = 1;                   /* num_hci_command_packets */
		event[5] = (uint8_t)(opcode & 0xff);
		event[6] = (uint8_t)(opcode >> 8);
		count = 7;
		if (verbose) printf("vayu-bt: vsc: opcode %#06x answered (CS status %#x)\n",
		    (unsigned)opcode, (unsigned)status);
	} else {
		if (nparams > BT_VSC_MAX_PARAMS) {
			printf("vayu-bt: vsc: opcode %#06x: %u params do not fit a CC, only %u used\n",
			    (unsigned)opcode, (unsigned)nparams, (unsigned)BT_VSC_MAX_PARAMS);
			nparams = BT_VSC_MAX_PARAMS;
		}
		if (nparams != 0 && params == NULL) {
			printf("vayu-bt: vsc: opcode %#06x: rule says %u params but has no array\n",
			    (unsigned)opcode, (unsigned)nparams);
			nparams = 0;
		}
		event[0] = BT_H4_EVT;
		event[1] = 0x0e;                /* Command Complete, 7.7.14 */
		event[2] = (uint8_t)(4 + nparams);
		event[3] = 1;                   /* num_hci_command_packets */
		event[4] = (uint8_t)(opcode & 0xff);
		event[5] = (uint8_t)(opcode >> 8);
		event[6] = status;
		if (nparams != 0) {
			memcpy(event + 7, params, nparams);
		}
		count = 7 + nparams;
		if (verbose) printf("vayu-bt: vsc: opcode %#06x answered (CC status %#x, %u params)\n",
		    (unsigned)opcode, (unsigned)status, (unsigned)nparams);
	}
	if (verbose) {
		bt_vsc_trace_synthetic(event, count);   /* a throw-away framer: not bounded by the 200-packet trace cap */
	}
	bt_inject_put(event, count);
}

/*
 * Called once for each complete H4 packet the io thread reassembles, before anything reaches
 * bt_tx_quiet(). Only a command with OGF 0x3f is considered; every other packet, and every
 * command outside OGF 0x3f, is PASS. In mode 1 an opcode that is not in the table is PASS, so the
 * controller's own answer is traced; in mode 2 it is a Command Complete status 0 with no
 * parameters.
 */
static int
bt_vsc_tx_filter(const uint8_t *pkt, uint32_t len)
{
	const struct bt_vsc_rule *rule;
	uint16_t opcode;
	uint8_t action, status = 0, nparams = 0;
	const uint8_t *params = NULL;
	uint8_t olympic[8] = { 0 };

	/*
	 * vayu_bt_leanswer=1: the controller refuses 0x2007 and 0x200b with Command
	 * Disallowed (0x0c) even after a real Set Random Address, and bluetoothd
	 * restarts with reason 712.  Answer those two commands locally so the stack
	 * can leave the loop.  This is a workaround, not a claim that LE scan works:
	 * the original commands and the controller's answers are still logged.
	 */
	if (g_leanswer_enabled && len >= 4 && pkt[0] == BT_H4_CMD) {
		uint16_t le_opcode = bt_le16(pkt + 1);

		if (le_opcode == 0x2007 || le_opcode == 0x200b || le_opcode == 0x200c) {
			static const uint8_t zero;

			printf("vayu-bt: leanswer: %#06x answered locally, status 0 "
			    "(the controller refused it; see the h4 trace above)\n",
			    (unsigned)le_opcode);
			bt_vsc_answer(le_opcode, BT_VSC_CC, 0,
			    le_opcode == 0x2007 ? 1 : 0, &zero);
			return BT_VSC_ANSWERED;
		}
	}

	if (bt_ble_fix_enabled() && len >= 4 && pkt[0] == BT_H4_CMD) {
		uint16_t ble_opcode = bt_le16(pkt + 1);
		if (ble_opcode == 0x0c03) {
			g_ble_scan_on = false;
			g_ble_adv_on = false;
			g_ble_rand_set = false;
		} else if (ble_opcode == 0xfce9 || bt_ble_fix_ext_opcode(ble_opcode)) {
			bt_vsc_answer(ble_opcode, BT_VSC_CC, BT_VSC_UNKNOWN, 0, NULL);
			if (ble_opcode == 0xfce9) g_ble_fce9_refused++;
			else g_ble_ext_refused++;
			if (g_ble_fce9_refused + g_ble_ext_refused == 1 ||
			    (g_ble_fce9_refused + g_ble_ext_refused) % 8 == 0) {
				printf("vayu-bt: ble_fix: %#06x refused (0x01): forcing legacy LE path\n",
				    (unsigned)ble_opcode);
			}
			return BT_VSC_ANSWERED;
		} else if (ble_opcode == 0x2005 && len >= 10) {
			g_ble_rand_set = true;
		} else if (ble_opcode == 0xfd48 && len >= 11 && pkt[4] == 0x01) {
			g_ble_rand_set = true;
		} else if (ble_opcode == 0x200c && len >= 5) {
			g_ble_scan_on = (pkt[4] & 0x01) != 0;
		} else if (ble_opcode == 0x200a && len >= 5) {
			g_ble_adv_on = pkt[4] != 0;
		}
	}

	if (len < 4 || pkt[0] != BT_H4_CMD) {
		return BT_VSC_PASS;
	}
	opcode = bt_le16(pkt + 1);
	if (g_vsc_mode == 0 && !(opcode == 0xfce2 && len >= 5 && g_olympic_all_bytes != 0)) {
		return BT_VSC_PASS;
	}
	rule = bt_vsc_find(opcode, pkt + 4, len - 4);
	if ((opcode >> 10) != BT_VSC_OGF) {
		/* a standard command: acted on only when the table lists it with an answer */
		if (rule == NULL || (rule->action != BT_VSC_CC && rule->action != BT_VSC_CS) || opcode == 0) {
			return BT_VSC_PASS;
		}
		/* (bt_vsc_answer() prints the answer line under the same cap) */
		bt_vsc_answer(opcode, rule->action, rule->status, rule->nparams, rule->params);
		return BT_VSC_ANSWERED;
	}

	g_vsc_seen++;
	if (g_vsc_truth >= 2 && opcode == 0xfce9) {
		/*
		 * BD_VSC_LE_META_* is Broadcom's advertising offload (ADV_PCF: the controller composes
		 * and filters advertisements itself).  This part has none, so with truth=2 the answer
		 * says so instead of claiming it: a host told "yes" never looks for another way.
		 */
		bt_vsc_answer(opcode, BT_VSC_CC, BT_VSC_UNKNOWN, 0, NULL);
		return BT_VSC_ANSWERED;
	}
	if (opcode == 0xfce2 && len >= 5 && g_olympic_all_bytes != 0 && (rule == NULL || rule->opt_in)) {
		/* vayu_bt_vsc_olympic_all=N: the sub-command echoed, then zeros (an always-on rule keeps its own answer) */
		olympic[0] = pkt[4];
		action = BT_VSC_CC;
		nparams = g_olympic_all_bytes;
		params = olympic;
	} else if (rule != NULL) {
		action = rule->action;
		status = rule->status;
		nparams = rule->nparams;
		params = rule->params;
		if (rule->opcode == 0xfd1b) {
			/* vayu_bt_vsc_cal: 0 restores the old empty catch-all answer */
			nparams = g_cal_bytes;
		}
		if (rule->has_subop && rule->opt_in && rule->subop == 0x36) {
			/* vayu_bt_vsc_dup=N (bt_vsc_find() returns this rule only when N != 0) */
			nparams = g_dup_bytes;
			params = g_dup_zeros;
		} else if (rule->has_subop && rule->opt_in && g_olympic_bytes != 0) {
			/* vayu_bt_vsc_olympic=N: N zero bytes, the length still being the open question */
			nparams = g_olympic_bytes;
			params = g_olympic_zeros;
		}
	} else if (g_vsc_mode == 2) {
		action = BT_VSC_CC;
		/*
		 * vayu_bt_vsc_truth=1: the honest answer for an opcode this part does not know is
		 * 0x01 (Unknown HCI Command), which is what the controller itself would say.  Either
		 * way the command still does not reach the chip -- but a 0 tells bluetoothd an offload
		 * exists that does not, and that is what keeps it from taking any standard-HCI path
		 * for AirDrop's advertising.
		 */
		status = g_vsc_truth != 0 ? BT_VSC_UNKNOWN : 0;
		nparams = g_vsc_truth != 0 ? 0 : g_vsc_fill;
		params = g_vsc_zeros;
	} else {
		action = BT_VSC_PASS;
	}
	if (action != BT_VSC_CC && action != BT_VSC_CS) {
		action = BT_VSC_PASS;
	}

	if (action == BT_VSC_PASS) {
		g_vsc_passed++;
		if (bt_vsc_verbose()) {
			printf("vayu-bt: vsc: opcode %#06x passed to the chip\n", (unsigned)opcode);
		}
	} else {
		g_vsc_answered++;
		bt_vsc_answer(opcode, action, status, nparams, params);
	}

	if (g_vsc_seen % BT_VSC_LOG_EVERY == 0) {
		printf("vayu-bt: vsc: %u vendor commands: %u passed, %u answered\n",
		    (unsigned)g_vsc_seen, (unsigned)g_vsc_passed, (unsigned)g_vsc_answered);
	}
	return action == BT_VSC_PASS ? BT_VSC_PASS : BT_VSC_ANSWERED;
}

/*
 * The controller's Read_Local_Supported_Commands answer, rewritten in the byte stream: the
 * Command Complete 04 0e 44 01 02 10 00 is followed by the 64 Supported_Commands octets, octet k
 * at event byte 7 + k. With vayu_bt_vsc >= 1, octet 18 gets bit 3 (0x08, Write_Default_Erroneous_
 * Data_Reporting) so bluetoothd sends 0x0c5b, which the table then answers. A matcher that keeps
 * its place across reads, because a 68-byte event can straddle two 256-byte polls.
 */
static const uint8_t bt_sc_prefix[7] = { 0x04, 0x0e, 0x44, 0x01, 0x02, 0x10, 0x00 };
static uint32_t g_sc_match;             /* prefix bytes matched so far */
static int g_sc_pos = -1;               /* index in the event of the last byte seen, -1: not in one */

static void
bt_sc_rewrite(uint8_t *bytes, uint32_t count)
{
	if (g_vsc_mode == 0 || (bt_ble_fix_enabled() && g_sc_done)) {
		return;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint8_t b = bytes[i];

		if (g_sc_pos >= 0) {
			g_sc_pos++;
			if (g_sc_pos == 7 + 18) {
				bytes[i] = (uint8_t)(b | 0x08);
				printf("vayu-bt: vsc: Supported_Commands octet 18 %#04x -> %#04x (0x0c5b advertised)\n",
				    (unsigned)b, (unsigned)bytes[i]);
				g_sc_pos = -1;
				g_sc_done = true;
			}
			continue;
		}
		if (b == bt_sc_prefix[g_sc_match]) {
			g_sc_match++;
		} else {
			g_sc_match = (b == bt_sc_prefix[0]) ? 1 : 0;
		}
		if (g_sc_match == sizeof(bt_sc_prefix)) {
			g_sc_match = 0;
			g_sc_pos = (int)sizeof(bt_sc_prefix) - 1;
		}
	}
}

/*
 * vayu_bt_lelegacy=1: the LE Read Local Supported Features answer 04 0e 0c 01 03 20 00 is followed
 * by the 8 LE_Features octets; octet 1 (event byte 8) gets bits 4 and 5 (features 12, 13) cleared.
 * The controller still supports them; the host is only kept on the legacy command set.
 */
static const uint8_t bt_lf_prefix[7] = { 0x04, 0x0e, 0x0c, 0x01, 0x03, 0x20, 0x00 };
static uint32_t g_lf_match;
static int g_lf_pos = -1;

static void
bt_lf_rewrite(uint8_t *bytes, uint32_t count)
{
	if (!g_lelegacy_enabled || (bt_ble_fix_enabled() && g_lf_done)) {
		return;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint8_t b = bytes[i];

		if (g_lf_pos >= 0) {
			g_lf_pos++;
			if (g_lf_pos == 7 + 1) {
				bytes[i] = (uint8_t)(b & ~0x30);
				printf("vayu-bt: lelegacy: LE_Features octet 1 %#04x -> %#04x "
				    "(ext/periodic advertising hidden)\n", (unsigned)b, (unsigned)bytes[i]);
				g_lf_pos = -1;
				g_lf_done = true;
			}
			continue;
		}
		if (b == bt_lf_prefix[g_lf_match]) {
			g_lf_match++;
		} else {
			g_lf_match = (b == bt_lf_prefix[0]) ? 1 : 0;
		}
		if (g_lf_match == sizeof(bt_lf_prefix)) {
			g_lf_match = 0;
			g_lf_pos = (int)sizeof(bt_lf_prefix) - 1;
		}
	}
}

/* ---- SSP: the host's answers to a pairing (vayu_bt_ssp_fix) ------------------------------------ */

/*
 * vayu_bt_ssp_fix=1: numeric-comparison pairing has been seen to stop after the controller's User
 * Confirmation Request (event 0x33) -- no 0x042c/0x042d ever left the host, and the controller finished
 * with Simple Pairing Complete status 0x05 (reports/bt/ssp-answer.md). This section is the host's half
 * of that exchange: it answers the controller's pairing events in the HCI's own words (Core 5.x Vol 4
 * Part E, 7.1.29-7.1.34 for the commands and 7.7.16-7.7.35 for the events):
 *
 *   0x31 IO Capability Request      -> 0x042b IO Capability Request Reply (vayu_bt_ssp_io, vayu_bt_ssp_auth)
 *   0x17 Link Key Request           -> 0x040b with the key kept from 0x18, or 0x040c when there is none
 *   0x18 Link Key Notification      -> the key into this file's table (it is never printed)
 *   0x33 User Confirmation Request  -> 0x042c, or 0x042d while vayu_bt_ssp_reject are left
 *   0x34 User Passkey Request       -> 0x042e with vayu_bt_ssp_passkey, else 0x042f
 *   0x16 PIN Code Request           -> 0x040d with vayu_bt_ssp_pin, else 0x040e (a legacy peer only)
 *
 * An answer is queued here and written to the SE by the io thread (bt_ssp_flush(), in its turn), after
 * the turn's own host bytes, so a host that answers for itself keeps its answer: the same answer opcode
 * for the same peer takes the queued one out of the way. A write the UART does not take is retried
 * BT_SSP_RETRIES times and then said. The events themselves still reach bluetoothd by the usual path
 * (bt_deliver_to_host); nothing here holds one back, and no handler sleeps or waits for the controller,
 * so a pairing cannot stall the io thread. Peers' addresses and key material never appear in a line.
 * 0: no answer is made and no table is kept, and the only thing that differs from the old file is the
 * link key of 0x18 in the H4 trace, which bt_hex_key_masked() hides either way.
 */
#define BT_SSP_EVT_AUTH_COMPLETE        0x06    /* status, handle le16 */
#define BT_SSP_EVT_PIN_CODE_REQ         0x16    /* bd_addr */
#define BT_SSP_EVT_LINK_KEY_REQ         0x17    /* bd_addr */
#define BT_SSP_EVT_LINK_KEY_NOTIFY      0x18    /* bd_addr, key (16), key type */
#define BT_SSP_EVT_IO_CAP_REQ           0x31    /* bd_addr */
#define BT_SSP_EVT_IO_CAP_RSP           0x32    /* bd_addr, io capability, oob, authentication */
#define BT_SSP_EVT_CONFIRM_REQ          0x33    /* bd_addr, numeric value (4) */
#define BT_SSP_EVT_PASSKEY_REQ          0x34    /* bd_addr */
#define BT_SSP_EVT_SIMPLE_PAIRING       0x36    /* status, bd_addr */
#define BT_SSP_CMD_LINK_KEY_REPLY       0x040b
#define BT_SSP_CMD_LINK_KEY_NEG_REPLY   0x040c
#define BT_SSP_CMD_PIN_REPLY            0x040d
#define BT_SSP_CMD_PIN_NEG_REPLY        0x040e
#define BT_SSP_CMD_IO_CAP_REPLY         0x042b
#define BT_SSP_CMD_CONFIRM_REPLY        0x042c
#define BT_SSP_CMD_CONFIRM_NEG_REPLY    0x042d
#define BT_SSP_CMD_PASSKEY_REPLY        0x042e
#define BT_SSP_CMD_PASSKEY_NEG_REPLY    0x042f
#define BT_SSP_IO_DISPLAY_YES_NO        0x01    /* IO_Capability: both sides declared it (reports/bt/ssp-answer.md) */
#define BT_SSP_AUTH_GENERAL_MITM        0x05    /* Authentication_Requirements: MITM, general bonding */
#define BT_SSP_ADDR_LEN                 6
#define BT_SSP_KEY_LEN                  16
#define BT_SSP_PIN_MAX                  16
#define BT_SSP_ANSWERS                  4       /* answers that may wait for the UART */
#define BT_SSP_CMD_MAX                  32      /* the longest: type, opcode, length, address, key */
#define BT_SSP_KEYS_MAX                 8
#define BT_SSP_RETRIES                  3
#define BT_SSP_PASSKEY_NONE             0xffffffffu
#define BT_SSP_PASSKEY_MAX              999999u
#define BT_SSP_LOG_MAX                  64      /* lines this section may add to a run */
#define BT_SSP_STALL_US                 1000000ull      /* one "still waiting" line after this long */
#define BT_SSP_TIGHT_US                 250000ull       /* the poll stays at 1 ms this long after a packet */

/* vayu_bt_ssp_fix=1 and the state the io thread, the framer and the answers share. */
static bool g_ssp_fix;
static bool g_ssp_pending;              /* a confirmation or a passkey was asked and has not ended yet */
static bool g_ssp_stalled;              /* the "still waiting" line was printed */
static uint64_t g_ssp_since_us;
static uint64_t g_ssp_last_us;
static uint32_t g_ssp_logged;

/* vayu_bt_ssp_* (the boot-args, parsed in vayu_bt_init()): what this host says and remembers. */
static uint32_t g_ssp_io = BT_SSP_IO_DISPLAY_YES_NO;
static uint32_t g_ssp_auth = BT_SSP_AUTH_GENERAL_MITM;
static uint32_t g_ssp_keys = BT_SSP_KEYS_MAX;
static uint32_t g_ssp_passkey = BT_SSP_PASSKEY_NONE;
static uint8_t g_ssp_pin[BT_SSP_PIN_MAX];
static uint32_t g_ssp_pin_len;
static uint32_t g_ssp_rejects_left;     /* vayu_bt_ssp_reject: confirmations to refuse, then accept */

struct bt_ssp_key {
	uint8_t addr[BT_SSP_ADDR_LEN];
	uint8_t key[BT_SSP_KEY_LEN];
	uint8_t type;                   /* the Key_Type of 0x18: kept with the key, not used by 0x040b */
	bool used;
	uint64_t seen_us;               /* the oldest key gives its slot up first */
};

struct bt_ssp_answer {
	uint8_t bytes[BT_SSP_CMD_MAX];
	uint32_t len;
	uint32_t tries;
	bool queued;
};

static struct bt_ssp_key g_ssp_keytab[BT_SSP_KEYS_MAX];
static struct bt_ssp_answer g_ssp_answers[BT_SSP_ANSWERS];
static uint32_t g_ssp_answer_next;
static uint32_t g_ssp_sent, g_ssp_dropped, g_ssp_given_up;
static uint32_t g_ssp_keys_kept;
static bool g_ssp_own;                  /* an answer of ours is in the TX framer: not the host's */

static bool
bt_ssp_say(const char *what, const uint8_t *packet, uint32_t length)
{
	char hex[3 * BT_H4_FIRST + 1];

	if (g_ssp_logged >= BT_SSP_LOG_MAX) {
		return false;
	}
	g_ssp_logged++;
	bt_hex_key_masked(hex, sizeof(hex), packet, length < BT_H4_FIRST ? length : BT_H4_FIRST);
	printf("vayu-bt: ssp: %s: %s\n", what, hex);
	return true;
}

/* True for the opcodes that answer a pairing event: the host's own and this section's. */
static bool
bt_ssp_answer_opcode(uint16_t opcode)
{
	switch (opcode) {
	case BT_SSP_CMD_LINK_KEY_REPLY:
	case BT_SSP_CMD_LINK_KEY_NEG_REPLY:
	case BT_SSP_CMD_PIN_REPLY:
	case BT_SSP_CMD_PIN_NEG_REPLY:
	case BT_SSP_CMD_IO_CAP_REPLY:
	case BT_SSP_CMD_CONFIRM_REPLY:
	case BT_SSP_CMD_CONFIRM_NEG_REPLY:
	case BT_SSP_CMD_PASSKEY_REPLY:
	case BT_SSP_CMD_PASSKEY_NEG_REPLY:
		return true;
	default:
		return false;
	}
}

/* ---- the table of link keys: 0x18 fills it, 0x17 hands a key back ---- */

static int
bt_ssp_key_find(const uint8_t addr[BT_SSP_ADDR_LEN])
{
	for (uint32_t i = 0; i < g_ssp_keys && i < BT_SSP_KEYS_MAX; i++) {
		if (g_ssp_keytab[i].used && memcmp(g_ssp_keytab[i].addr, addr, BT_SSP_ADDR_LEN) == 0) {
			return (int)i;
		}
	}
	return -1;
}

static void
bt_ssp_key_store(const uint8_t addr[BT_SSP_ADDR_LEN], const uint8_t key[BT_SSP_KEY_LEN], uint8_t type)
{
	uint32_t slot = BT_SSP_KEYS_MAX, oldest = 0;
	int found = bt_ssp_key_find(addr);
	bool replaced = found >= 0;

	if (g_ssp_keys == 0) {
		return;
	}
	if (replaced) {
		slot = (uint32_t)found;
	}
	for (uint32_t i = 0; slot == BT_SSP_KEYS_MAX && i < g_ssp_keys && i < BT_SSP_KEYS_MAX; i++) {
		if (!g_ssp_keytab[i].used) {
			slot = i;
			g_ssp_keys_kept++;
		}
	}
	if (slot == BT_SSP_KEYS_MAX) {
		/* full: the key nothing has asked for the longest gives its place up */
		for (uint32_t i = 1; i < g_ssp_keys && i < BT_SSP_KEYS_MAX; i++) {
			if (g_ssp_keytab[i].seen_us < g_ssp_keytab[oldest].seen_us) {
				oldest = i;
			}
		}
		slot = oldest;
	}
	memcpy(g_ssp_keytab[slot].addr, addr, BT_SSP_ADDR_LEN);
	memcpy(g_ssp_keytab[slot].key, key, BT_SSP_KEY_LEN);
	g_ssp_keytab[slot].type = type;
	g_ssp_keytab[slot].used = true;
	g_ssp_keytab[slot].seen_us = bt_now_us();
	printf("vayu-bt: ssp: Link Key Notification (0x18): key type %u kept in slot %u (%u known%s)\n",
	    (unsigned)type, (unsigned)slot, (unsigned)g_ssp_keys_kept, replaced ? ", this peer's replaced" : "");
}

/* ---- the answers the io thread writes ---- */

static bool
bt_ssp_answer_add(const uint8_t *bytes, uint32_t length)
{
	struct bt_ssp_answer *a = &g_ssp_answers[g_ssp_answer_next];

	if (length > BT_SSP_CMD_MAX) {
		return false;
	}
	memcpy(a->bytes, bytes, length);
	a->len = length;
	a->tries = 0;
	a->queued = true;
	g_ssp_answer_next = (g_ssp_answer_next + 1) % BT_SSP_ANSWERS;
	return true;
}

/* One host command: type, opcode (little endian), length, the peer's address, then its parameters. */
static bool
bt_ssp_command(uint16_t opcode, const uint8_t addr[BT_SSP_ADDR_LEN], const uint8_t *params, uint32_t count)
{
	uint8_t packet[BT_SSP_CMD_MAX];

	if (count + BT_SSP_ADDR_LEN + 4 > sizeof(packet)) {
		return false;
	}
	packet[0] = BT_H4_CMD;
	packet[1] = (uint8_t)(opcode & 0xff);
	packet[2] = (uint8_t)(opcode >> 8);
	packet[3] = (uint8_t)(count + BT_SSP_ADDR_LEN);
	memcpy(packet + 4, addr, BT_SSP_ADDR_LEN);
	if (count != 0) {
		memcpy(packet + 4 + BT_SSP_ADDR_LEN, params, count);
	}
	return bt_ssp_answer_add(packet, count + BT_SSP_ADDR_LEN + 4);
}

/* 0x31: what this host is (a display and a yes/no button: numeric comparison) and what it requires. */
static void
bt_ssp_io_capability(const uint8_t addr[BT_SSP_ADDR_LEN])
{
	uint8_t params[3] = { (uint8_t)g_ssp_io, 0 /* no OOB data */, (uint8_t)g_ssp_auth };

	if (!bt_ssp_command(BT_SSP_CMD_IO_CAP_REPLY, addr, params, sizeof(params))) {
		printf("vayu-bt: ssp: no room for the IO Capability Request Reply\n");
		return;
	}
	printf("vayu-bt: ssp: %#06x queued: IO capability %u, no OOB data, authentication %u\n",
	    (unsigned)BT_SSP_CMD_IO_CAP_REPLY, (unsigned)g_ssp_io, (unsigned)g_ssp_auth);
}

/* 0x33: accept (or, while vayu_bt_ssp_reject lasts, refuse) the number a user would compare. */
static void
bt_ssp_confirmation(const uint8_t addr[BT_SSP_ADDR_LEN], uint32_t numeric)
{
	uint16_t opcode = BT_SSP_CMD_CONFIRM_REPLY;

	if (g_ssp_rejects_left != 0) {
		g_ssp_rejects_left--;
		opcode = BT_SSP_CMD_CONFIRM_NEG_REPLY;
	}
	if (!bt_ssp_command(opcode, addr, NULL, 0)) {
		printf("vayu-bt: ssp: no room for the confirmation's answer\n");
		return;
	}
	printf("vayu-bt: ssp: %#06x queued: the number %06u (0x%06x) %s\n", (unsigned)opcode, numeric, numeric,
	    opcode == BT_SSP_CMD_CONFIRM_REPLY ? "accepted" : "REFUSED (vayu_bt_ssp_reject)");
}

/* 0x34: the passkey of the boot command line, or the negative answer that fails the pairing. */
static void
bt_ssp_passkey(const uint8_t addr[BT_SSP_ADDR_LEN])
{
	uint8_t params[4];

	if (g_ssp_passkey == BT_SSP_PASSKEY_NONE || g_ssp_passkey > BT_SSP_PASSKEY_MAX) {
		if (bt_ssp_command(BT_SSP_CMD_PASSKEY_NEG_REPLY, addr, NULL, 0)) {
			printf("vayu-bt: ssp: %#06x queued: no keypad (vayu_bt_ssp_passkey is not set)\n",
			    (unsigned)BT_SSP_CMD_PASSKEY_NEG_REPLY);
		}
		return;
	}
	params[0] = (uint8_t)(g_ssp_passkey & 0xff);
	params[1] = (uint8_t)((g_ssp_passkey >> 8) & 0xff);
	params[2] = (uint8_t)((g_ssp_passkey >> 16) & 0xff);
	params[3] = (uint8_t)((g_ssp_passkey >> 24) & 0xff);
	if (bt_ssp_command(BT_SSP_CMD_PASSKEY_REPLY, addr, params, sizeof(params))) {
		printf("vayu-bt: ssp: %#06x queued: the passkey %06u (vayu_bt_ssp_passkey)\n",
		    (unsigned)BT_SSP_CMD_PASSKEY_REPLY, (unsigned)g_ssp_passkey);
	}
}

/* 0x17: the key that 0x18 kept for this peer, or the negative answer that makes the pair again. */
static void
bt_ssp_link_key(const uint8_t addr[BT_SSP_ADDR_LEN])
{
	int at = bt_ssp_key_find(addr);

	if (at < 0) {
		if (bt_ssp_command(BT_SSP_CMD_LINK_KEY_NEG_REPLY, addr, NULL, 0)) {
			printf("vayu-bt: ssp: %#06x queued: no key for this peer, the controller pairs it\n",
			    (unsigned)BT_SSP_CMD_LINK_KEY_NEG_REPLY);
		}
		return;
	}
	g_ssp_keytab[at].seen_us = bt_now_us();
	if (bt_ssp_command(BT_SSP_CMD_LINK_KEY_REPLY, addr, g_ssp_keytab[at].key, BT_SSP_KEY_LEN)) {
		printf("vayu-bt: ssp: %#06x queued: the key of slot %d\n", (unsigned)BT_SSP_CMD_LINK_KEY_REPLY, at);
	}
}

/* 0x16: a peer without SSP. Only a PIN from the boot command line can answer it. */
static void
bt_ssp_pin(const uint8_t addr[BT_SSP_ADDR_LEN])
{
	uint8_t params[1 + BT_SSP_PIN_MAX];

	if (g_ssp_pin_len == 0) {
		if (bt_ssp_command(BT_SSP_CMD_PIN_NEG_REPLY, addr, NULL, 0)) {
			printf("vayu-bt: ssp: %#06x queued: a legacy peer and no vayu_bt_ssp_pin\n",
			    (unsigned)BT_SSP_CMD_PIN_NEG_REPLY);
		}
		return;
	}
	params[0] = (uint8_t)g_ssp_pin_len;
	memcpy(params + 1, g_ssp_pin, g_ssp_pin_len);
	if (bt_ssp_command(BT_SSP_CMD_PIN_REPLY, addr, params, 1 + g_ssp_pin_len)) {
		printf("vayu-bt: ssp: %#06x queued: the PIN of vayu_bt_ssp_pin (%u characters)\n",
		    (unsigned)BT_SSP_CMD_PIN_REPLY, (unsigned)g_ssp_pin_len);
	}
}

/* One pairing event from the controller. `packet' is the whole H4 packet: type, code, length, payload. */
static void
bt_ssp_event(const uint8_t *packet, uint32_t length)
{
	const uint8_t *payload = packet + 3;
	uint32_t have = length > 3 ? length - 3 : 0;
	uint8_t addr[BT_SSP_ADDR_LEN];

	switch (packet[1]) {
	case BT_SSP_EVT_IO_CAP_REQ:
		if (have < BT_SSP_ADDR_LEN) {
			return;
		}
		memcpy(addr, payload, sizeof(addr));
		(void)bt_ssp_say("IO Capability Request (0x31): the host answers 0x042b", packet, length);
		bt_ssp_io_capability(addr);
		break;
	case BT_SSP_EVT_IO_CAP_RSP:
		if (have < BT_SSP_ADDR_LEN + 3) {
			return;
		}
		(void)bt_ssp_say("IO Capability Response (0x32)", packet, length);
		printf("vayu-bt: ssp: the peer: IO capability %u, OOB data %u, authentication %u\n",
		    (unsigned)payload[BT_SSP_ADDR_LEN], (unsigned)payload[BT_SSP_ADDR_LEN + 1],
		    (unsigned)payload[BT_SSP_ADDR_LEN + 2]);
		break;
	case BT_SSP_EVT_LINK_KEY_REQ:
		if (have < BT_SSP_ADDR_LEN) {
			return;
		}
		memcpy(addr, payload, sizeof(addr));
		(void)bt_ssp_say("Link Key Request (0x17): the controller asks for this peer's key", packet, length);
		bt_ssp_link_key(addr);
		break;
	case BT_SSP_EVT_LINK_KEY_NOTIFY:
		if (have < BT_SSP_ADDR_LEN + BT_SSP_KEY_LEN + 1) {
			return;
		}
		(void)bt_ssp_say("Link Key Notification (0x18): the key is not shown", packet, length);
		bt_ssp_key_store(payload, payload + BT_SSP_ADDR_LEN, payload[BT_SSP_ADDR_LEN + BT_SSP_KEY_LEN]);
		break;
	case BT_SSP_EVT_CONFIRM_REQ: {
		uint32_t numeric;

		if (have < BT_SSP_ADDR_LEN + 4) {
			return;
		}
		memcpy(addr, payload, sizeof(addr));
		numeric = (uint32_t)payload[BT_SSP_ADDR_LEN] | ((uint32_t)payload[BT_SSP_ADDR_LEN + 1] << 8) |
		    ((uint32_t)payload[BT_SSP_ADDR_LEN + 2] << 16) | ((uint32_t)payload[BT_SSP_ADDR_LEN + 3] << 24);
		g_ssp_pending = true;
		g_ssp_stalled = false;
		g_ssp_since_us = bt_now_us();
		(void)bt_ssp_say("User Confirmation Request (0x33): the controller waits for 0x042c/0x042d",
		    packet, length);
		bt_ssp_confirmation(addr, numeric & 0xfffffu);
		break;
	}
	case BT_SSP_EVT_PASSKEY_REQ:
		if (have < BT_SSP_ADDR_LEN) {
			return;
		}
		memcpy(addr, payload, sizeof(addr));
		g_ssp_pending = true;
		g_ssp_stalled = false;
		g_ssp_since_us = bt_now_us();
		(void)bt_ssp_say("User Passkey Request (0x34): the controller waits for 0x042e/0x042f", packet,
		    length);
		bt_ssp_passkey(addr);
		break;
	case BT_SSP_EVT_PIN_CODE_REQ:
		if (have < BT_SSP_ADDR_LEN) {
			return;
		}
		memcpy(addr, payload, sizeof(addr));
		(void)bt_ssp_say("PIN Code Request (0x16): a peer without SSP", packet, length);
		bt_ssp_pin(addr);
		break;
	case BT_SSP_EVT_SIMPLE_PAIRING: {
		int at;

		if (have < BT_SSP_ADDR_LEN + 1) {
			return;
		}
		at = bt_ssp_key_find(payload + 1);
		if (payload[0] != 0 && at >= 0) {
			/* a stored key that did not work: the next attempt pairs the peer again */
			g_ssp_keytab[at].used = false;
			if (g_ssp_keys_kept != 0) {
				g_ssp_keys_kept--;
			}
			printf("vayu-bt: ssp: Simple Pairing Complete (0x36) status %#x: the stored key of this "
			    "peer is dropped\n", (unsigned)payload[0]);
		} else if (payload[0] != 0) {
			printf("vayu-bt: ssp: Simple Pairing Complete (0x36) status %#x%s\n", (unsigned)payload[0],
			    g_ssp_pending ? ": the host's answer did not reach the controller" : "");
		} else if (g_ssp_pending) {
			printf("vayu-bt: ssp: the pairing completed %llu ms after the confirmation request "
			    "(%u answers of this file's sent, %u left to the host)\n",
			    (unsigned long long)((bt_now_us() - g_ssp_since_us) / 1000), (unsigned)g_ssp_sent,
			    (unsigned)g_ssp_dropped);
		}
		g_ssp_pending = false;
		(void)bt_ssp_say(payload[0] == 0 ? "Simple Pairing Complete (0x36): paired" :
		    "Simple Pairing Complete (0x36), failed", packet, length);
		break;
	}
	case BT_SSP_EVT_AUTH_COMPLETE:
		if (have < 3) {
			return;
		}
		if (payload[0] == 0) {
			(void)bt_ssp_say("Authentication Complete (0x06): the link is authenticated", packet, length);
			break;
		}
		printf("vayu-bt: ssp: Authentication Complete (0x06) status %#x on handle %#x\n",
		    (unsigned)payload[0], (unsigned)(bt_le16(payload + 1) & 0x0fff));
		if (g_ssp_pending) {
			printf("vayu-bt: ssp: no 0x042c/0x042d left the host in %llu ms; the controller finished "
			    "with status %#x\n", (unsigned long long)((bt_now_us() - g_ssp_since_us) / 1000),
			    (unsigned)payload[0]);
			g_ssp_pending = false;
		}
		(void)bt_ssp_say("Authentication Complete (0x06), failed", packet, length);
		break;
	default:
		break;
	}
}

/*
 * The host answered for itself: its command is about to be on the wire, so a queued answer of the same
 * kind for the same peer is taken back out of the way (the controller would refuse the second one), and
 * the confirmation that was waited for is over.
 */
static void
bt_ssp_host_reply(const uint8_t *packet, uint32_t length)
{
	uint16_t opcode = bt_le16(packet + 1);

	if (length < 4 + BT_SSP_ADDR_LEN || !bt_ssp_answer_opcode(opcode)) {
		return;
	}
	for (uint32_t i = 0; i < BT_SSP_ANSWERS; i++) {
		struct bt_ssp_answer *a = &g_ssp_answers[i];

		if (!a->queued || a->bytes[1] != packet[1] || a->bytes[2] != packet[2] ||
		    memcmp(a->bytes + 4, packet + 4, BT_SSP_ADDR_LEN) != 0) {
			continue;
		}
		a->queued = false;
		g_ssp_dropped++;
	}
	if (g_ssp_pending && (opcode == BT_SSP_CMD_CONFIRM_REPLY || opcode == BT_SSP_CMD_CONFIRM_NEG_REPLY ||
	    opcode == BT_SSP_CMD_PASSKEY_REPLY || opcode == BT_SSP_CMD_PASSKEY_NEG_REPLY)) {
		printf("vayu-bt: ssp: the host answered %#06x itself, %llu ms after the request\n",
		    (unsigned)opcode, (unsigned long long)((bt_now_us() - g_ssp_since_us) / 1000));
		g_ssp_pending = false;
	}
}

/* One complete packet either way. Called from bt_h4_done(); everything else returns at once. */
static void
bt_ssp_packet(const struct bt_h4_way *way, bool tx)
{
	const struct bt_h4_framer *f = &way->framer;
	uint32_t length = f->ev_len;

	if (!g_ssp_fix || way->synthetic || g_ssp_own || length < 4) {
		return;
	}
	if (!tx && f->type == BT_H4_EVT) {
		g_ssp_last_us = bt_now_us();
		bt_ssp_event(f->ev, length);
		return;
	}
	if (tx && f->type == BT_H4_CMD) {
		if (bt_ssp_answer_opcode(bt_le16(f->ev + 1))) {
			g_ssp_last_us = bt_now_us();
		}
		bt_ssp_host_reply(f->ev, length);
	}
}

/* The io thread, after its own turn: every queued answer that still has to go. */
static void
bt_ssp_flush(void)
{
	for (uint32_t i = 0; i < BT_SSP_ANSWERS; i++) {
		struct bt_ssp_answer *a = &g_ssp_answers[i];

		if (!a->queued) {
			continue;
		}
		if (!bt_tx_quiet(a->bytes, a->len)) {
			if (++a->tries < BT_SSP_RETRIES) {
				continue;
			}
			a->queued = false;
			if (g_ssp_given_up++ == 0) {
				printf("vayu-bt: ssp: %#06x was not sent in %u tries: given up; the controller "
				    "gets no answer and finishes the pairing itself\n",
				    (unsigned)bt_le16(a->bytes + 1), (unsigned)BT_SSP_RETRIES);
			}
			continue;
		}
		g_ssp_own = true;
		for (uint32_t k = 0; k < a->len; k++) {
			bt_h4_tx_byte(a->bytes[k], "ssp");
		}
		g_ssp_own = false;
		a->queued = false;
		g_ssp_sent++;
	}
}

/*
 * True while the poll must not back off: a confirmation is owed, or the exchange was live a moment ago.
 * The idle cap is 16 ms and the RX FIFO holds ~11 ms at 115200 (see the io thread), so a confirmation's
 * own stream is polled at 1 ms.
 */
static bool
bt_ssp_tight(void)
{
	return g_ssp_fix && (g_ssp_pending || bt_now_us() - g_ssp_last_us < BT_SSP_TIGHT_US);
}

/* Said from the io thread: the confirmation has waited a whole second with no answer on the wire. */
static void
bt_ssp_check_stall(void)
{
	if (!g_ssp_fix || !g_ssp_pending || g_ssp_stalled) {
		return;
	}
	if (bt_now_us() - g_ssp_since_us < BT_SSP_STALL_US) {
		return;
	}
	g_ssp_stalled = true;
	printf("vayu-bt: ssp: the User Confirmation Request has waited %llu ms and no 0x042c/0x042d "
	    "reached the H4 framer\n", (unsigned long long)((bt_now_us() - g_ssp_since_us) / 1000));
}
/* ---- vayu_bt_a2dp: A2DP's stream and HFP's link, as the H4 stream shows them (vayu_bt_a2dp) -------- */

/*
 * vayu_bt_a2dp=1: what a headset's link looks like on the wire, read from the H4 packets the host and
 * the controller exchange, and published for the audio side (sys/vayu_bt_audio.h,
 * vayu_bt_audio_state() at the end of this section): which link carries audio now, the PCM rate the
 * host asked the synchronous link for, and the SBC rate the stream runs at. Nothing here moves a byte
 * or a DSP port -- the encoded stream is bluetoothd's, and the local path is vayu_audio.c's.
 *
 *   - L2CAP (Core 5.x Vol 3 Part A): the signalling channel 0x0001 names every channel that opens --
 *     PSM 0x0001 SDP, 0x0003 RFCOMM, 0x0017 AVCTP, 0x0019 AVDTP -- from its Connection Request and
 *     Connection Response, so a later data PDU's channel is known by what it carries.
 *   - AVDTP (A2DP 1.3, 8.4-8.7) on an AVDTP channel: the transaction label, packet type and message
 *     type, then the signal (Discover, Get Capabilities, Set Configuration, Get Configuration,
 *     Reconfigure, Open, Start, Suspend, Close, Abort), and for a codec signal the service capabilities
 *     -- category 0x07 Media Codec, media type audio, codec SBC -- decoded: per A2DP 4.3.2 the bitmap
 *     says which of 16/32/44.1/48 kHz a source offers, and a Set Configuration carries the chosen 44.1
 *     or 48 kHz, the channel mode, the block length, the subbands and the bitpool range.
 *   - The AVDTP transport channel is the other L2CAP channel on PSM 0x0019; there the packet is RTP
 *     (RFC 3550: version 2, a dynamic payload type 96..127 for A2DP) and its payload is A2DP's media
 *     payload header (fragmentation, first, last, frames) followed by an SBC frame whose header (A2DP
 *     4.6.1) carries the sampling frequency -- 44.1 or 48 kHz as the stream really runs -- the channel
 *     mode, the block length, the subbands and the bitpool.
 *   - The bytes and packets of the last second are counted and compared with the wire: 8N1 is ten bits a
 *     byte, so 115200 carries 92 kbit/s of payload (115 kbit/s raw) and 3000000 carries 2400 (3000) --
 *     an A2DP stream of ~350 kbit/s does not fit the first. That is the number vayu_bt_baud=3000000
 *     exists for, and the line says it.
 *   - HFP: 0x2c Synchronous Connection Complete (7.7.32: status, handle, bd_addr, link type, link mode,
 *     tx interval, retransmission window, rx length le16, tx length le16, air mode) is decoded and said,
 *     as is 0x05 Disconnection Complete, and the host's own 0x0428 Setup Synchronous Connection (7.1.40,
 *     Voice_Setting [11:10]: 0 CVSD, 1 mu-law, 2 A-law, 3 transparent) and 0x043d Enhanced Setup
 *     Synchronous Connection (7.1.45, the transmit coding format and the input bandwidth) are turned
 *     into the PCM rate they ask for: 8 kHz narrowband, 16 kHz for transparent/mSBC. No handler waits,
 *     so no event here can stall the io thread.
 *
 * 0: none of this is parsed, no channel table is kept and no line is added.
 */
#define BT_ACL_PB_MASK          0x3000
#define BT_ACL_PB_FIRST         0x2000          /* PB 0b10: the first fragment of a higher-layer message */
#define BT_ACL_HANDLE_MASK      0x0fff
#define BT_L2_SIG_CID           0x0001          /* L2CAP's signalling channel */
#define BT_L2_SIG_CONN_REQ      0x02
#define BT_L2_SIG_CONN_RSP      0x03
#define BT_L2_SIG_CONFIG_REQ    0x04
#define BT_L2_SIG_CONFIG_RSP    0x05
#define BT_L2_SIG_DISCONN_REQ   0x06
#define BT_L2_SIG_DISCONN_RSP   0x07
#define BT_L2_PSM_SDP           0x0001
#define BT_L2_PSM_RFCOMM        0x0003
#define BT_L2_PSM_BNEP          0x000f
#define BT_L2_PSM_HID_CTL       0x0011
#define BT_L2_PSM_HID_INT       0x0013
#define BT_L2_PSM_AVCTP         0x0017
#define BT_L2_PSM_AVDTP         0x0019
#define BT_L2_CHANS             8
#define BT_AVDTP_MT_MASK        0x03            /* 0 command, 1 general reject, 2 response accept, 3 response reject */
#define BT_AVDTP_MT_COMMAND     0x00
#define BT_AVDTP_SIG_MASK       0x3f
#define BT_AVDTP_SIG_DISCOVER   0x01
#define BT_AVDTP_SIG_GET_CAPS   0x02
#define BT_AVDTP_SIG_SET_CONFIG 0x03
#define BT_AVDTP_SIG_GET_CONFIG 0x04
#define BT_AVDTP_SIG_RECONFIG   0x05
#define BT_AVDTP_SIG_OPEN       0x06
#define BT_AVDTP_SIG_START      0x07
#define BT_AVDTP_SIG_CLOSE      0x08
#define BT_AVDTP_SIG_SUSPEND    0x09
#define BT_AVDTP_SIG_ABORT      0x0a
#define BT_AVDTP_CAT_MEDIA_CODEC 0x07
#define BT_AVDTP_MEDIA_AUDIO    0x00
#define BT_AVDTP_CODEC_SBC      0x00
#define BT_AVDTP_SEID_MASK      0x3f
#define BT_RTP_HEADER_LEN       12              /* RFC 3550 5.1: v/p/x/cc, m/pt, seq, timestamp, ssrc */
#define BT_RTP_FIRST_PT         96              /* A2DP 4.3.1: a dynamic payload type */
#define BT_RTP_VERSION_MASK     0xc0
#define BT_RTP_VERSION_2        0x80
#define BT_SBC_SYNC             0x9c            /* A2DP 4.6.1: the SBC frame's syncword */
#define BT_A2DP_WINDOW_US       1000000ull      /* the stream is measured over one second */
#define BT_A2DP_HOLD_US         2000000ull      /* media still counts as flowing this long after its last packet */
#define BT_A2DP_LOG_MAX         96              /* lines the decoders may add to a run */
#define BT_A2DP_TIGHT_US        100000ull       /* the poll stays at 1 ms this long after media */
#define BT_A2DP_WINDOWS_LOUD    10              /* the first ten seconds one line each, then every tenth */

struct bt_l2_chan {
	uint16_t cid;
	uint16_t psm;
	bool used;
};

static bool g_a2dp;                             /* vayu_bt_a2dp=1 */
static struct bt_l2_chan g_l2_chans[BT_L2_CHANS];
static uint32_t g_l2_next;
static uint32_t g_a2dp_logged;
static uint16_t g_a2dp_acl_handle = BT_ACL_HANDLE_MASK;
static bool g_a2dp_sco;                         /* a synchronous link is up (0x2c seen, 0x05 not yet) */
static uint16_t g_a2dp_sco_handle = BT_ACL_HANDLE_MASK;
static uint32_t g_a2dp_sco_rate = 8000;         /* the PCM rate the host's 0x0428/0x043d asked for */
static uint32_t g_a2dp_sco_coding;              /* ... and its air coding (0 CVSD, 5 mSBC; see the header) */
static uint64_t g_a2dp_media_us;                /* the last media packet either way */
static uint64_t g_a2dp_window_us;
static uint32_t g_a2dp_win_packets;
static uint64_t g_a2dp_win_bytes;
static uint32_t g_a2dp_windows;
static bool g_a2dp_streaming;
static uint32_t g_a2dp_rate_hz;                 /* the sampling frequency the SBC headers carry */
static uint32_t g_a2dp_packets_seen;
static uint32_t g_a2dp_sbc_headers;

/* The sections print at most BT_A2DP_LOG_MAX lines each run; the counters keep counting regardless. */
static bool
bt_a2dp_verbose(void)
{
	if (g_a2dp_logged >= BT_A2DP_LOG_MAX) {
		return false;
	}
	g_a2dp_logged++;
	return true;
}

static const char *
bt_l2_psm_name(uint16_t psm)
{
	switch (psm) {
	case BT_L2_PSM_SDP:
		return "SDP";
	case BT_L2_PSM_RFCOMM:
		return "RFCOMM";
	case BT_L2_PSM_BNEP:
		return "BNEP";
	case BT_L2_PSM_HID_CTL:
		return "HID control";
	case BT_L2_PSM_HID_INT:
		return "HID interrupt";
	case BT_L2_PSM_AVCTP:
		return "AVCTP (AVRCP)";
	case BT_L2_PSM_AVDTP:
		return "AVDTP (A2DP)";
	default:
		return "unknown";
	}
}

/*
 * SBC's fields come in two encodings and both are needed here. In an SBC frame header (A2DP 4.6.1) the
 * sampling frequency is a 2-bit code -- 0 16 kHz, 1 32 kHz, 2 44.1 kHz, 3 48 kHz -- the block length and
 * the channel mode are 2-bit codes (4/8/12/16 blocks; 0 mono, 1 dual channel, 2 stereo, 3 joint stereo)
 * and the allocation and the subbands are one bit each. In a Media Codec capability or configuration
 * (A2DP 4.3.2) the same fields are 4-bit bitmaps (sampling 0x80 16 kHz, 0x40 32 kHz, 0x20 44.1 kHz,
 * 0x10 48 kHz; channel mode 0x08 mono, 0x04 dual, 0x02 stereo, 0x01 joint) and a configuration sets
 * exactly one bit of each.
 */
static uint32_t
bt_sbc_rate_frame(uint8_t code)
{
	switch (code & 0x3) {
	case 0x0:
		return 16000;
	case 0x1:
		return 32000;
	case 0x2:
		return 44100;
	default:
		return 48000;
	}
}

static const char *
bt_sbc_mode_frame(uint8_t code)
{
	switch (code & 0x3) {
	case 0x0:
		return "mono";
	case 0x1:
		return "dual channel";
	case 0x2:
		return "stereo";
	default:
		return "joint stereo";
	}
}

static uint32_t
bt_sbc_rate_bitmap(uint8_t bits)
{
	if (bits & 0x80) {
		return 16000;
	}
	if (bits & 0x40) {
		return 32000;
	}
	if (bits & 0x20) {
		return 44100;
	}
	if (bits & 0x10) {
		return 48000;
	}
	return 0;
}

static uint32_t
bt_sbc_blocks_bitmap(uint8_t bits)
{
	if (bits & 0x80) {
		return 4;
	}
	if (bits & 0x40) {
		return 8;
	}
	if (bits & 0x20) {
		return 12;
	}
	if (bits & 0x10) {
		return 16;
	}
	return 0;
}

static const char *
bt_sbc_mode_bitmap(uint8_t bits)
{
	if (bits & 0x08) {
		return "mono";
	}
	if (bits & 0x04) {
		return "dual channel";
	}
	if (bits & 0x02) {
		return "stereo";
	}
	if (bits & 0x01) {
		return "joint stereo";
	}
	return "no channel mode";
}

/* The channel table: a CID is learned from the L2CAP signalling that opened it. */
static uint16_t
bt_l2_psm(uint16_t cid)
{
	for (uint32_t i = 0; i < BT_L2_CHANS; i++) {
		if (g_l2_chans[i].used && g_l2_chans[i].cid == cid) {
			return g_l2_chans[i].psm;
		}
	}
	return 0;
}

static void
bt_l2_learn(uint16_t cid, uint16_t psm)
{
	uint32_t slot = BT_L2_CHANS;

	if (psm == 0) {
		return;
	}
	for (uint32_t i = 0; i < BT_L2_CHANS; i++) {
		if (g_l2_chans[i].used && g_l2_chans[i].cid == cid) {
			g_l2_chans[i].psm = psm;
			return;
		}
		if (!g_l2_chans[i].used && slot == BT_L2_CHANS) {
			slot = i;
		}
	}
	if (slot == BT_L2_CHANS) {
		slot = g_l2_next;
		g_l2_next = (g_l2_next + 1) % BT_L2_CHANS;
	}
	g_l2_chans[slot].cid = cid;
	g_l2_chans[slot].psm = psm;
	g_l2_chans[slot].used = true;
}

static void
bt_l2_forget(uint16_t cid)
{
	for (uint32_t i = 0; i < BT_L2_CHANS; i++) {
		if (g_l2_chans[i].used && g_l2_chans[i].cid == cid) {
			g_l2_chans[i].used = false;
		}
	}
}

/*
 * One Media Codec capability or configuration (A2DP 4.3.2, 8.21.4): the service category 0x07 names the
 * media type and the codec, then SBC's own four bytes follow -- the sampling frequency and the channel
 * mode bitmaps, the block length, the subbands and the allocation method, and the bitpool range.
 */
static void
bt_sbc_info(const uint8_t *p, uint32_t len, bool config)
{
	if (len < 4) {
		return;
	}
	if (!bt_a2dp_verbose()) {
		return;
	}
	if (config) {
		uint32_t rate = bt_sbc_rate_bitmap(p[0]);
		uint32_t blocks = bt_sbc_blocks_bitmap(p[1]);
		uint32_t subbands = (p[1] & 0x08) ? 4 : 8;

		g_a2dp_rate_hz = rate != 0 ? rate : g_a2dp_rate_hz;
		printf("vayu-bt: a2dp: SBC configuration: %u Hz, %s, %u block(s), %u subband(s), %s "
		    "allocation, bitpool %u..%u\n", (unsigned)rate, bt_sbc_mode_bitmap(p[0]),
		    (unsigned)blocks, (unsigned)subbands, (p[1] & 0x02) ? "SNR" : "loudness",
		    (unsigned)p[2], (unsigned)p[3]);
	} else {
		printf("vayu-bt: a2dp: SBC offers %s%s%s%s, channel mode bits %#x, block length bits "
		    "%#x, allocation bits %#x, bitpool %u..%u\n",
		    (p[0] & 0x80) ? "16000 " : "", (p[0] & 0x40) ? "32000 " : "",
		    (p[0] & 0x20) ? "44100 " : "", (p[0] & 0x10) ? "48000 Hz" : "",
		    (unsigned)(p[0] & 0x0f), (unsigned)(p[1] >> 4), (unsigned)(p[1] & 0x0f),
		    (unsigned)p[2], (unsigned)p[3]);
	}
}

static void
bt_avdtp_caps(const uint8_t *c, uint32_t len, bool config)
{
	uint32_t at = 0;

	while (at + 2 <= len) {
		uint8_t category = (uint8_t)(c[at] & BT_AVDTP_SEID_MASK);
		uint32_t size = c[at + 1];

		if (at + 2 + size > len) {
			return;
		}
		if (category == BT_AVDTP_CAT_MEDIA_CODEC && size >= 2) {
			const uint8_t *info = c + at + 2;
			uint8_t media_type = (uint8_t)(info[0] >> 4);
			uint8_t codec = (uint8_t)(info[0] & 0x0f);

			if (media_type == BT_AVDTP_MEDIA_AUDIO && codec == BT_AVDTP_CODEC_SBC) {
				/* the info is one media-type byte, then SBC's own four (size - 1) */
				bt_sbc_info(info + 1, size - 1, config);
			} else if (bt_a2dp_verbose()) {
				printf("vayu-bt: a2dp: media type %u, codec %#x (not SBC)\n",
				    (unsigned)media_type, (unsigned)codec);
			}
		}
		at += 2 + size;
	}
}

static const char *
bt_avdtp_name(uint8_t sig)
{
	switch (sig) {
	case BT_AVDTP_SIG_DISCOVER:
		return "Discover";
	case BT_AVDTP_SIG_GET_CONFIG:
		return "Get Configuration";
	case BT_AVDTP_SIG_OPEN:
		return "Open";
	case BT_AVDTP_SIG_START:
		return "Start";
	case BT_AVDTP_SIG_CLOSE:
		return "Close";
	case BT_AVDTP_SIG_SUSPEND:
		return "Suspend";
	case BT_AVDTP_SIG_ABORT:
		return "Abort";
	default:
		return "signal";
	}
}

/* One AVDTP signalling PDU (A2DP 8.4-8.7). Only a command carries the configuration this is for. */
static void
bt_avdtp_signal(const uint8_t *d, uint32_t len)
{
	uint8_t mt, sig;

	if (len < 2) {
		return;
	}
	mt = (uint8_t)(d[0] & BT_AVDTP_MT_MASK);
	sig = (uint8_t)(d[1] & BT_AVDTP_SIG_MASK);
	if (mt != BT_AVDTP_MT_COMMAND) {
		return;
	}
	switch (sig) {
	case BT_AVDTP_SIG_GET_CAPS:
		if (len < 3) {
			return;
		}
		if (bt_a2dp_verbose()) {
			printf("vayu-bt: a2dp: AVDTP Get Capabilities: SEID %u\n",
			    (unsigned)(d[2] & BT_AVDTP_SEID_MASK));
		}
		bt_avdtp_caps(d + 3, len - 3, false);
		break;
	case BT_AVDTP_SIG_SET_CONFIG:
	case BT_AVDTP_SIG_RECONFIG:
		if (len < 4) {
			return;
		}
		if (bt_a2dp_verbose()) {
			printf("vayu-bt: a2dp: AVDTP %s: ACP SEID %u, INT SEID %u\n",
			    sig == BT_AVDTP_SIG_SET_CONFIG ? "Set Configuration" : "Reconfigure",
			    (unsigned)(d[2] & BT_AVDTP_SEID_MASK), (unsigned)(d[3] & BT_AVDTP_SEID_MASK));
		}
		bt_avdtp_caps(d + 4, len - 4, true);
		break;
	case BT_AVDTP_SIG_DISCOVER:
	case BT_AVDTP_SIG_GET_CONFIG:
	case BT_AVDTP_SIG_OPEN:
	case BT_AVDTP_SIG_START:
	case BT_AVDTP_SIG_CLOSE:
	case BT_AVDTP_SIG_SUSPEND:
	case BT_AVDTP_SIG_ABORT:
		if (bt_a2dp_verbose()) {
			printf("vayu-bt: a2dp: AVDTP %s (stream %u)%s\n", bt_avdtp_name(sig),
			    (unsigned)(len >= 3 ? (d[2] & BT_AVDTP_SEID_MASK) : 0),
			    sig == BT_AVDTP_SIG_START ? ": the stream is about to flow" : "");
		}
		break;
	default:
		break;
	}
}

/*
 * One second of media: the packets and bytes are compared with what the wire carries at the rate it runs
 * at (8N1: ten bits a byte). The first ten seconds say one line each, then every tenth second.
 */
static void
bt_a2dp_window(void)
{
	uint64_t now = bt_now_us(), span, kbit, wire_kbit;
	uint32_t packets = g_a2dp_win_packets;
	uint64_t bytes = g_a2dp_win_bytes;

	if (g_a2dp_window_us == 0) {
		g_a2dp_window_us = now;
		return;
	}
	if (now - g_a2dp_window_us < BT_A2DP_WINDOW_US) {
		return;
	}
	span = now - g_a2dp_window_us;
	g_a2dp_window_us = now;
	g_a2dp_win_packets = 0;
	g_a2dp_win_bytes = 0;
	if (packets == 0) {
		if (g_a2dp_streaming) {
			g_a2dp_streaming = false;
			printf("vayu-bt: a2dp: the media flow has stopped (%u packet(s) altogether)\n",
			    (unsigned)g_a2dp_packets_seen);
		}
		return;
	}
	g_a2dp_windows++;
	if (!g_a2dp_streaming) {
		g_a2dp_streaming = true;
		printf("vayu-bt: a2dp: media is flowing%s\n",
		    g_a2dp_rate_hz != 0 ? " at the SBC header's own rate" : "");
	}
	kbit = bytes * 8 * 1000000ull / span / 1000ull;
	wire_kbit = (uint64_t)g_baud * 8 / 10 / 1000;
	if ((g_a2dp_windows <= BT_A2DP_WINDOWS_LOUD || g_a2dp_windows % BT_A2DP_WINDOWS_LOUD == 0) &&
	    bt_a2dp_verbose()) {
		printf("vayu-bt: a2dp: %u packet(s), %llu byte(s) in %llu ms: %llu kbit/s of payload on a "
		    "wire of %llu kbit/s at %u baud: %s\n", (unsigned)packets, (unsigned long long)bytes,
		    (unsigned long long)(span / 1000), (unsigned long long)kbit,
		    (unsigned long long)wire_kbit, (unsigned)g_baud,
		    kbit * 4 > wire_kbit * 3 ? "it does NOT fit, raise the wire (vayu_bt_baud=3000000)" :
		    "it fits");
	}
}

/*
 * One AVDTP transport packet: RTP (RFC 3550) with A2DP's media payload header and an SBC frame (A2DP
 * 4.3.1, 4.6.1). The SBC header is where the stream's own sampling frequency is -- 44.1 or 48 kHz as it
 * really runs, not what a capability allowed.
 */
static void
bt_a2dp_rtp(const uint8_t *d, uint32_t len, uint32_t packet_bytes)
{
	const uint8_t *payload;
	uint32_t plen;
	uint8_t frames;

	if (len <= BT_RTP_HEADER_LEN + 1) {
		return;
	}
	payload = d + BT_RTP_HEADER_LEN;
	plen = len - BT_RTP_HEADER_LEN;
	frames = (uint8_t)(payload[0] & 0x0f);
	g_a2dp_media_us = bt_now_us();
	g_a2dp_packets_seen++;
	g_a2dp_win_packets++;
	g_a2dp_win_bytes += packet_bytes;
	if (plen >= 4 && payload[1] == BT_SBC_SYNC) {
		uint8_t b1 = payload[2];
		uint8_t b2 = payload[3];

		g_a2dp_sbc_headers++;
		if (g_a2dp_sbc_headers == 1) {
			g_a2dp_rate_hz = bt_sbc_rate_frame((uint8_t)(b1 >> 6));
			if (bt_a2dp_verbose()) {
				printf("vayu-bt: a2dp: SBC frame: %u Hz, %s, %u block(s), %u subband(s), "
				    "allocation %s, bitpool %u, %u frame(s) in the packet\n",
				    (unsigned)g_a2dp_rate_hz, bt_sbc_mode_frame((uint8_t)(b1 >> 2)),
				    (unsigned)(4u << ((b1 >> 4) & 0x3)), (unsigned)(b1 & 0x1) ? 8u : 4u,
				    (b1 & 0x2) ? "SNR" : "loudness", (unsigned)b2, (unsigned)frames);
			}
		}
	}
	bt_a2dp_window();
}

/* L2CAP's signalling: which CID carries which PSM (Core 5.x Vol 3 Part A 4.2, 4.6). */
static void
bt_l2_signalling(const uint8_t *d, uint32_t len)
{
	uint32_t at = 0;

	while (at + 4 <= len) {
		uint8_t code = d[at];
		uint32_t size = bt_le16(d + at + 2);
		const uint8_t *c = d + at + 4;
		uint32_t have = len - at - 4;

		if (have > size) {
			have = size;
		}
		switch (code) {
		case BT_L2_SIG_CONN_REQ:
			if (have >= 4) {
				uint16_t psm = (uint16_t)bt_le16(c);
				uint16_t scid = (uint16_t)bt_le16(c + 2);

				bt_l2_learn(scid, psm);
				if (bt_a2dp_verbose()) {
					printf("vayu-bt: a2dp: L2CAP opens %s: PSM %#06x, local CID %#x\n",
					    bt_l2_psm_name(psm), (unsigned)psm, (unsigned)scid);
				}
			}
			break;
		case BT_L2_SIG_CONN_RSP:
			if (have >= 8) {
				uint16_t dcid = (uint16_t)bt_le16(c);
				uint16_t scid = (uint16_t)bt_le16(c + 2);
				uint16_t result = (uint16_t)bt_le16(c + 4);
				uint16_t psm = bt_l2_psm(scid);

				bt_l2_learn(dcid, psm);
				if (bt_a2dp_verbose()) {
					printf("vayu-bt: a2dp: L2CAP %s: local CID %#x, remote CID %#x, "
					    "result %#x\n", result == 0 ? "connected" : "refused",
					    (unsigned)scid, (unsigned)dcid, (unsigned)result);
				}
			}
			break;
		case BT_L2_SIG_CONFIG_REQ:
		case BT_L2_SIG_CONFIG_RSP:
			if (have >= 4 && bt_a2dp_verbose()) {
				printf("vayu-bt: a2dp: L2CAP configure %s: remote CID %#x\n",
				    code == BT_L2_SIG_CONFIG_REQ ? "request" : "response",
				    (unsigned)bt_le16(c + 2));
			}
			break;
		case BT_L2_SIG_DISCONN_REQ:
		case BT_L2_SIG_DISCONN_RSP:
			if (have >= 4) {
				uint16_t dcid = (uint16_t)bt_le16(c);
				uint16_t scid = (uint16_t)bt_le16(c + 2);

				bt_l2_forget(dcid);
				bt_l2_forget(scid);
				if (bt_a2dp_verbose()) {
					printf("vayu-bt: a2dp: L2CAP %s: CID %#x and %#x\n",
					    code == BT_L2_SIG_DISCONN_REQ ? "disconnect request" :
					    "disconnect response", (unsigned)dcid, (unsigned)scid);
				}
			}
			break;
		default:
			break;
		}
		if (size == 0) {
			return;
		}
		at += 4 + size;
	}
}

/* One ACL packet either way: its L2CAP PDU, then whatever its channel carries. */
static void
bt_audio_acl(const struct bt_h4_way *way)
{
	const struct bt_h4_framer *f = &way->framer;
	uint16_t hdr, cid, l2len, psm;
	const uint8_t *d;
	uint32_t have, dlen;

	if (f->ev_len < 9) {
		return;
	}
	hdr = (uint16_t)bt_le16(f->ev + 1);
	if ((hdr & BT_ACL_PB_MASK) != BT_ACL_PB_FIRST) {
		return;         /* a continuation fragment: its L2CAP header came with the first one */
	}
	g_a2dp_acl_handle = (uint16_t)(hdr & BT_ACL_HANDLE_MASK);
	d = f->ev + 5;
	have = f->ev_len - 5;
	l2len = (uint16_t)bt_le16(d);
	cid = (uint16_t)bt_le16(d + 2);
	dlen = have - 4;
	if (dlen > l2len) {
		dlen = l2len;
	}
	if (cid == BT_L2_SIG_CID) {
		bt_l2_signalling(d + 4, dlen);
		return;
	}
	psm = bt_l2_psm(cid);
	if (psm != BT_L2_PSM_AVDTP) {
		return;
	}
	if (dlen < 2) {
		return;
	}
	/*
	 * Both A2DP channels are on PSM 0x0019: the transport channel carries RTP (version 2, a dynamic
	 * payload type), the signalling channel carries AVDTP's transaction label. That is the only
	 * difference in the bytes, so it is the discriminator.
	 */
	if ((d[4] & BT_RTP_VERSION_MASK) == BT_RTP_VERSION_2 &&
	    (uint8_t)(d[5] & 0x7f) >= BT_RTP_FIRST_PT) {
		/*
		 * The framer keeps a packet's first BT_H4_EVENT_BODY bytes, which is enough for RTP's
		 * header and the SBC frame header but not for a 1 KiB media packet: the stream is
		 * measured by the ACL header's own length, never by what was kept.
		 */
		bt_a2dp_rtp(d + 4, dlen, 1 + 4 + f->payload_len);
	} else {
		bt_avdtp_signal(d + 4, dlen);
	}
}

/* The controller's side: 0x03, 0x2c and 0x05 (7.7.3, 7.7.32, 7.7.5). */
static void
bt_audio_event(const struct bt_h4_framer *f)
{
	const uint8_t *p = f->ev + 3;
	uint32_t have = f->ev_len > 3 ? f->ev_len - 3 : 0;
	uint16_t handle;

	if (have < 4) {
		return;
	}
	handle = (uint16_t)(bt_le16(p + 1) & BT_ACL_HANDLE_MASK);
	switch (f->ev[1]) {
	case 0x03:
		if (p[0] == 0 && have >= 10 && p[9] == 0x01) {
			g_a2dp_acl_handle = handle;
			if (bt_a2dp_verbose()) {
				printf("vayu-bt: a2dp: an ACL link is up (handle %#x)\n", (unsigned)handle);
			}
		}
		break;
	case 0x2c: {
		char hex[3 * 16 + 1];
		uint32_t after = have - 10 > 16 ? 16 : have - 10;

		if (p[0] != 0 || have < 10) {
			break;
		}
		g_a2dp_sco = true;
		g_a2dp_sco_handle = handle;
		if (bt_a2dp_verbose()) {
			/*
			 * The link type (p[9], 7.7.32) is the same in both layouts of this event. What
			 * follows it is either the air mode alone or the transmission interval, the
			 * retransmission window and both packet lengths, and which one this controller
			 * sends is a question for a run's log: the bytes are printed, not named.
			 */
			bt_hex(hex, sizeof(hex), p + 10, after);
			printf("vayu-bt: a2dp: the synchronous link is up (handle %#x, link type %u, %u "
			    "byte(s) after it: %s): a call's PCM is 8 kHz, 16 kHz for a transparent or "
			    "mSBC link\n", (unsigned)handle, (unsigned)p[9], (unsigned)(have - 10), hex);
		}
		break;
	}
	case 0x05:
		if (g_a2dp_sco && handle == g_a2dp_sco_handle) {
			g_a2dp_sco = false;
			g_a2dp_sco_handle = BT_ACL_HANDLE_MASK;
			g_a2dp_sco_rate = 8000;         /* no ask is in force until the next 0x0428/0x043d */
			g_a2dp_sco_coding = 0;
			if (bt_a2dp_verbose()) {
				printf("vayu-bt: a2dp: the synchronous link is gone (reason %#x)\n",
				    (unsigned)p[3]);
			}
		}
		if (handle == g_a2dp_acl_handle) {
			g_a2dp_acl_handle = BT_ACL_HANDLE_MASK;
			if (bt_a2dp_verbose()) {
				printf("vayu-bt: a2dp: the ACL link is gone (reason %#x)\n", (unsigned)p[3]);
			}
		}
		break;
	default:
		break;
	}
}

/*
 * The host's own request for a synchronous link, which is where a call's PCM rate is decided: 0x0428
 * Setup Synchronous Connection (7.1.40: handle le16, tx bandwidth le32, rx bandwidth le32, max latency
 * le16, voice setting le16, retransmission effort, packet type le16) and 0x043d Enhanced Setup
 * Synchronous Connection (7.1.45: handle le16, tx bandwidth le32, rx bandwidth le32, the transmit and the
 * receive coding format of five bytes each, the two codec frame sizes, the input and output bandwidths,
 * max latency, packet type, retransmission effort). Voice_Setting [11:10] is the air coding format:
 * 0 CVSD, 1 mu-law, 2 A-law, 3 transparent. A coding format of 5 is mSBC (HFP 1.6).
 */
static void
bt_audio_command(const struct bt_h4_framer *f)
{
	const uint8_t *p = f->ev + 4;
	uint32_t have = f->ev_len > 4 ? f->ev_len - 4 : 0;
	uint32_t coding, rate;
	uint16_t voice = 0;
	uint16_t opcode = (uint16_t)bt_le16(f->ev + 1);

	switch (opcode) {
	case 0x0428:
		if (have < 17) {
			return;
		}
		voice = (uint16_t)bt_le16(p + 12);
		coding = (uint32_t)((voice >> 10) & 0x3);
		rate = coding == 0x3 ? 16000 : 8000;
		break;
	case 0x043d:
		if (have < 37) {
			return;
		}
		coding = p[10];                         /* the Coding_Format of the transmit side */
		rate = coding == 0x05 || (coding >= 0x03 && bt_le32(p + 24) >= 200000u) ? 16000 : 8000;
		break;
	default:
		return;
	}
	g_a2dp_sco_rate = rate;                 /* what vayu_audio.c configures the port for (vayu_bt_sco=1) */
	g_a2dp_sco_coding = coding;             /* ... and whether those frames are PCM (0..3) or mSBC (5) */
	if (bt_a2dp_verbose()) {
		printf("vayu-bt: a2dp: the host asks for a synchronous link: coding %u%s, PCM %u Hz (the "
		    "audio side sets its port for this rate with vayu_bt_sco=1)\n", (unsigned)coding,
		    voice != 0 ? "" : " (enhanced)", (unsigned)rate);
	}
}

/* One complete packet either way. Called from bt_h4_done(); everything else returns at once. */
static void
bt_audio_packet(const struct bt_h4_way *way, bool tx)
{
	const struct bt_h4_framer *f = &way->framer;

	if (!g_a2dp || way->synthetic || f->ev_len < 4) {
		return;
	}
	if (f->type == BT_H4_ACL) {
		bt_audio_acl(way);
		return;
	}
	if (tx) {
		if (f->type == BT_H4_CMD) {
			bt_audio_command(f);
		}
		return;
	}
	if (f->type == BT_H4_EVT) {
		bt_audio_event(f);
		return;
	}
	if (f->type == BT_H4_SCO && f->payload_len != 0) {
		/* a synchronous link's data: the handle is the link, whether or not 0x2c was seen */
		g_a2dp_sco = true;
		g_a2dp_sco_handle = (uint16_t)(bt_le16(f->hdr) & BT_ACL_HANDLE_MASK);
	}
}

static void
bt_a2dp_reset(void)
{
	bzero(g_l2_chans, sizeof(g_l2_chans));
	g_l2_next = 0;
	g_a2dp_acl_handle = BT_ACL_HANDLE_MASK;
	g_a2dp_sco = false;
	g_a2dp_sco_handle = BT_ACL_HANDLE_MASK;
	g_a2dp_sco_rate = 8000;
	g_a2dp_sco_coding = 0;
	g_a2dp_media_us = 0;
	g_a2dp_window_us = 0;
	g_a2dp_win_packets = 0;
	g_a2dp_win_bytes = 0;
	g_a2dp_streaming = false;
	g_a2dp_rate_hz = 0;
}

/*
 * The route, for vayu_audio.c (sys/vayu_bt_audio.h). A synchronous link wins over media: a call
 * interrupts what was playing. Media counts while the flow is live -- g_a2dp_streaming is what the
 * one-second window sets, and the last packet's own time covers the gap before that line is read.
 * False with vayu_bt_a2dp=0: the audio side then must not change anything, as in the base tree.
 */
bool
vayu_bt_audio_state(struct vayu_bt_audio_state *out)
{
	struct vayu_bt_audio_state state;

	if (!g_a2dp || out == NULL) {
		return false;
	}
	if (g_a2dp_reset_pending) {
		state.route = VAYU_BT_AUDIO_NONE;
		state.sco_handle = VAYU_BT_AUDIO_HANDLE_NONE;
		state.acl_handle = VAYU_BT_AUDIO_HANDLE_NONE;
		state.sco_pcm_hz = 8000;
		state.sco_coding = 0;
		state.a2dp_rate_hz = 0;
		state.media_last_us = 0;
		*out = state;
		return true;
	}
	if (g_a2dp_sco) {
		state.route = VAYU_BT_AUDIO_SCO;
	} else if (g_a2dp_streaming && g_a2dp_media_us != 0 && bt_now_us() - g_a2dp_media_us < BT_A2DP_HOLD_US) {
		state.route = VAYU_BT_AUDIO_A2DP;
	} else {
		state.route = VAYU_BT_AUDIO_NONE;
	}
	state.sco_handle = g_a2dp_sco_handle;
	state.acl_handle = g_a2dp_acl_handle;
	state.sco_pcm_hz = g_a2dp_sco_rate;
	state.sco_coding = g_a2dp_sco_coding;
	state.a2dp_rate_hz = g_a2dp_rate_hz;
	state.media_last_us = g_a2dp_media_us;
	*out = state;
	return true;
}

/*
 * The poll must stay at 1 ms while a stream or a synchronous link is live: an A2DP stream is ~350 kbit/s
 * of ACL data and SCO's packets come every 7.5 or 15 ms, and neither fits a 16 ms backoff. The flow is
 * also measured once a second from here, so a stream that stops is said even when no packet arrives.
 */
static bool
bt_audio_tight(void)
{
	if (!g_a2dp) {
		return false;
	}
	bt_a2dp_window();
	return g_a2dp_sco || (g_a2dp_media_us != 0 && bt_now_us() - g_a2dp_media_us < BT_A2DP_TIGHT_US);
}

/*
 * The wire's own limit on how long the io thread may sleep: the RX FIFO is 32 words (128 bytes), which is
 * 11 ms at 115200 but 0.43 ms at 3 Mbit/s (Geni's 3-byte granularity: 128 bytes). Above 1 Mbit/s the
 * backoff therefore stops at the busy poll (1 ms); at 115200 the old 16 ms cap stays, byte for byte.
 */
static uint32_t
bt_poll_max_us(void)
{
	if (bt_ble_fix_enabled()) {
		return BT_TTY_POLL_US;          /* M08: 1 ms RX poll keeps GATT FIFO drained */
	}
	return g_baud > 1000000 ? BT_TTY_POLL_US : BT_TTY_POLL_MAX_US;
}
/*
 * One outbound source's reassembly: the io thread reads t_outq and the kctl ring in chunks that
 * are not packet-aligned, so every packet is collected until its header's length is satisfied
 * and the filter sees it whole. A packet longer than BT_VSC_MAX (only a large ACL packet can be)
 * is passed unparsed after its header, so memory stays bounded. Separate state for tty and kctl
 * keeps a short packet from one source out of the other's.
 */
struct bt_vsc_tx {
	uint8_t pkt[BT_VSC_MAX];        /* one packet, from its type byte */
	uint32_t got;                   /* bytes in pkt, or bytes seen while streaming */
	uint32_t want;                  /* total packet bytes, once the header is complete */
	bool streaming;                 /* want > BT_VSC_MAX: the rest goes out unparsed */
};

static struct bt_vsc_tx g_vsc_tty, g_vsc_kctl;

/*
 * The controller reports scan-enabled to the first LE Set Scan Parameters after
 * firmware download. Stock hosts clear scan and initialize a random address
 * before setting parameters. Do that once, with a static-random address derived
 * from the actual NVM BD_ADDR. The original 0x200b is still forwarded and its
 * real result is never rewritten; only our two extra Command Completes are hidden.
 */
static void
bt_leinit_before_scan_params(struct bt_vsc_tx *tx, uint8_t *out, uint32_t *out_len)
{
	static const uint8_t disable_scan[7] = { 0x01, 0x0c, 0x20, 0x02, 0x00, 0x00, 0x00 };
	uint8_t set_random[10] = { 0x01, 0x05, 0x20, 0x06 };

	if (tx != &g_vsc_kctl || !g_leinit_enabled || g_leinit_sent ||
	    tx->got != 11 || tx->pkt[0] != BT_H4_CMD || bt_le16(tx->pkt + 1) != 0x200b ||
	    tx->pkt[3] != 7 || (tx->pkt[9] & 3) != 1) {
		return;
	}
	if ((bt_ble_fix_enabled() && (g_ble_adv_on || g_ble_rand_set || g_randaddr_pending)) ||
	    (g_adv_bridge_mode >= 2 && g_f47_bridge.hw_rand_addr_valid)) {
		g_leinit_sent = true;
		printf("vayu-bt: leinit: skipped (adv=%u rand_set=%u rand_pend=%u f47_rand=%u)\n",
		    g_ble_adv_on ? 1u : 0u, g_ble_rand_set ? 1u : 0u, g_randaddr_pending ? 1u : 0u,
		    g_f47_bridge.hw_rand_addr_valid ? 1u : 0u);
		return;
	}
	g_leinit_sent = true;
	if (!g_leinit_addr_valid) {
		printf("vayu-bt: leinit: no valid NVM BD_ADDR; not inventing a random address\n");
		return;
	}
	memcpy(set_random + 4, g_leinit_random_addr, 6);
	bt_vsc_tx_emit(out, out_len, disable_scan, sizeof(disable_scan));
	bt_vsc_tx_emit(out, out_len, set_random, sizeof(set_random));
	if (g_adv_bridge_mode >= 2) {
		vayu_f47_note_external_randaddr(&g_f47_bridge, g_leinit_random_addr);
	}
	vayu_bt_leinit_rx_reset(&g_leinit_rx);
	g_leinit_rx.active = true;
	printf("vayu-bt: leinit: real LE Scan Enable(0), then static-random address from NVM, "
	    "then the original 0x200b (one shot)\n");
}

/* The parameters of the LE commands the scan depends on, past every trace cap (bounded). */
static void
bt_le_cmd_log(const struct bt_vsc_tx *tx)
{
	uint16_t opcode;
	char hex[3 * 16 + 1];

	if ((!g_lelegacy_enabled && g_randaddr_mode == 0) || tx->got < 4 || tx->pkt[0] != BT_H4_CMD) {
		return;
	}
	opcode = bt_le16(tx->pkt + 1);
	if (opcode != 0x200b && opcode != 0x200c && opcode != 0x2005 && opcode != 0xfd48) {
		return;
	}
	if (g_le_cmd_logged >= BT_LE_CMD_LOG_MAX) {
		return;
	}
	g_le_cmd_logged++;
	bt_hex(hex, sizeof(hex), tx->pkt + 4, tx->got - 4 > 16 ? 16 : tx->got - 4);
	printf("vayu-bt: lecmd: %s %#06x params %s\n", tx == &g_vsc_kctl ? "kctl" : "tty",
	    (unsigned)opcode, hex);
}

/*
 * vayu_bt_randaddr: 0xfd48 01 <addr[6]> becomes the real LE Set Random Address 01 05 20 06
 * <addr[6]>. Both carry the address in HCI order (least significant octet first): bluetoothd
 * copies the LE_Address bytes unchanged (FUN_10012d970), and the last octet's top bits are 01
 * (resolvable private) in every trace, which is where Core Vol 6 Part B 1.3.2 puts them.
 */
static bool
bt_randaddr_tx(struct bt_vsc_tx *tx, uint8_t *out, uint32_t *out_len)
{
	uint8_t cmd[10] = { BT_H4_CMD, 0x05, 0x20, 0x06 };

	if (g_randaddr_mode == 0 || tx->got != 11 || tx->pkt[0] != BT_H4_CMD ||
	    bt_le16(tx->pkt + 1) != 0xfd48 || tx->pkt[3] != 7) {
		return false;
	}
	if (tx->pkt[4] != 0x01) {
		printf("vayu-bt: randaddr: 0xfd48 address type %#x is not random: left to the shim\n",
		    (unsigned)tx->pkt[4]);
		return false;
	}
	if (g_randaddr_pending) {
		printf("vayu-bt: randaddr: 0xfd48 while a 0x2005 is outstanding: left to the shim\n");
		return false;
	}
	memcpy(g_randaddr_addr, tx->pkt + 5, 6);
	memcpy(cmd + 4, g_randaddr_addr, 6);
	if (g_adv_bridge_mode != 0) {
		uint8_t pause_buf[16];
		uint32_t pause_len = 0;
		if (vayu_bt_adv_bridge_before_randaddr(&g_adv_bridge, g_randaddr_addr,
		    pause_buf, &pause_len, sizeof(pause_buf)) && pause_len != 0) {
			bt_vsc_tx_emit(out, out_len, pause_buf, pause_len);
			g_ble_adv_on = g_adv_bridge.hw_adv_on;
		}
	}
	g_randaddr_pending = true;
	g_randaddr_sent_us = bt_now_us();
	bt_vsc_tx_emit(out, out_len, cmd, sizeof(cmd));
	return true;
}

/* The io thread, each turn: a lost 0x2005 answer must not leave bluetoothd waiting 15 s. */
static void
bt_randaddr_poll(void)
{
	if (g_randaddr_reset_pending) {
		g_randaddr_reset_pending = false;
		g_randaddr_pending = false;
		g_randaddr_held = 0;
		return;
	}
	if (g_randaddr_pending && g_randaddr_held == 0 &&
	    bt_now_us() - g_randaddr_sent_us > BT_RANDADDR_TIMEOUT_US) {
		uint8_t event[8];
		uint32_t n;

		printf("vayu-bt: randaddr: no Command Complete for 0x2005 in 2 s\n");
		n = bt_randaddr_answer_fd48(0x01, event, 0);
		bt_inject_put(event, n);
	}
}

static void
bt_vsc_tx_feed(struct bt_vsc_tx *tx, const uint8_t *bytes, uint32_t count,
    const char *source, uint8_t *out, uint32_t *out_len)
{
	for (uint32_t i = 0; i < count; i++) {
		uint8_t byte = bytes[i];

		bt_h4_tx_byte(byte, source);    /* the existing trace, with its source tag */

		if (tx->got == 0) {
			switch (byte) {
			case BT_H4_CMD:
			case BT_H4_ACL:
			case BT_H4_SCO:
			case BT_H4_EVT:
				tx->pkt[0] = byte;
				tx->got = 1;
				tx->want = 0;
				tx->streaming = false;
				break;
			default:
				/* Not a packet type: bt6 sent it, so send it too. */
				bt_vsc_tx_emit(out, out_len, &byte, 1);
				break;
			}
			continue;
		}

		if (tx->streaming) {
			bt_vsc_tx_emit(out, out_len, &byte, 1);
			if (++tx->got == tx->want) {
				tx->got = 0;
				tx->want = 0;
				tx->streaming = false;
			}
			continue;
		}

		tx->pkt[tx->got++] = byte;
		if (tx->want == 0) {
			uint32_t want = 0;

			switch (tx->pkt[0]) {
			case BT_H4_CMD:
				if (tx->got >= 4) {
					want = 4u + tx->pkt[3];
				}
				break;
			case BT_H4_ACL:
				if (tx->got >= 5) {
					want = 5u + bt_le16(tx->pkt + 3);
				}
				break;
			case BT_H4_SCO:
				if (tx->got >= 4) {
					want = 4u + tx->pkt[3];
				}
				break;
			case BT_H4_EVT:
				if (tx->got >= 3) {
					want = 3u + tx->pkt[2];
				}
				break;
			}
			if (want == 0) {
				continue;
			}
			tx->want = want;
			if (want > BT_VSC_MAX) {
				/*
				 * Longer than the reassembly buffer: pass the header bytes and
				 * every further byte without parsing (logged once).
				 */
				if (!g_vsc_oversize_logged) {
					g_vsc_oversize_logged = true;
					printf("vayu-bt: vsc: a packet longer than %u bytes is "
					    "passed unparsed\n", (unsigned)BT_VSC_MAX);
				}
				tx->streaming = true;
				bt_vsc_tx_emit(out, out_len, tx->pkt, tx->got);
			}
		}
		if (tx->got == tx->want) {
			bt_leinit_before_scan_params(tx, out, out_len);
			if (!tx->streaming) {
				bt_le_cmd_log(tx);
			}
			if (!tx->streaming && g_adv_bridge_mode >= 2) {
				uint8_t f47_cmds[VAYU_F47_OUT_MAX];
				struct vayu_f47_tx_result f47_r = vayu_f47_handle_tx_cmd(&g_f47_bridge,
				    tx->pkt, tx->got, f47_cmds, sizeof(f47_cmds));
				if (f47_r.consumed) {
					if (f47_r.hci_len != 0) {
						bt_vsc_tx_emit(out, out_len, f47_cmds, f47_r.hci_len);
					}
					g_ble_adv_on = g_f47_bridge.hw_adv_on;
					g_ble_rand_set = g_f47_bridge.hw_rand_addr_valid;
					if ((f47_r.hci_len != 0 || f47_r.continuity_seen ||
					    (g_adv_bridge_mode >= 3 && !f47_r.is_rx_filter_noop)) && g_f47_logs < 64) {
						g_f47_logs++;
						printf("vayu-bt: f47_ble: op %#06x inst=%u ad_len=%u continuity=%s -> %uB legacy LE (adv=%u cc_st=%#x)\n",
						    (unsigned)f47_r.reply_opcode, (unsigned)f47_r.inst_id,
						    (unsigned)f47_r.ad_len, vayu_f47_continuity_name(f47_r.continuity_type),
						    (unsigned)f47_r.hci_len, g_f47_bridge.hw_adv_on ? 1u : 0u,
						    (unsigned)f47_r.reply_status);
					}
					bt_vsc_answer(f47_r.reply_opcode, BT_VSC_CC, f47_r.reply_status,
					    f47_r.reply_nparams, f47_r.reply_nparams != 0 ? &f47_r.reply_param0 : NULL);
					tx->got = 0;
					tx->want = 0;
					tx->streaming = false;
					continue;
				}
			} else if (!tx->streaming && g_adv_bridge_mode != 0) {
				uint8_t ab_cmds[VAYU_BT_ADV_OUT_MAX];
				uint32_t ab_len = 0;
				uint8_t ab_res = vayu_bt_adv_bridge_handle_cmd(&g_adv_bridge,
				    tx->pkt, tx->got, ab_cmds, &ab_len, sizeof(ab_cmds));
				if ((ab_res & VAYU_BT_ADV_RES_ACK_OK) != 0) {
					uint16_t ab_op = bt_le16(tx->pkt + 1);
					if ((ab_res & VAYU_BT_ADV_RES_EMITTED) != 0 && ab_len != 0) {
						bt_vsc_tx_emit(out, out_len, ab_cmds, ab_len);
						g_ble_adv_on = g_adv_bridge.hw_adv_on;
						if (g_adv_bridge_logs < 64) {
							g_adv_bridge_logs++;
							printf("vayu-bt: adv_bridge: %#06x/sub %#04x -> %uB legacy LE HCI "
							    "(adv=%u ad_len=%u continuity=%s)\n",
							    (unsigned)ab_op, tx->got > 4 ? (unsigned)tx->pkt[4] : 0u,
							    (unsigned)ab_len, g_adv_bridge.hw_adv_on ? 1u : 0u,
							    (unsigned)g_adv_bridge.adv_data_len,
							    g_adv_bridge.last_continuity_type >= 0 ?
							    bt_continuity_name(g_adv_bridge.last_continuity_type) : "none");
						}
					}
					if ((ab_res & VAYU_BT_ADV_RES_EMITTED) == 0 && ab_op == VAYU_BT_OP_APPLE_LE_META &&
					    tx->got > 5 && tx->pkt[4] == VAYU_FCE9_SUB_SET_ADV_EX &&
					    g_adv_bridge.last_sub32_first_nz >= 0 && g_adv_bridge_logs < 64) {
						g_adv_bridge_logs++;
						printf("vayu-bt: adv_bridge: 0xfce9/0x32 slot %u body_len=%u no-ad first_nz_off=%d\n",
						    (unsigned)tx->pkt[5], (unsigned)g_adv_bridge.last_sub32_len,
						    g_adv_bridge.last_sub32_first_nz);
					}
					/* Empty CC status 0 satisfies _BCM_SubOpcodeChecker (bcm_vsc.c) */
					bt_vsc_answer(ab_op, BT_VSC_CC, 0, 0, NULL);
					tx->got = 0;
					tx->want = 0;
					tx->streaming = false;
					continue;
				}
				vayu_bt_adv_bridge_note_host_cmd(&g_adv_bridge, tx->pkt, tx->got);
			}
			if (!tx->streaming && bt_randaddr_tx(tx, out, out_len)) {
				/* sent as a real 0x2005; the answer comes from the RX side */
			} else if (!tx->streaming &&
			    bt_vsc_tx_filter(tx->pkt, tx->got) == BT_VSC_PASS) {
				bt_vsc_tx_emit(out, out_len, tx->pkt, tx->got);
			}
			tx->got = 0;
			tx->want = 0;
			tx->streaming = false;
		}
	}
}

/* Reassemble one source's chunk, filter its packets, and send what was passed. */
static void
bt_vsc_tx_send(struct bt_vsc_tx *tx, const uint8_t *bytes, uint32_t count, const char *source)
{
	uint8_t out[BT_VSC_OUT_SIZE];
	uint32_t out_len = 0;

	bt_vsc_tx_feed(tx, bytes, count, source, out, &out_len);
	bt_vsc_tx_flush(out, &out_len);
}

/*
 * Step 9's one thread, and from here on the SE's only user: the probe's thread finishes after
 * bt_finish() and never calls bt_tx()/bt_rx() again. Each turn drains what the tty or the kctl
 * client queued and polls the controller once; a millisecond of delay() when neither moved a
 * byte, so an idle tty costs 1000 turns a second, not a busy spin.
 */
static void
vayu_bt_io_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint8_t in[BT_TTY_IO_SIZE];
	uint8_t out[BT_TTY_IO_SIZE + 8];

	/*
	 * Battery (owner, 2026-10-26: the phone drains in iOS): polling every millisecond wakes this
	 * core ~1000 times a second even with Bluetooth idle. After BT_TTY_IDLE_TURNS empty turns the
	 * interval doubles up to BT_TTY_POLL_MAX_US; any byte in either direction resets it to 1 ms.
	 * bluetoothd's command timeouts are seconds (HCI 10 s, VSC 15 s), so up to 16 ms is harmless;
	 * the RX FIFO (32 words = 128 bytes) holds ~11 ms at 115200, and RFR (hardware flow control,
	 * watermark rx_depth - 2) should hold the controller off if the FIFO fills while we sleep (not yet seen).
	 * At 3 Mbit/s (vayu_bt_baud) the same FIFO holds 0.43 ms, so the cap is the busy poll instead
	 * (bt_poll_max_us()); and while vayu_bt_ssp_fix owes a confirmation or vayu_bt_a2dp has a stream
	 * or a synchronous link live, the poll does not back off at all.
	 */
	uint32_t idle_turns = 0, poll_us = BT_TTY_POLL_US;

	while (!g_tty_io_stop) {
		struct tty *tp = g_tty;
		if (g_rx_fresh_request) {
			g_rx_fresh_request = false;
			g_rx_fresh_start = g_h4_rx.framer.in_packet;
			if (g_rx_fresh_start) {
				printf("vayu-bt: h4: a new client takes over inside a packet: its "
				    "stream starts at the next boundary\n");
			}
		}
		if (g_adv_bridge_reset_pending) {
			g_adv_bridge_reset_pending = false;
			vayu_bt_adv_bridge_reset(&g_adv_bridge, (uint8_t)(g_adv_bridge_mode == 1 ? 1 : 0));
			g_adv_bridge.airpods_floor = g_airpods_mode;
		}
		if (g_f47_reset_pending) {
			g_f47_reset_pending = false;
			vayu_f47_bridge_reset(&g_f47_bridge, (uint8_t)(g_adv_bridge_mode >= 2 ? g_adv_bridge_mode : 0));
			g_f47_bridge.airpods_floor = g_airpods_mode;
		}
		if (g_leinit_reset_pending) {
			vayu_bt_leinit_rx_reset(&g_leinit_rx);
			g_leinit_reset_pending = false;
			if (bt_ble_fix_enabled()) {
				g_leinit_sent = false; /* B05: re-arm one-shot LE init on reconnect */
			}
		}
		if (g_a2dp_reset_pending) {
			g_a2dp_reset_pending = false;
			if (g_a2dp) {
				bt_a2dp_reset();
			}
		}
		bt_randaddr_poll();
		bt_ssp_check_stall();
		bool moved = false;
		uint32_t n;

		if (tp != NULL) {
			uint32_t queued;

			tty_lock(tp);
			queued = (uint32_t)q_to_b(&tp->t_outq, in, BT_TTY_IO_SIZE);
			g_tty_tx_wanted = false;
			tty_unlock(tp);
			if (queued != 0) {
				if (g_vsc_mode == 0 && !g_leinit_enabled && g_randaddr_mode == 0 && g_olympic_all_bytes == 0 && g_adv_bridge_mode == 0) {
					for (uint32_t i = 0; i < queued; i++) {
						bt_h4_tx_byte(in[i], "tty");
					}
					if (!bt_tx_quiet(in, queued)) {
						printf("vayu-bt: tty: %u bytes from the tty were not "
						    "sent\n", queued);
					}
				} else {
					bt_vsc_tx_send(&g_vsc_tty, in, queued, "tty");
				}
				/*
				 * As ptcread does after draining t_outq (tty_dev.c:668-671): l_start
				 * is ttwwakeup for TTYDISC and wakes the writers once the queue fell
				 * to its low water mark.
				 */
				tty_lock(tp);
				(*linesw[tp->t_line].l_start)(tp);
				tty_unlock(tp);
				moved = true;
			}
		}

		/* The kctl client's bytes take the same H4 framer and the same SE. */
		{
			uint32_t queued = bt_kctl_tx_drain(in, bt_ble_fix_enabled() ?
			    BT_BLE_PAY_IO_CHUNK : BT_KCTL_IO_SIZE);

			if (queued != 0) {
				if (g_vsc_mode == 0 && !g_leinit_enabled && g_randaddr_mode == 0 && g_olympic_all_bytes == 0 && g_adv_bridge_mode == 0) {
					for (uint32_t i = 0; i < queued; i++) {
						bt_h4_tx_byte(in[i], "kctl");
					}
					if (!bt_tx_quiet(in, queued)) {
						printf("vayu-bt: kctl: %u bytes from the client "
						    "were not sent\n", queued);
					}
				} else {
					bt_vsc_tx_send(&g_vsc_kctl, in, queued, "kctl");
				}
				moved = true;
			}
		}

		/*
		 * vayu_bt_ssp_fix: a pairing answer the controller is waiting for goes out after this
		 * turn's own host bytes, so a host that answered for itself is never overtaken.
		 */
		bt_ssp_flush();

		n = bt_rx(in, BT_TTY_IO_SIZE, 0);
		if (n != 0) {
			bool wake_ack = false;
			uint32_t kept = bt_h4_rx_feed(in, n, out, &wake_ack);

			if (kept != 0) {
				bt_sc_rewrite(out, kept);
				bt_lf_rewrite(out, kept);
				bt_deliver_to_host(out, kept);
			}
			if (wake_ack) {
				uint8_t ack = BT_H4_WAKE_ACK;

				(void)bt_tx_quiet(&ack, 1);
			}
			moved = true;
		}
		/*
		 * The synthetic answers collected in the TX part of this turn go out here, where the
		 * controller's packet has ended (bt_inject_put says why). If the packet in flight
		 * never finishes, they go out anyway after the stall time: a lost answer is worse
		 * than a shifted parser for one packet.
		 */
		if (g_inject_reset_pending) {
			g_inject_reset_pending = false;
			g_inject_len = 0;
		}
		bt_inject_flush(false);
		if (g_inject_len != 0 && bt_now_us() - g_inject_since_us > BT_INJECT_STALL_US) {
			bt_inject_flush(true);
			moved = true;
		}
		if (!moved && !bt_ssp_tight() && !bt_audio_tight()) {
			/*
			 * t_oproc() ran since the queue was read (a write, a flush, TIOCSTART):
			 * look at the queue again instead of sleeping on it.
			 */
			if (g_tty_tx_wanted) {
				g_tty_tx_wanted = false;
				idle_turns = 0;
				poll_us = BT_TTY_POLL_US;
				continue;
			}
			if (++idle_turns > BT_TTY_IDLE_TURNS && poll_us < bt_poll_max_us()) {
				poll_us *= 2;
				if (poll_us > bt_poll_max_us()) {
					poll_us = bt_poll_max_us();
				}
			}
			delay(poll_us);
		} else {
			idle_turns = 0;
			poll_us = BT_TTY_POLL_US;
			if (!moved) {
				delay(BT_TTY_POLL_US);
			}
		}
	}
	thread_terminate(current_thread());
}

/*
 * Step 9: only after "step 8 done" (the controller has its firmware), make the tty and start its
 * thread, and leave everything else alone. Two devfs nodes share one dev_t, so either name opens
 * the same tty. The nodes are 0666 root:wheel because bluetoothd is not root.
 */
static bool
bt_tty_create(void)
{
	dev_t dev;

	g_tty = ttymalloc();
	if (g_tty == NULL) {
		printf("vayu-bt: tty: ttymalloc failed: no tty\n");
		return false;
	}
	g_tty_table[0] = g_tty;
	g_tty->t_line = TTYDISC;
	g_tty->t_oproc = bt_tty_oproc;
	g_tty->t_param = bt_tty_param;
	g_tty->t_timeout = 60;          /* ticks: a dead io thread must not hang a writer or a close */

	g_tty_major = cdevsw_add(-1, &bt_tty_cdevsw);
	if (g_tty_major < 0) {
		printf("vayu-bt: tty: cdevsw_add failed: no tty\n");
		goto fail;
	}
	/*
	 * spec_kqfilter() routes EVFILT_READ to EVFILTID_TTY only with this flag (spec_vnops.c:
	 * 863,872); cdevsw_add() itself leaves cdevsw_flags alone.
	 */
	if (cdevsw_setkqueueok(g_tty_major, &bt_tty_cdevsw, 0) != 0) {
		printf("vayu-bt: tty: cdevsw_setkqueueok failed: EVFILT_READ would not reach the tty\n");
		goto fail;
	}
	dev = makedev(g_tty_major, 0);
	g_tty_cu_node = devfs_make_node(dev, DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "cu.bluetooth");
	g_tty_uart_node = devfs_make_node(dev, DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666,
	    "uart.bluetooth");
	if (g_tty_cu_node == NULL || g_tty_uart_node == NULL) {
		printf("vayu-bt: tty: devfs_make_node failed: no tty\n");
		goto fail;
	}
	printf("vayu-bt: tty: /dev/cu.bluetooth and /dev/uart.bluetooth on major %d, mode 0666 (made at "
	    "start: bluetoothd may open it before the firmware is in; what it writes waits in t_outq "
	    "until step 9)\n", g_tty_major);
	return true;

fail:
	if (g_tty_cu_node != NULL) {
		devfs_remove(g_tty_cu_node);
		g_tty_cu_node = NULL;
	}
	if (g_tty_uart_node != NULL) {
		devfs_remove(g_tty_uart_node);
		g_tty_uart_node = NULL;
	}
	if (g_tty_major >= 0) {
		(void)cdevsw_remove(g_tty_major, &bt_tty_cdevsw);
		g_tty_major = -1;
	}
	g_tty_table[0] = NULL;
	ttyfree(g_tty);
	g_tty = NULL;
	return false;
}

/*
 * Step 9: only after "step 8 done" (the controller has its firmware), start the io thread on the
 * tty and the kernel control that bt_tty_create()/bt_kctl_create() made when the probe began
 * (bluetoothd starts at load and gives up when /dev/cu.bluetooth is not there), and leave
 * everything else alone. Until this thread runs nothing reads t_outq or the kctl TX ring, and
 * nothing reaches l_rint or the kctl client.
 */
static bool
bt_step9(void)
{
	thread_t thread;

	if (!g_step8_done) {
		printf("vayu-bt: step 9: step 8 did not finish: the tty stays dead\n");
		return false;
	}
	if (g_tty == NULL) {
		printf("vayu-bt: step 9: there is no tty (see the tty line at the start)\n");
		return false;
	}
	if (se_va == 0) {
		printf("vayu-bt: step 9: the SE is not mapped\n");
		return false;
	}
	if (g_baud != BT_TTY_BAUD && (g_fast_baud == 0 || g_baud != g_fast_baud)) {
		printf("vayu-bt: step 9: the UART is at %u baud, not %u\n", g_baud, (unsigned)BT_TTY_BAUD);
		return false;
	}
	if (g_baud != BT_TTY_BAUD) {
		printf("vayu-bt: step 9: the wire runs at %u baud (vayu_bt_baud); bluetoothd's %u is only what it "
		    "is told\n", g_baud, (unsigned)BT_TTY_BAUD);
	}
	if (g_a2dp) {
		uint64_t wire_kbit = (uint64_t)g_baud * 8 / 10 / 1000;

		printf("vayu-bt: a2dp: active HCI wire %u baud (%llu kbit/s payload, 8N1): %s\n",
		    (unsigned)g_baud, (unsigned long long)wire_kbit,
		    (uint64_t)g_baud * 8 / 10 >= 350000ull ?
		    "an A2DP stream fits the wire" :
		    "an A2DP stream of ~350 kbit/s does NOT fit this wire (vayu_bt_baud=3000000)");
	}
	printf("vayu-bt: step 9: the H4 tty and \"%s\" for bluetoothd\n", BT_KCTL_NAME);
	if (!g_rx_running || (bt_se_rd(SE_GENI_STATUS) & SE_STATUS_S_ACTIVE) == 0) {
		printf("vayu-bt: step 9: RX is not running: starting it\n");
		if (!bt_start_rx()) {
			return false;
		}
	}
	if (kernel_thread_start(vayu_bt_io_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("vayu-bt: step 9: the io thread cannot be started\n");
		return false;
	}
	thread_deallocate(thread);

	g_step9_ok = true;
	/* a connect that came early is asleep on this address (bt_kctl_connect) */
	wakeup(&g_step9_ok);
	tty_lock(g_tty);
	printf("vayu-bt: step 9: the tty and the kctl own the SE now (tty open now: %s); t_outq and "
	    "the kctl TX ring -> the controller, the controller -> l_rint and the kctl client\n",
	    (g_tty->t_state & TS_ISOPEN) ? "yes" : "no");
	tty_unlock(g_tty);
	if (g_kctl_ctlref[0] != NULL) {
		printf("vayu-bt: step 9 done: bluetoothd with BT_HCI_TRANSPORT=H4:POSIX:%s,115200, or "
		    "with no BT_HCI_TRANSPORT at all through \"%s\" (the POSIX driver's default); "
		    "H4 BT_BAUDRATE=%u for the tty\n", BT_KCTL_NAME, BT_KCTL_ALIAS_NAME,
		    (unsigned)BT_TTY_BAUD);
	} else {
		printf("vayu-bt: step 9 done: bluetoothd with BT_HCI_TRANSPORT=H4 BT_BAUDRATE=%u "
		    "(the kctl is not registered)\n", (unsigned)BT_TTY_BAUD);
	}
	return true;
}

/* ---- the end ----------------------------------------------------------------------------------- */

static void
bt_finish(void)
{
	uint32_t given = 0;

	/*
	 * Step 9's tty and kctl read the SE from their own thread and bluetoothd is about to
	 * connect or open: nothing may be cancelled and no rail may be given back. This is
	 * vayu_bt_keep=1 with a reason.
	 */
	if (g_step9_ok) {
		printf("vayu-bt: step 9: the tty/kctl have the SE: RX and the rails stay (as "
		    "vayu_bt_keep=1)\n");
		return;
	}
	if (g_keep) {
		printf("vayu-bt: kept (vayu_bt_keep=1)\n");
		return;
	}
	if (se_va != 0 && (bt_se_rd(SE_GENI_STATUS) & SE_STATUS_S_ACTIVE) != 0) {
		printf("vayu-bt: giving RX back: cancel the S command\n");
		(void)bt_cancel_s();
	}
	/*
	 * Our votes come from the application processors' RPMh client, the same one UEFI voted from:
	 * an "enable 0" would also take away a vote UEFI may have made (run 044646 gave all three
	 * back by default). So the rails stay on unless vayu_bt_giveback=1 asks for it.
	 */
	if (!g_giveback) {
		for (unsigned i = 0; i < BT_RAIL_COUNT; i++) {
			if (bt_rails[i].voted_on) {
				printf("vayu-bt: %s stays on (vayu_bt_giveback=0)\n", bt_rails[i].id);
			}
		}
		return;
	}
	for (unsigned i = 0; i < BT_RAIL_COUNT; i++) {
		struct bt_rail *r = &bt_rails[i];
		uint32_t addr4, value = 0;

		if (!r->voted_on) {
			continue;
		}
		addr4 = r->addr + 4;
		printf("vayu-bt: give %s back: enable 0 at %#x\n", r->id, addr4);
		if (!vayu_rpmh_send(&addr4, &value, 1, "vayu-bt")) {
			printf("vayu-bt: the vote that gives %s back did not report done\n", r->id);
		}
		given++;
	}
	if (given != 0) {
		printf("vayu-bt: rails we turned on are given back\n");
	} else {
		printf("vayu-bt: no rail was turned on by us\n");
		printf("vayu-bt: rails we turned on are given back\n");
	}
}

/* ---- the probe --------------------------------------------------------------------------------- */

/*
 * ---- S10: the local address and the "device tree" service bluetoothd reads ----------------------
 *
 * bluetoothd 16.5/17 asks IOKit for an IOService named "marconi-bt" and then "bluetooth", and reads
 * "local-mac-address" (6 bytes), "transport-encoding" and "transport-speed" from it (disassembly of
 * usr/sbin/bluetoothd: IOServiceNameMatching + IOServiceGetMatchingService +
 * IORegistryEntrySearchCFProperty(..., "IODeviceTree", ...)). Without the service and without
 * BT_DEVICE_ADDRESS it logs "Not a valid MAC address (all 00s)" and exits ("No bluetooth on this
 * device", nightly run 2026-11-01 on another kernel), and Settings never sees a radio. The service
 * itself is made in iokit/Kernel/vayu.bt.dt.cpp; here it is only fed the address, as early as the
 * probe can (bluetoothd is RunAtLoad and starts long before the firmware download ends), then again
 * from the controller's own Read_BD_ADDR in step 8.
 *
 * The early address is the NVM file's tag 2 -- the same bytes the controller reports after the
 * download (run 050558: Read_BD_ADDR returns the NVM tag-2 address), read here without patching
 * anything. FACT (2026-11-02): the nine stock crnv21.bin copies in work/ carry tag 2 all zeros, so
 * there the early publish is skipped and the service appears after step 8's Read_BD_ADDR (the
 * earlier runs' root image had a patched NVM, so Read_BD_ADDR answered a non-zero address there).
 * Either way the zero address is never published. The console keeps only the last two octets, as
 * the receipts do.
 */

static uint8_t g_dt_addr[6];            /* what the services carry now (HCI order) */
static bool g_dt_done;
static bool g_dt = false;               /* vayu_bt_dt=1: publish "marconi-bt"/"bluetooth"; 0 (default) none */
static bool g_dt_said;

#define BT_DT_TRANSPORT_H4      1       /* bluetoothd's transport-encoding: H4 over the POSIX driver */

/* tag 2 of a crnv*.bin, read-only: the outer TLV (type 4 or 2) and the 4-byte tag headers. */
static bool
bt_nvm_bd_addr(const uint8_t *data, uint64_t size, uint8_t out[6])
{
	uint32_t at, end;

	if (size < 8) {
		return false;
	}
	switch (data[0]) {
	case QCA_TLV_TYPE_MULTI:
		if (data[4] != QCA_TLV_TYPE_SINGLE) {
			return false;
		}
		at = 8;
		end = at + bt_le24(data + 5);
		break;
	case QCA_TLV_TYPE_SINGLE:
		at = 4;
		end = at + bt_le24(data + 1);
		break;
	default:
		return false;
	}
	if (end > size) {
		return false;
	}
	while (at + QCA_TAG_HEADER <= end) {
		uint16_t id = bt_le16(data + at);
		uint16_t len = bt_le16(data + at + 2);
		const uint8_t *tag = data + at + QCA_TAG_HEADER;
		bool zero = true, ones = true;

		if (at + QCA_TAG_HEADER + len > end) {
			return false;
		}
		if (id == QCA_TAG_ID_BD_ADDR && len >= 6) {
			for (unsigned i = 0; i < 6; i++) {
				if (tag[i] != 0) {
					zero = false;
				}
				if (tag[i] != 0xff) {
					ones = false;
				}
			}
			if (zero || ones) {
				return false;
			}
			memcpy(out, tag, 6);
			return true;
		}
		at += QCA_TAG_HEADER + len;
	}
	return false;
}

/* All zeros (the ROM default before the NVM, and a stock crnv21.bin's tag 2) or all ones is not an
 * address: publishing it would put bluetoothd back on "Not a valid MAC address (all 00s)". */
static bool
bt_addr_valid(const uint8_t addr[6])
{
	bool zero = true, ones = true;

	for (unsigned i = 0; i < 6; i++) {
		if (addr[i] != 0) {
			zero = false;
		}
		if (addr[i] != 0xff) {
			ones = false;
		}
	}
	return !zero && !ones;
}

/* Publish (or update) the two services; one pair of lines per distinct address. */
static void
bt_dt_publish(const uint8_t addr[6], const char *source)
{
	bool same;

	if (!g_dt) {
		if (!g_dt_said) {
			g_dt_said = true;
			printf("vayu-bt: S10 dt: off (vayu_bt_dt=0, the default): no \"marconi-bt\"/"
			    "\"bluetooth\" service, so bluetoothd keeps the boot-arg/plist address and "
			    "opens the POSIX transport (com.vayu.bt.uart) before any boot script; "
			    "vayu_bt_dt=1 restores the S10 path\n");
		}
		return;
	}
	if (!bt_addr_valid(addr)) {
		printf("vayu-bt: S10 dt: %s gives %02x:%02x:%02x:%02x:%02x:%02x: not an address, "
		    "nothing published\n", source, (unsigned)addr[0], (unsigned)addr[1],
		    (unsigned)addr[2], (unsigned)addr[3], (unsigned)addr[4], (unsigned)addr[5]);
		return;
	}
	same = g_dt_done && memcmp(addr, g_dt_addr, 6) == 0;
	if (!vayu_bt_dt_publish(addr, BT_DT_TRANSPORT_H4, BT_TTY_BAUD)) {
		printf("vayu-bt: S10 dt: the IOService was NOT published (no platform or no attach)\n");
		return;
	}
	g_dt_done = true;
	memcpy(g_dt_addr, addr, 6);
	if (same) {
		return;
	}
	printf("vayu-bt: S10 dt: IOService \"marconi-bt\" and \"bluetooth\": local-mac-address 6 bytes, "
	    "transport-encoding %u (H4), transport-speed %u, from %s\n", (unsigned)BT_DT_TRANSPORT_H4,
	    (unsigned)BT_TTY_BAUD, source);
	if (g_nv_mac) {
		printf("vayu-bt: S10 mac: %02x:%02x:%02x:**:**:** (%s)\n", (unsigned)addr[5], (unsigned)addr[4],
		    (unsigned)addr[3], source);
		return;
	}
	printf("vayu-bt: S10 mac: xx:xx:xx:xx:%02x:%02x (%s, HCI order %02x:%02x:%02x:%02x:%02x:%02x)\n",
	    (unsigned)addr[5], (unsigned)addr[4], source, (unsigned)addr[0], (unsigned)addr[1],
	    (unsigned)addr[2], (unsigned)addr[3], (unsigned)addr[4], (unsigned)addr[5]);
}

/* The NVM file, before the controller has answered anything: what bluetoothd's first start needs. */
static void
bt_dt_publish_early(void)
{
	static const char *const names[] = { "crnv21.bin", "crnv20.bin", "crnv01.bin" };
	uint8_t addr[6];

	if (!g_dt) {
		bt_dt_publish(NULL, "vayu_bt_dt=0");    /* the one line, then nothing */
		return;
	}
	if (g_nv_mac_valid) {
		bt_dt_publish(g_nv_mac_addr, "fw/bt_mac");     /* (what step 8 puts in tag 2: Read_BD_ADDR will say the same) */
		return;
	}
	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		uint64_t size = 0;
		const uint8_t *nvm = hakios_image_file("fw", names[i], &size, NULL);

		if (nvm != NULL && bt_nvm_bd_addr(nvm, size, addr)) {
			bt_dt_publish(addr, names[i]);
			return;
		}
	}
	printf("vayu-bt: S10 dt: no BD address in fw/crnv{21,20,01}.bin; the service follows the "
	    "controller's Read_BD_ADDR\n");
}

static void
vayu_bt_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint32_t reached = 0;

	printf("vayu-bt: %u step(s) asked of 9, waiting %u s before step 1\n", g_level, g_wait_s);
	if (g_nv_mac) {
		bt_nv_mac_load();
	}
	if (g_level >= 9) {
		(void)bt_tty_create();
		(void)bt_kctl_create();
		/* bluetoothd is RunAtLoad: both the node and the address must exist before step 1, not
		 * after the ~22 s firmware download */
		bt_dt_publish_early();
	}
	bt_sleep_ms((uint64_t)g_wait_s * 1000);

	if (!bt_step1()) {
		goto end;
	}
	reached = 1;
	if (g_level < 2) {
		goto end;
	}
	if (!bt_step2()) {
		goto end;
	}
	reached = 2;
	if (g_level < 3) {
		goto end;
	}
	if (!bt_step3()) {
		goto end;
	}
	reached = 3;
	if (g_level < 4) {
		goto end;
	}
	if (!bt_step4()) {
		goto end;
	}
	reached = 4;
	if (g_level < 5) {
		goto end;
	}
	if (!bt_step5()) {
		goto end;
	}
	reached = 5;
	if (g_level < 6) {
		goto end;
	}
	if (!bt_step6()) {
		goto end;
	}
	reached = 6;
	if (g_level < 7) {
		goto end;
	}
	if (!bt_step7()) {
		goto end;
	}
	reached = 7;
	if (g_level < 8) {
		goto end;
	}
	if (!bt_step8()) {
		goto end;
	}
	reached = 8;
	if (g_level < 9) {
		goto end;
	}
	if (!bt_step9()) {
		goto end;
	}
	reached = 9;
end:
	bt_finish();
	printf("vayu-bt: done (reached step %u of %u)\n", reached, g_level);
	thread_terminate(current_thread());
}

void
vayu_bt_init(void)
{
	thread_t thread;
	uint32_t level = 0, value;
	bool have_a2dp = false, have_vsc_dup = false, sco_wanted = false;

	if (!PE_parse_boot_argn("vayu_bt", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (level > 9) {
		printf("vayu-bt: only steps 1..9 exist: doing 9 of %u\n", level);
		level = 9;
	}
	g_level = level;

	value = 20;
	if (PE_parse_boot_argn("vayu_bt_wait", &value, sizeof(value))) {
		g_wait_s = value;
	}
	value = 1;
	if (PE_parse_boot_argn("vayu_bt_rails", &value, sizeof(value))) {
		g_rails = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_cts", &value, sizeof(value))) {
		g_cts = value != 0;
	}
	value = 1;
	if (PE_parse_boot_argn("vayu_bt_fw_cts", &value, sizeof(value))) {
		g_fw_cts = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_ibs", &value, sizeof(value))) {
		g_ibs = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_keep", &value, sizeof(value))) {
		g_keep = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_trace", &value, sizeof(value))) {
		g_bt_trace = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_giveback", &value, sizeof(value))) {
		g_giveback = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_baud", &value, sizeof(value)) && value != 115200 && value != 0) {
		if (vayu_bt_qca_baud_code(value) == VAYU_BT_QCA_BAUD_NONE) {
			printf("vayu-bt: vayu_bt_baud=%u: only 3000000 (or 115200) is known here: the wire stays at "
			    "115200\n", (unsigned)value);
		} else {
			g_fast_baud = value;
		}
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_leinit", &value, sizeof(value))) {
		g_leinit_enabled = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_leanswer", &value, sizeof(value))) {
		g_leanswer_enabled = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_lelegacy", &value, sizeof(value))) {
		g_lelegacy_enabled = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_randaddr", &value, sizeof(value))) {
		g_randaddr_mode = value > 2 ? 2 : value;
	}
	{
		uint32_t f38 = 0, f38_u = 0, f39 = 0, f47 = 0, ab = 0;
		if ((PE_parse_boot_argn("vayu_airdrop_f38", &f38, sizeof(f38)) && f38 != 0) ||
		    (PE_parse_boot_argn("vayu_f38", &f38_u, sizeof(f38_u)) && f38_u != 0) ||
		    (PE_parse_boot_argn("vayu_f39_net", &f39, sizeof(f39)) && f39 != 0)) {
			ab = 1;
		}
		if (PE_parse_boot_argn("vayu_airdrop_f47", &f47, sizeof(f47)) && f47 != 0) {
			ab = 3;
		}
		{
			uint32_t ap = 0;
			bool has_ab = PE_parse_boot_argn("vayu_bt_adv_bridge", &ab, sizeof(ab));
			if (PE_parse_boot_argn("vayu_bt_airpods", &ap, sizeof(ap)) && ap != 0) {
				g_airpods_mode = true;
				if (!has_ab && ab == 0) {
					ab = 1;
				}
			}
		}
		g_adv_bridge_mode = ab > 3 ? 3 : ab;
		vayu_bt_adv_bridge_reset(&g_adv_bridge, (uint8_t)(g_adv_bridge_mode == 1 ? 1 : 0));
		g_adv_bridge.airpods_floor = g_airpods_mode;
		vayu_f47_bridge_reset(&g_f47_bridge, (uint8_t)(g_adv_bridge_mode >= 2 ? g_adv_bridge_mode : 0));
		g_f47_bridge.airpods_floor = g_airpods_mode;
		if (g_airpods_mode) {
			printf("vayu-bt: airpods: vayu_bt_airpods=1 (ext_adv 0x0d=on, adv_bridge=%u, tx_floor>=100ms)\n",
			    (unsigned)g_adv_bridge_mode);
		}
		if (g_adv_bridge_mode >= 2) {
			g_lelegacy_enabled = true;
			if (g_randaddr_mode < 2) {
				g_randaddr_mode = 2;
			}
			printf("vayu-bt: f47_ble: mode %u (0xfd48..0xfd4e multi-adv -> legacy LE 0x2005/0x2006/0x2008/0x2009/0x200a; "
			    "vayu_airdrop_f47=%u)\n", (unsigned)g_adv_bridge_mode, (unsigned)f47);
		} else if (g_adv_bridge_mode != 0) {
			printf("vayu-bt: adv_bridge: mode %u (0xfce9/0xfd54 -> legacy LE 0x2006/0x2008/0x200a; "
			    "vayu_airdrop_f38=%u)\n", (unsigned)g_adv_bridge_mode, (unsigned)f38);
		}
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_le_trace", &value, sizeof(value))) {
		g_le_trace = value > 2 ? 2 : value;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_le_probe", &value, sizeof(value))) {
		g_le_probe = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_vsc_truth", &value, sizeof(value))) {
		g_vsc_truth = value > 2 ? 2 : value;
	}
	if (PE_parse_boot_argn("vayu_bt_dt", &value, sizeof(value))) {
		g_dt = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_nv_mac", &value, sizeof(value))) {
		g_nv_mac = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_ssp_fix", &value, sizeof(value))) {
		g_ssp_fix = value != 0;
	} else if (PE_parse_boot_argn("vayu_bt_ssp", &value, sizeof(value))) {
		g_ssp_fix = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_ssp_mode", &value, sizeof(value))) {
		g_ssp_mode = value != 0;
	}
	/*
	 * vayu_bt_ssp_io/auth/keys/passkey/pin/reject are read only with ssp_fix=1: without it this
	 * section makes no answer, keeps no key and prints nothing.
	 */
	if (g_ssp_fix) {
		value = BT_SSP_IO_DISPLAY_YES_NO;
		if (PE_parse_boot_argn("vayu_bt_ssp_io", &value, sizeof(value))) {
			g_ssp_io = value > 4 ? BT_SSP_IO_DISPLAY_YES_NO : value;
			if (value > 4) {
				printf("vayu-bt: ssp: vayu_bt_ssp_io=%u is not an IO capability (0..4): "
				    "using %u\n", (unsigned)value, (unsigned)g_ssp_io);
			}
		}
		value = BT_SSP_AUTH_GENERAL_MITM;
		if (PE_parse_boot_argn("vayu_bt_ssp_auth", &value, sizeof(value))) {
			g_ssp_auth = value > 5 ? BT_SSP_AUTH_GENERAL_MITM : value;
			if (value > 5) {
				printf("vayu-bt: ssp: vayu_bt_ssp_auth=%u is not an authentication "
				    "requirement (0..5): using %u\n", (unsigned)value,
				    (unsigned)g_ssp_auth);
			}
		}
		value = BT_SSP_KEYS_MAX;
		if (PE_parse_boot_argn("vayu_bt_ssp_keys", &value, sizeof(value))) {
			g_ssp_keys = value > BT_SSP_KEYS_MAX ? BT_SSP_KEYS_MAX : value;
		}
		value = BT_SSP_PASSKEY_NONE;
		if (PE_parse_boot_argn("vayu_bt_ssp_passkey", &value, sizeof(value))) {
			g_ssp_passkey = value > BT_SSP_PASSKEY_MAX ? BT_SSP_PASSKEY_MAX : value;
			if (value > BT_SSP_PASSKEY_MAX) {
				printf("vayu-bt: ssp: vayu_bt_ssp_passkey=%u is not a passkey: using "
				    "%u\n", (unsigned)value, (unsigned)g_ssp_passkey);
			}
		}
		value = 0;
		if (PE_parse_boot_argn("vayu_bt_ssp_reject", &value, sizeof(value))) {
			g_ssp_rejects_left = value;
		}
		{
			char pin[BT_SSP_PIN_MAX + 1];

			if (PE_parse_boot_argn("vayu_bt_ssp_pin", pin, sizeof(pin))) {
				uint32_t length = 0;

				while (pin[length] != 0 && length < BT_SSP_PIN_MAX) {
					g_ssp_pin[length] = (uint8_t)pin[length];
					length++;
				}
				g_ssp_pin_len = length;
			}
		}
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_a2dp", &value, sizeof(value))) {
		have_a2dp = true;
		g_a2dp = value != 0;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_sco_mic", &value, sizeof(value)) && value != 0) {
		sco_wanted = true;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_sco", &value, sizeof(value)) && value != 0) {
		sco_wanted = true;
	}
	if (sco_wanted && !have_a2dp) {
		g_a2dp = true;
		printf("vayu-bt: a2dp: enabled passively for vayu_bt_sco/vayu_bt_sco_mic (publishes SCO/A2DP "
		    "state to vayu_audio; disable with vayu_bt_a2dp=0)\n");
	} else if (sco_wanted && !g_a2dp) {
		printf("vayu-bt: a2dp: explicit vayu_bt_a2dp=0 disables SCO/A2DP H4 observer "
		    "(vayu_bt_audio_state will stay inactive)\n");
	}
	if (g_lelegacy_enabled && g_leanswer_enabled) {
		printf("vayu-bt: lelegacy: vayu_bt_leanswer=1 ignored (this test needs the real answers)\n");
		g_leanswer_enabled = false;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_vsc_olympic", &value, sizeof(value))) {
		if (value > sizeof(g_olympic_zeros)) {
			printf("vayu-bt: vayu_bt_vsc_olympic=%u: at most %u answer bytes exist; "
			    "using %u\n", (unsigned)value, (unsigned)sizeof(g_olympic_zeros),
			    (unsigned)sizeof(g_olympic_zeros));
			value = (uint32_t)sizeof(g_olympic_zeros);
		}
		g_olympic_bytes = (uint8_t)value;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_vsc_olympic_all", &value, sizeof(value))) {
		if (value > sizeof(g_olympic_zeros)) {
			printf("vayu-bt: vayu_bt_vsc_olympic_all=%u: at most %u answer bytes exist; using %u\n",
			    (unsigned)value, (unsigned)sizeof(g_olympic_zeros), (unsigned)sizeof(g_olympic_zeros));
			value = (uint32_t)sizeof(g_olympic_zeros);
		}
		g_olympic_all_bytes = (uint8_t)value;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_vsc_dup", &value, sizeof(value))) {
		have_vsc_dup = true;
		if (value > sizeof(g_dup_zeros)) {
			printf("vayu-bt: vayu_bt_vsc_dup=%u: at most %u answer bytes exist; using %u\n",
			    (unsigned)value, (unsigned)sizeof(g_dup_zeros),
			    (unsigned)sizeof(g_dup_zeros));
			value = (uint32_t)sizeof(g_dup_zeros);
		}
		g_dup_bytes = (uint8_t)value;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_vsc_fill", &value, sizeof(value))) {
		if (value > sizeof(g_vsc_zeros)) {
			printf("vayu-bt: vayu_bt_vsc_fill=%u: at most %u answer bytes exist; "
			    "using %u\n", (unsigned)value, (unsigned)sizeof(g_vsc_zeros),
			    (unsigned)sizeof(g_vsc_zeros));
			value = (uint32_t)sizeof(g_vsc_zeros);
		}
		g_vsc_fill = (uint8_t)value;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_vsc_cal", &value, sizeof(value))) {
		if (value > BT_VSC_MAX_PARAMS) {
			printf("vayu-bt: vayu_bt_vsc_cal=%u: at most %u bytes fit the answer; using %u\n",
			    (unsigned)value, (unsigned)BT_VSC_MAX_PARAMS,
			    (unsigned)BT_VSC_MAX_PARAMS);
			value = BT_VSC_MAX_PARAMS;
		}
		g_cal_bytes = (uint8_t)value;
	}
	value = 0;
	if (PE_parse_boot_argn("vayu_bt_vsc", &value, sizeof(value))) {
		if (value > 2) {
			printf("vayu-bt: vayu_bt_vsc=%u: only 0, 1 and 2 exist; using 2\n",
			    (unsigned)value);
			value = 2;
		}
		g_vsc_mode = value;
	}
	if (!have_vsc_dup && g_a2dp && g_vsc_mode != 0 && g_olympic_all_bytes == 0) {
		g_dup_bytes = (uint8_t)sizeof(g_dup_zeros);
	}
	if (g_vsc_mode != 0) {
		printf("vayu-bt: vsc: mode %u (%s); vendor opcodes are OGF 0x3f, %u rule(s)\n",
		    (unsigned)g_vsc_mode,
		    g_vsc_mode == 1 ? "table answers, unlisted pass to the chip" :
		    "table answers, unlisted get a CC status 0", (unsigned)BT_VSC_RULE_COUNT);
		printf("vayu-bt: vsc: 0xfd1b (BD_VSC_FACTORY_CAL_READ_TABLE) answered with CC status 0 "
		    "and %u zero byte(s)%s\n", (unsigned)g_cal_bytes,
		    g_cal_bytes == 0 ? " (the old empty body: bluetoothd will stall on it)" : "");
		printf("vayu-bt: vsc: 0xfce9 (LE_META) answered with the status alone (an empty body, "
		    "or the sub-opcode check drops it); 0xfce2/0x0d (OLYMPIC_READ_PROFILING_STATS) "
		    "with CC status 0 and %u zero byte(s)\n", (unsigned)sizeof(g_prof_zeros));
		if (g_olympic_bytes != 0 && g_olympic_all_bytes == 0) {
			printf("vayu-bt: vsc: 0xfce2/0x15 (Olympic antenna) answered with CC status 0 "
			    "and %u zero byte(s): an experiment, see bt_vsc_rules\n",
			    (unsigned)g_olympic_bytes);
		}
		if (g_dup_bytes != 0 && g_olympic_all_bytes == 0) {
			printf("vayu-bt: vsc: 0xfce2/0x36 (RETAIN_LE_SCAN_DUPLICATES_ON_START) answered with CC "
			    "status 0 and %u zero byte(s) (%s)\n", (unsigned)g_dup_bytes,
			    have_vsc_dup ? "vayu_bt_vsc_dup" :
			    "default for vayu_bt_a2dp/vayu_bt_sco_mic; override with vayu_bt_vsc_dup=0");
		}
		if (g_vsc_fill != 0) {
			printf("vayu-bt: vsc: an unlisted vendor command is answered with CC status 0 "
			    "and %u zero byte(s) (vayu_bt_vsc_fill)\n", (unsigned)g_vsc_fill);
		}
	}
	if (g_olympic_all_bytes != 0) {
		printf("vayu-bt: vsc: every 0xfce2 (Olympic) sub-command but 0x0d answered with CC status 0 and %u "
		    "byte(s), the sub-command echoed then zeros (vayu_bt_vsc_olympic_all, an experiment)\n",
		    (unsigned)g_olympic_all_bytes);
	}
	if (g_leinit_enabled) {
		printf("vayu-bt: leinit: enabled (one-shot real LE init before first random-address 0x200b)\n");
	}
	if (g_lelegacy_enabled) {
		printf("vayu-bt: lelegacy: enabled (LE features 12/13 hidden in 0x2003; no local answers)\n");
	}
	if (g_le_trace != 0) {
		printf("vayu-bt: le trace=%u: %s, and whether an advertising-data command carries AD 0xFF company 0x004C (the Continuity type is named, never the payload)\n",
		    (unsigned)g_le_trace, g_le_trace >= 2 ? "every LE command is traced" :
		    "the AirDrop-relevant LE commands are traced");
	}
	if (g_le_probe) {
		printf("vayu-bt: le probe: on: the LE capability probe runs after step 8 (its own answers, one empty advertising set and one passive scan, both closed again)\n");
	}
	if (g_vsc_truth != 0) {
		printf("vayu-bt: vsc truth=%u: an unlisted vendor opcode is answered status %#x%s\n",
		    (unsigned)g_vsc_truth, (unsigned)BT_VSC_UNKNOWN,
		    g_vsc_truth >= 2 ? ", and 0xfce9 (LE_META/ADV_PCF) too" : "");
	}
	if (g_randaddr_mode != 0) {
		printf("vayu-bt: randaddr: mode %u (0xfd48 type 1 -> real 0x2005; its status answers 0xfd48)\n",
		    (unsigned)g_randaddr_mode);
	}
	if (g_leanswer_enabled) {
		printf("vayu-bt: leanswer: enabled (0x2007/0x200b/0x200c answered locally if the controller "
		    "refuses; the real refusal is still traced)\n");
	}
	if (g_ssp_fix) {
		printf("vayu-bt: ssp: on: 0x31 -> 0x042b (IO capability %u, authentication %u), 0x17 -> "
		    "0x040b/0x040c, 0x33 -> 0x042c/0x042d, 0x34 -> 0x042e/0x042f, 0x16 -> 0x040d/0x040e; "
		    "%u key(s) kept, %u confirmation(s) to refuse\n", (unsigned)g_ssp_io,
		    (unsigned)g_ssp_auth, (unsigned)g_ssp_keys, (unsigned)g_ssp_rejects_left);
	}
	if (g_a2dp) {
		uint32_t hci_baud = g_fast_baud != 0 ? g_fast_baud : BT_TTY_BAUD;
		uint64_t wire_kbit = (uint64_t)hci_baud * 8 / 10 / 1000;

		printf("vayu-bt: a2dp: on: L2CAP/AVDTP and SBC are named, the media of the last second is "
		    "measured against %u baud (%llu kbit/s payload, 8N1); %s\n", (unsigned)hci_baud,
		    (unsigned long long)wire_kbit,
		    (uint64_t)hci_baud * 8 / 10 >= 350000ull ? "an A2DP stream fits the wire" :
		    "an A2DP stream of ~350 kbit/s does NOT fit this wire (vayu_bt_baud=3000000)");
	}

	if (kernel_thread_start(vayu_bt_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("vayu-bt: the probe's thread cannot be started\n");
		return;
	}
	thread_deallocate(thread);
}

/* The tee (see the top): the line into the loader's log, then printf's console when interrupts are on. */
#undef printf
static int
bt_printf(const char *format, ...)
{
	char line[320];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	for (const char *c = line; *c != 0; c++) {
		loader_log_putc(*c);
	}
	if (ml_get_interrupts_enabled()) {
		printf("%s", line);
	}
	return length;
}
