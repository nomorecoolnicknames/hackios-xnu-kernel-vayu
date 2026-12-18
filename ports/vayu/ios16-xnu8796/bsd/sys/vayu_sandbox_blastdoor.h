/*
 * vayu_sandbox_blastdoor.h -- which "is this process sandboxed?" questions the Sandbox stand-in of
 * kern_minimac.c answers yes, behind boot-arg vayu_blastdoor=1 (default 0: every answer is what it
 * always was).
 *
 * sandbox_check(pid, NULL, 0) of libsystem_sandbox -- no operation named, only "is it in a sandbox
 * at all?" -- reaches the policy as request 2 with the arguments laid out as the first three words
 * of struct sandbox_check_args, and returns what the policy wrote into `result`. The stand-in
 * sandboxes nothing and wrote nothing, so the answer was "not sandboxed" for every process.
 * Messages' BlastDoor -- the service that unpacks every incoming message in a process of its own
 * before imagent trusts it -- asks that of itself as it starts and stops there when the answer is
 * no ("BlastDoor cannot run unsandboxed"): imagent then drops the message, and an SMS the modem
 * received never reaches Messages.
 *
 * So the question is answered yes for a process whose name has "BlastDoo" in it
 * (MessagesBlastDoorService: the kernel's short name keeps its first 16 characters) and for nothing
 * else. A question that names an operation ("may it look up this service?") is another question and
 * is left to the caller as before -- answering it yes would grant the operations, not the sandbox.
 *
 * The predicates are kept here, apart from the policy, exactly as the reference does it
 * (oosex:kernel/overlay/bsd/kern/sandbox_blastdoor.h), so that
 * t1/out/test_f31_blastdoor_memfloor.c runs them on the host: no device, no kernel headers.
 *
 * The file has no kernel dependencies. It needs uint64_t/uint32_t and size_t, strlen() and memcmp()
 * from its includer (kern_minimac.c: libkern.h, sys/param.h, stdbool.h; the host test: <stdint.h>,
 * <stddef.h>, <string.h>).
 */
#ifndef _VAYU_SANDBOX_BLASTDOOR_H_
#define _VAYU_SANDBOX_BLASTDOOR_H_

/* the boot-arg: a value of exactly 1 turns the answer on; absent or anything else leaves it off */
#define VAYU_SANDBOX_BLASTDOOR_BOOTARG  "vayu_blastdoor"

/* the part of a name that identifies the service; 8 characters, so the kernel's 16-character
 * p_comm ("MessagesBlastDoo") still has it */
#define VAYU_SANDBOX_BLASTDOOR_NAME     "BlastDoo"

/* the request number of "is this process sandboxed?": __mac_syscall(SANDBOX_CHECK, ...) with the
 * operation argument NULL reaches mpo_policy_syscall as call 2 */
#define VAYU_SANDBOX_CHECK_REQUEST      2

/* what is written into `result` when the answer is yes: any word but 0 means "sandboxed" */
#define VAYU_SANDBOX_BLASTDOOR_YES      1ULL

/* the first three words of request 2's arguments (the rest -- the filter's type and its value --
 * does not matter here) */
struct vayu_sandbox_check_args {
	uint64_t result;        /* where the answer goes: a 64-bit word, not 0 for "sandboxed" */
	uint64_t pid;           /* the process asked about */
	uint64_t operation;     /* the operation's name; 0 (NULL) for "is it sandboxed at all" */
};

/*
 * 1 when NAME has "BlastDoo" in it -- anywhere, so that both the long name of the service and the
 * kernel's truncated one match, and a name that only has part of it ("BlastDo", "Blast") does not.
 * The comparison is case-sensitive: "blastdoor" is another program, not the service.
 */
static inline int
vayu_sandbox_blastdoor_named(const char *name)
{
	size_t want = sizeof(VAYU_SANDBOX_BLASTDOOR_NAME) - 1;

	if (name == NULL) {
		return 0;
	}
	for (size_t length = strlen(name); length >= want; name++, length--) {
		if (memcmp(name, VAYU_SANDBOX_BLASTDOOR_NAME, want) == 0) {
			return 1;
		}
	}
	return 0;
}

/*
 * 1 when ARGS is the question at all, whatever process it names: something is asking about a pid a
 * process can have, somewhere to write the answer, and no operation named. A question with an
 * operation is not this one, and one with nowhere to put the answer cannot be answered.
 */
static inline int
vayu_sandbox_blastdoor_wanted(const struct vayu_sandbox_check_args *args, uint32_t enabled)
{
	if (args == NULL || enabled == 0) {
		return 0;
	}
	return args->operation == 0 && args->result != 0 && args->pid != 0 &&
	       args->pid <= 0x7fffffffULL;
}

/*
 * 1 when the question ARGS about the process named NAME is to be answered "sandboxed": the boot-arg
 * is on, the question is the one above, and NAME is the service. Everything request 2 answers is
 * this predicate, so it can be read as the whole change.
 */
static inline int
vayu_sandbox_blastdoor_answer(const struct vayu_sandbox_check_args *args, const char *name, uint32_t enabled)
{
	return vayu_sandbox_blastdoor_wanted(args, enabled) && vayu_sandbox_blastdoor_named(name);
}

#endif /* _VAYU_SANDBOX_BLASTDOOR_H_ */
