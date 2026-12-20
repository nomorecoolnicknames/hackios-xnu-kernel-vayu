/*
 * vayu_mg27_prologue.h -- ARM64/arm64e PAC-safe prologue decoder & 16-byte branch encoder.
 * Standalone copy in f42_05_i27_about_bulletproof for self-contained macbuild compilation.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef VAYU_MG27_PROLOGUE_H
#define VAYU_MG27_PROLOGUE_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define VMG_BRANCH_LDR_X16	0x58000050u	/* ldr x16, #8 */
#define VMG_BRANCH_BR_X16	0xD61F0200u	/* br x16 */
#define VMG_PATCH_WORDS		4u
#define VMG_PATCH_BYTES		(VMG_PATCH_WORDS * 4u)

enum vmg_kind {
	VMG_REFUSE = 0,
	VMG_STP_FP_LR,		/* stp x29, x30, [sp, #imm]! */
	VMG_SUB_SP,		/* sub sp, sp, #imm */
	VMG_PAC,		/* pacibsp / paciasp */
	VMG_BTI,		/* bti c / j / jc */
	VMG_NOP			/* nop */
};

struct vmg_prologue {
	uint32_t	saved[VMG_PATCH_WORDS];
	int		kind;
	int		pac;
};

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

static inline bool
vmg_is_stp_fp_lr(uint32_t w)
{
	return (w & 0xFFC07FFFu) == 0xA9807BFDu;
}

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
		pac = vmg_is_pac(at[1]) ? 1 : 0;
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

static inline void
vmg_encode_branch(uint64_t target, uint32_t words[VMG_PATCH_WORDS])
{
	words[0] = VMG_BRANCH_LDR_X16;
	words[1] = VMG_BRANCH_BR_X16;
	words[2] = (uint32_t)(target & 0xFFFFFFFFu);
	words[3] = (uint32_t)((target >> 32) & 0xFFFFFFFFu);
}

static inline void
vmg_restore(const struct vmg_prologue *pro, uint32_t *at)
{
	if (pro == NULL || at == NULL) {
		return;
	}
	memcpy(at, pro->saved, sizeof(pro->saved));
}

static inline bool
vmg_is_patched(const uint32_t *at)
{
	return at != NULL && at[0] == VMG_BRANCH_LDR_X16 && at[1] == VMG_BRANCH_BR_X16;
}

#endif /* VAYU_MG27_PROLOGUE_H */
