# The iOS 27 kernel line (xnu-12377)

The kernel this port runs iOS 27 with: Scion's iOS 27 kernel ([Scion-Project/xnu](https://github.com/Scion-Project/xnu),
commit `c2f63b2`: xnu-12377.121.6 with Scion's iOS 27 layer, APSL 2.0) and this phone's board and drivers on top, ported
from the iOS 16.5 line (`xnu/`). Apple has not published xnu-12377.121.6 (its newest xnu-12377 tag is 12377.81.4), so the
base is Scion's public tree at the commit this work started from.

- `hakios.patch`: our changes to the base's files; `files/`: the new files (the VAYU board, `bsd/dev/vayu_*.c`,
  `PORTING.md`, `tools/vayu/`).
- `xnu/line.sh apply ios27 [DIR]` fetches the base by its commit and lays this over it (default `xnu-src/ios27`);
  `xnu/line.sh export ios27 DIR` is the reverse.
- Build: on a Mac with Xcode and the KDK, `tools/vayu/build-mac.sh` (see `files/PORTING.md`); the kernel is
  `BUILD/obj/DEVELOPMENT_ARM64_VAYU/mach.development.vayu`. It needs the boot loader's xnu-12377 mode (`xnu=12377`).

Everything that touches the phone's hardware is behind a boot argument and off by default (the head of each driver lists
its own).

## State (runs on the phone, November 2026)

- iOS 27 boots over USB NBD or directly from the `ios27` UFS partition (`sda34` with RAM copy-on-write) through
  `kern.hakios_switch_root` -> `launchd` -> `backboardd` -> `SpringBoard`.
- With `vayu_spawnattr=27`, `Adreno 640` GPU zero-copy scanout (`vayu_adreno`), and the Novatek `NT36675` 240 Hz touch
  driver (`vayu_nvt`), SpringBoard draws the Home Screen, App Library, Settings, and Control Center on the panel.
- Multi-core SMP stability (`vayu_sched_scan_fix=1`, batched clutch runqueue scan dropping worst IRQ-masked sections
  under 500 us) verified across a 22-minute run with 0 panics and panic watchdog enabled (`vayu_irq_masked_diag_mode=2`).
- The VAYU driver suite (audio, Wi-Fi, Bluetooth, cellular/IPA/QMI, cameras, GNSS, FastRPC, cpufreq, haptics, IR,
  UFS/NBD, IRQ-masked tracing) is ported behind `vayu27=1` and individual opt-in boot arguments (all off by default).
- Single-core (`cpus=1`) and SMP (`cpus=7`) runs complete cleanly with `interrupt-masked-debug-mode=0` (`p39f-irqoff`
  3/3); the `sched_clutch` `pset_lock` scan fix (`vayu_sched_scan_fix`) is under phone validation before merging.
- `vayu_fbthumb=N` puts a thumbnail of what the panel shows into the kernel's log every N seconds; `tools/fbthumb2png.py`
  turns a log back into pictures.
