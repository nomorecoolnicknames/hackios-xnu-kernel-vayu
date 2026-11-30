/*
 * Copyright (c) 2026 HakiOS (vayu port). All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file is distributed under the terms of the Apple Public Source License Version 2.0 (APSL-2.0), as the rest of
 * this tree; see APPLE_LICENSE at the top of the tree.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * VAYU: RPMh votes for the drivers that ask the resource power manager for a regulator (sys/vayu_rpmh.h).
 *
 * command database at 0x85f20000 and its TCS offsets) and bsd/dev/vayu_cpufreq.c:505-651 in this tree (the same
 * command database read through ml_io_map_wcomb, and the one active-only request in slot set 0 that vayu_qup_spi.c has
 * run on this phone). The TCS lock is vayu_rsc_tcs_lock() (bsd/dev/vayu_locks.c, the one owner of that slot).
 *
 * What is written: TCS 0's command words and its control, enable and IRQ registers, all inside 0x18220d00..0x18220dff.
 * Nothing else is touched -- no PMIC register, no pin, no clock -- and the resource that answers is the RPMh's.
 */
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include <sys/hakios.xnu.h>
#include <sys/vayu_locks.h>
#include <sys/vayu_rpmh.h>

/* The boot loader's RPMh command database (cmd-db): vendor sm8150.dtsi's "qcom,cmd-db@c3f000c" reaches it, and
 * bsd/dev/vayu_cpufreq.c uses the same physical address; boot-arg vayu_cmd_db overrides it. */
#define RPMH_CMD_DB_PHYS        0x85f20000UL
#define RPMH_CMD_DB_SIZE        0x20000UL

struct rpmh_cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct rpmh_cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct rpmh_cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct rpmh_cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

/* TCS 0 of the apps RSC: the offsets bsd/dev/vayu_cpufreq.c:531-546 and vayu_qup_spi.c use (0x18220d00, 0x1000). */
#define RPMH_TCS_PHYS           0x18220d00UL
#define RPMH_TCS_SIZE           0x1000UL
#define TCS_IRQ_ENABLE          0x00
#define TCS_IRQ_STATUS          0x04
#define TCS_IRQ_CLEAR           0x08
#define TCS_WAIT_FOR_CMPL       0x10
#define TCS_CONTROL             0x14
#define TCS_AMC_ENABLE          (1u << 16)
#define TCS_AMC_TRIGGER         (1u << 24)
#define TCS_STATUS              0x18            /* nonzero: idle */
#define TCS_CMD_ENABLE          0x1c
#define TCS_CMD_MSGID(n)        (0x30 + 20 * (n))
#define TCS_CMD_ADDR(n)         (0x34 + 20 * (n))
#define TCS_CMD_DATA(n)         (0x38 + 20 * (n))
#define TCS_CMD_STATUS(n)       (0x3c + 20 * (n))
/* len 8 | RESP_REQ bit 8 | WRITE bit 16 (rpmh-rsc.c:89-91); the 8796 line's MSGID_WRITE_WAITED. */
#define CMD_MSGID_WRITE_4       0x10108

#define RPMH_TRY_US             100             /* between two looks at the done bit: nothing is held while waiting */
#define RPMH_TRIES              2000            /* 200 ms at most for one request */
#define RPMH_MAX_COMMANDS       4               /* TCS 0 has four command words (vayu_pas.c:1147) */

static const struct rpmh_cmd_db_header *g_cmd_db;
static vm_offset_t g_tcs;

/* One wait that does not sleep: the TCS lock is held by the caller, and a sleeper would sit on the apps RSC's one
 * command slot across a scheduler tick (vayu_rsc_tcs_lock(), sys/vayu_locks.h). */
static void
rpmh_spin_us(uint32_t us)
{
	uint64_t deadline;

	clock_interval_to_deadline(us, NSEC_PER_USEC, &deadline);
	while (mach_absolute_time() < deadline) {
	}
}

static const struct rpmh_cmd_db_header *
rpmh_cmd_db(void)
{
	uint64_t phys = RPMH_CMD_DB_PHYS;

	if (g_cmd_db != NULL) {
		return g_cmd_db;
	}
	(void)PE_parse_boot_argn("vayu_cmd_db", &phys, sizeof(phys));
	if (phys == 0) {
		printf("VAYU RPMH: vayu_cmd_db=0: the command database is not read\n");
		return NULL;
	}
	g_cmd_db = (const struct rpmh_cmd_db_header *)ml_io_map_wcomb((vm_offset_t)phys, RPMH_CMD_DB_SIZE);
	if (g_cmd_db == NULL) {
		printf("VAYU RPMH: no command database at %#llx\n", (unsigned long long)phys);
	}
	return g_cmd_db;
}

/* The resource's 32-bit command address in the database; 0: not there. Every slave's kind is searched, as the 8796
 * line did (a regulator and a bus clock manager live in different ones). */
uint32_t
vayu_rpmh_address(const char *name)
{
	const struct rpmh_cmd_db_header *db = rpmh_cmd_db();
	char id[8] = { 0 };

	if (db == NULL || name == NULL) {
		return 0;
	}
	memcpy(id, name, strnlen(name, sizeof(id)));   /* (a cmd-db id fills all 8 bytes with no NUL: "lnbclka2") */
	for (unsigned s = 0; s < 8; s++) {
		const struct rpmh_cmd_db_slave *slave = &db->slave[s];
		const struct rpmh_cmd_db_entry *entry;

		if (slave->id == 0 || slave->header_offset >= RPMH_CMD_DB_SIZE - 0x1000 || slave->count > 512) {
			continue;
		}
		entry = (const struct rpmh_cmd_db_entry *)(db->data + slave->header_offset);
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) != 0) {
				continue;
			}
			if ((unsigned)slave->data_offset + entry[i].offset + entry[i].length > RPMH_CMD_DB_SIZE - 0x1000) {
				return 0;
			}
			return entry[i].address;
		}
	}
	return 0;
}

/* One active-only request in command slot set 0 and the wait until RPMh has done it, as vayu_qup_spi.c and
 * bsd/dev/vayu_cpufreq.c:595-651 do; the lock is the caller's. */
static bool
rpmh_ask(vm_offset_t tcs, const uint32_t *address, const uint32_t *values, unsigned count)
{
	uint32_t irq_enable;
	bool idle = false, done = false;

	irq_enable = *(volatile uint32_t *)(tcs + TCS_IRQ_ENABLE);
	for (unsigned i = 0; i < RPMH_TRIES; i++) {
		if (*(volatile uint32_t *)(tcs + TCS_STATUS) != 0) {
			idle = true;
			break;
		}
		rpmh_spin_us(RPMH_TRY_US);
	}
	if (!idle) {
		/* somebody else's request is in flight: touch nothing of theirs */
		printf("VAYU RPMH: the command slot stays busy (status %#x, control %#x): nothing written\n",
		    *(volatile uint32_t *)(tcs + TCS_STATUS), *(volatile uint32_t *)(tcs + TCS_CONTROL));
		return false;
	}
	*(volatile uint32_t *)(tcs + TCS_CONTROL) &= ~TCS_AMC_TRIGGER;
	*(volatile uint32_t *)(tcs + TCS_CONTROL) &= ~TCS_AMC_ENABLE;
	*(volatile uint32_t *)(tcs + TCS_IRQ_CLEAR) = 1;
	for (unsigned i = 0; i < count; i++) {
		*(volatile uint32_t *)(tcs + TCS_CMD_MSGID(i)) = CMD_MSGID_WRITE_4;
		*(volatile uint32_t *)(tcs + TCS_CMD_ADDR(i)) = address[i];
		*(volatile uint32_t *)(tcs + TCS_CMD_DATA(i)) = values[i];
	}
	*(volatile uint32_t *)(tcs + TCS_WAIT_FOR_CMPL) = (1u << count) - 1;
	*(volatile uint32_t *)(tcs + TCS_CMD_ENABLE) = (1u << count) - 1;
	*(volatile uint32_t *)(tcs + TCS_IRQ_ENABLE) = irq_enable | 1;  /* the status follows the enable; nothing routes it */
	*(volatile uint32_t *)(tcs + TCS_CONTROL) = TCS_AMC_ENABLE;
	*(volatile uint32_t *)(tcs + TCS_CONTROL) = TCS_AMC_ENABLE | TCS_AMC_TRIGGER;
	for (unsigned i = 0; i < RPMH_TRIES; i++) {
		if (*(volatile uint32_t *)(tcs + TCS_IRQ_STATUS) & 1) {
			done = true;
			break;
		}
		rpmh_spin_us(RPMH_TRY_US);
	}
	if (!done) {
		/* what the slot says about each command, then the slot is left clean (the 8796 line's line) */
		printf("VAYU RPMH: no done after %u us; status %#x %#x %#x %#x\n", RPMH_TRIES * RPMH_TRY_US,
		    *(volatile uint32_t *)(tcs + TCS_CMD_STATUS(0)), *(volatile uint32_t *)(tcs + TCS_CMD_STATUS(1)),
		    *(volatile uint32_t *)(tcs + TCS_CMD_STATUS(2)), *(volatile uint32_t *)(tcs + TCS_CMD_STATUS(3)));
	}
	*(volatile uint32_t *)(tcs + TCS_CONTROL) &= ~TCS_AMC_TRIGGER;
	*(volatile uint32_t *)(tcs + TCS_CONTROL) &= ~TCS_AMC_ENABLE;
	*(volatile uint32_t *)(tcs + TCS_CMD_ENABLE) = 0;
	*(volatile uint32_t *)(tcs + TCS_WAIT_FOR_CMPL) = 0;
	*(volatile uint32_t *)(tcs + TCS_IRQ_CLEAR) = 1;
	*(volatile uint32_t *)(tcs + TCS_IRQ_ENABLE) = irq_enable;
	return done;
}

bool
vayu_rpmh_send(const uint32_t addresses[], const uint32_t values[], unsigned count, const char *who)
{
	enum vayu_rsc_tcs_result held;
	bool done;

	if (count == 0 || count > RPMH_MAX_COMMANDS) {
		printf("VAYU RPMH: %s asks for %u commands: one to %u at a time: not asked\n", who, count,
		    RPMH_MAX_COMMANDS);
		return false;
	}
	for (unsigned i = 0; i < count; i++) {
		if (addresses[i] == 0) {
			printf("VAYU RPMH: %s: the address of command %u is 0: not asked\n", who, i);
			return false;
		}
	}
	if (g_tcs == 0) {
		g_tcs = ml_io_map(RPMH_TCS_PHYS, RPMH_TCS_SIZE);        /* (mapping may sleep: not under the lock) */
		if (g_tcs == 0) {
			printf("VAYU RPMH: %s: TCS 0 at %#lx cannot be mapped: not asked\n", who, (unsigned long)RPMH_TCS_PHYS);
			return false;
		}
	}
	held = vayu_rsc_tcs_lock(who);
	if (held == VAYU_RSC_TCS_FAILED) {
		printf("VAYU RPMH: %s: TCS 0 was not taken: nothing is written\n", who);
		return false;
	}
	done = rpmh_ask(g_tcs, addresses, values, count);
	if (held == VAYU_RSC_TCS_HELD) {
		vayu_rsc_tcs_unlock();
	}
	if (!done) {
		printf("VAYU RPMH: %s: the request did not report done\n", who);
	}
	return done;
}
