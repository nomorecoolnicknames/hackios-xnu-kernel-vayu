#ifndef _ARM64_VAYU_IRQ_DIAG_H_
#define _ARM64_VAYU_IRQ_DIAG_H_

#include <pexpert/arm64/board_config.h>

#if defined(ARM64_BOARD_CONFIG_VAYU) && SCHED_HYGIENE_DEBUG

/* Use at function entry, before Clang can outline cold diagnostic code. */
#define VAYU_IRQ_DIAG_CALLER() ({                                        \
	uintptr_t lr = (uintptr_t)__builtin_return_address(0);            \
	__asm__ volatile ("" : "+r" (lr));                              \
	lr;                                                             \
})

enum vayu_irq_diag_kind {
	VAYU_IRQ_DIAG_MASK,
	VAYU_IRQ_DIAG_HANDLER,
	VAYU_IRQ_DIAG_PSET,
	VAYU_IRQ_DIAG_TICKET,
	VAYU_IRQ_DIAG_IPI,
	VAYU_IRQ_DIAG_KINDS,
};

struct vayu_irq_diag_event {
	uint64_t start, end;
	uintptr_t caller_pc, end_lr, lock;
	uint32_t orig_ctid;
	int orig_cpu;
	unsigned detail;
};

extern uint64_t vayu_irq_diag_min_ticks;

static inline bool
vayu_irq_diag_long(uint64_t start, uint64_t end)
{
	return start != 0 && end >= start && end - start >= vayu_irq_diag_min_ticks;
}

void vayu_irq_diag_record(enum vayu_irq_diag_kind kind, struct vayu_irq_diag_event event);
int vayu_irq_diag_owner_cpu(uint32_t ctid);
void vayu_irq_diag_finish(void);

#else
#define VAYU_IRQ_DIAG_CALLER() 0
#endif
#endif
