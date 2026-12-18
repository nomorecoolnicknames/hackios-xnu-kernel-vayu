/*
 * vayu_mg27_prologue.h: the ARM64/arm64e prologue patch, decided and encoded by pure arithmetic so
 * that the host can test it (test_f31_userland.c). What the patch itself does -- making the page
 * writable, stopping the other threads, writing it and invalidating the instruction cache -- is in
 * vayu_libprefs27.f31.m, which includes this.
 *
 * Why a patch at all: MGGetBoolAnswer's callers in iOS 27 (Preferences' About, SpringBoardServices,
 * TelephonyUtilities) are inside the dyld shared cache and bound to libMobileGestalt directly, where
 * __DATA,__interpose never reaches -- the interposed copy in an f29/f30 run was never called. What is
 * left is the function's own entry: four words of it replaced by a branch to ours,
 *
 *     58000050   ldr x16, #8        (the address in the two words after this pair)
 *     d61f0200   br  x16
 *     xxxxxxxx   the low half of the address
 *     xxxxxxxx   the high half
 *
 * 16 bytes is the smallest patch that needs no register in the destination's ABI and no instruction
 * fetch past the end of what it writes.
 *
 * The decoder is what makes it safe. A prologue is patched only when its first word is one of the
 * shapes a compiler makes (stp x29, x30, [sp, #imm]!; sub sp, sp, #imm; pacibsp/paciasp; bti; nop)
 * and when the function does not end inside the 16 bytes written -- a ret, a br or a b inside them
 * would mean the next function's first words are being overwritten. Anything else is refused, the
 * caller leaves the function exactly as it was, and says so. A patch that is already there is
 * refused as well, so that a second load cannot branch to itself.
 *
 * Saved words: struct vmg_prologue keeps the four that were there, so the rollback is the same
 * memcpy the patch was (see vmg_restore()).
 */
#ifndef VAYU_MG27_PROLOGUE_H
#define VAYU_MG27_PROLOGUE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define VMG_BRANCH_LDR_X16	0x58000050u	/* ldr x16, #8: the address follows in the next two words */
#define VMG_BRANCH_BR_X16	0xD61F0200u	/* br x16 */
#define VMG_PATCH_WORDS		4u
#define VMG_PATCH_BYTES		(VMG_PATCH_WORDS * 4u)

/* the shapes of a first word the patch can be made over */
enum vmg_kind {
	VMG_REFUSE = 0,
	VMG_STP_FP_LR,		/* stp x29, x30, [sp, #imm]!  (the frame pointer and the link register) */
	VMG_SUB_SP,		/* sub sp, sp, #imm */
	VMG_PAC,		/* pacibsp / paciasp: an arm64e function */
	VMG_BTI,		/* bti c / bti j / bti jc (a branch target, arm64e with finer landing pads) */
	VMG_NOP			/* nop (the padding an arm64e thunk starts with) */
};

struct vmg_prologue {
	uint32_t	saved[VMG_PATCH_WORDS];	/* the words that were there (the rollback) */
	int		kind;				/* enum vmg_kind */
	int		pac;				/* arm64e: the entry is PAC'd, the target is stripped */
};

/* a function's end (a ret, or a br), or an unconditional b: the 16 bytes would run into the next one */
static inline bool
vmg_ends(uint32_t w)
{
	return (w & 0xFFFFFC1Fu) == 0xD65F0000u ||	/* ret [xN] */
	    (w & 0xFFFFFC1Fu) == 0xD61F0000u ||		/* br  xN   */
	    (w & 0xFC000000u) == 0x14000000u;		/* b   imm  */
}

static inline bool
vmg_is_pac(uint32_t w)
{
	return w == 0xD503237Fu || w == 0xD503233Fu;	/* pacibsp, paciasp */
}

static inline bool
vmg_is_bti(uint32_t w)
{
	return w == 0xD503241Fu || w == 0xD503245Fu || w == 0xD503249Fu || w == 0xD50324DFu;
}

/* stp x29, x30, [sp, #imm]!: 64-bit, store, pre-index -- the imm7 (bits 21:15) is the frame's size */
static inline bool
vmg_is_stp_fp_lr(uint32_t w)
{
	return (w & 0xFFC07FFFu) == 0xA9807BFDu;
}

/* sub sp, sp, #imm12: 64-bit, S=0, shift 0, Rd = Rn = sp, and an allocation that is not nothing */
static inline bool
vmg_is_sub_sp(uint32_t w)
{
	return (w & 0xFFC003FFu) == 0xD10003FFu && ((w >> 10) & 0xFFFu) != 0;
}

static inline const char *
vmg_kind_name(int kind)
{
	switch (kind) {
	case VMG_STP_FP_LR:	return "stp x29, x30, [sp, #imm]!";
	case VMG_SUB_SP:	return "sub sp, sp, #imm";
	case VMG_PAC:		return "pacibsp";
	case VMG_BTI:		return "bti";
	case VMG_NOP:		return "nop";
	default:		return "unknown";
	}
}

/*
 * Whether the four words at AT can be patched, and what they are: true, OUT filled (the words saved,
 * the shape, and whether the entry is PAC'd), WHY set to a line to log. False, and WHY says what was
 * wrong; nothing is written either way.
 */
static inline bool
vmg_decode(const uint32_t *at, struct vmg_prologue *out, const char **why)
{
	int kind, pac = 0, i;

	if (why != NULL) {
		*why = "no code";
	}
	if (at == NULL || out == NULL) {
		return false;
	}
	if (at[0] == VMG_BRANCH_LDR_X16 && at[1] == VMG_BRANCH_BR_X16) {
		if (why != NULL) {
			*why = "already patched";
		}
		return false;
	}
	if (vmg_is_pac(at[0])) {
		kind = VMG_PAC;
		pac = 1;
	} else if (vmg_is_bti(at[0])) {
		kind = VMG_BTI;
		pac = vmg_is_pac(at[1]) ? 1 : 0;	/* (arm64e: bti c, then pacibsp) */
	} else if (at[0] == 0xD503201Fu) {
		kind = VMG_NOP;
		pac = vmg_is_pac(at[1]) ? 1 : 0;
	} else if (vmg_is_stp_fp_lr(at[0])) {
		kind = VMG_STP_FP_LR;
	} else if (vmg_is_sub_sp(at[0])) {
		kind = VMG_SUB_SP;
	} else {
		if (why != NULL) {
			*why = "first word is not a prologue this patch knows";
		}
		return false;
	}
	for (i = 1; i < (int)VMG_PATCH_WORDS; i++) {
		if (vmg_ends(at[i])) {
			if (why != NULL) {
				*why = "the function ends inside the 16 bytes";
			}
			return false;
		}
	}
	for (i = 0; i < (int)VMG_PATCH_WORDS; i++) {
		out->saved[i] = at[i];
	}
	out->kind = kind;
	out->pac = pac;
	if (why != NULL) {
		*why = vmg_kind_name(kind);
	}
	return true;
}

/* the 16 bytes that branch to TARGET (already stripped of its arm64e signature) */
static inline void
vmg_encode_branch(uint64_t target, uint32_t words[VMG_PATCH_WORDS])
{
	words[0] = VMG_BRANCH_LDR_X16;
	words[1] = VMG_BRANCH_BR_X16;
	words[2] = (uint32_t)(target & 0xFFFFFFFFu);
	words[3] = (uint32_t)((target >> 32) & 0xFFFFFFFFu);
}

/* the words a patch replaced, back where they were (the caller makes the page writable again) */
static inline void
vmg_restore(const struct vmg_prologue *pro, uint32_t *at)
{
	if (pro == NULL || at == NULL) {
		return;
	}
	memcpy(at, pro->saved, sizeof(pro->saved));
}

/* whether the words at are this patch (the same pair of instructions, whatever the target) */
static inline bool
vmg_is_patched(const uint32_t *at)
{
	return at != NULL && at[0] == VMG_BRANCH_LDR_X16 && at[1] == VMG_BRANCH_BR_X16;
}

#endif /* VAYU_MG27_PROLOGUE_H */
