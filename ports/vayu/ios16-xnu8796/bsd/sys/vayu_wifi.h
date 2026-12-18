/*
 * Wi-Fi's second step on the POCO X3 Pro (vayu, SM8150-AC): the two services of ours the modem's
 * firmware looks for before it starts its WLAN firmware (a pd-mapper -- SERVREG locator -- and a
 * read-only tftp server) and a look at WLFW, all in bsd/dev/vayu_wifi.c.
 */
#ifndef _SYS_VAYU_WIFI_H_
#define _SYS_VAYU_WIFI_H_

#ifdef KERNEL

#include <stdbool.h>
#include <stdint.h>

struct vayu_qrtr;

/* After vayu_qrtr_attach(q) and GLINK up: starts what boot-arg vayu_wifi asks for. listen_s: how long the WLFW
 * probe waits for service 0x45. Returns at once (the WLFW probe runs in a thread of its own). */
void vayu_wifi_start(struct vayu_qrtr *q, uint32_t listen_s);
/* Before vayu_qrtr_detach(q): the WLFW thread ended (waits up to 5 s for it), our ports closed, a summary line. */
void vayu_wifi_stop(void);
/* vayu_wifi_native=1 (default 0): the profile flag of the native stack -- the level of vayu_wifi.h's
 * vayu_wifi_start (as vayu_wifi=2) and, in the station, the data path and the handshake, the switches a
 * native Wi-Fi run needs (2.4 GHz, HT/VHT, roam, the group key fix, the rejoin of a lost link, a quiet
 * join).  Each of those keeps its own argument, which works alone; this one turns them all on for a run
 * that is the phone's Wi-Fi rather than one feature of it. */
bool vayu_wifi_native(void);

/* W13: call before vayu_pas_load() of the modem.  With vayu_wifi_qdss=1 this votes the WLAN rails and
 * rfclka2 and sends the AOP QMP "{class: clock, res: qdss, val: 1}", as ios-flame does in wland.c:128-148
 * before boot_modem(); with the default 0 it does nothing. */
void vayu_wifi_pre_modem(void);

#endif /* KERNEL */

#endif /* _SYS_VAYU_WIFI_H_ */
