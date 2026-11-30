/*
 * The modem of the POCO X3 Pro (vayu, SM8150-AC): a probe, bsd/dev/vayu_modem.c.
 * vayu_modem_init() is called where vayu_audio_init() is; vayu_modem_quiesce() on a panic's way
 * back to the loader, as vayu_audio_quiesce() is.
 *
 * vayu_modem=N still chooses the step (sys/vayu_12377_abi.h). Without vayu_modem27 nothing of the modem's base stack
 * is reached.
 */
#ifndef _SYS_VAYU_MODEM_H_
#define _SYS_VAYU_MODEM_H_

#ifdef KERNEL
#include <stdbool.h>
#include <stdint.h>

struct vayu_qrtr;

void vayu_modem_init(void);
void vayu_modem_quiesce(void);

/*
 * A client of the modem's router that lives in a file of its own: the ones the 8796 line started straight from step 3
 * -- the IPA (vayu_ipa.c), SIM and network (vayu_cell.c), SMS (vayu_sms.c), voice (vayu_voice.c), GNSS (vayu_gnss.c)
 * and Wi-Fi (vayu_wifi.c). Each of those is a port of its own; a file registers its record when it lands, and step 3
 * hands the router to every record in the order the records came in. With none registered nothing changes: rmtfs and
 * qmux (this port's own) are served, and one line in the log says the others are not there.
 */
struct vayu_modem27_client {
	const char *name;               /* as the log says it: "ipa", "cell", "wifi" */
	bool (*prepare)(void);          /* before the image is loaded; false: said, and the steps go on */
	void (*pre_modem)(void);        /* right before the load (the WLAN's rails, W13) */
	int  (*probe)(void);            /* after it is up, once per round: <0 no line, else 1 up / 0 not up */
	void (*start)(struct vayu_qrtr *qrtr, uint32_t listen_s);   /* GLINK's IPCRTR is open */
	void (*stop)(bool leave_running);       /* true: vayu_modem_keep_wifi=1 and the modem said FATAL */
	void (*prepare_stop)(void);     /* after the rest of the way out */
};

/* bsd/dev/vayu_modem.c: up to eight clients. */
void vayu_modem27_register(const struct vayu_modem27_client *client);
#endif

#endif /* _SYS_VAYU_MODEM_H_ */
