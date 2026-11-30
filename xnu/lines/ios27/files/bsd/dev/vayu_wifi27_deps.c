/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 *
 *   - vayu_wifi27_start(), the VAYU_HOOK of the port. Boot-arg vayu_wifi27=1 (default 0), and vayu27=1 to run the hook
 *     at all. Without them the line says so and returns: nothing is mapped, started or written, and the kernel is the
 *     base tree.
 *   - the weak answers for the three subsystems the 8796 station stack stood on that are not on this tree: vayu_pas.c's
 *     shared memory / RPMh / AOP / QRTR / TrustZone-MSA (sys/vayu_pas.h there), hakios.lx.c, and memdev.c's kernel-memory
 *     range. Each says which line it is and returns "not here"; not one of them touches hardware, allocates or starts a
 *     thread. A port that brings the real thing defines the same symbol and the strong definition wins.
 *   - hakios_image_file(), which on the 8796 line was a directory of the small boot image (hakios.image.c) and here is a
 *     directory of the root filesystem: /private/var/hakios/wifi/<name>, never freed. vayu_wifi_fw_dir=<dir> takes
 *     another one, vayu_wifi_fw_wait=<s> (default 120) is how long a request waits for the root filesystem.
 *
 * The hook's own start: on the 8796 line the station stack was started by vayu_modem.c once QRTR over GLINK was up
 * (vayu_wifi_start() of bsd/dev/vayu_wifi.c). That caller is the modem port's, not this one's, so with the transport
 * missing (vayu_qrtr_ops, weak below) the Wi-Fi stays where it is: the hook says exactly that, and starts nothing.
 */
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/hakios.input.h>
#include <sys/hakios.net.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/vayu_12377_abi.h>
#include <sys/vayu_wifi27.h>
#include <sys/vnode.h>
#include <sys/vnode_internal.h>

extern void IOSleep(unsigned int milliseconds);

static const char wifi27_tag[] = "VAYU WIFI27";

/* ---- the port's switch and its one line per gap ------------------------------------------------- */

/*
 * Read once: vayu27=1 runs the hooks, vayu_wifi27=1 runs this port. A second boot argument so that the diagnostic
 * kernel that runs the other vayu ports can leave the radio alone (sys/vayu_12377_abi.h, rule 2).
 */
bool
vayu_wifi27_enabled(void)
{
	static int known = -1;

	if (known < 0) {
		known = (vayu27_enabled() && vayu_arg("vayu_wifi27")) ? 1 : 0;
	}
	return known == 1;
}

/* Once per missing dependency: the driver goes on with what the stub answered, and the log says why it will not work. */
bool
vayu_wifi27_gap(const char *what)
{
	static uint32_t said;

	if (said < 16) {
		said++;
		printf("%s: %s: not on this tree ; the subsystem is the modem port's (sys/vayu_wifi27.h)\n",
		    wifi27_tag, what);
	}
	return false;
}

/* ---- the 8796 subsystems that are not here (sys/vayu_wifi27.h has the prototypes and their sources) ---- */

/* bsd/dev/vayu_pas.c: the shared memory. No item is there, and nothing is read or written. */
__attribute__((weak)) uint32_t
vayu_smem_item(__unused uint16_t host, __unused uint32_t item, __unused uint32_t *size)
{
	(void)vayu_wifi27_gap("vayu_smem_item");
	if (size != NULL) {
		*size = 0;
	}
	return 0;
}

__attribute__((weak)) bool
vayu_smem_peek(__unused uint64_t offset, __unused void *to, __unused uint32_t size)
{
	return vayu_wifi27_gap("vayu_smem_peek");
}

__attribute__((weak)) void
vayu_smem_census(__unused const char *who, __unused uint16_t host)
{
	(void)vayu_wifi27_gap("vayu_smem_census");
}

__attribute__((weak)) uint32_t
vayu_smem_word(__unused uint32_t offset)
{
	(void)vayu_wifi27_gap("vayu_smem_word");
	return 0;
}

__attribute__((weak)) void
vayu_smem_poke(__unused uint32_t offset, __unused uint32_t value)
{
	(void)vayu_wifi27_gap("vayu_smem_poke");
}

/* ... the always-on processor's mailbox, RPMh, and TrustZone's MSA assignment */
__attribute__((weak)) bool
vayu_aop_send(__unused const char *text)
{
	return vayu_wifi27_gap("vayu_aop_send");
}

__attribute__((weak)) bool
vayu_rpmh_vote(__unused const char *const names[], __unused unsigned count, __unused uint32_t level)
{
	return vayu_wifi27_gap("vayu_rpmh_vote");
}

__attribute__((weak)) uint32_t
vayu_rpmh_address(__unused const char *name)
{
	(void)vayu_wifi27_gap("vayu_rpmh_address");
	return 0;
}

__attribute__((weak)) bool
vayu_rpmh_send(__unused const uint32_t addresses[], __unused const uint32_t values[], __unused unsigned count,
    __unused const char *who)
{
	return vayu_wifi27_gap("vayu_rpmh_send");
}

__attribute__((weak)) int
vayu_scm_assign_msa(__unused uint64_t physical, __unused uint64_t size, __unused bool secure)
{
	(void)vayu_wifi27_gap("vayu_scm_assign_msa");
	return ENOTSUP;
}

/* ... QRTR on GLINK: no router, so no port of ours, no published service, and no transport for the QMI helpers. */
__attribute__((weak)) void
vayu_qrtr_attach(__unused struct vayu_qrtr *q)
{
	(void)vayu_wifi27_gap("vayu_qrtr_attach");
}

__attribute__((weak)) void
vayu_qrtr_detach(__unused struct vayu_qrtr *q)
{
}

__attribute__((weak)) int
vayu_qrtr_publish(__unused struct hakios_qrtr_port *port, __unused uint32_t service, __unused uint32_t version,
    __unused uint32_t instance)
{
	(void)vayu_wifi27_gap("vayu_qrtr_publish");
	return ENOTSUP;
}

__attribute__((weak)) uint32_t
vayu_qrtr_port_number(__unused const struct hakios_qrtr_port *port)
{
	return 0;
}

/* all four calls NULL: hakios_qmi_*() of bsd/dev/hakios.qmi.c finds no transport and says so itself */
__attribute__((weak)) const struct hakios_qrtr_ops vayu_qrtr_ops = {
	.open = NULL,
	.send = NULL,
	.lookup = NULL,
	.close = NULL,
};

/* bsd/dev/hakios.lx.c: the 8796 line's Linux-driver host. The station stack of this port does not go through it. */
__attribute__((weak)) int
hakios_lx_prepare(void)
{
	(void)vayu_wifi27_gap("hakios_lx_prepare");
	return ENOTSUP;
}

__attribute__((weak)) int
hakios_lx_start(void)
{
	(void)vayu_wifi27_gap("hakios_lx_start");
	return ENOTSUP;
}

__attribute__((weak)) void
hakios_lx_stop(void)
{
}

__attribute__((weak)) void
hakios_lx_net_early(void)
{
}

/* bsd/dev/memdev.c of the 8796 line: the kernel's own memory as a device a program of userland could read */
__attribute__((weak)) int
mdevgetkernelrange(__unused dev_t dev, __unused vm_offset_t *base, __unused uint64_t *size)
{
	(void)vayu_wifi27_gap("mdevgetkernelrange");
	return ENOTSUP;
}

/* ---- the interface en0 is made on (sys/hakios.net.h): bsd/dev/hakios.net.c, which this tree has for scion_exynos
 * only. The link is not made, and its frames are dropped; the station stack above still runs, and says so. ---- */

__attribute__((weak)) bool
hakios_net_attach(__unused const struct hakios_net_link *link)
{
	(void)vayu_wifi27_gap("hakios_net_attach (bsd/dev/hakios.net.c)");
	return false;
}

__attribute__((weak)) void
hakios_net_input(__unused const uint8_t *frame, __unused size_t length)
{
}

__attribute__((weak)) void
hakios_net_input_unit(__unused unsigned unit, __unused const uint8_t *frame, __unused size_t length)
{
}

__attribute__((weak)) void
hakios_net_link_state(__unused bool up)
{
}

__attribute__((weak)) void
hakios_net_link_state_unit(__unused unsigned unit, __unused bool up)
{
}

__attribute__((weak)) void
hakios_net_init(void)
{
}

/* ---- hakios_image_file(): a file of the radio's, from the root filesystem, kept once read ---- */

#define WIFI27_DIR_DEFAULT      "/private/var/hakios/wifi/"
#define WIFI27_FILE_LARGEST     (4u << 20)
#define WIFI27_FILES_KEPT       16

static LCK_GRP_DECLARE(wifi27_group, "vayu-wifi27");
static LCK_MTX_DECLARE(wifi27_files_lock, &wifi27_group);

static struct {
	char name[64];
	const uint8_t *data;
	uint64_t size;
} wifi27_kept[WIFI27_FILES_KEPT];

static int
wifi27_root_file(const char *path, uint8_t **data, uint64_t *size)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	off_t len = 0;
	int error, resid = 0;
	uint8_t *buffer;

	error = vnode_open(path, FREAD, 0, 0, &vp, ctx);
	if (error != 0) {
		return error;
	}
	if (vnode_vtype(vp) != VREG) {
		error = EFTYPE;
	} else if ((error = vnode_size(vp, &len, ctx)) == 0 && (len <= 0 || (uint64_t)len > WIFI27_FILE_LARGEST)) {
		error = EFBIG;
	}
	if (error == 0) {
		buffer = kalloc_data((vm_size_t)len, Z_WAITOK | Z_ZERO);
		if (buffer == NULL) {
			error = ENOMEM;
		} else if ((error = vn_rdwr(UIO_READ, vp, (caddr_t)buffer, (int)len, 0, UIO_SYSSPACE, 0,
		    vfs_context_ucred(ctx), &resid, current_proc())) != 0 || resid != 0) {
			kfree_data(buffer, (vm_size_t)len);
			error = error != 0 ? error : EIO;
		} else {
			*data = buffer;
			*size = (uint64_t)len;
		}
	}
	(void)vnode_close(vp, FREAD, ctx);
	return error;
}

/* The root filesystem, waited for at most vayu_wifi_fw_wait seconds (the radio starts before userland mounts it). */
static bool
wifi27_root_there(void)
{
	static bool said;
	uint32_t wait_s = 120;

	PE_parse_boot_argn("vayu_wifi_fw_wait", &wait_s, sizeof(wait_s));
	for (uint32_t waited = 0; rootvnode == NULLVP && waited < wait_s * 4; waited++) {
		if (!said) {
			said = true;
			printf("%s: the radio's files wait for the root filesystem (vayu_wifi_fw_wait=%u s)\n",
			    wifi27_tag, wait_s);
		}
		IOSleep(250);
	}
	return rootvnode != NULLVP;
}

/*
 * The 8796 line's hakios_image_file("fw", NAME, &size, NULL). Weak: Scion's bsd/dev/starlte_fw.c has the strong one under
 * scion_exynos, which VAYU does not build.
 */
__attribute__((weak)) const uint8_t *
hakios_image_file(__unused const char *dir, const char *name, uint64_t *size, int *disk_out)
{
	char base[96] = WIFI27_DIR_DEFAULT, path[192];
	uint8_t *data = NULL;
	uint64_t length = 0;
	int error;

	if (disk_out != NULL) {
		*disk_out = 0;
	}
	if (size != NULL) {
		*size = 0;
	}
	/* only with the port on: without vayu_wifi27=1 nobody waits for a root filesystem or reads a file here */
	if (!vayu_wifi27_enabled() || name == NULL || name[0] == 0 || strchr(name, '/') != NULL ||
	    strlen(name) >= sizeof(wifi27_kept[0].name)) {
		return NULL;
	}
	lck_mtx_lock(&wifi27_files_lock);
	for (unsigned i = 0; i < WIFI27_FILES_KEPT; i++) {
		if (wifi27_kept[i].data != NULL && strcmp(wifi27_kept[i].name, name) == 0) {
			const uint8_t *kept = wifi27_kept[i].data;

			if (size != NULL) {
				*size = wifi27_kept[i].size;
			}
			lck_mtx_unlock(&wifi27_files_lock);
			return kept;
		}
	}
	lck_mtx_unlock(&wifi27_files_lock);

	if (!wifi27_root_there()) {
		printf("%s: %s: no root filesystem\n", wifi27_tag, name);
		return NULL;
	}
	PE_parse_boot_arg_str("vayu_wifi_fw_dir", base, sizeof(base));
	snprintf(path, sizeof(path), "%s%s%s", base, base[0] != 0 && base[strlen(base) - 1] == '/' ? "" : "/", name);
	error = wifi27_root_file(path, &data, &length);
	if (error != 0) {
		printf("%s: %s: not read (errno %d)\n", wifi27_tag, path, error);
		return NULL;
	}
	printf("%s: %s: %llu bytes\n", wifi27_tag, path, length);
	lck_mtx_lock(&wifi27_files_lock);
	for (unsigned i = 0; i < WIFI27_FILES_KEPT; i++) {
		if (wifi27_kept[i].data == NULL) {
			strlcpy(wifi27_kept[i].name, name, sizeof(wifi27_kept[i].name));
			wifi27_kept[i].data = data;
			wifi27_kept[i].size = length;
			break;
		}
	}
	lck_mtx_unlock(&wifi27_files_lock);
	if (size != NULL) {
		*size = length;
	}
	return data;
}

/* ---- the port's start ---------------------------------------------------------------------------- */

/*
 * The 8796 station stack is started by the modem port (vayu_modem.c: QRTR over GLINK up, then vayu_wifi_start()), which
 * this tree does not have. So this hook does not pretend to start it: it says what it would need, once, and returns.
 * What it can be asked for is the survey of what the port would use, and that is vayu_wifi_smmu_fault()/vayu_wifi_*
 * of the driver files themselves -- they keep their own boot arguments and are reachable from the tree that has the
 * modem side.
 */
void
vayu_wifi27_start(void)
{
	if (!vayu_wifi27_enabled()) {
		printf("%s: off (vayu_wifi27=0): no register, no DMA, no thread\n", wifi27_tag);
		return;
	}
	printf("%s: on (vayu_wifi27=1): the station stack is bsd/dev/vayu_wifi*.c of the 8796 line\n", wifi27_tag);
	if (vayu_qrtr_ops.open == NULL) {
		printf("%s: the modem side (QRTR on GLINK, bsd/dev/vayu_pas.c and vayu_modem.c) is not on this tree:\n"
		    "%s: no pd-mapper, no WLAN firmware, so nothing is started and no register is touched\n",
		    wifi27_tag, wifi27_tag);
		return;
	}
	/* (the modem port's call: vayu_wifi_start(its router, listen_s) -- sys/vayu_wifi.h of the 8796 line) */
}

VAYU_HOOK(VAYU_PHASE_AFTER_DEVFS, wifi27, vayu_wifi27_start);
