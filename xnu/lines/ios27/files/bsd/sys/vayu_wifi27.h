/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * The VAYU Wi-Fi port on xnu-12377: its one switch, and the half of its 8796 dependencies this tree does not have yet.
 *
 * Boot-arg vayu_wifi27=1 (default 0) turns the port on; the hook that runs it needs vayu27=1 as well (sys/vayu_12377_abi.h,
 * rule 2), and each stage keeps the 8796 boot argument it had (vayu_wifi=, vayu_wifi_ce=, vayu_wifi_smmu=,
 * vayu_wifi_scan=, vayu_wifi_join=, vayu_wifi_dhcp= ...). Without vayu_wifi27=1: no register is mapped, no thread is
 * started, no DMA is taken -- vayu_wifi27_start() says so in one line and returns, and the kernel is the base tree.
 *
 * WHAT IS HERE AND WHAT IS NOT. The station stack of the 8796 line comes over whole: sys/vayu_wifi*.h and
 * bsd/dev/vayu_wifi*.c (the SMMU context, the copy engines, HTC, WMI, HTT/scan, the station, RSN, and the data path on
 * en0), with bsd/dev/hakios.sta.c and bsd/dev/hakios.apple80211.c above them. Three things it stood on are other
 * subsystems of the 8796 line and are not on this tree; their entry points are declared at the bottom of this header,
 * that the tree links and nothing is touched:
 *
 *   sys/vayu_pas.h   the modem's side of the SoC: the shared memory (vayu_smem_*), RPMh (vayu_rpmh_*) and the
 *                    always-on processor's mailbox (vayu_aop_send), QRTR on GLINK (vayu_qrtr_*), and TrustZone's
 *                    MEM_PROT_ASSIGN for the radio's memory (vayu_scm_assign_msa). bsd/dev/vayu_pas.c.
 *   sys/hakios.net.h the interface en0 is made on, bsd/dev/hakios.net.c: this tree has Scion's header and no file
 *                    behind it for VAYU. sys/hakios.qmi.h + bsd/dev/hakios.qmi.c, the QMI helpers, are ported with this
 *                    work (they are pure software); their transport IS the QRTR above, so a QMI handle cannot open
 *                    until the modem side is ported.
 *   hakios.lx_*()    the 8796 line's Linux-driver host (bsd/dev/hakios.lx.c) and hakios_image_file() of hakios.image.c.
 *                    hakios_image_file() is ported here (a directory of the root filesystem: vayu_wifi_fw_dir), the
 *                    four hakios_lx_*() are not: the station stack below does not use them.
 *
 * A gap is not worked around: the driver that needs one of these says which line it stopped at, and stops. When a
 * port brings the real symbol, its definition wins over the weak one in bsd/dev/vayu_wifi27_deps.c.
 */
#ifndef _SYS_VAYU_WIFI27_H_
#define _SYS_VAYU_WIFI27_H_

#ifdef KERNEL

#include <stdbool.h>
#include <stdint.h>
#include <sys/cdefs.h>
#include <sys/types.h>
#include <mach/mach_types.h>
#include <sys/hakios.qrtr.h>    /* struct hakios_qrtr_port, struct hakios_qrtr_ops (APSL, the 8796 line) */

__BEGIN_DECLS

/* vayu27=1 and vayu_wifi27=1: the whole port. Read once. */
bool vayu_wifi27_enabled(void);
/* bsd/dev/vayu_wifi27_deps.c: one line for the log, once, when a caller finds a dependency missing */
bool vayu_wifi27_gap(const char *what);
/* VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, wifi27, vayu_wifi27_start): nothing without vayu_wifi27=1 */
void vayu_wifi27_start(void);

/* ---- what the station stack asks of subsystems that are not on this tree ----
 * ported its definitions and these agree to the letter.
 */

/* vayu_pas.h:88-97,115,118,124 (bsd/dev/vayu_pas.c) */
uint32_t vayu_smem_item(uint16_t host, uint32_t item, uint32_t *size);
bool     vayu_smem_peek(uint64_t offset, void *to, uint32_t size);
void     vayu_smem_census(const char *who, uint16_t host);
uint32_t vayu_smem_word(uint32_t offset);
void     vayu_smem_poke(uint32_t offset, uint32_t value);
bool     vayu_aop_send(const char *text);
bool     vayu_rpmh_vote(const char *const names[], unsigned count, uint32_t level);
uint32_t vayu_rpmh_address(const char *name);
bool     vayu_rpmh_send(const uint32_t addresses[], const uint32_t values[], unsigned count, const char *who);
/* vayu_pas.h:124: TrustZone MEM_PROT_ASSIGN for the MSA (HLOS -> the modem's VMID, 0x18[, 0x19]) */
int      vayu_scm_assign_msa(uint64_t physical, uint64_t size, bool secure);

/* vayu_pas.h:203-236: one QRTR router, and the QMI helpers' transport (sys/hakios.qrtr.h) */
struct vayu_qrtr;                       /* vayu_pas.c's; only ever a pointer here */
void     vayu_qrtr_attach(struct vayu_qrtr *q);
void     vayu_qrtr_detach(struct vayu_qrtr *q);
int      vayu_qrtr_publish(struct hakios_qrtr_port *port, uint32_t service, uint32_t version, uint32_t instance);
uint32_t vayu_qrtr_port_number(const struct hakios_qrtr_port *port);
extern const struct hakios_qrtr_ops vayu_qrtr_ops;

/* bsd/dev/hakios.lx.c: the kernel's radio driver host (ath11k over hakios.lx). hakios.wifi.c asks for it. */
int      hakios_lx_prepare(void);
int      hakios_lx_start(void);
void     hakios_lx_stop(void);
void     hakios_lx_net_early(void);

/* bsd/dev/memdev.c on the 8796 line, where a program of userland could read the kernel's own memory (the "xl" tool);
 * hakios.wifi.c names it. Not on this tree. */
int      mdevgetkernelrange(dev_t dev, vm_offset_t *base, uint64_t *size);

/* ---- hakios_image_file(): a firmware file, from a directory of the root filesystem ----
 * The 8796 line read it from fw/ of its small boot image (hakios.image.c); this tree's boot image has no such
 * directory (PORTING.md, A-K1), so bsd/dev/vayu_wifi27_deps.c reads /private/var/hakios/wifi/<name> instead -- the way
 * bsd/dev/starlte_wifi.c answers starlte_fw.c, and never freed, so that a driver may keep the pointer. vayu_wifi_fw_dir
 * takes another directory, vayu_wifi_fw_wait=<s> (default 120) is how long a request waits for the root filesystem.
 * NULL when the file is not there, or when vayu_wifi27=1 is not set. The API is hakios.input.h's (same signature,
 * Scion's starlte_fw.c has the strong one under scion_exynos; this one is weak so that the two never collide).
 */
const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);

__END_DECLS

#endif /* KERNEL */

#endif /* _SYS_VAYU_WIFI27_H_ */
