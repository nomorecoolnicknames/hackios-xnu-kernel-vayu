# f38 (n05) — Cellular, Voice Calls, Personal Hotspot, LTE & SMS Report (iOS 16.5 / vayu)

## Executive Summary

Audited `cell_calls_hotspot_log.txt` against the iOS 16.5 kernel (`i16_k`) and userland (`i16_ul`) trees and resolved all four live-log failures strictly behind default-off (`=0`) opt-in boot-args (`vayu_f38=1` umbrella + four individual flags). All fixes use native XNU/iOS mechanisms, expose zero secrets, and are delivered as an idempotent patch script (`apply_n05_cell_calls_hotspot.py`) verified on a clean copy in `/tmp/n05_test/` plus a C11 unit test (`test_n05_cell.c`, 85/85 checks passing under `-std=c11 -pedantic -Wall -Wextra -Werror`).

---

## Boot-Arguments (All Default `0`)

| Boot-arg | Default | Umbrella | Effect |
|---|---:|---|---|
| `vayu_f38` | `0` | — | Enables `vayu_calls_fix`, `vayu_hotspot_fix`, `vayu_lte_fix`, `vayu_sms_fix` (and defaults `vayu_wifi_ap=1`, `vayu_hotspot=1`, `vayu_blastdoor=1`) unless individually set to `=0`. |
| `vayu_calls_fix` | `0` | `vayu_f38=1` | `apphangd.m`: universal runtime `NSXPCInterface` scan (`objc_getClassList` + `class_copyMethodList`), `NSSecureCoding`-only fallback class set, runtime `TUCallStatus` probe, `pickRouteWithUniqueIdentifier:` support. `vayu_audio.c`: immediate `q6voice` teardown on hangup during ringing/dialing. |
| `vayu_hotspot_fix` | `0` | `vayu_f38=1` | `ctshimd.m`: `userAuthenticated=1` / `activationFailure=0` on SIM+registered, `pdp_ip0` `UP\|RUNNING`+IPv4 readiness check, `CT_DATA_CONNECTION_ACTIVATING` while asserted, initial tethering push on registration, delegate push on `pdp_ip0` up, `misPdpMaxHosts=5`, `copyTetheringInterfaceName`/`tetheringInterfaceName`. `vayu_wifi.c`/`vayu_wifi_ap.c`: default `vayu_wifi_ap=1`. `init.c`: default `vayu_hotspot=1`. |
| `vayu_lte_fix` | `0` | `vayu_f38=1` | `vayu_cell_data.c`: `DL agg=0` with `1 x 2048` request + benign `0x3f` log note. `vayu_cell_net.c`: RX MRU `>= 1500 B` (fixes 1411..1500 B inbound TLS drops on 1410-MTU `pdp_ip0`) + unconditional default-route reassert after Wi-Fi takeover. `net_test.m`: `sig` ordering fix, `!en0HasIp` failover, empty `Global/DNS` auto-republish. |
| `vayu_sms_fix` | `0` | `vayu_f38=1` | `vayu_sms.c`: skip 20-slot Raw Read error storm on QMI error 47 (`DEVICE_NOT_READY`) with 5 s early retry (up to 6x), suppress repeated quiet 0-message log spam, tag 0 (`MT_READ`) check on initial sweep. `ctshimd.m`: answer `getSmsReadyState:completion:` and `getSmscAddress:completion:`. |
| `vayu_blastdoor` | `0` | `vayu_f38=1` | Existing `vayu_sandbox_blastdoor.h` hook in `bsd/kern/kern_minimac.c` (verified/defaulted when full XNU tree is patched). |

---

## Detailed Findings & Fixes

### 1. Calls: `apphangd` `callstatecontroller` (`TUCallServicesXPCServer`) & Call Lifecycle

**Live-log evidence (`cell_calls_hotspot_log.txt`):**
- 5/6 TelephonyUtilities services resolved Apple's native `*ServerXPCInterface`, but `callstatecontroller` fell back to `srv=manual, cli=manual`.
- Every client (`pid 40 bluetoothd`, `pid 115`, `pid 21 SpringBoard`) invalidated immediately without reaching `forwardInvocation:`.

**Root causes found:**
1. **Hardcoded selector miss (`apphangd.m:404-436`):** `apple_tu_xpc_interface()` only probed `"callServicesServerXPCInterface"` / `"callServicesClientXPCInterface"` on 8 fixed classes. In iOS 16.5 `TelephonyUtilities.framework`, the `callstatecontroller` interface builders live under different class/category method names (e.g. `NSXPCInterface` category methods such as `callServicesDaemonDelegateXPCInterface` / `callServicesDaemonObserverXPCInterface` or `TUCallServicesInterface` / `TUCallCenter`).
2. **Broken manual `NSSecureCoding` fallback (`apphangd.m:326-347`):** `telephony_classes()` inserted `[NSObject class]` into the `NSSet`. Because `NSObject` does **not** conform to `NSSecureCoding`, `[interface setClasses:classes ...]` throws `NSInvalidArgumentException`, which `@catch (__unused NSException *e) {}` silently swallowed — leaving zero allowed classes registered on any manual interface. It also omitted `NSOrderedSet`, `NSIndexSet`, `NSValue`, `NSLocale`, `NSPersonNameComponents`, `CX*`, and `CN*`.
3. **Wrong `TUCallStatus` enum constants (`apphangd.m:764-771`):** Hardcoded `DIALING=1, SENDING=2, RINGING=3, INCOMING=4, ACTIVE=5, HELD=6, DISCONNECTING=7, DISCONNECTED=8`. In Apple's `TelephonyUtilities` (`TUCall.h` / `CTCallStatus`), `Active=1, Held=2, Sending/Dialing=3, Awaiting/Incoming=4, Disconnecting=5, Disconnected=6`. Active calls were reported as `Disconnecting` and ended calls (`8`) never dismissed the call UI.
4. **30-second `q6voice` hangup stall during ringing/dialing (`vayu_audio.c:6545-6565`):** While `!voice.started`, `call_audio_thread()` slept 2 s, retried `voice_start()`, and executed `continue;` **before** checking `call_audio_pending == 2`. Any declined, missed, or aborted call before `CONVERSATION` kept AFE/amps/`q6voice`/mic locked for the full 30 s `call_audio_retry` window.

**Fixes:**
- Added `apple_tu_discover_interfaces()` in `apphangd.m` (`main()`, single-threaded before listeners start): walks `objc_getClassList` + `class_copyMethodList(object_getClass(cls))` across `NSXPCInterface`, all `TU*` classes, and all classes loaded from `TelephonyUtilities`, invokes 0-arg `+*Interface` class methods inside `@try/@catch`, indexes every returned `NSXPCInterface` by `protocol_getName(iface.protocol)` (plus `protocol_conformsToProtocol` fallback for `TUCallServicesXPCServer` / `TUCallCenterXPCServer` / `TUCallServicesXPCClient` / `TUCallCenterXPCClient`), logs every discovered builder, and pre-populates `g_method_types`.
- Fixed `telephony_classes()` under `vayu_calls_fix=1` to exclude `NSObject` and include `NSOrderedSet`/`NSIndexSet`/`NSValue`/`NSLocale`/`NSPersonNameComponents`/`NSDateComponents`/`NSAttributedString` plus `NSSecureCoding`-conforming `TU*`/`CX*`/`CN*` classes.
- Added `tu_status_probe_runtime()` using Apple's `TUCallStatus` values self-verified via `dlsym(RTLD_DEFAULT, "TUStringForCallStatus")`.
- Added `pickRouteWithUniqueIdentifier:` handling in `handle_call_selector()`.
- Fixed `call_audio_thread()` in `vayu_audio.c` to check `call_audio_pending == 2` before retrying `START VOICE` and sleep in 100 ms chunks, tearing down `q6voice` in `<= 100 ms` on hangup during ringing.

---

### 2. Personal Hotspot (`misd` + `ctshim` + `bootpd` + `ap1` + PF NAT)

**Live-log evidence (`cell_calls_hotspot_log.txt`):**
- At boot (`03:01:24`, before WDS finished), `ctshim` answered `misd[95]` with `carrierEnabled=1 userAuthenticated=0 asserted=0 failure=2 hosts=1 data call=down interface=absent`.
- Immediately at `03:01:25`, `launchd` logged `Disabling service com.apple.bootpd`.
- Subsequent `setPacketContextActiveByServiceType` and `setAssertionForConnectionType` calls (`connType=0`) still logged `data call down, tethering interface absent`, and `misd` dropped its assertion right as `pdp_ip0` came up.

**Root causes found:**
1. **`userAuthenticated` conflated with live PDP state (`ctshimd.m:2034-2037`):** `authenticated = (cell->sim_ready && data_up && pdp_up)` returned `0` and `activationFailure = CT_TETHER_AUTH_FAILURE (2)` whenever `misd` queried before WDS finished. `misd` treated `AUTH_FAILURE` as carrier rejection and disabled `com.apple.bootpd`.
2. **`pdp_ip0` existence vs IPv4 readiness (`ctshimd.m:1876, 1997, 4053`):** `vayu_cell_net.c` attaches `pdp_ip0` at boot in `link down` state, so `if_nametoindex("pdp_ip0") != 0` was always true and never generated a transition when `pdp_ip0` later received its IPv4 address and `IFF_UP|IFF_RUNNING`.
3. **Missing `ACTIVATING` state & initial push (`ctshimd.m:2005, 3289-3300`):** While `misd` had asserted tethering before WDS finished, `CTDataConnectionStatus.state` remained `INACTIVE (0)` instead of `ACTIVATING (1)`. Furthermore, `registerForNotifications:completion:` pushed only `notify_one_client()` and never pushed `tetheringStatus:` / `connectionStateChanged:`.
4. **Hotspot data-plane audit (`init.c`, `vayu_wifi.c`, `vayu_wifi_ap.c`, `vayu_wifi_net.c`):**
   - `init.c` (`hotspot_prepare()`): clears `Disabled` on `com.apple.bootpd`, sets `net.inet.ip.forwarding=1`, confirms `/dev/pf`, `if_bridge`, `/usr/libexec/misd`, `/usr/libexec/bootpd` present.
   - `vayu_wifi_ap.c` + `vayu_wifi_net.c`: full `ap1` SoftAP ifnet (`IFNET_SUBFAMILY_WIFI`, `IFT_ETHER`, WPA2-PSK/CCMP 4-way RSN, `SIOCSIFFLAGS` / `SIOCADDMULTI` compatible with `if_bridge`/`bridge100`, `HakiosWLANHostAPStart`).

**Fixes:**
- `ctshimd.m`: added `tether_pdp_if_ready()` (`getifaddrs()` checking `pdp_ip0` `IFF_UP|IFF_RUNNING` + non-zero `AF_INET`); `tether_data_call_up()` checks `kern.vayu.cellular_data != 0 || tether_pdp_if_ready()`; `make_tethering_status()` sets `userAuthenticated=1`, `activationFailure=0` when SIM is ready/registered, defaults `misPdpMaxHosts=5` (unless `ct_tether_hosts` set), and distinguishes `pdp_ip0` vs `bridge100` in logs.
- `make_tethering_connection_status()` reports `CT_DATA_CONNECTION_ACTIVATING (1)` while asserted and `CT_DATA_CONNECTION_ACTIVE (2)` once `pdp_ip0` is up, with `interfaceName = @"pdp_ip0"`.
- `tether_result_for_selector()` also matches `copyTetheringInterfaceName` / `tetheringInterfaceName`.
- `registerForNotifications:completion:` pushes initial tethering status to clients registering tethering delegates; `poll_state()` adds `tether_pdp_if_ready()` bit (`16`) to `tether_state` so `pdp_ip0` IPv4 bring-up immediately triggers `notify_tethering_clients()`.
- `vayu_wifi.c`, `vayu_wifi_ap.c`, `init.c`: default `vayu_wifi_ap=1` and `vayu_hotspot=1` under `vayu_hotspot_fix=1` / `vayu_f38=1` (overridable via `=0`).

---

### 3. LTE Mobile Data (WDA `0x3f`, Large TCP/TLS Packets, Wi-Fi <-> LTE Route & DNS)

**Live-log evidence (`cell_calls_hotspot_log.txt`):**
- `WDA tx` / `WDA rx` decoded byte-for-byte: all TLV IDs (`0x11`..`0x1b`), field order, and little-endian encoding match `libqmi` `qmi-service-wda.json` (`0x0020`).
- `WDA rx` returned `TLV 0x11=2` (Raw IP), `TLV 0x12=5` (UL QMAP), `TLV 0x13=0` (DL agg DISABLED), `TLV 0x16=0x3f` (63), `TLV 0x18=0x7c00` (31744).
- Immediately afterward, `vayu-dl-fix5` delivered a **178-byte** bare IPv4 packet (`178 > 63`) on `wan-rx` (`buffer_size=16384`, `ENDP_AGGR(11)=0`), proving that with `DL agg=0` the modem does **not** truncate packets to 63 bytes (SM8150 MPSS returns `0x3f` from its embedded IPA hardware cap when DL aggregation is disabled/offloaded).

**Real bugs found affecting large TCP/TLS packets & Wi-Fi/LTE switching:**
1. **Inbound 1411..1500 B packet drops (`vayu_cell_net.c:1783`):** `vayu_cell_net_input()` rejected any RX packet with `total > ifnet_mtu(ifp)`. Because WDS configures `pdp_ip0` MTU to `1410`, any inbound carrier TCP/TLS segment of `1411..1500 B` was silently dropped (while small DNS/ICMP packets succeeded!).
2. **Stale `applied.route_set` blocks default-route recovery (`vayu_cell_net.c:1262, 1817`):** When `pdp_ip0` comes up before Wi-Fi, `applied.route_set` becomes `true`. When `en0` later overwrites the kernel default route and then drops outdoors, `vayu_cell_net_reassert_default()` checked `!applied.route_set` (FALSE) and did nothing.
3. **Failover signature ordering & DNS loss (`net_test.m:1336-1356`):** `sig` was built *before* `use_rank_last` flipped; `en0` active-without-IPv4 did not trigger failover; empty `State:/Network/Global/DNS` while `pdp_ip0` was primary was not repaired.

**Fixes:**
- `vayu_cell_data.c`: under `vayu_lte_fix=1` / `vayu_f38=1`, forces `DL agg=0` with self-consistent `1 x 2048` request (unless overridden) and replaces the misleading `0x3f` truncation warning when `DL agg=0` with an accurate diagnostic note.
- `vayu_cell_net.c`: raises RX MRU floor to `1500 B` (`rx_limit = max(ifnet_mtu(ifp), 1500)`) in `vayu_cell_net_input()` while keeping TX strictly bounded by `ifnet_mtu(ifp)`; allows `vayu_cell_net_reassert_default()` to delete stale `pdp_ip0` routes (via `cell_net_route_delete()`, which never touches `en0`'s route) and re-add `pdp_ip0`'s default route even if `applied.route_set` was previously `true`.
- `net_test.m`: evaluates failover/restore *before* computing `sig`, treats `en0` `!en0Active || !en0HasIp` as lost, and forces republish if `Global/DNS` is empty while `pdp_ip0` is primary.

---

### 4. SMS & `vayu_blastdoor=1`

**Live-log evidence (`cell_calls_hotspot_log.txt`):**
- Initial `vayu-sms` boot sweep raced USIM initialization (`UIM slot 2: card state 1, app 0: USIM, state 1`), producing QMI `error 47` (`DEVICE_NOT_READY`) on `List Messages` and 20 refused `Raw Read`s on storage 0 (UIM).
- 60 seconds later (once USIM was ready), `list messages (tag 1)` (`MT_NOT_READ`) succeeded (`result 0 error 0`) with 0 unread messages on SIM storage 0, and then spammed `list messages: tag 1 answered; storage 0 lists 0 message(s)` every 60 s.
- Incoming SMS (Class 0/1/3/4/5) use WMS routes `storage 255, action transfer-only` (delivered via QMI Event Report indication directly to `/dev/vayu-sms` -> `vayu_smsd` -> `/private/var/hakios/sms.db`); Class 2 uses `storage 0, store-and-notify`.
- Outgoing SMS via `/redwood/bin/vayu-sms send` uses `VAYU_SMS_IOC_SEND` -> QMI WMS Raw Send (`0x0020`). For `MobileSMS`/`imagent`, `ctshim` previously left `getSmsReadyState:completion:` and `getSmscAddress:completion:` unanswered (`nil`/`0`), and `vayu_smsd` notes that Apple's `/private/var/mobile/Library/SMS/sms.db` + `CoreTelephonyClientSMSDelegate` / `CTMessageCenter` delivery bridge is a separate layer beyond `vayu_smsd`'s `/private/var/hakios/sms.db`.
- **`vayu_sandbox_blastdoor.h` / `kern_minimac.c`:** `vayu_sandbox_blastdoor.h` is present in `ctx/i16_k/` and `vayu_blastdoor=1` is in the live boot-args (`live_cam_repro.txt:6`), while `bsd/kern/kern_minimac.c` itself was not exported into `ctx/i16_k/`. `apply_n05_cell_calls_hotspot.py` automatically verifies `vayu_sandbox_blastdoor.h` integration when run against the full XNU tree and wires `vayu_f38=1` -> `vayu_blastdoor=1` default (unless `vayu_blastdoor=0`).

**Fixes:**
- `vayu_sms.c`: on QMI `error 47` (`DEVICE_NOT_READY`), skips the 20-slot Raw Read sweep and schedules a bounded 5 s early retry (up to 6 attempts) instead of waiting 60 s; suppresses repeated quiet 0-message log lines; checks `tag 0` (`MT_READ`) as well on initial/explicit sweeps when `tag 1` returns 0 unread.
- `ctshimd.m`: answers `getSmsReadyState:completion:` (`YES`/`1` when SIM ready + `/dev/vayu-sms` readable) and `getSmscAddress:completion:` (`@""`).

---

## Verification

1. **Idempotent patch verification on clean copy (`/tmp/n05_test/`):**
   - Pass 1: `41 applied, 0 already present` across 10 files (`apphangd.m`, `vayu_audio.c`, `ctshimd.m`, `vayu_wifi.c`, `vayu_wifi_ap.c`, `init.c`, `vayu_cell_data.c`, `vayu_cell_net.c`, `net_test.m`, `vayu_sms.c`), brace balance verified on every file.
   - Pass 2: `0 applied, 41 already present` (100% idempotent).
2. **Host C11 unit test (`test_n05_cell.c`):**
   - Compiled with `python3 -m ziglang cc -std=c11 -Wall -Wextra -Werror -O2` and `-std=c11 -pedantic -Wall -Wextra -Werror -O0` (links directly against `vayu_bb_qmux.h` and `vayu_sandbox_blastdoor.h`).
   - Result: `test_n05_cell: 85 checks, 0 failure(s)`.

## On-Device Follow-Ups (RAM-Probe with `vayu_f38=1`)
1. Confirm `apphangd: apple-iface-scan:` resolves native `TUCallServicesXPCServer` & `TUCallServicesXPCClient` and `callstatecontroller` stays connected for `bluetoothd` & `SpringBoard`.
2. Confirm `misd` sees `userAuthenticated=1 failure=0`, keeps `com.apple.bootpd` enabled, creates `bridge100` + `ap1` + PF NAT when Personal Hotspot is toggled on.
3. Confirm large HTTPS/TLS downloads (`> 1410 B` segments) over `pdp_ip0` and outdoor Wi-Fi -> LTE -> Wi-Fi failover.
4. On the build VM full XNU tree, verify `bsd/kern/kern_minimac.c` includes `vayu_sandbox_blastdoor.h` (the patch script checks and reports this automatically).
