/*
 * The speakers of the POCO X3 Pro (vayu, SM8150-AC), bsd/dev/vayu_audio.c: two TI smart amplifiers
 * (TAS2562 at 0x4c, TAS2564 at 0x4d) on quaternary MI2S, which the audio DSP drives.
 */
#ifndef _SYS_VAYU_AUDIO_H_
#define _SYS_VAYU_AUDIO_H_

#ifdef KERNEL
void vayu_audio_init(void);             /* boot-arg vayu_audio=N: the first N steps (see vayu_audio.c) */
void vayu_audio_quiesce(void);          /* both amplifiers into hardware shutdown (SDZ low): on every way back to the loader */

/*
 * vayu_call_audio=1: the modem's QMI VOICE client (bsd/dev/vayu_voice.c) owns the q6voice path
 * (vayu_voice=2|3 in vayu_audio.c).  It asks for it when a call goes into CONVERSATION and for the
 * teardown when the call is over.  Both calls only leave a word for vayu_audio.c's own thread: the
 * path's bring-up takes seconds and the QMI client's indication path must not wait for it (the END
 * indication is the one that has to take the path down).
 *
 * `path_mode' matches the vayu_voice=2 (a VoLTE call, "default volte voice") and =3 (a CS/CSFB
 * call, "default modem voice") steps; the audio side keeps the codec (vayu_jack>=2) and the DSP up
 * for vayu_call_audio_secs so that the request can be served whenever the call comes.
 */
void vayu_audio_call_audio_start(uint32_t path_mode);
void vayu_audio_call_audio_stop(void);
bool vayu_audio_call_audio_up(void);    /* the path is up (a failed bring-up is retried by the caller) */

/*
 * vayu_voice_fix=1 (sys/vayu_voice.h): the client follows the call's whole life, so the path can
 * outlive one report and the modem's call can turn from CS to VoLTE (or back) while it is up.
 *
 *   vayu_audio_call_audio_restart(path_mode)  the call's mode changed: the worker takes the path
 *                                             down and brings it up again in this mode, once.
 *   vayu_audio_call_audio_conversation(on)    the call is (on 1) or is no longer (0) in
 *                                             CONVERSATION.  The path may be up before it: with
 *                                             vayu_call_route=1 the earpiece becomes the call's
 *                                             route here, not when the path comes up (the ringtone
 *                                             owns the amplifiers until the call is answered).
 */
void vayu_audio_call_audio_restart(uint32_t path_mode);
void vayu_audio_call_audio_conversation(int on);

/*
 * vayu_call_route=1 (with vayu_call_audio=1): the call's downlink is a route -- the earpiece first,
 * then what CommCenter's SetAudioPath on Apple's audio service 0xE1 says (sys/vayu_voice_bb.h).
 * Both only leave a word for the worker, like the two above.  The volume is logged; with
 * vayu_voice_real=1 (sys/vayu_voice.h) the worker applies it to the amplifier the call is on, from
 * iOS's own volume, and puts the media path's level back when the call's path goes down.
 */
void vayu_audio_call_audio_path(uint16_t downlink, uint16_t uplink);
void vayu_audio_call_audio_volume(uint8_t source, uint8_t gain);

/*
 * vayu_voice_real=1: the call's route as the owner sets it -- `route earpiece|speaker|headset' on
 * /dev/vayu-voice (bsd/dev/vayu_voice.c).  1 the earpiece (TAS2564 at 0x4d, the receiver), 2 the
 * loudspeaker (TAS2562 at 0x4c), 3 the headphones on the 3.5 mm jack (the WCD934x's own path on AFE
 * 0x400c, so the codec has to be up: vayu_jack>=2).  The earpiece and the speaker are the two
 * amplifiers of the one MI2S port and are switched in the worker; the headphones are a different
 * AFE leg, so the call's path is taken down and brought up on it -- a second or two of silence, once
 * per switch.  With vayu_jack>=3 (the MBHC polls the jack) the call also follows the plug by itself.
 * vayu_audio_call_route() is the route the call is on now (0: none yet), for the record.
 */
void vayu_audio_call_route_set(uint32_t route);
uint32_t vayu_audio_call_route(void);
#endif

#endif /* _SYS_VAYU_AUDIO_H_ */
