/*
 * vayu_vsed.c - Userland Virtual SE (NFCEE) ETSI TS 102 622 HCI Admin responder (f20).
 * Exits 0 immediately if vayu_nfc_vse=0/absent.
 * Wire format with MiniAppleStockholm.cpp com.vayu.vse:
 *   Kernel -> Daemon: [0x01][hcp payload...]
 *   Daemon -> Kernel: [0x01][hcp response...]
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#define SYSPROTO_CONTROL 2
#define AF_SYS_CONTROL 2
#define MAX_KCTL_NAME 96
struct ctl_info { uint32_t ctl_id; char ctl_name[MAX_KCTL_NAME]; };
struct sockaddr_ctl { uint8_t sc_len; uint8_t sc_family; uint16_t ss_sysaddr; uint32_t sc_id; uint32_t sc_unit; uint32_t sc_reserved[5]; };
#define CTLIOCGINFO _IOWR('N', 3, struct ctl_info)
#include <sys/sysctl.h>
#include <unistd.h>

#define VSE_CTL_NAME "com.vayu.vse"
#define VSE_MAX_FRAME 512

static uint8_t g_next_pipe = 0x02;
static uint8_t g_session_id[8] = { 0x48, 0x41, 0x4b, 0x49, 0x4f, 0x53, 0x00, 0x01 };
static uint8_t g_whitelist[16] = { 0x00, 0x01, 0x02 };
static size_t  g_whitelist_len = 3;
static uint8_t g_host_list[16] = { 0x00, 0x01, 0xc0 };
static size_t  g_host_list_len = 3;

static void
log_hex(const char *dir, const uint8_t *buf, size_t len)
{
	fprintf(stderr, "vayu_vsed: %s hcp [%zu]", dir, len);
	for (size_t i = 0; i < len && i < 32; i++) {
		fprintf(stderr, " %02x", buf[i]);
	}
	fprintf(stderr, "\n");
}

static bool
bootarg_nonzero(const char *name)
{
	char buf[8192];
	size_t len = sizeof(buf), nlen = strlen(name);
	if (sysctlbyname("kern.bootargs", buf, &len, NULL, 0) != 0 || len == 0) return false;
	if (len >= sizeof(buf)) len = sizeof(buf) - 1;
	buf[len] = '\0';
	char *p = buf;
	while (*p) {
		while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
		if (!*p) break;
		char *e = p;
		while (*e && *e != ' ' && *e != '\t' && *e != '\n' && *e != '\r') e++;
		size_t tlen = (size_t)(e - p);
		if (tlen > nlen && strncmp(p, name, nlen) == 0 && p[nlen] == '=') {
			char *stop = NULL;
			unsigned long v = strtoul(p + nlen + 1, &stop, 0);
			if (stop != p + nlen + 1 && v != 0) return true;
		}
		p = e;
	}
	return false;
}

static size_t
hcp_handle(const uint8_t *cmd, size_t clen, uint8_t *rsp, size_t rcap)
{
	if (clen < 2 || rcap < 32) return 0;
	uint8_t hdr = cmd[0];
	uint8_t pipe = hdr & 0x7f;
	uint8_t type = (cmd[1] >> 6) & 0x03;
	uint8_t ins = cmd[1] & 0x3f;
	/* Only answer COMMAND (type==0) packets; ignore responses/events without echoing */
	if (type != 0) return 0;
	rsp[0] = (uint8_t)(0x80 | pipe); /* CB=1, same pipe */

	switch (ins) {
	case 0x03: /* ANY_OPEN_PIPE */
	case 0x04: /* ANY_CLOSE_PIPE */
		rsp[1] = 0x80; /* ANY_OK */
		return 2;
	case 0x02: { /* ANY_GET_PARAMETER */
		uint8_t tag = clen >= 3 ? cmd[2] : 0x00;
		rsp[1] = 0x80;
		if (pipe == 0x01) { /* Admin gate */
			switch (tag) {
			case 0x01: memcpy(rsp + 2, g_session_id, 8); return 10; /* SESSION_IDENTITY */
			case 0x02: rsp[2] = 0x10; return 3;                      /* MAX_PIPE */
			case 0x03: memcpy(rsp + 2, g_whitelist, g_whitelist_len); return 2 + g_whitelist_len;
			case 0x04: memcpy(rsp + 2, g_host_list, g_host_list_len); return 2 + g_host_list_len;
			default:   rsp[1] = 0x82; return 2;
			}
		} else { /* Identity Management / generic pipe */
			switch (tag) {
			case 0x01: rsp[2] = 0x01; rsp[3] = 0x00; rsp[4] = 0x00; return 5; /* VERSION_SW */
			case 0x02: rsp[2] = 0x01; rsp[3] = 0x00; rsp[4] = 0x00; return 5; /* VERSION_HW */
			case 0x03: memcpy(rsp + 2, "HakiOS", 6); return 8;                /* VENDOR_NAME */
			case 0x04: rsp[2] = 0x01; return 3;                               /* MODEL_ID */
			case 0x05: rsp[2] = 0x01; return 3;                               /* HCI_VERSION */
			case 0x06: rsp[2] = 0x05; rsp[3] = 0x10; rsp[4] = 0x20; return 5; /* GATES_LIST */
			default:   rsp[1] = 0x82; return 2;
			}
		}
	}
	case 0x01: { /* ANY_SET_PARAMETER */
		if (pipe == 0x01 && clen >= 4) {
			uint8_t tag = cmd[2];
			size_t vlen = clen - 3;
			if (tag == 0x01 && vlen == 8) {
				memcpy(g_session_id, cmd + 3, 8);
			} else if (tag == 0x03 && vlen <= sizeof(g_whitelist)) {
				memcpy(g_whitelist, cmd + 3, vlen);
				g_whitelist_len = vlen;
			} else if (tag == 0x04 && vlen <= sizeof(g_host_list)) {
				memcpy(g_host_list, cmd + 3, vlen);
				g_host_list_len = vlen;
			}
		}
		rsp[1] = 0x80;
		return 2;
	}
	case 0x10: { /* ADM_CREATE_PIPE */
		uint8_t pid = g_next_pipe++;
		if (g_next_pipe > 0x0f) g_next_pipe = 0x02;
		rsp[1] = 0x80;
		/* ETSI TS 102 622 ADM_CREATE_PIPE response: [src_host, src_gate, dst_host, dst_gate, pipe_id] if 4-byte cmd */
		if (clen >= 6) {
			rsp[2] = cmd[2];
			rsp[3] = cmd[3];
			rsp[4] = cmd[4];
			rsp[5] = cmd[5];
			rsp[6] = pid;
			return 7;
		}
		rsp[2] = pid;
		return 3;
	}
	case 0x11: /* ADM_DELETE_PIPE */
	case 0x12: /* ADM_NOTIFY_PIPE_CREATED */
	case 0x13: /* ADM_NOTIFY_PIPE_DELETED */
	case 0x15: /* ADM_NOTIFY_ALL_PIPE_CLEARED */
		rsp[1] = 0x80;
		return 2;
	case 0x14: /* ADM_CLEAR_ALL_PIPE */
		g_next_pipe = 0x02;
		rsp[1] = 0x80;
		return 2;
	default:
		rsp[1] = 0x82; /* ANY_E_CMD_NOT_SUPPORTED */
		return 2;
	}
}

int
main(void)
{
	if (!bootarg_nonzero("vayu_nfc_vse")) return 0;

	int fd = socket(PF_SYSTEM, SOCK_DGRAM, SYSPROTO_CONTROL);
	if (fd < 0) { fprintf(stderr, "vayu_vsed: socket: %s\n", strerror(errno)); return 1; }

	struct ctl_info ci;
	memset(&ci, 0, sizeof(ci));
	strlcpy(ci.ctl_name, VSE_CTL_NAME, sizeof(ci.ctl_name));
	int ctl_rc = -1;
	for (int tries = 0; tries < 30; tries++) {
		ctl_rc = ioctl(fd, CTLIOCGINFO, &ci);
		if (ctl_rc == 0) break;
		usleep(500000);
	}
	if (ctl_rc < 0) {
		fprintf(stderr, "vayu_vsed: CTLIOCGINFO(%s): %s\n", VSE_CTL_NAME, strerror(errno));
		close(fd);
		return 1;
	}
	struct sockaddr_ctl sc;
	memset(&sc, 0, sizeof(sc));
	sc.sc_len = sizeof(sc);
	sc.sc_family = AF_SYSTEM;
	sc.ss_sysaddr = AF_SYS_CONTROL;
	sc.sc_id = ci.ctl_id;
	sc.sc_unit = 0;
	if (connect(fd, (struct sockaddr *)&sc, sizeof(sc)) < 0) {
		fprintf(stderr, "vayu_vsed: connect(%s): %s\n", VSE_CTL_NAME, strerror(errno));
		close(fd);
		return 1;
	}
	fprintf(stderr, "vayu_vsed: connected to %s (ctl_id=%u)\n", VSE_CTL_NAME, ci.ctl_id);
	fflush(stderr);

	uint8_t rx[VSE_MAX_FRAME], tx[VSE_MAX_FRAME];
	for (;;) {
		ssize_t n = recv(fd, rx, sizeof(rx), 0);
		if (n < 0) {
			if (errno == EINTR) continue;
			fprintf(stderr, "vayu_vsed: recv: %s\n", strerror(errno));
			break;
		}
		if (n < 3 || rx[0] != 0x01) continue;
		log_hex("RX", rx + 1, (size_t)(n - 1));
		size_t rlen = hcp_handle(rx + 1, (size_t)(n - 1), tx + 1, sizeof(tx) - 1);
		if (rlen == 0) continue;
		tx[0] = 0x01;
		ssize_t s = send(fd, tx, 1 + rlen, 0);
		log_hex("TX", tx + 1, rlen);
		(void)s;
		fflush(stderr);
	}
	close(fd);
	return 0;
}
