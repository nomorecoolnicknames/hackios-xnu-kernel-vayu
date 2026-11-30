<!-- Made by tools/docs-gen.py from devices/vayu/device.conf. Do not edit: change that, then run tools/docs-gen.py. -->


# POCO X3 Pro (`vayu`)

| | |
|---|---|
| Vendor | Xiaomi |
| SoC | `sm8150` |
| Configuration | `make vayu_defconfig` |
| Maintainer | nomorecoolnicknames (README.md) |
| Repository | [`devices/vayu/`](https://github.com/oosexgang/hakios/tree/main/devices/vayu) |
| Firmware | `devices/vayu/pull-firmware.sh` pulls it from your own phone |

## What works

| Part | State | |
|---|---|---|
| display | works | the panel through the loader's framebuffer, 1080x2400 (vayu_vsync, vayu_wled); iOS 27 scatters a screen-sized surface's pages and copies the panel's rectangle into one contiguous run (vayu_surface_sg=1) |
| touch | works | Novatek NT36675 on QUP SPI (GPI DMA), multitouch on the 120 Hz refresh grid (vayu_nvt, vayu_qup_spi, touchscreen=1 nvt_qup=1) |
| buttons | works | power and volume through PM8150 / PM8150L PON and GPIO over SPMI (CONFIG_HAKIOS_BUTTONS) |
| cpu | works | all 8 Kryo 485 cores up to 2.96 GHz, OSM / EPSS LUT (vayu_cpufreq, cpus=8 bootcpu=7 cpufreq=1); iOS 27 keeps them up with vayu_sched_scan_fix=1 |
| gpu | partly | OpenGL ES on the Adreno 640 through Mesa / freedreno FD640, frames copied to the panel by the MDP (iOS 16.5); macOS 13.4 and iOS 27 still draw through a software Metal front end (vayu_adreno) |
| storage | partly | UFS read and /private/var read-write (ufs=2 ufs_write=1 var_store=1); iOS 27 keeps its root on the phone's own UFS, copied on write into RAM (ufsroot0 is ios27, RAM-COW); stock Files.app still incomplete on iOS 16.5 |
| audio | partly | ADSP PIL + TI TAS2562/TAS2564 speaker and microphone work (vayu_audio); the 3.5 mm jack (WCD934x, vayu_jack) is silent |
| battery | partly | the PM8150B's fuel gauge reads live; the phone does not charge under XNU and drains on USB under load |
| haptic | works | the PM8150B's motor plays iOS's own patterns and stops after each (vayu_haptic) |
| camera | partly | IMX582 rear main: 4000x3000 stills and video, its sensor timing 29.99 fps at 13190 ns a line; S5K3T2 front frames at 30.09 fps; the ultra wide OV8856 stays silent until its VANA rail (gpio 94) is switched (vayu_camera) |
| torch | partly | the PM8150L's flash module takes the sequence: Control Center asks, EN_LED_CTRL comes up and the light is off at the 30 s limit (hakios.torch); the module logs a channel fault and nobody has seen the light |
| wifi | works | WCN3990 through the modem's DSP: passive scan, WPA2 join, DHCP and HTTPS 200 on the iOS 16.5 line (vayu_wifi); the 2.4 GHz band and a group-key rekey were not repeated |
| bluetooth | partly | WCN3998 over Skywalk: the controller, LE and classic inquiry work (vayu_bt, vayu_btsk); SSP pairing stops before iOS answers the controller's User Confirmation Request |
| cellular | partly | MPSS PIL + rmtfs + QMI DMS/UIM/NAS: the SIM is ready, LTE registration and an IPv4 PDP session work (vayu_cell); the modem counts the uplink and the IPA downlink filter delivers no frame |
| network | partly | USB networking (en2: DHCP, HTTPS) and WCN3990 Wi-Fi on iOS 16.5; cellular downlink data incomplete |
| thermal | no | driver in tree (CONFIG_HAKIOS_THERMAL), not verified on hardware |
| usb | works | Synopsys DWC3 peripheral mode, loader channel and USB networking |
| sensors | partly | the SLPI's image loads and GLINK talks to it (vayu_slpi, vayu_ssc); SSC answers no service lookup, so no sensor is published yet |
| nfc | partly | NXP PN553 on I2C: CORE_RESET / CORE_INIT and nfcd's connection work (vayu_nfc); a tag read needs the firmware version the bridge reports for hw byte 0x06, and the listen bridge is clean but no Listen frame has been seen |

The state is what has been seen on this device, written down in `devices/vayu/device.conf`; a part the table does not name has not been looked at.
