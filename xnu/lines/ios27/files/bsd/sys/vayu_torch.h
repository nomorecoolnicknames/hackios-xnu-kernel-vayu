/*
 * Copyright (c) 2026 HakiOS (vayu port). APSL-2.0, as the rest of this tree.
 */
/*
 * The flashlight of the POCO X3 Pro (vayu): the rear flash LED module of the PM8150L (SPMI slave 5,
 * registers 0xd300), bsd/dev/vayu_torch.c.
 *
 *   vayu_torch27=1   a look, reading only: the arbiter's channel, the module's registers, the PMIC's
 *                    temperature alarm
 *   vayu_torch27=2   ... and the light on once for vayu_torch27_secs (default 2), then off
 *   vayu_torch27=3   ... no light at the start; /dev/hakios-torch for iOS until the run ends
 *
 * Each also needs vayu27=1 (bsd/dev/vayu_board.c runs no hook without it) and the phone. A level is
 * 0 to 1000 (thousandths of the current), never above 125 mA in all, never lit longer than 30 s at a
 * time.
 */
#ifndef _SYS_VAYU_TORCH_H_
#define _SYS_VAYU_TORCH_H_

void vayu_torch_start(void);            /* the VAYU_HOOK's entry: boot-arg vayu_torch27=1, 2 or 3 */
void vayu_torch_quiesce(void);          /* at the run's end and on a panic: the light off */

#endif /* _SYS_VAYU_TORCH_H_ */
