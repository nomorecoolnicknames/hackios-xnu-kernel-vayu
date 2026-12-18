# USB drop audit — `i16-f31-super-daily-full`, the `ping=None` at `+169s`

Task f32/w4. Written against the five files in `in/` only (sha256 in the appendix). Every statement below
carries a line number. Where a claim in the brief could not be sourced from the artifacts, that is said in
plain words rather than worked around.

---

## 0. Verdict

The brief asks which of three things killed the `5141` probe at `+169s`. On the evidence provided, the
honest answer is: **none of the three can be confirmed, and the first one is contradicted.**

1. **The lines the question quotes are not in the artifacts.** `in/i16_super_tail.txt` contains no `ping`,
   no `pong`, no `DPM`, no `WDA`, no `WDS`, no `1400`, no `+151s` and no `+169s` — zero occurrences of each
   (table in section 2). `in/i16_vayu_usbnet_ecm.c` contains no `vayu_usb_idle_ms`, no `vayu_cell_wda_norm`,
   no `vayu_gpu_fair_ms` and no `vayu_5finger_exit` — zero occurrences of each.
2. **A kernel hang or panic "during WDA/IPA filter setup" is not supported.** The filter install is the last
   thing in the tail and it *succeeded*: `ACCEPT … n=19` (`i16_super_tail.txt:227`), 19 handles in the
   response (`:229-231`), 19 filter lines dumped `[00]`…`[18]` (`:232-250`). There is no `panic`, no
   `debugger` and no watchdog line anywhere in the 250 lines.
3. **This driver cannot suspend the bus on its own.** It has no idle timer at all, `vayu_usb_idle_ms` does
   not exist in it, and U3 is host-initiated. Had the host suspended the bus, the driver prints
   `vayu-usbnet: the host sleeps: the rings stopped` (`i16_vayu_usbnet_ecm.c:2196`) — that line is absent
   from the tail, which contains no `vayu-usbnet` line at all.
4. **The three knob names are not in the only kernel source provided.** The driver reads exactly six boot
   arguments (section 6).

What *is* fully documented in the code in hand, and produces exactly "TCP 5141 answers nothing while the
device is healthy", is the command port's own serialisation: one connection at a time, a blocking
`sock_receive` with a 10 s timeout, and a listen backlog of 2 (section 7). That is the cheapest explanation,
it needs no kernel fault, and f32 can rule it in or out with one probe that separates `connect` from `reply`
(section 9).

Nothing in this audit says the phone was fine at `+169s`. It says: **these five files do not contain the
observation.** The `ping=None` reading comes from the host's probe, not from any line in `in/`.

---

## 1. What was examined

| file | lines | what it is |
|---|---|---|
| `in/i16_super_tail.txt` | 250 | the tail of the `i16-f31-super-daily-full` console ring: the last 250 lines it kept |
| `in/i16_vayu_usbnet_ecm.c` | 2325 | `vayu_usbnet_ecm.c`: CDC-ECM gadget upper half, command port 5141, live log 5140, recovery |
| `in/i16_replay_jbreg_usb.txt` | 120 | host-side excerpt of a different run, addressed by `<log-line>:<text>` |
| `in/com.hakios.jbreg.plist` | 20 | the jbreg launchd job as it was (1404 B, matching `i16_replay_jbreg_usb.txt:2028`) |
| `in/com.apple.VideoProcessing.plist` | 12 | the `threading` / `max-threads` domain |

Citation convention: line numbers for `i16_super_tail.txt` and `i16_vayu_usbnet_ecm.c` are lines of those
files. `i16_replay_jbreg_usb.txt` is an excerpt whose every line carries the original log's line number as a
`NNNN:` prefix (it has 120 lines and spans log lines 123-12217), so citations to it are those prefixes — the
same numbers the run itself used.

Two facts about the shape of `i16_super_tail.txt` matter for everything below:

* it is a **merged** ring — subsystems interleave. `vayu-cell: round 3` sits at line 26, *inside* the
  launchd block that spans lines 20-51, because that is the order the bytes were written.
* it is a **tail**, not a run log. It begins mid-bring-up (`vayu-cell: UIM primary GW index 0`, line 1)
  and ends at line 250.

---

## 2. The claimed evidence is not in the artifacts

The brief quotes:

```
at +151s ping='pong'; at +169s ping=None
vayu-ipa-qmi: 0x23 gen=1 txn=4 (3326B): ACCEPT kind=ex n=19
vayu-cell-data: after 1400 ms: DPM there WDA there WDS there
```

The first quote is host-side and is not a log line in either file. The second is real, and it is
`i16_super_tail.txt:227` — the brief quotes it up to `n=19`, and the line goes on:
`... n=19 v4=0 v6=0 pipe=0 xlat=6 fw=0 warn=0 resp=94B sent=0 superseded=0` (with the `(3326B)` request size
present, as quoted). The third **does not exist anywhere in `in/`**:

| token | `in/i16_super_tail.txt` | `in/i16_vayu_usbnet_ecm.c` |
|---|---|---|
| `ping` | 0 | 5 — all command-port code: `:20`, `:1768`, `:1866`, `:1903`, `:1953` |
| `pong` | 0 | 2 — `:1768`, `:1904` |
| `DPM` | 0 | 0 |
| `WDA` | 0 | 0 |
| `WDS` | 0 | 0 |
| `1400` | 0 | 0 |
| `+151s` / `+169s` | 0 — no `+NNNs` stamp of any kind in the file | n/a |
| `vayu_usb_idle_ms` | 0 | 0 |
| `vayu_cell_wda_norm` | 0 | 0 |
| `vayu_gpu_fair_ms` | 0 | 0 |
| `vayu_5finger_exit` | 0 | 0 |
| `panic` | 0 | 0 |
| `debugger` | 0 | 0 |
| `vayu-usbnet` | 0 | n/a (it is the driver) |
| `vayu-cell-data` | 0 | 0 |

The exact commands are in the appendix. The tail's only clocks are launchd's, `1970-01-01 03:02:45.778367`
through `03:02:45.913244` (lines 20-51), and `nvt: fps-fix2: 4999 ms` (line 208). There is no way to place a
`+169s` event on this file's timeline — it does not carry one.

So the mechanism at `+169s` cannot be *read off* these artifacts. What can be done is narrower and still
useful: say what each hypothesis would have left behind, and check whether that signature is present.

---

## 3. What the tail actually does contain, to its last line

| lines | content |
|---|---|
| 1-19 | `vayu-cell` SIM bring-up: UIM, ICCID/IMSI, `DMS operating mode 5 (not online)` (13), then `vayu_cell_online=1: DMS Set Operating Mode ONLINE (ONLINE attempts 1/3, from mode 5)` (15), `network: SEARCHING` (17) |
| 20-51 | 29 launchd lines, `03:02:45.778367` → `.913244`: `mobileactivationd` spawned (20), `kpersona_find_by_type() failed` (21, 32), `exited due to SIGTRAP` (39), `service has crashed 9 times in a row` (40), `Service only ran for 0 seconds` (45), `service throttled by 10 seconds` (48) |
| 26 | `vayu-cell: round 3` — written *inside* the launchd block; the ring is merged, not sectioned |
| 52-226 | 150 `ctshim` lines plus `hakios: cellular: SIMInfo` (193 `provData=0`, 207 `provData=1`), `scm: MSA` (196-199), `nvt: fps-fix2: 4999 ms` (208), `vayu_biod` (209), `vayu-cell: round 4` (222), 4 `ctshim` notifies (223-226) |
| 227 | `vayu-ipa-qmi: 0x23 gen=1 txn=4 … ACCEPT kind=ex n=19 … resp=94B sent=0 superseded=0` |
| 228 | `0x23 tlvs(2) unk=0: 0x14:25 0x15:3288` |
| 229-231 | the 94-byte response, three 32-byte dumps |
| 232-250 | 19 filter lines `[00]` … `[18]` |
| 250 | the last line of the file; `[18]` ends with a newline |

Two readings of line 227 that the bytes support, stated as readings because `ipa-qmi`'s source is **not** in
`in/`:

* the response begins `02 04 00 23 00 57` — type 2 (response), transaction 4, message `0x0023`, length
  `0x0057` — and the first TLV present is `02 04 00 00 00 00` at `resp[000]`, i.e. result TLV, length 4,
  value 0. That reads as **success**, not as a rejection.
* the next TLV is `11 4d 00` — type `0x11`, length `0x004d` = 77 — and its value opens with `13` = 19, then
  19 four-byte entries carrying handles `00`…`12`. The arithmetic closes exactly: 77 = 1 + 19 × 4. That
  matches `n=19` and the 19 dumped filters one for one.

And one reading that stays open: `sent=0` next to `resp=94B`. The field name suggests the response was built
but not handed to the transport. That is a **lead to instrument**, not a conclusion — without the `ipa-qmi`
source the field's exact meaning is unverified, and it may simply be a counter that is only updated later.

The structural point that does not depend on any decode: **the file ends on a complete unit.** 19 filters for
`n=19`, last line terminated, no half-written line, no `panic`, no watchdog, no shutdown marker. Whatever
stopped the run did not stop it in the middle of this dump.

---

## 4. Hypothesis A — kernel hang or panic during the WDA/IPA filter setup

What this would leave behind:

* A panic prints `panic(cpu N caller …)` plus a stack. This stack boots with `debug=0x8` in
  `kern.bootargs` — visible at `i16_replay_jbreg_usb.txt:3808` — so a panic would be debugger-ready and would
  print a trace, not vanish. **0 `panic` lines in the tail.**
* A deadlock prints nothing, but freezes the ring wherever it was — quite possibly between `resp[032]` and
  `resp[064]`, or after `[11]` of 19 filters. **The dump is complete: all 19.**
* Either way, launchd could not have been scheduling anything moments before. It was: the last timestamp in
  the file is `03:02:45.913244` (`:51`), from a block that successfully spawned and reaped
  `mobileactivationd` (20-51) — and because the ring is ordered by write, the IPA lines at 227-250 were
  written *after* that, so the filter install happened at or after `03:02:45.913`.

Verdict: **not supported.** The filter install demonstrably finished and was ACKed, so a hang *during* the
setup is exactly the thing the evidence rules out. A silent hang *after* line 250 cannot be excluded from a
250-line tail — but that is a statement about what the file does not show, not a finding about WDA.

For completeness on the timeline: the arithmetic only places a `+169s` event near the end of this file if the
run's clock read `03:00:00.000` at boot. Nothing here says that, and launchd's epoch is not `1970-01-01
00:00:00`, so the clock is not uptime either — it is whatever the RTC and `settimeofday` left it at. With
boot at `03:00:00`, line 227 would sit at `≥ +165.9 s`, which is why the brief's timeline is at least
coherent. Treat that as an observation about plausibility, not a measurement.

One further note that is easy to miss and worth having on record: `mobileactivationd` was crash-looping in
this window — `SIGTRAP` at `:39`, `crashed 9 times in a row` at `:40`, rescheduled `+10 s` at `:45`/`:48`.
That is a user-land failure, unrelated to USB, and it does not explain a dead command port.

---

## 5. Hypothesis B — DWC3 suspend / USB drop

What the code says, all in `in/i16_vayu_usbnet_ecm.c`:

| fact | line |
|---|---|
| the link-change entry point `vayu_usbnet_ecm_link()` | 2184 |
| returns immediately unless `vayu_usb_recover=1` | 2186 |
| U3 branch: `usbnet_suspended = true`, `usbnet_recovery.suspends++`, `usbnet_data_abandon()` | 2189-2195 |
| U3 message: `vayu-usbnet: the host sleeps: the rings stopped` | 2196 |
| resume branch: clears the flag, `vayu-usbnet: the bus is awake: the endpoints and the rings again` | 2199-2201 |
| `usbnet_data_rewind()` on resume, guarded, `rewinds++` | 1349-1356 |
| counters printed only at end of run | 2309-2324 |
| the only periodic decisions: `usbnet_ep0_watch()` and `usbnet_config_retry()`, once per event-loop pass | 2219-2220 |
| the only back-off: `usbnet_backoff = 1000` **passes**, not milliseconds | 2240 |

There is no idle timer anywhere in this file. Nothing here decides "the bus has been quiet, stop it" — a
device cannot put a USB link into U3 by itself; the host does. `vayu_usb_idle_ms` does not exist in this
source (0 occurrences), so a comparison of `5` against `0` has nothing to attach to in the code in hand.

If the host *did* suspend, the signature is `:2196`, and it is unconditional **when recovery is on** —
recovery defaults on (`:2083-2084`, banner printed at `:2089-2092`). The tail has **no `vayu-usbnet` line at
all**, so either no link event happened, or recovery was off in that build, or the tail was cut from a buffer
that never carried them. Three possibilities, not one.

Counter-evidence from the other artifact, and it points the other way: `i16_replay_jbreg_usb.txt:12159`
records `vayu-usbnet: recovery: 0 rewinds, 1 suspends; the bus is on`. In that run the bus *did* suspend once,
the driver *did* say so, and the host came back. So the mechanism is real on this hardware, it is survivable,
and it is normally visible in the log. Its absence from the tail is therefore weak evidence against a
suspend — weak, because it depends on recovery being on.

Verdict: **possible, not evidenced.** It is the only one of the three that this driver can even observe, so it
is the one f32 should make visible rather than argue about (section 9, step 3).

---

## 6. Hypothesis C — `vayu_cell_wda_norm` / `vayu_gpu_fair_ms` / `vayu_5finger_exit`

All three names: **0 occurrences** in `in/i16_vayu_usbnet_ecm.c`, the only kernel source provided. So does
`vayu_cell-data`, `DPM`, `WDA`, `WDS`.

The complete set of boot arguments this driver reads:

| boot argument | line | effect |
|---|---|---|
| `usbnet_cmd` | 1972 | start the command port thread |
| `usbnet_log` | 2060 | start the live-log thread |
| `vayu_usb_ncm` | 2080 | CDC-NCM instead of CDC-ECM |
| `vayu_usb_recover` | 2083 | recovery; **on unless explicitly 0** |
| `usbnet_resetfix` | 2086 | ep0 re-arm; on unless explicitly 0 |
| `usbnet_static` | 2106 | address and default route set here |

Since these names are not in the source in hand, they cannot be the mechanism *as far as this evidence goes*.
They could exist in files not provided — but judging by the names alone, `vayu_gpu_fair_ms` would be a GPU
scheduling knob and `vayu_5finger_exit` a touch knob; neither is on the USB or IPA path shown here, so neither
explains a 5141 stall through this driver. `vayu_cell_wda_norm` names WDA (the modem's data aggregation), which the
`ipa-qmi`/`ipa-flt` lines at 227-250 do touch — that one is at least *plausibly* adjacent, and it is exactly
why the `sent=0` question is worth one print in f32 rather than a knob change now.

Verdict: **cannot be evaluated from these artifacts**, and setting the names in a boot-args line would be
inert. Do not carry them into f32 (section 9, step 7).

---

## 7. Hypothesis D — the command port's own 10 s stall (fully documented, no guessing)

This is not a hypothesis about hidden internals; it is the literal code path of the thing being probed.

| fact | line |
|---|---|
| the thread: `usbnet_cmd_thread()` | 1846 |
| listener bound to `en2`, `sock_listen(ls, 2)` — **backlog of 2** | 1858 |
| `patience = { .tv_sec = 10 }` | 1869 |
| `sock_accept()` — no timeout | 1875 |
| comment: *"a host that says nothing, or went away with the cable, frees this thread in 10 s"* | 1879 |
| `SO_RCVTIMEO` and `SO_SNDTIMEO` set to those 10 s | 1880-1881 |
| `sock_receive()` — the thread blocks here until a newline or 10 s | 1887 |
| `ping` → `pong` | 1903-1904 |
| reply, `sock_close`, then the console line | 1955-1957 |

One connection is served at a time. A peer that connects and never sends a newline-terminated line holds the
thread for up to 10 s; a probe that arrives inside that window gets no answer and, if the host's own timeout
is shorter than 10 s, is recorded as `ping=None`. A connect that lands while 2 are already queued is dropped
by the backlog of 2. Both produce the reported symptom with the USB link up and the kernel perfectly healthy.

How to tell this apart from a link drop on the host side is trivial and is the first item of section 9: a
stalled port still **accepts** the TCP connection (the kernel completes the handshake into the backlog); a
dropped link does not (refused / no route / timeout). One boolean separates the two worlds.

---

## 8. What cannot be decided from these files

* whether the device was alive at `+169s` — no line in `in/` carries that offset;
* whether the link went to U3 — needs `:2196`, needs `vayu_usb_recover=1` in that run's boot-args, and needs
  a `vayu-usbnet` line at all, of which the tail has none;
* whether `sent=0` on `:227` is a stuck response — the `ipa-qmi` source is not provided;
* whether that run's boot-args had recovery on — the only boot-args dump in `in/`
  (`i16_replay_jbreg_usb.txt:3808`) is truncated at `vayu_modem_ke` and belongs to the *other* run.

---

## 9. f32: what to do, in order, and what each step will show

1. **Make the probe say which failure it saw.** Report `connect_ok` and `reply` separately, with the elapsed
   time, 3 retries at 1 s spacing and a 12 s ceiling on the reply (the port's own stall is 10 s, `:1869`).
   *Connected, no reply* → the command thread is busy (section 7). *No connect* → link or kernel
   (section 5). Today's single `ping=None` merges the two.
2. **Keep a reader on TCP 5140** (the live log, `:1983`+) for the whole run. If 5140 keeps flowing while 5141
   is silent, the kernel is alive and the command thread is stuck — that alone closes the "kernel hang"
   question without a bisect. Keep the reader attached: a reader that leaves frees the thread in 20 s
   (`:2028`), which is not the same thing as the log stopping.
3. **Make the suspend question answerable.** Boot with `vayu_usb_recover=1` written explicitly (not merely by
   default, `:2083`), keep `usbnet_log=1 usbnet_cmd=1`, and grep the captured console for
   `the host sleeps: the rings stopped` (`:2196`) and `the bus is awake` (`:2201`). Either the line is there —
   and the bus dropped — or it is not, and a suspend is excluded for that run instead of being argued about.
4. **Close the `sent=0` question with one print.** In `ipa-qmi`, log one line *after* the response is handed
   to the transport (bytes accepted), or a warning if it never is. If `sent=0` means the ACK sat there, f32
   has a real data-path stall to chase and the last thing in the tail is its fingerprint. If it is just a
   counter updated later, the line is a red herring and can be dropped from the investigation for good.
5. **Add a heartbeat** — one line every ~10 s from `vayu_usbnet_ecm_tick()` (`:2214`), e.g.
   `frames in/out, events, suspended`. The counters (`:2309-2324`) are printed only at end of run, so a run
   that dies leaves no counter evidence at all. A periodic line turns "we don't know if it was alive" into a
   timestamped fact.
6. **Bisect only knobs that exist**, one at a time: `vayu_cell_online=0` versus `1` (no DMS ONLINE, no IPA
   data path), then `usbnet_cmd=1` alone versus with the cell bring-up. If the failure offset moves with the
   cell path, the data path is implicated; if it stays put, look at the host or the port.
7. **Do not add** `vayu_usb_idle_ms`, `vayu_cell_wda_norm`, `vayu_gpu_fair_ms` or `vayu_5finger_exit` to any
   boot-args line for f32. They are not in the driver (six arguments, section 6); they would be parsed by
   nothing, and their presence in the config would make a later bisect lie.
8. **Require two consecutive failures 15 s apart** before calling it a drop. The port can lose one on its own
   (section 7); a single `ping=None` is not evidence of anything.
9. **On the host side**, run `dmesg -w` and `lsusb -t` alongside the probe. A re-enumeration at the same
   offset is decisive for a link drop; nothing at all is decisive for the port stall.

---

## 10. Appendix — the exact checks

```
$ cd in
$ for p in ping pong DPM WDA WDS 1400 vayu_usb_idle_ms vayu_cell_wda_norm vayu_gpu_fair_ms vayu_5finger_exit; do
>   printf "%-22s tail=%s c=%s\n" "$p" "$(grep -c -- "$p" i16_super_tail.txt)" "$(grep -c -- "$p" i16_vayu_usbnet_ecm.c)"; done
ping                   tail=0  c=5
pong                   tail=0  c=2
DPM                    tail=0  c=0
WDA                    tail=0  c=0
WDS                    tail=0  c=0
1400                   tail=0  c=0
vayu_usb_idle_ms       tail=0  c=0
vayu_cell_wda_norm     tail=0  c=0
vayu_gpu_fair_ms       tail=0  c=0
vayu_5finger_exit      tail=0  c=0

$ grep -c "^vayu-usbnet" i16_super_tail.txt
0
$ grep -c "panic\|debugger\|watchdog" i16_super_tail.txt
0
$ grep -c "^vayu-ipa-flt" i16_super_tail.txt
19
$ grep -n "PE_parse_boot_argn" i16_vayu_usbnet_ecm.c
1972:	if (!PE_parse_boot_argn("usbnet_cmd", &on, sizeof(on)) || on != 1) {
2060:	if (!PE_parse_boot_argn("usbnet_log", &on, sizeof(on)) || on != 1) {
2080:	if (PE_parse_boot_argn("vayu_usb_ncm", &ncm, sizeof(ncm)) && ncm == 1) {
2083:	if (!PE_parse_boot_argn("vayu_usb_recover", &recover, sizeof(recover)) || recover != 0) {
2086:	if (PE_parse_boot_argn("usbnet_resetfix", &resetfix, sizeof(resetfix)) && resetfix == 0) {
2106:	PE_parse_boot_argn("usbnet_static", &manual, sizeof(manual));
```

Provenance of the inputs:

```
e527ba238af61b6f801da5e244f6001348bf29d26cb1e7a63499d7671cdd5174  in/com.apple.VideoProcessing.plist
edb230dc93db0aaeb83def19f03aebdf483059091c0a7b7bca7bad00f4cc21ed  in/com.hakios.jbreg.plist
0cb4e58d7fb7adce5598b609b75cd2b7c14c01db839e3e8af16660066f843fca  in/i16_replay_jbreg_usb.txt
37ad703689c45146b515927c4c3b174497666442889c72592952413e13292aa3  in/i16_super_tail.txt
3641bc6e5077952d379c30a70bc146ba7b442892fc70e5621b79a94116334a32  in/i16_vayu_usbnet_ecm.c
```

Line numbers in this document refer to those files as they are in `in/`, fixed by the hashes above.
