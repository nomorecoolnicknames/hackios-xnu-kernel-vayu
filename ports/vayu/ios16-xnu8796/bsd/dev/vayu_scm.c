/*
 * The one lock around every TrustZone call in this kernel -- see bsd/sys/vayu_scm.h for why.
 *
 * The call itself is the same SMC64/SMC32 sequence the callers had inline before: x0 = the
 * function word, x1 = the argument type, x2..x5 = the values, x6 = the session, x7 = 0; x0 = 1
 * and x6 = the session again for as long as TrustZone says the call was interrupted, up to 100
 * times.  What is new is only the lck_mtx around it.
 *
 * The lock is declared with LCK_MTX_DECLARE, so it is initialized at compile time and can be
 * taken from the first kernel C code that runs; there is no separate "the lock is up yet" step.
 * What cannot take it is said by the caller (vayu_scm_call_atomic / vayu_scm_quiescing).
 *
 * Taken from hackios_Raphael 13145c3066 (hakios_scm_lock, xnu/files/bsd/dev/hakios.adsp.c: the
 * same one mutex around the same `scm()` in adsp, mpss, adreno and wifi).  APSL 2.0/MIT; this
 * file is new work of the same tree, no line of theirs is copied but the idea.
 */
#include <kern/locks.h>
#include <pexpert/pexpert.h>
#include <stdbool.h>
#include <stdint.h>
#include <kern/clock.h>
#include <sys/systm.h>
#include <sys/vayu_scm.h>

#define SCM_INTERRUPTED         VAYU_SCM_INTERRUPTED
#define SCM_EBUSY               (-12)
#define SCM_RETRIES_DEFAULT     100u
#define SCM_RETRIES_LONG        200000u
#define SCM_EBUSY_TRIES         30u

static LCK_GRP_DECLARE(scm_lock_group, "vayu-scm");
static LCK_MTX_DECLARE(scm_lock, &scm_lock_group);      /* one TrustZone call at a time */

static bool scm_shared = true;          /* the shared lock is in use (boot-arg vayu_scm_lock=0 turns it off) */
static bool scm_settled;                /* the boot-arg has been read */
static bool scm_leaving;                /* the kernel is on its way back to the loader: never wait for the lock */
static uint32_t scm_max_retries = SCM_RETRIES_DEFAULT;

static int32_t
scm_ask(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth,
    uint64_t *answer)
{
	uint64_t session = 0;
	uint32_t limit = scm_max_retries;

	for (uint32_t i = 0; i < limit; i++) {
		register uint64_t x0 __asm__("x0") = i == 0 ? function : SCM_INTERRUPTED;
		register uint64_t x1 __asm__("x1") = arguments;
		register uint64_t x2 __asm__("x2") = first;
		register uint64_t x3 __asm__("x3") = second;
		register uint64_t x4 __asm__("x4") = third;
		register uint64_t x5 __asm__("x5") = fourth;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6),
		    "+r" (x7) : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		session = x6;
		if (x0 != SCM_INTERRUPTED) {
			if (answer != NULL) {
				*answer = x1;
			}
			return (int32_t)x0;
		}
	}
	return (int32_t)SCM_INTERRUPTED;
}

/* (read once; two threads reading it at the same time write the same value) */
static void
scm_settings(void)
{
	uint32_t on = 1;

	if (scm_settled) {
		return;
	}
	scm_settled = true;
	if (PE_parse_boot_argn("vayu_scm_lock", &on, sizeof(on))) {
		scm_shared = on != 0;
	}
	uint32_t gf_real = 0, retries = 0;
	if (PE_parse_boot_argn("vayu_fp_gf_real", &gf_real, sizeof(gf_real)) && gf_real != 0) {
		scm_max_retries = SCM_RETRIES_LONG;
	}
	if (PE_parse_boot_argn("vayu_scm_retries", &retries, sizeof(retries)) && retries >= 100u) {
		scm_max_retries = retries;
	}
}

int32_t
vayu_scm_call(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third, uint64_t fourth,
    uint64_t *answer)
{
	int32_t result;

	scm_settings();
	if (scm_shared && !scm_leaving) {
		lck_mtx_lock(&scm_lock);
		result = scm_ask(function, arguments, first, second, third, fourth, answer);
		lck_mtx_unlock(&scm_lock);
	} else {
		result = scm_ask(function, arguments, first, second, third, fourth, answer);
	}
	return result;
}

int32_t
vayu_scm_call_atomic(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t fourth, uint64_t *answer)
{
	return scm_ask(function, arguments, first, second, third, fourth, answer);
}

/* The same sequence as scm_ask(), keeping x1..x3: the qseecom calls answer with a result, a
 * response type and a word of data (vayu_fp.c's trusted app client is the caller that needs them). */
static int32_t
scm_ask_answers(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t fourth, uint64_t answers[3])
{
	uint32_t limit = scm_max_retries;
	uint32_t ebusy_tries = (limit > SCM_RETRIES_DEFAULT && !scm_leaving) ? SCM_EBUSY_TRIES : 1u;

	for (uint32_t eb = 0; eb < ebusy_tries; eb++) {
		uint64_t session = 0;
		uint32_t intr_cnt = 0;
		int32_t res = (int32_t)SCM_INTERRUPTED;

		for (uint32_t i = 0; i < limit; i++) {
			register uint64_t x0 __asm__("x0") = (i == 0) ? function : SCM_INTERRUPTED;
			register uint64_t x1 __asm__("x1") = arguments;
			register uint64_t x2 __asm__("x2") = first;
			register uint64_t x3 __asm__("x3") = second;
			register uint64_t x4 __asm__("x4") = third;
			register uint64_t x5 __asm__("x5") = fourth;
			register uint64_t x6 __asm__("x6") = session;
			register uint64_t x7 __asm__("x7") = 0;

			__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6),
			    "+r" (x7) : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
			session = x6;
			if (x0 != SCM_INTERRUPTED) {
				res = (int32_t)x0;
				if (res == SCM_EBUSY && eb + 1 < ebusy_tries) {
					break;
				}
				if (answers != NULL) {
					answers[0] = x1;
					answers[1] = x2;
					answers[2] = x3;
				}
				if (intr_cnt >= 50u) {
					printf("vayu-scm: smc %#llx completed after %u interrupts (res=%d)\n",
					    (unsigned long long)function, intr_cnt, res);
				}
				return res;
			}
			intr_cnt++;
		}
		if (res == SCM_EBUSY && eb + 1 < ebusy_tries) {
			delay_for_interval(30000, NSEC_PER_USEC);
			continue;
		}
		printf("vayu-scm: smc %#llx exhausted %u SCM_INTERRUPTED resumes!\n",
		    (unsigned long long)function, limit);
		return (int32_t)SCM_INTERRUPTED;
	}
	return SCM_EBUSY;
}

int32_t
vayu_scm_call_answers(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second,
    uint64_t third, uint64_t fourth, uint64_t answers[3])
{
	int32_t result;

	scm_settings();
	if (scm_shared && !scm_leaving) {
		lck_mtx_lock(&scm_lock);
		result = scm_ask_answers(function, arguments, first, second, third, fourth, answers);
		lck_mtx_unlock(&scm_lock);
	} else {
		result = scm_ask_answers(function, arguments, first, second, third, fourth, answers);
	}
	return result;
}

/*
 * Five values, in x2..x6 with x7 zero -- the packing the vendor's scm_call2() gives a descriptor of
 * five arguments (and the qseecom send needs five: the app id, the request, its length, the response,
 * its length). x6 is where the other calls keep their retry session, so this one is asked once: an
 * interrupted answer is returned as it came, with answers[] untouched.
 */
static int32_t
scm_ask_five(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second, uint64_t third,
    uint64_t fourth, uint64_t fifth, uint64_t answers[3])
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = arguments;
	register uint64_t x2 __asm__("x2") = first;
	register uint64_t x3 __asm__("x3") = second;
	register uint64_t x4 __asm__("x4") = third;
	register uint64_t x5 __asm__("x5") = fourth;
	register uint64_t x6 __asm__("x6") = fifth;
	register uint64_t x7 __asm__("x7") = 0;

	__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6),
	    "+r" (x7) : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	if (x0 != SCM_INTERRUPTED && answers != NULL) {
		answers[0] = x1;
		answers[1] = x2;
		answers[2] = x3;
	}
	return (int32_t)x0;
}

int32_t
vayu_scm_call_answers5(uint64_t function, uint64_t arguments, uint64_t first, uint64_t second,
    uint64_t third, uint64_t fourth, uint64_t fifth, uint64_t answers[3])
{
	int32_t result;

	scm_settings();
	if (scm_shared && !scm_leaving) {
		lck_mtx_lock(&scm_lock);
		result = scm_ask_five(function, arguments, first, second, third, fourth, fifth, answers);
		lck_mtx_unlock(&scm_lock);
	} else {
		result = scm_ask_five(function, arguments, first, second, third, fourth, fifth, answers);
	}
	return result;
}

void
vayu_scm_quiescing(void)
{
	scm_leaving = true;
}
bool
vayu_scm_locked(void)
{
	scm_settings();
	return scm_shared && !scm_leaving;
}
