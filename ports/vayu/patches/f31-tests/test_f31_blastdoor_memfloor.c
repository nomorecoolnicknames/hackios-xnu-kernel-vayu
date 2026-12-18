/*
 * test_f31_blastdoor_memfloor.c -- host test for the two opt-in kernel fixes of round f31, track 1:
 *
 *   vayu_blastdoor=1   the Sandbox stand-in (kern_minimac.c request 2) tells Messages' BlastDoor it is
 *                      sandboxed, and no other process anything different from before;
 *   vayu_memfloor=N    a floor of N MiB (32..512) under the per-process jetsam high-water marks of
 *                      lsd, installd, pkd, fileproviderd and containermanagerd, and of nobody else.
 *
 * Both decisions are in kernel-free headers that the kernel includes as they are --
 * vayu_sandbox_blastdoor.h and vayu_memfloor.h -- so this program tests the code that runs on the
 * phone, not a copy of it:
 *
 *   gcc -Wall -Wextra -Werror -O2 -o test_f31_blastdoor_memfloor test_f31_blastdoor_memfloor.c
 *   ./test_f31_blastdoor_memfloor
 *
 * No arguments: every scenario, then "N checks, N passed". A scenario name alone runs just that one.
 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vayu_sandbox_blastdoor.h"
#include "vayu_memfloor.h"

static unsigned int checks;
static unsigned int failures;

#define CHECK(cond) do {                                                        \
	checks++;                                                               \
	if (!(cond)) {                                                          \
		failures++;                                                     \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
	}                                                                       \
} while (0)

/* ---- vayu_blastdoor ------------------------------------------------------ */

/* one sandbox_check(pid, NULL, 0) as the policy reads it: #412 asks about itself */
static const struct vayu_sandbox_check_args self = {
	.result = 0x16f000000ULL,
	.pid = 412,
	.operation = 0,
};

/* 1 when the answer written for NAME (boot-arg on) would be "sandboxed" */
static int
blast_answer(const char *name)
{
	return vayu_sandbox_blastdoor_answer(&self, name, 1);
}

/* every name that has "BlastDoo" in it is the service: the long name, the kernel's 16-character
 * p_comm of MessagesBlastDoorService, and anything else that carries the part -- the part is what
 * is looked for, not the whole name */
static void
blastdoor_service(void)
{
	static const char *const names[] = {
		"MessagesBlastDoorService",     /* the program's own name */
		"MessagesBlastDoo",             /* what p_comm keeps of it: MAXCOMLEN is 16 */
		"BlastDoor",
		"BlastDoor2",                   /* still carries "BlastDoo" */
		"BlastDoors",
		"SomeBlastDoorHelper",
		"XXBlastDoo",
	};

	for (unsigned int i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		CHECK(blast_answer(names[i]) == 1);
		CHECK(vayu_sandbox_blastdoor_named(names[i]) == 1);
	}
}

/* and every other process is told exactly what it was told before: nothing */
static void
blastdoor_others(void)
{
	static const char *const names[] = {
		"imagent",      /* the one that drops the message */
		"SpringBoard",
		"launchd",
		"lsd",
		"BlastDo",      /* one character short */
		"Blast",        /* six short */
		"blastdoor",    /* another case is another program */
		"BLASTDOOR",
		"blastdoo",
		"Blastdoo",
		"",
	};

	for (unsigned int i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		CHECK(blast_answer(names[i]) == 0);
		CHECK(vayu_sandbox_blastdoor_named(names[i]) == 0);
	}
	CHECK(vayu_sandbox_blastdoor_named(NULL) == 0);         /* the process is gone */
	CHECK(vayu_sandbox_blastdoor_answer(&self, NULL, 1) == 0);
	CHECK(vayu_sandbox_blastdoor_answer(NULL, "MessagesBlastDoorService", 1) == 0);
}

/* default off: the boot-arg absent leaves request 2 answering what it always answered -- success,
 * nothing written -- for BlastDoor and for everybody else */
static void
blastdoor_off(void)
{
	static const char *const names[] = {
		"MessagesBlastDoorService", "MessagesBlastDoo", "BlastDoor", "imagent", "SpringBoard", "lsd", "",
	};

	for (unsigned int i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		CHECK(vayu_sandbox_blastdoor_answer(&self, names[i], 0) == 0);
		CHECK(vayu_sandbox_blastdoor_wanted(&self, 0) == 0);
	}
	/* the control: the same question, the argument on, is answered for the service -- so "always no"
	 * is not what makes the loop above pass */
	CHECK(vayu_sandbox_blastdoor_wanted(&self, 1) == 1);
	CHECK(vayu_sandbox_blastdoor_answer(&self, "MessagesBlastDoorService", 1) == 1);
	CHECK(vayu_sandbox_blastdoor_answer(&self, "imagent", 1) == 0);
}

/* a question that names an operation asks for that operation, not for the sandbox: left as it was,
 * even for the service -- otherwise request 2 would grant BlastDoor its file operations */
static void
blastdoor_operation(void)
{
	struct vayu_sandbox_check_args args = self;

	args.operation = 0x1c0004000ULL;        /* "mach-lookup", a real sandbox operation name */
	CHECK(vayu_sandbox_blastdoor_answer(&args, "MessagesBlastDoorService", 1) == 0);
	CHECK(vayu_sandbox_blastdoor_wanted(&args, 1) == 0);
	args.operation = 1;
	CHECK(vayu_sandbox_blastdoor_answer(&args, "MessagesBlastDoo", 1) == 0);
}

/* arguments that cannot be answered: nowhere to write, a pid no process has */
static void
blastdoor_arguments(void)
{
	struct vayu_sandbox_check_args args = self;

	args.result = 0;
	CHECK(vayu_sandbox_blastdoor_answer(&args, "MessagesBlastDoorService", 1) == 0);
	args = self;
	args.pid = 0;
	CHECK(vayu_sandbox_blastdoor_answer(&args, "MessagesBlastDoorService", 1) == 0);
	args = self;
	args.pid = 0x80000000ULL;               /* past 32 bits' signed range */
	CHECK(vayu_sandbox_blastdoor_answer(&args, "MessagesBlastDoorService", 1) == 0);
	args = self;
	args.pid = ~0ULL;                       /* -1 */
	CHECK(vayu_sandbox_blastdoor_answer(&args, "MessagesBlastDoorService", 1) == 0);
	args = self;
	args.result = 1;                        /* the lowest word a process can have */
	CHECK(vayu_sandbox_blastdoor_answer(&args, "MessagesBlastDoorService", 1) == 1);
	args = self;
	args.pid = 0x7fffffffULL;               /* the highest pid the policy will look up */
	CHECK(vayu_sandbox_blastdoor_answer(&args, "MessagesBlastDoorService", 1) == 1);
}

/* the fixed numbers the kernel side depends on */
static void
blastdoor_constants(void)
{
	CHECK(VAYU_SANDBOX_CHECK_REQUEST == 2);                 /* request 2 is sandbox_check */
	CHECK(VAYU_SANDBOX_BLASTDOOR_YES != 0);                 /* the answer word: not 0 */
	CHECK(strcmp(VAYU_SANDBOX_BLASTDOOR_BOOTARG, "vayu_blastdoor") == 0);
	CHECK(sizeof(VAYU_SANDBOX_BLASTDOOR_NAME) - 1 == 8);    /* fits in p_comm's 16 characters */
	CHECK(offsetof(struct vayu_sandbox_check_args, result) == 0);
	CHECK(offsetof(struct vayu_sandbox_check_args, pid) == 8);
	CHECK(offsetof(struct vayu_sandbox_check_args, operation) == 16);
	CHECK(sizeof(struct vayu_sandbox_check_args) == 24);    /* the three words request 2 copies in */
}

/* ---- vayu_memfloor ------------------------------------------------------- */

/* apply FLOOR to a process named NAME whose limits are ACTIVE/INACTIVE, and require the result and
 * the "was anything raised" answer */
static void
expect_limits(const char *name, int32_t floor_mb, int32_t active, int32_t inactive,
    int32_t want_active, int32_t want_inactive)
{
	int32_t a = active;
	int32_t i = inactive;
	int raised = vayu_memfloor_apply(name, floor_mb, &a, &i);
	int want_raised = (want_active != active || want_inactive != inactive);

	checks++;
	if (a != want_active || i != want_inactive || raised != want_raised) {
		failures++;
		fprintf(stderr, "FAIL %s floor=%d: %d/%d -> %d/%d raised=%d, wanted %d/%d raised=%d\n",
		    name != NULL ? name : "(null)", (int)floor_mb, (int)active, (int)inactive,
		    (int)a, (int)i, raised, (int)want_active, (int)want_inactive, want_raised);
	}
}

/* the five daemons the floor is for */
static const char *const memfloor_daemons[] = {
	"lsd",
	"installd",
	"pkd",
	"fileproviderd",
	"containermanagerd",
};

/* default off: vayu_memfloor=0 raises nobody's limit, the five daemons included */
static void
memfloor_off(void)
{
	static const char *const others[] = {
		"imagent", "SpringBoard", "launchd", "aonsensed", "watchlistd", "audiomxd", "lsd_helper", "LSD", "",
	};

	for (unsigned int i = 0; i < sizeof(memfloor_daemons) / sizeof(memfloor_daemons[0]); i++) {
		expect_limits(memfloor_daemons[i], 0, 16, 16, 16, 16);
		expect_limits(memfloor_daemons[i], 0, -1, -1, -1, -1);
		expect_limits(memfloor_daemons[i], 0, 16, 128, 16, 128);
	}
	for (unsigned int i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
		expect_limits(others[i], 0, 16, 16, 16, 16);
	}
}

/* vayu_memfloor=128 raises exactly the five daemons, from whatever launchd gave them */
static void
memfloor_raises_five(void)
{
	for (unsigned int i = 0; i < sizeof(memfloor_daemons) / sizeof(memfloor_daemons[0]); i++) {
		expect_limits(memfloor_daemons[i], 128, 16, 16, 128, 128);       /* lsd's own mark */
		expect_limits(memfloor_daemons[i], 128, 6, 6, 128, 128);         /* aonsensed-sized */
		expect_limits(memfloor_daemons[i], 128, 1, 1, 128, 128);
		expect_limits(memfloor_daemons[i], 128, 127, 127, 128, 128);     /* one below is below */
		expect_limits(memfloor_daemons[i], 128, 16, 300, 128, 300);      /* each limit on its own */
		expect_limits(memfloor_daemons[i], 128, 300, 16, 300, 128);
		expect_limits(memfloor_daemons[i], 512, 16, 16, 512, 512);       /* the top of the range */
		expect_limits(memfloor_daemons[i], 32, 16, 16, 32, 32);          /* the bottom */
	}
	/* the five are exactly five, and the list is compared whole */
	unsigned int named = 0;
	for (unsigned int i = 0; i < sizeof(memfloor_daemons) / sizeof(memfloor_daemons[0]); i++) {
		if (vayu_memfloor_named(memfloor_daemons[i])) {
			named++;
		}
	}
	CHECK(named == 5);
}

/* nobody else is touched, at 128 MiB as at any other floor: not the other daemons, not the ones
 * vayu_calm27=1 raises, not a name that merely starts the same letters */
static void
memfloor_others(void)
{
	static const char *const others[] = {
		"imagent", "SpringBoard", "launchd", "backboardd", "watchdogd",
		"aonsensed", "audiomxd", "gamepolicyd", "chronod", "com.apple.containermanagerd",
		"watchlistd", "softposreaderd", "liveactivitiesd", "WidgetRenderer_D",   /* vayu_calm27=1 */
		"lsd_helper", "lsd2", "LSD", "Installd", "pk", "containermanager", "fileprovider", "",
	};

	for (unsigned int i = 0; i < sizeof(others) / sizeof(others[0]); i++) {
		expect_limits(others[i], 128, 16, 16, 16, 16);
		expect_limits(others[i], 512, 6, 6, 6, 6);
		CHECK(vayu_memfloor_named(others[i]) == 0);
	}
	CHECK(vayu_memfloor_named(NULL) == 0);
	CHECK(vayu_memfloor_apply(NULL, 128, NULL, NULL) == 0);
}

/* a limit already at or above the floor is never pulled down, and neither is "no limit" (-1) */
static void
memfloor_never_lowers(void)
{
	expect_limits("lsd", 128, 128, 128, 128, 128);          /* equal: nothing to do */
	expect_limits("lsd", 128, 256, 256, 256, 256);
	expect_limits("installd", 128, 900, 40, 900, 128);      /* only the low side is raised */
	expect_limits("pkd", 128, 3000, 3000, 3000, 3000);      /* the whole device's worth */
	expect_limits("fileproviderd", 128, -1, -1, -1, -1);    /* system-wide limit: larger than 128 */
	expect_limits("containermanagerd", 128, -1, 16, -1, 128);
	expect_limits("containermanagerd", 128, 0, 0, 0, 0);
	expect_limits("lsd", 128, 0, 16, 0, 128);
	/* and with the floor off, even a limbo value is left as it is */
	expect_limits("lsd", 0, -1, 16, -1, 16);
}

/* the boot-arg's value: 0 stays off, anything else lands in 32..512 MiB */
static void
memfloor_clamp(void)
{
	static const struct { int32_t in; int32_t out; } cases[] = {
		{ -4096, 0 }, { -1, 0 }, { 0, 0 }, { 1, 32 }, { 31, 32 }, { 32, 32 },
		{ 64, 64 }, { 96, 96 }, { 128, 128 }, { 255, 255 }, { 511, 511 }, { 512, 512 },
		{ 513, 512 }, { 1024, 512 }, { 0x7fffffff, 512 },
	};

	for (unsigned int i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		checks++;
		if (vayu_memfloor_clamp(cases[i].in) != cases[i].out) {
			failures++;
			fprintf(stderr, "FAIL clamp(%d) = %d, wanted %d\n", (int)cases[i].in,
			    (int)vayu_memfloor_clamp(cases[i].in), (int)cases[i].out);
		}
	}
	CHECK(VAYU_MEMFLOOR_MIN_MB == 32 && VAYU_MEMFLOOR_MAX_MB == 512);
	CHECK(strcmp(VAYU_MEMFLOOR_BOOTARG, "vayu_memfloor") == 0);
}

/* one line per process across the two paths that set a limit: the posix_spawn one and the
 * MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES one both ask this */
static void
memfloor_one_line(void)
{
	CHECK(vayu_memfloor_first(412) == 1);           /* the first raise on lsd is printed */
	CHECK(vayu_memfloor_first(412) == 0);           /* the second is not, whichever path it came by */
	CHECK(vayu_memfloor_first(412) == 0);
	CHECK(vayu_memfloor_first(413) == 1);           /* a respawn is a new process: printed again */
	CHECK(vayu_memfloor_first(0) == 0);             /* no pid, no line */
	CHECK(vayu_memfloor_first(-1) == 0);

	/* the table holds VAYU_MEMFLOOR_LOGGED pids; two of its 32 slots are 412 and 413 already */
	for (int32_t pid = 1000; pid < 1000 + (int32_t)VAYU_MEMFLOOR_LOGGED - 2; pid++) {
		CHECK(vayu_memfloor_first(pid) == 1);
	}
	CHECK(vayu_memfloor_first(412) == 0);           /* still remembered: no second line */
	CHECK(vayu_memfloor_first(413) == 0);

	/* two more pushes and the two oldest are gone, so a respawn is printed again */
	CHECK(vayu_memfloor_first(2000) == 1);
	CHECK(vayu_memfloor_first(2001) == 1);
	CHECK(vayu_memfloor_first(412) == 1);
	CHECK(vayu_memfloor_first(413) == 1);
}

/* ---- runner -------------------------------------------------------------- */

static const struct {
	const char *name;
	void (*run)(void);
} scenarios[] = {
	{ "blastdoor_service", blastdoor_service },
	{ "blastdoor_others", blastdoor_others },
	{ "blastdoor_off", blastdoor_off },
	{ "blastdoor_operation", blastdoor_operation },
	{ "blastdoor_arguments", blastdoor_arguments },
	{ "blastdoor_constants", blastdoor_constants },
	{ "memfloor_off", memfloor_off },
	{ "memfloor_raises_five", memfloor_raises_five },
	{ "memfloor_others", memfloor_others },
	{ "memfloor_never_lowers", memfloor_never_lowers },
	{ "memfloor_clamp", memfloor_clamp },
	{ "memfloor_one_line", memfloor_one_line },
};

#define SCENARIO_COUNT  (sizeof(scenarios) / sizeof(scenarios[0]))

int
main(int argc, char **argv)
{
	unsigned int scenario_count = 0;

	if (argc > 2) {
		fprintf(stderr, "usage: %s [scenario]\n", argv[0]);
		return 2;
	}
	printf("f31 t1: %s=%d (default 0), %s=%d (default 0, clamp %d..%d MiB)\n",
	    VAYU_SANDBOX_BLASTDOOR_BOOTARG, 1, VAYU_MEMFLOOR_BOOTARG, 0,
	    VAYU_MEMFLOOR_MIN_MB, VAYU_MEMFLOOR_MAX_MB);

	if (argc == 2) {
		for (unsigned int i = 0; i < SCENARIO_COUNT; i++) {
			if (strcmp(argv[1], scenarios[i].name) == 0) {
				scenarios[i].run();
				printf("%-24s %s\n", scenarios[i].name, failures == 0 ? "ok" : "FAILED");
				return failures == 0 ? 0 : 1;
			}
		}
		fprintf(stderr, "no scenario %s\n", argv[1]);
		return 2;
	}

	for (unsigned int i = 0; i < SCENARIO_COUNT; i++) {
		unsigned int before = failures;

		scenarios[i].run();
		scenario_count++;
		printf("%-24s %s\n", scenarios[i].name, failures == before ? "ok" : "FAILED");
	}
	printf("\n%u scenarios, %u checks, %u passed, %u failed\n", scenario_count, checks,
	    checks - failures, failures);
	printf("%s\n", failures == 0 ? "PASS" : "FAIL");
	return failures == 0 ? 0 : 1;
}
