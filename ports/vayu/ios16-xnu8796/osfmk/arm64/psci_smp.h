/*
 * More than one processor on generic (non-Apple) ARMv8 boards: see psci_smp.c.
 */
#ifndef _ARM64_PSCI_SMP_H_
#define _ARM64_PSCI_SMP_H_

#include <mach/mach_types.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

/* How far a processor other than the boot processor has come (psci_smp_cpu_reached()). */
#define PSCI_SMP_CPU_ASKED      1       /* the firmware has agreed to start it */
#define PSCI_SMP_CPU_IN_KERNEL  2       /* it runs C code on the kernel's page tables (arm_init_cpu()) */
#define PSCI_SMP_CPU_RUNNING    3       /* it has joined the scheduler (psci_smp_cpu_running()) */
#define PSCI_SMP_CPU_OFF        4       /* it has switched itself off, or is about to */
#define PSCI_SMP_CPU_SLEEP      5       /* it has switched itself off for the system's sleep (syssleep=1) */

extern void             psci_smp_init(void);
extern kern_return_t    psci_smp_start_cpu(int cpu);
extern void             psci_smp_cpu_reached(uint32_t stage);
extern void             psci_smp_cpu_running(void);
extern void             psci_smp_cpu_off(void) __dead2;

/*
 * The system's sleep -- boot argument syssleep=1 (0, the default: not one line of it runs, and the kernel behaves as it
 * did without it). A processor other than the boot one switches itself off for it with the devices' lines left as they
 * are (psci_smp_cpu_sleep(), at the end of processor_exit() as every other way out is); the boot processor waits in WFI
 * with nothing but its own virtual timer above the priority mask, looking at the power button and the clock, until one
 * of them or a wake asked for ends it (vayu_syssleep_enter()). How and why: psci_smp.c, "the system's sleep".
 */
extern void             psci_smp_cpu_sleep(void) __dead2;
extern int              vayu_syssleep_enter(void);      /* the boot CPU sleeps; 1: it slept and is awake, 0: not */
extern bool             vayu_syssleep_enabled(void);    /* syssleep=1, read once */
/*
 * syssleep_safe=1 (default 0, read once with syssleep): the sleep gives up instead of holding on -- it ends when the
 * power button stops answering, and it ends for a device whose line the sleep disabled and that asks for attention (a
 * USB packet). With 0 those two exits are not taken and a device cannot end a sleep, as before.
 *
 * Part of syssleep=1 itself, whatever this says: every sleep is bounded by the wait for the other processors to confirm
 * that they are off (psci_smp_syssleep_others_off(), a rollback when they do not), sleep_wake_after is honoured
 * syssleep_test_cycles times a boot, and every sleep, rollback and wake is counted (kern.hakios.syssleep_info).
 */
extern bool             vayu_syssleep_safe(void);
/* The boot processor's wait for the other processors to confirm that they have switched off for the sleep. */
extern bool             psci_smp_syssleep_others_off(uint32_t timeout_ms);
/* One line for kern.hakios.syssleep_info: what the sleeps of this boot did. */
extern int              vayu_syssleep_info(char *line, size_t size);
/* A wake asked for, in mach_absolute_time() (0: none): what the platform expert's wakes become */
extern uint64_t         psci_sleep_wake_at;

extern void             psci_smp_stop_others(void);
/* True on the boot CPU after every other started CPU abandoned kernel work. */
extern boolean_t        psci_smp_is_quiesced(void);
extern void             psci_smp_stop_here(void);

/*
 * The whole system off, or reset: PSCI SYSTEM_OFF and SYSTEM_RESET, for the end of a run that the
 * user asked for (reboot(2), "slide to power off" -- osfmk/kern/machine.c -> osfmk/arm64/
 * loader_return.c). Neither comes back when the firmware takes it; a negative PSCI status means it
 * was refused, and the caller then goes back to the boot loader as every other way out does.
 */
extern int64_t          psci_system_off(void);
extern int64_t          psci_system_reset(void);

/*
 * Idle by power collapse, PSCI CPU_SUSPEND (boot-arg cpu_suspend=N; psci_smp.c): instead of WFI in
 * cpu_idle() (false: do WFI), and on the way back through the reset vector (arm_init_idle_cpu()).
 */
struct cpu_data;
extern bool             psci_idle_enter(struct cpu_data *cdp);
extern void             psci_idle_resumed(void);
extern void             psci_idle_counts(int cpu, char *line, size_t size);
extern uint64_t         psci_idle_resets_total(void);

/* osfmk/arm64/gic_v3_irq.c */
extern void             gic_v3_irq_signal(uint32_t phys_id);
extern void             gic_v3_irq_signal_stop(uint32_t phys_id);
extern void             gic_v3_irq_quiesce(void);
extern void             gic_v3_irq_cpu_shutdown(void);
/* the same, with the devices' lines left alone: a processor that goes for the system's sleep */
extern void             gic_v3_irq_cpu_shutdown_keep_devices(void);
/* the boot processor's interrupt controller while the system sleeps, and after (psci_smp.c vayu_syssleep_enter()) */
extern void             gic_v3_irq_sleep_enter(void);
extern void             gic_v3_irq_sleep_exit(void);
/* syssleep_safe=1: a device whose line the sleep disabled is asking for attention now (its InterruptID if so) */
extern bool             gic_v3_irq_sleep_pending(uint32_t *intid);
/* ... and what the distributor had pending before the sleep, so that only a new one counts (before interrupts go) */
extern void             gic_v3_irq_sleep_snapshot(void);
/* The PPI the EL1 virtual timer is on (27 on redwood/QEMU, vtimer_intid=19 on SM8150): the one the sleep takes */
extern uint32_t         gic_v3_irq_vtimer_intid(void);

__END_DECLS

#endif /* _ARM64_PSCI_SMP_H_ */
