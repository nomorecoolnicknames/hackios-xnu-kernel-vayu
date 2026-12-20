# HakiOS iOS 16.5 Native AirDrop (Round f38 / n04 — POCO X3 Pro / vayu, WCN3990)

Все изменения строго opt-in за дефолтно выключенными (`=0`) boot-аргументами; при `=0` поведение побайтово идентично базовой сборке. Исходники в `ctx/` не изменялись. Никаких секретов (ключей, хешей Apple ID, MAC-адресов) в коде и логах нет.

---

## 1. Аудит 4 блоков из живого лога (`airdrop_bt_log.txt`) и решения

### Блок 1 — BLE Continuity TX (`vayu_bt_adv_bridge=1|2`, зонтик `vayu_airdrop_f38=1`)

**Что происходило в живом логе (`airdrop_bt_log.txt`):**
- WCN3990 уже корректно принимает чужие Apple Continuity BLE-маяки (`04 3e ... 1c 1b ff`, строки 291–475), поддерживает все 42 комбинации LE states (`0x201c = ff ff ff ff ff 03 00 00`, строка 161), принимает `0x2005` Random Address (строка 231) и `0x2007` TX Power (`9 dBm`, строка 236).
- Однако `vayu_bt_ble_pay=1` включал `bt_ble_fix_enabled()` (`vayu_bt.c:5200`), который **отклонял все `0xfce9` (`BD_VSC_LE_META_*`) со статусом `0x01`** (`airdrop_bt_log.txt:219-222, 256-267, 314-332, 390-407, 437-455, 489-494`), а `g_randaddr_mode = 1` отклонял `0xfd48` (`_BCM_CreateMultipleAdvInstance`) со статусом `0x01` (строка 233). В результате `bluetoothd` никогда не переходил на `0x2006`/`0x2008`/`0x200a` и телефон вообще не излучал Continuity/AirDrop BLE-маяки.

**Реальные sub-opcodes `0xfce9` из лога и их трансляция (`bsd/sys/vayu_bt_adv_bridge.h` + `bsd/dev/vayu_bt.c`):**
- `0x01` (len 5: `01 27 10 10|11|15 00` — `LE_META_ENA_FEATURES`; или len >= 24 Broadcom `MULTI_ADV_SET_PARAMS`): обновляет feature-маску / параметры; при ненулевом staged AD payload и активной маске (`mask & 0x05`) запускает legacy advertising; при `mask == 0` выключает `0x200a(0)`.
- `0x02` (`SET_ADV_DATA`) / `0x03` (`SET_SCAN_RESP_DATA`) / `0x04` (`SET_RANDOM_ADDR`): стандартные Broadcom Multi-Adv sub-opcodes (также обрабатываются для `0xfd54`).
- `0x05`: при len 2..3 — `SET_ADV_ENABLE`; при len >= 14 (`05 00 00 00 00 00 00 00 02 04 ...` из лога) — `ADV_PCF_FEATURE_SEL` (RX-фильтр сканирования: подтверждается `CC status 0`, 0 params, без влияния на рекламу/скан).
- `0x1e` (len 1: `ADV_PCF_CLEAR`): подтверждается `CC status 0`, 0 params.
- `0x32` (len 54 в логе: `32 <slot> <52B>`): полностью нулевой буфер (как в логе на сбросе слота) **не** излучает мусор и корректно выключает слот; при наличии валидной цепочки BLE AD TLV (`<= 31B`, в частности Apple `0xFF 0x4C 0x00 <type>` с опциональными Flags `02 01 XX`) извлекает AD-данные, определяет connectable (`ADV_IND`) vs non-connectable (`ADV_NONCONN_IND`) и транслирует в стандартную последовательность Core 5.x:
  1. `0x200a(0)` (если реклама уже включена и меняются параметры — требование Core 5.x §7.8.5),
  2. `0x2006` (`LE Set Advertising Parameters`, 15B: `0x00a0..0x00f0` 100–150 мс, `Own_Address_Type=1` при заданном random addr, `ch_map=0x07`),
  3. `0x2008` (`LE Set Advertising Data`, строго 32B: `1B len + 31B zero-padded` по Core 5.x §7.8.7),
  4. `0x200a(1)` (`LE Set Advertising Enable`).
- `0x35` (len 2: `35 <slot>`): отключает активный слот через `0x200a(0)`.
- **Защита `bluetoothd` и сканирования:**
  - Все ответы `0xfce9` возвращают **пустой `CC status 0x00` (0 params)** — критично для `_BCM_SubOpcodeChecker` (`vayu_bt.c:4812`).
  - Перед `0xfd48 -> 0x2005` при активной рекламе мост автоматически вставляет `0x200a(0)` (требование Core 5.x §7.8.4).
  - H4-packet-boundary-safe RX-фильтр (`vayu_bt_adv_bridge_rx_filter()`) скрывает от `bluetoothd` **только** Command Complete (`0x2006`/`0x2008`/`0x2009`/`0x200a`), порождённые самим мостом, не трогая `0x3e` LE Advertising Reports, `0x200b`/`0x200c` и собственные команды хоста.
  - В логи пишется только имя типа Continuity (`bt_continuity_name`), никогда не печатаются хеши Apple ID.
  - Режим `vayu_bt_adv_bridge=2` дополнительно открывает `g_randaddr_mode = 2` (`0xfd48 -> status 0 + instance 0`) для проверки multi-adv ветки в `bluetoothd`.

---

### Блок 2 — Конфликт `sharingd` vs `rapportd` `EPERM` (`vayu_sharingd_fix=1`, зонтик `vayu_airdrop_f38=1`)

**Причина (`airdrop_bt_log.txt:41-64`):**
```
(user/501) <Error>: Service "com.apple.sharingd" tried to register for endpoint "com.apple.private.alloy.nearby-idswake" already registered by owner: com.apple.rapportd
(user/501) <Warning>: failed activation: name = com.apple.private.alloy.nearby-idswake, flags = 0x0, requestor = sharingd[88], error = 1: Operation not permitted
```
В HakiOS `init.c` биндит `/redwood/LaunchDaemons` на `/System/Library/LaunchDaemons` (`init.c:310`), где оба демона грузятся в один домен `user/501`. Алфавитно `com.apple.rapportd.plist` регистрирует `com.apple.private.alloy.nearby-idswake` первым, из-за чего check-in `sharingd` отклоняется `launchd` с `EPERM (1)`.

**Нативное решение (`ul/userland/src/vayu_airdrop_plist.h` + `ul/userland/src/init.c`):**
- В `init.c` перед запуском `launchd` добавлена функция `airdrop_daemons_prepare()` (строго за `vayu_sharingd_fix=1` / `vayu_airdrop_f38=1`).
- Создаётся лёгкий overlay `/private/var/run/hakios_airdrop_ld`, монтируемый штатным `mount("bindfs", "/System/Library/LaunchDaemons", MNT_RDONLY | MNT_UNION, ...)` (тот же механизм, что в `init.c:331` для `/flash/bin`):
  1. Из `com.apple.rapportd.plist` чисто удаляется дубликат `com.apple.private.alloy.nearby-idswake` (сохраняя все остальные `MachServices`).
  2. В `com.apple.sharingd.plist` гарантируется владение `com.apple.private.alloy.nearby-idswake` в `MachServices`.
  3. Бинарные plist (`bplist00`) безопасно отклоняются без порчи файлов.

---

### Блок 3 — Падения `mDNSResponder` (`vayu_sharingd_fix=1` + `vayu_awdl_tx=1`)

**Причины (`airdrop_bt_log.txt:28-40, 58-62, 495-497`):**
1. **Смерть через 5.4 с после старта (`03:01:24 -> 03:01:30`):** `mkjobs.py` удаляет `KeepAlive` из системных LaunchDaemons (`inject_fairplay.c:29`), оставляя `EnablePressuredExit=true` и `EnableTransactions=true`. При завершении первой транзакции / idle `launchd` штатно гасит `mDNSResponder`, что рвёт все клиентские сессии `wifid` и очищает Bonjour-регистрации `_airdrop._tcp`.
2. **Повторный вылет ровно в момент `awdl0: attached` (`03:03:00`, строки 496–497):** в `vayu_wifi_awdl.c` созданный `awdl0` не выставлял `IFEF_AWDL`, не подключал `PF_INET6` (`fe80::` отсутствовал — особенно на фоне `vayu_ipv4_only=1`!) и не обрабатывал `SIOCGIFMEDIA32`/`SIOCGIFMEDIA64`/`SIOCGIFDEVMTU` (падал в `hakios_apple80211_ioctl` с `EOPNOTSUPP`).

**Нативное решение:**
1. В `init.c` overlay для `com.apple.mDNSResponder.reloaded.plist`: восстановление `KeepAlive=<true/>`, `EnablePressuredExit=<false/>`, удаление `EnableTransactions`, `ThrottleInterval=<integer>2</integer>`.
2. В `vayu_wifi_awdl.c` при создании `awdl0`:
   - `ifnet_set_eflags(ifp, IFEF_AWDL, IFEF_AWDL | IFEF_IPV6_DISABLED | IFEF_NOAUTOIPV6LL)` до `ifnet_attach()`;
   - немедленный `in6_domifattach(ifp)` сразу после `ifnet_attach()` для гарантированного link-local `fe80::%awdl0` (не затрагивая `vayu_ipv4_only=1` на `en0`/`pdp_ip0`!);
   - полноценная обработка `SIOCGIFMEDIA32`, `SIOCGIFMEDIA64` (`IFM_IEEE80211 | IFM_AUTO`, `IFM_AVALID | IFM_ACTIVE`) и `SIOCGIFDEVMTU` в `awdl_ifnet_ioctl()`.

---

### Блок 4 — Полный аудит и доработка AWDL mgmt/data plane (`vayu_awdl_tx=1`, зонтик `vayu_airdrop_f38=1`)

В ходе аудита `vayu_wifi_awdl.c` + `vayu_wifi_scan.c` + `vayu_wifi_wmi.c` + `vayu_wifi_sta.c` выявлены и исправлены **6 реальных багов**:

1. **КРИТИЧЕСКИЙ RX-баг (`vayu_wifi_awdl.c:755`):** `if (decap != 0 ...)` отбрасывал **100% входящих AWDL data-фреймов** от WCN3990, т.к. прошивка WCN3990 отдаёт кадры в режиме **`DECAP_NATIVE_WIFI (1)`** (`vayu_wifi_scan.c:705`), а не `DECAP_RAW (0)`. Исправлено в `awdl_proto_decap_80211()`: принимаются `DECAP_RAW (0)`, `DECAP_NATIVE_WIFI (1)` и `DECAP_8023 (3)` строго по Apple AWDL LLC/SNAP `aa:aa:03:00:17:f2:08:00`, не перехватывая ни одного кадра `en0`.
2. **КРИТИЧЕСКИЙ WMI TX-баг (`vayu_wifi_awdl.c:66,361`):** `AWDL_MGMT_FRAME_MAX` был `384U` (при лимите `WMI_TLV_MGMT_TX_FRAME_MAX_LEN = 64U` на WCN3990, см. `vayu_wifi_ap.c:115`), а поле длины inline-превью не выравнивалось по 4 байтам. Исправлено на `64U` + 4-байтное выравнивание; добавлена маркировка `desc_id = 0x5a000000 | seq` и честный учёт аппаратных подтверждений `EV_MGMT_TX_COMPL (0x7006)` (`tx_ok`/`tx_fail`).
3. **Некорректный wire-формат Sync Params TLV `0x04` и Election TLV (`vayu_wifi_awdl.c:445-487`):**
   - `TLV 0x04` имел длину 64B (пропущены 2B `ap_alignment` и 6B `chanseq` header перед 16 слотами). Исправлено на спецификационные **71 байт** (`seemoo-lab/owl` `wire.h`) с OPCLASS-кодированием каналов (`ch 6 -> 0x5106`, `ch 44 -> 0x732c`, `ch 149 -> 0x7c95`).
   - Добавлены **Election v1 (`0x05`, 21B)**, **Election v2 (`0x17`, 32B — iOS 16+)** и **Synchronization Tree (`0x10`)** как в генераторе, так и в парсере (`awdl_proto_build_af()` / `awdl_proto_parse_af()`).
4. **Риск переполнения стека ядра XNU (`vayu_wifi_awdl.c:683-684`):** `awdl_ifnet_output()` держал 3.1 КБ массивов на 16 КБ kernel stack. Вынесено в статический буфер под `awdl_tx_lock` (`bpf_tap_out` и `mbuf_freem` выполняются строго вне мьютексов).
5. **Защита `en0` STA Wi-Fi (`vayu_wifi_sta.c:2529`):** неассоциированный unicast HTT TX на `vdev 0` без активных AWDL peers мог накручивать `tx_consec_fail >= 8` и ронять `en0` под `roam_fix=1`. Unicast AWDL TX теперь разрешён только при наличии активного пира в таблице (multicast `ff02::fb` mDNS разрешён при `vayu_awdl_tx=1`).
6. **Диагностика `kern.awdl_ctl` и сброс состояния:** `vayu_awdl_reset()` очищает `awdl_proto` и счётчики `tx_ok`/`tx_fail`; `kern.awdl_ctl` показывает `txen`, `v6`, `tx_ok`, `tx_fail`, `peers`, `af_rx`, `tx`, `rx`, `drop` (без секретов).

---

## 2. Таблица boot-аргументов (все `=0` по умолчанию)

| Boot-arg | Default | Назначение |
|---|---|---|
| `vayu_airdrop_f38=1` | `0` | Зонтик: включает `vayu_bt_adv_bridge=1`, `vayu_awdl_tx=1`, `vayu_sharingd_fix=1` и `vayu_wifi_awdl=1`. Каждый подфлаг можно явно выключить (`=0`) для изоляции 1 переменной на прогон. |
| `vayu_bt_adv_bridge=1\|2` | `0` | `1`: мост `0xfce9`/`0xfd54` -> `0x2006`/`0x2008`/`0x2009`/`0x200a` + RX CC-фильтр + пауза перед `0x2005`. `2`: дополнительно разрешает `0xfd48` -> `status 0 + inst 0`. |
| `vayu_awdl_tx=1` | `0` | Включает WCN3990 AWDL TX/RX (64B WMI mgmt, 71B Sync TLV, Election v2, `DECAP_NATIVE_WIFI` RX, `IFEF_AWDL` + `in6_domifattach` `fe80::`, `SIOCGIFMEDIA`). |
| `vayu_sharingd_fix=1` | `0` | `init.c` `bindfs MNT_UNION` overlay для `rapportd.plist` / `sharingd.plist` (`nearby-idswake`) и `mDNSResponder.reloaded.plist` (`KeepAlive=true`, `EnablePressuredExit=false`). |

---

## 3. Состав файлов в `/home/vlad/brawl2/f38-work/neon/n04_i16_airdrop/`

- `REPORT.md` — этот отчёт.
- `apply_n04_airdrop.py` — идемпотентный патчер (устанавливает 3 чистых C11-заголовка и патчит `vayu_bt.c`, `vayu_wifi_awdl.c`, `vayu_wifi.c`, `init.c`).
- `vayu_bt_adv_bridge.h` — pure-C11 движок моста BLE Continuity (`0xfce9`/`0xfd54` -> `0x2006`/`0x2008`/`0x2009`/`0x200a` + RX-фильтр).
- `vayu_wifi_awdl_proto.h` — pure-C11 движок AWDL (PSF/MIF 71B Sync + Election v1/v2 + OPCLASS, Peer Table + Master Election, IPv6 LLC/SNAP encap/decap).
- `vayu_airdrop_plist.h` — pure-C11 XML plist sanitizer для `init.c` (freestanding `libmini`-совместимый).
- `test_n04_airdrop.c` и бинарник `test_n04_airdrop` — C11 unit-тест.

---

## 4. Верификация

1. **Идемпотентность `apply_n04_airdrop.py` на копии в `/tmp/n04_test/`:**
   - Run 1: установлены 3 заголовка; `vayu_bt.c` (11 edits, 0 skipped), `vayu_wifi_awdl.c` (15 edits, 0 skipped), `vayu_wifi.c` (1 edit, 0 skipped), `init.c` (2 edits, 0 skipped).
   - Run 2: все 3 заголовка и все 29 правок `[SKIP]` (0 изменений).
2. **Сборка патченного `init.c` (freestanding + `libmini`):**
   - `python-zig cc -std=c11 -ffreestanding -Wall -Wextra -Werror -Wno-comment -Wno-unused-function -O2 ... -c init.c -o init.o` -> успешно (`init.o`, 498 KB, 0 ошибок и 0 предупреждений в добавленном коде).
3. **C11 unit-тест `test_n04_airdrop.c`:**
   - `python-zig cc -std=c11 -Wall -Wextra -Werror -pedantic -O2 -o test_n04_airdrop test_n04_airdrop.c && ./test_n04_airdrop`
   - Результат: **`test_n04_airdrop: 75 checks, 0 failures`**.

---

## 5. План поэтапного RAM-прогона (1 переменная на прогон)

1. `vayu_sharingd_fix=1` — проверить отсутствие `failed activation ... nearby-idswake (error=1)` и стабильную работу `mDNSResponder` без `Client mDNSResponder terminated`.
2. `vayu_bt_adv_bridge=1` (затем опционально `=2`) — проверить в логе `vayu-bt: adv_bridge: ... -> legacy LE HCI` и `controller CC 0x200a status 0 (real)` без поломки `0x3e` LE сканирования.
3. `vayu_awdl_tx=1` — проверить `awdl0: IFEF_AWDL + PF_INET6 (fe80::) attach: 0 (ready)`, `sysctl kern.awdl_ctl` (`tx_ok>0`, `peers>0` рядом с iPhone/Mac) и сохранность `en0` STA Wi-Fi.
4. `vayu_airdrop_f38=1` — комплексный прогон видимости AirDrop и передачи файла с соседним iPhone/Mac.
