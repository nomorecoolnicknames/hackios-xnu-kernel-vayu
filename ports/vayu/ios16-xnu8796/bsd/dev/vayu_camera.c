/*
 * The camera on the POCO X3 Pro (vayu, SM8150-AC): Phase 1's step 1 (a read-only survey of the
 * camera's clocks, pins, rails and PMICs), step 2 (one sensor of the module table powered up,
 * probed, its chip ID read, and powered down again), step 3 (one frame of the CSID's test
 * pattern through IFE-lite 0 into memory, with no sensor at all), step 4 (one raw frame of
 * either camera: the rear IMX582 or the front S5K3T2, chosen by vayu_camera_cam, through its
 * vendor tables, its CSIPHY, CSID-lite 0's RDI 0, IFE-lite 0's WM0 and memory), step 5:
 * /dev/hakios-camera for iOS's camera userland, fed by a synthetic colour chart (no hardware
 * at all), and step 6: the same node and ABI fed by the real cameras.
 *
 * Step 1 writes no configuration register: every access is a 32-bit load, except the PMIC
 * arbiter's read-command word in its observer channel -- the same store vayu_haptic.c makes and
 * the only way to read a PMIC register. It prints the GCC camera clocks, the camcc titan_top
 * GDSC and all four MCLKs, the 22 camera pins, the RPMh command-database addresses of the rails,
 * and a read-only survey of the PMIC regulators (type, status, vset, mode, enable).
 *
 * Step 2 is the first part of this file that writes anything, and only these registers:
 *   - camcc: the titan_top GDSCR (0xc1bc) and, per MCLKn, the RCG command/cfg and the CBCR;
 *   - TLMM: cfg bit 9 (output enable) and io bit 1 (output level) of the pins listed below,
 *     after the loader has set them up (the maintainers' narrow exception, 2026-10-24);
 *   - the PMIC rails, through RPMh only (vayu_rpmh_send(): one enable vote per rail).
 * No sensor register is ever written: only an address-phase probe and a register read.
 *
 * What step 2 does, per sensor, in order 0..4 of the table below:
 *   1. its pins are checked, read-only: reset, standby, VDIG-EN and VANA-EN must be function 0
 *      with OE 1, SDA/SCL function 0 with pull-up, MCLK function 1; otherwise it is skipped;
 *   2. the module's power-up sequence (VIO, VANA, VDIG, CUSTOM1, CUSTOM2, MCLK, RESET, STANDBY),
 *      one line per step;
 *   3. an I2C probe (start, address, ACK, stop), then, if acknowledged, one register read;
 *   4. the power-down sequence, always, undoing only the steps that were done;
 *   5. after all the sensors: the titan_top GDSC off, if this run turned it on, and a summary.
 *
 * Step 3 is the first part of this file that drives the camera subsystem proper, and it does so
 * without a sensor: CSID-lite 0's own test pattern generator stands in for one. It writes
 *   - camcc: the titan_top GDSCR (0xc1bc), the five RCGs that carry a frame (slow_ahb 0x7058,
 *     camnoc_axi 0xc170, cphy_rx 0xa064, ife_lite_0_csid 0xc020, ife_lite_0 0xc004) and their seven
 *     branches, and, only with vayu_camera_clk=1, PLL0 (Trion, camcc + 0x0) with its configuration;
 *   - GCC: the camera's two AXI branches (0xb030, 0xb034);
 *   - the apps SMMU (0x15000000): one free match register and one free context, put back as found;
 *   - CSID-lite 0 (0x0acc8000) and IFE-lite 0 (0x0acc4000), with redwood's values.
 * No TLMM pin, no CCI transaction, no rail vote, no PMIC and no CSIPHY is touched: the test pattern
 * needs none of them, and vayu_camera_xnu_tlmm is not needed.
 *
 * The frame goes to two frames' worth of contiguous kernel memory behind the SMMU's IOVA
 * 0x40000000, with a 4 KB header ("RWCAM001") that the loader hands to the host
 * (loader_recording), and WM0's done bit (bus IRQ status1 0x2060 bit 0) is polled every 10 ms for
 * 2 s. The frame is then unpacked as MIPI RAW10 (four pixels in five bytes) and its histogram is
 * printed. The frame memory is kept after the teardown: the loader's is the only way out.
 *
 * Step 4 is the first part that talks to a sensor through its own register tables, for either
 * camera of the phone (vayu_camera_cam=0, the default, is the rear IMX582; 1 is the front
 * S5K3T2). It writes
 *   - the same rails and camcc/GCC clocks as steps 2 and 3, plus camcc's csiNphytimer RCG
 *     (0x6028 for CSIPHY1, 0x604c for CSIPHY2; PLL0 even /2 = 300 MHz) and its two branches
 *     (csiphyN's CBCR 0x6044/0x6068, the timer's 0x6040/0x6064), always with PLL0 up:
 *     vayu_camera_clk is forced to 1 for step 4;
 *   - PM8150L L3 (ldoc3, 1.2 V), the CSIPHY's mipi-csi-vdd, as a shared rail: voted on once and
 *     never off, because the DSI PLL uses it too;
 *   - TLMM's outputs of the selected sensor and its CCI pins, then I2C to the module's four
 *     vendor blocks from fw/camera-imx582.tab or fw/camera-s5k3t2.tab (init, the mode block --
 *     res3/res2 for mode 0, res1 for step 6's mode 1 -- on, off). TLMM exception 3's amendment of
 *     2026-10-25 (maintainers; amendment 2 of
 *     the same day for the S5K3T2): only those four blocks of the selected module, off is
 *     0x0100 = 0, and no exposure, gain, OTP or EEPROM register is ever written;
 *   - CSIPHY1 (0x0ac66000) or CSIPHY2 (0x0ac67000), both qcom,csiphy-v1.1, with the v1.1
 *     sequence of ref/cam_csiphy_1_1_hwreg.h: reset, common, the five lane positions, the
 *     interrupt masks; the sequence is the same for every CSIPHY instance;
 *   - CSID-lite 0's RX from PHY 1 or 2 (four lanes, lane assignment 0x3210, VC 0, RAW10) and its
 *     RDI 0, IFE-lite 0's WM0 into the frames' memory behind the SMMU.
 * The rear frame is 1920x1080 RAW10 (stride 2400), its res3: 4 lanes, 60.08 fps; the front's is
 * 1280x720 RAW10 (stride 1600), its res2: 4 lanes, 120.41 fps. WM0's done bit is polled every
 * 10 ms for vayu_camera_frames_ms; the teardown always runs, with the sensor's off block before
 * its power-down. The CSIPHY's settle count is vayu_camera_settle (default 0x20, a HYPOTHESIS:
 * the module's value is not known; 0x20 at a 300 MHz timer is about 107 ns, inside the D-PHY's
 * 85 ns + 6 UI .. 145 ns + 10 UI).
 *
 * Step 5 is the ABI of sys/hakios.camera.h on vayu: a character device /dev/hakios-camera
 * whose reads hand iOS the newest ready frame and whose writes take exposure, sensor and focus
 * commands. The frames are a synthetic colour chart (the reference's fake_line()/fake_fill():
 * eight bars and a grey ramp in RAW10, in the sensor's Bayer order, as bright as the exposure
 * asked for), made in a kernel thread at vayu_camera_fake_fps (default 10, 1..30): sensor 1 is
 * the rear IMX582 at 1920x1080, sensor 2 the front S5K3T2 at 1280x720. There is no sensor, no
 * CSIPHY, no CSID, no IFE, no SMMU, no TLMM, no I2C, no rail and no RPMh access in step 5. The
 * per-sensor timing and gain values in cam_fake_sensors[] are HYPOTHESES for this synthetic
 * source only; step 6's real ones are in cam_real_sensors[]. Three places of kernel memory (one
 * kmem_alloc(), page by page, not necessarily physically contiguous) hold the ring. A session
 * starts with the first read, ends with the last close, a second without a read, or a sensor
 * command; its log is one line at the start and one at the end, never one per frame.
 *
 * Step 6 is step 5's node and ABI with the synthetic source replaced by the real cameras. ABI
 * sensor 1 is the rear IMX582, sensor 2 the front S5K3T2, and each camera row has two modes: mode
 * 0 (the usual one, step 4's) is the IMX582's res3 1920x1080 at 60.08 fps or the S5K3T2's res2
 * 1280x720 at 120.41 fps; mode 1 is the vendor's full 4:3 stills mode, its res1 4000x3000 at
 * 30.03 fps or its res1 2592x1940 at 30.13 fps. HAKIOS_CAMERA_SENSOR's a is the sensor and b the
 * mode: 0 or ~0 is mode 0, 1 is mode 1, anything else is EINVAL. A mode whose block is not in the
 * image's table is EINVAL too, and that check is made before the switch, so the running session
 * (the preview) is left alone. Every other SENSOR command is a switch, as before: the session ends
 * and the next read starts the requested sensor and mode (one line per switch, "sensor N mode M
 * asked (WxH)"). A mode 1 bring-up that does fail falls back to mode 0 for the next read. The same
 * switch is also the node's ioctl (HAKIOS_CAMERA_SWITCH, sys/hakios.camera.h), which waits for the
 * new session's first frames before it returns: the write stays the base's ask-only switch, and
 * only a caller that uses the ioctl gets the wait.
 *
 * A session is step 4's bring-up -- the tab load, the rails, the GDSC, PLL0, the clocks, ldoc3,
 * the pins, the module's power-up, the chip ID (MATCH required), the vendor init and the mode's
 * block. In mode 0 it then writes 0x0340/0x0202/0x0204 ALWAYS with the camera row's 4x frame and
 * its exposure and gain (the fixed exposure: ~15.02 fps rear, ~30.10 front). Mode 1 keeps the
 * vendor block's 0x0340 (its frame length, and with it its frame rate) and writes the usual mode's
 * last exposure and gain, in its own line time, into 0x0202/0x0204 before the on block: the block's
 * own 0x0202 is 11 lines (0.12 ms), and the first stills frame came out black because of it. The
 * header's numbers come from the block (0x0340 as the IMX582's two 1-byte writes at 0x0340/0x0341
 * or the S5K3T2's one 2-byte write at 0x0340) and line_ns = 1e9 / (fps * frame_lines). AE later
 * writes only 0x0202/0x0204; 0x0340 is never touched after bring-up, so mode 1 keeps the vendor's
 * frame length. Then the SMMU maps the whole ring, CSID-lite 0 runs RDI 0, CSIPHY and IFE-lite 0
 * come up, the vendor's on block goes out, and a continuous capture loop follows. The ring is step
 * 5's three places, each round_page()d to the largest mode's frame (mode 1's 4000x3000 RAW10 is
 * 5008 * 3000 = 15,024,000 bytes: a 4000-pixel line is rounded to 16 bytes), the whole of it
 * mapped in the apps SMMU: place p is IOVA FRAME_ADDRESSES + p * place_bytes, no header in front,
 * so the frame bytes start at the place. Every frame: the oldest FREE place is marked WRITING,
 * WM0_IMAGE_ADDR gets its IOVA, WM0 is on, IFE_REG_UPDATE is 0x2 and the bus's status1 bit 0 is
 * cleared; the loop sleeps 2 ms at a time for it, at most 3 frame times + 100 ms, invalidates the
 * place's cache lines, marks it READY with the next sequence and the times and wakes the readers.
 * Every 100 frames one line; an SMMU fault or three consecutive frame timeouts ends the session.
 * The session ends after 1 s without reads, the last close, a SENSOR command or a failure: the
 * vendor off block and its 30 ms, then step 4's teardown order, then one line with the counts. A
 * failure tears everything down and makes the session's reads EIO, but not the node: one later
 * session may retry, and the second failed session ends it.
 * Step 1 is NOT run for 6 (as for 5), except GCC and camcc are mapped and g_camcc_ok is set from
 * camera_ahb exactly as step 1 does; vayu_camera_xnu_tlmm=1 is required (as for step 4) and
 * vayu_camera_clk is forced to 1 (the CSIPHY timer runs from PLL0). EXPOSURE commands go to the
 * session thread between frames (0x0202/0x0204 only; the frame length stays the mode's), FOCUS to
 * the rear DW9800 with vayu_camera_af=1 and is ignored otherwise. Step 1-5 behaviour and log
 * lines are unchanged: cam_stream_up()/cam_stream_down() are step 4's bring-up and teardown
 * factored out, and the node, ring, read, write and session code is step 5's with the frame source
 * pluggable.
 *
 * The sensor table (module powerSetting; vendor sensor modules
 * com.qti.sensormodule.vayu_*.bin, TheMuppets proprietary_vendor_xiaomi_vayu @56e4960; the DT
 * index is the node @N):
 *
 *   i  name      bus SDA/SCL  addr7  id reg  id      MCLK  reset  standby  vdig  vana  VANA   VDIG  CUSTOM2
 *   0  imx582    19/20        0x10   0x0016  0x0582  1     30     -        59    -     smpa5  smpc8 bobc1
 *   1  ov02b1b   33/34        0x3c   0x0203  0x002b  2     23     125      -     94    bobc1  -     -
 *   2  s5k3t2    17/18        0x10   0x0000  0x3142  0     54     -        118   -     bobc1  smpc8 -
 *   3  ov8856    33/34        0x36   0x300b  0x885a  3     28     -        -     94    bobc1  smpc8 -
 *   4  hi259     33/34        0x38   0x04    0xe1    3     27     84       -     94    bobc1  -     -
 *
 * (The two register-address and data sizes are 2/2 for 0-3 and 1/1 for hi259, as the modules say.)
 * TLMM exception 3 (maintainers, 2026-10-24, the bring-up notes) leaves out 27, 94 and 125,
 * which have a second owner in the phone's live DT: hi259 (reset 27) is not probed; ov02b1b runs
 * without its standby (125) and VANA-EN (94), and with the ACK probe only (its 2-byte id register
 * 0x0203 would be a register write on an 8-bit OV02B); ov8856 runs without VANA-EN (94).
 * The ultrawide (vayu_cam_uw=1, a third camera in iOS) needs gpio 94: vayu_cam_uw_pin=1 lets this
 * file set it up as an output itself (a new maintainers' amendment), and a loader that already did
 * is used as it is. Without either, the pin is left alone and the OV8856 cannot be powered.
 *
 * Boot-args:
 *   vayu_camera=1             step 1 only (reads).
 *   vayu_camera=2             step 1, then step 2.
 *   vayu_camera=3             step 1, then step 3 (step 2 is NOT run; no TLMM is written and no
 *                             sensor is talked to).
 *   vayu_camera=4             step 1, then step 4 (one raw frame of the camera chosen by
 *                             vayu_camera_cam).
 *   vayu_camera=5             /dev/hakios-camera only: step 1 is NOT run, only the node and the
 *                             synthetic frames for iOS's camera userland.
 *   vayu_camera=6             /dev/hakios-camera fed by the real cameras: step 1 is NOT run
 *                             (GCC and camcc are mapped as step 1 does); needs
 *                             vayu_camera_xnu_tlmm=1; forces vayu_camera_clk to 1.
 *   vayu_camera>6             "only steps 1-6 exist", and step 6 is done.
 *   vayu_camera_fake_fps=N    step 5's frames a second, default 10 (1..30).
 *   vayu_camera_exposure=N    step 4: 0x0202 (coarse integration, lines) <- N before stream-on; off
 *   vayu_camera_gain=N        when 0 / absent (default). 0x0204 (analog gain) <- N likewise. Needs the
 *                             the maintainers' ruling (volatile SMIA registers, outside the vendor blocks;
 *                             granted 2026-10-25).
 *   vayu_cam_pm=1             step 6: a read-only line after every session's teardown (and one before the
 *                             first) with what of the camera is still on (cam_pm_look()); nothing written.
 *   vayu_camera_af=1          step 6: the rear DW9800 lens motor (GPIO 24 VAF, 0x0c: 0x02, 0x03/0x04
 *                             only; amendment 3); frames report its position, FOCUS moves it.
 *   vayu_cam_af_settle=N      step 6, only with vayu_camera_af=1: N ms (0..200, default 0) between a lens
 *                             move and the next frame, so what the session reads was captured after the
 *                             motor came to rest; at 0 nothing waits, as before.
 *   vayu_cam_mode=0|1|2|3     step 6's starting mode of the rear IMX582, and the vendor blocks it
 *                             may switch to. 0 (the default) is exactly the pair of modes this file
 *                             has always had: mode 0, res3 1920x1080 at 60.08 fps (1080p60), and
 *                             mode 1, res1 4000x3000 at 30.03 fps (12 MP, 4:3). 1 starts in mode 1.
 *                             2 adds the sensor's res2 3840x2160 block (4K) as mode 2 and starts
 *                             there; 3 adds its res0 8000x6000 block (the 48 MP full remosaic) as
 *                             mode 3 and starts there. Both extra blocks must be in
 *                             fw/camera-imx582.tab (tools/camtab.py, whose checks
 *                             devices/poco-x3-pro/tools/camtab_v2.py repeats and adds to); a run whose
 *                             table lacks one starts in the best mode it does have (12 MP rather than
 *                             the preview), and a SENSOR write for a mode without a block goes down to
 *                             the next mode the table can bring up (cam_mode_pick) instead of EINVAL.
 *                             The load's own line still ends a session that started in a mode whose
 *                             block is not there. Their frame rate is not a constant here: the block's
 *                             0x0340 gives the frame's lines and cam_real_frame() measures the line
 *                             time from the SOF spacing, so the header reports the rate the sensor
 *                             really runs. These modes also open the long exposure of
 *                             cam_real_ae(): EXPOSURE's c (frame lines) lengthens 0x0340 between the
 *                             block's own frame length and 0xfffe, the exposure follows the frame
 *                             less the row's margin, and the header's line time, frame lines and
 *                             timeout follow the write (ISO is the gain: gain / gain_unity * 100).
 *   vayu_cam_af2=1            step 6: this file's own autofocus rather than the userland's FOCUS
 *                             steps. The motor is the map cam_vcm_chips[vayu_cam_vcm] describes
 *                             (0, the default, is the module's DW9800 with its SAC 0x06 = 0x40 and
 *                             its timing 0x07 = 0x07; 1 the DW9714, 2 the AK7375), put in that SAC
 *                             or operating mode and swept by the frames themselves: the sharpness
 *                             of the green sites in the middle of the frame, a coarse pass, then a
 *                             fine one and the parabola of the last three samples. When the
 *                             sensor's shielded phase pixels are in the frame (cam_pd_phase()),
 *                             they choose the sweep's first direction and a first step from the
 *                             phase's size; the header's focus is the position the sweep holds, a
 *                             FOCUS command restarts it from the position it asks for, and the last
 *                             position is the next session's start (the base re-homes to 300). Each
 *                             sample is a line of its own -- position, sharpness, the best so far --
 *                             so a run's log is the sweep's curve.
 *   vayu_cam_af2_settle=N     vayu_cam_af2's own pacing: the N frames (0..30) after each move that are
 *                             read and not measured, so that a motor that needs a moment at a position
 *                             is measured at rest (default 0: the next frame is measured, as the sweep
 *                             has always run).
 *   vayu_camera_fps=N         steps 4/6 mode 0 (cam30): 0x0340's frame length for N frames a second
 *                             (15..60), within the mode's row and the row's 4x one; default 0 = the 4x
 *                             frames. The line time, the MIPI rate and the IFE's work per frame stay.
 *   vayu_camera_ae=1          step 4: the camera row's 0x0340 frame length (4x the mode's), 0x0202
 *                             exposure (frame - 48 lines) and 0x0204 gain (4x) before stream-on;
 *                             exposure/gain boot-args override the row's. Volatile registers: the
 *                             power-down after the frame resets them.
 *   vayu_camera_skip_ms=N     step 4: RDI 0 stays halted for N ms after stream-on (default 500), so
 *                             the frame written is not the dark first one.
 *   vayu_camera_cam=0|1|2|3   step 4's camera: 0 = rear IMX582 (default), 1 = front S5K3T2, 2 = the
 *                             rear and then the front in one boot, each with its whole teardown,
 *                             3 = the ultrawide OV8856 (needs vayu_cam_uw=1); anything else says
 *                             so and uses 0.
 *   vayu_cam_uw=1             the ultrawide OV8856 is the third camera: sensor 3 in the ABI, two
 *                             lanes (its module's laneAssign 0x10), the vendor's binned 1632x1224
 *                             RAW10 as mode 0 and 3264x2448 as mode 1, through CSIPHY0, one session
 *                             at a time like the other two. Step 4 reaches it with
 *                             vayu_camera_cam=3; step 6 with a SENSOR write of 3 (the userland's
 *                             third stream).
 *   vayu_cam_uw_pin=1         allow this file to set up gpio 94 (the ultrawide's VANA-EN) as an
 *                             output and drive it; without it the pin is used only if the loader
 *                             already made it one. A maintainers' amendment, like exception 3.
 *   vayu_cam_uw_lanes=2|4     the ultrawide's data lanes, one variable a run: 2 (default, the
 *                             module's laneAssign 0x10, CSIPHY 0x85) or 4 (the falsifier: lane cfg
 *                             0x3210 and CSIPHY 0xd5, the way the other two cameras run).
 *   vayu_cam_uw_fix=1         the ultrawide OV8856's own exposure and gain, which the default
 *                             leaves to its mode block: 0x3500..0x3502 (20 bits, four of them
 *                             fractional) and 0x3508/0x3509 (0x100 is 1x), written after the mode
 *                             block and clamped to the frame the sensor's own 0x380e gives (less
 *                             the vendor's 16 lines) and to the gain's ceiling (0x400); step 6's AE
 *                             writes the same registers. It also re-reads the PLL, the MIPI control
 *                             and the line/frame length the vendor tables set, puts back what the
 *                             sensor did not take, and works out the CSIPHY settle count from the
 *                             mode's own lane rate. The vendor init's 1.5x in a room is the dark
 *                             frame of the ultrawide runs (k26-camuw 1067, k30 1041).
 *   vayu_cam_front_fix=1      the front S5K3T2's SMIA pair the same way: 0x0340/0x0202/0x0204 with
 *                             the longest integration its own frame length holds and 4x gain
 *                             (0x20 is 1x, 0x200 the module's ceiling), its PLL/frame/line
 *                             registers re-read as the ultrawide's are, and the settle count from
 *                             its lane rate.
 *   vayu_cam_front_orient=N   0x0101 <- N (SMIA-CCS's image orientation: 0 none, 1 mirror, 2 flip,
 *                             3 both), only with vayu_cam_front_fix=1 and N 1..3. The frames'
 *                             reserved[0] then carries it and the userland keeps its own half turn
 *                             off: the sensor's turn costs the ISP nothing.
 *   vayu_camera_clk=1         camcc's PLL0 (Trion) up and step 3's RCGs at their svs rates; default
 *                             0: every camera RCG from XO at 19.2 MHz, no PLL. Steps 4 and 6 force
 *                             it to 1 and say so: their CSIPHY timer needs PLL0's even output.
 *   vayu_camera_settle=N      steps 4 and 6's CSIPHY settle count, default 0x20 -- and with
 *                             vayu_cam_uw_fix / vayu_cam_front_fix on it is the one the mode's
 *                             lane rate gives (0x20 for the front's res2, 0x1d for the
 *                             ultrawide's bin0) unless this argument says otherwise.
 *   vayu_camera_frames_ms=N   step 4: how long WM0's done bit is polled, default 2000 ms. Step 6
 *                             does not use it: its wait is 3 frame times + 100 ms.
 *   vayu_camera_tpg_w=W       the test pattern's width, default 640 (16..4096).
 *   vayu_camera_tpg_h=H       its height, default 480 (16..4096).
 *   vayu_camera_sensors=MASK  bit i = sensor i of the table, default 0x1; step 2 runs 0..4 in order.
 *   vayu_camera_xnu_tlmm=1    required for steps 2, 4 and 6 (TLMM writes). Without it the step
 *                             says so and does nothing; step 1 still runs.
 *   vayu_camera_shared=0      do not vote the shared rails at all (default 1: vote them on once,
 *                             never off -- see below).
 *   vayu_camera_pause=MS      time between the "about to write" line and the first write of step 2,
 *                             3 or 4, default 2200 ms, so the loader has the log before anything
 *                             changes. Step 6 uses 0 ms (the app is already waiting for frames).
 *   vayu_camera_hold=MS       how long a step-2 sensor stays powered after its ID read, default 0.
 *
 * The safety rules of this file:
 *   - a shared rail (smpa5, smpc8, bobc1, ldoc3) is voted on at most once per run and is never
 *     voted off: VANA of one sensor is VDIG of another, smpc8 is UFS VCCQ too, bobc1 feeds the
 *     audio, ldoc3 also feeds the DSI PLL;
 *   - only ldoc1, the cameras' own XOB regulator, is voted both ways;
 *   - TLMM is written only for the 6 output and 8 CCI pins of exception 3, only after the loader set them up,
 *     and only in cfg bit 9 (OE) and io bit 1 (level) -- never function, pull or drive;
 *   - every check is a read before the matching write, the first write waits for the pause, and
 *     the power-down of a sensor always runs, whether its probe worked or not;
 *   - step 3 writes no TLMM, no sensor and no rail: its effects are camcc, GCC, the SMMU and the two
 *     camera blocks, all of them read back and taken back in the reverse order (the test pattern
 *     first), and the frame memory is kept for the loader;
 *   - step 4 writes a sensor only through the selected module's vendor init, one mode block and
 *     its stream-on/off, from fw/camera-imx582.tab or fw/camera-s5k3t2.tab (TLMM exception 3's
 *     amendment, maintainers 2026-10-25 for the IMX582; amendment 2 of the same day for the S5K3T2):
 *     every byte acknowledged, a NACK stops the block, and the off block is written before any
 *     power-down once init was attempted; no other sensor register is touched;
 *   - PLL0 is refused if it runs already, an SMMU match register that already covers the IFEs'
 *     streams is left alone, and every loop of steps 3 and 4 is bounded (1 ms for PLL0's lock,
 *     500 us for an RCG or a branch, 10 ms for the SMMU's TLB, vayu_camera_frames_ms for the
 *     frame, 100 ms for a table delay);
 *   - step 5 touches no hardware: its ring is its only memory, its frames are made by the CPU,
 *     and its lock is its own; vayu_camera_quiesce() has nothing of step 5 to take down;
 *   - step 6 reuses step 4's sensor rules unchanged (the vendor blocks, the off block, the ID
 *     MATCH) and adds only 0x0340/0x0202/0x0204, from the selected camera row, at every session
 *     start in mode 0 (the fixed exposure; mode 1 keeps the vendor's 0x0340 and gets the usual
 *     mode's exposure and gain in its line time, written before the on block; AE writes only
 *     0x0202/0x0204); every wait is bounded (2 ms polls, 3 frame times + 100 ms per
 *     frame, 3 timeouts, 1 s of idle, 1 ms for PLL0's lock as step 4), the ring's places are
 *     re-armed one at a time, and a failure tears the session down without touching the node's
 *     memory: the first failure is retried once, the second ends the node.
 *
 * The hardware facts, with their sources:
 *
 *   GCC         base 0x00100000, 0x80000 bytes (as vayu_bt.c). The camera AHB CBCR is at 0xb008
 *               and the camera XO CBCR at 0xb044, both CLK_IS_CRITICAL (mainline
 *               drivers/clk/qcom/gcc-sm8150.c:1252-1257, :1295). CBCR bit 0 is enable, bit 31
 *               "clock off". camcc's registers sit behind the camera AHB, so they are only
 *               touched when 0xb008 reads enabled or not off; otherwise a read could hang.
 *   camcc       base 0x0ad00000, 0x10000 bytes (mainline arch/arm64/boot/dts/qcom/
 *               sm8150.dtsi:3766-3768). The titan_top GDSC is at 0xc1bc
 *               (drivers/clk/qcom/camcc-sm8150.c:1883-1891): bit 0 SW_COLLAPSE (1 = off request),
 *               bit 31 PWR_ON. MCLKn's RCG command is 0x5004 + 0x20*n (vendor camcc-sm8150.c:
 *               1181, :1201, :1221, :1241), with cfg at +4, M at +8, N at +0xc, D at +0x10
 *               (mnd_width 8, hid_width 5, parent map 1: source 0 = BI_TCXO, 19.2 MHz;
 *               :1172-1178). MCLKn's CBCR is 0x501c + 0x20*n (:2191, :2209, :2227, :2245).
 *               RCG cfg: [4:0] src_div (= 2*div - 1, so 1 for /1), [10:8] src_sel, [13:12] mode
 *               (0 = bypass M/N); RCG cmd: bit 0 UPDATE, bit 31 ROOT_OFF.
 *   GCC (more)  step 3's two camera AXI branches: camera_hf_axi CBCR 0xb030, camera_sf_axi CBCR
 *               0xb034 (gcc-sm8150.c:1684-1703).
 *   camcc RCGs  step 3's five: slow_ahb cmd 0x7058, camnoc_axi 0xc170, cphy_rx 0xa064,
 *               ife_lite_0_csid 0xc020, ife_lite_0 0xc004; cfg at +4. Parent map 0 is 0 XO
 *               (19.2 MHz), 1 PLL0 main, 2 PLL0 even, 3 PLL0 odd (vendor camcc-sm8150.c:91-97);
 *               the tables that give each its source and divider are :544-552, :625-629, :770-776,
 *               :971-978, :1290-1294. Their branches: cpas_ahb 0xc168, camnoc_axi 0xc18c,
 *               ife_lite_0_csid 0xc038, ife_lite_0_cphy_rx 0xc040, ife_lite_0 0xc01c.
 *   camcc (4)   step 4's csiNphytimer RCG command 0x6028 (CSIPHY1) or 0x604c (CSIPHY2):
 *               source 2 (PLL0 even, 600 MHz), field 3 (/2) = 300 MHz (camcc-sm8150.c:651-656,
 *               :678, :698); its branch CBCR is 0x6040 (:1511) or 0x6064 (:1529), and
 *               csiphy1/2's is 0x6044 (:1583) or 0x6068 (:1601).
 *   CSIPHY1/2   0x0ac66000 / 0x0ac67000, 0x1000 bytes, qcom,csiphy-v1.1 (vendor
 *               sm8150-camera.dtsi:47-72, :75-100). Both PHYs' mipi-csi-vdd is PM8150L L3
 *               (ldoc3, 1.2 V, shared with the DSI PLL). The v1.1 register tables are
 *               ref/cam_csiphy_1_1_hwreg.h and are the same for every instance; the core's order
 *               is reset, common, per-lane, irq (cam_csiphy_core.c), and the down path is the
 *               reset again. CSID's RX phy select is the CSIPHY's index (INFERENCE:
 *               camera_v3 cam_ife_csid_core.c:831).
 *   PLL0        Trion at camcc + 0x0 (camcc-sm8150.c:44-65, :83-99): 19.2 MHz * (0x3e + 0x8000/2^16)
 *               = 1200 MHz, its even output /2 = 600, its odd one /3 = 400. The configuration is
 *               the phone's v2 one (camcc-sm8150.c:179-191). Its register offsets and the three
 *               sequences are ref/clk-alpha-pll.c's TRION defines (:77-99), configure (:827-917),
 *               enable (:919-983) and disable (:985-1019); the lock is PLL_MODE bit 31 and the
 *               vendor's own wait is 100 x 1 us (:183-215), so 1 ms is this file's bound.
 *   CSID/IFE    CSID-lite 0 at 0x0acc8000, IFE-lite 0 at 0x0acc4000; every offset below is
 *               cam_ife_csid_lite17x.h's and cam_vfe_lite17x.h's, the same as redwood's. WM0's
 *               done bit is bus IRQ status1 0x2060 bit 0; IFE_REG_UPDATE 0x4ac takes 0x2 for RDI 0.
 *   SMMU        the apps SMMU at 0x15000000 (vayu_audio_smmu_925-1160.c:15), the layout read from
 *               IDR0/IDR1 as that code reads it: match registers IDR0[7:0], contexts IDR1[7:0], the
 *               page size IDR1[31] and 2 << IDR1[30:28] pages before the context banks. The IFEs'
 *               eight stream IDs are 0x840 under mask 0x620 (vendor sm8150-camera.dtsi:325-331), so
 *               one match register covers all eight. IOVA 0x40000000 is inside the DT's IFE pool
 *               (0x7400000 + 0xd8c00000).
 *   step 6      step 5's ring, the whole of it mapped in that SMMU: place p's IOVA is
 *               FRAME_ADDRESSES + p * place_bytes (place_bytes is round_page of the largest mode's
 *               stride * height, so 15,024,128 bytes: mode 1's 4000x3000), and the frame's first
 *               byte is the place's first byte (no header). WM0_IMAGE_ADDR is written per frame,
 *               WM0_FRAME_INC stays 0 so a late frame overwrites the place it just finished rather
 *               than running into the next one, and IFE_REG_UPDATE 0x2 (0x4ac) makes the new
 *               address take. Mode 0's 0x0340 frame length is 4x the mode's (1262*4 = 5048 rear,
 *               992*4 = 3968 front), its 0x0202 exposure the frame minus 48 lines (5000 / 3920),
 *               its 0x0204 gain 0x300 (Sony's own code for 4x: 1024 - 1024/4) / 0x80 (Samsung's
 *               0x20 unity: 4x), the same numbers as vayu_camera_ae=1; the ABI header reports that
 *               4x linearly, 4 * gain_unity (0x400 rear, 0x80 front). The header's line_ns is 1e9 /
 *               (fps * frame_lines): 13190 ns rear (15.02 fps), 8375 ns front (30.10 fps). Mode 1
 *               keeps the vendor res1 block's own 0x0340 (3054 lines rear at 10903 ns, 2064 front
 *               at 16080 ns) and gets the usual mode's last exposure and gain in that line time,
 *               written as 0x0202/0x0204 before the on block (cam_still_ae); the header reports
 *               them.
 *   CAMNOC/CPAS step 3 programs nothing there: HYPOTHESIS, their reset defaults pass one small
 *               frame, and the run's log (show_paths()) is what will say.
 *   TLMM        cfg at tile + 0x1000 * pin: [1:0] pull (0 none, 1 down, 3 up), [5:2] function,
 *               [8:6] drive ((n + 1) * 2 mA), [9] OE; io at cfg + 4: bit 0 in, bit 1 out. Tiles
 *               NORTH 0x03900000, EAST 0x03500000, SOUTH 0x03d00000, WEST 0x03100000
 *               (drivers/pinctrl/qcom/pinctrl-sm8150.c:28-31, TLMM base 0x03000000), and the tile
 *               of each pin below is bsd/sys/vayu_sm8150_tlmm.h's. One 0x1000 page per pin,
 *               mapped once and kept.
 *               NORTH 13-16 MCLK0-3 (function 1 = cam_mclk), 17-20 and 31-34 CCI (function 1 =
 *               cci_i2c), 84 hi259 standby, 94 VANA-EN (ov02b1b/ov8856/hi259); EAST 23 ov02b1b
 *               reset, 27 hi259 reset, 28 ov8856 reset, 30 imx582 reset; SOUTH 54 s5k3t2 reset,
 *               59 imx582 VDIG-EN, 118 s5k3t2 VDIG-EN; WEST 125 ov02b1b standby.
 *               Roles: 17/18 CCI0-M0 SDA/SCL, 19/20 CCI0-M1 SDA/SCL, 31/32 CCI1-M0 SDA/SCL,
 *               33/34 CCI1-M1 SDA/SCL (vendor vayu-sm8150-camera-sensor-mtp.dtsi:156-503).
 *   rails       vendor sm8150-regulator.dtsi, with the RPMh resource names of the DT:
 *               ldoc1 = PM8150L L1, 1.8 V, a qcom,rpmh-xob-regulator (:712-716), used only by the
 *               cameras, so exclusive here; smpa5 = PM8150 S5 = VANA of imx582; smpc8 = PM8150L S8
 *               = VDIG, also UFS VCCQ, so shared; bobc1 = BOB, shared with the audio; ldoc3 =
 *               PM8150L L3, 1.2 V, the CSIPHY's mipi-csi-vdd, shared with the DSI PLL, so shared
 *               too (voted 1 once and never off). The enable vote is the value 1 (on) or 0 (off)
 *               at vayu_rpmh_address(id) + 4 (vendor rpmh-regulator.c:95-101). Voltage is not
 *               voted: the DT values stand.
 *   I2C         bit-banged on the CCI pins, as vayu_audio_i2c_part.c does it on the QUP pins:
 *               100 kHz (5 us per half bit), clock stretching up to 100 half bits, a 5 ms
 *               deadline per transaction, the pins taken and given back exactly as found.
 *
 * Like vayu_haptic.c, the PMIC arbiter's read path is copied from bsd/dev/hakios.torch.c and
 * serialised with the buttons' driver (hakios_spmi_lock()/hakios_spmi_unlock()). The probe runs
 * in a kernel thread, so a slow register does not hold up boot.
 */

#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <sys/conf.h>
#include <sys/hakios.camera.h>
#include <sys/hakios.input.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vayu_camera.h>
#include <sys/vayu_cpufreq.h>
#include <sys/vayu_pas.h>
#include <sys/vayu_sm8150_tlmm.h>

/*
 * Every line also goes into the loader's log as it is said (loader_log_putc, as vayu_audio.c's say()
 * does), so the camera's lines survive a run whose USB stream dies before the kernel returns
 * (a test run 220922: none of them came through with plain printf). Not for the quiesce: it uses
 * loader_log_line(), which is safe with interrupts off.
 */
extern void loader_log_putc(char c);
static int cam_printf(const char *format, ...) __printflike(1, 2);
#define printf cam_printf
#include <vm/memory_types.h>
#include <vm/vm_kern.h>

extern void loader_log_line(const char *line);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern void IOSleep(unsigned int ms);
extern void delay(int us);
/* (step 3's frame memory and the SMMU's lock: as in hakios_pipeline_1853-2720.c and vayu_audio_smmu_925-1160.c) */
extern uint64_t kvtophys(vm_offset_t va);
extern uint64_t loader_recording[3];
extern lck_mtx_t hakios_smmu_lock;
extern void loader_log_line(const char *line);   /* osfmk/arm64/loader_return.c: safe with interrupts off */
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);
/* (the module's own table, from the firmware directory: a pointer into the loaded image) */
extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
/* (sys/vayu_pas.h declares these two as they are added to vayu_pas.c; repeated so this file reads alone.) */
extern uint32_t vayu_rpmh_address(const char *name);
extern bool vayu_rpmh_send(const uint32_t addresses[], const uint32_t values[], unsigned count, const char *who);

/* ---- the blocks ------------------------------------------------------------------------------- */

#define GCC_PHYS                0x00100000UL    /* vayu_bt.c:66 (GCC_PHYS) */
#define GCC_SIZE                0x80000UL       /* vayu_bt.c:67 */

#define CAMCC_PHYS              0x0ad00000UL    /* mainline sm8150.dtsi:3766-3768 */
#define CAMCC_SIZE              0x10000UL       /* its "reg" there: 0xad00000, 0x10000 */

/*
 * The pins come from one place, bsd/sys/vayu_sm8150_tlmm.h: the four tiles and the tile of every
 * pin this port has confirmed, and vayu_tlmm_pin_phys() turns a pin into its cfg register. This
 * file names no tile of its own, so a pin cannot be addressed in the wrong one -- a wrong tile
 * reads another pin, or nothing, and the sensor stays quiet.
 */

/* ---- GCC: the camera's two critical CBCRs ------------------------------------------------------ */

#define GCC_CAMERA_AHB_CBCR     0xb008          /* gcc-sm8150.c:1252-1257, CLK_IS_CRITICAL */
#define GCC_CAMERA_XO_CBCR      0xb044          /* gcc-sm8150.c:1295, CLK_IS_CRITICAL */

#define GCC_CBCR_ENABLE         (1u << 0)       /* CBCR bit 0: enable */
#define GCC_CBCR_OFF            (1u << 31)      /* CBCR bit 31: clock off */

/* ---- camcc: titan_top GDSC and the four MCLKs -------------------------------------------------- */

#define CAMCC_TITAN_TOP_GDSC    0xc1bc          /* camcc-sm8150.c:1883-1891 */
#define CAMCC_GDSCR_SW_COLLAPSE (1u << 0)       /* GDSCR bit 0: 1 = off request */
#define CAMCC_GDSCR_POWER_ON    (1u << 31)      /* GDSCR bit 31: power on */

#define CAMCC_MCLK_CMD(n)       (0x5004u + 0x20u * (n)) /* vendor :1181, :1201, :1221, :1241 */
#define CAMCC_MCLK_CFG(n)       (CAMCC_MCLK_CMD(n) + 0x4u)
#define CAMCC_MCLK_M(n)         (CAMCC_MCLK_CMD(n) + 0x8u)
#define CAMCC_MCLK_N(n)         (CAMCC_MCLK_CMD(n) + 0xcu)
#define CAMCC_MCLK_D(n)         (CAMCC_MCLK_CMD(n) + 0x10u)
#define CAMCC_MCLK_CBCR(n)      (0x501cu + 0x20u * (n)) /* vendor :2191, :2209, :2227, :2245 */

#define CAMCC_CMD_UPDATE        (1u << 0)       /* RCG cmd bit 0: update */
#define CAMCC_CMD_ROOT_OFF      (1u << 31)      /* RCG cmd bit 31: root off */
#define CAMCC_CFG_SRC_MASK      (0x7u << 8)     /* RCG cfg source [10:8] */
#define CAMCC_CFG_SRC_SHFT      8
#define CAMCC_CFG_DIV_MASK      0x1fu           /* RCG cfg divider [4:0] */

/*
 * One MCLK from XO at 19.2 MHz: src_div [4:0] = 2 * div - 1 = 1 for /1, src_sel [10:8] = 0
 * (BI_TCXO, the only parent: map 1), mode [13:12] = 0 (bypass M/N). 19.2 MHz is
 * F(19200000, P_BI_TCXO, 1, 0, 0) in camcc-sm8150.c:1172-1178.
 */
#define CAMCC_MCLK_CFG_XO_19M2  1u

/* ---- TLMM pin registers, as vayu_bt.c decodes them --------------------------------------------- */

#define TLMM_CFG_PULL_MASK      0x3u            /* cfg [1:0] pull: 0 none, 1 down, 3 up */
#define TLMM_CFG_FUNC_SHFT      2               /* cfg [5:2] function */
#define TLMM_CFG_FUNC_MASK      0xfu
#define TLMM_CFG_DRIVE_SHFT     6               /* cfg [8:6] drive: (n + 1) * 2 mA */
#define TLMM_CFG_DRIVE_MASK     0x7u
#define TLMM_CFG_OE_SHFT        9               /* cfg [9] output enable */
#define TLMM_CFG_OE             (1u << TLMM_CFG_OE_SHFT)
#define TLMM_IO_IN              (1u << 0)       /* io [0] input level */
#define TLMM_IO_OUT             (1u << 1)       /* io [1] output level */

/* ---- reading and writing ----------------------------------------------------------------------- */

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

/* (only the registers named in the comment at the top: step 2's camcc/TLMM/PMIC ones, step 3's cameras' ones) */
static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static const char *
cam_clock_state(uint32_t cbcr)
{
	return (cbcr & GCC_CBCR_OFF) ? "OFF" : "on";
}

/* ---- the state of the run ---------------------------------------------------------------------- */

static uint32_t g_level, g_sensor_mask = 0x1, g_xnu_tlmm, g_shared = 1, g_pause_ms = 2200, g_hold_ms;
static uint32_t g_cam;                  /* vayu_camera_cam: 0 = rear IMX582, 1 = front S5K3T2 (2: both, g_both), 3 = ultrawide OV8856 */
static bool g_both;                     /* vayu_camera_cam=2: step 4 for the rear, then for the front */
static uint32_t g_uw;                   /* vayu_cam_uw=1: the ultrawide OV8856 is there as the third camera (sensor 3) */
static uint32_t g_uw_pin;               /* vayu_cam_uw_pin=1: this file may drive gpio 94 (the ultrawide's VANA-EN) */
static uint32_t g_uw_lanes;             /* vayu_cam_uw_lanes: 2 (the module's laneAssign 0x10) or 4 (the falsifier) */
static uint32_t g_clk;                  /* vayu_camera_clk: 0 = every camera RCG from XO, 1 = PLL0 and the svs rates */
static uint32_t g_settle = 0x20;        /* vayu_camera_settle: step 4's CSIPHY settle count (a HYPOTHESIS) */
static uint32_t g_frames_ms = 2000;     /* vayu_camera_frames_ms: step 4's wait for WM0's done */
static uint32_t g_exposure, g_gain;     /* vayu_camera_exposure / vayu_camera_gain: 0 = not written (the default) */
static uint32_t g_ae;                   /* vayu_camera_ae=1: the camera row's long frame, exposure and gain */
static uint32_t g_af;                   /* vayu_camera_af=1: step 6 drives the rear DW9800 lens motor (amendment 3) */
static uint32_t g_af_settle;            /* vayu_cam_af_settle: ms between a lens move and the next frame (0: none) */
static uint32_t g_cam_mode;             /* vayu_cam_mode: 0 = steps 4-6's modes; 1|2|3 = the rear's starting mode */
static uint32_t g_af2;                  /* vayu_cam_af2=1: this file's own sharpness/phase sweep of the motor */
static uint32_t g_af2_settle;           /* vayu_cam_af2_settle=N: the frames after a move that are not measured */
static uint32_t g_skip_ms = 500;        /* vayu_camera_skip_ms: step 4 lets the sensor run this long before RDI 0 takes a frame */
static bool g_rdi_hold;                 /* step 4: csid_config() leaves RDI 0 halted; the step resumes it after the skip */
static uint32_t g_tpg_w = 640, g_tpg_h = 480;   /* vayu_camera_tpg_w / _h: the test pattern's size */
static uint32_t g_fake_fps = 10;        /* vayu_camera_fake_fps: step 5's synthetic frames a second */
static vm_offset_t gcc_va, camcc_va;
static bool g_camcc_ok;                 /* step 1's verdict: camcc may be read and written */
static bool g_gdsc_ours;                /* this run turned the titan_top GDSC on: turn it off */
static uint32_t g_mclk_on_mask;         /* the MCLKs this run left running */
static volatile bool g_sensor_powered;  /* a step-2 or step-4 sensor is powered: the quiesce must act */
static volatile bool g_pipeline_running; /* step 3 or 4: while the paths run, the quiesce must act */
static bool g_csiphy_running;           /* step 4's CSIPHY was brought up: csiphy_down() resets it */
static uint32_t g_raised;               /* pin-table bits of the output pins driven high */
static bool g_custom1_said;             /* the "no custom1 supply" note, once per run */
static uint32_t g_uw_fix;               /* vayu_cam_uw_fix=1: the OV8856's own exposure, gain and PLL/MIPI registers */
static uint32_t g_front_fix;            /* vayu_cam_front_fix=1: the S5K3T2's own exposure, gain and PLL registers */
static uint32_t g_ae_long;              /* vayu_cam_ae_long=1: stills mode honors AE's 0x0340 long frame */
static uint32_t g_imx582_ghold;         /* vayu_cam_imx582_ghold=1: the IMX582's 0x0202/0x0204 in one group-held bank (0x0104) */
static uint32_t g_front_orient;         /* vayu_cam_front_orient=0..3: what 0x0101 is given (0: the sensor's own) */
static bool g_settle_given;             /* vayu_camera_settle was on the boot line: the fixes do not work it out */
static bool cam_ov_written;             /* this session wrote the OV8856's 0x3500../0x3508.. (vayu_cam_uw_fix=1) */
static uint32_t cam_orient;             /* the image orientation the frames were taken with, as written (0x0101) */

/* ---- the pins, with their roles ---------------------------------------------------------------- */

struct cam_pin {
	uint32_t pin;
	const char *name;
	const char *fn1;        /* function 1's meaning here, or NULL when it is not a camera function */
};

#define CAM_PIN_COUNT   (sizeof(cam_pins) / sizeof(cam_pins[0]))

/*
 * All 22 camera pins (the Phase 1 plan's §1). The roles are from vendor
 * vayu-sm8150-camera-sensor-mtp.dtsi:156-503; the CCI and MCLK functions are the SoC's
 * (pinctrl-sm8150.c), and each pin's tile is bsd/sys/vayu_sm8150_tlmm.h's, not this file's.
 * The table is the allow-list for every TLMM write in this file.
 */
static const struct cam_pin cam_pins[] = {
	/* GPIO 13-16: MCLK0-3, function 1 = cam_mclk; north tile */
	{ 13, "MCLK0",             " (cam_mclk)" },
	{ 14, "MCLK1",             " (cam_mclk)" },
	{ 15, "MCLK2",             " (cam_mclk)" },
	{ 16, "MCLK3",             " (cam_mclk)" },
	/* GPIO 17-20, 31-34: CCI0-M0, CCI0-M1, CCI1-M0, CCI1-M1, function 1 = cci_i2c; north tile */
	{ 17, "CCI0-M0 SDA",       " (cci_i2c)" },
	{ 18, "CCI0-M0 SCL",       " (cci_i2c)" },
	{ 19, "CCI0-M1 SDA",       " (cci_i2c)" },
	{ 20, "CCI0-M1 SCL",       " (cci_i2c)" },
	{ 31, "CCI1-M0 SDA",       " (cci_i2c)" },
	{ 32, "CCI1-M0 SCL",       " (cci_i2c)" },
	{ 33, "CCI1-M1 SDA",       " (cci_i2c)" },
	{ 34, "CCI1-M1 SCL",       " (cci_i2c)" },
	/* GPIO 84: hi259 standby; north tile */
	{ 84, "hi259 STANDBY",     NULL },
	/* GPIO 94: VANA enable of ov02b1b, ov8856 and hi259; north tile */
	{ 94, "VANA-EN",           NULL },
	/* GPIO 23: ov02b1b reset; east tile */
	{ 23, "ov02b1b RESET",     NULL },
	/* GPIO 27: hi259 reset; east tile */
	{ 27, "hi259 RESET",       NULL },
	/* GPIO 28: ov8856 reset; east tile */
	{ 28, "ov8856 RESET",      NULL },
	/* GPIO 30: imx582 reset; east tile */
	{ 30, "imx582 RESET",      NULL },
	/* GPIO 54: s5k3t2 reset; south tile */
	{ 54, "s5k3t2 RESET",      NULL },
	/* GPIO 59: imx582 VDIG enable; south tile */
	{ 59, "imx582 VDIG-EN",    NULL },
	/* GPIO 118: s5k3t2 VDIG enable; south tile */
	{ 118, "s5k3t2 VDIG-EN",   NULL },
	/* GPIO 125: ov02b1b standby; west tile */
	{ 125, "ov02b1b STANDBY",  NULL },
	/* GPIO 24: the rear actuator's VAF enable (actuator_rear_regulator, 2.8 V from BOB:
	 * vayu-sm8150-camera-sensor-mtp.dtsi:56-66); east tile. TLMM exception 3, amendment 3. */
	{ 24, "actuator VAF-EN",   NULL },
};

/* Each pin's 0x1000 page, mapped once and kept (cam_pin_page()); also what the quiesce walks. */
static vm_offset_t cam_pin_va[CAM_PIN_COUNT];

/*
 * The output pins of TLMM exception 3 (the bring-up notes): the only ones cam_gpio_set() may
 * drive (the I2C pins use cam_line()). 27 (hi259 reset), 84 (hi259 standby), 94 (VANA-EN) and 125
 * (ov02b1b standby) are read in step 1 but never written: 27, 94 and 125 have a second owner in the
 * phone's live DT (panel ESD irq, msm_tspp tsif1, aqt1000), and the loader leaves 84 alone.
 */
static bool
cam_pin_is_output(uint32_t pin)
{
	switch (pin) {
	case 23:
	case 28:
	case 30:
	case 54:
	case 59:
	case 118:
	case 24:        /* (amendment 3: the actuator's VAF enable, only with vayu_camera_af=1) */
		return true;
	}
	return false;
}

/*
 * GPIO 94, the ultrawide's VANA enable. It has a second owner in the phone's live DT (msm_tspp's
 * tsif1_signals_active) and is outside TLMM exception 3, so this file leaves it alone unless
 * vayu_cam_uw_pin=1 says the maintainers have granted it (a new amendment). It is then set up here
 * exactly as the loader sets up the other camera outputs: function 0, no pull, 2 mA, level low, then
 * OE. A loader that already made it an output (a future boot image) is used as it is.
 * (The code is below cam_pin_page(), which it needs.)
 */
static bool cam_uw_pin_ready(void);
static bool cam_uw_pin_claim(void);

static int
cam_pin_index(uint32_t pin)
{
	for (unsigned i = 0; i < CAM_PIN_COUNT; i++) {
		if (cam_pins[i].pin == pin) {
			return (int)i;
		}
	}
	return -1;
}

/*
 * A pin's 0x1000 page, mapped once and kept (22 pages at most). 0 if it cannot be mapped; the
 * caller says so.
 */
static vm_offset_t
cam_pin_page(uint32_t pin)
{
	int index = cam_pin_index(pin);
	vm_offset_t page;
	uint32_t phys;

	if (index < 0) {
		return 0;
	}
	if (cam_pin_va[index] != 0) {
		return cam_pin_va[index];
	}
	phys = vayu_tlmm_pin_phys(cam_pins[index].pin);
	if (phys == 0) {
		printf("vayu-camera: gpio%u (%s) is in no confirmed TLMM tile (sys/vayu_sm8150_tlmm.h): "
		    "the pin is not addressed\n", cam_pins[index].pin, cam_pins[index].name);
		return 0;
	}
	page = ml_io_map((vm_offset_t)phys, VAYU_TLMM_PIN_STRIDE);
	if (page != 0) {
		cam_pin_va[index] = page;
	}
	return page;
}

/* see the note above cam_pin_index() */
static bool
cam_uw_pin_ready(void)
{
	vm_offset_t page = cam_pin_page(94);
	uint32_t cfg;

	if (page == 0) {
		return false;
	}
	cfg = rd(page);
	return ((cfg >> TLMM_CFG_FUNC_SHFT) & TLMM_CFG_FUNC_MASK) == 0 && ((cfg >> TLMM_CFG_OE_SHFT) & 1) != 0;
}

static bool
cam_uw_pin_claim(void)
{
	vm_offset_t page = cam_pin_page(94);
	uint32_t io;

	if (page == 0) {
		printf("vayu-camera: gpio94 (the ultrawide's VANA-EN) cannot be mapped: the ultrawide stays off\n");
		return false;
	}
	if (cam_uw_pin_ready()) {
		printf("vayu-camera: gpio94 (the ultrawide's VANA-EN) is the loader's output (cfg %#x): used as it is\n",
		    rd(page));
		return true;
	}
	if (!g_uw_pin) {
		printf("vayu-camera: gpio94 (the ultrawide's VANA-EN) is outside TLMM exception 3 and the loader did "
		    "not set it up: the ultrawide cannot be powered (needs vayu_cam_uw_pin=1, a maintainers' ruling)\n");
		return false;
	}
	io = rd(page + 4) & ~(TLMM_IO_OUT | TLMM_IO_IN);
	wr(page + 4, io);                       /* level low before OE, as the loader does */
	wr(page, TLMM_CFG_OE);                  /* function 0, no pull, 2 mA, output */
	__asm__ volatile ("dsb sy");
	printf("vayu-camera: gpio94 taken as an output for the ultrawide (cfg %#x, io %#x): "
	    "vayu_cam_uw_pin=1, TLMM exception 3's amendment for the OV8856's VANA-EN\n", rd(page), rd(page + 4));
	return cam_uw_pin_ready();
}

static unsigned
cam_pin_level(uint32_t pin)
{
	vm_offset_t page = cam_pin_page(pin);

	return page == 0 ? 1 : (rd(page + 4) & TLMM_IO_IN);
}

/* ---- the sensor table -------------------------------------------------------------------------- */

enum cam_step_kind {
	CAM_VIO,
	CAM_VANA,
	CAM_VDIG,
	CAM_CUSTOM1,
	CAM_CUSTOM2,
	CAM_MCLK,
	CAM_RESET,
	CAM_STANDBY,
};

struct cam_step {
	uint8_t kind;
	uint8_t value;          /* 1 = on/high, 0 = off/low */
	uint16_t delay_ms;      /* IOSleep after the step, as the module's powerSetting says */
};

struct cam_sensor {
	const char *name;
	uint8_t sda, scl;
	uint8_t addr7;
	uint8_t reg_bytes, data_bytes;
	uint16_t id_reg;
	uint16_t id;
	uint8_t mclk;
	int reset, standby, vdig_gpio, vana_gpio;  /* -1: not there */
	const char *vana_rail, *vdig_rail, *custom2_rail;
	const struct cam_step *up, *down;
	unsigned up_count, down_count;
	bool probe_only;        /* the ACK probe only: the id read could write a register (see the table) */
	const char *skip;       /* not probed at all, and why */
};

/* module powerSetting: com.qti.sensormodule.vayu_imx582.bin (DT node @0, vendor dtsi:156-202) */
static const struct cam_step imx582_up[] = {
	{ CAM_CUSTOM2, 1, 5 }, { CAM_VANA, 1, 0 }, { CAM_CUSTOM1, 1, 0 }, { CAM_VDIG, 1, 0 },
	{ CAM_VIO, 1, 0 }, { CAM_MCLK, 1, 10 }, { CAM_RESET, 1, 2 },
};
static const struct cam_step imx582_down[] = {
	{ CAM_RESET, 0, 2 }, { CAM_MCLK, 0, 0 }, { CAM_VIO, 0, 0 }, { CAM_VDIG, 0, 0 },
	{ CAM_CUSTOM1, 0, 0 }, { CAM_VANA, 0, 20 }, { CAM_CUSTOM2, 0, 0 },
};

/* com.qti.sensormodule.vayu_ov02b1b.bin (DT node @1) */
static const struct cam_step ov02b1b_up[] = {
	{ CAM_RESET, 0, 1 }, { CAM_VIO, 1, 1 }, { CAM_VANA, 1, 5 }, { CAM_STANDBY, 1, 1 },
	{ CAM_MCLK, 1, 4 }, { CAM_RESET, 1, 9 },
};
static const struct cam_step ov02b1b_down[] = {
	{ CAM_RESET, 0, 1 }, { CAM_MCLK, 0, 1 }, { CAM_STANDBY, 0, 0 }, { CAM_VANA, 0, 0 },
	{ CAM_VIO, 0, 0 },
};

/* com.qti.sensormodule.vayu_s5k3t2.bin (DT node @2) */
static const struct cam_step s5k3t2_up[] = {
	{ CAM_STANDBY, 0, 1 }, { CAM_VDIG, 1, 0 }, { CAM_VIO, 1, 0 }, { CAM_MCLK, 1, 1 },
	{ CAM_RESET, 1, 1 },
};
static const struct cam_step s5k3t2_down[] = {
	{ CAM_RESET, 0, 1 }, { CAM_MCLK, 0, 1 }, { CAM_VIO, 0, 0 }, { CAM_VDIG, 0, 0 },
	{ CAM_STANDBY, 1, 1 },
};

/* com.qti.sensormodule.vayu_ov8856.bin (DT node @3) */
static const struct cam_step ov8856_up[] = {
	{ CAM_CUSTOM1, 1, 5 }, { CAM_VANA, 1, 0 }, { CAM_VIO, 1, 0 }, { CAM_VDIG, 1, 0 },
	{ CAM_MCLK, 1, 10 }, { CAM_RESET, 1, 2 },
};
static const struct cam_step ov8856_down[] = {
	{ CAM_RESET, 0, 1 }, { CAM_MCLK, 0, 1 }, { CAM_VDIG, 0, 0 }, { CAM_VIO, 0, 0 },
	{ CAM_VANA, 0, 20 }, { CAM_CUSTOM1, 0, 0 },
};

/* com.qti.sensormodule.vayu_hi259.bin (DT node @4) */
static const struct cam_step hi259_up[] = {
	{ CAM_RESET, 0, 3 }, { CAM_STANDBY, 0, 3 }, { CAM_VIO, 1, 0 }, { CAM_VANA, 1, 10 },
	{ CAM_MCLK, 1, 2 }, { CAM_STANDBY, 1, 5 }, { CAM_RESET, 1, 10 },
};
static const struct cam_step hi259_down[] = {
	{ CAM_RESET, 0, 1 }, { CAM_MCLK, 0, 1 }, { CAM_STANDBY, 0, 1 }, { CAM_VANA, 0, 1 },
	{ CAM_VIO, 0, 0 },
};

/*
 * The module table. The DT index is the node @N of vendor vayu-sm8150-camera-sensor-mtp.dtsi;
 * the values are the modules' (TheMuppets proprietary_vendor_xiaomi_vayu @56e4960).
 */
static const struct cam_sensor cam_sensors[] = {
	{
		.name = "imx582", .sda = 19, .scl = 20, .addr7 = 0x10,
		.reg_bytes = 2, .data_bytes = 2, .id_reg = 0x0016, .id = 0x0582, .mclk = 1,
		.reset = 30, .standby = -1, .vdig_gpio = 59, .vana_gpio = -1,
		.vana_rail = "smpa5", .vdig_rail = "smpc8", .custom2_rail = "bobc1",
		.up = imx582_up, .down = imx582_down,
		.up_count = sizeof(imx582_up) / sizeof(imx582_up[0]),
		.down_count = sizeof(imx582_down) / sizeof(imx582_down[0]),
	},
	{
		.name = "ov02b1b", .sda = 33, .scl = 34, .addr7 = 0x3c,
		.reg_bytes = 2, .data_bytes = 2, .id_reg = 0x0203, .id = 0x002b, .mclk = 2,
		/* standby 125 and VANA-EN 94 are outside TLMM exception 3: those steps are skipped */
		.reset = 23, .standby = -1, .vdig_gpio = -1, .vana_gpio = -1,
		.vana_rail = "bobc1", .vdig_rail = NULL, .custom2_rail = NULL,
		.up = ov02b1b_up, .down = ov02b1b_down,
		.up_count = sizeof(ov02b1b_up) / sizeof(ov02b1b_up[0]),
		.down_count = sizeof(ov02b1b_down) / sizeof(ov02b1b_down[0]),
		/*
		 * HYPOTHESIS: the module's 2-byte register address 0x0203 does not fit the OV02B family's
		 * 8-bit registers; sent to an 8-bit device its second byte would be a register write.
		 */
		.probe_only = true,
	},
	{
		.name = "s5k3t2", .sda = 17, .scl = 18, .addr7 = 0x10,
		.reg_bytes = 2, .data_bytes = 2, .id_reg = 0x0000, .id = 0x3142, .mclk = 0,
		.reset = 54, .standby = -1, .vdig_gpio = 118, .vana_gpio = -1,
		.vana_rail = "bobc1", .vdig_rail = "smpc8", .custom2_rail = NULL,
		.up = s5k3t2_up, .down = s5k3t2_down,
		.up_count = sizeof(s5k3t2_up) / sizeof(s5k3t2_up[0]),
		.down_count = sizeof(s5k3t2_down) / sizeof(s5k3t2_down[0]),
	},
	{
		.name = "ov8856", .sda = 33, .scl = 34, .addr7 = 0x36,
		.reg_bytes = 2, .data_bytes = 2, .id_reg = 0x300b, .id = 0x885a, .mclk = 3,
		/*
		 * VANA-EN gpio 94: outside TLMM exception 3 (msm_tspp's tsif1_signals_active), so it is
		 * driven only under vayu_cam_uw_pin=1 or when the loader has made it an output; cam_gpio_set()
		 * skips it (without failing the sequence) otherwise.
		 */
		.reset = 28, .standby = -1, .vdig_gpio = -1, .vana_gpio = 94,
		.vana_rail = "bobc1", .vdig_rail = "smpc8", .custom2_rail = NULL,
		.up = ov8856_up, .down = ov8856_down,
		.up_count = sizeof(ov8856_up) / sizeof(ov8856_up[0]),
		.down_count = sizeof(ov8856_down) / sizeof(ov8856_down[0]),
	},
	{
		.name = "hi259", .sda = 33, .scl = 34, .addr7 = 0x38,
		.reg_bytes = 1, .data_bytes = 1, .id_reg = 0x04, .id = 0xe1, .mclk = 3,
		.reset = 27, .standby = 84, .vdig_gpio = -1, .vana_gpio = 94,
		.vana_rail = "bobc1", .vdig_rail = NULL, .custom2_rail = NULL,
		.up = hi259_up, .down = hi259_down,
		.up_count = sizeof(hi259_up) / sizeof(hi259_up[0]),
		.down_count = sizeof(hi259_down) / sizeof(hi259_down[0]),
		.skip = "its reset (gpio 27) has a second owner in the DT: outside TLMM exception 3",
	},
};

/* ---- step 4's per-camera configuration --------------------------------------------------------- */

/*
 * One mode of a camera, as the module's resolutionData has it. `block' is the mode's block in
 * fw/camera-*.tab (one block per mode, not in git); `fps_milli' is frames a second in thousandths
 * (60080 = 60.08). Mode 0 is the one step 4 streams and the one step 6 starts with; mode 1 is the
 * vendor's full 4:3 stills mode, which only step 6 uses, chosen by HAKIOS_CAMERA_SENSOR's b.
 *
 * `fps_milli' 0 is a vendor block whose module file does not say the rate (vayu_cam_mode's modes):
 * the header's line time is then measured from the SOF spacing after the session's first frames
 * (cam_real_frame()), and the session's first exposure is the block's own frame length less the
 * margin -- the longest the block takes, which needs no line time at all.
 */
struct cam_mode {
	const char *name;               /* "usual" / "full" / "4k" / "remosaic" (for the logs) */
	const char *block;              /* the mode block's name in the table: res3 / res1 / res2 / res0 */
	uint32_t width, height;
	uint32_t fps_milli;             /* 60080 = 60.08 fps; 30030 = 30.03, 30130 = 30.13; 0 = measured */
};

/*
 * The two cameras' own register blocks that vayu_cam_uw_fix=1 and vayu_cam_front_fix=1 re-read
 * after the vendor tables (cam_fix_regs()). Nothing of ours is written into them: the value put
 * back is the vendor table's own (the mode block's, then the init block's), and a register the
 * table does not set is not touched. A sensor that kept a reset value here runs its pixel clock
 * at the wrong rate (no CSI-2 packets) or its frame at a length the exposure does not fit.
 *
 *   OV8856  0x0300..0x0305, 0x030b..0x030d, 0x031e  the PLL the vendor's init sets for the
 *           module's 19.2 MHz MCLK (0x0300 0x07, 0x0302 0x12, 0x0303 0x01, 0x030b 0x05,
 *           0x030d 0x96, 0x031e 0x0c -- the decoded module, vayu-ds-20261103/CAMUW_REPORT.md §1.2),
 *           0x4800/0x4837 the MIPI control and the PCLK period, 0x380c/0x380d the line length,
 *           0x380e/0x380f the frame length the exposure is clamped to
 *   S5K3T2  0x0300..0x0307 SMIA-CCS's PLL block (0x0302/0x0303 the multiplier), 0x0340/0x0342
 *           the frame and the line length (both 2-byte registers, as 0x0340 already is in
 *           cam_stream_up())
 */
static const uint16_t ov_fix_regs[] = {
	0x0300, 0x0301, 0x0302, 0x0303, 0x0304, 0x0305, 0x030b, 0x030c, 0x030d, 0x031e,
	0x4800, 0x4837, 0x380c, 0x380d, 0x380e, 0x380f,
};

static const uint16_t s5_fix_regs[] = {
	0x0300, 0x0301, 0x0302, 0x0303, 0x0304, 0x0305, 0x0306, 0x0307,
	0x0340, 0x0342,
};

/*
 * Modes a camera row has room for: the base pair (0 usual, 1 full) and, on the IMX582 and only with
 * vayu_cam_mode=, its 4K (res2) and 48 MP (res0) blocks. A row whose mode_count is 2 has exactly the
 * base pair, which is what every row is until cam_modes_enable() is called.
 */
#define CAM_STREAM_MODES        4

/*
 * One row per camera that step 4 can stream. The rows differ in the sensor, its table, its modes,
 * and which CSIPHY and camcc PHY clocks carry it; the two older rows use four lanes and lane
 * assignment 0x3210, the ultrawide two lanes and 0x10 (its module's laneAssign).
 * Sources: the modules' streamConfiguration and resolutionData (the modes: IMX582 res3 1920x1080
 * 60.08 fps and res1 4000x3000 30.03 fps; S5K3T2 res2 1280x720 120.41 fps and res1 2592x1940
 * 30.13 fps, both mode 1 entries dt 0x2b, laneAssign 0x3210), vendor sm8150-camera.dtsi:47-100
 * (CSIPHY1/2), camcc-sm8150.c:678/:698, :1511/:1529 and :1583/:1601 (the timers and their
 * branches). CSID's phy_sel is the CSIPHY's index (INFERENCE: camera_v3 cam_ife_csid_core.c:831).
 */
struct cam_stream_cfg {
	const char *name;               /* the summary label and the log prefix: imx582 / s5k3t2 */
	unsigned sensor;                /* index into cam_sensors[] */
	const char *tab;                /* the table in fw/ (built on the host, not in git) */
	unsigned mode_count;            /* two: the usual mode and the full one; more with vayu_cam_mode= */
	struct cam_mode modes[CAM_STREAM_MODES];        /* mode 0 first, mode 1 second */
	unsigned lanes;
	uint32_t lane_cfg;
	uint32_t lane_mask;             /* CSIPHY 0x814: data0 0x01, clock 0x80, data1 0x04, data2 0x10, data3 0x40 */
	unsigned csiphy;                /* 0, 1 or 2 */
	vm_offset_t csiphy_phys;
	unsigned phy_sel;               /* CSID's RX phy select */
	uint32_t timer_cmd;             /* csiNphytimer's RCG command */
	uint32_t timer_cbcr;            /* csiNphytimer's branch */
	uint32_t phy_cbcr;              /* csiphyN's branch */
	uint32_t bayer;                 /* the frame header's: 0 RGGB */
	const char *header;             /* the header's sensor name: IMX582 / S5K3T2 */
	/*
	 * Mode 0 only. vayu_camera_ae=1 (the maintainers' ruling 2026-10-25: 0x0202/0x0204/0x0340 before
	 * stream-on): a long frame, a long exposure and a moderate gain, ~16x the light of the vendor
	 * mode, so one run tells "the scene is dark" from "the exposure is the problem". Step 6 mode 1
	 * writes none of these three: its frame length is the vendor block's own, and its exposure and
	 * gain are the usual mode's last ones (cam_real_start/cam_still_ae), not these.
	 */
	uint16_t ae_frame_lines;        /* 0x0340: 4x the mode's (IMX582 res3 0x04ee, S5K3T2 res2 0x03e0); 0: no write */
	uint16_t ae_lines;              /* 0x0202: frame lines - 48 (the vendor's own margin in res3: 0x04ee - 0x04be) */
	uint16_t ae_gain;               /* 0x0204: 4x (Sony 1024 - 1024/4 = 0x300; Samsung 0x20 per 1x = 0x80: HYPOTHESIS) */
	/*
	 * The ultrawide OV8856 keeps the exposure and the gain its own mode block wrote (0x3501/0x3508,
	 * not the SMIA 0x0202/0x0204 pair the other two use): no AE write of ours reaches it, and the
	 * frame header reports the mode block's own values. False for the IMX582 and the S5K3T2.
	 */
	bool fixed_exposure;
	/*
	 * vayu_cam_uw_fix=1 and vayu_cam_front_fix=1 (both default 0), per row: `fix' is the boot-arg
	 * that turns them on, `fix_name' what its register block is called in the log, `fix_regs' the
	 * block cam_fix_regs() re-reads and puts back from the vendor table, `gain_unity'/`gain_max'
	 * the exposure block's 1x and ceiling (the same numbers as this camera's ABI rows in
	 * cam_real_sensors[]), `fix_margin' the vendor's own room between the exposure and the frame,
	 * and `ov' says the exposure lives in the OV8856's own block (0x3500..0x3502 in 16ths of a
	 * line, 0x3508/0x3509 the analog gain) and not in SMIA's 0x0202/0x0204.
	 */
	uint32_t *fix;
	const char *fix_name;
	const uint16_t *fix_regs;
	unsigned fix_regs_count;
	uint32_t gain_unity, gain_max;
	uint32_t fix_margin;
	bool ov;
};

/* (not const: vayu_camera_fps rewrites ae_frame_lines/ae_lines once, at init, before any session) */
static struct cam_stream_cfg cam_streams[] = {
	{
		.name = "imx582", .sensor = 0, .tab = "camera-imx582.tab",
		.mode_count = 2,
		.modes = {
			{ .name = "usual", .block = "res3", .width = 1920, .height = 1080, .fps_milli = 60080 },
			{ .name = "full",  .block = "res1", .width = 4000, .height = 3000, .fps_milli = 30030 },
		},
		.lanes = 4, .lane_cfg = 0x3210, .lane_mask = 0xd5,
		.csiphy = 1, .csiphy_phys = 0x0ac66000UL, .phy_sel = 1,
		.timer_cmd = 0x6028, .timer_cbcr = 0x6040, .phy_cbcr = 0x6044,
		.bayer = 0, .header = "IMX582",       /* RGGB: colorFilterArrangement 3 in CamX's order (tools/camsensor.py:142) */
		.ae_frame_lines = 0x13b8, .ae_lines = 0x1388, .ae_gain = 0x300,
	},
	{
		.name = "s5k3t2", .sensor = 2, .tab = "camera-s5k3t2.tab",
		.mode_count = 2,
		.modes = {
			{ .name = "usual", .block = "res2", .width = 1280, .height = 720, .fps_milli = 120410 },
			{ .name = "full",  .block = "res1", .width = 2592, .height = 1940, .fps_milli = 30130 },
		},
		.lanes = 4, .lane_cfg = 0x3210, .lane_mask = 0xd5,
		.csiphy = 2, .csiphy_phys = 0x0ac67000UL, .phy_sel = 2,
		.timer_cmd = 0x604c, .timer_cbcr = 0x6064, .phy_cbcr = 0x6068,
		.bayer = 2, .header = "S5K3T2",       /* GBRG: the module's colorFilterArrangement 1 in CamX's order (0 BGGR, 1 GBRG, 2 GRBG, 3 RGGB: tools/camsensor.py:31-32, :142); a tester's magenta selfie with RGGB (a test run) */
		.ae_frame_lines = 0x0f80, .ae_lines = 0x0f50, .ae_gain = 0x80,
		/*
		 * vayu_cam_front_fix=1: the SMIA pair's 1x and ceiling are the ABI rows' (0x20 is 1x,
		 * 0x200 16x, the module's own sensorDriverData maximum), the room between the exposure
		 * and the frame the row's 48 lines.
		 */
		.fix = &g_front_fix, .fix_name = "PLL, frame and line length",
		.fix_regs = s5_fix_regs, .fix_regs_count = sizeof(s5_fix_regs) / sizeof(s5_fix_regs[0]),
		.gain_unity = 0x20, .gain_max = 0x200, .fix_margin = 48,
	},
	/*
	 * The ultrawide: OV8856 on CSIPHY0 (vendor dtsi cam-sensor@3, csiphy-sd-index 0; CCI1 M1 33/34 at
	 * 0x36; MCLK3 19.2 MHz; reset 28; VANA-EN gpio 94).
	 *
	 * LANES (FACT, vendor modules, both variants): laneAssign is 0x10, i.e. TWO data lanes, lane 0
	 * and lane 1 -- the IMX582's and the S5K3T2's modules say 0x3210 (four) and the HI259's says 0x02
	 * (one, on lane 2), so the field is the lane map and this sensor is wired as a two-lane one. The
	 * 1021-uw run drove it as four lanes (lane cfg 0x3210, CSIPHY 0xd5) and got the chip id MATCH
	 * with 0 MIPI packets: a receiver told to expect four lanes gets no complete CSI-2 packet from a
	 * two-lane stream. lane_mask is CSIPHY 0x814's: data0 0x01 | clock 0x80 | data1 0x04 = 0x85.
	 *
	 * MODES (FACT, the same modules' resolutionData/streamConfiguration): two, both full-resolution
	 * and both RAW10 dt 0x2b -- res0 3264x2448 (HTS 1932, VTS 2482) and res1 3264x1836 (the 16:9
	 * crop of the same array). The binned 1632x1224 frame (HTS 1932, VTS 1246) is what the vendor's
	 * own init block leaves the sensor in; fw/camera-ov8856.tab carries it as "bin0", the mode
	 * block of the usual mode, so that the preview is 2.5 MB a frame and not 10. Mode 1 is res0,
	 * the 8 MP stills mode.
	 *
	 * The exposure is the block's own (fixed_exposure): OV8856 uses 0x3501/0x3502 and 0x3508/0x3509,
	 * not the 0x0202/0x0204 pair, and this port does not write them.
	 *
	 * The line time: HTS 1932 at the vendor's 19.2 MHz PLL (the init block's, not the mainline
	 * driver's 24 MHz one) gives ~13.4 us a line; bin0 at VTS 1246 is ~60 fps, res0 at 2482 is
	 * ~30 fps. INFERENCE from the registers; only the frame timeout and the header's line time
	 * follow it.
	 */
	{
		.name = "ov8856", .sensor = 3, .tab = "camera-ov8856.tab",
		.mode_count = 2,
		.modes = {
			{ .name = "usual", .block = "bin0", .width = 1632, .height = 1224, .fps_milli = 60000 },
			{ .name = "full",  .block = "res0", .width = 3264, .height = 2448, .fps_milli = 30000 },
		},
		.lanes = 2, .lane_cfg = 0x10, .lane_mask = 0x85,
		.csiphy = 0, .csiphy_phys = 0x0ac65000UL, .phy_sel = 0,
		.timer_cmd = 0x6004, .timer_cbcr = 0x601c, .phy_cbcr = 0x6020,
		.bayer = 3, .header = "OV8856",       /* BGGR: the module's colorFilterArrangement 0 in CamX's order (3 - cfa) */
		.ae_frame_lines = 0, .ae_lines = 0, .ae_gain = 0,
		.fixed_exposure = true,
		/*
		 * vayu_cam_uw_fix=1: the exposure's own block, the PLL/MIPI/timing registers the fix
		 * re-reads, the gain's 1x and ceiling (0x100 is 1x; 0x400 is the 4x this row starts
		 * from -- the ABI rows' numbers), and the 16 lines of room the vendor's init keeps
		 * between its 1230-line exposure and its 1246-line bin0 frame.
		 */
		.fix = &g_uw_fix, .fix_name = "PLL, MIPI and timing",
		.fix_regs = ov_fix_regs, .fix_regs_count = sizeof(ov_fix_regs) / sizeof(ov_fix_regs[0]),
		.gain_unity = 0x100, .gain_max = 0x400, .fix_margin = 16, .ov = true,
	},
};

/* The row vayu_camera_cam selected; set before step 4 and used by the table's log prefixes. */
static const struct cam_stream_cfg *g_stream = &cam_streams[0];

/* ---- the rails --------------------------------------------------------------------------------- */

enum cam_rail_kind {
	CAM_RAIL_VIO,           /* ldoc1, the cameras' own XOB regulator: exclusive */
	CAM_RAIL_VANA,          /* per sensor (smpa5 for imx582, bobc1 for the rest) */
	CAM_RAIL_VDIG,          /* smpc8, shared with UFS VCCQ */
	CAM_RAIL_BOB,           /* bobc1, shared with the audio */
	CAM_RAIL_CSI,           /* ldoc3, the CSIPHY's 1.2 V, shared with the DSI PLL */
	CAM_RAIL_COUNT,
};

struct cam_rail {
	const char *id;
	bool shared;            /* true: vote 1 once, never 0 */
	uint32_t addr;          /* vayu_rpmh_address(id), looked up at the start of step 2 */
	bool voted_on;
};

static struct cam_rail cam_rails[CAM_RAIL_COUNT] = {
	[CAM_RAIL_VIO] = { .id = "ldoc1", .shared = false },   /* PM8150L L1, 1.8 V (vendor sm8150-regulator.dtsi:712-716) */
	[CAM_RAIL_VANA] = { .id = "smpa5", .shared = true },   /* PM8150 S5: VANA of imx582 */
	[CAM_RAIL_VDIG] = { .id = "smpc8", .shared = true },   /* PM8150L S8: VDIG, and UFS VCCQ */
	[CAM_RAIL_BOB] = { .id = "bobc1", .shared = true },    /* BOB: shared with the audio */
	[CAM_RAIL_CSI] = { .id = "ldoc3", .shared = true },    /* PM8150L L3, 1.2 V: the CSIPHY's, and the DSI PLL's */
};

static struct cam_rail *
cam_rail_find(const char *id)
{
	if (id == NULL) {
		return NULL;
	}
	for (unsigned i = 0; i < CAM_RAIL_COUNT; i++) {
		if (strcmp(cam_rails[i].id, id) == 0) {
			return &cam_rails[i];
		}
	}
	return NULL;
}

/*
 * The enable vote at vayu_rpmh_address(id) + 4: 1 on, 0 off (vendor rpmh-regulator.c:95-101).
 * A shared rail is only ever voted on, once per run; an "off" for one says so and does nothing.
 * Fills `detail' with the short reason the step line shows.
 */
static bool
cam_rail_vote(struct cam_rail *r, unsigned on, char *detail, size_t size)
{
	uint32_t addr4, value = on ? 1u : 0u;

	if (r == NULL) {
		snprintf(detail, size, "no rail in the DT: skipped");
		return false;
	}
	if (r->shared) {
		if (!on) {
			snprintf(detail, size, "%s is shared: left on", r->id);
			return true;
		}
		if (g_shared == 0) {
			snprintf(detail, size, "%s: shared, not voted", r->id);
			return true;
		}
		if (r->voted_on) {
			snprintf(detail, size, "%s shared: voted 1 already", r->id);
			return true;
		}
		addr4 = r->addr + 4;
		if (!vayu_rpmh_send(&addr4, &value, 1, "vayu-camera")) {
			snprintf(detail, size, "%s shared: vote 1 NOT DONE", r->id);
			return false;
		}
		r->voted_on = true;
		snprintf(detail, size, "%s shared: voted 1", r->id);
		return true;
	}
	addr4 = r->addr + 4;
	if (!vayu_rpmh_send(&addr4, &value, 1, "vayu-camera")) {
		snprintf(detail, size, "%s voted %u: NOT DONE", r->id, value);
		return false;
	}
	snprintf(detail, size, "%s voted %u: done", r->id, value);
	return true;
}

/* ---- small text helpers ------------------------------------------------------------------------ */

static void cam_append(char *buf, size_t size, const char *format, ...) __printflike(3, 4);

static void
cam_append(char *buf, size_t size, const char *format, ...)
{
	size_t at = strlen(buf);
	va_list list;

	if (at + 1 >= size) {
		return;
	}
	va_start(list, format);
	vsnprintf(buf + at, size - at, format, list);
	va_end(list);
}

/* ", " between the items of one step line. */
static const char *
cam_sep(const char *buf)
{
	return buf[0] != 0 ? ", " : "";
}

static void
cam_bytes(char *buf, size_t size, const uint8_t *data, unsigned count)
{
	buf[0] = 0;
	for (unsigned i = 0; i < count; i++) {
		cam_append(buf, size, "%s%02x", i != 0 ? " " : "", data[i]);
	}
}

static const char *
cam_step_name(uint8_t kind)
{
	switch (kind) {
	case CAM_VIO: return "VIO";
	case CAM_VANA: return "VANA";
	case CAM_VDIG: return "VDIG";
	case CAM_CUSTOM1: return "CUSTOM1";
	case CAM_CUSTOM2: return "CUSTOM2";
	case CAM_MCLK: return "MCLK";
	case CAM_RESET: return "RESET";
	case CAM_STANDBY: return "STANDBY";
	}
	return "?";
}

/* ---- TLMM output pins -------------------------------------------------------------------------- */

/*
 * io bit 1 only, read-modify-write. Refuses any pin that is not one of the outputs above.
 * The io read back is in `detail' for the step line.
 */
static bool
cam_gpio_set(uint32_t pin, unsigned high, char *detail, size_t size)
{
	vm_offset_t page;
	uint32_t io;
	int index;

	if (!cam_pin_is_output(pin)) {
		if (pin == 94) {
			/*
			 * The ultrawide's VANA-EN: driven only once cam_uw_pin_ready() says so (the loader
			 * set it up, or vayu_cam_uw_pin=1 claimed it). Otherwise the step is skipped, not
			 * failed, so a probe of the other sensors behaves exactly as it did before.
			 */
			if (!cam_uw_pin_ready()) {
				snprintf(detail, size, "gpio94 (the ultrawide's VANA-EN) is outside TLMM exception 3: "
				    "not driven");
				return true;
			}
		} else {
			snprintf(detail, size, "gpio%u is not an output this file may drive: refused", pin);
			return false;
		}
	}
	page = cam_pin_page(pin);
	if (page == 0) {
		snprintf(detail, size, "gpio%u cannot be mapped: not touched", pin);
		return false;
	}
	io = rd(page + 4);
	io = (io & ~TLMM_IO_OUT) | (high ? TLMM_IO_OUT : 0u);
	wr(page + 4, io);
	index = cam_pin_index(pin);
	if (index >= 0) {
		if (high) {
			g_raised |= 1u << index;
		} else {
			g_raised &= ~(1u << index);
		}
	}
	snprintf(detail, size, "gpio%u -> %u (io reads %#x)", pin, high ? 1 : 0, rd(page + 4));
	return true;
}

/* ---- I2C by hand, as vayu_audio_i2c_part.c does it (hakios.speaker.c) ------------------------- */

struct cam_bus {
	unsigned sda, scl;
	vm_offset_t sda_pg, scl_pg;
};

#define CAM_HALF_BIT_US         5               /* 100 kHz at most */
#define CAM_STRETCH_HALF_BITS   100u
#define CAM_I2C_TIMEOUT_US      20000           /* 20 ms per transaction (a stuck clock stretch, not preemption: see below) */

/* The two pins as they were found at bus_take(): cfg and io exactly, given back at the end. */
static uint32_t i2c_taken_cfg[2], i2c_taken_io[2];
static uint64_t i2c_deadline;
static bool i2c_late;

static void
cam_half_bit(void)
{
	delay(CAM_HALF_BIT_US);
}

static bool
cam_i2c_overdue(void)
{
	if (!i2c_late && mach_absolute_time() > i2c_deadline) {
		i2c_late = true;
	}
	return i2c_late;
}

/*
 * A line is driven low (io bit 1 = 0, then OE set) or let go (OE cleared, the bus's pull-up raises
 * it). Only cfg bit 9 and io bit 1 change: every other cfg bit stays as read at bus_take().
 */
static void
cam_line(struct cam_bus *b, unsigned pin, bool high)
{
	vm_offset_t page = (pin == b->sda) ? b->sda_pg : b->scl_pg;
	uint32_t cfg, io;

	cfg = rd(page);
	if (high) {
		cfg &= ~TLMM_CFG_OE;
		wr(page, cfg);
	} else {
		io = rd(page + 4);
		wr(page + 4, io & ~TLMM_IO_OUT);
		cfg |= TLMM_CFG_OE;
		wr(page, cfg);
	}
}

static void
cam_bus_give_back(struct cam_bus *b)
{
	wr(b->sda_pg + 4, i2c_taken_io[0] & TLMM_IO_OUT);
	wr(b->scl_pg + 4, i2c_taken_io[1] & TLMM_IO_OUT);
	wr(b->sda_pg, i2c_taken_cfg[0]);
	wr(b->scl_pg, i2c_taken_cfg[1]);
}

static void
cam_i2c_begin(void)
{
	uint64_t limit;

	nanoseconds_to_absolutetime(CAM_I2C_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &limit);
	i2c_deadline = mach_absolute_time() + limit;
	i2c_late = false;
}

/* False if the bus is not at rest (both lines must read high after being let go). */
static bool
cam_bus_take(struct cam_bus *b)
{
	i2c_taken_cfg[0] = rd(b->sda_pg);
	i2c_taken_cfg[1] = rd(b->scl_pg);
	i2c_taken_io[0] = rd(b->sda_pg + 4);
	i2c_taken_io[1] = rd(b->scl_pg + 4);
	cam_line(b, b->sda, true);
	cam_line(b, b->scl, true);
	cam_half_bit();
	if (cam_pin_level(b->scl) != 0 && cam_pin_level(b->sda) == 0) {
		/*
		 * A device holds SDA low: a transaction cut off in the middle of a byte (a test run 231946:
		 * the S5K3T2's bus read SDA 0 after a timed-out read). Up to nine clocks let it shift the
		 * rest of its byte out and see a NACK; then a STOP (the I2C specification's bus clear).
		 */
		unsigned clocks = 0;

		while (clocks < 9 && cam_pin_level(b->sda) == 0) {
			cam_line(b, b->scl, false);
			cam_half_bit();
			cam_line(b, b->scl, true);
			cam_half_bit();
			clocks++;
		}
		cam_line(b, b->sda, false);
		cam_half_bit();
		cam_line(b, b->scl, true);
		cam_half_bit();
		cam_line(b, b->sda, true);
		cam_half_bit();
		printf("vayu-camera: i2c gpio%u/%u: SDA was held low; bus clear after %u clocks: SDA %u\n",
		    b->sda, b->scl, clocks, cam_pin_level(b->sda));
	}
	if (cam_pin_level(b->sda) == 0 || cam_pin_level(b->scl) == 0) {
		printf("vayu-camera: i2c gpio%u/%u not at rest (SDA %u, SCL %u): not driven\n",
		    b->sda, b->scl, cam_pin_level(b->sda), cam_pin_level(b->scl));
		cam_bus_give_back(b);
		return false;
	}
	return true;
}

static void
cam_i2c_start(struct cam_bus *b)
{
	cam_line(b, b->sda, true);
	cam_line(b, b->scl, true);
	cam_half_bit();
	cam_line(b, b->sda, false);
	cam_half_bit();
	cam_line(b, b->scl, false);
	cam_half_bit();
}

static void
cam_i2c_stop(struct cam_bus *b)
{
	cam_line(b, b->sda, false);
	cam_half_bit();
	cam_line(b, b->scl, true);
	cam_half_bit();
	cam_line(b, b->sda, true);
	cam_half_bit();
}

/* One bit, with clock stretching (at most 100 half bits) and the transaction's deadline. */
static bool
cam_i2c_bit(struct cam_bus *b, bool out)
{
	bool in;

	if (cam_i2c_overdue()) {
		return true;            /* reads as "not acknowledged": the transaction ends */
	}
	cam_line(b, b->sda, out);
	cam_half_bit();
	cam_line(b, b->scl, true);
	for (unsigned stretched = 0; cam_pin_level(b->scl) == 0 && stretched < CAM_STRETCH_HALF_BITS; stretched++) {
		cam_half_bit();
	}
	cam_half_bit();
	in = cam_pin_level(b->sda);
	cam_line(b, b->scl, false);
	return in;
}

static bool
cam_i2c_write(struct cam_bus *b, uint8_t byte)
{
	for (int bit = 7; bit >= 0; bit--) {
		cam_i2c_bit(b, (byte >> bit) & 1);
	}
	return !cam_i2c_bit(b, true);
}

static uint8_t
cam_i2c_read(struct cam_bus *b, bool more)
{
	uint8_t byte = 0;

	for (int bit = 7; bit >= 0; bit--) {
		byte = (uint8_t)(byte << 1 | (cam_i2c_bit(b, true) ? 1 : 0));
	}
	cam_i2c_bit(b, !more);          /* ACK all but the last byte, NACK the last */
	return byte;
}

/* The one line after a transaction: both pins' cfg and io, read back. */
static void
cam_i2c_show_back(struct cam_bus *b)
{
	printf("vayu-camera: i2c gpio%u/%u given back: cfg %#x/%#x io %#x/%#x\n",
	    b->sda, b->scl, rd(b->sda_pg), rd(b->scl_pg), rd(b->sda_pg + 4), rd(b->scl_pg + 4));
}

/* (a) START, address << 1 | 0, the ACK bit, STOP. No register pointer is written. */
static bool
cam_i2c_probe_raw(struct cam_bus *b, uint8_t addr7)
{
	bool acked;

	cam_i2c_begin();
	if (!cam_bus_take(b)) {
		return false;
	}
	cam_i2c_start(b);
	acked = cam_i2c_write(b, (uint8_t)(addr7 << 1));
	cam_i2c_stop(b);
	cam_bus_give_back(b);
	if (i2c_late) {
		printf("vayu-camera: i2c probe of %#x timed out (5 ms)\n", addr7);
	}
	cam_i2c_show_back(b);
	return acked && !i2c_late;
}

/*
 * (b) START, address W, the register address (big-endian, 1 or 2 bytes), repeated START,
 * address R, the data bytes (ACK all but the last), STOP.
 */
static bool
cam_i2c_read_id_raw(struct cam_bus *b, uint8_t addr7, uint16_t reg, unsigned reg_bytes,
    uint8_t *data, unsigned data_bytes)
{
	bool answered = true;

	cam_i2c_begin();
	if (!cam_bus_take(b)) {
		return false;
	}
	cam_i2c_start(b);
	answered = cam_i2c_write(b, (uint8_t)(addr7 << 1));
	for (unsigned i = reg_bytes; answered && i > 0; i--) {
		answered = cam_i2c_write(b, (uint8_t)((reg >> (8 * (i - 1))) & 0xff));
	}
	if (answered) {
		cam_i2c_start(b);
		answered = cam_i2c_write(b, (uint8_t)(addr7 << 1 | 1));
	}
	for (unsigned i = 0; answered && i < data_bytes; i++) {
		data[i] = cam_i2c_read(b, i + 1 < data_bytes);
	}
	cam_i2c_stop(b);
	cam_bus_give_back(b);
	if (i2c_late) {
		printf("vayu-camera: i2c read of %#x reg %#x timed out (5 ms)\n", addr7, reg);
	}
	cam_i2c_show_back(b);
	return answered && !i2c_late;
}

/*
 * (c) START, address W, the register address (big-endian, 1 or 2 bytes), the value (big-endian,
 * 1 or 2 bytes), STOP. Every byte must be acknowledged; a NACK (or the 5 ms deadline) ends the
 * transaction at once. The whole transaction is one bus_take()/give_back() pair, as the reads are.
 */
static bool
cam_i2c_write_reg_raw(struct cam_bus *b, uint8_t addr7, uint16_t reg, unsigned reg_bytes,
    uint16_t value, unsigned value_bytes)
{
	bool answered = true;

	cam_i2c_begin();
	if (!cam_bus_take(b)) {
		return false;
	}
	cam_i2c_start(b);
	answered = cam_i2c_write(b, (uint8_t)(addr7 << 1));
	for (unsigned i = reg_bytes; answered && i > 0; i--) {
		answered = cam_i2c_write(b, (uint8_t)((reg >> (8 * (i - 1))) & 0xff));
	}
	for (unsigned i = value_bytes; answered && i > 0; i--) {
		answered = cam_i2c_write(b, (uint8_t)((value >> (8 * (i - 1))) & 0xff));
	}
	cam_i2c_stop(b);
	cam_bus_give_back(b);
	if (i2c_late) {
		printf("vayu-camera: i2c write of %#x reg %#x timed out (5 ms)\n", addr7, reg);
	}
	if (!answered || i2c_late) {
		cam_i2c_show_back(b);
	}
	return answered && !i2c_late;
}

/*
 * Each transaction runs with this core's interrupts off (about 0.1-0.6 ms at 100 kHz): the bit-banged
 * clock is ours, so a thread preempted in the middle of a byte only stretches it -- but the deadline
 * then cut the transaction off mid-byte (a test run, 8 busy cores: "i2c write of 0x10 reg
 * 0x61a1 timed out (5 ms)" at the IMX582's init entry 260, and the S5K3T2's ID read). With interrupts
 * off nothing preempts it; the deadline is left for a device that stretches the clock for too long.
 */
static bool
cam_i2c_probe(struct cam_bus *b, uint8_t addr7)
{
	boolean_t was = ml_set_interrupts_enabled(FALSE);
	bool ok = cam_i2c_probe_raw(b, addr7);

	(void)ml_set_interrupts_enabled(was);
	return ok;
}

static bool
cam_i2c_read_id(struct cam_bus *b, uint8_t addr7, uint16_t reg, unsigned reg_bytes, uint8_t *data, unsigned data_bytes)
{
	boolean_t was = ml_set_interrupts_enabled(FALSE);
	bool ok = cam_i2c_read_id_raw(b, addr7, reg, reg_bytes, data, data_bytes);

	(void)ml_set_interrupts_enabled(was);
	return ok;
}

static bool
cam_i2c_write_reg(struct cam_bus *b, uint8_t addr7, uint16_t reg, unsigned reg_bytes, uint16_t value, unsigned value_bytes)
{
	boolean_t was = ml_set_interrupts_enabled(FALSE);
	bool ok = cam_i2c_write_reg_raw(b, addr7, reg, reg_bytes, value, value_bytes);

	(void)ml_set_interrupts_enabled(was);
	return ok;
}

/* ---- camcc: titan_top GDSC and the MCLKs ------------------------------------------------------- */

/* Bounded by time and by a count, never unbounded. */
static bool
cam_wait_bits(vm_offset_t base, uint32_t offset, uint32_t mask, bool set, unsigned us, uint32_t *last)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t value = 0;

	nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &interval);
	for (unsigned tries = 0; tries < 100000; tries++) {
		value = rd(base + offset);
		if (set ? (value & mask) == mask : (value & mask) == 0) {
			*last = value;
			return true;
		}
		if (mach_absolute_time() - start >= interval) {
			break;
		}
		delay(10);
	}
	*last = value;
	return false;
}

static uint32_t
cam_gdsc_us(uint64_t since)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - since, &ns);
	return (uint32_t)(ns / NSEC_PER_USEC);
}

static bool
cam_gdsc_on(void)
{
	uint32_t value, after;
	uint64_t start;

	if (camcc_va == 0) {
		printf("vayu-camera: camcc is not mapped: the titan_top GDSC is not turned on\n");
		return false;
	}
	value = rd(camcc_va + CAMCC_TITAN_TOP_GDSC);
	if ((value & CAMCC_GDSCR_POWER_ON) != 0) {
		printf("vayu-camera: camcc titan_top gdsc was on (0xc1bc = %#x)\n", value);
		return true;
	}
	wr(camcc_va + CAMCC_TITAN_TOP_GDSC, value & ~CAMCC_GDSCR_SW_COLLAPSE);
	start = mach_absolute_time();
	if (!cam_wait_bits(camcc_va, CAMCC_TITAN_TOP_GDSC, CAMCC_GDSCR_POWER_ON, true, 5000, &after)) {
		printf("vayu-camera: titan_top gdsc DID NOT COME ON (%#x)\n", after);
		return false;
	}
	g_gdsc_ours = true;
	printf("vayu-camera: titan_top gdsc on after %u us (0xc1bc = %#x)\n", cam_gdsc_us(start), after);
	return true;
}

static void
cam_gdsc_off(void)
{
	uint32_t value, after;
	uint64_t start;

	if (!g_gdsc_ours || camcc_va == 0) {
		return;
	}
	value = rd(camcc_va + CAMCC_TITAN_TOP_GDSC);
	wr(camcc_va + CAMCC_TITAN_TOP_GDSC, value | CAMCC_GDSCR_SW_COLLAPSE);
	start = mach_absolute_time();
	if (!cam_wait_bits(camcc_va, CAMCC_TITAN_TOP_GDSC, CAMCC_GDSCR_POWER_ON, false, 5000, &after)) {
		printf("vayu-camera: titan_top gdsc DID NOT COLLAPSE (%#x)\n", after);
	} else {
		printf("vayu-camera: titan_top gdsc off after %u us (0xc1bc = %#x)\n", cam_gdsc_us(start), after);
	}
	g_gdsc_ours = false;
}

/*
 * MCLKn on: cfg first (divider /1, source XO, bypass M/N), then the RCG update, then the branch.
 * Each poll is bounded at 500 us; a failure aborts the sensor that asked for the clock.
 */
static bool
cam_mclk_on(unsigned n, char *detail, size_t size)
{
	uint32_t cmd, cfg_reg, cbcr, value;

	if (n > 3 || camcc_va == 0) {
		snprintf(detail, size, "mclk%u: no such clock or camcc not mapped", n);
		return false;
	}
	if (g_mclk_on_mask & (1u << n)) {
		snprintf(detail, size, "mclk%u already running", n);
		return true;
	}
	cmd = CAMCC_MCLK_CMD(n);
	cfg_reg = CAMCC_MCLK_CFG(n);
	cbcr = CAMCC_MCLK_CBCR(n);

	wr(camcc_va + cfg_reg, CAMCC_MCLK_CFG_XO_19M2);
	value = rd(camcc_va + cmd);
	wr(camcc_va + cmd, value | CAMCC_CMD_UPDATE);
	if (!cam_wait_bits(camcc_va, cmd, CAMCC_CMD_UPDATE, false, 500, &value)) {
		printf("vayu-camera: mclk%u rcg did not update (cmd %#x)\n", n, value);
		return false;
	}
	value = rd(camcc_va + cbcr);
	wr(camcc_va + cbcr, value | GCC_CBCR_ENABLE);
	if (!cam_wait_bits(camcc_va, cbcr, GCC_CBCR_OFF, false, 500, &value)) {
		printf("vayu-camera: mclk%u branch DID NOT RUN (cbcr %#x)\n", n, value);
		return false;
	}
	snprintf(detail, size, "mclk%u cmd %#x cfg %#x cbcr %#x", n, rd(camcc_va + cmd),
	    rd(camcc_va + cfg_reg), rd(camcc_va + cbcr));
	g_mclk_on_mask |= 1u << n;
	return true;
}

/* MCLKn off: the branch only; the RCG is left as it is. */
static void
cam_mclk_off(unsigned n, char *detail, size_t size)
{
	uint32_t cbcr, value;

	if (n > 3 || camcc_va == 0) {
		snprintf(detail, size, "mclk%u: no such clock or camcc not mapped", n);
		return;
	}
	cbcr = CAMCC_MCLK_CBCR(n);
	value = rd(camcc_va + cbcr);
	wr(camcc_va + cbcr, value & ~GCC_CBCR_ENABLE);
	if (!cam_wait_bits(camcc_va, cbcr, GCC_CBCR_OFF, true, 500, &value)) {
		printf("vayu-camera: mclk%u branch did not stop (cbcr %#x)\n", n, value);
	}
	snprintf(detail, size, "mclk%u cbcr %#x", n, rd(camcc_va + cbcr));
	g_mclk_on_mask &= ~(1u << n);
}

/* ---- step 2: one sensor's power sequence ------------------------------------------------------- */

struct cam_power {
	bool vio, vana, vdig, custom2, mclk, reset, standby;
};

/*
 * One step of the module's sequence: one line, and the delay that follows it. `up' says whether
 * this is the power-up or the power-down pass; a down step whose resource was never turned on is
 * skipped silently ("only undo what was done"). False only when the sensor must not go on.
 */
static bool
cam_step_exec(const struct cam_sensor *s, const struct cam_step *st, bool up,
    struct cam_power *done, char *detail, size_t size)
{
	const char *state;
	char what[16];
	bool ok = true;

	detail[0] = 0;
	if (!up) {
		switch (st->kind) {
		case CAM_VIO: if (!done->vio) return true; break;
		case CAM_VANA: if (!done->vana) return true; break;
		case CAM_VDIG: if (!done->vdig) return true; break;
		case CAM_CUSTOM1: return true;
		case CAM_CUSTOM2: if (!done->custom2) return true; break;
		case CAM_MCLK: if (!done->mclk) return true; break;
		case CAM_RESET: if (!done->reset) return true; break;
		case CAM_STANDBY: if (!done->standby) return true; break;
		}
	}

	switch (st->kind) {
	case CAM_VIO:
		ok = cam_rail_vote(cam_rail_find("ldoc1"), st->value, detail, size);
		if (up) {
			done->vio = true;   /* even a vote not seen DONE is voted off again */
		}
		break;
	case CAM_VANA: {
		struct cam_rail *r;
		char one[80];
		bool acted = false;

		if (s->vana_gpio >= 0) {
			ok = cam_gpio_set(s->vana_gpio, st->value, one, sizeof(one));
			acted = true;
			cam_append(detail, size, "%s", one);
		}
		if (ok && s->vana_rail != NULL) {
			r = cam_rail_find(s->vana_rail);
			ok = cam_rail_vote(r, st->value, one, sizeof(one));
			acted = true;
			cam_append(detail, size, "%s%s", cam_sep(detail), one);
		}
		if (s->vana_gpio < 0 && s->vana_rail == NULL) {
			cam_append(detail, size, "no VANA pin or supply in the DT: skipped");
		}
		/*
		 * Even a step that failed after the pin was driven must be undone: `acted', not
		 * `ok', is what the power-down pass looks at.
		 */
		if (up && acted) {
			done->vana = true;
		}
		break;
	}
	case CAM_VDIG: {
		struct cam_rail *r;
		char one[80];
		bool acted = false;

		if (s->vdig_rail != NULL) {
			r = cam_rail_find(s->vdig_rail);
			ok = cam_rail_vote(r, st->value, one, sizeof(one));
			acted = true;
			cam_append(detail, size, "%s", one);
		}
		if (ok && s->vdig_gpio >= 0) {
			ok = cam_gpio_set(s->vdig_gpio, st->value, one, sizeof(one));
			acted = true;
			cam_append(detail, size, "%s%s", cam_sep(detail), one);
		}
		if (s->vdig_rail == NULL && s->vdig_gpio < 0) {
			cam_append(detail, size, "no VDIG pin or supply in the DT: skipped");
		}
		if (up && acted) {
			done->vdig = true;
		}
		break;
	}
	case CAM_CUSTOM1:
		/*
		 * No supply of any of these five is CUSTOM1 in the vendor DT: the step is kept in the
		 * sequence (and in the log) and does nothing. The long note is said once per run.
		 */
		if (!g_custom1_said) {
			cam_append(detail, size, "no custom1 supply in the DT: skipped");
			g_custom1_said = true;
		} else {
			cam_append(detail, size, "no custom1 supply in the DT");
		}
		break;
	case CAM_CUSTOM2:
		if (s->custom2_rail != NULL) {
			char one[80];

			ok = cam_rail_vote(cam_rail_find(s->custom2_rail), st->value, one, sizeof(one));
			cam_append(detail, size, "%s", one);
			if (up) {
				done->custom2 = true;
			}
		} else {
			cam_append(detail, size, "no CUSTOM2 supply in the DT: skipped");
		}
		break;
	case CAM_MCLK:
		if (up) {
			ok = cam_mclk_on(s->mclk, detail, size);
			done->mclk = true;  /* a branch enabled but not seen running is switched off again */
		} else {
			cam_mclk_off(s->mclk, detail, size);
			done->mclk = false;
		}
		break;
	case CAM_RESET:
		if (s->reset < 0) {
			cam_append(detail, size, "no reset pin");
		} else {
			ok = cam_gpio_set((uint32_t)s->reset, st->value, detail, size);
			if (ok) {
				done->reset = true;
			}
		}
		break;
	case CAM_STANDBY:
		if (s->standby < 0) {
			cam_append(detail, size, "no standby pin");
		} else {
			ok = cam_gpio_set((uint32_t)s->standby, st->value, detail, size);
			if (ok) {
				done->standby = true;
			}
		}
		break;
	}

	state = (st->kind == CAM_RESET || st->kind == CAM_STANDBY) ? (st->value ? "high" : "low") :
	    (st->value ? "on" : "off");
	if (st->kind == CAM_MCLK) {
		snprintf(what, sizeof(what), "MCLK%u", s->mclk);
	} else {
		snprintf(what, sizeof(what), "%s", cam_step_name(st->kind));
	}
	printf("vayu-camera: %s: %s: %s %s (%s)\n", s->name, up ? "up" : "down", what, state, detail);

	if (ok && st->delay_ms != 0) {
		IOSleep(st->delay_ms);
	}
	return ok;
}

/* ---- step 2: the pin check --------------------------------------------------------------------- */

static bool
cam_pin_complain(const struct cam_sensor *s, uint32_t pin, uint32_t cfg)
{
	printf("vayu-camera: %s: gpio%u is not set up by the loader (cfg %#x): "
	    "needs vayu_cam_pins=1; sensor skipped\n", s->name, pin, cfg);
	return false;
}

/*
 * Read-only: the outputs the sensor uses must be function 0 with OE 1, SDA/SCL function 0 with
 * pull-up, and its MCLK function 1. Nothing is repaired here; the loader's vayu_cam_pins=1 does.
 */
static bool
cam_sensor_pins_ok(const struct cam_sensor *s)
{
	int outputs[] = { s->reset, s->standby, s->vdig_gpio, s->vana_gpio };
	vm_offset_t page;
	uint32_t cfg;

	/* the ultrawide's VANA-EN: claimed here if the maintainers granted it (vayu_cam_uw_pin=1) */
	if (s->vana_gpio == 94 && !cam_uw_pin_claim()) {
		printf("vayu-camera: %s: gpio94 is not set up: the sensor cannot be powered\n", s->name);
		return false;
	}
	for (unsigned i = 0; i < sizeof(outputs) / sizeof(outputs[0]); i++) {
		if (outputs[i] < 0) {
			continue;
		}
		page = cam_pin_page((uint32_t)outputs[i]);
		if (page == 0) {
			return cam_pin_complain(s, (uint32_t)outputs[i], 0);
		}
		cfg = rd(page);
		if (((cfg >> TLMM_CFG_FUNC_SHFT) & TLMM_CFG_FUNC_MASK) != 0 ||
		    ((cfg >> TLMM_CFG_OE_SHFT) & 1) == 0) {
			return cam_pin_complain(s, (uint32_t)outputs[i], cfg);
		}
	}
	for (unsigned i = 0; i < 2; i++) {
		uint32_t pin = i == 0 ? s->sda : s->scl;

		page = cam_pin_page(pin);
		if (page == 0) {
			return cam_pin_complain(s, pin, 0);
		}
		cfg = rd(page);
		if (((cfg >> TLMM_CFG_FUNC_SHFT) & TLMM_CFG_FUNC_MASK) != 0 ||
		    (cfg & TLMM_CFG_PULL_MASK) != 3) {
			return cam_pin_complain(s, pin, cfg);
		}
	}
	page = cam_pin_page(13u + s->mclk);         /* GPIO 13-16: MCLK0-3 */
	if (page == 0) {
		return cam_pin_complain(s, 13u + s->mclk, 0);
	}
	cfg = rd(page);
	if (((cfg >> TLMM_CFG_FUNC_SHFT) & TLMM_CFG_FUNC_MASK) != 1) {
		return cam_pin_complain(s, 13u + s->mclk, cfg);
	}
	return true;
}

/* ---- step 2: one sensor ------------------------------------------------------------------------ */

/*
 * After a power-down, whatever its sequence said: every output pin of this run still high goes low
 * (TLMM exception 3: the outputs end low on every path; s5k3t2's sequence ends with STANDBY high).
 */
static void
cam_outputs_low(const struct cam_sensor *s)
{
	char detail[80];

	for (unsigned i = 0; i < CAM_PIN_COUNT; i++) {
		if ((g_raised & (1u << i)) == 0) {
			continue;
		}
		(void)cam_gpio_set(cam_pins[i].pin, 0, detail, sizeof(detail));
		printf("vayu-camera: %s: left high after the power-down: %s\n", s->name, detail);
	}
}

/*
 * The module's power-up, shared by steps 2 and 4: one line per step, and from the first step on
 * g_sensor_powered says that the quiesce has something to stop. The steps that were done stay in
 * `done' for the power-down.
 */
static bool
cam_sensor_power_up(const struct cam_sensor *s, struct cam_power *done)
{
	char detail[192];
	bool ok = true;

	g_sensor_powered = true;
	for (unsigned i = 0; i < s->up_count; i++) {
		if (!cam_step_exec(s, &s->up[i], true, done, detail, sizeof(detail))) {
			ok = false;
			break;
		}
	}
	return ok;
}

/* The module's power-down, shared by steps 2 and 4: only what was done, the outputs low last. */
static void
cam_sensor_power_down(const struct cam_sensor *s, struct cam_power *done)
{
	char detail[192];

	for (unsigned i = 0; i < s->down_count; i++) {
		(void)cam_step_exec(s, &s->down[i], false, done, detail, sizeof(detail));
	}
	cam_outputs_low(s);
	g_sensor_powered = false;
}

static void
cam_sensor_run(const struct cam_sensor *s, unsigned *answered, unsigned *matched)
{
	struct cam_power done = { 0 };
	struct cam_bus bus;
	uint8_t data[2] = { 0, 0 };
	char bytes[32];
	uint32_t id = 0;
	bool up_ok;

	if (s->skip != NULL) {
		printf("vayu-camera: %s: not probed: %s\n", s->name, s->skip);
		return;
	}
	if (!cam_sensor_pins_ok(s)) {
		return;
	}

	bus.sda = s->sda;
	bus.scl = s->scl;
	bus.sda_pg = cam_pin_page(s->sda);
	bus.scl_pg = cam_pin_page(s->scl);
	if (bus.sda_pg == 0 || bus.scl_pg == 0) {
		printf("vayu-camera: %s: the I2C pins cannot be mapped: sensor skipped\n", s->name);
		return;
	}

	up_ok = cam_sensor_power_up(s, &done);

	if (up_ok) {
		bool acked = cam_i2c_probe(&bus, s->addr7);

		printf("vayu-camera: %s: %#x %s on gpio%u/%u\n", s->name, s->addr7,
		    acked ? "ACK" : "NO ACK", s->sda, s->scl);
		if (acked) {
			(*answered)++;
			if (s->probe_only) {
				printf("vayu-camera: %s: the id is not read (probe only: its register address is "
				    "not trusted)\n", s->name);
			} else if (cam_i2c_read_id(&bus, s->addr7, s->id_reg, s->reg_bytes, data, s->data_bytes)) {
				for (unsigned i = 0; i < s->data_bytes; i++) {
					id = (id << 8) | data[i];
				}
				if (id == s->id) {
					(*matched)++;
				}
				cam_bytes(bytes, sizeof(bytes), data, s->data_bytes);
				printf("vayu-camera: %s: chip id %#x at %#x (expected %#x): %s (bytes %s)\n",
				    s->name, id, s->id_reg, s->id, id == s->id ? "MATCH" : "MISMATCH", bytes);
			} else {
				printf("vayu-camera: %s: the id at %#x was not read\n", s->name, s->id_reg);
			}
		} else {
			printf("vayu-camera: %s: nobody at %#x (SDA %u, SCL %u)\n", s->name, s->addr7,
			    cam_pin_level(s->sda), cam_pin_level(s->scl));
		}
		if (g_hold_ms != 0) {
			IOSleep(g_hold_ms);
		}
	} else {
		printf("vayu-camera: %s: power-up did not finish: powering down what was done\n", s->name);
	}

	cam_sensor_power_down(s, &done);
}

/* ---- step 2: the rails and the whole run ------------------------------------------------------- */

/*
 * One address per rail, from the command database only; any zero stops the step (`what').
 * with_csi adds ldoc3, which only step 4 uses: step 2's set is exactly the four rails it always had.
 */
static bool
cam_rails_lookup(const char *what, bool with_csi)
{
	bool ok = true;

	for (unsigned i = 0; i < CAM_RAIL_COUNT; i++) {
		if (i == CAM_RAIL_CSI && !with_csi) {
			continue;
		}
		cam_rails[i].addr = vayu_rpmh_address(cam_rails[i].id);
		if (cam_rails[i].addr == 0) {
			printf("vayu-camera: no cmd-db address for %s: %s not done\n", cam_rails[i].id, what);
			ok = false;
		}
	}
	return ok;
}

static void
cam_step2(void)
{
	unsigned selected = 0, answered = 0, matched = 0;

	if (!g_xnu_tlmm) {
		printf("vayu-camera: step 2 needs vayu_camera_xnu_tlmm=1 (TLMM writes): not done\n");
		return;
	}
	if (!g_camcc_ok || camcc_va == 0) {
		printf("vayu-camera: the camera AHB clock was not enabled in step 1: "
		    "step 2 not done\n");
		return;
	}
	if (!cam_rails_lookup("step 2", false)) {
		return;
	}

	/* Nothing has been written up to here; the loader's log is about to be the only witness. */
	printf("vayu-camera: about to write (rails, camcc, pins) in %u ms\n", g_pause_ms);
	if (g_pause_ms != 0) {
		IOSleep(g_pause_ms);
	}

	if (!cam_gdsc_on()) {
		printf("vayu-camera: step 2 not done: the titan_top GDSC did not come on\n");
		return;
	}

	for (unsigned i = 0; i < sizeof(cam_sensors) / sizeof(cam_sensors[0]); i++) {
		if ((g_sensor_mask & (1u << i)) == 0) {
			continue;
		}
		selected++;
		cam_sensor_run(&cam_sensors[i], &answered, &matched);
	}

	cam_gdsc_off();
	printf("vayu-camera: step 2 done: %u of %u sensors answered, %u ids matched\n",
	    answered, selected, matched);
}

/* ---- step 3: the camera's clocks (PLL0, the RCGs and their branches) ---------------------------- */

/*
 * The registers step 3 writes, with their sources. Nothing here belongs to a sensor: the CSID's own
 * test pattern generator stands in for one, so no CSIPHY, no CCI, no rail vote and no TLMM write
 * happens in this step.
 *
 * GCC: the camera's two AXI branches (gcc-sm8150.c:1684-1703). camcc: the five RCGs that carry the
 * frame and their seven branches. camcc's parent map 0 is 0 XO (19.2 MHz), 1 PLL0 main, 2 PLL0
 * even, 3 PLL0 odd (vendor camcc-sm8150.c:91-97), and the tables that give each RCG its source and
 * divider are :544-552, :625-629, :770-776, :971-978, :1290-1294:
 *
 *   name               cmd      from XO: src, field   from PLL0 (svs): src, field   rate
 *   slow_ahb           0x7058   0, 1                 2, 14                    80 MHz (600 / 7.5)
 *   camnoc_axi         0xc170   0, 1                 2, 7                    150 MHz (600 / 4)
 *   cphy_rx            0xa064   0, 1                 3, 1                    400 MHz (400 / 1)
 *   ife_lite_0_csid    0xc020   0, 1                 3, 1                    400 MHz
 *   ife_lite_0         0xc004   0, 1                 3, 1                    400 MHz
 *
 * cfg (cmd + 4) = source << 8 | (2 * div - 1), mode [13:12] = 0 (bypass M/N); cmd bit 0 UPDATE,
 * bit 31 ROOT_OFF. From XO a /1 is the field 1, so its cfg is just 0x1.
 */
#define GCC_CAMERA_HF_AXI_CBCR  0xb030          /* gcc-sm8150.c:1684-1703 */
#define GCC_CAMERA_SF_AXI_CBCR  0xb034

#define CAMCC_CFG_MASK          0x371fu         /* [4:0] src_div, [10:8] src_sel, [13:12] mode */

struct cam_rcg {
	const char *name;
	uint32_t cmd;
	uint32_t xo_cfg;        /* source 0 (XO) and the divider's field, mode 0 */
	uint32_t svs_cfg;       /* source 2 (PLL0 even) or 3 (PLL0 odd) */
	uint32_t found_cfg;     /* what the cfg read before this run wrote it: put back by clocks_down() */
	bool set;
	bool with_phy;          /* step 4 only: the CSIPHY's clocks (step 3 leaves them alone) */
};

static struct cam_rcg cam_rcgs[] = {
	{ "slow_ahb 80 MHz",          0x7058, 0x001u, 2u << 8 | 14u },
	{ "camnoc_axi 150 MHz",       0xc170, 0x001u, 2u << 8 | 7u },
	{ "cphy_rx 400 MHz",          0xa064, 0x001u, 3u << 8 | 1u },
	{ "ife_lite_0_csid 400 MHz",  0xc020, 0x001u, 3u << 8 | 1u },
	{ "ife_lite_0 400 MHz",       0xc004, 0x001u, 3u << 8 | 1u },
	/* csi1phytimer: source 2 (PLL0 even, 600 MHz), field 3 (/2) = 300 MHz (camcc-sm8150.c:651-656, :678) */
	{ .name = "csi1phytimer 300 MHz", .cmd = 0x6028, .xo_cfg = 0x001u, .svs_cfg = 2u << 8 | 3u, .with_phy = true },
};

struct cam_branch {
	const char *name;
	bool gcc;               /* the register is in GCC (gcc_va), not in camcc (camcc_va) */
	uint32_t cbcr;
	bool set;               /* this run turned it on: clocks_down() turns it off again */
	bool with_phy;          /* step 4 only */
	bool is_phy;            /* step 4: the CSIPHY's own branch, not its timer's */
};

static struct cam_branch cam_branches[] = {
	{ "gcc camera_hf_axi",  true,  GCC_CAMERA_HF_AXI_CBCR },
	{ "gcc camera_sf_axi",  true,  GCC_CAMERA_SF_AXI_CBCR },
	{ "cpas_ahb",           false, 0xc168 },
	{ "camnoc_axi",         false, 0xc18c },
	{ "ife_lite_0_csid",    false, 0xc038 },
	{ "ife_lite_0_cphy_rx", false, 0xc040 },
	{ "ife_lite_0",         false, 0xc01c },
	/* step 4's: csiphy1/2's CBCR 0x6044/0x6068 (camcc-sm8150.c:1583, :1601), csi1/2phytimer's
	 * 0x6040/0x6064 (:1511, :1529); cam_step4_clocks() fills them from the camera's row. */
	{ .name = "csiphy1", .cbcr = 0x6044, .with_phy = true, .is_phy = true },
	{ .name = "csi1phytimer", .cbcr = 0x6040, .with_phy = true },
};

/*
 * camcc's PLL0 (Trion, at camcc + 0x0): 19.2 MHz * (0x3e + 0x8000/2^16) = 1200 MHz, its even
 * output /2 = 600 MHz and its odd one /3 = 400 MHz (camcc-sm8150.c:44-65, :67-99). The
 * configuration is the phone's v2 one (camcc-sm8150.c:179-191); the offsets are clk-alpha-pll.c's
 * TRION defines (:77-99) and the three sequences are clk_trion_pll_configure() (:827-917),
 * clk_trion_pll_enable() (:919-983) and clk_trion_pll_disable() (:985-1019).
 */
#define CAMCC_PLL0_MODE             0x00        /* PLL_MODE */
#define CAMCC_PLL0_L_VAL            0x04
#define CAMCC_PLL0_CAL_L_VAL        0x08        /* TRION_PLL_CAL_L_VAL */
#define CAMCC_PLL0_USER_CTL         0x0c        /* TRION_PLL_USER_CTL */
#define CAMCC_PLL0_USER_CTL_U       0x10
#define CAMCC_PLL0_USER_CTL_U1      0x14
#define CAMCC_PLL0_CONFIG_CTL       0x18
#define CAMCC_PLL0_CONFIG_CTL_U     0x1c
#define CAMCC_PLL0_CONFIG_CTL_U1    0x20
#define CAMCC_PLL0_TEST_CTL         0x24
#define CAMCC_PLL0_TEST_CTL_U       0x28
#define CAMCC_PLL0_TEST_CTL_U1      0x2c
#define CAMCC_PLL0_OPMODE           0x38        /* TRION_PLL_OPMODE */
#define CAMCC_PLL0_ALPHA_VAL        0x40        /* TRION_PLL_ALPHA_VAL */
#define CAMCC_PLL0_CAL_VAL          0x44        /* TRION_PLL_CAL_VAL, clk-alpha-pll.c:92 */

#define CAMCC_PLL0_OUTCTRL          (1u << 0)   /* PLL_MODE bit 0: the global output (PLL_OUTCTRL) */
#define CAMCC_PLL0_RESET_N          (1u << 2)   /* PLL_MODE bit 2 (PLL_RESET_N) */
#define CAMCC_PLL0_HW_UPDATE_BYPASS (1u << 23)  /* PLL_MODE bit 23 (TRION_PLL_HW_UPDATE_LOGIC_BYPASS) */
#define CAMCC_PLL0_LOCKED           (1u << 31)  /* PLL_MODE bit 31 (PLL_LOCK_DET) */
#define CAMCC_PLL0_STANDBY          0u          /* TRION_PLL_STANDBY */
#define CAMCC_PLL0_RUN              1u          /* TRION_PLL_RUN */
#define CAMCC_PLL0_OUT_MASK         0x7u        /* USER_CTL [2:0] (TRION_PLL_OUT_MASK) */

static const struct {
	uint32_t offset;
	uint32_t value;
} cam_pll0_config[] = {                         /* camcc-sm8150.c:179-191, the v2 values */
	{ CAMCC_PLL0_L_VAL,            0x3e },
	{ CAMCC_PLL0_CAL_L_VAL,        CAMCC_PLL0_CAL_VAL },
	{ CAMCC_PLL0_ALPHA_VAL,        0x8000 },
	{ CAMCC_PLL0_CONFIG_CTL,       0x20485699 },
	{ CAMCC_PLL0_CONFIG_CTL_U,     0x2267 },
	{ CAMCC_PLL0_CONFIG_CTL_U1,    0x24 },
	{ CAMCC_PLL0_TEST_CTL,         0 },
	{ CAMCC_PLL0_TEST_CTL_U,       0 },
	{ CAMCC_PLL0_TEST_CTL_U1,      0x20 },
	{ CAMCC_PLL0_USER_CTL,         0x3100 },
	{ CAMCC_PLL0_USER_CTL_U,       0x805 },
	{ CAMCC_PLL0_USER_CTL_U1,      0xd0 },
};

static bool g_pll0_ours;                /* this run brought PLL0 up: PLL0 goes down again */

/* A GCC, camcc or SMMU register: written, then read back under `check' (redwood's camcc_any()). */
static bool
cam_put(vm_offset_t base, const char *what, uint32_t offset, uint32_t value, uint32_t check)
{
	wr(base + offset, value);
	if ((rd(base + offset) & check) != (value & check)) {
		printf("vayu-camera: %s %#x <- %#x, but it reads %#x\n", what, offset, value, rd(base + offset));
		return false;
	}
	return true;
}

/* redwood's smmu_put(): the SMMU's own name for a write that is read back (the read-back is cam_put()'s). */
static bool
smmu_put(vm_offset_t base, const char *what, uint32_t offset, uint32_t value, uint32_t check)
{
	return cam_put(base, what, offset, value, check);
}

/* A CSID or IFE register: written, a barrier, then read back whole where the register keeps its value. */
static bool
cam_blk_put(vm_offset_t base, const char *what, uint32_t offset, uint32_t value, bool check)
{
	wr(base + offset, value);
	__asm__ volatile ("dsb sy");
	if (check && rd(base + offset) != value) {
		printf("vayu-camera: %s %#x <- %#x, but it reads %#x\n", what, offset, value, rd(base + offset));
		return false;
	}
	return true;
}

/*
 * PLL0 up, in clk_trion_pll_configure()'s order (:827-917) and then its enable (:919-983):
 * configuration, hardware update bypass, output off, standby, out of reset, run, the lock at most
 * 1 ms, the three outputs, the global output. A PLL that somebody else has running is refused: this
 * file does not touch what it did not start.
 */
static bool
pll0_up(void)
{
	uint32_t value;
	bool ok = true;

	if (camcc_va == 0) {
		printf("vayu-camera: camcc is not mapped: PLL0 not started\n");
		return false;
	}
	value = rd(camcc_va + CAMCC_PLL0_MODE);
	if ((value & CAMCC_PLL0_OUTCTRL) != 0 || (rd(camcc_va + CAMCC_PLL0_OPMODE) & CAMCC_PLL0_RUN) != 0) {
		printf("vayu-camera: camcc PLL0 is running already (mode %#x, opmode %#x): somebody else's, refused\n",
		    value, rd(camcc_va + CAMCC_PLL0_OPMODE));
		return false;
	}
	g_pll0_ours = true;                     /* (from here on, any failure takes it down again) */
	for (unsigned i = 0; ok && i < sizeof(cam_pll0_config) / sizeof(cam_pll0_config[0]); i++) {
		ok = cam_put(camcc_va, "pll0", cam_pll0_config[i].offset, cam_pll0_config[i].value, ~0u);
	}
	if (ok) {
		value = rd(camcc_va + CAMCC_PLL0_MODE);
		ok = cam_put(camcc_va, "pll0 mode", CAMCC_PLL0_MODE, value | CAMCC_PLL0_HW_UPDATE_BYPASS,
		    CAMCC_PLL0_HW_UPDATE_BYPASS) &&
		    cam_put(camcc_va, "pll0 mode", CAMCC_PLL0_MODE,
		    rd(camcc_va + CAMCC_PLL0_MODE) & ~CAMCC_PLL0_OUTCTRL, CAMCC_PLL0_OUTCTRL) &&
		    cam_put(camcc_va, "pll0 opmode", CAMCC_PLL0_OPMODE, CAMCC_PLL0_STANDBY, ~0u) &&
		    cam_put(camcc_va, "pll0 mode", CAMCC_PLL0_MODE,
		    rd(camcc_va + CAMCC_PLL0_MODE) | CAMCC_PLL0_RESET_N, CAMCC_PLL0_RESET_N);
	}
	if (ok) {
		ok = cam_put(camcc_va, "pll0 opmode", CAMCC_PLL0_OPMODE, CAMCC_PLL0_RUN, ~0u);
	}
	if (ok && !cam_wait_bits(camcc_va, CAMCC_PLL0_MODE, CAMCC_PLL0_LOCKED, true, 1000, &value)) {
		printf("vayu-camera: camcc PLL0 does not lock (mode %#x)\n", value);
		ok = false;
	}
	if (ok) {
		ok = cam_put(camcc_va, "pll0 user_ctl", CAMCC_PLL0_USER_CTL,
		    rd(camcc_va + CAMCC_PLL0_USER_CTL) | CAMCC_PLL0_OUT_MASK, CAMCC_PLL0_OUT_MASK) &&
		    cam_put(camcc_va, "pll0 mode", CAMCC_PLL0_MODE,
		    rd(camcc_va + CAMCC_PLL0_MODE) | CAMCC_PLL0_OUTCTRL, CAMCC_PLL0_OUTCTRL);
	}
	if (!ok) {
		return false;
	}
	printf("vayu-camera: camcc PLL0 locked at 1200 MHz (mode %#x, opmode %#x, user_ctl %#x)\n",
	    rd(camcc_va + CAMCC_PLL0_MODE), rd(camcc_va + CAMCC_PLL0_OPMODE), rd(camcc_va + CAMCC_PLL0_USER_CTL));
	return true;
}

/* PLL0 down, in clk_trion_pll_disable()'s order (:985-1019), and only if this run started it. */
static void
pll0_down(void)
{
	if (!g_pll0_ours || camcc_va == 0) {
		return;
	}
	(void)cam_put(camcc_va, "pll0 mode", CAMCC_PLL0_MODE,
	    rd(camcc_va + CAMCC_PLL0_MODE) & ~CAMCC_PLL0_OUTCTRL, CAMCC_PLL0_OUTCTRL);
	(void)cam_put(camcc_va, "pll0 user_ctl", CAMCC_PLL0_USER_CTL,
	    rd(camcc_va + CAMCC_PLL0_USER_CTL) & ~CAMCC_PLL0_OUT_MASK, CAMCC_PLL0_OUT_MASK);
	(void)cam_put(camcc_va, "pll0 opmode", CAMCC_PLL0_OPMODE, CAMCC_PLL0_STANDBY, ~0u);
	(void)cam_put(camcc_va, "pll0 mode", CAMCC_PLL0_MODE,
	    rd(camcc_va + CAMCC_PLL0_MODE) | CAMCC_PLL0_RESET_N, CAMCC_PLL0_RESET_N);
	g_pll0_ours = false;
	printf("vayu-camera: camcc PLL0 off (mode %#x, opmode %#x)\n",
	    rd(camcc_va + CAMCC_PLL0_MODE), rd(camcc_va + CAMCC_PLL0_OPMODE));
}

/*
 * Step 4's three PHY clocks, from the selected camera's row: the csiNphytimer RCG's command and
 * the two branches' CBCRs. The names carry the CSIPHY's number so the log lines say csi1/csi2.
 * Called before clocks_up(true); clocks_down() then puts back what this set.
 */
static bool
cam_step4_clocks(const struct cam_stream_cfg *cfg, const char *step)
{
	static char rcg_name[32], phy_name[16], timer_name[16];
	bool rcg = false, phy = false, timer = false;

	snprintf(rcg_name, sizeof(rcg_name), "csi%uphytimer 300 MHz", cfg->csiphy);
	snprintf(phy_name, sizeof(phy_name), "csiphy%u", cfg->csiphy);
	snprintf(timer_name, sizeof(timer_name), "csi%uphytimer", cfg->csiphy);
	for (unsigned i = 0; i < sizeof(cam_rcgs) / sizeof(cam_rcgs[0]); i++) {
		if (!cam_rcgs[i].with_phy) {
			continue;
		}
		cam_rcgs[i].name = rcg_name;
		cam_rcgs[i].cmd = cfg->timer_cmd;
		rcg = true;
	}
	for (unsigned i = 0; i < sizeof(cam_branches) / sizeof(cam_branches[0]); i++) {
		if (!cam_branches[i].with_phy) {
			continue;
		}
		if (cam_branches[i].is_phy) {
			cam_branches[i].name = phy_name;
			cam_branches[i].cbcr = cfg->phy_cbcr;
			phy = true;
		} else {
			cam_branches[i].name = timer_name;
			cam_branches[i].cbcr = cfg->timer_cbcr;
			timer = true;
		}
	}
	if (!rcg || !phy || !timer) {
		printf("vayu-camera: %s: the clock table has no csi%uphytimer/csiphy%u entries\n",
		    step, cfg->csiphy, cfg->csiphy);
		return false;
	}
	return true;
}

/*
 * The RCGs first (cfg, update, the cfg read back), then the branches. A branch that reads enabled
 * already is left on, as redwood leaves it: somebody else's clock is not this file's to stop.
 * with_phy adds step 4's CSIPHY clocks after cam_step4_clocks() set them from the selected camera;
 * step 3's set and its log lines stay exactly as they were.
 */
static bool
clocks_up(bool with_phy)
{
	uint32_t value, want;
	unsigned rcgs = 0, branches = 0;

	if (gcc_va == 0 || camcc_va == 0) {
		printf("vayu-camera: GCC or camcc is not mapped: no clocks\n");
		return false;
	}
	for (unsigned i = 0; i < sizeof(cam_rcgs) / sizeof(cam_rcgs[0]); i++) {
		struct cam_rcg *r = &cam_rcgs[i];
		uint32_t cfg = r->cmd + 4;

		if (r->with_phy && !with_phy) {
			continue;
		}
		rcgs++;
		r->found_cfg = rd(camcc_va + cfg);
		want = (r->found_cfg & ~CAMCC_CFG_MASK) | (g_clk ? r->svs_cfg : r->xo_cfg);
		if (!cam_put(camcc_va, r->name, cfg, want, CAMCC_CFG_MASK)) {
			return false;
		}
		r->set = true;
		wr(camcc_va + r->cmd, rd(camcc_va + r->cmd) | CAMCC_CMD_UPDATE);
		if (!cam_wait_bits(camcc_va, r->cmd, CAMCC_CMD_UPDATE, false, 500, &value)) {
			printf("vayu-camera: the RCG %s does not take its configuration (cmd %#x)\n", r->name, value);
			return false;
		}
		printf("vayu-camera: rcg %s: cmd %#x cfg %#x -> %#x (source %u, divider field %u)\n", r->name,
		    r->cmd, r->found_cfg, rd(camcc_va + cfg),
		    (rd(camcc_va + cfg) & CAMCC_CFG_SRC_MASK) >> CAMCC_CFG_SRC_SHFT, rd(camcc_va + cfg) & CAMCC_CFG_DIV_MASK);
	}
	for (unsigned i = 0; i < sizeof(cam_branches) / sizeof(cam_branches[0]); i++) {
		struct cam_branch *b = &cam_branches[i];
		vm_offset_t base = b->gcc ? gcc_va : camcc_va;

		if (b->with_phy && !with_phy) {
			continue;
		}
		branches++;
		value = rd(base + b->cbcr);
		if ((value & GCC_CBCR_ENABLE) != 0) {
			printf("vayu-camera: branch %s: cbcr %#x = %#x (on already: left on)\n", b->name, b->cbcr, value);
			continue;
		}
		wr(base + b->cbcr, value | GCC_CBCR_ENABLE);
		if (!cam_wait_bits(base, b->cbcr, GCC_CBCR_ENABLE, true, 500, &value)) {
			printf("vayu-camera: the branch %s does not take its enable (cbcr %#x = %#x)\n",
			    b->name, b->cbcr, value);
			return false;
		}
		b->set = true;          /* (an enable that took: the teardown must turn it off even if it does not come on) */
		if (!cam_wait_bits(base, b->cbcr, GCC_CBCR_OFF, false, 500, &value)) {
			printf("vayu-camera: the branch %s does not come on (cbcr %#x = %#x)\n", b->name, b->cbcr, value);
			return false;
		}
		printf("vayu-camera: branch %s: cbcr %#x -> %#x (on)\n", b->name, b->cbcr, value);
	}
	printf("vayu-camera: the camera's clocks on (%u RCGs, %u branches) from %s\n",
	    rcgs, branches, g_clk ? "camcc PLL0" : "XO");
	return true;
}

/* Our branches off first, then every RCG's cfg put back as it was found and updated. */
static void
clocks_down(void)
{
	uint32_t value;

	for (int i = (int)(sizeof(cam_branches) / sizeof(cam_branches[0])) - 1; i >= 0; i--) {
		struct cam_branch *b = &cam_branches[i];
		vm_offset_t base;

		if (!b->set) {
			continue;
		}
		base = b->gcc ? gcc_va : camcc_va;
		wr(base + b->cbcr, rd(base + b->cbcr) & ~GCC_CBCR_ENABLE);
		printf("vayu-camera: branch %s off: cbcr %#x = %#x\n", b->name, b->cbcr, rd(base + b->cbcr));
		b->set = false;
	}
	for (int i = (int)(sizeof(cam_rcgs) / sizeof(cam_rcgs[0])) - 1; i >= 0; i--) {
		struct cam_rcg *r = &cam_rcgs[i];

		if (!r->set) {
			continue;
		}
		wr(camcc_va + r->cmd + 4, r->found_cfg);
		wr(camcc_va + r->cmd, rd(camcc_va + r->cmd) | CAMCC_CMD_UPDATE);
		(void)cam_wait_bits(camcc_va, r->cmd, CAMCC_CMD_UPDATE, false, 500, &value);
		printf("vayu-camera: rcg %s put back: cfg %#x = %#x\n", r->name, r->cmd + 4, rd(camcc_va + r->cmd + 4));
		r->set = false;
	}
	printf("vayu-camera: the camera's clocks off\n");
}

/* ---- step 3: the frames' memory ---------------------------------------------------------------- */

#define FRAME_ADDRESSES         0x40000000ull   /* the IFE's addresses for it (inside the DT's IFE pool) */
#define CAM_HEADER_BYTES        4096
#define CAM_FRAMES              2

/* What the loader hands to the host (tools/camraw.py reads it). */
struct cam_header {
	char            magic[8];       /* "RWCAM001" */
	uint32_t        width, height;  /* pixels */
	uint32_t        stride;         /* bytes from one line to the next */
	uint32_t        format;         /* 1: MIPI RAW10, packed (four pixels in five bytes) */
	uint32_t        bayer;          /* 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR */
	uint32_t        frames;         /* how many were written whole */
	uint32_t        frame_bytes;    /* each, from CAM_HEADER_BYTES on */
	uint32_t        source;         /* 0: the CSID's test pattern, 1: the sensor */
	char            sensor[16];
	uint32_t        last;           /* which of the frames' places holds the last one written */
};

static vm_offset_t g_frames;
static uint64_t g_frames_bytes;

/*
 * The two frames and their header, contiguous (the IFE writes 4 KB headers and rows as they come),
 * handed to the loader; what the processor may have in its caches is written out and invalidated
 * first, since the IFE writes past the cache.
 */
static bool
frames_alloc(uint32_t width, uint32_t height, uint32_t stride, uint32_t source, const char *sensor)
{
	struct cam_header *h;
	uint32_t frame_bytes = stride * height;

	g_frames_bytes = round_page(CAM_HEADER_BYTES + (uint64_t)CAM_FRAMES * frame_bytes);
	if (kmem_alloc_contig(kernel_map, &g_frames, g_frames_bytes, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("vayu-camera: no memory for %u frames (%llu KB)\n", CAM_FRAMES,
		    (unsigned long long)(g_frames_bytes >> 10));
		g_frames = 0;
		g_frames_bytes = 0;
		return false;
	}
	h = (struct cam_header *)g_frames;
	memcpy(h->magic, "RWCAM001", 8);
	h->width = width;
	h->height = height;
	h->stride = stride;
	h->format = 1;
	/*
	 * 0: RGGB. The CSID test pattern's own order, and HYPOTHESIS for the IMX582: its module's
	 * colorFilterArrangement is 3, which CamX's table (3, 2, 1, 0) turns into RGGB.
	 */
	h->bayer = 0;
	h->frame_bytes = frame_bytes;
	h->source = source;
	strlcpy(h->sensor, sensor, sizeof(h->sensor));
	for (vm_offset_t line = g_frames; line < g_frames + g_frames_bytes; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	loader_recording[0] = kvtophys(g_frames);
	loader_recording[1] = g_frames_bytes;
	loader_recording[2] = (uint64_t)g_frames;
	printf("vayu-camera: %llu KB of memory for %u frames at %#llx, handed to the loader for the host\n",
	    (unsigned long long)(g_frames_bytes >> 10), CAM_FRAMES, (unsigned long long)loader_recording[0]);
	return true;
}

/* ---- step 3: the apps SMMU --------------------------------------------------------------------- */

/*
 * The apps SMMU at 0x15000000: the block vayu_audio_smmu_925-1160.c drives for the DSP, and its
 * layout is read from IDR0/IDR1 as that code reads it -- a free match register, a free context,
 * and "IT DID NOT TAKE" when a write does not read back (the hypervisor may own the block). Where
 * redwood's copy assumed a 1 MB layout, this one follows vayu's. The IFEs' eight stream IDs are
 * 0x840 under mask 0x620 (vendor sm8150-camera.dtsi:325-331), so one match register covers them.
 */
#define SMMU_PHYS               0x15000000UL    /* dt: apps-smmu@15000000 (vayu_audio_smmu_925-1160.c:15) */
#define SMMU_SCR0               0x000
#define SMMU_IDR0               0x020
#define SMMU_IDR1               0x024
#define SMMU_SGFSR              0x048
#define SMMU_SGFSYNR1           0x054
#define SMMU_SMR(n)             (0x800 + 4 * (n))       /* bit 31 valid, [30:16] mask, [14:0] stream */
#define SMMU_S2CR(n)            (0xc00 + 4 * (n))       /* [17:16] 0 translate 1 bypass 2 fault, [7:0] context */
#define SMMU_CBAR(n)            (4 * (n))               /* (in the second page) */
#define SMMU_CBAR_STAGE_1       (1u << 16 | 3u << 8 | 0xfu << 12)
#define SMMU_CBA2R(n)           (0x800 + 4 * (n))       /* (in the second page) */
#define SMMU_CBA2R_64_BIT       1
#define SMMU_CB_SCTLR           0x00
#define SMMU_CB_TCR2            0x10
#define SMMU_CB_TTBR0           0x20
#define SMMU_CB_TTBR1           0x28
#define SMMU_CB_TCR             0x30
#define SMMU_CB_MAIR0           0x38
#define SMMU_CB_MAIR1           0x3c
#define SMMU_CB_FSR             0x58
#define SMMU_CB_FAR             0x60
#define SMMU_CB_FSYNR0          0x68
#define SMMU_CB_TLBIASID        0x610
#define SMMU_CB_TLBSYNC         0x7f0
#define SMMU_CB_TLBSTATUS       0x7f4
#define SMMU_SCTLR_ON           (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)
#define SMMU_TCR_39_BITS        (25u | 1u << 8 | 1u << 10 | 3u << 12 | 1u << 23)
#define SMMU_TCR2               (1u | 1u << 4 | 7u << 15)
#define SMMU_MAIR0              0xf404ff44
#define SMMU_FSR_ALL            0xc00001fe
#define CAM_PTE                 (3ull | 1ull << 6 | 2ull << 8 | 1ull << 10 | 1ull << 11)

#define IFE_STREAM              0x840
#define IFE_STREAM_MASK         0x620

static vm_offset_t g_smmu_va, g_smmu_second, g_smmu_context, g_smmu_tables;
static uint32_t g_smmu_match = ~0u, g_smmu_context_n, g_smmu_old_smr, g_smmu_old_s2cr, g_smmu_old_sctlr;
static bool g_smmu_on, g_smmu_bad, g_smmu_said;

/* Reads only: is one of the IFEs' streams matched already, and which match register and context are free. */
static bool
smmu_find(void)
{
	bool used[256] = { false };
	uint32_t scr0, idr0, idr1, matches, contexts, page, pages;

	if (g_smmu_va == 0) {
		g_smmu_va = ml_io_map(SMMU_PHYS, 0x2000);
		if (g_smmu_va == 0) {
			printf("vayu-camera: the SMMU cannot be mapped at %#x\n", (unsigned)SMMU_PHYS);
			return false;
		}
	}
	scr0 = rd(g_smmu_va + SMMU_SCR0);
	idr0 = rd(g_smmu_va + SMMU_IDR0);
	idr1 = rd(g_smmu_va + SMMU_IDR1);
	matches = idr0 & 0xff;
	contexts = idr1 & 0xff;
	printf("vayu-camera: smmu: scr0 %#x idr0 %#x idr1 %#x: %u match registers, %u contexts\n",
	    scr0, idr0, idr1, matches, contexts);
	if ((scr0 & (1u << 3)) != 0) {
		printf("vayu-camera: smmu: 16-bit stream numbers (EXIDS), which this file is not written for\n");
		return false;
	}
	page = (idr1 >> 31) ? 0x10000 : 0x1000;
	pages = 2u << ((idr1 >> 28) & 7);
	g_smmu_match = ~0u;
	for (uint32_t n = 0; n < matches && SMMU_SMR(n) < 0xc00; n++) {
		uint32_t smr = rd(g_smmu_va + SMMU_SMR(n)), s2cr = rd(g_smmu_va + SMMU_S2CR(n));
		uint32_t stream = smr & 0x7fff, mask = (smr >> 16) & 0x7fff;

		if ((smr >> 31) != 0) {
			used[s2cr & 0xff] = true;
			if (((stream ^ IFE_STREAM) & ~mask) == 0) {
				printf("vayu-camera: smmu: match register %u covers the IFEs' streams already "
				    "(smr %#x, s2cr %#x): somebody's, left alone\n", n, smr, s2cr);
				return false;
			}
		} else if (g_smmu_match == ~0u) {
			g_smmu_match = n;
			g_smmu_old_smr = smr;
			g_smmu_old_s2cr = s2cr;
		}
	}
	for (g_smmu_context_n = 0; g_smmu_context_n < contexts && used[g_smmu_context_n]; g_smmu_context_n++) {
	}
	if (g_smmu_match == ~0u || g_smmu_context_n >= contexts) {
		printf("vayu-camera: smmu: no match register or no context left\n");
		return false;
	}
	g_smmu_second = ml_io_map(SMMU_PHYS + page, 0x1000);
	g_smmu_context = ml_io_map(SMMU_PHYS + (uint64_t)(pages + g_smmu_context_n) * page, 0x1000);
	if (g_smmu_second == 0 || g_smmu_context == 0) {
		printf("vayu-camera: smmu: match register %u and context %u cannot be mapped\n",
		    g_smmu_match, g_smmu_context_n);
		return false;
	}
	g_smmu_old_sctlr = rd(g_smmu_context + SMMU_CB_SCTLR);
	printf("vayu-camera: smmu: free: match register %u (smr %#x, s2cr %#x), context %u at %#x (sctlr %#x)\n",
	    g_smmu_match, g_smmu_old_smr, g_smmu_old_s2cr, g_smmu_context_n,
	    (unsigned)(SMMU_PHYS + (pages + g_smmu_context_n) * page), g_smmu_old_sctlr);
	if ((g_smmu_old_sctlr & 1) != 0) {
		printf("vayu-camera: smmu: context %u is on although no stream uses it: somebody's, left alone\n",
		    g_smmu_context_n);
		return false;
	}
	return true;
}

/*
 * `bytes' of kernel memory at `base' behind FRAME_ADDRESSES for the IFEs' streams, through the
 * free context with page tables of ours: the context first, then the match register, as vayu's
 * audio code does it -- and the "IT DID NOT TAKE" check over the four registers that matter.
 * Step 3 and step 4 pass g_frames/g_frames_bytes; step 6 passes its whole ring.
 */
static bool
smmu_up(vm_offset_t base, uint64_t bytes)
{
	uint64_t *root, *second, *third, table_root;
	uint32_t thirds = (uint32_t)((bytes + 0x1fffff) >> 21), pages = (uint32_t)(bytes >> 12);
	uint32_t value, sees = 1u << 31 | (uint32_t)IFE_STREAM_MASK << 16 | IFE_STREAM;

	if (bytes == 0 || base == 0) {
		printf("vayu-camera: smmu: no frame memory to map\n");
		return false;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	if (!smmu_find()) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	if (kmem_alloc(kernel_map, &g_smmu_tables, (2 + thirds) * 4096,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("vayu-camera: smmu: no memory for the page tables\n");
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	root = (uint64_t *)g_smmu_tables;
	second = (uint64_t *)(g_smmu_tables + 4096);
	root[FRAME_ADDRESSES >> 30 & 0x1ff] = kvtophys((vm_offset_t)second) | 3;
	for (uint32_t t = 0; t < thirds; t++) {
		third = (uint64_t *)(g_smmu_tables + (2 + t) * 4096);

		second[(FRAME_ADDRESSES >> 21 & 0x1ff) + t] = kvtophys((vm_offset_t)third) | 3;
		for (uint32_t p = 0; p < 512 && t * 512 + p < pages; p++) {
			third[p] = kvtophys(base + 4096ull * (t * 512 + p)) | CAM_PTE;
		}
	}
	for (vm_offset_t line = g_smmu_tables; line < g_smmu_tables + (2 + thirds) * 4096; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	table_root = kvtophys(g_smmu_tables) | (uint64_t)g_smmu_context_n << 48;
	printf("vayu-camera: smmu: context %u gets our tables for %llu KB at %#llx; match register %u sends "
	    "streams %#x/%#x through it\n", g_smmu_context_n, (unsigned long long)(bytes >> 10), FRAME_ADDRESSES,
	    g_smmu_match, IFE_STREAM, IFE_STREAM_MASK);
	if (!smmu_put(g_smmu_context, "smmu sctlr", SMMU_CB_SCTLR, 0, ~0u) ||
	    !smmu_put(g_smmu_second, "smmu cba2r", SMMU_CBA2R(g_smmu_context_n), SMMU_CBA2R_64_BIT, ~0u) ||
	    !smmu_put(g_smmu_second, "smmu cbar", SMMU_CBAR(g_smmu_context_n), SMMU_CBAR_STAGE_1, 0x30000) ||
	    /* (TCR2 is checked on its own bits only: the rest are RES0) */
	    !smmu_put(g_smmu_context, "smmu tcr2", SMMU_CB_TCR2, SMMU_TCR2, SMMU_TCR2) ||
	    !smmu_put(g_smmu_context, "smmu tcr", SMMU_CB_TCR, SMMU_TCR_39_BITS, ~0u) ||
	    !smmu_put(g_smmu_context, "smmu ttbr0", SMMU_CB_TTBR0, (uint32_t)table_root, ~0u) ||
	    !smmu_put(g_smmu_context, "smmu ttbr0 high", SMMU_CB_TTBR0 + 4, (uint32_t)(table_root >> 32), ~0u) ||
	    !smmu_put(g_smmu_context, "smmu ttbr1", SMMU_CB_TTBR1, 0, ~0u) ||
	    !smmu_put(g_smmu_context, "smmu ttbr1 high", SMMU_CB_TTBR1 + 4, 0, ~0u) ||
	    !smmu_put(g_smmu_context, "smmu mair0", SMMU_CB_MAIR0, SMMU_MAIR0, ~0u) ||
	    !smmu_put(g_smmu_context, "smmu mair1", SMMU_CB_MAIR1, 0, ~0u)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	wr(g_smmu_context + SMMU_CB_FSR, SMMU_FSR_ALL);
	wr(g_smmu_context + SMMU_CB_TLBIASID, g_smmu_context_n);
	wr(g_smmu_context + SMMU_CB_TLBSYNC, 1);
	if (!cam_wait_bits(g_smmu_context, SMMU_CB_TLBSTATUS, 1, false, 10000, &value)) {
		printf("vayu-camera: smmu: it does not finish forgetting old translations (tlbstatus %#x)\n", value);
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	if (!smmu_put(g_smmu_context, "smmu sctlr", SMMU_CB_SCTLR, SMMU_SCTLR_ON, 1)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	g_smmu_on = true;
	if (!smmu_put(g_smmu_va, "smmu s2cr", SMMU_S2CR(g_smmu_match), g_smmu_context_n, 0x300ff) ||
	    !smmu_put(g_smmu_va, "smmu smr", SMMU_SMR(g_smmu_match), sees, ~0u)) {
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	if (rd(g_smmu_va + SMMU_SMR(g_smmu_match)) != sees ||
	    (rd(g_smmu_va + SMMU_S2CR(g_smmu_match)) & 0x300ff) != g_smmu_context_n ||
	    (rd(g_smmu_context + SMMU_CB_SCTLR) & 1) == 0 ||
	    rd(g_smmu_context + SMMU_CB_TTBR0) != (uint32_t)table_root) {
		printf("vayu-camera: smmu: IT DID NOT TAKE WHAT WAS WRITTEN (smr %#x s2cr %#x sctlr %#x ttbr0 %#x): "
		    "the hypervisor may own it\n", rd(g_smmu_va + SMMU_SMR(g_smmu_match)),
		    rd(g_smmu_va + SMMU_S2CR(g_smmu_match)), rd(g_smmu_context + SMMU_CB_SCTLR),
		    rd(g_smmu_context + SMMU_CB_TTBR0));
		lck_mtx_unlock(&hakios_smmu_lock);
		return false;
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	printf("vayu-camera: smmu: streams %#x/%#x go through context %u with our page tables\n",
	    IFE_STREAM, IFE_STREAM_MASK, g_smmu_context_n);
	return true;
}

/* The "nothing" line once, a fault at any time (the teardown asks too). */
static bool
smmu_faults(void)
{
	uint32_t status, global;

	if (!g_smmu_on) {
		return false;
	}
	status = rd(g_smmu_context + SMMU_CB_FSR);
	global = rd(g_smmu_va + SMMU_SGFSR);
	if ((status & SMMU_FSR_ALL) == 0 && global == 0) {
		if (!g_smmu_said) {
			g_smmu_said = true;
			printf("vayu-camera: smmu: the IFE was refused nothing (context %u, fsr 0, sgfsr 0)\n",
			    g_smmu_context_n);
		}
		return false;
	}
	if (g_smmu_bad) {
		return true;            /* (the teardown asks again: the fault is said once) */
	}
	g_smmu_bad = true;
	printf("vayu-camera: smmu: THE SMMU REFUSED A REQUEST: context %u status %#x address %#llx syndrome %#x; "
	    "global %#x stream %#x\n", g_smmu_context_n, status,
	    (unsigned long long)((uint64_t)rd(g_smmu_context + SMMU_CB_FAR + 4) << 32 |
	    rd(g_smmu_context + SMMU_CB_FAR)),
	    rd(g_smmu_context + SMMU_CB_FSYNR0), global, rd(g_smmu_va + SMMU_SGFSYNR1));
	return true;
}

/* The match register and the context back as they were found (the SCTLR as found: it read off). */
static void
smmu_down(void)
{
	if (!g_smmu_on && g_smmu_match == ~0u) {
		return;
	}
	(void)smmu_faults();
	lck_mtx_lock(&hakios_smmu_lock);
	if (g_smmu_match != ~0u) {
		wr(g_smmu_va + SMMU_SMR(g_smmu_match), g_smmu_old_smr);
		wr(g_smmu_va + SMMU_S2CR(g_smmu_match), g_smmu_old_s2cr);
	}
	if (g_smmu_on) {
		wr(g_smmu_context + SMMU_CB_SCTLR, g_smmu_old_sctlr);
		wr(g_smmu_context + SMMU_CB_TLBIASID, g_smmu_context_n);
		wr(g_smmu_context + SMMU_CB_TLBSYNC, 1);
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	g_smmu_on = false;
	g_smmu_match = ~0u;
	printf("vayu-camera: the SMMU's match register and context put back as they were found\n");
}

/* ---- step 3: CSID-lite 0 and IFE-lite 0 -------------------------------------------------------- */

/*
 * The blocks' registers: cam_ife_csid_lite17x.h's offsets (CSID) and cam_vfe_lite17x.h's (IFE),
 * the same as redwood's. The TPG, RDI 0 and WM0 values are redwood's too; only the RCG settings
 * above and the SMMU are this phone's.
 */
#define CSID_PHYS               0x0acc8000UL
#define IFE_PHYS                0x0acc4000UL

#define CSID_HW_VERSION         0x000
#define CSID_RST_STROBES        0x010
#define CSID_CSI2_RX_IRQ_STATUS 0x020
#define CSID_CSI2_RX_IRQ_MASK   0x024
#define CSID_CSI2_RX_IRQ_CLEAR  0x028
#define CSID_RDI0_IRQ_STATUS    0x030
#define CSID_RDI0_IRQ_MASK      0x034
#define CSID_RDI0_IRQ_CLEAR     0x038
#define CSID_TOP_IRQ_STATUS     0x070
#define CSID_TOP_IRQ_MASK       0x074
#define CSID_TOP_IRQ_CLEAR      0x078
#define CSID_IRQ_CMD            0x080
#define CSID_CSI2_RX_CFG0       0x100
#define CSID_CSI2_RX_CFG1       0x104
#define CSID_CSI2_RX_PKTS       0x160
#define CSID_CSI2_RX_ECC        0x164
#define CSID_CSI2_RX_CRC        0x168
#define CSID_RDI0_CFG0          0x200
#define CSID_RDI0_CFG1          0x204
#define CSID_RDI0_CTRL          0x208
#define CSID_RDI0_FRM_DROP_PATTERN 0x20c
#define CSID_RDI0_FRM_DROP_PERIOD  0x210
#define CSID_RDI0_IRQ_SUB_PATTERN  0x214
#define CSID_RDI0_IRQ_SUB_PERIOD   0x218
#define CSID_RDI0_PIX_DROP_PATTERN 0x224
#define CSID_RDI0_PIX_DROP_PERIOD  0x228
#define CSID_RDI0_LINE_DROP_PATTERN 0x22c
#define CSID_RDI0_LINE_DROP_PERIOD  0x230
#define CSID_RDI0_STATUS        0x250
#define CSID_RDI0_BYTES_PING    0x2e0
#define CSID_RDI0_BYTES_PONG    0x2e4
#define CSID_TPG_CTRL           0x600
#define CSID_TPG_VC_CFG0        0x604
#define CSID_TPG_VC_CFG1        0x608
#define CSID_TPG_LFSR_SEED      0x60c
#define CSID_TPG_DT0_CFG0       0x610
#define CSID_TPG_DT0_CFG1       0x614
#define CSID_TPG_DT0_CFG2       0x618
#define CSID_TPG_COLOR_BARS_CFG 0x640
#define CSID_TPG_COMMON_GEN_CFG 0x648
#define TPG_VC                  0xa
#define RAW10_DT                0x2b

/*
 * A line's bytes as the write master lays them out: RAW10 (four pixels in five bytes), the line
 * rounded up to 16 bytes, the bus's width (a 4000-pixel line takes 5008, not 5000).
 */
#define RAW10_STRIDE(width)     (((width) * 10 / 8 + 15) & ~15u)

#define IFE_HW_VERSION          0x0000
#define IFE_GLOBAL_RESET        0x0018
#define IFE_IRQ_MASK0           0x005c
#define IFE_IRQ_MASK1           0x0060
#define IFE_IRQ_CLEAR0          0x0064
#define IFE_IRQ_CLEAR1          0x0068
#define IFE_IRQ_STATUS0         0x006c
#define IFE_IRQ_STATUS1         0x0070
#define IFE_IRQ_GLOBAL_CLEAR    0x0058
#define IFE_VIOLATION_STATUS    0x007c
#define IFE_REG_UPDATE          0x04ac
#define BUS_HW_VERSION          0x2000
#define BUS_CGC_OVD             0x200c
#define BUS_IRQ_MASK1           0x2048
#define BUS_IRQ_CLEAR0          0x2050
#define BUS_IRQ_CLEAR1          0x2054
#define BUS_IRQ_CLEAR2          0x2058
#define BUS_IRQ_STATUS0         0x205c
#define BUS_IRQ_STATUS1         0x2060
#define BUS_IRQ_STATUS2         0x2064
#define BUS_IRQ_GLOBAL_CLEAR    0x2068
#define BUS_COMP_ERROR          0x206c
#define BUS_ADDR_SYNC_FRAME_HDR 0x2080
#define BUS_ADDR_SYNC_NO_SYNC   0x2084
#define BUS_TEST_CTRL           0x211c
#define WM0_STATUS0             0x2200
#define WM0_STATUS1             0x2204
#define WM0_CFG                 0x2208
#define WM0_IMAGE_ADDR          0x2214
#define WM0_IMAGE_ADDR_OFFSET   0x2218
#define WM0_WIDTH               0x221c
#define WM0_HEIGHT              0x2220
#define WM0_PACKER              0x2224
#define WM0_STRIDE              0x2228
#define WM0_IRQ_SUB_PERIOD      0x2248
#define WM0_IRQ_SUB_PATTERN     0x224c
#define WM0_FRAMEDROP_PERIOD    0x2250
#define WM0_FRAMEDROP_PATTERN   0x2254
#define WM0_FRAME_INC           0x2258
#define WM0_BURST_LIMIT         0x225c

static vm_offset_t g_csid_va, g_ife_va;
static bool g_csid_running, g_ife_running, g_tpg_running;

/* cam_ife_csid_global_reset() and reset_regs(): interrupts masked and cleared, then the registers,
 * then the hardware. */
static bool
csid_reset(void)
{
	uint32_t value;

	cam_blk_put(g_csid_va, "CSID", CSID_CSI2_RX_IRQ_MASK, 0, false);
	for (unsigned r = 0; r < 4; r++) {
		cam_blk_put(g_csid_va, "CSID", CSID_RDI0_IRQ_MASK + 0x10 * r, 0, false);
	}
	cam_blk_put(g_csid_va, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
	cam_blk_put(g_csid_va, "CSID", CSID_CSI2_RX_IRQ_CLEAR, 0xfffffff, false);
	for (unsigned r = 0; r < 4; r++) {
		cam_blk_put(g_csid_va, "CSID", CSID_RDI0_IRQ_CLEAR + 0x10 * r, 0x7fff, false);
	}
	cam_blk_put(g_csid_va, "CSID", CSID_IRQ_CMD, 1, false);
	cam_blk_put(g_csid_va, "CSID", CSID_CSI2_RX_CFG1, 0x80, false);
	for (unsigned r = 0; r < 4; r++) {
		cam_blk_put(g_csid_va, "CSID", CSID_RDI0_CFG0 + 0x100 * r, 2, false);
	}
	for (unsigned hw = 0; hw < 2; hw++) {
		cam_blk_put(g_csid_va, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
		cam_blk_put(g_csid_va, "CSID", CSID_IRQ_CMD, 1, false);
		if (hw) {
			cam_blk_put(g_csid_va, "CSID", CSID_TOP_IRQ_MASK, 1, false);
			cam_blk_put(g_csid_va, "CSID", CSID_IRQ_CMD, 1, false);
		}
		cam_blk_put(g_csid_va, "CSID", CSID_RST_STROBES, hw ? 0x1e : 0x1, false);
		if (!hw) {
			cam_blk_put(g_csid_va, "CSID", CSID_TOP_IRQ_MASK, 1, false);
			cam_blk_put(g_csid_va, "CSID", CSID_IRQ_CMD, 1, false);
		}
		if (!cam_wait_bits(g_csid_va, CSID_TOP_IRQ_STATUS, 1, true, 100000, &value)) {
			printf("vayu-camera: the CSID's %s reset does not finish (top irq %#x)\n",
			    hw ? "hardware" : "registers'", rd(g_csid_va + CSID_TOP_IRQ_STATUS));
			return false;
		}
		cam_blk_put(g_csid_va, "CSID", CSID_TOP_IRQ_CLEAR, 1, false);
		cam_blk_put(g_csid_va, "CSID", CSID_IRQ_CMD, 1, false);
	}
	printf("vayu-camera: CSID-lite 0 reset (version %#x)\n", rd(g_csid_va + CSID_HW_VERSION));
	return true;
}

/* The RX (from a PHY, or the test pattern generator: `phy' -1) and RDI 0, for RAW10 of vc/dt,
 * written as it comes (packed). */
static bool
csid_config(int phy, unsigned lanes, uint32_t lane_cfg, uint32_t vc, uint32_t width, uint32_t height, bool cphy)
{
	uint32_t cfg0 = vc << 22 | RAW10_DT << 16 | 0u << 27 | 0xfu << 12 | 0u << 10 | 1u << 2 | 3u;

	if (!cam_blk_put(g_csid_va, "CSID", CSID_CSI2_RX_CFG0, (lanes - 1) | lane_cfg << 4 | (uint32_t)cphy << 24 |
	    (uint32_t)(phy < 0 ? 0 : phy & 3) << 20, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_CSI2_RX_CFG1, 1u << 6 | 1u, true)) {
		return false;
	}
	if (phy < 0) {
		/* cam_ife_csid_config_tpg(): one data type, frames without end, blanking 0x3ff lines and
		 * 0x740 pixels, RAW10, colour bars */
		if (!cam_blk_put(g_csid_va, "CSID", CSID_TPG_VC_CFG0, 0u << 16 | 1u << 10 | vc, true) ||
		    !cam_blk_put(g_csid_va, "CSID", CSID_TPG_VC_CFG1, 0x3ffu << 12 | 0x740, true) ||
		    !cam_blk_put(g_csid_va, "CSID", CSID_TPG_LFSR_SEED, 0x12345678, true) ||
		    !cam_blk_put(g_csid_va, "CSID", CSID_TPG_DT0_CFG0, width << 16 | height, true) ||
		    !cam_blk_put(g_csid_va, "CSID", CSID_TPG_DT0_CFG1, RAW10_DT, true) ||
		    !cam_blk_put(g_csid_va, "CSID", CSID_TPG_DT0_CFG2, (3u - 1) << 16 | 0x8, true) ||
		    !cam_blk_put(g_csid_va, "CSID", CSID_TPG_COLOR_BARS_CFG, 1u << 5, true) ||
		    !cam_blk_put(g_csid_va, "CSID", CSID_TPG_COMMON_GEN_CFG, 0, true)) {
			return false;
		}
	}
	/* cam_ife_csid_init_config_rdi_path() */
	if (!cam_blk_put(g_csid_va, "CSID", CSID_RDI0_CFG0, cfg0, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_RDI0_CFG1, 2, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_RDI0_FRM_DROP_PERIOD, 1, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_RDI0_FRM_DROP_PATTERN, 0, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_RDI0_IRQ_SUB_PERIOD, 1, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_RDI0_IRQ_SUB_PATTERN, 0, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_RDI0_PIX_DROP_PATTERN, 0, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_RDI0_PIX_DROP_PERIOD, 1, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_RDI0_LINE_DROP_PATTERN, 0, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_RDI0_LINE_DROP_PERIOD, 1, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_RDI0_CTRL, 0, true) ||
	    !cam_blk_put(g_csid_va, "CSID", CSID_RDI0_CFG0, cfg0 | 1u << 31, true)) {
		return false;
	}
	g_csid_running = true;
	/* cam_ife_csid_enable_rdi_path(): resume at the frame's boundary; the reset, overflow and
	 * count errors seen */
	return cam_blk_put(g_csid_va, "CSID", CSID_RDI0_CTRL, g_rdi_hold ? 0 : 1, true) &&
	       cam_blk_put(g_csid_va, "CSID", CSID_RDI0_IRQ_MASK,
	       1u << 1 | 1u << 2 | 1u << 3 | 1u << 4 | 1u << 5 | 1u << 6, true);
}

/* cam_ife_csid_tpg_start(): four lanes' worth; from here on the quiesce has a pipeline to stop. */
static bool
tpg_start(void)
{
	if (!cam_blk_put(g_csid_va, "CSID", CSID_TPG_CTRL, 4u << 20 | 0x80u << 8 | 3u << 4 | 7u, true)) {
		return false;
	}
	g_tpg_running = true;
	g_pipeline_running = true;
	printf("vayu-camera: the CSID's test pattern on (tpg ctrl %#x)\n", rd(g_csid_va + CSID_TPG_CTRL));
	return true;
}

/* The test pattern off first of all: the RDI path below it is about to be halted. */
static void
tpg_stop(void)
{
	if (!g_tpg_running || g_csid_va == 0) {
		return;
	}
	wr(g_csid_va + CSID_TPG_CTRL, 0);
	g_tpg_running = false;
	printf("vayu-camera: the CSID's test pattern off (tpg ctrl %#x)\n", rd(g_csid_va + CSID_TPG_CTRL));
}

/* cam_vfe_top_reset(), cam_vfe_bus_init_hw(), cam_vfe_bus_start_wm() and update_wm() for RDI 0 in frame mode. */
static bool
ife_config(uint64_t address, uint32_t frame_inc)
{
	uint32_t value;

	cam_blk_put(g_ife_va, "IFE", IFE_IRQ_MASK0, 1u << 31, false);
	cam_blk_put(g_ife_va, "IFE", IFE_GLOBAL_RESET, 0x3f9f, false);
	if (!cam_wait_bits(g_ife_va, IFE_IRQ_STATUS0, 1u << 31, true, 100000, &value)) {
		printf("vayu-camera: the IFE does not reset (irq %#x)\n", rd(g_ife_va + IFE_IRQ_STATUS0));
		return false;
	}
	cam_blk_put(g_ife_va, "IFE", IFE_IRQ_CLEAR0, 0xffffffff, false);
	cam_blk_put(g_ife_va, "IFE", IFE_IRQ_CLEAR1, 0xffffffff, false);
	cam_blk_put(g_ife_va, "IFE", IFE_IRQ_GLOBAL_CLEAR, 1, false);
	printf("vayu-camera: IFE-lite 0 reset (version %#x, bus %#x)\n",
	    rd(g_ife_va + IFE_HW_VERSION), rd(g_ife_va + BUS_HW_VERSION));
	if (!cam_blk_put(g_ife_va, "IFE", BUS_ADDR_SYNC_FRAME_HDR, 0, true) ||
	    !cam_blk_put(g_ife_va, "IFE", BUS_CGC_OVD, 0xfffff, false) ||
	    !cam_blk_put(g_ife_va, "IFE", BUS_TEST_CTRL, 0, false) ||
	    !cam_blk_put(g_ife_va, "IFE", BUS_ADDR_SYNC_NO_SYNC, 0xffffff, false) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_BURST_LIMIT, 0xf, true) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_WIDTH, 0xff01, true) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_HEIGHT, 0, true) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_PACKER, 0, true) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_STRIDE, 0xff01, true) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_FRAMEDROP_PERIOD, 0, true) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_FRAMEDROP_PATTERN, 1, true) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_IRQ_SUB_PERIOD, 0, true) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_IRQ_SUB_PATTERN, 1, true) ||
	    !cam_blk_put(g_ife_va, "IFE", BUS_IRQ_MASK1, 1, false) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_IMAGE_ADDR, (uint32_t)address, false) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_FRAME_INC, frame_inc, true) ||
	    !cam_blk_put(g_ife_va, "IFE", WM0_CFG, 3, true)) {
		return false;
	}
	g_ife_running = true;
	printf("vayu-camera: ife-lite 0: wm0 at iova %#llx, frame_inc %#x\n", (unsigned long long)address, frame_inc);
	/* the RDI 0 resource's start: its register update */
	return cam_blk_put(g_ife_va, "IFE", IFE_REG_UPDATE, 0x2, false);
}

/* What the blocks say, in one line: the RX's packets, RDI 0's, the IFE's, the bus's and WM0's. */
static void
show_paths(const char *when)
{
	printf("vayu-camera: %s: CSID rx irq %#x, packets %u, ecc %#x, crc %u; RDI0 irq %#x status %#x, bytes %u/%u; "
	    "IFE irq %#x %#x, violation %#x; bus irq %#x %#x %#x, comp error %#x; WM0 status %#x %#x\n", when,
	    rd(g_csid_va + CSID_CSI2_RX_IRQ_STATUS), rd(g_csid_va + CSID_CSI2_RX_PKTS), rd(g_csid_va + CSID_CSI2_RX_ECC),
	    rd(g_csid_va + CSID_CSI2_RX_CRC), rd(g_csid_va + CSID_RDI0_IRQ_STATUS), rd(g_csid_va + CSID_RDI0_STATUS),
	    rd(g_csid_va + CSID_RDI0_BYTES_PING), rd(g_csid_va + CSID_RDI0_BYTES_PONG), rd(g_ife_va + IFE_IRQ_STATUS0),
	    rd(g_ife_va + IFE_IRQ_STATUS1), rd(g_ife_va + IFE_VIOLATION_STATUS), rd(g_ife_va + BUS_IRQ_STATUS0),
	    rd(g_ife_va + BUS_IRQ_STATUS1), rd(g_ife_va + BUS_IRQ_STATUS2), rd(g_ife_va + BUS_COMP_ERROR),
	    rd(g_ife_va + WM0_STATUS0), rd(g_ife_va + WM0_STATUS1));
}

/* The RDI path halted at once and off, then WM0 off and its register update: the blocks' own order. */
static void
paths_down(void)
{
	if (g_csid_running) {
		wr(g_csid_va + CSID_RDI0_IRQ_MASK, 0);
		wr(g_csid_va + CSID_RDI0_CTRL, (rd(g_csid_va + CSID_RDI0_CTRL) & ~3u) | 2);
		wr(g_csid_va + CSID_RDI0_CFG0, rd(g_csid_va + CSID_RDI0_CFG0) & ~(1u << 31));
		wr(g_csid_va + CSID_CSI2_RX_CFG0, 0);
		printf("vayu-camera: csid-lite 0 rdi 0 off (rdi ctrl %#x, rx cfg0 %#x)\n",
		    rd(g_csid_va + CSID_RDI0_CTRL), rd(g_csid_va + CSID_CSI2_RX_CFG0));
		g_csid_running = false;
	}
	if (g_ife_running) {
		wr(g_ife_va + WM0_CFG, 0);
		wr(g_ife_va + IFE_REG_UPDATE, 0x2);
		delay(1000);                    /* (redwood's pause: the write master's last rows) */
		printf("vayu-camera: ife-lite 0 write master 0 off (wm0 cfg %#x)\n", rd(g_ife_va + WM0_CFG));
		g_ife_running = false;
	}
}

/* ---- step 3: what the frame holds -------------------------------------------------------------- */

/*
 * After the teardown: the frame's lines out of the processor's caches (dc civac: the IFE wrote past
 * them), then one line of numbers, then the packed MIPI RAW10 unpacked -- each five bytes are four
 * pixels, byte i (0..3) holds pixel i's bits 9:2 and byte 4 the four low pairs, pixel i in bits
 * 2*i+1:2*i -- into a 16-bin histogram of pixel >> 6, with the pixels' range. Every loop is bounded
 * by the frame's bytes.
 */
static void cam_site_means(const char *who, const uint8_t *frame, uint32_t width, uint32_t height, uint32_t stride);

static void
cam_frame_summary(uint32_t width, uint32_t height, uint32_t stride, const char *label)
{
	char first[48];
	const uint8_t *frame;
	uint32_t bins[16] = { 0 };
	uint32_t bytes, nonzero = 0, lowest = 0x3ff, highest = 0, pixels = 0, hash = 2166136261u;
	unsigned line_bytes = width * 10 / 8;
	uint64_t sum = 0;

	if (g_frames == 0 || g_frames_bytes <= CAM_HEADER_BYTES || stride == 0 || height == 0) {
		printf("vayu-camera: no frame memory: no summary\n");
		return;
	}
	bytes = stride * height;
	if (CAM_HEADER_BYTES + (uint64_t)bytes > g_frames_bytes) {
		bytes = (uint32_t)(g_frames_bytes - CAM_HEADER_BYTES);
	}
	frame = (const uint8_t *)(g_frames + CAM_HEADER_BYTES);
	for (vm_offset_t line = g_frames; line < g_frames + CAM_HEADER_BYTES + bytes; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");

	for (uint32_t at = 0; at < bytes; at++) {
		hash = (hash ^ frame[at]) * 16777619u;
		nonzero += frame[at] != 0 ? 1u : 0u;
	}
	cam_bytes(first, sizeof(first), frame, 10);
	printf("vayu-camera: %s frame: %u bytes, %u nonzero, fnv1a32 %#x, first bytes %s\n",
	    label, bytes, nonzero, hash, first);

	for (uint32_t line = 0; line < height && (line + 1) * (uint64_t)stride <= bytes; line++) {
		const uint8_t *p = frame + (uint64_t)line * stride;

		for (unsigned at = 0; at + 5 <= line_bytes; at += 5) {
			for (unsigned i = 0; i < 4; i++) {
				unsigned pixel = (unsigned)p[at + i] << 2 | ((p[at + 4] >> (2 * i)) & 3u);

				bins[pixel >> 6]++;
				lowest = pixel < lowest ? pixel : lowest;
				highest = pixel > highest ? pixel : highest;
				sum += pixel;
				pixels++;
			}
		}
	}
	if (pixels == 0) {
		printf("vayu-camera: the frame has no pixel to unpack\n");
		return;
	}
	printf("vayu-camera: %s histogram (pixel>>6): %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u %u\n",
	    label, bins[0], bins[1], bins[2], bins[3], bins[4], bins[5], bins[6], bins[7],
	    bins[8], bins[9], bins[10], bins[11], bins[12], bins[13], bins[14], bins[15]);
	printf("vayu-camera: %s pixels: min %u, max %u, mean %u (%u pixels)\n",
	    label, lowest, highest, (unsigned)(sum / pixels), pixels);
	cam_site_means(label, frame, width, height, stride);
}

/*
 * The mean of each of the 16 sites of a 4x4 tile of a RAW10 frame (rows y % 4, columns x % 4), over every 4th
 * tile row: which colour filter sits where (a 2x2 Bayer repeats every 2; a quad Bayer / Tetracell's 2x2 blocks
 * of one colour show as 4x4 structure). a test run: the front S5K3T2's frames read as magenta, "green 0
 * above black" in mediaserverd's ISP, so its pattern is in doubt. Bounded by the frame.
 */
static void
cam_site_means(const char *who, const uint8_t *frame, uint32_t width, uint32_t height, uint32_t stride)
{
	uint64_t sum[16] = { 0 };
	uint32_t n[16] = { 0 };
	char line[200];
	int at = 0;

	for (uint32_t y = 0; y + 4 <= height; y += 16) {
		for (uint32_t dy = 0; dy < 4; dy++) {
			const uint8_t *row = frame + (uint64_t)(y + dy) * stride;

			for (uint32_t x = 0; x + 4 <= width; x += 4) {
				const uint8_t *g = row + (x / 4) * 5;

				for (uint32_t dx = 0; dx < 4; dx++) {
					unsigned v = (unsigned)g[dx] << 2 | ((g[4] >> (2 * dx)) & 3u);

					sum[dy * 4 + dx] += v;
					n[dy * 4 + dx]++;
				}
			}
		}
	}
	for (int i = 0; i < 16; i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, "%s%u", (i % 4) == 0 ? (i ? " / " : "") : " ",
		    n[i] ? (unsigned)(sum[i] / n[i]) : 0);
	}
	printf("vayu-camera: %s: 4x4 site means (rows y%%4, cols x%%4): %s\n", who, line);
}

/* ---- step 3: the whole run --------------------------------------------------------------------- */

/*
 * The teardown of step 3, always, in the order the hardware wants it: the test pattern first, then
 * the paths, the SMMU, the clocks, PLL0 if ours, the GDSC. Every part is guarded by what it set, so
 * a failure at any point takes down exactly what was done. The frame memory is not given back.
 */
static void
cam_step3_down(void)
{
	tpg_stop();
	paths_down();
	smmu_down();
	clocks_down();
	pll0_down();
	cam_gdsc_off();
	g_pipeline_running = false;
}

/*
 * One frame of the CSID's test pattern through RDI 0 and IFE-lite 0 into the frames' memory. False
 * if the frame was not seen; the caller tears everything down either way.
 */
static bool
capture_tpg(uint32_t width, uint32_t height, uint32_t stride, uint32_t frame_bytes)
{
	struct cam_header *h;
	bool done = false;

	if (g_csid_va == 0) {
		g_csid_va = ml_io_map(CSID_PHYS, 0x1000);
		g_ife_va = ml_io_map(IFE_PHYS, 0x4000);
	}
	if (g_csid_va == 0 || g_ife_va == 0) {
		printf("vayu-camera: CSID-lite 0 and IFE-lite 0 cannot be mapped: no test pattern\n");
		return false;
	}
	if (!frames_alloc(width, height, stride, 0, "CSID TPG") || !cam_gdsc_on() || (g_clk && !pll0_up()) ||
	    !clocks_up(false) || !smmu_up(g_frames, g_frames_bytes) || !csid_reset() ||
	    !csid_config(-1, 4u, 0x3210u, TPG_VC, width, height, false) ||
	    !ife_config(FRAME_ADDRESSES + CAM_HEADER_BYTES, frame_bytes)) {
		printf("vayu-camera: step 3: the pipeline was not configured: taking down what was done\n");
		return false;
	}
	show_paths("configured");
	if (!tpg_start()) {
		return false;
	}
	h = (struct cam_header *)g_frames;
	for (unsigned ms = 0; ms < 2000; ms += 10) {
		IOSleep(10);
		if ((rd(g_ife_va + BUS_IRQ_STATUS1) & 1u) != 0) {
			h->frames = 1;
			done = true;
			printf("vayu-camera: write master 0 says its frame is done after %u ms\n", ms + 10);
			break;
		}
	}
	if (!done) {
		printf("vayu-camera: NO FRAME after 2000 ms\n");
	}
	show_paths("after the frame");
	(void)smmu_faults();
	return done;
}

/*
 * Step 3: step 1's camcc, then no sensor at all -- the CSID's test pattern, four virtual lanes, VC
 * 0xa, RAW10 of vayu_camera_tpg_w x vayu_camera_tpg_h, IFE-lite 0's write master 0 into the frames'
 * memory behind the SMMU. The teardown always runs; the frame's summary comes after it.
 */
static void
cam_step3(void)
{
	uint32_t width = g_tpg_w, height = g_tpg_h, stride, frame_bytes;
	bool done;

	if (!g_camcc_ok || camcc_va == 0) {
		printf("vayu-camera: the camera AHB clock was not enabled in step 1: step 3 not done\n");
		return;
	}
	if (width < 16 || width > 4096 || height < 16 || height > 4096) {
		printf("vayu-camera: tpg %ux%u is not a size this file takes (16..4096): using 640x480\n", width, height);
		width = 640;
		height = 480;
	}
	stride = RAW10_STRIDE(width);
	frame_bytes = stride * height;

	printf("vayu-camera: step 3: one CSID test-pattern frame %ux%u RAW10 through IFE-lite 0 (clocks: %s)\n",
	    width, height, g_clk ? "PLL0" : "XO");
	printf("vayu-camera: about to write (camcc, GCC, SMMU, CSID, IFE) in %u ms\n", g_pause_ms);
	if (g_pause_ms != 0) {
		IOSleep(g_pause_ms);
	}

	done = capture_tpg(width, height, stride, frame_bytes);
	cam_step3_down();
	cam_frame_summary(width, height, stride, "tpg");
	printf("vayu-camera: step 3 done: frame %s, smmu faults %s\n",
	    done ? "done" : "NO FRAME", g_smmu_bad ? "SEEN" : "none");
}

/* ---- step 4: the selected camera's vendor table (fw/camera-*.tab) ------------------------------- */

/*
 * The module's own register tables, as devices/poco-x3-pro/tools/camtab.py writes them: "VYCTAB01", a little-endian
 * block count, then per block an 8-byte NUL-padded name and a little-endian entry count, then the
 * entries {u16 address; u16 value; u8 address_bytes; u8 value_bytes; u16 delay_us}, 8 bytes packed.
 * Only init, the mode block, on and off are used (TLMM exception 3's amendment): res3 is the
 * IMX582's lowest-pixel-clock mode (1920x1080 RAW10 at 60.08 fps on four lanes), res2 the S5K3T2's
 * (1280x720 RAW10 at 120.41 fps on four lanes). Values may be one or two bytes, exactly as stored:
 * the S5K3T2's stream-on is one 2-byte write, 0x0100 <- 0x0103.
 */
#define CAM_TAB_MAGIC           "VYCTAB01"
#define CAM_TAB_BLOCK_BYTES     12
#define CAM_TAB_ENTRY_BYTES     8
#define CAM_TAB_MAX_DELAY_US    100000

enum {
	CAM_TAB_INIT,
	CAM_TAB_MODE,
	CAM_TAB_ON,
	CAM_TAB_OFF,
	CAM_TAB_COUNT,
};

struct cam_tab_block {
	char name[9];           /* the 8 bytes, NUL-terminated */
	const uint8_t *entries;
	uint32_t count;
	bool found;
};

static struct cam_tab_block cam_tab[CAM_TAB_COUNT];

static uint16_t
cam_le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (uint16_t)p[1] << 8);
}

static uint32_t
cam_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* One block's header and its entries, bounded by the file's `size'. */
static bool
cam_tab_block_at(const uint8_t *data, uint64_t size, uint64_t *at, struct cam_tab_block *block)
{
	if (*at > size || size - *at < CAM_TAB_BLOCK_BYTES) {
		return false;
	}
	memcpy(block->name, data + *at, 8);
	block->name[8] = 0;
	block->count = cam_le32(data + *at + 8);
	*at += CAM_TAB_BLOCK_BYTES;
	if ((uint64_t)block->count > (size - *at) / CAM_TAB_ENTRY_BYTES) {
		return false;
	}
	block->entries = data + *at;
	*at += (uint64_t)block->count * CAM_TAB_ENTRY_BYTES;
	return true;
}

/* Every entry's address and value must fit the number of bytes it says it takes. */
static bool
cam_tab_entries_ok(const struct cam_tab_block *block, const char *step)
{
	for (uint32_t i = 0; i < block->count; i++) {
		const uint8_t *e = block->entries + (uint64_t)i * CAM_TAB_ENTRY_BYTES;
		uint16_t address = cam_le16(e), value = cam_le16(e + 2);
		unsigned address_bytes = e[4], value_bytes = e[5];

		if ((address_bytes != 1 && address_bytes != 2) || (value_bytes != 1 && value_bytes != 2) ||
		    (address_bytes == 1 && address > 0xff) || (value_bytes == 1 && value > 0xff)) {
			printf("vayu-camera: %s tab: block \"%s\" entry %u: address %#x in %u byte(s), "
			    "value %#x in %u byte(s): %s not done\n", g_stream->name, block->name, i,
			    address, address_bytes, value, value_bytes, step);
			return false;
		}
	}
	return true;
}

/*
 * The file and its four blocks (init, <mode>, on, off), before any register is written. With
 * vayu_cam_mode= every block of the file is read, checked and named -- the mode's own res2/res0 and
 * whatever else the host's tools/camtab.py packed -- so one run says what the image really carries;
 * without it the four blocks of the session are all that is looked at, as before.
 */
static bool
cam_tab_load(const char *file, const char *mode_block, const char *step)
{
	const uint8_t *data;
	const char *names[CAM_TAB_COUNT];
	uint64_t size = 0, at;
	uint32_t blocks;
	bool listing = g_cam_mode != 0;
	bool ok = true;

	names[CAM_TAB_INIT] = "init";
	names[CAM_TAB_MODE] = mode_block;
	names[CAM_TAB_ON] = "on";
	names[CAM_TAB_OFF] = "off";
	memset(cam_tab, 0, sizeof(cam_tab));

	data = hakios_image_file("fw", file, &size, NULL);
	if (data == NULL || size < CAM_TAB_BLOCK_BYTES || memcmp(data, CAM_TAB_MAGIC, 8) != 0) {
		printf("vayu-camera: no fw/%s (VYCTAB01): %s not done\n", file, step);
		return false;
	}
	blocks = cam_le32(data + 8);
	if ((uint64_t)blocks > (size - CAM_TAB_BLOCK_BYTES) / CAM_TAB_BLOCK_BYTES) {
		printf("vayu-camera: fw/%s: %u blocks do not fit %llu bytes: %s not done\n",
		    file, blocks, (unsigned long long)size, step);
		return false;
	}
	at = CAM_TAB_BLOCK_BYTES;
	printf("vayu-camera: fw/%s: %llu bytes, %u blocks\n",
	    file, (unsigned long long)size, blocks);
	for (uint32_t b = 0; b < blocks && ok; b++) {
		struct cam_tab_block block = { 0 };

		if (!cam_tab_block_at(data, size, &at, &block)) {
			printf("vayu-camera: fw/%s: block %u is past the file: %s not done\n", file, b, step);
			return false;
		}
		if (listing) {
			if (!cam_tab_entries_ok(&block, step)) {
				return false;
			}
			printf("vayu-camera: %s tab: block \"%s\": %u entries, all of them valid\n",
			    g_stream->name, block.name, block.count);
		}
		for (unsigned n = 0; n < CAM_TAB_COUNT; n++) {
			if (strcmp(block.name, names[n]) != 0) {
				continue;
			}
			block.found = true;
			if (!listing && !cam_tab_entries_ok(&block, step)) {
				return false;
			}
			cam_tab[n] = block;
			if (!listing) {
				printf("vayu-camera: %s tab: \"%s\": %u entries\n", g_stream->name, block.name,
				    block.count);
			}
		}
	}
	for (unsigned n = 0; n < CAM_TAB_COUNT; n++) {
		if (!cam_tab[n].found) {
			printf("vayu-camera: %s tab: no \"%s\" block: %s not done\n", g_stream->name,
			    names[n], step);
			ok = false;
		}
	}
	return ok;
}

/*
 * Whether the table in the image carries a block by this name, before any register is written.
 * The SENSOR write asks this about the mode it is asked for: an image whose fw/camera-*.tab is an
 * older one (TEST18's had init, res3, on and off, but no res1) must answer EINVAL and leave the
 * running session -- the preview -- alone, instead of stopping it for a bring-up that cannot work.
 * The block's entry count goes to *entries when it is there.
 */
static bool
cam_tab_has_block(const char *camera, const char *file, const char *want, uint32_t *entries)
{
	const uint8_t *data;
	uint64_t size = 0, at;
	uint32_t blocks;
	bool found = false;

	data = hakios_image_file("fw", file, &size, NULL);
	if (data == NULL || size < CAM_TAB_BLOCK_BYTES || memcmp(data, CAM_TAB_MAGIC, 8) != 0) {
		printf("vayu-camera: %s tab: no fw/%s (VYCTAB01): the mode cannot be checked\n", camera, file);
		return false;
	}
	blocks = cam_le32(data + 8);
	if ((uint64_t)blocks > (size - CAM_TAB_BLOCK_BYTES) / CAM_TAB_BLOCK_BYTES) {
		printf("vayu-camera: %s tab: fw/%s: %u blocks do not fit %llu bytes: the mode cannot be checked\n",
		    camera, file, blocks, (unsigned long long)size);
		return false;
	}
	at = CAM_TAB_BLOCK_BYTES;
	for (uint32_t b = 0; b < blocks; b++) {
		struct cam_tab_block block = { 0 };

		if (!cam_tab_block_at(data, size, &at, &block)) {
			printf("vayu-camera: %s tab: fw/%s: block %u is past the file: the mode cannot be checked\n",
			    camera, file, b);
			return false;
		}
		if (strcmp(block.name, want) == 0) {
			found = true;
			if (entries != NULL) {
				*entries = block.count;
			}
			break;
		}
	}
	if (!found) {
		printf("vayu-camera: %s tab: no \"%s\" block: that mode is not in this image's fw/%s\n",
		    camera, want, file);
	}
	return found;
}

/*
 * One block: every byte acknowledged, the entry's delay after it. A NACK ends the block. TLMM
 * exception 3's amendment (maintainers, 2026-10-25; amendment 2 for the S5K3T2) allows these four blocks
 * of the selected module and nothing else.
 */
static bool
cam_tab_write_block(struct cam_bus *bus, const struct cam_sensor *s, const struct cam_tab_block *block)
{
	for (uint32_t i = 0; i < block->count; i++) {
		const uint8_t *e = block->entries + (uint64_t)i * CAM_TAB_ENTRY_BYTES;
		uint16_t address = cam_le16(e), value = cam_le16(e + 2), delay_us = cam_le16(e + 6);

		if (!cam_i2c_write_reg(bus, s->addr7, address, e[4], value, e[5])) {
			printf("vayu-camera: %s: \"%s\": NOT ACKNOWLEDGED at entry %u: %#x <- %#x\n",
			    s->name, block->name, i, address, value);
			return false;
		}
		if (delay_us != 0) {
			delay(delay_us > CAM_TAB_MAX_DELAY_US ? CAM_TAB_MAX_DELAY_US : delay_us);
		}
	}
	printf("vayu-camera: %s: \"%s\": %u writes, all acknowledged\n", s->name, block->name,
	    block->count);
	return true;
}

/*
 * The 16-bit value a block writes at `address', as the vendor blocks do it: the S5K3T2's one
 * 2-byte write at 0x0340, or the IMX582's two 1-byte writes at 0x0340 (high) and 0x0341 (low).
 * The last matching entry wins. False when the block does not write that register.
 *
 * (Step 6 mode 1 asks this of 0x0340: its frame length is the vendor block's, and the header's
 * line_ns comes from it; nothing of ours is written to that register in mode 1.)
 */
static bool
cam_tab_reg16(const struct cam_tab_block *block, uint16_t address, uint16_t *value)
{
	uint32_t high = 0, low = 0;
	bool have_high = false, have_low = false, have_word = false;

	for (uint32_t i = 0; i < block->count; i++) {
		const uint8_t *e = block->entries + (uint64_t)i * CAM_TAB_ENTRY_BYTES;
		uint16_t a = cam_le16(e), v = cam_le16(e + 2);

		if (a == address && e[5] == 2) {
			high = v;
			have_word = true;
		} else if (a == address && e[5] == 1) {
			high = v & 0xff;
			have_high = true;
		} else if (a == address + 1 && e[5] == 1) {
			low = v & 0xff;
			have_low = true;
		}
	}
	if (have_word) {
		*value = (uint16_t)high;
		return true;
	}
	if (have_high && have_low) {
		*value = (uint16_t)((high << 8) | low);
		return true;
	}
	return false;
}

/* ---- vayu_cam_uw_fix / vayu_cam_front_fix: the sensors' own exposure, gain and timing ---------- */

/*
 * Where the two cameras keep the frame's length, the exposure and the gain. The IMX582's and the
 * S5K3T2's are SMIA-CCS's (0x0340 the frame length and 0x0342 the line length, 2-byte registers,
 * 0x0202 the coarse integration, 0x0204 the analog gain, 0x0101 the image orientation); the
 * OV8856 keeps them in its own block: 0x380e/0x380f the frame length and 0x380c/0x380d the line
 * length, the long exposure in 0x3500..0x3502 (20 bits, four of them fractional -- the vendor's
 * 1230 lines is 0x4ce0) and the long analog gain in 0x3508/0x3509 (0x100 is 1x; the vendor's init
 * leaves 0x0180, 1.5x). Sources: the vendor module's own init block (vayu-ds-20261103/
 * CAMUW_REPORT.md §1.2) and hakios.camera.c's REGS_SMIA/REGS_OV16 (:213, :3329-3335).
 */
#define CAM_OV_HTS              0x380c
#define CAM_OV_VTS              0x380e
#define CAM_OV_EXPOSURE         0x3500
#define CAM_OV_GAIN             0x3508
#define CAM_SMIA_VTS            0x0340
#define CAM_SMIA_HTS            0x0342
#define CAM_SMIA_EXPOSURE       0x0202
#define CAM_SMIA_GAIN           0x0204
#define CAM_SMIA_ORIENTATION    0x0101

/* Whether the row's fixes are on: its own boot-arg (vayu_cam_uw_fix / vayu_cam_front_fix) says. */
static bool
cam_fix_on(const struct cam_stream_cfg *cfg)
{
	return cfg->fix != NULL && *cfg->fix != 0;
}

/*
 * The one byte the vendor table writes at `address' with a 1-byte entry, the last entry winning;
 * false when the table writes no such byte there. (cam_tab_reg16() cannot answer this: it also
 * combines the high and the low byte of a 16-bit register.)
 */
static bool
cam_tab_byte(const struct cam_tab_block *block, uint16_t address, uint8_t *value)
{
	bool found = false;

	for (uint32_t i = 0; i < block->count; i++) {
		const uint8_t *e = block->entries + (uint64_t)i * CAM_TAB_ENTRY_BYTES;

		if (cam_le16(e) == address && e[5] == 1) {
			*value = e[2];
			found = true;
		}
	}
	return found;
}

/* A register read over the sensor's own bus: the 1 or 2 bytes at `address', big-endian. */
static bool
cam_sensor_read(struct cam_bus *bus, const struct cam_sensor *s, uint16_t address, unsigned width,
    uint16_t *value)
{
	uint8_t data[2] = { 0, 0 };

	if ((width != 1 && width != 2) || !cam_i2c_read_id(bus, s->addr7, address, s->reg_bytes, data, width)) {
		return false;
	}
	*value = width == 2 ? (uint16_t)((data[0] << 8) | data[1]) : data[0];
	return true;
}

static bool
cam_sensor_write(struct cam_bus *bus, const struct cam_sensor *s, uint16_t address, unsigned width,
    uint16_t value)
{
	return cam_i2c_write_reg(bus, s->addr7, address, s->reg_bytes, value, width);
}

/*
 * The row's register block re-read after the vendor tables, and put back where the sensor does not
 * hold the table's value: a sensor that kept a reset value in its PLL runs its pixel clock at the
 * wrong rate and sends no CSI-2 packet at all, and one that kept the wrong frame length has no
 * room for the exposure. The value written is the table's own (the mode block's, then the init
 * block's, and the entry's width decides between a byte and a 16-bit register); a register the
 * table does not set is left alone.
 */
static void
cam_fix_regs(struct cam_bus *bus, const struct cam_sensor *s, const struct cam_stream_cfg *cfg)
{
	unsigned checked = 0, repaired = 0, missed = 0;

	for (unsigned i = 0; i < cfg->fix_regs_count; i++) {
		uint16_t address = cfg->fix_regs[i], want = 0, got = 0;
		uint8_t byte = 0;
		unsigned width;

		if (cam_tab_byte(&cam_tab[CAM_TAB_MODE], address, &byte) ||
		    cam_tab_byte(&cam_tab[CAM_TAB_INIT], address, &byte)) {
			width = 1;
			want = byte;
		} else if (cam_tab_reg16(&cam_tab[CAM_TAB_MODE], address, &want) ||
		    cam_tab_reg16(&cam_tab[CAM_TAB_INIT], address, &want)) {
			width = 2;
		} else {
			continue;       /* (the table does not write this register: nothing to compare) */
		}
		checked++;
		if (!cam_sensor_read(bus, s, address, width, &got)) {
			missed++;
			printf("vayu-camera: %s: %s %#x: the read was not acknowledged\n", s->name, cfg->fix_name,
			    address);
			continue;
		}
		if (got == want) {
			continue;
		}
		if (!cam_sensor_write(bus, s, address, width, want)) {
			missed++;
			printf("vayu-camera: %s: %s %#x reads %#x, the table's %#x was NOT ACKNOWLEDGED\n", s->name,
			    cfg->fix_name, address, got, want);
			continue;
		}
		repaired++;
		printf("vayu-camera: %s: %s %#x reads %#x, put back to the table's %#x\n", s->name, cfg->fix_name,
		    address, got, want);
	}
	printf("vayu-camera: %s: %s: %u register(s) of the vendor tables re-read, %u put back, %u not\n",
	    s->name, cfg->fix_name, checked, repaired, missed);
}

/* The gain within the row's own limits: the register's unity up to the camera's ceiling. */
static uint32_t
cam_fix_gain(const struct cam_stream_cfg *cfg, uint32_t gain)
{
	if (gain < cfg->gain_unity) {
		return cfg->gain_unity;
	}
	return gain > cfg->gain_max ? cfg->gain_max : gain;
}

/*
 * The OV8856's own exposure and gain. One byte per register: a 2-byte write at 0x3500 would put
 * the exposure's top nibble into 0x3501, which is the exposure's next byte.
 */
static bool
cam_fix_ov_exposure(struct cam_bus *bus, const struct cam_sensor *s, uint32_t lines, uint32_t gain)
{
	uint32_t exposure = (lines << 4) & 0xfffff;

	return cam_sensor_write(bus, s, CAM_OV_EXPOSURE, 1, (uint16_t)(exposure >> 16)) &&
	    cam_sensor_write(bus, s, CAM_OV_EXPOSURE + 1, 1, (uint16_t)((exposure >> 8) & 0xff)) &&
	    cam_sensor_write(bus, s, CAM_OV_EXPOSURE + 2, 1, (uint16_t)(exposure & 0xff)) &&
	    cam_sensor_write(bus, s, CAM_OV_GAIN, 1, (uint16_t)((gain >> 8) & 0x0f)) &&
	    cam_sensor_write(bus, s, CAM_OV_GAIN + 1, 1, (uint16_t)(gain & 0xff));
}

/* The frame's length as the sensor itself has it (the OV8856's 0x380e, SMIA's 0x0340); 0: not read. */
static uint32_t
cam_fix_frame_lines(struct cam_bus *bus, const struct cam_sensor *s, bool ov)
{
	uint16_t vts = 0;

	return cam_sensor_read(bus, s, ov ? CAM_OV_VTS : CAM_SMIA_VTS, 2, &vts) ? vts : 0;
}

/* The line's length the same way (the OV8856's 0x380c, SMIA's 0x0342); 0: not read. */
static uint32_t
cam_fix_line_length(struct cam_bus *bus, const struct cam_sensor *s, bool ov)
{
	uint16_t hts = 0;

	return cam_sensor_read(bus, s, ov ? CAM_OV_HTS : CAM_SMIA_HTS, 2, &hts) ? hts : 0;
}

/*
 * The CSIPHY's settle count worked out from the mode instead of the fixed 0x20: a lane's unit
 * interval is 10 bits a pixel over the mode's rate (width * height * 10 * fps over the camera's
 * data lanes), THS-SETTLE is 85 ns + 6 UI at least, and the csiNphytimer counts at 300 MHz
 * (camcc's PLL0 even output / 2, the rate its RCG gives it -- camcc-sm8150.c:651-656, :678, :698).
 * For the front's res2 that is 0x20 (107 ns, exactly the base's default) and for the ultrawide's
 * bin0 0x1d (95 ns): both inside the 85 ns + 6 UI .. 145 ns + 10 UI window the base's HYPOTHESIS
 * was placed in, and the 300 MHz tick is 3.33 ns.
 */
static uint32_t
cam_fix_settle(const struct cam_stream_cfg *cfg, const struct cam_mode *mode)
{
	uint64_t bits, ui_ps, settle_ps;
	uint32_t ticks;

	if (mode->fps_milli == 0 || cfg->lanes == 0) {
		return g_settle;
	}
	bits = (uint64_t)mode->width * mode->height * 10 * mode->fps_milli / (1000ull * cfg->lanes);
	if (bits == 0) {
		return g_settle;
	}
	ui_ps = 1000000000000ull / bits;                /* one bit time, in picoseconds */
	settle_ps = 85000 + 6 * ui_ps;                  /* 85 ns + 6 UI */
	ticks = (uint32_t)((settle_ps * 300u + 999999ull) / 1000000ull);   /* ps -> a 300 MHz tick, rounded up */
	return ticks < 8 ? 8 : ticks > 0x3c ? 0x3c : ticks;
}

/* ---- step 4: CSIPHY0, CSIPHY1 or CSIPHY2 (qcom,csiphy-v1.1) ------------------------------------ */

#define CSIPHY_SIZE             0x1000UL        /* 0x0ac65000, 0x0ac66000 and 0x0ac67000 (vendor dtsi:47-100) */

/* 0x814's default for a four-lane camera: data0 0x01, clock 0x80, data1 0x04, data2 0x10, data3 0x40 */
#define CSIPHY_LANE_ENABLE      0xd5u
#define CSIPHY_SETTLE_OFFSET    0x08u           /* the settle count's low byte, in every lane position */

struct csiphy_reg {
	uint16_t offset;
	uint8_t value;
};

struct csiphy_seq {
	uint16_t offset;
	uint8_t value;
	uint8_t delay_ms;
	bool check;             /* a plain RW register: read it back */
};

/* cam_csiphy_core.c's reset, then common (ref/cam_csiphy_1_1_hwreg.h:38-44, :30-36) */
static const struct csiphy_seq csiphy_reset_seq[] = {
	{ 0x814, 0x00, 5, true },
	{ 0x818, 0x00, 0, true },
	{ 0x81c, 0x00, 0, true },
	{ 0x800, 0x01, 1, false },
	{ 0x800, 0x00, 0, false },
};

static const struct csiphy_seq csiphy_common_seq[] = {
	{ 0x814, CSIPHY_LANE_ENABLE, 0, true },
	{ 0x818, 0x01, 0, true },
	{ 0x81c, 0x02, 0, true },
	{ 0x800, 0x01, 1, false },
	{ 0x800, 0x00, 0, false },
};

/* The clock lane's 14 entries (ref/cam_csiphy_1_1_hwreg.h:78-93) and the data lanes' 12 (their
 * +0x28 and +0x0c entries are "do not program" there and are skipped; +0x08 is the settle). */
static const struct csiphy_reg csiphy_clock_lane[] = {
	{ 0x04, 0x0c }, { 0x2c, 0x01 }, { 0x34, 0x0f }, { 0x1c, 0x0a }, { 0x14, 0x60 },
	{ 0x28, 0x04 }, { 0x3c, 0xb8 }, { 0x00, 0x80 }, { 0x08, 0x00 }, { 0x0c, 0xa5 },
	{ 0x10, 0x52 }, { 0x38, 0x1f }, { 0x60, 0x00 }, { 0x64, 0x7f },
};

static const struct csiphy_reg csiphy_data_lane[] = {
	{ 0x04, 0x0c }, { 0x2c, 0x01 }, { 0x34, 0x0f }, { 0x1c, 0x0a }, { 0x14, 0x60 },
	{ 0x3c, 0xb8 }, { 0x00, 0x90 }, { 0x08, 0x00 }, { 0x10, 0x52 }, { 0x38, 0xfe },
	{ 0x60, 0x00 }, { 0x64, 0x7f },
};

/* The five positions in the core's order: data0, clock, data1, data2, data3. */
static const uint16_t csiphy_lane_base[] = { 0x000, 0x700, 0x200, 0x400, 0x600 };
/* 0x814's bit for each of csiphy_lane_base[]'s positions: data0, clock, data1, data2, data3 */
static const uint8_t csiphy_lane_bit[] = { 0x01, 0x80, 0x04, 0x10, 0x40 };

/* ref/cam_csiphy_1_1_hwreg.h:46-58 (0x82c + 4*i) */
static const struct csiphy_reg csiphy_irq_masks[] = {
	{ 0x82c, 0xff }, { 0x830, 0xff }, { 0x834, 0xfb }, { 0x838, 0xff }, { 0x83c, 0x7f },
	{ 0x840, 0xff }, { 0x844, 0xff }, { 0x848, 0xef }, { 0x84c, 0xff }, { 0x850, 0xff },
	{ 0x854, 0xff },
};

/* Each CSIPHY's page, mapped once and kept; g_csiphy_va is the selected one, g_csiphy_n its number.
 * (A page's kernel address is never 0, but index 0 is CSIPHY0, so "mapped" is kept separately.) */
static vm_offset_t g_csiphy_pages[4];
static bool g_csiphy_mapped[4];
static vm_offset_t g_csiphy_va;
static unsigned g_csiphy_n;

/*
 * One sequence's writes. With `use_mask' 0x814's value is the caller's lane mask, not the table's:
 * the common sequence enables the camera's own lanes (four for the IMX582 and the S5K3T2, two for
 * the OV8856) and the reset sequence, which has 0x814 = 0, is written as it is.
 */
static bool
csiphy_seq_write_mask(const struct csiphy_seq *seq, unsigned count, uint32_t lane_mask, bool use_mask,
    unsigned *writes)
{
	for (unsigned i = 0; i < count; i++) {
		uint32_t value = (use_mask && seq[i].offset == 0x814u) ? lane_mask : seq[i].value;

		wr(g_csiphy_va + seq[i].offset, value);
		(*writes)++;
		__asm__ volatile ("dsb sy");
		if (seq[i].check && rd(g_csiphy_va + seq[i].offset) != value) {
			printf("vayu-camera: csiphy%u %#x <- %#x, but it reads %#x (going on)\n", g_csiphy_n,
			    seq[i].offset, value, rd(g_csiphy_va + seq[i].offset));
		}
		if (seq[i].delay_ms != 0) {
			IOSleep(seq[i].delay_ms);
		}
	}
	return true;
}

/* the plain form: every value the table's (the reset sequence, up and down) */
static bool
csiphy_seq_write(const struct csiphy_seq *seq, unsigned count, unsigned *writes)
{
	return csiphy_seq_write_mask(seq, count, 0, false, writes);
}

static bool
csiphy_regs_write(const struct csiphy_reg *regs, unsigned count, uint32_t base,
    uint32_t settle, bool settle_here, unsigned *writes)
{
	for (unsigned i = 0; i < count; i++) {
		uint32_t value = (settle_here && regs[i].offset == CSIPHY_SETTLE_OFFSET) ?
		    (settle & 0xff) : regs[i].value;

		wr(g_csiphy_va + base + regs[i].offset, value);
		(*writes)++;
		__asm__ volatile ("dsb sy");
		if (rd(g_csiphy_va + base + regs[i].offset) != value) {
			/* (noted, not fatal: a PHY register may not read back as written; the frame decides) */
			printf("vayu-camera: csiphy%u %#x <- %#x, but it reads %#x (going on)\n", g_csiphy_n,
			    base + regs[i].offset, value, rd(g_csiphy_va + base + regs[i].offset));
		}
	}
	return true;
}

#define CAM_NELEM(a)    (sizeof(a) / sizeof((a)[0]))

/*
 * One CSIPHY's page, mapped once and kept (0 if it cannot be mapped); g_csiphy_n says which.
 */
static vm_offset_t
csiphy_page(const struct cam_stream_cfg *cfg)
{
	if (cfg->csiphy > 3) {
		return 0;
	}
	if (!g_csiphy_mapped[cfg->csiphy]) {
		g_csiphy_pages[cfg->csiphy] = ml_io_map(cfg->csiphy_phys, CSIPHY_SIZE);
		if (g_csiphy_pages[cfg->csiphy] != 0) {
			g_csiphy_mapped[cfg->csiphy] = true;
		}
	}
	return g_csiphy_pages[cfg->csiphy];
}

/*
 * The v1.1 sequence: reset, common, the five lane positions, the interrupt masks. Every plain RW
 * register is read back; 0x800 is a command and is not. The down path is the reset sequence again,
 * with no interrupt handling. Both CSIPHY instances share it.
 */
static bool
csiphy_up(const struct cam_stream_cfg *cfg, uint32_t settle, const char *step)
{
	unsigned writes = 0;
	bool ok;

	g_csiphy_n = cfg->csiphy;
	g_csiphy_va = csiphy_page(cfg);
	if (g_csiphy_va == 0) {
		printf("vayu-camera: CSIPHY%u cannot be mapped at %#x: %s not done\n",
		    cfg->csiphy, (unsigned)cfg->csiphy_phys, step);
		return false;
	}
	g_csiphy_running = true;
	ok = csiphy_seq_write(csiphy_reset_seq, CAM_NELEM(csiphy_reset_seq), &writes) &&
	     csiphy_seq_write_mask(csiphy_common_seq, CAM_NELEM(csiphy_common_seq), cfg->lane_mask, true, &writes);
	for (unsigned l = 0; ok && l < CAM_NELEM(csiphy_lane_base); l++) {
		if ((cfg->lane_mask & csiphy_lane_bit[l]) == 0) {
			continue;               /* a lane this camera does not use is left alone */
		}
		if (l == 1) {
			ok = csiphy_regs_write(csiphy_clock_lane, CAM_NELEM(csiphy_clock_lane),
			    csiphy_lane_base[l], settle, true, &writes);
		} else {
			ok = csiphy_regs_write(csiphy_data_lane, CAM_NELEM(csiphy_data_lane),
			    csiphy_lane_base[l], settle, true, &writes);
		}
	}
	if (ok) {
		ok = csiphy_regs_write(csiphy_irq_masks, CAM_NELEM(csiphy_irq_masks), 0, 0, false, &writes);
	}
	if (!ok) {
		return false;
	}
	printf("vayu-camera: csiphy%u up: lanes %#x (%u data lane(s)), settle %#x, %u writes\n",
	    g_csiphy_n, cfg->lane_mask, cfg->lanes, settle & 0xff, writes);
	return true;
}

static void
csiphy_down(void)
{
	unsigned writes = 0;

	if (!g_csiphy_running || g_csiphy_va == 0) {
		return;
	}
	(void)csiphy_seq_write(csiphy_reset_seq, CAM_NELEM(csiphy_reset_seq), &writes);
	g_csiphy_running = false;
	printf("vayu-camera: csiphy%u down: 0x814 %#x, %u writes\n", g_csiphy_n,
	    rd(g_csiphy_va + 0x814), writes);
}

/* ---- steps 4 and 6: one camera's stream, up and down ------------------------------------------- */

/*
 * Step 5's ring: three places of kernel memory, each round_page()d to the largest mode's frame.
 * The memory is kmem_alloc()ed, not contiguous: step 6's SMMU tables map it a 4 KB page at a time
 * through kvtophys(), so only the virtual range has to be contiguous. Step 6's IFE writes into it
 * and cam_stream_up() maps the whole ring, so the variables are declared before it;
 * cam_fake_ring_alloc() (with the node's code below) fills them.
 */
static vm_offset_t cam_fake_ring;
static uint64_t cam_fake_ring_bytes;
static uint32_t cam_fake_place_bytes, cam_fake_frame_bytes;

/*
 * Step 6's exposure, as the sensor has it: cam_real_lines (0x0202's lines) and cam_real_gain
 * (linear, gain_unity = 1x). cam_stream_up() writes the stills session's first one before the on
 * block, so the two are declared here, before it.
 */
static uint32_t cam_real_lines, cam_real_gain;
/* the usual mode's last exposure and gain: what a stills session starts from (cam_real_start, cam_real_ae) */
static uint32_t cam_real_usual_lines, cam_real_usual_gain;
/*
 * The stills session's first exposure, filled by cam_real_start() before cam_stream_up(): the usual
 * mode's `lines' at its `line_ns', the linear `gain', its 0x0204 `gain_code', the stills row's
 * `margin', and `written' the work cam_stream_up() did (0x0202/0x0204 before the on block).
 */
static struct {
	uint32_t lines, line_ns, gain, gain_code, margin;
	bool written;
} cam_still_ae;

/* What one session's bring-up did, for its teardown (and for step 4's summary). */
struct cam_stream_state {
	const struct cam_stream_cfg *cfg;
	const struct cam_sensor *s;
	struct cam_power done;
	struct cam_bus bus;
	bool init_tried;        /* the init block was attempted: the off block is due */
	bool teardown;          /* step 4's rule: from frames_alloc() on, a failure tears down */
	bool on;                /* the vendor's on block went out: g_pipeline_running is set */
};

/*
 * vayu_cam_uw_fix=1 and vayu_cam_front_fix=1: everything the fixes do to the sensor, after its
 * vendor init and mode blocks and before the stream is on.
 *   1. the row's own register block (cam_fix_regs(): the PLL, the MIPI control, the line and the
 *      frame length) re-read and put back from the vendor tables;
 *   2. the image orientation 0x0101, where the run asks for one (vayu_cam_front_orient, the front
 *      camera only: its sensor is mounted the other way up, and SMIA turns the picture for the
 *      ISP's half turn, which the frames' reserved[0] then says);
 *   3. the exposure and the gain, in the sensor's own registers and within the sensor's own
 *      limits: the OV8856's 0x3500..0x3502 and 0x3508/0x3509 (its mode block's own 1.5x in a room
 *      is the dark frame of the runs k26-camuw 1067 and k30 1041), and the front camera's SMIA pair
 *      with the longest integration the sensor's own 0x0340 frame holds.
 * Returns true when the exposure and the gain were written here (the caller then skips its own
 * write); false when the base's own path still has to run -- the front camera's stills mode, whose
 * exposure is the usual mode's carried into the vendor block's line time (cam_still_ae), and a row
 * whose fixes are off.
 */
static bool
cam_fix_session(struct cam_bus *bus, const struct cam_sensor *s, const struct cam_stream_cfg *cfg,
    bool real, bool full)
{
	uint32_t vts, hts, most, lines, gain;
	bool ok;

	cam_fix_regs(bus, s, cfg);

	if (cfg->sensor == 2 && g_front_orient != 0) {
		uint8_t orientation = (uint8_t)(g_front_orient & 3);

		if (cam_sensor_write(bus, s, CAM_SMIA_ORIENTATION, 1, orientation)) {
			cam_orient = orientation;
			printf("vayu-camera: %s: image orientation 0x0101 <- %u (the sensor turns the picture; "
			    "the frames say so in reserved[0])\n", s->name, orientation);
		} else {
			printf("vayu-camera: %s: image orientation 0x0101 <- %u NOT ACKNOWLEDGED\n", s->name,
			    orientation);
		}
	}

	if (cfg->ov) {
		vts = cam_fix_frame_lines(bus, s, true);
		hts = cam_fix_line_length(bus, s, true);
		if (vts == 0) {
			printf("vayu-camera: %s: the 0x380e frame length was not read: the exposure and the "
			    "gain stay the mode block's own\n", s->name);
			return false;
		}
		most = vts > cfg->fix_margin ? vts - cfg->fix_margin : vts;
		lines = most;
		gain = cam_fix_gain(cfg, 4u * cfg->gain_unity);
		/* (step 4's own ask, as the base's: vayu_camera_exposure/gain override the row's values) */
		if (!real && g_exposure != 0) {
			lines = g_exposure > most ? most : g_exposure;
		}
		if (!real && g_gain != 0) {
			gain = cam_fix_gain(cfg, g_gain);
		}
		ok = cam_fix_ov_exposure(bus, s, lines, gain);
		printf("vayu-camera: %s: exposure 0x3500..0x3502 <- %u lines (%#x in 16ths of a line), gain "
		    "0x3508/0x3509 <- %#x (linear %#x, unity %#x), the sensor itself 0x380c %u px a line and "
		    "0x380e %u lines, %u of room: %s\n", s->name, lines, lines << 4, gain, gain,
		    cfg->gain_unity, hts, vts, cfg->fix_margin, ok ? "acknowledged" : "NOT ACKNOWLEDGED");
		if (ok) {
			cam_ov_written = true;
			cam_real_lines = lines;
			cam_real_gain = gain;
		}
		return ok;
	}

	if (real && full) {
		/* (the front camera's stills mode: the usual mode's exposure, in the block's line time) */
		return false;
	}
	/*
	 * The frame this session is given is the row's own 4x one (0x0340 = cfg->ae_frame_lines, written
	 * below): that is what the exposure has to fit, not the frame the mode block left the sensor in
	 * (res2's 992 lines), which the same write replaces. The sensor's own 0x0340/0x0342 are read
	 * for the line, and say whether the block's numbers are the ones it runs at.
	 */
	vts = cam_fix_frame_lines(bus, s, false);
	hts = cam_fix_line_length(bus, s, false);
	most = cfg->ae_frame_lines > cfg->fix_margin ? cfg->ae_frame_lines - cfg->fix_margin : cfg->ae_frame_lines;
	lines = (most != 0 && most < cfg->ae_lines) ? most : cfg->ae_lines;
	gain = cam_fix_gain(cfg, 4u * cfg->gain_unity);
	/* (step 4's own ask, as the base's: vayu_camera_exposure/gain override the row's values) */
	if (!real && g_exposure != 0) {
		lines = (most != 0 && g_exposure > most) ? most : g_exposure;
	}
	if (!real && g_gain != 0) {
		gain = cam_fix_gain(cfg, g_gain);
	}
	ok = cam_sensor_write(bus, s, CAM_SMIA_VTS, 2, (uint16_t)cfg->ae_frame_lines) &&
	    cam_sensor_write(bus, s, CAM_SMIA_EXPOSURE, 2, (uint16_t)lines) &&
	    cam_sensor_write(bus, s, CAM_SMIA_GAIN, 2, (uint16_t)gain);
	printf("vayu-camera: %s: %s: frame length 0x0340 <- %#x, exposure 0x0202 <- %#x lines of it "
	    "(%u of room), gain 0x0204 <- %#x (linear %u x, unity %#x); the mode block had left 0x0340 "
	    "%u lines and 0x0342 %u px a line: %s\n", s->name, real ? "mode 0" : "step 4",
	    cfg->ae_frame_lines, lines, cfg->fix_margin, gain,
	    gain / (cfg->gain_unity != 0 ? cfg->gain_unity : 1), cfg->gain_unity, vts, hts,
	    ok ? "acknowledged" : "NOT ACKNOWLEDGED");
	if (ok) {
		cam_real_lines = lines;
		cam_real_gain = gain;
	}
	return ok;
}

/*
 * Step 4's bring-up, shared by step 6.
 * `mode' is the camera row's mode to bring up: its block supplies the table's mode block and its
 * size the frame. Step 4 passes mode 0; step 6 passes the mode its ABI row names.
 * `ring' is 0 for step 4: its own frames are allocated (a 4 KB header, then two frames) and RDI 0
 * is left halted for vayu_camera_skip_ms. Non-zero is step 6's ring: the whole ring is mapped in
 * the SMMU, the pause is 0, the camera row's 4x frame/exposure/gain are written ALWAYS in mode 0,
 * mode 1 keeps the vendor block's frame length (0x0340) and gets the usual mode's exposure and gain
 * (0x0202/0x0204) before the on block, and RDI 0 runs from the start. `step' is "step 4"/"step 6"
 * for the lines that have one.
 *
 * The caller tears down through cam_stream_down() on any false; st->teardown says whether a
 * teardown is due (false only for the tab and rail refusals, which write nothing).
 */
static bool
cam_stream_up(const struct cam_stream_cfg *cfg, const struct cam_mode *mode, vm_offset_t ring,
    const char *step, struct cam_stream_state *st, bool warm)
{
	const struct cam_sensor *s = &cam_sensors[cfg->sensor];
	uint8_t data[2] = { 0, 0 };
	char detail[192], bytes[32];
	uint32_t width, height, stride, frame_bytes;
	uint32_t id = 0;
	uint32_t settle = g_settle;
	bool real = ring != 0;
	bool full = real && mode != NULL && mode != &cfg->modes[0];  /* mode 1: the vendor's own frame length and exposure */

	if (!warm) {
		memset(st, 0, sizeof(*st));
	}
	st->cfg = cfg;
	st->s = s;
	g_stream = cfg;
	cam_orient = 0;
	cam_ov_written = false;
	/*
	 * vayu_cam_uw_fix=1 and vayu_cam_front_fix=1: the settle count is worked out from the mode's
	 * own lane rate unless the run set one (vayu_camera_settle), which then stands for every
	 * camera of the run, as before.
	 */
	if (mode != NULL && cam_fix_on(cfg) && !g_settle_given) {
		settle = cam_fix_settle(cfg, mode);
	}

	if (mode == NULL || mode->block == NULL) {
		printf("vayu-camera: %s: the camera row has no such mode: not done\n", step);
		return false;
	}
	width = mode->width;
	height = mode->height;
	stride = RAW10_STRIDE(width);
	frame_bytes = stride * height;
	if (!cam_tab_load(cfg->tab, mode->block, step) || (!warm && !cam_rails_lookup(step, true))) {
		return false;
	}
	if (real) {
		printf("vayu-camera: step 6: a %s frame %ux%u RAW10, mode %u (%s), %u lane(s) (cfg %#x), through "
		    "CSIPHY%u, CSID-lite 0 RDI 0 and IFE-lite 0 WM0 (camcc PLL0, settle %#x; lite 1 stays free: "
		    "only one camera streams at a time)\n", cfg->header,
		    width, height, (unsigned)(mode - cfg->modes), mode->name, cfg->lanes, cfg->lane_cfg,
		    cfg->csiphy, settle & 0xff);
	} else {
		printf("vayu-camera: step 4: one %s frame %ux%u RAW10, %u lane(s) (cfg %#x), %u.%02u fps, through "
		    "CSIPHY%u, CSID-lite 0 RDI 0 and IFE-lite 0 WM0 (camcc PLL0, settle %#x, %u ms for the "
		    "frame)\n", cfg->header, width, height, cfg->lanes, cfg->lane_cfg,
		    mode->fps_milli / 1000, (mode->fps_milli % 1000) / 10,
		    cfg->csiphy, settle & 0xff, g_frames_ms);
	}
	printf("vayu-camera: about to write (rails, camcc, TLMM, I2C, CSIPHY, SMMU, CSID, IFE) in %u ms\n",
	    real ? 0 : g_pause_ms);
	if (cfg->sensor == 3) {
		printf("vayu-camera: ov8856: the plan, in this order: VANA-EN gpio 94 and BOB, VIO ldoc1, VDIG "
		    "smpc8, MCLK3 (camcc %#x), reset 28 high, CCI1 M1 gpio 33/34 at 0x36 (id 0x300b), the tab's "
		    "init then %s, CSIPHY0 at %#x (%u lanes, lane cfg %#x, settle %#x), CSID-lite 0 RDI 0 phy_sel "
		    "%u, IFE-lite 0 WM0, the stream on block\n", CAMCC_MCLK_CBCR(3), mode->block,
		    (unsigned)cfg->csiphy_phys, cfg->lanes, cfg->lane_cfg, settle & 0xff, cfg->phy_sel);
	}
	if (!real && g_pause_ms != 0) {
		IOSleep(g_pause_ms);
	}
	st->teardown = true;            /* (step 4's failures from here on take down what was done) */

	if (!real) {
		struct cam_header *h;

		if (!frames_alloc(width, height, stride, 1, cfg->header)) {
			printf("vayu-camera: step 4: no frame memory: taking down what was done\n");
			return false;
		}
		h = (struct cam_header *)g_frames;
		h->bayer = cfg->bayer;
		/* frames_alloc() flushed the header before it knew the selected camera's bayer: flush it again. */
		for (vm_offset_t line = g_frames; line < g_frames + CAM_HEADER_BYTES; line += 64) {
			__asm__ volatile ("dc civac, %0" : : "r" (line));
		}
		__asm__ volatile ("dsb sy");
	}
	if (!warm) {
		if (!cam_step4_clocks(cfg, step) || !cam_gdsc_on() || !pll0_up() || !clocks_up(true)) {
			printf("vayu-camera: %s: the clocks did not come up: taking down what was done\n", step);
			return false;
		}
		if (!cam_rail_vote(cam_rail_find("ldoc3"), 1, detail, sizeof(detail))) {
			printf("vayu-camera: %s: ldoc3: %s\n", s->name, detail);
			return false;
		}
		printf("vayu-camera: %s: ldoc3: %s\n", s->name, detail);

		if (!cam_sensor_pins_ok(s)) {
			return false;
		}
		st->bus.sda = s->sda;
		st->bus.scl = s->scl;
		st->bus.sda_pg = cam_pin_page(s->sda);
		st->bus.scl_pg = cam_pin_page(s->scl);
		if (st->bus.sda_pg == 0 || st->bus.scl_pg == 0) {
			printf("vayu-camera: %s: the I2C pins cannot be mapped: %s not done\n", s->name, step);
			return false;
		}
		if (!cam_sensor_power_up(s, &st->done)) {
			printf("vayu-camera: %s: power-up did not finish: powering down what was done\n", s->name);
			return false;
		}

		if (!cam_i2c_read_id(&st->bus, s->addr7, s->id_reg, s->reg_bytes, data, s->data_bytes)) {
			printf("vayu-camera: %s: the id at %#x was not read: %s not done\n", s->name, s->id_reg, step);
			return false;
		}
		for (unsigned i = 0; i < s->data_bytes; i++) {
			id = (id << 8) | data[i];
		}
		cam_bytes(bytes, sizeof(bytes), data, s->data_bytes);
		printf("vayu-camera: %s: chip id %#x at %#x (expected %#x): %s (bytes %s)\n",
		    s->name, id, s->id_reg, s->id, id == s->id ? "MATCH" : "MISMATCH", bytes);
		if (id != s->id) {
			printf("vayu-camera: %s: not the module's sensor: %s not done\n", s->name, step);
			return false;
		}

		st->init_tried = true;
		if (!cam_tab_write_block(&st->bus, s, &cam_tab[CAM_TAB_INIT])) {
			printf("vayu-camera: %s: the sensor's init failed: taking down what was done\n", s->name);
			return false;
		}
	}
	if (!cam_tab_write_block(&st->bus, s, &cam_tab[CAM_TAB_MODE])) {
		printf("vayu-camera: %s: the sensor's init failed: taking down what was done\n", s->name);
		return false;
	}
	/*
	 * 0x0340/0x0202/0x0204, the camera row's values. Step 4 writes them only when asked
	 * (vayu_camera_ae, or an exposure/gain boot-arg); step 6 mode 0 writes them at every session
	 * start, because its exposure is fixed. Mode 1 keeps the vendor block's 0x0340 (its frame
	 * length, and with it its frame rate, is the block's) and gets the usual mode's exposure and
	 * gain in this mode's line time before the on block: the vendor block's own 0x0202 is 11
	 * lines (0.12 ms), and the first frame of the stills mode came out black because of it.
	 * Volatile registers: the power-down resets them.
	 *
	 * vayu_cam_uw_fix=1 and vayu_cam_front_fix=1 come first: cam_fix_session() writes the
	 * exposure and the gain of the sensor's own block, within the limits its own frame length
	 * gives, and this chain is then the base's for every other case (the front camera's stills
	 * mode included: its exposure is the usual mode's, in the vendor block's line time).
	 */
	if (cam_fix_on(cfg) && cam_fix_session(&st->bus, s, cfg, real, full)) {
		printf("vayu-camera: %s: the fix's own exposure and gain stand for this session: "
		    "vayu_cam_%s_fix=1\n", s->name, cfg->ov ? "uw" : "front");
	} else if (real && !full && cfg->fixed_exposure) {
		/*
		 * The ultrawide: its mode block set 0x3501/0x3502 (the exposure) and 0x3508/0x3509 (the
		 * gain) itself, addresses the other two sensors do not use. Writing the SMIA pair here
		 * would land on registers the OV8856 uses for something else, so nothing is written and
		 * the log says what the frames carry.
		 */
		printf("vayu-camera: %s: exposure and gain are the mode block's own (0x3501/0x3508): "
		    "no 0x0202/0x0204 write for this sensor\n", s->name);
	} else if (real && !full) {
		uint32_t frame_lines = cfg->ae_frame_lines, lines = cfg->ae_lines, gain = cfg->ae_gain;
		bool ok = true;
		bool ghold = g_imx582_ghold != 0 && cfg == &cam_streams[0];

		/*
		 * vayu_cam_imx582_ghold=1: 0x0104 holds the register bank, so the frame length, the
		 * integration and the gain are taken together at the next frame start (cam_real_ae()).
		 */
		if (ghold) {
			ok = cam_i2c_write_reg(&st->bus, s->addr7, 0x0104, 1, 1, 1);
		}
		ok = ok && cam_i2c_write_reg(&st->bus, s->addr7, 0x0340, 2, (uint16_t)frame_lines, 2) &&
		    cam_i2c_write_reg(&st->bus, s->addr7, 0x0202, 2, (uint16_t)lines, 2) &&
		    cam_i2c_write_reg(&st->bus, s->addr7, 0x0204, 2, (uint16_t)gain, 2);
		if (ghold) {
			ok = cam_i2c_write_reg(&st->bus, s->addr7, 0x0104, 1, 0, 1) && ok;
		}

		printf("vayu-camera: %s: frame length 0x0340 <- %#x, exposure 0x0202 <- %#x lines, gain 0x0204 <- %#x: %s\n",
		    s->name, frame_lines, lines, gain, ok ? "acknowledged" : "NOT ACKNOWLEDGED");
		if (!ok) {
			return false;
		}
	} else if (real && cfg->fixed_exposure) {
		/*
		 * The ultrawide's stills mode: its block wrote 0x3501/0x3502 (the exposure) and
		 * 0x3508/0x3509 (the gain) itself, and 0x0202/0x0204 are not this sensor's. Nothing of
		 * ours goes out, so a stills session is exposed exactly like the preview it replaces.
		 */
		printf("vayu-camera: %s: mode 1: the mode block's own exposure and gain (0x3501/0x3508): "
		    "nothing of ours written\n", s->name);
	} else if (real) {
		/*
		 * The vendor's full stills block: cam_real_start() put the usual mode's exposure and gain
		 * into cam_still_ae. In this mode's line time (1e9 / (fps * the vendor's 0x0340), the
		 * same formula cam_real_start() uses) that is lines * line_ns0 / line_ns1, kept within
		 * the frames the block gives; 0x0204 is the usual gain's code. A block with no 0x0340,
		 * or a session started before any usual one, leaves the vendor's own values, as before.
		 * A vayu_cam_mode block (fps_milli 0) has no line time to convert into yet: its first
		 * exposure is the longest the block's own frame takes, frame lines less the row's margin.
		 */
		uint16_t vendor_frame_lines = 0;
		uint32_t line_ns1, lines, most;
		bool ok;

		if (!cam_tab_reg16(&cam_tab[CAM_TAB_MODE], 0x0340, &vendor_frame_lines) || vendor_frame_lines == 0) {
			printf("vayu-camera: %s: mode %u: the vendor mode block's own 0x0340/0x0202/0x0204 (no "
			    "0x0340 to bound an exposure by), nothing of ours written\n", s->name,
			    (unsigned)(mode - cfg->modes));
		} else if (mode->fps_milli == 0) {
			most = vendor_frame_lines > cam_still_ae.margin ? vendor_frame_lines - cam_still_ae.margin :
			    vendor_frame_lines;
			lines = most;
			ok = cam_i2c_write_reg(&st->bus, s->addr7, 0x0202, 2, (uint16_t)lines, 2);
			if (ok && cam_still_ae.gain_code != 0) {
				ok = cam_i2c_write_reg(&st->bus, s->addr7, 0x0204, 2, (uint16_t)cam_still_ae.gain_code, 2);
			}
			printf("vayu-camera: %s: mode %u: exposure 0x0202 <- %u lines (the block's %u-line frame "
			    "less the margin: the longest it takes, the line time is measured after the first "
			    "frames), gain 0x0204 <- %#x (the usual mode's): %s\n", s->name,
			    (unsigned)(mode - cfg->modes), lines, vendor_frame_lines, cam_still_ae.gain_code,
			    ok ? "acknowledged" : "NOT ACKNOWLEDGED");
			if (!ok) {
				return false;
			}
			cam_still_ae.written = true;
		} else if (cam_still_ae.lines == 0 || cam_still_ae.line_ns == 0) {
			printf("vayu-camera: %s: mode 1: the vendor mode block's own 0x0340/0x0202/0x0204 (no "
			    "usual exposure to carry over), nothing of ours written\n", s->name);
		} else {
			line_ns1 = (uint32_t)(1000000000000ull / ((uint64_t)mode->fps_milli * vendor_frame_lines));
			lines = (uint32_t)(((uint64_t)cam_still_ae.lines * cam_still_ae.line_ns + line_ns1 / 2) / line_ns1);
			most = vendor_frame_lines > cam_still_ae.margin ? vendor_frame_lines - cam_still_ae.margin :
			    vendor_frame_lines;
			lines = lines < 4 ? 4 : lines > most ? most : lines;
			ok = cam_i2c_write_reg(&st->bus, s->addr7, 0x0202, 2, (uint16_t)lines, 2) &&
			    cam_i2c_write_reg(&st->bus, s->addr7, 0x0204, 2, (uint16_t)cam_still_ae.gain_code, 2);
			printf("vayu-camera: %s: mode 1: exposure 0x0202 <- %u lines (the usual mode's %u lines at "
			    "%u ns a line, %u ns here), gain 0x0204 <- %#x (the usual mode's %#x): %s\n", s->name,
			    lines, cam_still_ae.lines, cam_still_ae.line_ns, line_ns1, cam_still_ae.gain_code,
			    cam_still_ae.gain, ok ? "acknowledged" : "NOT ACKNOWLEDGED");
			if (!ok) {
				return false;
			}
			cam_still_ae.written = true;
		}
	} else if (cfg->fixed_exposure && (g_ae || g_exposure != 0 || g_gain != 0)) {
		printf("vayu-camera: %s: exposure and gain are the mode block's own: vayu_camera_ae/exposure/gain "
		    "not written for this sensor\n", s->name);
	} else if (g_ae || g_exposure != 0 || g_gain != 0) {
		uint32_t frame_lines = g_ae ? cfg->ae_frame_lines : 0;
		uint32_t lines = g_exposure != 0 ? g_exposure : g_ae ? cfg->ae_lines : 0;
		uint32_t gain = g_gain != 0 ? g_gain : g_ae ? cfg->ae_gain : 0;
		bool ok = true;

		/* integration within the frame: lines <= frame lines - 48 when both are ours */
		if (frame_lines != 0 && lines > frame_lines - 48) {
			lines = frame_lines - 48;
		}
		if (frame_lines != 0) {
			ok = cam_i2c_write_reg(&st->bus, s->addr7, 0x0340, 2, (uint16_t)frame_lines, 2);
		}
		if (ok && lines != 0) {
			ok = cam_i2c_write_reg(&st->bus, s->addr7, 0x0202, 2, (uint16_t)lines, 2);
		}
		if (ok && gain != 0) {
			ok = cam_i2c_write_reg(&st->bus, s->addr7, 0x0204, 2, (uint16_t)gain, 2);
		}
		printf("vayu-camera: %s: frame length 0x0340 <- %#x, exposure 0x0202 <- %#x lines, gain 0x0204 <- %#x: %s\n",
		    s->name, frame_lines, lines, gain, ok ? "acknowledged" : "NOT ACKNOWLEDGED");
		if (!ok) {
			return false;
		}
	}

	if (g_csid_va == 0) {
		g_csid_va = ml_io_map(CSID_PHYS, 0x1000);
		g_ife_va = ml_io_map(IFE_PHYS, 0x4000);
	}
	if (g_csid_va == 0 || g_ife_va == 0) {
		printf("vayu-camera: CSID-lite 0 and IFE-lite 0 cannot be mapped: %s not done\n", step);
		return false;
	}
	/*
	 * csid_config()'s RX cfg0 is (lanes - 1) | lane_cfg << 4 | phy_sel << 20: 0x00132103 for
	 * PHY 1, 0x00232103 for PHY 2; cfg1 is 1 << 6 | 1 = 0x41, and RDI 0's cfg0 carries RAW10's
	 * 0x2b in VC 0. Step 4 leaves RDI 0 halted for the skip; step 6 lets it run from the start.
	 * WM0's frame increment is 0 for the ring: a place is re-armed by hand every frame, so a late
	 * frame overwrites the place it just finished instead of running into the next place.
	 */
	g_rdi_hold = true;              /* (step 4 resumes after its skip, step 6 when its session loop is ready) */
	if (real) {
		/*
		 * From the SMMU on, a quiesce has a pipeline to stop even before the vendor's on block:
		 * g_sensor_powered covers the MCLKs and the pins, this covers WM0 and the SMMU. (Step 4
		 * keeps its old timing: its flag is set after the on block.)
		 */
		g_pipeline_running = true;
	}
	if ((!warm && !smmu_up(real ? ring : g_frames, real ? cam_fake_ring_bytes : g_frames_bytes)) || !csid_reset() ||
	    !csid_config((int)cfg->phy_sel, cfg->lanes, cfg->lane_cfg, 0, width, height, false) ||
	    !csiphy_up(cfg, settle, step) ||
	    !ife_config(real ? FRAME_ADDRESSES : FRAME_ADDRESSES + CAM_HEADER_BYTES,
	    real ? 0 : frame_bytes)) {
		printf("vayu-camera: %s: the pipeline was not configured: taking down what was done\n", step);
		return false;
	}
	show_paths("configured");

	if (!cam_tab_write_block(&st->bus, s, &cam_tab[CAM_TAB_ON])) {
		printf("vayu-camera: %s: the stream did not start: taking down what was done\n", s->name);
		return false;
	}
	g_pipeline_running = true;
	st->on = true;
	return true;
}

/*
 * The teardown, always, in the hardware's order: the stream off (the module's off block, 0x0100 =
 * 0, then its 30 ms), the paths, the CSIPHY, the SMMU, the sensor's power-down (ldoc1 off, the
 * outputs low), the clocks, PLL0 if ours, the GDSC. Shared rails stay on. Every part is guarded by
 * what it set, so a failure at any point takes down exactly what was done.
 */
static void
cam_stream_down(struct cam_stream_state *st)
{
	if (st->s == NULL) {
		return;
	}
	if (g_sensor_powered && st->init_tried) {
		(void)cam_tab_write_block(&st->bus, st->s, &cam_tab[CAM_TAB_OFF]);
		IOSleep(30);
	}
	paths_down();
	csiphy_down();
	smmu_down();
	cam_sensor_power_down(st->s, &st->done);
	clocks_down();
	pll0_down();
	cam_gdsc_off();
	g_pipeline_running = false;
	st->on = false;
}

static void
cam_stream_down_warm(struct cam_stream_state *st)
{
	if (st->s == NULL) {
		return;
	}
	if (g_sensor_powered && st->init_tried) {
		(void)cam_tab_write_block(&st->bus, st->s, &cam_tab[CAM_TAB_OFF]);
		IOSleep(30);
	}
	paths_down();
	csiphy_down();
	g_pipeline_running = false;
	st->on = false;
}

/*
 * Step 4: step 1's camcc, then the selected camera's own tables, its CSIPHY, CSID-lite 0's RDI 0
 * from PHY 1 or 2, IFE-lite 0's WM0 into the frames' memory behind the SMMU. The IMX582's frame
 * is 1920x1080 RAW10 (stride 2400), the S5K3T2's 1280x720 RAW10 (stride 1600). The bring-up is
 * cam_stream_up() (shared with step 6), the teardown cam_stream_down(); the teardown always runs
 * once the bring-up has written anything, and the frame's summary comes after it.
 */
static void
cam_step4(void)
{
	const struct cam_stream_cfg *cfg = &cam_streams[g_cam];
	const struct cam_mode *mode = &cfg->modes[0];
	const struct cam_sensor *s = &cam_sensors[cfg->sensor];
	struct cam_stream_state st;
	struct cam_header *h;
	uint32_t width = mode->width, height = mode->height;
	uint32_t stride = RAW10_STRIDE(width);
	uint32_t rx = 0;
	bool done_frame = false;

	g_stream = cfg;
	printf("vayu-camera: step 4: camera %u: %s\n", g_cam, cfg->header);
	if (!g_xnu_tlmm) {
		printf("vayu-camera: step 4 needs vayu_camera_xnu_tlmm=1 (TLMM writes): not done\n");
		return;
	}
	if (!g_camcc_ok || camcc_va == 0) {
		printf("vayu-camera: the camera AHB clock was not enabled in step 1: step 4 not done\n");
		return;
	}
	if (!cam_stream_up(cfg, mode, 0, "step 4", &st, false)) {
		if (!st.teardown) {
			return;
		}
		goto teardown;
	}
	/*
	 * The first frames after stream-on are dark (cam2b/cam3 on hardware: 194750 and 200614 read
	 * min 62, max 67, mean 64 -- the black level -- 40 ms after "on"). RDI 0 was left halted, so
	 * nothing reaches WM0 while the sensor settles; after vayu_camera_skip_ms it resumes at a
	 * frame's boundary and the frame after that is the one written.
	 */
	if (g_skip_ms != 0) {
		IOSleep(g_skip_ms > 5000 ? 5000 : g_skip_ms);
	}
	wr(g_ife_va + BUS_IRQ_CLEAR1, 1);
	wr(g_ife_va + BUS_IRQ_GLOBAL_CLEAR, 1);
	(void)cam_blk_put(g_csid_va, "CSID", CSID_RDI0_CTRL, 1, true);
	printf("vayu-camera: %s: rdi 0 resumed after %u ms of stream (packets so far %u)\n", s->name,
	    g_skip_ms > 5000 ? 5000 : g_skip_ms, rd(g_csid_va + CSID_CSI2_RX_PKTS));
	h = (struct cam_header *)g_frames;
	for (unsigned waited = 0; waited < g_frames_ms; ) {
		unsigned step = g_frames_ms - waited;

		if (step > 10) {
			step = 10;
		}
		IOSleep(step);
		waited += step;
		if ((rd(g_ife_va + BUS_IRQ_STATUS1) & 1u) != 0) {
			h->frames = 1;
			done_frame = true;
			printf("vayu-camera: write master 0 says its frame is done after %u ms\n", waited);
			break;
		}
	}
	if (!done_frame) {
		printf("vayu-camera: NO FRAME after %u ms\n", g_frames_ms);
	}
	show_paths("after the frame");
	(void)smmu_faults();

teardown:
	rx = g_csid_va != 0 ? rd(g_csid_va + CSID_CSI2_RX_PKTS) : 0;
	cam_stream_down(&st);
	cam_frame_summary(width, height, stride, cfg->name);
	printf("vayu-camera: step 4 done: frame %s, smmu faults %s, rx packets %u\n",
	    done_frame ? "done" : "NO FRAME", g_smmu_bad ? "SEEN" : "none", rx);
}

/* ---- step 1: the read-only survey -------------------------------------------------------------- */

static void
cam_show_pins(void)
{
	for (unsigned i = 0; i < CAM_PIN_COUNT; i++) {
		const struct cam_pin *p = &cam_pins[i];
		vm_offset_t page = cam_pin_page(p->pin);
		uint32_t cfg, io, function, drive;

		if (page == 0) {
			printf("vayu-camera: cannot map gpio%u (%s) at %#lx: the pin is not read\n",
			    p->pin, p->name, (unsigned long)p->pin);
			continue;
		}
		cfg = rd(page);
		io = rd(page + 4);
		function = (cfg >> TLMM_CFG_FUNC_SHFT) & TLMM_CFG_FUNC_MASK;
		drive = (cfg >> TLMM_CFG_DRIVE_SHFT) & TLMM_CFG_DRIVE_MASK;

		printf("vayu-camera: gpio%u (%s): cfg %#x: function %u%s, pull %u, %u mA, oe %u; "
		    "io %#x (in %u)\n", p->pin, p->name, cfg, function,
		    (function == 1 && p->fn1 != NULL) ? p->fn1 : "", cfg & TLMM_CFG_PULL_MASK,
		    (drive + 1) * 2, (cfg >> TLMM_CFG_OE_SHFT) & 1, io, io & TLMM_IO_IN);
	}
}

/* The command database's addresses, a read of the database only (no vote). */
static void
cam_show_cmd_db(void)
{
	static const char *const ids[] = {
		"ldoc1", "ldoc3", "smpa5", "smpc8", "bobc1", "mmcx.lvl", "mx.lvl",
	};

	for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
		uint32_t address = vayu_rpmh_address(ids[i]);

		if (address == 0) {
			printf("vayu-camera: cmd-db %s: no address\n", ids[i]);
		} else {
			printf("vayu-camera: cmd-db %s = %#x (enable vote at %#x)\n", ids[i], address,
			    address + 4);
		}
	}
}

/* ---- step 1: the PMIC regulator survey (read-only, from vayu_haptic.c) ------------------------- */

#define ARB_CORE_PHYS           0x0c440000UL    /* the version, and which peripheral each channel is */
#define ARB_CORE_SIZE           0x1100UL
#define ARB_CNFG_PHYS           0x0c40a000UL    /* which system may write through each channel (not read here) */
#define ARB_CNFG_SIZE           0x1000UL
#define ARB_OBSERVER_PHYS       0x0e600000UL    /* reads: 0x80 per channel for our system (the first) */
#define ARB_OBSERVER_SIZE       0x10000UL
#define ARB_SYSTEM              0               /* who we are to the arbiter: the DT's "qcom,ee" */

#define ARB_VERSION             0x000
#define ARB_VERSION_5           0x50000000u
#define ARB_VERSION_7           0x70000000u
#define ARB_FEATURES            0x004
#define ARB_CHANNEL(n)          (0x900 + 4 * (n))       /* [19:8] slave and peripheral */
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

#define SURVEY_MAX_LINES        160

struct peripheral {
	const char *    name;
	uint16_t        id;             /* slave << 8 | peripheral */
	uint16_t        channel;
	bool            found;
};

static vm_offset_t arb_core, arb_observer;

/* (the arbiter one transfer at a time with the buttons' driver) */
static void
lock(void)
{
	hakios_spmi_lock();
}

static void
unlock(void)
{
	hakios_spmi_unlock();
}

static const char *
wait_done(vm_offset_t channel)
{
	uint64_t start = mach_absolute_time(), interval;
	uint32_t status;

	nanoseconds_to_absolutetime(TRANSFER_TIMEOUT_US * (uint64_t)NSEC_PER_USEC, &interval);
	do {
		status = rd(channel + CHANNEL_STATUS);
	} while (!(status & STATUS_DONE) && mach_absolute_time() - start < interval);
	return !(status & STATUS_DONE) ? "no answer from the arbiter" : (status & STATUS_DENIED) ? "the arbiter refuses" :
	       (status & STATUS_FAILURE) ? "the transfer failed" : (status & STATUS_DROPPED) ? DROPPED : NULL;
}

static const char *spmi_read_once(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count);

/* A transfer the arbiter drops now and then is asked for again, twice at most. */
static const char *
spmi_read(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	const char *problem = NULL;

	for (int tries = 0; tries < 3; tries++) {
		if ((problem = spmi_read_once(p, reg, bytes, count)) == NULL || strcmp(problem, DROPPED) != 0) {
			break;
		}
	}
	return problem;
}

static const char *
spmi_read_once(const struct peripheral *p, uint8_t reg, uint8_t *bytes, uint32_t count)
{
	vm_offset_t channel = arb_observer + 0x10000UL * ARB_SYSTEM + 0x80UL * p->channel;
	const char *problem;
	uint32_t data[2];

	if (!p->found) {
		return "no channel";
	}
	lock();
	wr(channel + CHANNEL_COMMAND, COMMAND_READ | (uint32_t)reg << 4 | (count - 1));
	problem = wait_done(channel);
	data[0] = rd(channel + OBSERVER_DATA0);
	data[1] = count > 4 ? rd(channel + OBSERVER_DATA1) : 0;
	unlock();
	if (problem != NULL) {
		return problem;
	}
	for (uint32_t i = 0; i < count; i++) {
		bytes[i] = (uint8_t)(data[i / 4] >> (8 * (i % 4)));
	}
	return NULL;
}

/*
 * Every channel that is a PMIC peripheral (slave 0 or 4, peripheral 0x14..0xaf) is read where
 * the regulator drivers keep type/subtype (0x04), status1 (0x08), vset (0x40, little-endian
 * millivolts), mode (0x45) and en_ctl (0x46). Read-only, whoever owns the channel; at most
 * SURVEY_MAX_LINES lines.
 */
static void
cam_pmic_survey(void)
{
	uint32_t version, channels, lines = 0;

	if (arb_core == 0 || arb_observer == 0) {
		printf("vayu-camera: the PMIC arbiter cannot be mapped: no PMIC survey\n");
		return;
	}
	version = rd(arb_core + ARB_VERSION);
	printf("vayu-camera: PMIC arbiter version %#x\n", version);
	if (version < ARB_VERSION_5 || version >= ARB_VERSION_7) {
		printf("vayu-camera: the arbiter is not version 5: no PMIC survey\n");
		return;
	}
	channels = rd(arb_core + ARB_FEATURES) & 0x7ff;
	if (channels == 0 || channels > ARB_MAX_CHANNELS) {
		channels = ARB_MAX_CHANNELS;
	}

	for (uint32_t n = 0; n < channels && lines < SURVEY_MAX_LINES; n++) {
		uint32_t map = rd(arb_core + ARB_CHANNEL(n)), ppid, sid, per;
		struct peripheral p = { .name = "the survey", .found = true };
		uint8_t type[2], status1, vset[2], mode, en;
		const char *problem = NULL;

		if (map == 0) {
			continue;
		}
		ppid = (map >> 8) & 0xfff;
		sid = ppid >> 8;
		per = ppid & 0xff;
		if ((sid != 0 && sid != 4) || per < 0x14 || per > 0xaf) {
			continue;
		}
		p.id = (uint16_t)ppid;
		p.channel = (uint16_t)n;

		/* type and subtype, status1, vset (little-endian mV), mode, enable */
		problem = spmi_read(&p, 0x04, type, 2);
		if (problem == NULL) {
			problem = spmi_read(&p, 0x08, &status1, 1);
		}
		if (problem == NULL) {
			problem = spmi_read(&p, 0x40, vset, 2);
		}
		if (problem == NULL) {
			problem = spmi_read(&p, 0x45, &mode, 1);
		}
		if (problem == NULL) {
			problem = spmi_read(&p, 0x46, &en, 1);
		}
		if (problem != NULL) {
			printf("vayu-camera: pmic sid %u 0x%02x00: %s\n", sid, per, problem);
			lines++;
			continue;
		}
		printf("vayu-camera: pmic sid %u 0x%02x00: type %u sub %u status1 %u vset %u %u "
		    "(= %u mV) mode %u en %u\n", sid, per, type[0], type[1], status1,
		    vset[0], vset[1], (unsigned)(vset[0] | (vset[1] << 8)), mode, en);
		lines++;
	}
	if (lines == SURVEY_MAX_LINES) {
		printf("vayu-camera: pmic survey stops at %u lines\n", SURVEY_MAX_LINES);
	}
}

/* ---- step 1 ------------------------------------------------------------------------------------ */

/*
 * GCC and camcc, and camera_ahb's verdict: step 1's first part, and the only part of step 1 that
 * step 6 runs. camera_ahb decides whether camcc may be touched at all, so it is read first;
 * camera_xo is a GCC register and is safe either way. True when both are mapped and camcc may be
 * read and written.
 */
static bool
cam_gcc_camcc(void)
{
	uint32_t ahb, xo;

	gcc_va = ml_io_map(GCC_PHYS, GCC_SIZE);
	if (gcc_va == 0) {
		printf("vayu-camera: cannot map GCC at 0x100000: the clocks are not read\n");
		g_camcc_ok = false;
		return false;
	}
	ahb = rd(gcc_va + GCC_CAMERA_AHB_CBCR);
	xo = rd(gcc_va + GCC_CAMERA_XO_CBCR);
	printf("vayu-camera: gcc camera_ahb 0xb008 = %#x (%s), camera_xo 0xb044 = %#x (%s)\n",
	    ahb, cam_clock_state(ahb), xo, cam_clock_state(xo));
	g_camcc_ok = (ahb & GCC_CBCR_ENABLE) != 0 || (ahb & GCC_CBCR_OFF) == 0;
	if (!g_camcc_ok) {
		/* Definitely stopped: an AHB read of camcc could hang the CPU. */
		printf("vayu-camera: camera AHB clock off (0xb008 = %#x): camcc not read\n", ahb);
		return false;
	}
	camcc_va = ml_io_map(CAMCC_PHYS, CAMCC_SIZE);
	if (camcc_va == 0) {
		printf("vayu-camera: cannot map camcc at 0xad00000: it is not read\n");
		g_camcc_ok = false;
		return false;
	}
	return true;
}

static void
cam_step1(void)
{
	uint32_t gdsc, cmd, cfg, cbcr;

	printf("vayu-camera: step 1: a read-only look at the camera's clocks, pins, rails and PMICs\n");

	if (cam_gcc_camcc()) {
		gdsc = rd(camcc_va + CAMCC_TITAN_TOP_GDSC);
		cmd = rd(camcc_va + CAMCC_MCLK_CMD(1));
		cfg = rd(camcc_va + CAMCC_MCLK_CFG(1));
		cbcr = rd(camcc_va + CAMCC_MCLK_CBCR(1));

		printf("vayu-camera: camcc titan_top gdsc 0xc1bc = %#x (%s)\n", gdsc,
		    (gdsc & CAMCC_GDSCR_POWER_ON) ? "power on" : "POWER OFF");
		printf("vayu-camera: camcc mclk1 rcg cmd %#x cfg %#x (source %u, "
		    "divider %u, root %s), cbcr 0x503c = %#x (%s)\n", cmd, cfg,
		    (cfg & CAMCC_CFG_SRC_MASK) >> CAMCC_CFG_SRC_SHFT,
		    cfg & CAMCC_CFG_DIV_MASK, (cmd & CAMCC_CMD_ROOT_OFF) ? "off" : "on",
		    cbcr, cam_clock_state(cbcr));

		for (unsigned n = 0; n < 4; n++) {
			uint32_t c = CAMCC_MCLK_CMD(n), g = CAMCC_MCLK_CFG(n);
			uint32_t b = CAMCC_MCLK_CBCR(n);
			uint32_t v = rd(camcc_va + c), f = rd(camcc_va + g), r = rd(camcc_va + b);

			printf("vayu-camera: camcc mclk%u rcg cmd %#x cfg %#x "
			    "(source %u, divider %u, root %s), cbcr %#x = %#x (%s)\n", n, v, f,
			    (f & CAMCC_CFG_SRC_MASK) >> CAMCC_CFG_SRC_SHFT,
			    f & CAMCC_CFG_DIV_MASK, (v & CAMCC_CMD_ROOT_OFF) ? "off" : "on",
			    b, r, cam_clock_state(r));
		}
	}

	cam_show_pins();
	cam_show_cmd_db();

	arb_core = ml_io_map(ARB_CORE_PHYS, ARB_CORE_SIZE);
	arb_observer = ml_io_map(ARB_OBSERVER_PHYS, ARB_OBSERVER_SIZE);
	cam_pmic_survey();

	printf("vayu-camera: step 1 done, nothing written\n");
}

/* ---- steps 5 and 6: /dev/hakios-camera, its ring and its two frame sources --------------------- */

#define CAM_FAKE_RING           3
#define CAM_FAKE_IDLE_MS        1000
#define CAM_FAKE_FIRST_MS       15000
#define CAM_FAKE_STREAM_MS      3000
#define CAM_REAL_POLL_MS        2               /* step 6's poll of WM0's done bit */

/* DMA: the address WM0 will write at the next SOF (or keeps writing when none was free): no reader takes it */
enum { CAM_PLACE_FREE, CAM_PLACE_WRITING, CAM_PLACE_READY, CAM_PLACE_READING, CAM_PLACE_DMA };

/* what a frame hook produced, for the place it is marked READY with */
struct cam_frame_out {
	uint32_t        exposure_lines, gain, frame_lines;
	int             place;          /* the place the frame really went to (step 6: may differ from the one asked) */
};

/* what a frame hook returns: a frame, a quiet stop, a retry (a timeout), or a session failure */
enum { CAM_FRAME_STOP = 0, CAM_FRAME_DONE = 1, CAM_FRAME_RETRY = 2, CAM_FRAME_FAIL = -1 };

/*
 * One row per sensor and mode of the ABI, for both sources. 1 is the rear IMX582, 2 the front
 * S5K3T2; mode 0 is the usual one (step 4's and step 5's), mode 1 the vendor's full stills one
 * (step 6 only). cam_fake_sensors[] is step 5's synthetic source: its frame lengths are the
 * modes' shortest (1e9 / (1262 * 13190) = 60.08 frames a second rear, 1e9 / (830 * 10000) =
 * 120.48 front), the margins leave room for the sensor's own blanking, and gain_unity/gain_max are
 * the sensor's 1x and maximum register values. Those values are HYPOTHESES for the synthetic
 * source only.
 * cam_real_sensors[] is step 6's: mode 0's header describes the camera row's 4x frame (5048 lines
 * rear, 3968 front), whose line times are 13190 ns (15.02 fps) and 8375 ns (30.10 fps); the gain
 * is in the sensors' linear scale (Sony 0x100 = 1x, 0x400 = 4x; Samsung 0x20 = 1x, 0x80 = 4x), and
 * the margin is the row's own 48 lines. Mode 1's rows start with width/height (4000x3000 and
 * 2592x1940, the vendor's res1 blocks); cam_real_start() fills their line_ns and frame length from
 * the loaded vendor block (0x0340) and the mode table's fps, because those are the block's, not
 * ours. stream is the cam_streams[] row the source brings up, mode which of its modes.
 */
struct cam_abi_sensor {
	uint32_t        sensor;         /* the frame header's sensor number: 1 rear, 2 front */
	uint32_t        mode;           /* 0: the usual mode; 1: the full stills mode */
	const char      *name;
	uint32_t        width, height;
	uint32_t        bayer;
	uint32_t        black;
	uint32_t        line_ns;
	uint32_t        frame_lines_min;
	uint32_t        frame_lines_max;
	uint32_t        margin;
	uint32_t        gain_unity;
	uint32_t        gain_max;
	const struct cam_stream_cfg *stream;    /* step 6 only: the camera row to bring up */
};

static const struct cam_abi_sensor cam_fake_sensors[] = {
	{ 1, 0, "IMX582", 1920, 1080, 0, 64, 13190, 1262, 65535, 22, 0x100, 0x3c0, NULL },
	{ 2, 0, "S5K3T2", 1280, 720,  2, 64, 10000,  830, 65535,  8, 0x020, 0x200, NULL },
	/* the ultrawide, if vayu_cam_uw=1: the vendor's binned 1632x1224 (line 13.365 us, 1246 lines, ~60 fps) */
	{ 3, 0, "OV8856", 1632, 1224, 3, 64, 13365, 1246, 65535,  8, 0x100, 0x400, NULL },
	/* ... and its 8 MP stills mode: 3264x2448, line 13.430 us, 2482 lines, ~30 fps */
	{ 3, 1, "OV8856", 3264, 2448, 3, 64, 13430, 2482, 65535,  8, 0x100, 0x400, NULL },
};
#define CAM_FAKE_SENSOR_COUNT   (sizeof(cam_fake_sensors) / sizeof(cam_fake_sensors[0]))

#define CAM_REAL_SENSOR_BASE    6               /* the rows below: the rear's two, the front's two, the ultrawide's two */
#define CAM_REAL_SENSOR_ROWS    8               /* ... plus room for the rear's 4K and 48 MP rows (vayu_cam_mode=) */

static struct cam_abi_sensor cam_real_sensors[CAM_REAL_SENSOR_ROWS] = {
	/* the IMX582's res3 frame made 4x long: 4 * 1262 lines at 13190 ns; 0x0204 = 0x300 (Sony's 4x code) */
	{ 1, 0, "IMX582", 1920, 1080, 0, 64, 13190, 0x13b8, 0x13b8, 48, 0x100, 0x1000, &cam_streams[0] },    /* gain 1x..16x (module max 64x: sensorDriverData +0x150 = 64.0, INFERENCE) */
	/* the IMX582's res1: 4000x3000 at 30.03 fps; line_ns and the frame length are the vendor block's (filled at start) */
	{ 1, 1, "IMX582", 4000, 3000, 0, 64,     0,      0,      0, 48, 0x100, 0x1000, &cam_streams[0] },
	/* the S5K3T2's res2 frame made 4x long: 4 * 992 lines at 8375 ns; 0x0204 = 0x80 (4x of 0x20) */
	{ 2, 0, "S5K3T2", 1280, 720,  2, 64,  8375, 0x0f80, 0x0f80, 48, 0x020, 0x200, &cam_streams[1] },     /* gain 1x..16x (module max 16x: sensorDriverData +0x150 = 16.0, INFERENCE) */
	/* the S5K3T2's res1: 2592x1940 at 30.13 fps; line_ns and the frame length are the vendor block's (filled at start) */
	{ 2, 1, "S5K3T2", 2592, 1940, 2, 64,     0,      0,      0, 48, 0x020, 0x200, &cam_streams[1] },
	/*
	 * The ultrawide OV8856 (sensor 3, vayu_cam_uw=1), two modes, both from the vendor module's own
	 * blocks (fw/camera-ov8856.tab, tools/ov8856_tab.py): mode 0 is the binned 1632x1224 the vendor's
	 * init leaves the sensor in (HTS 1932, VTS 1246, ~60 fps at the 19.2 MHz PLL's line time), mode 1
	 * is res0, 3264x2448 RAW10 (VTS 2482, ~30 fps). BGGR (the module's colorFilterArrangement 0).
	 * The exposure and the gain are the mode block's (fixed_exposure): the header repeats what it wrote.
	 */
	{ 3, 0, "OV8856", 1632, 1224, 3, 64, 13365, 0x04de, 0x04de,  8, 0x100, 0x400, &cam_streams[2] },
	{ 3, 1, "OV8856", 3264, 2448, 3, 64, 13430, 0x09b2, 0x09b2,  8, 0x100, 0x400, &cam_streams[2] },
};
static unsigned cam_real_sensor_count = CAM_REAL_SENSOR_BASE;

/*
 * vayu_cam_mode=: the rear IMX582's remaining vendor blocks, as modes 2 (res2 3840x2160) and 3
 * (res0 8000x6000, the 48 MP full remosaic). Called once from vayu_camera_init(), before the thread
 * starts and so before the ring is sized (cam_fake_ring_alloc walks these rows) and before any
 * session; no register of the sensor is written here. Mode 1 (res1 4000x3000) is the base row's own
 * second mode, so vayu_cam_mode=1 only moves the start.
 *
 * The two blocks' rate is not written anywhere by this file: their block's 0x0340 gives the frame's
 * lines and cam_real_frame() measures the line time from the SOF spacing, because a module file that
 * does not say the rate is what these modes are. A table without the block makes the mode EINVAL at a
 * SENSOR write (cam_real_mode_available) and ends a session that started in it with the load's line.
 */
static void
cam_modes_enable(void)
{
	static const struct cam_mode extra[2] = {
		{ .name = "4k",       .block = "res2", .width = 3840, .height = 2160, .fps_milli = 0 },
		{ .name = "remosaic", .block = "res0", .width = 8000, .height = 6000, .fps_milli = 0 },
	};
	static const struct cam_abi_sensor rows[2] = {
		/* the same sensor, gain scale and margin as the rear's other rows; line_ns and the frame
		 * length are the vendor block's, filled in by cam_real_start() */
		{ 1, 2, "IMX582", 3840, 2160, 0, 64, 0, 0, 0, 48, 0x100, 0x1000, &cam_streams[0] },
		{ 1, 3, "IMX582", 8000, 6000, 0, 64, 0, 0, 0, 48, 0x100, 0x1000, &cam_streams[0] },
	};
	uint32_t entries = 0;
	unsigned want;

	if (g_cam_mode == 0) {
		return;
	}
	/*
	 * What the image's fw/camera-imx582.tab really carries decides the starting mode, in the order
	 * res2 (4K), res0 (48 MP) and res1 (12 MP): the table is the host's tools/camtab.py's work and an
	 * older one has only the base pair, so a run asking for 4K must start in the best mode the image
	 * can bring up -- 12 MP -- and not fall back to 1080p. Nothing is written here: the file is read.
	 */
	if (!cam_tab_has_block(cam_streams[0].name, cam_streams[0].tab, "res1", &entries)) {
		printf("vayu-camera: vayu_cam_mode=%u: step 6 starts the rear IMX582 in mode 0 (res3 "
		    "1920x1080): its res1 4000x3000 block is not in this image's fw/%s\n", g_cam_mode,
		    cam_streams[0].tab);
		g_cam_mode = 0;
		return;
	}
	want = g_cam_mode == 2 || g_cam_mode == 3 ? 1 : 0;
	if (want == 1 && !cam_tab_has_block(cam_streams[0].name, cam_streams[0].tab, "res2", &entries)) {
		printf("vayu-camera: vayu_cam_mode=%u: step 6 starts the rear IMX582 in mode 1 (res1 "
		    "4000x3000, 12 MP): the 4K res2 block it asked for is not in this image's fw/%s\n",
		    g_cam_mode, cam_streams[0].tab);
		g_cam_mode = 1;
		want = 0;
	}
	if (g_cam_mode == 3 && !cam_tab_has_block(cam_streams[0].name, cam_streams[0].tab, "res0", &entries)) {
		printf("vayu-camera: vayu_cam_mode=3: step 6 starts the rear IMX582 in mode 2 (res2 "
		    "3840x2160, 4K): the 48 MP res0 block is not in this image's fw/%s\n",
		    cam_streams[0].tab);
		g_cam_mode = 2;
	}
	if (want == 0) {
		if (g_cam_mode == 1) {
			printf("vayu-camera: vayu_cam_mode=1: step 6 starts the rear IMX582 in mode 1 (res1 "
			    "4000x3000, 12 MP); the 4K and 48 MP blocks are not used by this run\n");
		} else {
			printf("vayu-camera: vayu_cam_mode=%u: step 6 starts the rear IMX582 in mode 1 (res1 "
			    "4000x3000, 12 MP): the blocks above it are not in this image's fw/%s\n",
			    g_cam_mode, cam_streams[0].tab);
		}
		return;
	}
	for (unsigned i = 0; i < want; i++) {
		cam_streams[0].modes[2 + i] = extra[i];
		cam_real_sensors[cam_real_sensor_count++] = rows[i];
	}
	cam_streams[0].mode_count = 2 + want;
	printf("vayu-camera: vayu_cam_mode=%u: the rear IMX582 has %u modes; it starts in mode %u (%s, %ux%u, "
	    "fw/%s's \"%s\"); the ring grows to 3 x %u bytes, SMMU-mapped page by page\n", g_cam_mode,
	    cam_streams[0].mode_count, g_cam_mode, cam_streams[0].modes[g_cam_mode].name,
	    cam_streams[0].modes[g_cam_mode].width, cam_streams[0].modes[g_cam_mode].height, cam_streams[0].tab,
	    cam_streams[0].modes[g_cam_mode].block,
	    RAW10_STRIDE(cam_streams[0].modes[g_cam_mode].width) * cam_streams[0].modes[g_cam_mode].height);
}

/*
 * cam30: vayu_camera_fps=N (15..60; 0/absent = the rows as they are: 4x frames, 15.02 rear / 30.10 front).
 * Only 0x0340's frame length changes: the mode's line time, pixel clock, MIPI rate and the IFE's work per
 * frame stay; the extra lines of the 4x frame are vertical blanking. frame = ceil(1e9 / (N * line_ns)),
 * kept within [the mode's own frame (4x / 4), the row's 4x]; the exposure ceiling follows (frame - 48),
 * the header's frame_lines_min/max say so, and mediaserverd's AE adds gain for the shorter exposure.
 * Rear at 30: 2528 lines (29.99 fps, longest exposure 32.7 ms instead of 66.0); front at 30: 3980 > 3968,
 * so it stays at 3968 (30.10 fps).
 * Mode 1's rows (line_ns 0 here: cam_real_start() fills them from the vendor block) are left alone:
 * fps= does not touch their 0x0340; their 0x0202/0x0204 get the usual mode's exposure and gain in
 * their own line time (cam_still_ae), so the first stills frame is exposed.
 */
static uint32_t g_cam_fps;              /* vayu_camera_fps */

static void
cam_fps_apply(void)
{
	if (g_cam_fps == 0) {
		return;
	}
	if (g_cam_fps < 15 || g_cam_fps > 60) {
		printf("vayu-camera: cam30: vayu_camera_fps=%u is not 15..60: the 4x frames stay\n", g_cam_fps);
		g_cam_fps = 0;
		return;
	}
	for (unsigned i = 0; i < cam_real_sensor_count; i++) {
		struct cam_abi_sensor *s = &cam_real_sensors[i];
		struct cam_stream_cfg *cfg = (struct cam_stream_cfg *)s->stream;
		uint32_t longest, shortest, frame;
		uint64_t want;

		if (s->mode != 0 || cfg == NULL || s->line_ns == 0) {
			continue;
		}
		if (cfg->ae_frame_lines == 0) {
			continue;               /* (the ultrawide: its mode block's frame length is the block's own) */
		}
		longest = cfg->ae_frame_lines;
		shortest = longest / 4;
		want = (NSEC_PER_SEC + (uint64_t)g_cam_fps * s->line_ns - 1) / ((uint64_t)g_cam_fps * s->line_ns);
		frame = want < shortest ? shortest : want > longest ? longest : (uint32_t)want;
		cfg->ae_frame_lines = (uint16_t)frame;
		cfg->ae_lines = (uint16_t)(frame - 48);
		s->frame_lines_min = frame;
		s->frame_lines_max = frame;
		printf("vayu-camera: cam30: %s: frame %u lines (was %u), exposure up to %u lines, %u.%02u fps at %u ns a line\n",
		    s->name, frame, longest, frame - 48, (uint32_t)(NSEC_PER_SEC / ((uint64_t)frame * s->line_ns)),
		    (uint32_t)((100 * NSEC_PER_SEC / ((uint64_t)frame * s->line_ns)) % 100), s->line_ns);
	}
}

/*
 * The frame source: step 5's synthetic chart or step 6's real sensor. The node, the ring, the
 * reads, the writes and the session loop around these hooks are one piece of code.
 * start() brings the source up and prints its own start line; frame() produces one frame into the
 * place (already WRITING) and returns one of CAM_FRAME_*; stop() tears the source down.
 */
struct cam_source {
	const char      *step;          /* "step 5" / "step 6" in the session lines */
	bool            fixed_exposure; /* step 6: EXPOSURE goes to cam_real_ae(), not to the synthetic exposure model */
	const struct cam_abi_sensor *(*find)(uint32_t sensor, uint32_t mode);
	bool            (*start)(const struct cam_abi_sensor *s, uint32_t lines, uint32_t gain,
	                    uint32_t frame_lines);
	int             (*frame)(const struct cam_abi_sensor *s, int place, struct cam_frame_out *out);
	void            (*stop)(void);
};

static const struct cam_source *cam_fake_source;

/* the bars' linear reflectance, R, G, B in thousandths (the reference's chart) */
static const uint16_t cam_fake_bars[8][3] = {
	{ 900, 900, 900 }, { 730, 550, 300 }, { 600, 50, 50 }, { 750, 650, 50 },
	{ 80, 450, 100 }, { 50, 500, 600 }, { 50, 100, 550 }, { 180, 180, 180 },
};

static LCK_GRP_DECLARE(cam_fake_lck_grp, "vayu-camera");
static LCK_MTX_DECLARE(cam_fake_lock, &cam_fake_lck_grp);
static struct {
	uint8_t         state;
	uint64_t        sequence, time;
	uint32_t        exposure_lines, gain, frame_lines;
} cam_fake_place[CAM_FAKE_RING];
static const struct cam_abi_sensor *cam_fake_now;
static volatile bool cam_fake_open, cam_fake_streaming, cam_fake_wanted;
static volatile bool cam_fake_broken;
static bool cam_fake_failed;                    /* this session failed: its reads get EIO */
static const char *cam_fake_failed_why = "a fault";   /* the failed session's reason, for its line */
static bool cam_fake_exposure_said;             /* step 6's "ignored" line, once per session */
static uint32_t cam_fake_failures;              /* failed sessions: the second ends the node */
static uint32_t cam_fake_opens, cam_fake_readers, cam_fake_generation;
static uint64_t cam_fake_last_read, cam_fake_frames_done, cam_fake_frames_given, cam_fake_reads;
static uint64_t cam_fake_given_sequence;
static struct { uint32_t lines, gain, frame_lines; bool pending; } cam_fake_ask;
static struct { uint32_t lines, gain, frame_lines; uint64_t from; } cam_fake_at, cam_fake_next;
/*
 * A sensor command's request, encoded in one word so the session thread and the server cannot see
 * half of it: 0 none, else sensor | mode << 8 (sensor 1 or 2, mode 0 or 1).
 */
#define CAM_SWITCH(sensor, mode)        ((uint32_t)(sensor) | ((uint32_t)(mode) << 8))
#define CAM_SWITCH_SENSOR(value)        ((value) & 0xffu)
#define CAM_SWITCH_MODE(value)          ((value) >> 8)
static volatile uint32_t cam_fake_switch_to;    /* the sensor+mode a write asked for, 0 none */

static uint64_t
cam_fake_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_MSEC;
}

/*
 * Step 5's synthetic source has one mode per sensor: mode 0's row answers whatever mode was asked
 * (the ABI's b is only meaningful for step 6's real sensors).
 */
static const struct cam_abi_sensor *
cam_fake_find(uint32_t sensor, uint32_t mode)
{
	(void)mode;
	if (sensor == 3 && !g_uw) {
		return NULL;            /* (the ultrawide exists only with vayu_cam_uw=1) */
	}
	for (unsigned i = 0; i < CAM_FAKE_SENSOR_COUNT; i++) {
		if (cam_fake_sensors[i].sensor == sensor) {
			return &cam_fake_sensors[i];
		}
	}
	return NULL;
}

/* exposure_lines, gain, frame_lines within what the sensor takes (0: the shortest that holds the exposure) */
static void
cam_fake_limits(const struct cam_abi_sensor *s, uint32_t *lines, uint32_t *gain, uint32_t *frame_lines)
{
	uint32_t shortest = s->frame_lines_min, longest = s->frame_lines_max, margin = s->margin;

	*gain = *gain < s->gain_unity ? s->gain_unity : *gain > s->gain_max ? s->gain_max : *gain;
	*lines = *lines < 4 ? 4 : *lines > longest - margin ? longest - margin : *lines;
	if (*frame_lines == 0) {
		*frame_lines = *lines + margin > shortest ? *lines + margin : shortest;
	}
	*frame_lines = *frame_lines < shortest ? shortest : *frame_lines > longest ? longest : *frame_lines;
	if (*lines > *frame_lines - margin) {
		*lines = *frame_lines - margin;
	}
}

/*
 * The ring: three places in one piece of kernel memory, page by page (kmem_alloc, not
 * kmem_alloc_contig: the SMMU's tables map every 4 KB page through kvtophys(), so the pages need
 * not be physically contiguous). The largest mode's frame sets the place's size, so a switch
 * between the sensors or the modes needs no new memory; the ring stays for the rest of the run
 * (nothing of it is handed to the loader). Step 5 sizes it from its synthetic table, step 6 from
 * the real one, whose mode 1 rows make the IMX582's 4000x3000 frame (5008 * 3000 = 15,024,000
 * bytes, 15,000,000 before the line's 16-byte rounding) the largest.
 */
static bool
cam_fake_ring_alloc(const struct cam_abi_sensor *rows, unsigned count, const char *step)
{
	uint32_t largest = 0;

	for (unsigned i = 0; i < count; i++) {
		uint32_t bytes = RAW10_STRIDE(rows[i].width) * rows[i].height;

		largest = bytes > largest ? bytes : largest;
	}
	cam_fake_place_bytes = round_page(largest);
	cam_fake_ring_bytes = (uint64_t)CAM_FAKE_RING * cam_fake_place_bytes;
	if (kmem_alloc(kernel_map, &cam_fake_ring, cam_fake_ring_bytes,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("vayu-camera: %s: no memory for %u frames (%llu KB)\n", step, CAM_FAKE_RING,
		    (unsigned long long)(cam_fake_ring_bytes >> 10));
		cam_fake_ring = 0;
		cam_fake_ring_bytes = 0;
		return false;
	}
	for (vm_offset_t line = cam_fake_ring; line < cam_fake_ring + cam_fake_ring_bytes; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	printf("vayu-camera: %s: %llu KB of memory for %u frames\n", step,
	    (unsigned long long)(cam_fake_ring_bytes >> 10), CAM_FAKE_RING);
	return true;
}

/* the sensor+mode selection, its first exposure: a room's, until the program asks for its own */
static bool
cam_fake_select_locked(uint32_t sensor, uint32_t mode)
{
	const struct cam_abi_sensor *s = cam_fake_source->find(sensor, mode);

	if (s == NULL) {
		return false;
	}
	cam_fake_now = s;
	/* (mode 1's frame length is the vendor block's, known only once its session has loaded it) */
	cam_fake_ask.lines = s->frame_lines_min > s->margin ? s->frame_lines_min - s->margin : 0;
	cam_fake_ask.gain = s->gain_unity;
	cam_fake_ask.frame_lines = 0;
	cam_fake_ask.pending = false;
	return true;
}

static bool
cam_fake_select(uint32_t sensor, uint32_t mode)
{
	bool ok;

	lck_mtx_lock(&cam_fake_lock);
	ok = cam_fake_select_locked(sensor, mode);
	lck_mtx_unlock(&cam_fake_lock);
	return ok;
}

/* one line of the chart, RAW10: `ramp' the grey ramp's, else the bars'; `odd' the second line of the cells */
static void
cam_fake_line(uint8_t *out, uint32_t width, bool odd, bool ramp, uint64_t light, const struct cam_abi_sensor *s)
{
	static const int red[4] = { 0, 1, 2, 3 }, blue[4] = { 3, 2, 1, 0 };
	int r = red[s->bayer & 3], b = blue[s->bayer & 3];
	uint32_t v[4];

	for (uint32_t x = 0; x < width; x += 4) {
		for (int i = 0; i < 4; i++) {
			uint32_t px = x + (uint32_t)i, site = (odd ? 2u : 0u) + (px & 1);
			uint32_t c = site == (uint32_t)r ? 0 : site == (uint32_t)b ? 2 : 1;
			uint64_t refl = ramp ? (uint64_t)px * 1000 / width : cam_fake_bars[px * 8 / width][c];
			/* (2/15 of a 10-bit step per thousandth of reflectance and line at 1x, and the black level) */
			uint64_t level = s->black + refl * light * 2 / 15000;

			v[i] = level > 1023 ? 1023 : (uint32_t)level;
		}
		uint8_t *g = out + (x / 4) * 5;

		g[0] = (uint8_t)(v[0] >> 2);
		g[1] = (uint8_t)(v[1] >> 2);
		g[2] = (uint8_t)(v[2] >> 2);
		g[3] = (uint8_t)(v[3] >> 2);
		g[4] = (uint8_t)((v[0] & 3) | (v[1] & 3) << 2 | (v[2] & 3) << 4 | (v[3] & 3) << 6);
	}
}

/* place p filled with the chart as an exposure of `lines' at `gain' shows it */
static void
cam_fake_fill(int p, const struct cam_abi_sensor *s, uint32_t lines, uint32_t gain)
{
	uint8_t *at = (uint8_t *)(cam_fake_ring + (uint64_t)p * cam_fake_place_bytes);
	uint32_t width = s->width, height = s->height, stride = RAW10_STRIDE(width), ramp_from = height * 3 / 4 & ~1u;
	uint64_t light = (uint64_t)lines * gain / s->gain_unity;

	cam_fake_line(at, width, false, false, light, s);
	cam_fake_line(at + stride, width, true, false, light, s);
	cam_fake_line(at + (uint64_t)ramp_from * stride, width, false, true, light, s);
	cam_fake_line(at + (uint64_t)(ramp_from + 1) * stride, width, true, true, light, s);
	for (uint32_t y = 2; y < height; y++) {
		if (y != ramp_from && y != ramp_from + 1) {
			memcpy(at + (uint64_t)y * stride, at + (uint64_t)((y & 1) + (y >= ramp_from ? ramp_from : 0)) * stride, stride);
		}
	}
}

/* ---- step 5: the synthetic source --------------------------------------------------------------- */

/* the exposure each place was last drawn at (the chart is only redrawn when it changes) */
static uint32_t cam_fake_filled_lines[CAM_FAKE_RING], cam_fake_filled_gain[CAM_FAKE_RING];

static bool
cam_fake_start(const struct cam_abi_sensor *s, uint32_t lines, uint32_t gain, uint32_t frame_lines)
{
	for (int i = 0; i < CAM_FAKE_RING; i++) {
		cam_fake_filled_lines[i] = 0;
		cam_fake_filled_gain[i] = 0;
	}
	printf("vayu-camera: step 5: session started on sensor %u (%s): %ux%u RAW10, %u fps, exposure %u lines, "
	    "gain %#x, frame %u lines\n", s->sensor, s->name, s->width, s->height, g_fake_fps, lines, gain,
	    frame_lines);
	return true;
}

/* the chart for this place, if its exposure changed; the session loop marks it READY */
static int
cam_fake_frame(const struct cam_abi_sensor *s, int p, struct cam_frame_out *out)
{
	if (cam_fake_filled_lines[p] != out->exposure_lines || cam_fake_filled_gain[p] != out->gain) {
		cam_fake_fill(p, s, out->exposure_lines, out->gain);
		cam_fake_filled_lines[p] = out->exposure_lines;
		cam_fake_filled_gain[p] = out->gain;
	}
	return CAM_FRAME_DONE;
}

static void
cam_fake_stop(void)
{
}

static const struct cam_source cam_fake_synthetic = {
	.step = "step 5",
	.fixed_exposure = false,
	.find = cam_fake_find,
	.start = cam_fake_start,
	.frame = cam_fake_frame,
	.stop = cam_fake_stop,
};

/* ---- step 6: the real source -------------------------------------------------------------------- */

static struct cam_stream_state cam_real_stream;
static uint32_t g_fast_still;            /* vayu_cam_fast_still=1: warm same-sensor mode switch */
static uint32_t g_cam_session_fix;       /* f38 (vayu_cam_session_fix=1): post-start idle reset + ioctl heartbeat */
static uint32_t g_cam_ddr_hold;          /* f38 (vayu_cam_ddr_hold=1): hold DDR/L3/CPU during active camera session */
static uint32_t g_cam_idle_ms;           /* f38 (vayu_cam_idle_ms=N): idle timeout ms (default 3000 when session_fix=1) */
static uint32_t g_cam_switch_ms;         /* f38 (vayu_cam_switch_ms=N): ioctl switch timeout ms (default 8000 when session_fix=1) */

static inline uint32_t
cam_effective_idle_ms(void)
{
	if (g_cam_idle_ms != 0) {
		return g_cam_idle_ms;
	}
	return g_cam_session_fix != 0 ? 3000u : CAM_FAKE_IDLE_MS;
}

static inline void
cam_touch_last_read_locked(void)
{
	uint64_t now = cam_fake_ms();
	if (now > cam_fake_last_read) {
		cam_fake_last_read = now;
	}
}
static bool cam_real_warm;
static uint64_t cam_real_frame_ns;
static uint32_t cam_real_timeout_ms, cam_real_timeouts;
/*
 * The vendor block's own frame length of the session (0 in mode 0), the floor a long exposure may not
 * go below, and the probe a vayu_cam_mode block's line time comes from: the SOF spacing, averaged
 * over CAM_FRAME_PROBE_SOF samples and only then believed (one run's line time, to the header, the
 * exposure ceiling and the timeout).
 */
#define CAM_FRAME_PROBE_SOFS     4
#define CAM_FRAME_MS_UNKNOWN     200     /* before the probe: a frame's wait, at least 5 frames a second */
static uint32_t cam_real_frame_own;
static struct { uint64_t last_sof, sum; uint32_t samples; bool have; } cam_real_probe;
#define CAM_RDI0_SOF            (1u << 27)      /* IFE irq status 0: RDI 0's start of frame (hakios.camera.c RDI0_SOF; seen as 0x8000220) */
static int cam_real_writing, cam_real_next;     /* the place the frame in flight goes to / the one given for the next */
static uint32_t cam_real_late;                  /* SOFs with no address waiting */
/*
 * cam30 timing, per window of 100 frames (printed with the every-100 line, then reset): SOFs seen by
 * the poll, their spacing (min/avg/max, us), gaps longer than 1.5 nominal frames (a SOF the 1-2 ms poll
 * missed, or the sensor slower), SOF -> WM0 done (the frame's readout), done -> the next frame() call
 * (the session loop's own time: reads, AE/AF I2C, cache maintenance), and frames given to readers.
 */
static struct {
	uint64_t t0, last_sof, last_done, sum, done_sum, idle_sum;
	uint32_t sofs, gaps, min, max, done_max, idle_max, n, done_n;
	uint64_t given0;
} cam_real_tm;

static uint64_t
cam_real_us(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / NSEC_PER_USEC;
}
/*
 * AE (the maintainers' ruling 2026-10-25: 0x0202 / 0x0204 / 0x0340): the ISP in mediaserverd asks for an exposure in lines and a
 * LINEAR gain (gain_unity = 1x); the session thread writes it between frames. The frame length is
 * the mode's own -- 4x in mode 0, the vendor block's in the other modes -- and AE writes 0x0340 only
 * where vayu_cam_mode= opened the long exposure of cam_real_long() (a stills session's c).
 */
static struct { uint32_t lines, gain, frame_lines; bool pending; } cam_real_ask;
static uint32_t cam_real_ae_writes;
static void cam_af_up(void);
static void cam_af_frame(const struct cam_abi_sensor *s, vm_offset_t frame);

static const struct cam_abi_sensor *
cam_real_find(uint32_t sensor, uint32_t mode)
{
	if (sensor == 3 && !g_uw) {
		return NULL;            /* (the ultrawide exists only with vayu_cam_uw=1) */
	}
	for (unsigned i = 0; i < cam_real_sensor_count; i++) {
		if (cam_real_sensors[i].sensor == sensor && cam_real_sensors[i].mode == mode) {
			return &cam_real_sensors[i];
		}
	}
	return NULL;
}

/*
 * Whether the image's vendor table can bring this sensor and mode up: the mode's block must be
 * there. The SENSOR write asks before it sets a switch, so a mode the table does not carry never
 * stops the session that is running (the preview); it becomes EINVAL and the userland takes the
 * photograph from the preview's frames, as it did before the stills mode existed.
 */
static bool
cam_real_mode_available(const struct cam_abi_sensor *want, uint32_t *entries)
{
	const struct cam_stream_cfg *cfg = want->stream;

	if (cfg == NULL || want->mode >= cfg->mode_count) {
		return false;
	}
	return cam_tab_has_block(cfg->name, cfg->tab, cfg->modes[want->mode].block, entries);
}

/*
 * The mode a high-resolution request is really served in. vayu_cam_mode= makes the rear IMX582's
 * 4K (mode 2) and 48 MP (mode 3) rows exist, but fw/camera-imx582.tab is the vendor module's own
 * list, and a table built without res2/res0 carries no block for them. Rather than leave the
 * photograph to the preview -- the i16-f4-cam4k run asked for 4K, found no "res2" block, and the
 * picture came out of 1920x1080 frames -- the request walks down the modes this table can really
 * bring up: 4K to the 12 MP res1 (mode 1) first, then the preview. Each step down is one line
 * (cam_tab_has_block's own line names the block that is missing), and the session then starts in
 * the mode returned; the header of every frame carries that mode and its size, so the userland
 * never has to guess what it got.
 */
static uint32_t
cam_mode_pick(uint32_t sensor, uint32_t want, bool want_known_bad)
{
	uint32_t start = want;

	if (want_known_bad) {
		if (want == 0) {
			return want;    /* (nothing below the preview) */
		}
		start = want - 1;       /* (its own line about the missing block is already written) */
	}
	for (uint32_t mode = start;; mode--) {
		const struct cam_abi_sensor *row = cam_real_find(sensor, mode);

		if (row != NULL && cam_real_mode_available(row, NULL)) {
			if (mode != want) {
				printf("vayu-camera: %s: sensor %u mode %u is not in this image's table: the "
				    "still is taken in mode %u (%ux%u, fw/%s's \"%s\")\n",
				    cam_fake_source->step, sensor, want, mode, row->width, row->height,
				    row->stream->tab, row->stream->modes[mode].block);
			}
			return mode;
		}
		if (mode == 0) {
			printf("vayu-camera: %s: sensor %u: no mode of it is in this image's table\n",
			    cam_fake_source->step, sensor);
			return want;    /* (the switch itself says how it ends) */
		}
	}
}

/*
 * The linear ABI gain a 0x0204 code means: Sony's code is 1024 - 1024 / gain (0 is 1x), so
 * gain = 1024 * gain_unity / (1024 - code); Samsung's is linear with 0x20 = 1x, so the code is
 * already in gain_unity's units. Clamped to the row's unity and maximum.
 */
static uint32_t
cam_real_gain_from_code(const struct cam_stream_cfg *cfg, const struct cam_abi_sensor *s, uint32_t code)
{
	uint32_t gain;

	if (cfg == &cam_streams[0]) {
		if (code >= 1024) {
			return s->gain_unity;
		}
		gain = (uint32_t)(((uint64_t)1024 * s->gain_unity) / (1024 - code));
	} else {
		gain = code;
	}
	if (gain < s->gain_unity) {
		return s->gain_unity;
	}
	return gain > s->gain_max ? s->gain_max : gain;
}

/* The 0x0204 code a linear gain takes (the inverse of cam_real_gain_from_code()): Sony's 1024 -
 * 1024 * gain_unity / gain (0 is 1x), Samsung's linear code. */
static uint32_t
cam_real_gain_code(const struct cam_stream_cfg *cfg, const struct cam_abi_sensor *s, uint32_t gain)
{
	return cfg == &cam_streams[0] ? 1024u - (1024u * s->gain_unity) / gain : gain;
}

static bool
cam_real_start(const struct cam_abi_sensor *s, uint32_t lines, uint32_t gain, uint32_t frame_lines)
{
	const struct cam_stream_cfg *cfg = s->stream;
	const struct cam_mode *mode;
	/*
	 * Mode 1's line time and frame length are the vendor block's: they are filled into its row
	 * (the table is ours and mutable; find() hands it out const because step 5's is const).
	 */
	struct cam_abi_sensor *row = (struct cam_abi_sensor *)s;
	uint16_t vendor_frame_lines = 0, vendor_exposure = 0, vendor_gain = 0;
	uint32_t most;
	bool full, warm;

	(void)lines;
	(void)gain;
	(void)frame_lines;
	warm = cam_real_warm && cam_real_stream.cfg == cfg;
	cam_real_warm = false;
	if (!warm) {
		memset(&cam_real_stream, 0, sizeof(cam_real_stream));
	}
	cam_real_timeouts = 0;
	/*
	 * The session's own SMMU verdict: a previous session's fault must not damn this one. The
	 * hardware status registers are still read as they are (smmu_faults() asks them each frame).
	 */
	g_smmu_bad = false;
	g_smmu_said = false;
	if (cfg == NULL || s->mode >= cfg->mode_count || cam_fake_ring == 0 || cam_fake_ring_bytes == 0) {
		printf("vayu-camera: step 6: sensor %u mode %u has no camera row or the ring is not there\n",
		    s->sensor, s->mode);
		return false;
	}
	mode = &cfg->modes[s->mode];
	full = s->mode != 0;
	cam_real_frame_own = 0;
	/*
	 * A stills session starts from the usual mode's last exposure and gain (the AE's), not from the
	 * vendor block's 11-line 0x0202: cam_stream_up() writes them, in the stills mode's line time,
	 * before the on block. The usual mode's line time is the usual row's of this sensor; before any
	 * usual session the camera row's own values stand in.
	 */
	cam_still_ae.written = false;
	if (full) {
		uint32_t line_ns0 = 0;

		for (unsigned i = 0; i < cam_real_sensor_count; i++) {
			if (cam_real_sensors[i].sensor == s->sensor && cam_real_sensors[i].mode == 0) {
				line_ns0 = cam_real_sensors[i].line_ns;
			}
		}
		cam_still_ae.lines = cam_real_usual_lines != 0 ? cam_real_usual_lines : cfg->ae_lines;
		cam_still_ae.line_ns = line_ns0;
		cam_still_ae.gain = cam_real_usual_gain != 0 ? cam_real_usual_gain : 4u * s->gain_unity;
		cam_still_ae.gain_code = cam_real_gain_code(cfg, s, cam_still_ae.gain);
		cam_still_ae.margin = s->margin;
	}
	if (!cam_stream_up(cfg, mode, cam_fake_ring, "step 6", &cam_real_stream, warm)) {
		printf("vayu-camera: step 6: session on sensor %u (%s) mode %u: the bring-up failed: the session ends\n",
		    s->sensor, s->name, s->mode);
		return false;
	}
	/*
	 * Mode 1: the vendor block just written set the sensor's own frame length. Its 0x0340 gives the
	 * header its frame lines (IMX582: 1-byte writes at 0x0340 high and 0x0341 low; S5K3T2: one
	 * 2-byte write at 0x0340) and line_ns = 1e9 / (fps * frame_lines). The exposure and gain are the
	 * ones cam_stream_up() wrote (the usual mode's, in this line time); a block with no 0x0340 keeps
	 * the vendor's own 0x0202/0x0204, as before.
	 */
	if (full) {
		if (!cam_tab_reg16(&cam_tab[CAM_TAB_MODE], 0x0340, &vendor_frame_lines) ||
		    vendor_frame_lines == 0) {
			printf("vayu-camera: step 6: %s mode %u: the vendor block has no 0x0340 frame length: "
			    "the session ends\n", s->name, s->mode);
			return false;
		}
		row->frame_lines_min = vendor_frame_lines;
		row->frame_lines_max = vendor_frame_lines;
		cam_real_frame_own = vendor_frame_lines;
		if (mode->fps_milli != 0) {
			row->line_ns = (uint32_t)(1000000000000ull /
			    ((uint64_t)mode->fps_milli * vendor_frame_lines));
		} else {
			/* the block's rate is its own: cam_real_frame() measures the line time from the SOFs */
			row->line_ns = 0;
		}
		most = vendor_frame_lines > row->margin ? vendor_frame_lines - row->margin : vendor_frame_lines;
		if (cam_still_ae.written) {
			if (mode->fps_milli != 0) {
				cam_real_lines = (uint32_t)(((uint64_t)cam_still_ae.lines * cam_still_ae.line_ns +
				    row->line_ns / 2) / row->line_ns);
				cam_real_lines = cam_real_lines < 4 ? 4 : cam_real_lines > most ? most : cam_real_lines;
				printf("vayu-camera: step 6: %s mode 1: the first frame is exposed with the usual "
				    "mode's %u lines at %u ns (%u lines at %u ns a line), gain %#x (code %#x), "
				    "not the vendor block's own 11 lines\n", s->name, cam_still_ae.lines,
				    cam_still_ae.line_ns, cam_real_lines, row->line_ns, cam_still_ae.gain,
				    cam_still_ae.gain_code);
			} else {
				/* cam_stream_up() wrote the longest the block's frame takes (frame less the margin) */
				cam_real_lines = most;
				printf("vayu-camera: step 6: %s mode %u: the first frame is exposed with the block's "
				    "%u-line frame less the margin (%u lines), gain %#x (code %#x); its line time "
				    "comes from the next SOFs\n", s->name, s->mode, vendor_frame_lines,
				    cam_real_lines, cam_still_ae.gain, cam_still_ae.gain_code);
			}
			cam_real_gain = cam_still_ae.gain;
			printf("vayu-camera: step 6: %s mode 1: the first frame is exposed with the usual mode's "
			    "%u lines at %u ns (%u lines at %u ns a line), gain %#x (code %#x), not the vendor "
			    "block's own 11 lines\n", s->name, cam_still_ae.lines, cam_still_ae.line_ns,
			    cam_real_lines, row->line_ns, cam_real_gain, cam_still_ae.gain_code);
		} else if (cfg->fixed_exposure && cam_ov_written) {
			/*
			 * vayu_cam_uw_fix=1: the stills block's frame length is the block's (the 0x0340 read
			 * above), but the exposure in it is the fix's (0x3500..0x3502 and 0x3508/0x3509,
			 * written by cam_stream_up()): the block's own 0x3501 is not what the sensor has.
			 */
			cam_real_lines = cam_real_lines > most ? most : cam_real_lines;
			printf("vayu-camera: step 6: %s mode 1: the fix's exposure stands: %u lines of the "
			    "block's %u, gain %#x (unity %#x)\n", s->name, cam_real_lines,
			    row->frame_lines_min, cam_real_gain, s->gain_unity);
		} else {
			/* the session's first exposure is the vendor block's 0x0202 (mode block first, then init) */
			cam_real_lines = most;
			if ((cam_tab_reg16(&cam_tab[CAM_TAB_MODE], 0x0202, &vendor_exposure) ||
			    cam_tab_reg16(&cam_tab[CAM_TAB_INIT], 0x0202, &vendor_exposure)) && vendor_exposure != 0) {
				cam_real_lines = vendor_exposure > most ? most : vendor_exposure;
			}
			cam_real_gain = (cam_tab_reg16(&cam_tab[CAM_TAB_MODE], 0x0204, &vendor_gain) ||
			    cam_tab_reg16(&cam_tab[CAM_TAB_INIT], 0x0204, &vendor_gain)) && vendor_gain != 0 ?
			    cam_real_gain_from_code(cfg, s, vendor_gain) : s->gain_unity;
		}
	} else if (cfg->fixed_exposure && cam_ov_written) {
		/*
		 * vayu_cam_uw_fix=1: cam_stream_up() wrote the OV8856's own 0x3500..0x3502 and
		 * 0x3508/0x3509, clamped to the frame its mode block's 0x380e gave and to the row's
		 * gain limits. Those are what the frames carry, not the block's 0x3501/0x3508.
		 */
		printf("vayu-camera: step 6: %s: the fix's exposure stands: %u lines at %u ns a line, "
		    "gain %#x (unity %#x), frame %u lines\n", s->name, cam_real_lines, s->line_ns,
		    cam_real_gain, s->gain_unity, s->frame_lines_min);
		cam_real_usual_lines = cam_real_lines;
		cam_real_usual_gain = cam_real_gain;
	} else {
		cam_real_lines = cfg->ae_lines;
		cam_real_gain = 4u * s->gain_unity;
		if (cfg->fixed_exposure) {
			/*
			 * The OV8856's mode block wrote 0x3501/0x3502 (the exposure in 16ths of a line) and
			 * 0x3508/0x3509 (the gain, 0x100 = 1x). Report them in the ABI's units, clamped to the
			 * frame: the header then says what the frames really carry.
			 */
			uint16_t exposure = 0, gain_code = 0, vts = 0;
			uint32_t most = s->frame_lines_min > s->margin ? s->frame_lines_min - s->margin : s->frame_lines_min;

			if (cam_tab_reg16(&cam_tab[CAM_TAB_MODE], 0x3501, &exposure) && exposure != 0) {
				cam_real_lines = exposure / 16;
			} else {
				cam_real_lines = most / 2;
			}
			cam_real_lines = cam_real_lines < 4 ? 4 : cam_real_lines > most ? most : cam_real_lines;
			if (cam_tab_reg16(&cam_tab[CAM_TAB_MODE], 0x3508, &gain_code) && gain_code != 0) {
				cam_real_gain = (uint32_t)(((uint64_t)gain_code * s->gain_unity + 0x80) / 0x100);
			} else {
				cam_real_gain = s->gain_unity;
			}
			cam_real_gain = cam_real_gain < s->gain_unity ? s->gain_unity :
			    cam_real_gain > s->gain_max ? s->gain_max : cam_real_gain;
			if (cam_tab_reg16(&cam_tab[CAM_TAB_MODE], 0x380e, &vts) && vts != 0) {
				printf("vayu-camera: step 6: %s: the mode block's own exposure: %u lines at %u ns "
				    "(0x3501 %#x in 16ths of a line), gain %#x (code %#x), frame %u lines\n",
				    s->name, cam_real_lines, s->line_ns, exposure, cam_real_gain, gain_code, vts);
			}
		}
		cam_real_usual_lines = cam_real_lines;
		cam_real_usual_gain = cam_real_gain;
	}
	if (s->line_ns == 0) {
		cam_real_frame_ns = (uint64_t)CAM_FRAME_MS_UNKNOWN * NSEC_PER_MSEC;
	} else {
		cam_real_frame_ns = (uint64_t)s->line_ns * s->frame_lines_min;
	}
	cam_real_timeout_ms = (uint32_t)((3 * cam_real_frame_ns + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC) + 100;
	/* ife_config() gave WM0 place 0's address (FRAME_ADDRESSES): it is taken at the first SOF */
	cam_real_writing = 0;
	cam_real_next = 0;
	lck_mtx_lock(&cam_fake_lock);
	cam_fake_place[0].state = CAM_PLACE_DMA;
	lck_mtx_unlock(&cam_fake_lock);
	cam_real_late = 0;
	memset(&cam_real_tm, 0, sizeof(cam_real_tm));
	memset(&cam_real_probe, 0, sizeof(cam_real_probe));
	cam_real_ask.pending = false;
	cam_real_ask.frame_lines = 0;
	cam_real_ae_writes = 0;
	if (!warm) {
		cam_af_up();
	}
	/* RDI 0 was configured halted: with the statuses clear it resumes at a frame's boundary, so the
	 * first SOF the loop sees is the first frame's, and that frame takes place 0 */
	wr(g_ife_va + IFE_IRQ_CLEAR0, CAM_RDI0_SOF);
	wr(g_ife_va + IFE_IRQ_GLOBAL_CLEAR, 1);
	wr(g_ife_va + BUS_IRQ_CLEAR1, 1);
	wr(g_ife_va + BUS_IRQ_GLOBAL_CLEAR, 1);
	(void)cam_blk_put(g_csid_va, "CSID", CSID_RDI0_CTRL, 1, true);
	printf("vayu-camera: step 6: session started on sensor %u (%s) mode %u (%s): %ux%u RAW10, line %u ns, "
	    "frame %u lines, exposure %u lines, gain %#x (linear, unity %#x), %u ms timeout\n", s->sensor,
	    s->name, s->mode, mode->name, s->width, s->height, s->line_ns, s->frame_lines_min, cam_real_lines,
	    cam_real_gain, s->gain_unity, cam_real_timeout_ms);
	return true;
}

/*
 * One frame from WM0: the place's IOVA in WM0_IMAGE_ADDR, WM0 on, the IFE's register update and
 * the bus's status1 bit 0 cleared; then the done bit is polled every 2 ms for 3 frame times +
 * 100 ms. The place's cache lines are invalidated once the IFE has written past them. A timeout
 * asks for another place; the third in a row fails the session, as an SMMU fault does.
 *
 * The header's exposure/gain are the ones this session has, but the gain is the ABI's LINEAR one,
 * not the sensor's code: mode 0's fixed gain is 4x, and 0x0204 took the sensor's own code (IMX582
 * 0x300, S5K3T2 0x80) while the ABI says 4 * gain_unity (0x400 / 0x80); mode 1 starts from the
 * usual mode's last exposure and gain (cam_real_start, cam_still_ae), in the block's line time.
 * The frame length is the row's own (mode 0: 4x; mode 1: the vendor's), and AE never writes 0x0340.
 */
/*
 * A pending AE request written to the sensor, between two frames (the frame that follows takes it,
 * or the one after: the header says what the sensor has from now on). Linear gain to the sensor's
 * code: the IMX582's analog gain is Sony's code = 1024 - 1024 / gain (gain 1x..16x: code 0..960); the
 * S5K3T2's is linear with 0x20 = 1x (HYPOTHESIS, as cam6). Only 0x0202 and 0x0204 are written; the
 * frame length stays what the mode is (mode 0's 4x, mode 1's vendor block's).
 */
static uint32_t cam_real_iso(const struct cam_abi_sensor *s);
static void cam_real_ms(char *out, size_t size, uint64_t ns);
static bool cam_real_long(const struct cam_abi_sensor *s, uint32_t frame_lines);

static void
cam_real_ae(const struct cam_abi_sensor *s)
{
	const struct cam_stream_cfg *cfg = s->stream;
	uint32_t lines, gain, code, most, frame_lines;
	bool ok;

	if (cfg->fixed_exposure && !cam_fix_on(cfg)) {
		/* (the OV8856's exposure and gain are its mode block's: see cam_stream_up()) */
		lck_mtx_lock(&cam_fake_lock);
		cam_real_ask.pending = false;
		lck_mtx_unlock(&cam_fake_lock);
		if (!cam_fake_exposure_said) {
			printf("vayu-camera: step 6: %s: exposure commands ignored: the mode block's own "
			    "0x3501/0x3508 (vayu_cam_uw_fix=1 writes them)\n", s->name);
			cam_fake_exposure_said = true;
		}
		return;
	}
	lck_mtx_lock(&cam_fake_lock);
	if (!cam_real_ask.pending) {
		lck_mtx_unlock(&cam_fake_lock);
		return;
	}
	lines = cam_real_ask.lines;
	gain = cam_real_ask.gain;
	frame_lines = cam_real_ask.frame_lines;
	cam_real_ask.pending = false;
	cam_real_ask.frame_lines = 0;
	lck_mtx_unlock(&cam_fake_lock);
	if (frame_lines != 0 && (g_cam_mode != 0 || g_ae_long != 0) && s->mode != 0) {
		/* (a stills session's frame length: the long exposure, before the exposure itself) */
		if (!cam_real_long(s, frame_lines)) {
			printf("vayu-camera: step 6: %s mode %u: %u frame lines were asked for but the long "
			    "exposure is not there yet (a vendor frame length and a measured line time are "
			    "what it needs)\n", s->name, s->mode, frame_lines);
		}
	}
	most = s->frame_lines_min > s->margin ? s->frame_lines_min - s->margin : s->frame_lines_min;
	if (lines < 4) {
		lines = 4;
	} else if (lines > most) {
		lines = most;
	}
	if (gain < s->gain_unity) {
		gain = s->gain_unity;
	} else if (gain > s->gain_max) {
		gain = s->gain_max;
	}
	if (lines == cam_real_lines && gain == cam_real_gain) {
		return;
	}
	/*
	 * vayu_cam_uw_fix=1: the ultrawide's AE is its own block, not SMIA's pair -- 0x3500..0x3502
	 * in 16ths of a line and 0x3508/0x3509 the analog gain, the exposure held under the frame
	 * length the sensor itself reports, and the gain within the row's unity and ceiling.
	 */
	if (cfg->ov) {
		uint32_t vts = cam_fix_frame_lines(&cam_real_stream.bus, cam_real_stream.s, true);
		uint32_t room = vts > cfg->fix_margin ? vts - cfg->fix_margin : vts;

		if (room != 0 && lines > room) {
			lines = room;
		}
		if (lines < 4) {
			lines = 4;
		}
		if (lines == cam_real_lines && gain == cam_real_gain) {
			return;
		}
		if (!cam_fix_ov_exposure(&cam_real_stream.bus, cam_real_stream.s, lines, gain)) {
			printf("vayu-camera: step 6: AE write (%u lines, gain %#x) to 0x3500../0x3508 NOT "
			    "ACKNOWLEDGED\n", lines, gain);
			return;
		}
		cam_real_lines = lines;
		cam_real_gain = gain;
		cam_ov_written = true;
		if (s->mode == 0) {
			cam_real_usual_lines = lines;
			cam_real_usual_gain = gain;
		}
		if (cam_real_ae_writes++ < 3) {
			printf("vayu-camera: step 6: AE: exposure 0x3500..0x3502 <- %u lines, gain 0x3508/0x3509 "
			    "<- %#x (of a %u-line frame)\n", lines, gain, vts);
		}
		return;
	}
	code = cam_real_gain_code(cfg, s, gain);
	{
		bool ghold = g_imx582_ghold != 0 && cfg == &cam_streams[0];

		ok = !ghold || cam_i2c_write_reg(&cam_real_stream.bus, cam_real_stream.s->addr7, 0x0104, 1, 1, 1);
		ok = ok && cam_i2c_write_reg(&cam_real_stream.bus, cam_real_stream.s->addr7, 0x0202, 2, (uint16_t)lines, 2) &&
		    cam_i2c_write_reg(&cam_real_stream.bus, cam_real_stream.s->addr7, 0x0204, 2, (uint16_t)code, 2);
		if (ghold) {
			ok = cam_i2c_write_reg(&cam_real_stream.bus, cam_real_stream.s->addr7, 0x0104, 1, 0, 1) && ok;
		}
	}
	if (!ok) {
		printf("vayu-camera: step 6: AE write (%u lines, gain code %#x) NOT ACKNOWLEDGED\n", lines, code);
		return;
	}
	cam_real_lines = lines;
	cam_real_gain = gain;
	if (s->mode == 0) {
		/* the usual mode's exposure: what the next stills session starts from (cam_real_start) */
		cam_real_usual_lines = lines;
		cam_real_usual_gain = gain;
	}
	if (cam_real_ae_writes++ < 3) {
		printf("vayu-camera: step 6: AE: exposure %u lines, gain %#x (code %#x)\n", lines, gain, code);
		if (g_cam_mode != 0) {
			char exposure[16];

			cam_real_ms(exposure, sizeof(exposure), (uint64_t)lines * s->line_ns);
			printf("vayu-camera: step 6: %s mode %u: %u lines at %u ns = %s ms, gain %#x (unity %#x), "
			    "ISO %u, frame %u lines\n", s->name, s->mode, lines, s->line_ns, exposure, gain,
			    s->gain_unity, cam_real_iso(s), s->frame_lines_min);
		}
	}
}

/*
 * The ISO this file's logs call a linear ABI gain, at the row's own unity: 100 at 1x. Nothing is
 * written for it -- the sensor's gain register is 0x0204, and 100 * gain / gain_unity is only the
 * number a photographer's exposure triangle is read in.
 */
static uint32_t
cam_real_iso(const struct cam_abi_sensor *s)
{
	return (uint32_t)(100ull * cam_real_gain / (s->gain_unity != 0 ? s->gain_unity : 1));
}

/* milliseconds as two integers (the kernel's printf has no floating point) */
static void
cam_real_ms(char *out, size_t size, uint64_t ns)
{
	snprintf(out, size, "%llu.%03llu", (unsigned long long)(ns / NSEC_PER_MSEC),
	    (unsigned long long)(ns % NSEC_PER_MSEC / NSEC_PER_USEC));
}

/*
 * The long exposure of a vayu_cam_mode= stills session: `frame_lines' goes to 0x0340 between the
 * vendor block's own frame length (cam_real_frame_own) and 0xfffe, so the integration may take the
 * whole frame and the frames slow down. Nothing else of the timing changes -- the sensor's PLL, the
 * MIPI rate and the IFE's work per frame are the block's -- and the frame's duration, the exposure's
 * ceiling and this session's timeout follow the write, so the header says what the frames run. Mode 0
 * is out: its 4x frame is the camera row's and cam30's (vayu_camera_fps), and only a vendor stills
 * block lengthens its own.
 */
static bool
cam_real_long(const struct cam_abi_sensor *s, uint32_t frame_lines)
{
	struct cam_abi_sensor *row = (struct cam_abi_sensor *)s;
	uint32_t want = frame_lines > 0xfffe ? 0xfffe : frame_lines;
	uint32_t most;
	char frame[16], exposure[16];

	if (cam_real_frame_own == 0 || row->line_ns == 0) {
		return false;           /* (no vendor frame length, or the line time is not measured yet) */
	}
	if (want < cam_real_frame_own) {
		want = cam_real_frame_own;
	}
	if (want == row->frame_lines_min) {
		return true;
	}
	if (!cam_i2c_write_reg(&cam_real_stream.bus, cam_real_stream.s->addr7, 0x0340, 2, (uint16_t)want, 2)) {
		printf("vayu-camera: step 6: %s: the long exposure's 0x0340 <- %u was NOT ACKNOWLEDGED\n",
		    s->name, want);
		return false;
	}
	row->frame_lines_min = row->frame_lines_max = want;
	cam_real_frame_ns = (uint64_t)row->line_ns * want;
	cam_real_timeout_ms = (uint32_t)((3 * cam_real_frame_ns + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC) + 100;
	most = want > row->margin ? want - row->margin : want;
	if (cam_real_lines > most) {
		cam_real_lines = most;
	}
	cam_real_ms(frame, sizeof(frame), cam_real_frame_ns);
	cam_real_ms(exposure, sizeof(exposure), (uint64_t)most * row->line_ns);
	printf("vayu-camera: step 6: %s mode %u: frame length 0x0340 <- %u lines (the block's own was %u): "
	    "%s ms a frame, exposure up to %u lines = %s ms, ISO %u; the wait becomes %u ms\n", s->name,
	    s->mode, want, cam_real_frame_own, frame, most, exposure, cam_real_iso(s), cam_real_timeout_ms);
	return true;
}

static int
cam_real_frame(const struct cam_abi_sensor *s, int p, struct cam_frame_out *out)
{
	uint64_t start;
	vm_offset_t at;

	(void)p;
	out->exposure_lines = cam_real_lines;
	out->gain = cam_real_gain;      /* (linear: gain_unity = 1x; the sensor's code is written by cam_real_ae()) */
	out->frame_lines = s->frame_lines_min;

	/*
	 * redwood's ios_session() scheme: WM0's address and the IFE's register update are taken at the
	 * NEXT start of frame. So at each SOF the frame now starting goes to the place given at the
	 * previous SOF (cam_real_next -> cam_real_writing), and the address for the frame after it is
	 * given at once (a whole frame's time to do it in). WM0's done then completes cam_real_writing.
	 * (cam8 01:54 programmed the place and waited for the frame already in flight: that frame went
	 * to the previous place, so readers got stale or half-overwritten frames: a tester's "jittery".)
	 */
	start = cam_fake_ms();
	{
		uint64_t now = cam_real_us();

		if (cam_real_tm.t0 == 0) {
			cam_real_tm.t0 = now;
			cam_real_tm.given0 = cam_fake_frames_given;
			cam_real_tm.min = UINT32_MAX;
		}
		if (cam_real_tm.last_done != 0) {
			uint32_t idle = (uint32_t)(now - cam_real_tm.last_done);

			cam_real_tm.idle_sum += idle;
			cam_real_tm.idle_max = MAX(cam_real_tm.idle_max, idle);
		}
	}
	for (;;) {
		uint32_t top = rd(g_ife_va + IFE_IRQ_STATUS0), bus = rd(g_ife_va + BUS_IRQ_STATUS1);

		if (top & CAM_RDI0_SOF) {
			int writing, next = -1;
			uint64_t now = cam_real_us();

			if (cam_real_tm.last_sof != 0) {
				uint32_t d = (uint32_t)(now - cam_real_tm.last_sof);

				cam_real_tm.sum += d;
				cam_real_tm.n++;
				cam_real_tm.min = MIN(cam_real_tm.min, d);
				cam_real_tm.max = MAX(cam_real_tm.max, d);
				if (2ull * d * NSEC_PER_USEC > 3ull * cam_real_frame_ns) {
					cam_real_tm.gaps++;
				}
			}
			cam_real_tm.last_sof = now;
			cam_real_tm.sofs++;
			/*
			 * A measured-rate mode (vayu_cam_mode=): the block's own 0x0340 says the frame's
			 * lines and the SOF spacing says how long they take. CAM_FRAME_PROBE_SOFS intervals
			 * average into the line time, which the header, the exposure's ceiling and this
			 * session's wait are all read in.
			 */
			{
				struct cam_abi_sensor *row = (struct cam_abi_sensor *)s;

				if (row->line_ns == 0) {
					uint64_t dt = cam_real_probe.have ? now - cam_real_probe.last_sof : 0;

					cam_real_probe.last_sof = now;
					cam_real_probe.have = true;
					if (dt != 0 && row->frame_lines_min != 0) {
						cam_real_probe.sum += dt;
						cam_real_probe.samples++;
					}
					if (cam_real_probe.samples >= CAM_FRAME_PROBE_SOFS) {
						uint64_t frame_ns = cam_real_probe.sum * NSEC_PER_USEC /
						    cam_real_probe.samples;

						row->line_ns = (uint32_t)(frame_ns / row->frame_lines_min);
						cam_real_frame_ns = (uint64_t)row->line_ns * row->frame_lines_min;
						cam_real_timeout_ms = (uint32_t)((3 * cam_real_frame_ns + NSEC_PER_MSEC - 1) /
						    NSEC_PER_MSEC) + 100;
						printf("vayu-camera: step 6: %s mode %u: %llu us a frame over %u SOFs give "
						    "%u ns a line for %u lines: %llu.%02llu frames a second, the wait %u ms\n",
						    s->name, s->mode, (unsigned long long)(frame_ns / NSEC_PER_USEC),
						    cam_real_probe.samples, row->line_ns, row->frame_lines_min,
						    (unsigned long long)(NSEC_PER_SEC / frame_ns),
						    (unsigned long long)(100ull * NSEC_PER_SEC / frame_ns % 100),
						    cam_real_timeout_ms);
					}
				}
			}
			wr(g_ife_va + IFE_IRQ_CLEAR0, CAM_RDI0_SOF);
			wr(g_ife_va + IFE_IRQ_GLOBAL_CLEAR, 1);
			lck_mtx_lock(&cam_fake_lock);
			if (cam_real_next >= 0) {
				cam_real_writing = cam_real_next;
			} else {
				cam_real_late++;        /* no address was waiting: this frame goes where the last one went */
			}
			writing = cam_real_writing;
			cam_fake_place[writing].state = CAM_PLACE_WRITING;
			for (int i = 1; i < CAM_FAKE_RING; i++) {
				int c = (writing + i) % CAM_FAKE_RING;

				if (cam_fake_place[c].state != CAM_PLACE_READING &&
				    (next < 0 || cam_fake_place[c].sequence < cam_fake_place[next].sequence)) {
					next = c;
				}
			}
			/* With no new address the hardware repeats the current place. */
			cam_fake_place[next >= 0 ? next : writing].state = CAM_PLACE_DMA;
			cam_real_next = next;
			lck_mtx_unlock(&cam_fake_lock);
			if (next >= 0) {
				wr(g_ife_va + WM0_IMAGE_ADDR, (uint32_t)(FRAME_ADDRESSES + (uint64_t)next * cam_fake_place_bytes));
				wr(g_ife_va + IFE_REG_UPDATE, 0x2);
			}
		}
		if (bus & 1u) {
			uint64_t now = cam_real_us();

			wr(g_ife_va + BUS_IRQ_CLEAR1, 1);
			wr(g_ife_va + BUS_IRQ_GLOBAL_CLEAR, 1);
			if (cam_real_tm.last_sof != 0) {
				uint32_t dd = (uint32_t)(now - cam_real_tm.last_sof);

				cam_real_tm.done_sum += dd;
				cam_real_tm.done_n++;
				cam_real_tm.done_max = MAX(cam_real_tm.done_max, dd);
			}
			cam_real_tm.last_done = now;
			break;
		}
		if (!cam_fake_open || cam_fake_switch_to != 0 || cam_fake_broken) {
			return CAM_FRAME_STOP;
		}
		if (cam_fake_ms() - start >= cam_real_timeout_ms) {
			cam_real_timeouts++;
			printf("vayu-camera: step 6: no frame in %u ms (%u timeout(s) in a row)\n",
			    cam_real_timeout_ms, cam_real_timeouts);
			if (cam_real_timeouts >= 3) {
				printf("vayu-camera: step 6: three frame timeouts in a row: the session ends\n");
				cam_fake_failed_why = "three frame timeouts";
				return CAM_FRAME_FAIL;
			}
			return CAM_FRAME_RETRY;
		}
		IOSleep(1);
	}
	cam_real_timeouts = 0;
	out->place = cam_real_writing;
	at = cam_fake_ring + (uint64_t)cam_real_writing * cam_fake_place_bytes;
	for (vm_offset_t line = at; line < at + cam_fake_frame_bytes; line += 64) {
		__asm__ volatile ("dc civac, %0" : : "r" (line));
	}
	__asm__ volatile ("dsb sy");
	if (smmu_faults()) {
		printf("vayu-camera: step 6: the SMMU refused a request: the session ends\n");
		cam_fake_failed_why = "the SMMU refused a request";
		return CAM_FRAME_FAIL;
	}
	cam_real_ae(s);
	cam_af_frame(s, at);
	if ((cam_fake_frames_done + 1) % 100 == 0) {
		cam_site_means(s->name, (const uint8_t *)at, s->width, s->height, RAW10_STRIDE(s->width));
		printf("vayu-camera: step 6: exposure %u lines, gain %#x (unity %#x), %u AE writes\n", cam_real_lines,
		    cam_real_gain, s->gain_unity, cam_real_ae_writes);
		printf("vayu-camera: step 6: %llu frames done, %llu given, %u late arms, rx packets %u, CSID bytes %u, "
		    "smmu faults %s\n", (unsigned long long)(cam_fake_frames_done + 1),
		    (unsigned long long)cam_fake_frames_given, cam_real_late, rd(g_csid_va + CSID_CSI2_RX_PKTS),
		    rd(g_csid_va + CSID_RDI0_BYTES_PING), g_smmu_bad ? "SEEN" : "none");
		{
			uint64_t now = cam_real_us(), el = now - cam_real_tm.t0;
			uint64_t given = cam_fake_frames_given - cam_real_tm.given0;
			uint32_t n = cam_real_tm.n ? cam_real_tm.n : 1, dn = cam_real_tm.done_n ? cam_real_tm.done_n : 1;

			/* (rates x100: frames done/given and SOFs over the window's own time) */
			printf("vayu-camera: cam30: window %llu us: done %llu.%02llu fps, sof %llu.%02llu fps, given %llu.%02llu fps; "
			    "sof dt min/avg/max %u/%llu/%u us, %u gaps > 1.5 frame (nominal %llu us); sof->done avg/max %llu/%u us; "
			    "done->next avg/max %llu/%u us\n", (unsigned long long)el,
			    el ? 100ull * 100 * 1000000 / el / 100 : 0, el ? 100ull * 100 * 1000000 / el % 100 : 0,
			    el ? (uint64_t)cam_real_tm.sofs * 100 * 1000000 / el / 100 : 0,
			    el ? (uint64_t)cam_real_tm.sofs * 100 * 1000000 / el % 100 : 0,
			    el ? given * 100 * 1000000 / el / 100 : 0, el ? given * 100 * 1000000 / el % 100 : 0,
			    cam_real_tm.n ? cam_real_tm.min : 0, cam_real_tm.sum / n, cam_real_tm.max, cam_real_tm.gaps,
			    (unsigned long long)(cam_real_frame_ns / NSEC_PER_USEC), cam_real_tm.done_sum / dn, cam_real_tm.done_max,
			    cam_real_tm.idle_sum / 100, cam_real_tm.idle_max);
			uint64_t keep_sof = cam_real_tm.last_sof;

			memset(&cam_real_tm, 0, sizeof(cam_real_tm));
			cam_real_tm.last_sof = keep_sof;
			cam_real_tm.t0 = now;
			cam_real_tm.min = UINT32_MAX;
			cam_real_tm.given0 = cam_fake_frames_given;
			cam_real_tm.last_done = now;
		}
	}
	return CAM_FRAME_DONE;
}

/*
 * The rear lens motor: a voice-coil motor (DT actuator_rear on CCI0 M1, its VAF enable on GPIO 24 --
 * TLMM exception 3, amendment 3, maintainers 2026-10-26). The driver chip is the module's own DW9800
 * ("vayu_imx582_dw9800_ofilm"): the ACK probe at 0x0c (no ACK: stop, no address scan), then control
 * 0x02 (bit 0 power-down) and the ten-bit position at 0x03/0x04, written as one 2-byte value at 0x03.
 * Two chips of the same family sit at that address in other modules' lens assemblies, and their maps
 * are here too: the Dongwoon DW9714 keeps the code in 0x03/0x04 as well and takes 0x06 = 0x40 (its
 * operating mode) with 0x07 = 0xc0 (its VCM frequency); AKM's AK7375 keeps the position in a
 * big-endian pair at 0x00/0x01 (twelve bits) and its control at 0x02 (mode 0x40, clock 0x20 and one
 * step 0x10: 0x70 active, 0x00 standby, and no SAC or frequency register).
 *
 * cam_vcm_chips[] is those three maps and vayu_cam_vcm= picks one; 0, the default, is the module's
 * DW9800. Nothing is identified by writing: an identifying write of an unknown chip's 0x00 lands on
 * the Dongwoon's software-default register, and a guess there is not worth a motor in an unknown
 * state -- which is the amendment's own reason for the ACK probe first.
 *
 * On exit the lens steps to 0 (not to knock it against its stop), the control goes back to its
 * power-down value and VAF goes low. With vayu_camera_af=1 the userland's contrast AF
 * (camera_device.c's af_frame) drives the position through FOCUS commands; with vayu_cam_af2=1 this
 * file sweeps it itself (cam_af2_frame()), and a FOCUS command only says where to start again.
 */
struct cam_vcm {
	const char *name;
	uint8_t addr7;
	uint8_t control;                /* the control register: bit 0 is power-down */
	uint8_t control_off;
	uint8_t control_on;
	uint8_t position;               /* the position's high byte; the low byte is the next register */
	uint8_t mode;                   /* the SAC / operating-mode register, 0: the chip has none */
	uint8_t mode_value;
	uint8_t tuning;                 /* the timing / VCM frequency register, 0: the chip has none */
	uint8_t tuning_value;
	uint16_t position_max;
};

static const struct cam_vcm cam_vcm_chips[] = {
	/* the module's actuatorDriver: 0x02 control, 0x03/0x04 ten bits, 0x06 = 0x40 (SAC3) and
	 * 0x07 = 0x07 (its timing), as the vendor's own initialisation writes them */
	{ .name = "DW9800", .addr7 = 0x0c, .control = 0x02, .control_off = 0x01, .control_on = 0x00,
	  .position = 0x03, .mode = 0x06, .mode_value = 0x40, .tuning = 0x07, .tuning_value = 0x07,
	  .position_max = 1023 },
	/* the DW9714: the same control and position registers, its operating mode in 0x06 and its VCM
	 * frequency in 0x07 */
	{ .name = "DW9714", .addr7 = 0x0c, .control = 0x02, .control_off = 0x01, .control_on = 0x00,
	  .position = 0x03, .mode = 0x06, .mode_value = 0x40, .tuning = 0x07, .tuning_value = 0xc0,
	  .position_max = 1023 },
	/* the AK7375: twelve bits at 0x00/0x01, 0x70 = mode | clock | one step on, 0x00 standby */
	{ .name = "AK7375", .addr7 = 0x0c, .control = 0x02, .control_off = 0x00, .control_on = 0x70,
	  .position = 0x00, .mode = 0x00, .mode_value = 0x00, .tuning = 0x00, .tuning_value = 0x00,
	  .position_max = 4095 },
};
#define CAM_VCM_COUNT   (sizeof(cam_vcm_chips) / sizeof(cam_vcm_chips[0]))

static const struct cam_vcm *cam_vcm_now = &cam_vcm_chips[0];   /* vayu_cam_vcm= picks another */

#define CAM_AF_START            300             /* a middle position to start from (redwood's DW9800 starts at 0x12c) */
static uint32_t cam_af_pos = HAKIOS_CAMERA_NO_FOCUS;   /* the lens's position, or NO_FOCUS while the motor is off */
static struct { uint32_t pos; bool pending; } cam_af_ask;
static uint32_t cam_af_moves;
static uint32_t cam_af_settles;         /* how many moves ran with vayu_cam_af_settle's wait */
static uint32_t cam_af_home;            /* where the last session left the lens: vayu_cam_af2 starts there */
static void cam_af_settle(void);

/* one position, in the selected chip's own register pair, clamped to what the chip takes */
static bool
cam_af_write_pos(uint32_t pos)
{
	const struct cam_vcm *v = cam_vcm_now;

	return cam_i2c_write_reg(&cam_real_stream.bus, v->addr7, v->position, 1,
	    (uint16_t)(pos > v->position_max ? v->position_max : pos), 2);
}

/*
 * The control register: its power-on or power-down value and -- on the way up and only when `tune' --
 * the SAC/operating mode and the timing/frequency that follow it. The amendment allowed 0x02, 0x03
 * and 0x04 only, so vayu_camera_af=1's path writes no mode (its `tune' is false); vayu_cam_af2=1 is
 * this file's own opt-in and writes them, which is what makes the motor's SAC usable at all.
 */
static bool
cam_af_control(bool on, bool tune)
{
	const struct cam_vcm *v = cam_vcm_now;

	if (!cam_i2c_write_reg(&cam_real_stream.bus, v->addr7, v->control, 1,
	    on ? v->control_on : v->control_off, 1)) {
		return false;
	}
	if (!on || !tune) {
		return true;
	}
	if (v->mode != 0 && !cam_i2c_write_reg(&cam_real_stream.bus, v->addr7, v->mode, 1, v->mode_value, 1)) {
		return false;
	}
	return v->tuning == 0 ||
	    cam_i2c_write_reg(&cam_real_stream.bus, v->addr7, v->tuning, 1, v->tuning_value, 1);
}

static void
cam_af_vaf(bool on)
{
	char detail[80];

	(void)cam_gpio_set(24, on ? 1 : 0, detail, sizeof(detail));
	printf("vayu-camera: imx582: actuator VAF %s (%s)\n", on ? "on" : "off", detail);
}

/* ---- vayu_cam_af2=1: the sweep this file does itself ------------------------------------------- */

/*
 * The sweep works from the frames: the sharpness of the green sites in the middle of the frame is its
 * objective, and -- when the sensor's shielded phase pixels are in the frame -- their phase gives it
 * the first direction, a first step from the phase's size, and the confidence to stop early. Both are
 * read-only (the frame's cache lines were invalidated when WM0 was done); the sweep's only write is
 * the lens's position, the register vayu_camera_af=1 writes.
 */
#define CAM_AF2_WINDOW          3               /* the middle third of the frame, both ways */
#define CAM_AF2_STEP_PX         4               /* one sample every four pixels */
#define CAM_AF2_MOVES_MAX       16              /* moves a sweep may make, both passes together */
#define CAM_AF2_FINE_MIN        8               /* the smallest step, in position units */
#define CAM_AF2_PD_TRUST        60              /* the confidence (0..100) the phase must have to be used */
#define CAM_AF2_PD_GAIN         24              /* a pair of phase, in position units of the first step */
#define CAM_AF2_PD_MAX_STEP     256             /* the largest first step the phase may choose */
#define CAM_AF2_SETTLE_MAX      30              /* vayu_cam_af2_settle= is clamped to this */

/*
 * The phase pixels' engine's own bounds: the profile's step, how far below its neighbours a shielded
 * point must sit, the points a lattice may have, the samples of one sub-image and the largest phase.
 */
#define CAM_PD_PROFILE_STEP     8
#define CAM_PD_DIP_PCT          12
#define CAM_PD_MAX_DIPS         64
#define CAM_PD_MIN_PAIRS        8
#define CAM_PD_SIGNAL_MAX       256
#define CAM_PD_SIGNAL_STEP      1               /* every row: a row of phase is a row of shift */
#define CAM_PD_SHIFT            8
#define CAM_PD_AGREE            80              /* the pairs' pitch this many of them must share */

enum { CAM_AF2_OFF = 0, CAM_AF2_SWEEP, CAM_AF2_FINE, CAM_AF2_LOCKED };

static struct {
	const struct cam_vcm *vcm;
	uint32_t state;
	uint32_t pos;                   /* where the sweep has put the lens */
	uint32_t step;
	int direction;                  /* +1 towards the chip's position_max, -1 towards 0 */
	uint32_t moves, turns;
	uint32_t best, best_score;
	uint32_t last_score;
	bool have_last;
	uint32_t sample_pos[3], sample_score[3];        /* the last three samples, for the parabola */
	uint32_t samples;
	uint32_t settle;                /* frames read so far at this position (vayu_cam_af2_settle=) */
	int32_t phase;                  /* the shielded pixels' phase, in samples of the shift axis */
	uint32_t pitch;                 /* ... and their pair's pitch, in pixels */
	uint32_t type, confidence;
} cam_af2;

/* pixel x of a RAW10 line: four pixels in five bytes, the group's fifth byte their low two bits */
static inline uint32_t
cam_raw10_at(const uint8_t *row, uint32_t x)
{
	const uint8_t *g = row + (uint64_t)(x / 4) * 5;

	return (uint32_t)g[x & 3] << 2 | ((g[4] >> (2 * (x & 3))) & 3u);
}

/*
 * The sharpness of the middle of the frame: the mean absolute difference between neighbouring green
 * sites along a row, in 10-bit steps. One colour only, taken from the row's own Bayer order, so that
 * the scene's colour does not enter the number, and every CAM_AF2_STEP_PX-th site, so that a 48 MP
 * frame costs about what a 1080p one does.
 */
static uint32_t
cam_af_sharpness(const struct cam_abi_sensor *s, vm_offset_t frame)
{
	uint32_t width = s->width, height = s->height, stride = RAW10_STRIDE(width);
	uint32_t site = (s->bayer == 0 || s->bayer == 3) ? 1 : 0;      /* the first green of a 2x2 cell */
	uint32_t x0 = width / CAM_AF2_WINDOW, x1 = width - x0;
	uint32_t y0 = height / CAM_AF2_WINDOW, y1 = height - y0;
	uint64_t sum = 0;
	uint32_t n = 0;

	for (uint32_t y = y0 + site / 2; y < y1; y += CAM_AF2_STEP_PX) {
		const uint8_t *row = (const uint8_t *)(frame + (uint64_t)y * stride);
		uint32_t prev = 0;
		bool have = false;

		for (uint32_t x = x0 + (site & 1); x < x1; x += CAM_AF2_STEP_PX) {
			uint32_t v = cam_raw10_at(row, x);

			if (have) {
				sum += v > prev ? v - prev : prev - v;
				n++;
			}
			prev = v;
			have = true;
		}
	}
	return n != 0 ? (uint32_t)(sum / n) : 0;
}

static uint32_t cam_pd_cols[CAM_PD_MAX_DIPS];   /* the shielded columns found */
static uint32_t cam_pd_left[CAM_PD_MAX_DIPS];   /* the pairs' first points ... */
static uint32_t cam_pd_right[CAM_PD_MAX_DIPS];  /* ... and their second ones */
static uint32_t cam_pd_lsig[CAM_PD_SIGNAL_MAX]; /* the pairs' two sub-images ... */
static uint32_t cam_pd_rsig[CAM_PD_SIGNAL_MAX]; /* ... along the shift axis */

/* the distance between the pairs' first points that most of them share (0: none) */
static uint32_t
cam_pd_pitch(const uint32_t *left, unsigned pairs)
{
	uint32_t best = 0, best_n = 0;

	for (unsigned i = 0; i + 1 < pairs; i++) {
		uint32_t d = left[i + 1] - left[i], n = 0;

		for (unsigned j = 0; j + 1 < pairs; j++) {
			if (left[j + 1] - left[j] == d) {
				n++;
			}
		}
		if (n > best_n) {
			best_n = n;
			best = d;
		}
	}
	return best;
}

/*
 * The sensor's own phase pixels, read out of the frame as statistics. A shielded phase pixel is
 * darker than its neighbours (the shield over its half), so inside the middle half of the frame a
 * column whose mean sits CAM_PD_DIP_PCT below both of its neighbours is a phase one; they come in a
 * lattice, and a pair is two of them next to each other -- the microlens split in two, the
 * arrangement this file calls type 2 (a pair that does not touch is type 1, and the distance between
 * two pairs' first points is the pair's pitch in pixels).
 *
 * The phase is the two halves' own sub-images correlated: for every sampled row the pairs' columns
 * are summed into two one-dimensional signals, and the shift of the right one against the left that
 * fits them best -- in rows, zero: in focus, positive: the right half's image lies further along --
 * is the phase. The confidence is how much better that shift fits than the average one, times how
 * much of the pairs agree on their pitch, so a frame without phase pixels (or a dark, or a textured
 * one that only looks periodic) says so instead of inventing a lens move. Nothing is written to the
 * sensor for it: this port's IFE-lite 0 has no phase statistics block, and this file programs none --
 * the sweep's only write is the motor's position.
 */
static void
cam_pd_phase(const struct cam_abi_sensor *s, vm_offset_t frame, int32_t *phase, uint32_t *pitch,
    uint32_t *type, uint32_t *confidence)
{
	const uint8_t *base = (const uint8_t *)frame;
	uint32_t width = s->width, height = s->height, stride = RAW10_STRIDE(width);
	uint32_t x0 = width / 4, x1 = width - x0, y0 = height / 4, y1 = height - y0;
	uint32_t prev = 0, cur = 0, seen = 0, mean = 0, best = 0, mean_cost, regular, agree;
	uint64_t total = 0;
	unsigned dips = 0, pairs = 0, samples, shifts = 0;

	*phase = 0;
	*pitch = 0;
	*type = 0;
	*confidence = 0;

	/* 1. the columns whose mean over the middle rows sits well below both neighbours' */
	for (uint32_t x = x0; x < x1; x++) {
		uint64_t sum = 0;
		uint32_t rows = 0, neighbours;

		for (uint32_t y = y0; y < y1; y += CAM_PD_PROFILE_STEP) {
			sum += cam_raw10_at(base + (uint64_t)y * stride, x);
			rows++;
		}
		mean = rows != 0 ? (uint32_t)(sum / rows) : 0;
		neighbours = prev + mean;
		if (seen >= 2 && dips < CAM_PD_MAX_DIPS && neighbours != 0 &&
		    (uint64_t)cur * 200 < (uint64_t)neighbours * (100 - CAM_PD_DIP_PCT)) {
			cam_pd_cols[dips++] = x - 1;
		}
		prev = cur;
		cur = mean;
		seen++;
	}
	/*
	 * 2. a pair is two shielded columns next to each other -- the microlens split in two, type 2 --
	 * so an isolated dark column is some other structure of the scene (an edge, a shadow) and is
	 * left out. The pairs' pitch is the distance between their first points, and it is only a
	 * lattice if most of them agree on it.
	 */
	for (unsigned i = 0; i + 1 < dips && pairs < CAM_PD_MAX_DIPS; i++) {
		if (cam_pd_cols[i + 1] - cam_pd_cols[i] <= 2) {
			cam_pd_left[pairs] = cam_pd_cols[i];
			cam_pd_right[pairs] = cam_pd_cols[i + 1];
			pairs++;
			i++;
		}
	}
	if (pairs < CAM_PD_MIN_PAIRS) {
		return;         /* no lattice: the sweep has the sharpness alone */
	}
	*type = cam_pd_right[0] - cam_pd_left[0] <= 1 ? 2 : 1;
	*pitch = cam_pd_pitch(cam_pd_left, pairs);
	if (*pitch == 0) {
		return;
	}
	regular = 0;
	for (unsigned i = 0; i + 1 < pairs; i++) {
		if (cam_pd_left[i + 1] - cam_pd_left[i] == *pitch) {
			regular++;
		}
	}
	if (regular * 100 < (pairs - 1) * CAM_PD_AGREE) {
		return;         /* the columns are dark, but they are not a lattice */
	}

	/* 3. the pairs' two sub-images along the shift axis (the rows) */
	samples = (y1 - y0) / CAM_PD_SIGNAL_STEP;
	samples = samples > CAM_PD_SIGNAL_MAX ? CAM_PD_SIGNAL_MAX : samples;
	for (unsigned k = 0; k < samples; k++) {
		const uint8_t *row = base + (uint64_t)(y0 + k * CAM_PD_SIGNAL_STEP) * stride;
		uint64_t left = 0, right = 0;

		for (unsigned i = 0; i < pairs; i++) {
			left += cam_raw10_at(row, cam_pd_left[i]);
			right += cam_raw10_at(row, cam_pd_right[i]);
		}
		cam_pd_lsig[k] = (uint32_t)(left / pairs);
		cam_pd_rsig[k] = (uint32_t)(right / pairs);
	}
	if (samples < 4) {
		return;
	}

	/* 4. the shift of one sub-image that fits the other best */
	for (int32_t shift = -CAM_PD_SHIFT; shift <= CAM_PD_SHIFT; shift++) {
		uint64_t sad = 0;
		uint32_t used = 0, cost;

		for (unsigned k = 0; k < samples; k++) {
			int32_t j = (int32_t)k + shift;

			if (j < 0 || j >= (int32_t)samples) {
				continue;
			}
			sad += cam_pd_lsig[k] > cam_pd_rsig[j] ? cam_pd_lsig[k] - cam_pd_rsig[j] :
			    cam_pd_rsig[j] - cam_pd_lsig[k];
			used++;
		}
		if (used < samples / 2) {
			continue;
		}
		cost = (uint32_t)(sad / used);
		total += cost;
		if (shifts == 0 || cost < best) {
			best = cost;
			*phase = shift;
		}
		shifts++;
	}
	if (shifts < 3 || total == 0) {
		*phase = 0;
		return;
	}
	mean_cost = (uint32_t)(total / shifts);
	agree = (uint32_t)(100ull * regular / (pairs - 1));
	*confidence = mean_cost > best ?
	    (uint32_t)((uint64_t)(100ull * (mean_cost - best) / mean_cost) * agree / 100) : 0;
}

static void
cam_af2_begin(const struct cam_vcm *v)
{
	cam_af2.vcm = v;
	cam_af2.state = CAM_AF2_SWEEP;
	cam_af2.pos = cam_af_pos;
	cam_af2.step = v->position_max / 8;
	if (cam_af2.step < CAM_AF2_FINE_MIN * 2) {
		cam_af2.step = CAM_AF2_FINE_MIN * 2;
	}
	cam_af2.direction = 1;
	cam_af2.moves = cam_af2.turns = 0;
	cam_af2.have_last = false;
	cam_af2.samples = 0;
	cam_af2.best = cam_af_pos;
	cam_af2.best_score = 0;
	cam_af2.last_score = 0;
	cam_af2.settle = 0;
	cam_af2.phase = 0;
	cam_af2.pitch = cam_af2.type = cam_af2.confidence = 0;
	printf("vayu-camera: af2: %s at %#x up, the lens at %u: the sweep starts, steps of %u of %u\n",
	    v->name, v->addr7, cam_af2.pos, cam_af2.step, v->position_max);
}

/* one move of the sweep; an end of the travel is a turn (the peak is behind) */
static void
cam_af2_move(int32_t delta)
{
	int32_t want = (int32_t)cam_af2.pos + delta;
	int32_t max = (int32_t)cam_af2.vcm->position_max;

	if (want < 0) {
		want = 0;
		cam_af2.turns++;
	} else if (want > max) {
		want = max;
		cam_af2.turns++;
	}
	cam_af2.moves++;
	if (!cam_af_write_pos((uint32_t)want)) {
		printf("vayu-camera: af2: the lens did not take %u: the sweep stops here\n", (uint32_t)want);
		cam_af2.state = CAM_AF2_LOCKED;
		return;
	}
	cam_af2.pos = (uint32_t)want;
	cam_af_pos = cam_af2.pos;
	cam_af2.settle = 0;
	cam_af_settle();
}

/*
 * The sweep's end: the last three samples sorted by position and the vertex of their parabola (the
 * three-point refinement, with the step as their spacing). Fewer than three samples, a flat or an
 * inverted triple, or a vertex further than half a step keeps the best sample's own position.
 */
static void
cam_af2_lock(void)
{
	uint32_t pos[3], score[3], at = cam_af2.best;
	int32_t offset = 0;
	int64_t den;

	for (unsigned i = 0; i < 3; i++) {
		pos[i] = cam_af2.sample_pos[i];
		score[i] = cam_af2.sample_score[i];
	}
	for (unsigned i = 0; i < 3; i++) {
		for (unsigned j = i + 1; j < 3; j++) {
			if (pos[j] < pos[i]) {
				uint32_t t = pos[i];

				pos[i] = pos[j];
				pos[j] = t;
				t = score[i];
				score[i] = score[j];
				score[j] = t;
			}
		}
	}
	den = (int64_t)score[0] - 2 * (int64_t)score[1] + (int64_t)score[2];
	if (cam_af2.samples >= 3 && pos[0] < pos[1] && pos[1] < pos[2] &&
	    pos[1] - pos[0] == pos[2] - pos[1] && den < 0 &&
	    score[1] >= score[0] && score[1] >= score[2]) {
		int64_t vertex = (int64_t)(pos[2] - pos[0]) *
		    ((int64_t)score[0] - (int64_t)score[2]) / (4 * den);
		int64_t half = (pos[2] - pos[0]) / 2;

		offset = (int32_t)(vertex > half ? half : vertex < -half ? -half : vertex);
		at = pos[1];
	}
	if ((int32_t)at + offset < 0) {
		at = 0;
	} else if ((int32_t)at + offset > (int32_t)cam_af2.vcm->position_max) {
		at = cam_af2.vcm->position_max;
	} else {
		at = (uint32_t)((int32_t)at + offset);
	}
	cam_af2.state = CAM_AF2_LOCKED;
	if (at != cam_af2.pos && cam_af_write_pos(at)) {
		cam_af2.pos = at;
	}
	cam_af_pos = cam_af2.pos;
	cam_af_home = cam_af2.pos;
	printf("vayu-camera: af2: the sweep ends at %u (best %u, sharpness %u), %u moves, %u turn(s); "
	    "the shielded pixels: type %u, phase %d, %u px a pair, confidence %u%%\n", cam_af2.pos,
	    cam_af2.best, cam_af2.best_score, cam_af2.moves, cam_af2.turns, cam_af2.type, cam_af2.phase,
	    cam_af2.pitch, cam_af2.confidence);
}

/*
 * One frame of the sweep. A FOCUS command restarts it from the position it asks for (this file's AF
 * is the authority with vayu_cam_af2=1, so the userland's steps are a hint and never a second
 * controller); the first frame of a sweep reads the phase pixels, which choose the first direction
 * and, when they are strong, a first step from the phase's size.
 */
static void
cam_af2_frame(const struct cam_abi_sensor *s, vm_offset_t frame)
{
	uint32_t score, asked = 0;
	bool restart = false;

	if (cam_af2.state == CAM_AF2_OFF || cam_af2.vcm == NULL) {
		return;
	}
	lck_mtx_lock(&cam_fake_lock);
	if (cam_af_ask.pending) {
		asked = cam_af_ask.pos;
		cam_af_ask.pending = false;
		restart = true;
	}
	lck_mtx_unlock(&cam_fake_lock);
	if (restart) {
		asked = asked > cam_af2.vcm->position_max ? cam_af2.vcm->position_max : asked;
		if (asked != cam_af2.pos && cam_af_write_pos(asked)) {
			cam_af2.pos = cam_af_pos = asked;
			cam_af_settle();
		}
		cam_af2.state = CAM_AF2_SWEEP;
		cam_af2.step = cam_af2.vcm->position_max / 8;
		if (cam_af2.step < CAM_AF2_FINE_MIN * 2) {
			cam_af2.step = CAM_AF2_FINE_MIN * 2;
		}
		cam_af2.moves = cam_af2.turns = 0;
		cam_af2.have_last = false;
		cam_af2.samples = 0;
		cam_af2.best = cam_af2.pos;
		cam_af2.best_score = 0;
		cam_af2.settle = 0;
		printf("vayu-camera: af2: a FOCUS command: the sweep restarts at %u, steps of %u\n",
		    cam_af2.pos, cam_af2.step);
		return;                 /* (the frame after this one is this position's) */
	}
	if (cam_af2.state == CAM_AF2_LOCKED) {
		return;
	}
	/*
	 * vayu_cam_af2_settle=N: the N frames after a move are read and not measured, so that a motor still
	 * on its way to its position is not taken for a blurry one (0, the default: no such frame).
	 */
	if (cam_af2.settle < g_af2_settle) {
		cam_af2.settle++;
		return;
	}
	cam_af2.settle = 0;
	score = cam_af_sharpness(s, frame);
	if (cam_af2.samples == 0) {
		cam_pd_phase(s, frame, &cam_af2.phase, &cam_af2.pitch, &cam_af2.type, &cam_af2.confidence);
		printf("vayu-camera: af2: the phase pixels of a %ux%u frame: type %u, %d pair(s) = %u px, "
		    "confidence %u%%: %s\n", s->width, s->height, cam_af2.type, cam_af2.phase, cam_af2.pitch,
		    cam_af2.confidence, cam_af2.confidence >= CAM_AF2_PD_TRUST && cam_af2.phase != 0 ?
		    "the sweep's first direction is theirs" : "too weak to steer the sweep");
		if (cam_af2.confidence >= CAM_AF2_PD_TRUST && cam_af2.phase != 0) {
			uint32_t step = (uint32_t)(cam_af2.phase > 0 ? cam_af2.phase : -cam_af2.phase) *
			    CAM_AF2_PD_GAIN;

			cam_af2.direction = cam_af2.phase > 0 ? 1 : -1;
			if (step > CAM_AF2_PD_MAX_STEP) {
				step = CAM_AF2_PD_MAX_STEP;
			}
			if (step > cam_af2.step) {
				cam_af2.step = step;
			}
		}
	}
	cam_af2.sample_pos[cam_af2.samples % 3] = cam_af2.pos;
	cam_af2.sample_score[cam_af2.samples % 3] = score;
	cam_af2.samples++;
	if (cam_af2.samples == 1 || score > cam_af2.best_score) {
		cam_af2.best = cam_af2.pos;
		cam_af2.best_score = score;
	}
	printf("vayu-camera: af2: sample %u: the lens at %u of %u, sharpness %u (best %u at %u), %s, "
	    "step %u, %u move(s)\n", cam_af2.samples, cam_af2.pos, cam_af2.vcm->position_max, score,
	    cam_af2.best_score, cam_af2.best, cam_af2.state == CAM_AF2_SWEEP ? "coarse" : "fine", cam_af2.step,
	    cam_af2.moves);
	if (cam_af2.have_last && score < cam_af2.last_score) {
		/* the peak is behind: turn, and a coarse pass becomes the fine one */
		int32_t was = (int32_t)cam_af2.pos - cam_af2.direction * (int32_t)cam_af2.step;

		cam_af2.turns++;
		cam_af2.direction = -cam_af2.direction;
		if (cam_af2.state == CAM_AF2_SWEEP) {
			cam_af2.state = CAM_AF2_FINE;
			cam_af2.step = cam_af2.step / 4 < CAM_AF2_FINE_MIN ? CAM_AF2_FINE_MIN : cam_af2.step / 4;
			printf("vayu-camera: af2: the coarse pass is over (sharpness %u at %u, %u at %d): the "
			    "fine one, steps of %u\n", score, cam_af2.pos, cam_af2.last_score,
			    was < 0 ? 0 : was, cam_af2.step);
		}
	}
	if (cam_af2.state == CAM_AF2_FINE && (cam_af2.turns >= 2 || cam_af2.step <= CAM_AF2_FINE_MIN)) {
		cam_af2_lock();
		return;
	}
	if (cam_af2.moves >= CAM_AF2_MOVES_MAX) {
		printf("vayu-camera: af2: %u moves without a peak behind them: stopping at the best\n",
		    cam_af2.moves);
		cam_af2_lock();
		return;
	}
	cam_af2.last_score = score;
	cam_af2.have_last = true;
	cam_af2_move((int32_t)cam_af2.step * cam_af2.direction);
}

/*
 * vayu_cam_af_settle: the wait between a lens move and the next frame. The DW9800's voice coil needs time
 * to come to rest at a new position, and the frame that follows the write is the one the session's own
 * contrast autofocus measures; the wait is spent here, in the session thread, before that frame is read.
 * At 0 this returns at once and the driver behaves as it did.
 */
static void
cam_af_settle(void)
{
	if (g_af_settle == 0) {
		return;
	}
	IOSleep(g_af_settle);
	cam_af_settles++;
	if (cam_af_settles == 1 || cam_af_settles % 50 == 0) {
		printf("vayu-camera: imx582: the lens at %u settled for %u ms before the next frame (%u settles)\n",
		    cam_af_pos, g_af_settle, cam_af_settles);
	}
}

static void
cam_af_up(void)
{
	const struct cam_vcm *v = cam_vcm_now;
	struct cam_bus *bus = &cam_real_stream.bus;
	vm_offset_t page = cam_pin_page(24);
	uint32_t cfg, start;

	cam_af_pos = HAKIOS_CAMERA_NO_FOCUS;
	cam_af_ask.pending = false;
	cam_af_moves = 0;
	cam_af2.state = CAM_AF2_OFF;
	cam_af2.vcm = NULL;
	if ((!g_af && !g_af2) || cam_real_stream.cfg != &cam_streams[0]) {
		return;                 /* (the front S5K3T2 has no actuator: fixed focus) */
	}
	cfg = page != 0 ? rd(page) : 0;
	if (page == 0 || ((cfg >> TLMM_CFG_FUNC_SHFT) & TLMM_CFG_FUNC_MASK) != 0 || ((cfg >> TLMM_CFG_OE_SHFT) & 1) == 0) {
		printf("vayu-camera: imx582: gpio24 (actuator VAF) is not set up by the loader (cfg %#x): no autofocus\n", cfg);
		return;
	}
	cam_af_vaf(true);
	IOSleep(2);
	if (!cam_i2c_probe(bus, v->addr7)) {
		printf("vayu-camera: imx582: no lens motor at %#x (no ACK): no autofocus in this session\n", v->addr7);
		cam_af_vaf(false);
		return;
	}
	if (!cam_af_control(true, g_af2 != 0)) {
		printf("vayu-camera: imx582: the lens motor did not take power-on (%#x <- %#x): no autofocus\n",
		    v->control, v->control_on);
		cam_af_vaf(false);
		return;
	}
	IOSleep(1);
	/*
	 * The first position: a stills session that follows a preview starts where the preview left the
	 * lens (vayu_cam_af2=1's own fix; the base re-homes to 300 every session), the run's first
	 * session at CAM_AF_START.
	 */
	start = g_af2 != 0 && cam_af_home != 0 ? cam_af_home : CAM_AF_START;
	if (start > v->position_max) {
		start = v->position_max;
	}
	if (!cam_af_write_pos(start)) {
		printf("vayu-camera: imx582: the lens motor did not take its first position: no autofocus\n");
		(void)cam_af_control(false, false);
		cam_af_vaf(false);
		return;
	}
	cam_af_pos = start;
	cam_af_settles = 0;
	cam_af_settle();
	if (g_af_settle != 0) {
		printf("vayu-camera: imx582: lens motor %s at %#x up, the lens at %u (vayu_cam_af_settle=%u ms)\n",
		    v->name, v->addr7, cam_af_pos, g_af_settle);
	} else {
		printf("vayu-camera: imx582: lens motor %s at %#x up, the lens at %u\n", v->name, v->addr7, cam_af_pos);
	}
	if (g_af2 != 0) {
		cam_af2_begin(v);
	}
}

/* A frame's share of the lens: the sweep with vayu_cam_af2=1, else a pending FOCUS command. */
static void
cam_af_frame(const struct cam_abi_sensor *s, vm_offset_t frame)
{
	uint32_t pos;

	if (g_af2 != 0) {
		cam_af2_frame(s, frame);
		return;
	}
	if (cam_af_pos == HAKIOS_CAMERA_NO_FOCUS) {
		return;
	}
	lck_mtx_lock(&cam_fake_lock);
	pos = cam_af_ask.pos;
	if (!cam_af_ask.pending) {
		lck_mtx_unlock(&cam_fake_lock);
		return;
	}
	cam_af_ask.pending = false;
	lck_mtx_unlock(&cam_fake_lock);
	pos = pos > cam_vcm_now->position_max ? cam_vcm_now->position_max : pos;
	if (pos == cam_af_pos) {
		return;
	}
	if (cam_af_write_pos(pos)) {
		if (cam_af_moves++ < 5) {
			printf("vayu-camera: imx582: the lens from %u to %u\n", cam_af_pos, pos);
		}
		cam_af_pos = pos;
		cam_af_settle();
	}
}

static void
cam_af_down(void)
{
	if (cam_af_pos != HAKIOS_CAMERA_NO_FOCUS) {
		cam_af_home = cam_af_pos;
		cam_af2.state = CAM_AF2_OFF;
		while (cam_af_pos > 0) {
			uint32_t next = cam_af_pos > 48 ? cam_af_pos - 48 : 0;

			if (!cam_af_write_pos(next)) {
				break;
			}
			cam_af_pos = next;
			IOSleep(10);
		}
		(void)cam_af_control(false, false);
		printf("vayu-camera: imx582: lens motor down (lens at %u, %u moves)\n", cam_af_pos, cam_af_moves);
		cam_af_pos = HAKIOS_CAMERA_NO_FOCUS;
		cam_af_vaf(false);
	}
}

/*
 * vayu_cam_pm=1: a read-only look, after every step-6 session's teardown (and once before the first), at what of
 * the camera is still on: the titan_top GDSC, PLL0 (locked), the four MCLK branches, the output pins of TLMM
 * exception 3 that read high (the resets, the VDIG enables, the lens motor's VAF), a sensor still marked powered,
 * and which shared rails this run has voted on (they are never voted off: see the safety rules above). Nothing
 * is written; camcc is read only while GCC's camera_ahb (CLK_IS_CRITICAL) runs. The line is what a current
 * measurement after Camera.app closes is set against: "nothing of the camera on" with the current still up
 * points away from this file.
 */
static uint32_t g_cam_pm;

static void
cam_pm_look(const char *when)
{
	char on[240] = "", rails[64] = "";
	uint32_t ahb = gcc_va != 0 ? rd(gcc_va + GCC_CAMERA_AHB_CBCR) : GCC_CBCR_OFF;

	if (camcc_va != 0 && (ahb & GCC_CBCR_OFF) == 0) {
		if ((rd(camcc_va + CAMCC_TITAN_TOP_GDSC) & CAMCC_GDSCR_POWER_ON) != 0) {
			cam_append(on, sizeof(on), " titan_top-gdsc");
		}
		if ((rd(camcc_va + CAMCC_PLL0_MODE) & CAMCC_PLL0_LOCKED) != 0) {
			cam_append(on, sizeof(on), " pll0");
		}
		for (unsigned n = 0; n < 4; n++) {
			if ((rd(camcc_va + CAMCC_MCLK_CBCR(n)) & GCC_CBCR_OFF) == 0) {
				cam_append(on, sizeof(on), " mclk%u", n);
			}
		}
	} else {
		cam_append(on, sizeof(on), " (camcc not read: camera_ahb %#x)", ahb);
	}
	for (unsigned i = 0; i < CAM_PIN_COUNT; i++) {
		vm_offset_t page;

		if (!cam_pin_is_output(cam_pins[i].pin) || (page = cam_pin_page(cam_pins[i].pin)) == 0) {
			continue;
		}
		if ((rd(page) & TLMM_CFG_OE) != 0 && (rd(page + 4) & TLMM_IO_OUT) != 0) {
			cam_append(on, sizeof(on), " gpio%u(%s)", cam_pins[i].pin, cam_pins[i].name);
		}
	}
	if (g_sensor_powered) {
		cam_append(on, sizeof(on), " a sensor marked powered");
	}
	for (unsigned i = 0; i < CAM_RAIL_COUNT; i++) {
		if (cam_rails[i].shared && cam_rails[i].voted_on) {
			cam_append(rails, sizeof(rails), " %s", cam_rails[i].id);
		}
	}
	printf("vayu-camera: pm: %s: %s%s; shared rails this run voted on (never off):%s\n", when,
	    on[0] != 0 ? "STILL ON:" : "nothing of the camera on", on, rails[0] != 0 ? rails : " none");
}

static void
cam_real_stop(void)
{
	uint32_t to;

	if (cam_real_stream.cfg == NULL) {
		return;
	}
	to = g_fast_still != 0 && cam_fake_open && cam_fake_switch_to != 0 ? cam_fake_switch_to : 0;
	if (to != 0) {
		const struct cam_abi_sensor *want = cam_real_find(CAM_SWITCH_SENSOR(to), CAM_SWITCH_MODE(to));
		if (want != NULL && want->stream == cam_real_stream.cfg && !cam_fake_broken) {
			cam_real_warm = true;
			cam_stream_down_warm(&cam_real_stream);
			return;
		}
	}
	cam_af_down();
	cam_stream_down(&cam_real_stream);
	if (g_cam_pm) {
		cam_pm_look("after the session");
	}
}

static const struct cam_source cam_fake_real = {
	.step = "step 6",
	.fixed_exposure = true,
	.find = cam_real_find,
	.start = cam_real_start,
	.frame = cam_real_frame,
	.stop = cam_real_stop,
};

/* ---- steps 5 and 6: the session loop, one frame source at a time -------------------------------- */

/*
 * One session: the ring's places are reset, the source brings its hardware (or chart) up, and the
 * loop fills places until the last close, a sensor command, 1 s without reads, a failure or the
 * node's end. Step 5's exposure-change bookkeeping (from two frames on) is kept exactly as it
 * was; step 6's source takes EXPOSURE through cam_real_ask (cam_real_ae()), so this `ask' never becomes pending.
 * A failed session makes its reads EIO and is counted: the second one ends the node.
 */
static void
cam_session(const struct cam_abi_sensor *s, const struct cam_source *src)
{
	uint32_t lines, gain, frame_lines, failures;
	const char *why;
	uint64_t made, given, reads, start_t0 = 0;
	bool failed = false, broken_now, fell_back = false, ddr_held = false;

	lck_mtx_lock(&cam_fake_lock);
	/*
	 * A generation check cannot protect the bytes while an old read is still copying them.
	 * Defer this session if the bounded wait expires; its buffers must not be reused.
	 */
	for (unsigned waited = 0; cam_fake_readers != 0 && waited < 1000; waited += 10) {
		lck_mtx_unlock(&cam_fake_lock);
		IOSleep(10);
		lck_mtx_lock(&cam_fake_lock);
	}
	if (cam_fake_readers != 0) {
		cam_fake_wanted = true;         /* (asked for again: cam_fake_serve() comes back once the reads are over) */
		lck_mtx_unlock(&cam_fake_lock);
		printf("vayu-camera: session deferred: readers still hold the previous ring\n");
		return;
	}
	cam_fake_frame_bytes = RAW10_STRIDE(s->width) * s->height;
	cam_fake_generation++;
	cam_fake_frames_done = cam_fake_frames_given = cam_fake_reads = 0;
	cam_fake_given_sequence = 0;
	for (int i = 0; i < CAM_FAKE_RING; i++) {
		cam_fake_place[i].state = CAM_PLACE_FREE;
		cam_fake_place[i].sequence = 0;
	}
	lines = cam_fake_ask.lines;
	gain = cam_fake_ask.gain;
	frame_lines = cam_fake_ask.frame_lines;
	cam_fake_ask.pending = false;
	/*
	 * (mode 1's frame length is only known once the vendor block is loaded: before its first
	 * session the row's frame_lines_min is 0, and step 6 ignores these values anyway.)
	 */
	if (s->frame_lines_min > s->margin) {
		cam_fake_limits(s, &lines, &gain, &frame_lines);
	}
	cam_fake_at.lines = cam_fake_next.lines = lines;
	cam_fake_at.gain = cam_fake_next.gain = gain;
	cam_fake_at.frame_lines = cam_fake_next.frame_lines = frame_lines;
	cam_fake_next.from = 0;
	cam_fake_streaming = true;
	cam_fake_wanted = false;
	cam_fake_failed = false;
	cam_fake_failed_why = "a fault";
	cam_fake_exposure_said = false;
	cam_fake_last_read = cam_fake_ms();
	lck_mtx_unlock(&cam_fake_lock);

	if (g_cam_ddr_hold != 0 && src == &cam_fake_real) {
		vayu_cpufreq_camera_hold(true);
		ddr_held = true;
	}
	start_t0 = cam_fake_ms();
	if (!src->start(s, lines, gain, frame_lines)) {
		failed = true;
		cam_fake_failed_why = "the bring-up failed";
	} else if (g_cam_session_fix != 0) {
		uint64_t start_elapsed = cam_fake_ms() - start_t0;
		lck_mtx_lock(&cam_fake_lock);
		cam_touch_last_read_locked();
		lck_mtx_unlock(&cam_fake_lock);
		if (start_elapsed >= 500) {
			printf("vayu-camera: %s: bring-up took %llu ms (idle clock reset after start)\n",
			    src->step, (unsigned long long)start_elapsed);
		}
	}

	while (!failed && cam_fake_open && cam_fake_switch_to == 0 && !cam_fake_broken) {
		struct cam_frame_out out;
		int p = -1, rc;
		uint32_t idle_limit = cam_effective_idle_ms();

		lck_mtx_lock(&cam_fake_lock);
		{
			uint64_t now_ms = cam_fake_ms();
			if (now_ms > cam_fake_last_read && now_ms - cam_fake_last_read > idle_limit) {
				lck_mtx_unlock(&cam_fake_lock);
				break;
			}
		}
		/* (this frame's number is frames_done + 1: a change asked for at frame N starts at N + 2) */
		if (!src->fixed_exposure && cam_fake_next.from != 0 &&
		    cam_fake_frames_done + 1 >= cam_fake_next.from) {
			cam_fake_at = cam_fake_next;
			cam_fake_next.from = 0;
		}
		for (int i = 0; i < CAM_FAKE_RING; i++) {
			if ((cam_fake_place[i].state == CAM_PLACE_FREE || cam_fake_place[i].state == CAM_PLACE_READY) &&
			    (p < 0 || cam_fake_place[i].sequence < cam_fake_place[p].sequence)) {
				p = i;
			}
		}
		if (p >= 0) {
			cam_fake_place[p].state = CAM_PLACE_WRITING;
		}
		out.exposure_lines = cam_fake_at.lines;
		out.gain = cam_fake_at.gain;
		out.frame_lines = cam_fake_at.frame_lines;
		lck_mtx_unlock(&cam_fake_lock);
		if (p < 0) {
			IOSleep(src->fixed_exposure ? CAM_REAL_POLL_MS : 1000 / g_fake_fps);
			continue;
		}
		out.place = p;
		rc = src->frame(s, p, &out);
		lck_mtx_lock(&cam_fake_lock);
		if (rc == CAM_FRAME_DONE && out.place != p && out.place >= 0 && out.place < CAM_FAKE_RING) {
			/* (step 6: the frame went to the place latched at its SOF; the one asked for stays free) */
			if (cam_fake_place[p].state != CAM_PLACE_DMA) {
				cam_fake_place[p].state = CAM_PLACE_FREE;
			}
			p = out.place;
		}
		if (rc == CAM_FRAME_DONE && src == &cam_fake_real && (cam_real_next < 0 || p == cam_real_next)) {
			rc = CAM_FRAME_RETRY;    /* the repeated DMA address must stay reserved */
		}
		if (rc == CAM_FRAME_DONE) {
			cam_fake_place[p].state = CAM_PLACE_READY;
			cam_fake_place[p].sequence = ++cam_fake_frames_done;
			cam_fake_place[p].time = mach_absolute_time();
			cam_fake_place[p].exposure_lines = out.exposure_lines;
			cam_fake_place[p].gain = out.gain;
			cam_fake_place[p].frame_lines = out.frame_lines;
			if (!src->fixed_exposure && cam_fake_ask.pending) {
				lines = cam_fake_ask.lines;
				gain = cam_fake_ask.gain;
				frame_lines = cam_fake_ask.frame_lines;
				cam_fake_ask.pending = false;
				cam_fake_limits(s, &lines, &gain, &frame_lines);
				cam_fake_next.lines = lines;
				cam_fake_next.gain = gain;
				cam_fake_next.frame_lines = frame_lines;
				cam_fake_next.from = cam_fake_frames_done + 2;   /* (the exposure from two frames on) */
			}
		} else if (cam_fake_place[p].state != CAM_PLACE_DMA) {
			cam_fake_place[p].state = CAM_PLACE_FREE;
		}
		lck_mtx_unlock(&cam_fake_lock);
		if (rc == CAM_FRAME_DONE) {
			wakeup(&cam_fake_frames_done);
			if (!src->fixed_exposure) {
				IOSleep(1000 / g_fake_fps);
			}
		} else if (rc == CAM_FRAME_RETRY) {
			IOSleep(CAM_REAL_POLL_MS);
		} else if (rc == CAM_FRAME_FAIL) {
			failed = true;
			break;
		} else {
			break;          /* (closed or another sensor/mode asked for: the loop's condition says which) */
		}
	}

	src->stop();
	if (ddr_held) {
		vayu_cpufreq_camera_hold(false);
		ddr_held = false;
	}
	lck_mtx_lock(&cam_fake_lock);
	cam_fake_streaming = false;
	for (int i = 0; i < CAM_FAKE_RING; i++) {
		if (cam_fake_place[i].state != CAM_PLACE_READING) {
			cam_fake_place[i].state = CAM_PLACE_FREE;
		}
	}
	made = cam_fake_frames_done;
	given = cam_fake_frames_given;
	reads = cam_fake_reads;
	if (failed) {
		cam_fake_failed = true;
		/*
		 * A stills mode (mode 1) is entered for one photograph, and the session it replaces is the
		 * preview's (mode 0). If its bring-up fails -- a table that is there but does not match the
		 * sensor, a sensor that will not take the mode -- do not let the second failed session end
		 * the node: select mode 0 now, so the read after the EIO brings the preview up again. The
		 * EIO still reaches the userland, whose stills-session fallback takes the photograph from the
		 * preview's frames; the failed stills attempt is not counted as a node fault.
		 */
		if (src->fixed_exposure && s->mode != 0 && !cam_fake_broken &&
		    cam_fake_select_locked(s->sensor, 0)) {
			fell_back = true;
			cam_fake_failures = 0;
		} else {
			cam_fake_failures++;
			if (cam_fake_failures >= 2) {
				cam_fake_broken = true;
			}
		}
	} else {
		/* a session that ended normally proves the source works: the next failure may retry */
		cam_fake_failures = 0;
	}
	failures = cam_fake_failures;
	broken_now = cam_fake_broken;
	why = !cam_fake_open ? "closed" : cam_fake_switch_to != 0 ? "another sensor asked for" :
	    failed ? cam_fake_failed_why : cam_fake_broken ? "a fault" : "nobody reads";
	lck_mtx_unlock(&cam_fake_lock);
	wakeup(&cam_fake_frames_done);
	printf("vayu-camera: %s: session stopped (%s) on sensor %u (%s): %llu frames made, %llu frames given, "
	    "%llu reads\n", src->step, why, s->sensor, s->name, (unsigned long long)made,
	    (unsigned long long)given, (unsigned long long)reads);
	if (fell_back) {
		printf("vayu-camera: %s: sensor %u mode %u failed at bring-up: the session falls back to mode 0; "
		    "the preview goes on, the photograph comes from its frames\n", src->step, s->sensor, s->mode);
	} else if (failed) {
		printf("vayu-camera: %s: the failed session is %u of 2; its reads get EIO; %s\n", src->step,
		    failures, broken_now ? "the node ends" : "one more session may try");
	}
}

static int
cam_fake_dev_open(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&cam_fake_lock);
	if (cam_fake_broken) {
		lck_mtx_unlock(&cam_fake_lock);
		return EIO;
	}
	cam_fake_opens++;
	cam_fake_open = true;
	lck_mtx_unlock(&cam_fake_lock);
	return 0;
}

/*
 * The cdevsw's close is the last close (XNU calls it when the device's use count drops to zero),
 * so the opens counted are forgotten here and the session ends; the source thread sees the flag.
 */
static int
cam_fake_dev_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *p)
{
	lck_mtx_lock(&cam_fake_lock);
	cam_fake_opens = 0;
	cam_fake_open = false;
	cam_fake_wanted = false;
	wakeup(&cam_fake_open);
	lck_mtx_unlock(&cam_fake_lock);
	return 0;
}

static int
cam_fake_dev_read(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_frame f;
	const struct cam_abi_sensor *s;
	uint64_t since = cam_fake_ms();
	uint32_t generation, frame_bytes;
	int b = -1, error = 0;

	lck_mtx_lock(&cam_fake_lock);
	if (cam_fake_broken || cam_fake_now == NULL) {
		lck_mtx_unlock(&cam_fake_lock);
		return EIO;
	}
	/*
	 * If the last session failed and is over, this read is the first of the retry: clear the
	 * session's EIO and let the server try once more (cam_fake_failures counts the failures, and
	 * the second one closes the node). A read that arrives during the failed session itself sees
	 * the flag below and gets EIO.
	 */
	if (!cam_fake_streaming && !cam_fake_wanted) {
		cam_fake_failed = false;
	}
	cam_fake_last_read = cam_fake_ms();
	cam_fake_reads++;
	if (!cam_fake_streaming && !cam_fake_wanted) {
		cam_fake_wanted = true;
		wakeup(&cam_fake_open);
	}
	for (;;) {
		if (cam_fake_broken || cam_fake_failed) {
			lck_mtx_unlock(&cam_fake_lock);
			return EIO;
		}
		b = -1;
		for (int i = 0; i < CAM_FAKE_RING; i++) {
			if (cam_fake_place[i].state == CAM_PLACE_READY && cam_fake_place[i].sequence > cam_fake_given_sequence &&
			    (b < 0 || cam_fake_place[i].sequence > cam_fake_place[b].sequence)) {
				b = i;
			}
		}
		if (b >= 0) {
			break;
		}
		if (cam_fake_ms() - since >
		    (cam_fake_streaming && cam_fake_frames_done != 0 ? CAM_FAKE_STREAM_MS : CAM_FAKE_FIRST_MS)) {
			lck_mtx_unlock(&cam_fake_lock);
			return EAGAIN;
		}
		if (!cam_fake_streaming && !cam_fake_wanted) {
			cam_fake_wanted = true;         /* (the frames stopped meanwhile: another sensor/mode) */
			wakeup(&cam_fake_open);
		}
		struct timespec ts = { 0, 100 * NSEC_PER_MSEC };

		error = msleep(&cam_fake_frames_done, &cam_fake_lock, PZERO | PCATCH, "vayu-camera", &ts);
		if (error != 0 && error != EWOULDBLOCK) {
			lck_mtx_unlock(&cam_fake_lock);
			return error;
		}
		cam_fake_last_read = cam_fake_ms();
	}
	cam_fake_place[b].state = CAM_PLACE_READING;
	generation = cam_fake_generation;
	cam_fake_readers++;
	cam_fake_given_sequence = cam_fake_place[b].sequence;
	cam_fake_frames_given++;
	s = cam_fake_now;
	frame_bytes = cam_fake_frame_bytes;
	bzero(&f, sizeof(f));
	memcpy(f.magic, HAKIOS_CAMERA_MAGIC, 8);
	f.header_bytes = (uint32_t)sizeof(f);
	f.width = s->width;
	f.height = s->height;
	f.stride = RAW10_STRIDE(s->width);
	f.format = 1;
	f.bayer = s->bayer;
	f.black = s->black;
	f.sequence = cam_fake_place[b].sequence;
	f.time = cam_fake_place[b].time;
	f.exposure_lines = cam_fake_place[b].exposure_lines;
	f.line_ns = s->line_ns;
	f.gain = cam_fake_place[b].gain;
	f.gain_unity = s->gain_unity;
	f.gain_max = s->gain_max;
	f.frame_lines = cam_fake_place[b].frame_lines;
	f.frame_lines_min = s->frame_lines_min;
	f.frame_lines_max = s->frame_lines_max;
	f.margin = s->margin;
	f.sensor = s->sensor;
	f.mode = s->mode;               /* (the mode these frames were taken in: 0 usual, 1 full stills) */
	f.reserved[0] = cam_orient;     /* (0x0101 as this session wrote it: the picture needs no half turn of its own) */
	f.focus = cam_fake_source == &cam_fake_real ? cam_af_pos : HAKIOS_CAMERA_NO_FOCUS;
	lck_mtx_unlock(&cam_fake_lock);

	error = uiomove((caddr_t)&f, (int)MIN(sizeof(f), (size_t)uio_resid(uio)), uio);
	if (error == 0 && uio_resid(uio) > 0) {
		vm_offset_t at = cam_fake_ring + (uint64_t)b * cam_fake_place_bytes;
		uint32_t n = (uint32_t)MIN((uint64_t)frame_bytes, (uint64_t)uio_resid(uio));

		/* (step 5's chart is the CPU's; step 6 invalidated the place when WM0 was done) */
		error = uiomove((caddr_t)at, (int)n, uio);
	}
	lck_mtx_lock(&cam_fake_lock);
	if (generation == cam_fake_generation && cam_fake_place[b].state == CAM_PLACE_READING) {
		cam_fake_place[b].state = CAM_PLACE_READY;
	}
	if (cam_fake_readers != 0) {
		cam_fake_readers--;
	}
	cam_fake_last_read = cam_fake_ms();
	lck_mtx_unlock(&cam_fake_lock);
	return error;
}

static int
cam_fake_dev_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	struct hakios_camera_command c;
	uint32_t lines, gain, frame_lines;
	int error;

	if (uio_resid(uio) < (user_ssize_t)sizeof(c) || (error = uiomove((caddr_t)&c, sizeof(c), uio)) != 0) {
		return EINVAL;
	}
	if (c.command == HAKIOS_CAMERA_EXPOSURE) {
		lines = c.a;
		gain = c.b;
		frame_lines = c.c;
		lck_mtx_lock(&cam_fake_lock);
		if (cam_fake_source->fixed_exposure) {
			/*
			 * step 6: the session thread writes it between frames (cam_real_ae()). c, the frame's
			 * lines, is kept only for a vayu_cam_mode= stills session, whose cam_real_long() writes
			 * it to 0x0340; everywhere else the frame length stays the mode's.
			 */
			cam_real_ask.lines = lines;
			cam_real_ask.gain = gain;
			cam_real_ask.frame_lines = (g_cam_mode != 0 || g_ae_long != 0) ? frame_lines : 0;
			cam_real_ask.pending = true;
			lck_mtx_unlock(&cam_fake_lock);
			return 0;
		}
		if (cam_fake_now != NULL) {
			cam_fake_limits(cam_fake_now, &lines, &gain, &frame_lines);
		}
		cam_fake_ask.lines = lines;
		cam_fake_ask.gain = gain;
		cam_fake_ask.frame_lines = frame_lines;
		cam_fake_ask.pending = true;
		lck_mtx_unlock(&cam_fake_lock);
		return 0;
	}
	if (c.command == HAKIOS_CAMERA_SENSOR) {
		const struct cam_abi_sensor *want;
		uint32_t mode;
		bool announce = cam_fake_source->fixed_exposure;     /* (step 6 logs; step 5 keeps its old, silent restart) */

		if (c.a != 1 && c.a != 2 && !(c.a == 3 && g_uw)) {
			return EINVAL;  /* (3 is the ultrawide: only with vayu_cam_uw=1) */
		}
		/* b: ~0 and 0 are the usual mode, 1 the full one; 2 and 3 the vayu_cam_mode= blocks */
		if (c.b == 0 || c.b == ~0u) {
			mode = 0;
		} else if (c.b == 1) {
			mode = 1;
		} else if (g_cam_mode != 0 && c.b < CAM_STREAM_MODES) {
			mode = c.b;
		} else {
			return EINVAL;
		}
		if (!cam_fake_source->fixed_exposure) {
			mode = 0;       /* (step 5's synthetic source has one mode per sensor: b is ignored) */
		}
		want = cam_fake_source->find(c.a, mode);
		if (want == NULL && mode != 0 && cam_fake_source->fixed_exposure && g_cam_mode != 0) {
			/* (a mode the rows do not even have: vayu_cam_mode= without that block) */
			mode = cam_mode_pick(c.a, mode, true);
			want = cam_fake_source->find(c.a, mode);
		}
		if (want == NULL) {
			return EINVAL;
		}
		/*
		 * Before the switch: the mode's block must be in the image's table. Asking for one that is
		 * not (an older fw/camera-*.tab, as TEST18's lacked res1) is EINVAL at once -- the session
		 * thread never sees a switch, so the preview keeps running, and camera_device.c's EINVAL
		 * branch takes the photograph from its frames. The session loop's own fallback below covers
		 * a block that is there but whose bring-up still fails.
		 *
		 * vayu_cam_mode= is the exception: a high-resolution request whose block this image's table
		 * does not carry goes down to the next mode it can bring up (cam_mode_pick), so a run that
		 * asked for 4K takes its photograph in 12 MP rather than in a preview frame.
		 */
		if (cam_fake_source->fixed_exposure) {
			uint32_t entries = 0;

			if (!cam_real_mode_available(want, &entries) && g_cam_mode != 0) {
				uint32_t pick = cam_mode_pick(c.a, mode, true);

				if (pick != mode && (want = cam_fake_source->find(c.a, pick)) != NULL &&
				    cam_real_mode_available(want, &entries)) {
					mode = pick;
				}
			}
			if (!cam_real_mode_available(want, &entries)) {
				printf("vayu-camera: %s: sensor %u mode %u (%ux%u) is not in fw/%s: "
				    "the mode is refused, the session stays as it is\n", cam_fake_source->step,
				    c.a, mode, want->width, want->height,
				    want->stream != NULL ? want->stream->tab : "(no table)");
				return EINVAL;
			}
			if (mode != 0) {
				printf("vayu-camera: %s: sensor %u mode %u (%ux%u): fw/%s has \"%s\", %u entries\n",
				    cam_fake_source->step, c.a, mode, want->width, want->height,
				    want->stream->tab, want->stream->modes[mode].block, entries);
			}
		}
		lck_mtx_lock(&cam_fake_lock);
		/* (every sensor command is a switch, as before: the latest one wins) */
		cam_fake_switch_to = CAM_SWITCH(c.a, mode);
		lck_mtx_unlock(&cam_fake_lock);
		if (announce) {
			printf("vayu-camera: %s: sensor %u mode %u asked (%ux%u)\n", cam_fake_source->step,
			    c.a, mode, want->width, want->height);
		}
		wakeup(&cam_fake_open);
		return 0;
	}
	if (c.command == HAKIOS_CAMERA_FOCUS) {
		/* step 6 with the lens motor up: applied between frames (cam_af_frame()); otherwise ignored (NO_FOCUS) */
		lck_mtx_lock(&cam_fake_lock);
		cam_af_ask.pos = c.a;
		cam_af_ask.pending = true;
		lck_mtx_unlock(&cam_fake_lock);
		return 0;
	}
	if (c.command == HAKIOS_CAMERA_KEEP) {
		return EINVAL;                  /* (no picture for the host in steps 5 and 6) */
	}
	return EINVAL;
}

/*
 * HAKIOS_CAMERA_SWITCH: the SENSOR write's switch, waited for. The write only asks -- it marks the
 * switch in cam_fake_switch_to and the session thread ends the running session, selects the
 * camera and brings it up while the reader sees the frames stop and start again; this ioctl also
 * waits, so the caller comes back with the other camera's frames already there (its next read is
 * that camera's header, not the old one's). The wait is bounded: CAM_SWITCH_MS for the whole
 * bring-up (the vendor tables, the rails, the ID, the CSIPHY, the first frame), as step 6's frames
 * are. A bring-up that fails is EIO, a sensor or mode the table does not have is EINVAL, and a
 * node that is not step 6's (the synthetic source has no hardware to wait for) is ENOTTY, which is
 * what the userland falls back to the write on.
 */
#define CAM_SWITCH_MS           5000

static inline uint32_t
cam_effective_switch_ms(void)
{
	if (g_cam_switch_ms != 0) {
		return g_cam_switch_ms;
	}
	return g_cam_session_fix != 0 ? 8000u : CAM_SWITCH_MS;
}

static int
cam_fake_dev_ioctl(__unused dev_t dev, u_long cmd, caddr_t data, __unused int fflag, __unused struct proc *p)
{
	struct hakios_camera_switch *want = (struct hakios_camera_switch *)data;
	const struct cam_abi_sensor *row;
	uint32_t entries = 0, wanted_frames, generation, switch_limit;
	uint64_t start;

	if (cmd != HAKIOS_CAMERA_SWITCH) {
		return ENOTTY;
	}
	if (cam_fake_source != &cam_fake_real) {
		return ENOTTY;
	}
	if (cam_fake_broken) {
		return EIO;
	}
	if (want->mode != 0 && want->mode != 1) {
		return EINVAL;
	}
	row = cam_real_find(want->sensor, want->mode);
	if (row == NULL || !cam_real_mode_available(row, &entries)) {
		return EINVAL;
	}
	wanted_frames = want->frames != 0 ? want->frames : 1;
	switch_limit = cam_effective_switch_ms();
	start = cam_fake_ms();
	lck_mtx_lock(&cam_fake_lock);
	if (cam_fake_streaming && cam_fake_now == row && cam_fake_switch_to == 0 &&
	    cam_fake_frames_done >= wanted_frames) {
		if (g_cam_session_fix != 0) {
			cam_touch_last_read_locked();
		}
		want->waited_ms = 0;
		want->started = 1;
		lck_mtx_unlock(&cam_fake_lock);
		return 0;
	}
	/*
	 * The switch itself is the write's: the session thread takes it from here. `wanted' makes it
	 * bring the camera up without waiting for a read (the caller's next read is that camera's
	 * header), and the generation says which session is the new one -- an earlier session's
	 * failure is not this switch's.
	 */
	cam_fake_switch_to = CAM_SWITCH(want->sensor, want->mode);
	cam_fake_wanted = true;
	if (g_cam_session_fix != 0) {
		cam_touch_last_read_locked();
	}
	generation = cam_fake_generation;
	lck_mtx_unlock(&cam_fake_lock);
	wakeup(&cam_fake_open);
	printf("vayu-camera: step 6: ioctl: sensor %u mode %u (%ux%u) asked, waited for\n",
	    want->sensor, want->mode, row->width, row->height);
	for (;;) {
		bool up, failed, ended = false;
		uint32_t waited;

		lck_mtx_lock(&cam_fake_lock);
		if (g_cam_session_fix != 0) {
			cam_touch_last_read_locked();
		}
		up = cam_fake_generation != generation && cam_fake_now == row && cam_fake_switch_to == 0 &&
		    cam_fake_streaming && cam_fake_frames_done >= wanted_frames;
		failed = cam_fake_generation != generation && cam_fake_failed;
		if (g_cam_session_fix != 0) {
			ended = !up && !failed && cam_fake_generation != generation &&
			    !cam_fake_streaming && !cam_fake_wanted && cam_fake_switch_to == 0;
		}
		lck_mtx_unlock(&cam_fake_lock);
		waited = (uint32_t)(cam_fake_ms() - start);
		want->waited_ms = waited;
		if (up) {
			want->started = 1;
			printf("vayu-camera: step 6: ioctl: sensor %u mode %u is up after %u ms\n",
			    want->sensor, want->mode, waited);
			return 0;
		}
		if (failed) {
			want->started = 0;
			printf("vayu-camera: step 6: ioctl: sensor %u mode %u: the bring-up failed\n",
			    want->sensor, want->mode);
			return EIO;
		}
		if (ended) {
			want->started = 0;
			printf("vayu-camera: step 6: ioctl: sensor %u mode %u: session ended before %u frame(s) (%u ms)\n",
			    want->sensor, want->mode, wanted_frames, waited);
			return EIO;
		}
		if (waited >= switch_limit) {
			want->started = 0;
			printf("vayu-camera: step 6: ioctl: sensor %u mode %u did not come up in %u ms\n",
			    want->sensor, want->mode, switch_limit);
			return ETIMEDOUT;
		}
		lck_mtx_lock(&cam_fake_lock);
		struct timespec ts = { 0, 10 * NSEC_PER_MSEC };

		(void)msleep(&cam_fake_frames_done, &cam_fake_lock, PZERO, "vayu-camera-switch", &ts);
		lck_mtx_unlock(&cam_fake_lock);
	}
}

static const struct cdevsw cam_fake_cdevsw = {
	.d_open = cam_fake_dev_open, .d_close = cam_fake_dev_close, .d_read = cam_fake_dev_read,
	.d_write = cam_fake_dev_write, .d_ioctl = cam_fake_dev_ioctl, .d_stop = eno_stop,
	.d_reset = eno_reset, .d_select = eno_select, .d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static bool cam_fake_dev_made;

static void
cam_fake_dev_make(void)
{
	int major = cdevsw_add(-1, &cam_fake_cdevsw);

	cam_fake_dev_made = major >= 0 &&
	    devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-camera") != NULL;
}

/* a session whenever a read wants frames, another sensor or mode whenever one is asked for, until a fault */
static void
cam_fake_serve(void)
{
	if (!cam_fake_dev_made) {
		return;
	}
	while (!cam_fake_broken) {
		lck_mtx_lock(&cam_fake_lock);
		while (!cam_fake_broken && !(cam_fake_open && cam_fake_wanted) && cam_fake_switch_to == 0) {
			(void)msleep(&cam_fake_open, &cam_fake_lock, PZERO, "vayu-camera-idle", NULL);
		}
		uint32_t to = cam_fake_switch_to;

		cam_fake_switch_to = 0;
		lck_mtx_unlock(&cam_fake_lock);
		if (cam_fake_broken) {
			break;
		}
		if (to != 0) {
			uint32_t sensor = CAM_SWITCH_SENSOR(to), mode = CAM_SWITCH_MODE(to);

			if (!cam_fake_select(sensor, mode)) {
				printf("vayu-camera: %s: sensor %u mode %u is not in the table\n",
				    cam_fake_source->step, sensor, mode);
				cam_fake_broken = true;
				break;
			}
			continue;
		}
		lck_mtx_lock(&cam_fake_lock);
		cam_fake_wanted = false;
		lck_mtx_unlock(&cam_fake_lock);
		cam_session(cam_fake_now, cam_fake_source);
	}
	printf("vayu-camera: %s: /dev/hakios-camera: no more frames in this run\n", cam_fake_source->step);
}

/*
 * Step 5: /dev/hakios-camera with the synthetic chart. No step 1 (nothing is read from the
 * camera's blocks), no TLMM, no I2C, no rail, no RPMh: only the ring and the device node.
 */
static void
cam_step5(void)
{
	cam_fake_source = &cam_fake_synthetic;
	if (!cam_fake_select(1, 0)) {
		printf("vayu-camera: step 5: no sensor table\n");
		return;
	}
	cam_fake_dev_make();
	printf("vayu-camera: step 5: /dev/hakios-camera (synthetic frames, %u fps)\n", g_fake_fps);
	if (!cam_fake_dev_made) {
		printf("vayu-camera: step 5: /dev/hakios-camera cannot be made\n");
		return;
	}
	if (!cam_fake_ring_alloc(cam_fake_sensors, CAM_FAKE_SENSOR_COUNT, "step 5")) {
		cam_fake_broken = true;
		printf("vayu-camera: step 5: no ring: reads will say EIO\n");
		return;
	}
	cam_fake_serve();
}

/*
 * Step 6: /dev/hakios-camera fed by the real cameras. Step 1 is not run: only GCC and camcc are
 * mapped, from camera_ahb exactly as step 1 does (cam_gcc_camcc()). The node, the ring and the
 * session code are step 5's; each session is cam_stream_up() (step 4's bring-up, with the ring as
 * the IFE's target and RDI 0 running) and cam_stream_down().
 */
static void
cam_step6(void)
{
	cam_fake_source = &cam_fake_real;
	printf("vayu-camera: step 6: /dev/hakios-camera, fed by the real sensors (1 = rear IMX582, "
	    "2 = front S5K3T2, 3 = ultrawide OV8856 with vayu_cam_uw=1; mode 0 usual, mode 1 full)\n");
	if (!g_xnu_tlmm) {
		printf("vayu-camera: step 6 needs vayu_camera_xnu_tlmm=1 (TLMM writes): not done\n");
		return;
	}
	if (!cam_gcc_camcc() || !g_camcc_ok || camcc_va == 0) {
		printf("vayu-camera: the camera AHB clock was not enabled: step 6 not done\n");
		return;
	}
	if (!cam_fake_select(1, g_cam_mode)) {
		printf("vayu-camera: step 6: no sensor table\n");
		return;
	}
	cam_fake_dev_make();
	if (!cam_fake_dev_made) {
		printf("vayu-camera: step 6: /dev/hakios-camera cannot be made\n");
		return;
	}
	if (g_cam_pm) {
		cam_pm_look("before the first session");
	}
	if (!cam_fake_ring_alloc(cam_real_sensors, cam_real_sensor_count, "step 6")) {
		cam_fake_broken = true;
		printf("vayu-camera: step 6: no ring: reads will say EIO\n");
		return;
	}
	cam_fake_serve();
}

/* ---- quiesce (loader return, panic path) -------------------------------------------------------- */

/*
 * Called on the way back to the loader when a step-2, step-4 or step-6 sensor is still powered:
 * the MCLKs this run left running are stopped and the output pins it raised are lowered (the reset
 * goes low). And when step 3, 4 or 6 has the pipeline running: the test pattern off (nothing for
 * step 6: TPG is not its), WM0 off, the SMMU's match register and S2CR back to the values found
 * and the context switched off. No I2C, no RPMh, no lock, no sleep, no polling, one line each.
 * Step 5 has no hardware: there is nothing here for it. Step 6's sessions leave the same flags as
 * step 4's (cam_sensor_power_up() sets g_sensor_powered, cam_stream_up() sets g_pipeline_running),
 * so this takes them down too.
 */
void
vayu_camera_quiesce(void)
{
	if (g_sensor_powered) {
		if (camcc_va != 0) {
			for (unsigned n = 0; n < 4; n++) {
				uint32_t cbcr;

				if ((g_mclk_on_mask & (1u << n)) == 0) {
					continue;
				}
				cbcr = CAMCC_MCLK_CBCR(n);
				wr(camcc_va + cbcr, rd(camcc_va + cbcr) & ~GCC_CBCR_ENABLE);
			}
			g_mclk_on_mask = 0;
		}
		for (unsigned i = 0; i < CAM_PIN_COUNT; i++) {
			if ((g_raised & (1u << i)) == 0 || cam_pin_va[i] == 0) {
				continue;
			}
			wr(cam_pin_va[i] + 4, rd(cam_pin_va[i] + 4) & ~TLMM_IO_OUT);
		}
		g_raised = 0;
		g_sensor_powered = false;
		loader_log_line("vayu-camera: quiesced\n");   /* (not printf: interrupts are off here) */
	}
	if (g_pipeline_running) {
		if (g_csid_va != 0) {
			wr(g_csid_va + CSID_TPG_CTRL, 0);
		}
		if (g_ife_va != 0) {
			wr(g_ife_va + WM0_CFG, 0);
		}
		if (g_smmu_va != 0 && g_smmu_match != ~0u) {
			wr(g_smmu_va + SMMU_SMR(g_smmu_match), g_smmu_old_smr);
			wr(g_smmu_va + SMMU_S2CR(g_smmu_match), g_smmu_old_s2cr);
		}
		if (g_smmu_context != 0) {
			wr(g_smmu_context + SMMU_CB_SCTLR, 0);
		}
		g_pipeline_running = false;
		loader_log_line("vayu-camera: quiesced (paths off, SMMU put back)\n");
	}
}

/* ---- the start --------------------------------------------------------------------------------- */

static void
vayu_camera_thread(__unused void *parameter, __unused wait_result_t result)
{
	if (g_level == 5) {
		/* step 5 is the node and its synthetic source only: step 1 is not run */
		cam_step5();
		thread_terminate(current_thread());
		return;
	}
	if (g_level == 6) {
		/* step 6 is the same node fed by the real cameras: step 1 is not run either */
		cam_step6();
		thread_terminate(current_thread());
		return;
	}
	cam_step1();
	if (g_level == 2) {
		cam_step2();
	} else if (g_level == 3) {
		cam_step3();
	} else if (g_level >= 4) {
		if (g_both) {
			/* vayu_camera_cam=2: the rear, then the front, each with its whole teardown */
			g_cam = 0;
			cam_step4();
			g_smmu_bad = g_smmu_said = false;
			g_cam = 1;
			cam_step4();
		} else {
			cam_step4();
		}
	}
	thread_terminate(current_thread());
}

void
vayu_camera_init(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("vayu_camera", &g_level, sizeof(g_level)) || g_level == 0) {
		return;
	}
	if (g_level > 6) {
		printf("vayu-camera: only steps 1-6 exist\n");
		g_level = 6;
	}
	PE_parse_boot_argn("vayu_camera_sensors", &g_sensor_mask, sizeof(g_sensor_mask));
	PE_parse_boot_argn("vayu_camera_xnu_tlmm", &g_xnu_tlmm, sizeof(g_xnu_tlmm));
	PE_parse_boot_argn("vayu_camera_shared", &g_shared, sizeof(g_shared));
	PE_parse_boot_argn("vayu_camera_pause", &g_pause_ms, sizeof(g_pause_ms));
	PE_parse_boot_argn("vayu_camera_hold", &g_hold_ms, sizeof(g_hold_ms));
	PE_parse_boot_argn("vayu_camera_clk", &g_clk, sizeof(g_clk));
	PE_parse_boot_argn("vayu_camera_tpg_w", &g_tpg_w, sizeof(g_tpg_w));
	PE_parse_boot_argn("vayu_camera_tpg_h", &g_tpg_h, sizeof(g_tpg_h));
	g_settle_given = PE_parse_boot_argn("vayu_camera_settle", &g_settle, sizeof(g_settle)) ? true : false;
	PE_parse_boot_argn("vayu_camera_frames_ms", &g_frames_ms, sizeof(g_frames_ms));
	PE_parse_boot_argn("vayu_camera_skip_ms", &g_skip_ms, sizeof(g_skip_ms));
	PE_parse_boot_argn("vayu_camera_exposure", &g_exposure, sizeof(g_exposure));
	PE_parse_boot_argn("vayu_camera_gain", &g_gain, sizeof(g_gain));
	PE_parse_boot_argn("vayu_camera_ae", &g_ae, sizeof(g_ae));
	PE_parse_boot_argn("vayu_camera_af", &g_af, sizeof(g_af));
	PE_parse_boot_argn("vayu_cam_af_settle", &g_af_settle, sizeof(g_af_settle));
	if (g_af_settle > 200) {
		printf("vayu-camera: vayu_cam_af_settle=%u is more than 200: using 200 ms\n", g_af_settle);
		g_af_settle = 200;
	}
	PE_parse_boot_argn("vayu_cam_af2", &g_af2, sizeof(g_af2));
	if (g_af_settle != 0) {
		if (g_af != 0 || g_af2 != 0) {
			printf("vayu-camera: vayu_cam_af_settle=%u: waiting %u ms after each rear lens move "
			    "(vayu_camera_af=%u, vayu_cam_af2=%u)\n", g_af_settle, g_af_settle, g_af, g_af2);
		} else {
			printf("vayu-camera: vayu_cam_af_settle=%u: inactive without vayu_camera_af=1 "
			    "(or vayu_cam_af2=1)\n", g_af_settle);
		}
	}
	PE_parse_boot_argn("vayu_cam_af2_settle", &g_af2_settle, sizeof(g_af2_settle));
	if (g_af2_settle > CAM_AF2_SETTLE_MAX) {
		printf("vayu-camera: vayu_cam_af2_settle=%u is more than %u: %u frames\n", g_af2_settle,
		    CAM_AF2_SETTLE_MAX, CAM_AF2_SETTLE_MAX);
		g_af2_settle = CAM_AF2_SETTLE_MAX;
	}
	PE_parse_boot_argn("vayu_cam_mode", &g_cam_mode, sizeof(g_cam_mode));
	if (g_cam_mode >= CAM_STREAM_MODES) {
		printf("vayu-camera: vayu_cam_mode=%u is not 0..%u: using 0 (the base pair of modes)\n",
		    g_cam_mode, CAM_STREAM_MODES - 1);
		g_cam_mode = 0;
	}
	{
		uint32_t vcm = 0;

		PE_parse_boot_argn("vayu_cam_vcm", &vcm, sizeof(vcm));
		if (vcm >= CAM_VCM_COUNT) {
			printf("vayu-camera: vayu_cam_vcm=%u is not 0..%u: using 0 (%s)\n", vcm, CAM_VCM_COUNT - 1,
			    cam_vcm_chips[0].name);
			vcm = 0;
		}
		cam_vcm_now = &cam_vcm_chips[vcm];
		if (vcm != 0) {
			printf("vayu-camera: vayu_cam_vcm=%u: the lens motor is taken for a %s (control %#x, "
			    "position %#x, %u positions)\n", vcm, cam_vcm_now->name, cam_vcm_now->control,
			    cam_vcm_now->position, cam_vcm_now->position_max);
		}
	}
	/*
	 * The rear's own vendor modes (4K, 48 MP) exist only with vayu_cam_mode=, and only step 6 has
	 * modes to choose: steps 4 and 5 keep their own rows untouched.
	 */
	cam_modes_enable();
	if (g_cam_mode != 0 && g_level != 6) {
		printf("vayu-camera: vayu_cam_mode=%u is step 6's: step %u keeps the base modes\n", g_cam_mode,
		    g_level);
	}
	if (g_af2 != 0) {
		printf("vayu-camera: vayu_cam_af2=%u: step 6 sweeps the rear lens itself (sharpness of the "
		    "middle of the frame, the phase pixels when there are any); a FOCUS command restarts it\n",
		    g_af2);
		if (g_af2_settle != 0) {
			printf("vayu-camera: vayu_cam_af2_settle=%u: %u frame(s) after each move are read and not "
			    "measured, so a position is measured at rest\n", g_af2_settle, g_af2_settle);
		}
	}
	PE_parse_boot_argn("vayu_cam_pm", &g_cam_pm, sizeof(g_cam_pm));
	PE_parse_boot_argn("vayu_camera_fps", &g_cam_fps, sizeof(g_cam_fps));
	cam_fps_apply();
	g_exposure &= 0xffff;
	g_gain &= 0xffff;
	PE_parse_boot_argn("vayu_camera_fake_fps", &g_fake_fps, sizeof(g_fake_fps));
	if (g_fake_fps < 1) {
		g_fake_fps = 1;
	} else if (g_fake_fps > 30) {
		g_fake_fps = 30;
	}
	PE_parse_boot_argn("vayu_camera_cam", &g_cam, sizeof(g_cam));
	PE_parse_boot_argn("vayu_cam_uw", &g_uw, sizeof(g_uw));
	PE_parse_boot_argn("vayu_cam_uw_pin", &g_uw_pin, sizeof(g_uw_pin));
	if (g_cam == 2) {
		g_both = true;
		g_cam = 0;
	} else if (g_cam == 3) {
		/*
		 * Step 4 on the ultrawide alone: the same one-frame test the other two cameras have
		 * (chip id, the vendor table, CSIPHY0 -> CSID-lite 0 RDI 0 -> IFE-lite 0 WM0), for the
		 * bring-up's first control line. Without vayu_cam_uw=1 the row is not there.
		 */
		g_cam = 2;
		if (!g_uw) {
			printf("vayu-camera: vayu_camera_cam=3 (the ultrawide) needs vayu_cam_uw=1: using the rear IMX582\n");
			g_cam = 0;
		}
	} else if (g_cam > 3) {
		printf("vayu-camera: vayu_camera_cam=%u is not 0 (rear IMX582), 1 (front S5K3T2), 2 (both) or 3 "
		    "(the ultrawide OV8856): using 0\n", g_cam);
		g_cam = 0;
	}
	/*
	 * vayu_cam_uw_lanes=2|4: the ultrawide's data lanes, one variable a run. The vendor modules say
	 * laneAssign 0x10 (two lanes, 0 and 1) and that is the default; 4 is the falsifier -- the same
	 * sensor driven the way the IMX582 and the S5K3T2 are (lane cfg 0x3210, CSIPHY 0xd5).
	 */
	PE_parse_boot_argn("vayu_cam_uw_lanes", &g_uw_lanes, sizeof(g_uw_lanes));
	if (g_uw && g_uw_lanes == 4) {
		cam_streams[2].lanes = 4;
		cam_streams[2].lane_cfg = 0x3210;
		cam_streams[2].lane_mask = CSIPHY_LANE_ENABLE;
		printf("vayu-camera: vayu_cam_uw_lanes=4: the ultrawide as four lanes (cfg 0x3210, CSIPHY %#x), "
		    "against its module's laneAssign 0x10\n", cam_streams[2].lane_mask);
	} else if (g_uw && g_uw_lanes != 0 && g_uw_lanes != 2) {
		printf("vayu-camera: vayu_cam_uw_lanes=%u is not 2 or 4: using the module's two lanes\n",
		    g_uw_lanes);
	}
	/*
	 * vayu_cam_uw_fix=1 and vayu_cam_front_fix=1: the ultrawide's and the front camera's own
	 * exposure, gain and timing registers (see the top of this file). Both off by default: with
	 * neither, every line below behaves as it did.
	 */
	PE_parse_boot_argn("vayu_cam_uw_fix", &g_uw_fix, sizeof(g_uw_fix));
	PE_parse_boot_argn("vayu_cam_front_fix", &g_front_fix, sizeof(g_front_fix));
	{
		uint32_t cam_f15 = 0;
		if (PE_parse_boot_argn("vayu_cam_f15", &cam_f15, sizeof(cam_f15)) && cam_f15 != 0) {
			if (cam_f15 >= 2) { g_imx582_ghold = 1; }
			g_ae_long = 1;
		}
	PE_parse_boot_argn("vayu_cam_imx582_ghold", &g_imx582_ghold, sizeof(g_imx582_ghold));
	}
	PE_parse_boot_argn("vayu_cam_ae_long", &g_ae_long, sizeof(g_ae_long));
	PE_parse_boot_argn("vayu_cam_fast_still", &g_fast_still, sizeof(g_fast_still));
	if (g_fast_still != 0) {
		printf("vayu-camera: vayu_cam_fast_still=%u: warm same-sensor mode switch enabled\n", g_fast_still);
	}
	{
		uint32_t f38 = 0;
		if (PE_parse_boot_argn("vayu_f38", &f38, sizeof(f38)) && f38 != 0) {
			g_cam_session_fix = 1;
			g_cam_ddr_hold = 1;
		}
		PE_parse_boot_argn("vayu_cam_session_fix", &g_cam_session_fix, sizeof(g_cam_session_fix));
		PE_parse_boot_argn("vayu_cam_ddr_hold", &g_cam_ddr_hold, sizeof(g_cam_ddr_hold));
		PE_parse_boot_argn("vayu_cam_idle_ms", &g_cam_idle_ms, sizeof(g_cam_idle_ms));
		if (g_cam_idle_ms != 0) {
			if (g_cam_idle_ms < 500) g_cam_idle_ms = 500;
			if (g_cam_idle_ms > 30000) g_cam_idle_ms = 30000;
		}
		PE_parse_boot_argn("vayu_cam_switch_ms", &g_cam_switch_ms, sizeof(g_cam_switch_ms));
		if (g_cam_switch_ms != 0) {
			if (g_cam_switch_ms < 1000) g_cam_switch_ms = 1000;
			if (g_cam_switch_ms > 30000) g_cam_switch_ms = 30000;
		}
		if (g_cam_session_fix != 0 || g_cam_ddr_hold != 0 || g_cam_idle_ms != 0 || g_cam_switch_ms != 0) {
			printf("vayu-camera: f38: session_fix=%u ddr_hold=%u idle_ms=%u switch_ms=%u\n",
			    g_cam_session_fix, g_cam_ddr_hold, cam_effective_idle_ms(), cam_effective_switch_ms());
		}
	}
	if (g_ae_long != 0) {
		printf("vayu-camera: vayu_cam_ae_long=%u: stills sessions honor AE 0x0340 long frame\n", g_ae_long);
	}
	PE_parse_boot_argn("vayu_cam_front_orient", &g_front_orient, sizeof(g_front_orient));
	if (g_front_orient > 3) {
		printf("vayu-camera: vayu_cam_front_orient=%u is not 0 (none), 1 (mirror), 2 (flip) or 3 "
		    "(both): the sensor's own stays\n", g_front_orient);
		g_front_orient = 0;
	}
	if (g_uw_fix && !g_uw) {
		printf("vayu-camera: vayu_cam_uw_fix=1: the ultrawide is still not there (needs vayu_cam_uw=1); "
		    "its fixes wait for it\n");
	}
	if (g_front_fix) {
		printf("vayu-camera: vayu_cam_front_fix=1: the front S5K3T2's exposure and gain in SMIA's pair "
		    "with the frame its own 0x0340 gives, its PLL/frame/line registers re-read after the vendor "
		    "tables, the settle count from the mode's own lane rate%s\n",
		    g_front_orient != 0 ? ", and its image orientation 0x0101" : "");
	}
	if (g_uw_fix) {
		printf("vayu-camera: vayu_cam_uw_fix=1: the ultrawide OV8856's exposure in 0x3500..0x3502 and "
		    "its gain in 0x3508/0x3509 (4x from the start, clamped to its own 0x380e frame and to its "
		    "gain's ceiling), its PLL/MIPI/timing registers re-read after the vendor tables, the settle "
		    "count from the mode's own lane rate\n");
	}
	if (g_uw) {
		printf("vayu-camera: vayu_cam_uw=%u: the ultrawide OV8856 is the third camera (sensor 3, CSIPHY0, "
		    "%ux%u usual / %ux%u full, %u lane(s), lane cfg %#x); gpio 94 (its VANA-EN): %s\n", g_uw,
		    cam_streams[2].modes[0].width, cam_streams[2].modes[0].height,
		    cam_streams[2].modes[1].width, cam_streams[2].modes[1].height,
		    cam_streams[2].lanes, cam_streams[2].lane_cfg,
		    g_uw_pin ? "driven here (vayu_cam_uw_pin=1)" : "only if the loader set it up");
	}
	g_stream = &cam_streams[g_cam];

	if (g_level == 4 || g_level == 6) {
		/*
		 * Step 4's and step 6's CSIPHY timer runs from PLL0's even output: it cannot use XO.
		 * (Step 4's line is unchanged; step 6 says its own step number.)
		 */
		g_clk = 1;
		printf("vayu-camera: step %u: vayu_camera_clk forced to 1 (camcc PLL0)\n", g_level);
	}
	if (kernel_thread_start(vayu_camera_thread, NULL, &thread) != KERN_SUCCESS) {
		printf("vayu-camera: the probe's thread cannot be started\n");
		return;
	}
	thread_deallocate(thread);
}

/* The tee (see the top): printf's text, then the same bytes into the loader's log. */
#undef printf
static int
cam_printf(const char *format, ...)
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
	if (ml_get_interrupts_enabled()) {        /* (not on the way out: loader_return runs with interrupts off) */
		printf("%s", line);
	}
	return length;
}
