/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * argument keeps its 8796 name), the driver starts from its own VAYU_HOOK after /dev is up (bsd/sys/vayu_12377_abi.h)
 * and registers vayu_venus_quiesce() itself (bsd/sys/vayu_loader.h), where the 8796 line called vayu_venus_init()
 * from bsd/dev/hakios.input.c and vayu_venus_quiesce() by name from osfmk/arm64/loader_return.c. Its two blocks of
 * shared memory are A-K3's write-back DMA memory now (sys/vayu_dma_compat.h), not a VM_WIMG_WCOMB alias; see the
 */
/*
 * The hardware video encoder of the POCO X3 Pro (vayu, SM8150-AC): Venus / IRIS1,
 * bsd/dev/vayu_venus.c.
 *
 * vayu_venus_init() starts a kernel thread. Nothing at all is touched unless boot-arg
 * vayu_venus27 is at least 1 (and vayu27=1, which runs the driver's hook at all).
 *
 * Milestone M1 (vayu_venus27=1) does, in this order, and only logs:
 *
 *   1. the shared RPMh votes "mmcx.lvl" and "mx.lvl" (raised once, never given back: they
 *      are the whole multimedia island's, as the display's and the camera's are), and the
 *      video path's four RPMh BCM votes -- MM3 (the two video masters), SH0 (LLCC), MC0
 *      (DDR) and ACV (the DDR corner) -- which nothing in this file can replace: without
 *      them the ARM9 cannot fetch its image. MM3 is the video's own and is given back;
 *      SH0/MC0/ACV are the whole system's memory path and are only ever raised here;
 *   2. GCC's video AHB/XO/AXI branch clocks, video_cc's XO branch, the mvsc GDSC and (only
 *      if vayu_venus_gdsc asks for it) the mvs0/mvs1 GDSCs with the wrapper's MMCC
 *      power-control handshake. mvs0/mvs1 are hardware-triggered on this phone
 *      ("qcom,support-hw-trigger"): HW_CONTROL is cleared to switch them and set again
 *      afterwards, as the vendor GDSC driver does. This is the k25 order, and it is what
 *      vayu_venus_pwr=0 keeps; on the phone it stopped at the mvs0 MMCC handshake, whose
 *      status (0xaa0e0090) read 0 and never set bit 1. vayu_venus_pwr=1..3 change the order
 *      and/or the handshake's polarity for the next run (see sys/vayu_venus_pwr.h);
 *   3. video_cc's PLL0 (Trion, 2 x the wanted iris rate) and the iris_clk_src RCG, then
 *      the iris AHB and mvsc core branches;
 *   4. venus.mdt + venus.bNN through vayu_pas.c's PAS loader (INIT_IMAGE, MEM_SETUP, the
 *      image written and read back), then PAS AUTH_AND_RESET (pas-id 9);
 *   5. the three HFI queues and the SFR, 38 MB of contiguous memory behind our own apps-
 *      SMMU context (SID 0x2300 / mask 0x60 as this phone's live DT says, IOVA
 *      0x25800000), write-back memory that this side syncs by hand (sys/vayu_dma_compat.h);
 *   6. UC_REGION_ADDR/SIZE, CPU_CS_SCIACMDARG1/2, SFR_ADDR, VIDC_CTRL_INIT, the host-to-
 *      firmware doorbell, and (vayu_venus_hfi=1) a bounded poll for HFI_MSG_SYS_INIT;
 *   7. (vayu_venus_hfi=1) HFI debug config, the codec power-plane property, the firmware
 *      image version and a SYS_PING; the version string is logged if the firmware answers;
 *   8. with vayu_venus27=2: a buffer pool right after the HFI block (IOVA 0x27e00000) in the
 *      same SMMU context, one encode session (SESSION_INIT, SET_PROPERTY, the firmware's
 *      BUFFER_REQUIREMENTS, SET_BUFFERS, LOAD_RESOURCES, START), one generated NV12 frame
 *      through EMPTY_BUFFER/FILL_BUFFER, and the bitstream: its NAL units, the first 64
 *      bytes in hex, and /private/var/tmp/venus_out.h265 if that file can be written;
 *   9. everything down again in reverse (PAS shutdown first, then the SMMU, the queues and
 *      the pool, the clocks, PLL0 and the GDSCs, then the video NoC's MM3 vote; SH0/MC0/ACV
 *      are left up). The two RPMh rails are shared and stay up.
 *
 * The firmware-to-host interrupt is MASKED in the wrapper (WRAPPER_INTR_MASK = 0) and the
 * message queue is polled: no GIC handler exists yet, and a level line left asserted by the
 * firmware on an unhandled SPI is a boot hazard. M2 keeps that rule; the GIC handler for
 * SPI 174 is later work.
 *
 * Boot-args (nothing at all unless vayu_venus27 is at least 1, and vayu27=1):
 *   vayu_venus27=1      M1 (power, PAS, the queues behind our SMMU, VIDC_CTRL_INIT)
 *   vayu_venus27=2      M1 and one NV12 frame to HEVC/H.264 (M2/M3)
 *   vayu_venus_hfi=1    M1 asks the firmware for SYS_INIT, its version and a ping: the HFI handshake needs
 *                       uncached shared memory, which xnu-12377 does not give a driver yet (the queue indices
 *                       share a cache line with ours, sys/vayu_dma_compat.h rule 3), so it is off by default
 *   vayu_venus_wait=MS  every HFI wait, default 3000 ms (100..30000)
 *   vayu_venus_secs=S   kept up after M1 succeeds, for late messages, default 2 (0..30)
 *   vayu_venus_rails=0  no RPMh vote at all (default 1: mmcx.lvl and mx.lvl)
 *   vayu_venus_level=N  that vote's RPMh level, default 384 (TURBO)
 *   vayu_venus_bcm=0    no video NoC/DDR BCM votes (default 1: MM3, SH0, MC0, ACV)
 *   vayu_venus_pwr=N    the power-up order and the MMCC handshake of the domains, one per run:
 *                       0 the k25 order, MMCC control <- 0, a missing ack is fatal (default);
 *                       1 clocks first (GCC AXI/XO, video_cc XO, PLL0, iris RCG, iris AHB,
 *                         mvsc/mvs0/mvs1 core), then the GDSCs, MMCC control <- 1, a missing
 *                         ack logged and the domain left under software control;
 *                       2 the same order, MMCC control <- 0;
 *                       3 the k25 order, MMCC control <- 1
 *   vayu_venus_memprot=N  TrustZone's CP ranges before AUTH_AND_RESET: 0 none (default),
 *                       1 CP 0x0+0x70800000 (the HFI 4xx tables), 2 0x0+0x25800000 (sc7280's).
 *                       A refusal is logged and does not stop the boot
 *   vayu_venus_regs=1   dump the GCC/video_cc/wrapper registers after a good power-up too
 *   vayu_venus_rate=N   iris clock in MHz, default 200 (200/225/300/365/432/480)
 *   vayu_venus_xo=1     no PLL0: the iris RCG from XO at 19.2 MHz (a diagnostic)
 *   vayu_venus_gdsc=M   bit 0 mvsc (default), bit 1 mvs0, bit 2 mvs1; level 2 adds mvs0
 *   vayu_venus_debug=N  HFI debug config, default 0x18 (ERROR | FATAL)
 *   vayu_venus_codec=N  0 H.264, 1 HEVC (default)
 *   vayu_venus_width=N  default 1920 (128..1920, even)
 *   vayu_venus_height=N default 1080 (128..1080, even)
 *   vayu_venus_fps=N    default 30 (1..60)
 *   vayu_venus_bitrate=N default 8000000 bits per second
 *   vayu_venus_frame_ms=MS the wait for FILL_BUFFER done, default 3000
 *   vayu_venus_dump=0   do not write /private/var/tmp/venus_out.h265 (default: write)
 *
 * What M2 does NOT do: no GIC handler, no second frame, no ring of buffers, no secure
 * (content-protection) context, no /dev/hakios-venus and no VideoToolbox. The bitstream
 * goes to the log and to a file; nothing claims to be an encoder yet.
 *
 * vayu_venus_quiesce() is for the loader-return/panic path: it masks the firmware's
 * interrupt, shuts the firmware down through TrustZone, turns our SMMU context off and
 * puts it back, cuts the branches/GDSCs (HW_CONTROL first) and gives the MM3 vote back --
 * no lock, no sleep, no polling beyond what the SMC/RPMh calls need, no memory freed, one
 * line each. It does nothing when M1 never started the firmware.
 *
 * The packets and the queue table are sys/vayu_venus_hfi.h; tools/venus-hfi tests them.
 */
#ifndef _SYS_VAYU_VENUS_H_
#define _SYS_VAYU_VENUS_H_

#ifdef KERNEL
void vayu_venus_init(void);
void vayu_venus_quiesce(void);
#endif

#endif /* _SYS_VAYU_VENUS_H_ */
