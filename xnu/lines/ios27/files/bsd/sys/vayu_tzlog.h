#ifndef _SYS_VAYU_TZLOG_H_
#define _SYS_VAYU_TZLOG_H_
/* Read-only, opt-in; called from the existing thermal thread, no additional IRQ/timer. */
void vayu_tzlog_init(void);
void vayu_tzlog_poll(void);
#endif
