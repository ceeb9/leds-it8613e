# leds-it8613e

Linux LED class DKMS driver for the ITE IT8613E SuperIO `GPLED1`/`GPLED2` hardware LED controller (LDN `0x07`, registers `0xF8`–`0xFB`).

Exposes the board power LED at `/sys/class/leds/it8613e::power`, supports hardware blink rates (`timer` trigger), and turns the LED off during suspend by default (`sleep_off=1`). Port access is serialized via `request_muxed_region()` so it coexists with `it87` and `it87_wdt`.

Tested on a TianBei N1 PRO (Intel N150, AMI Aptio V `HCN150_MI3_0.10`, Debian 13 / Linux 6.12), where the power LED is wired to `GP50` (`0x20`) on `GPLED2` (`0xFA`/`0xFB`).

## Install

```bash
sudo apt install dkms build-essential linux-headers-$(uname -r)

sudo cp -r . /usr/src/leds-it8613e-1.0.0
sudo dkms add -m leds-it8613e -v 1.0.0
sudo dkms build -m leds-it8613e -v 1.0.0
sudo dkms install -m leds-it8613e -v 1.0.0
sudo modprobe leds-it8613e
```

On DMI-matched boards (`TianBei` / `N1 PRO`), udev autoloads the module on boot. On other IT8613E boards, load with `force=1` via `/etc/modprobe.d/leds-it8613e.conf` and add `leds-it8613e` to `/etc/modules-load.d/leds-it8613e.conf`.

### Uninstall

```bash
sudo modprobe -r leds-it8613e
sudo dkms remove -m leds-it8613e -v 1.0.0 --all
sudo rm -rf /usr/src/leds-it8613e-1.0.0 /etc/modules-load.d/leds-it8613e.conf
```

## Usage

```bash
# Off / on
echo 0 | sudo tee /sys/class/leds/it8613e::power/brightness
echo 1 | sudo tee /sys/class/leds/it8613e::power/brightness

# Hardware 1 Hz blink (4 Hz, 1 Hz, 0.25 Hz, 0.125 Hz supported; 50% duty cycle)
echo timer | sudo tee /sys/class/leds/it8613e::power/trigger
echo 500   | sudo tee /sys/class/leds/it8613e::power/delay_on
echo 500   | sudo tee /sys/class/leds/it8613e::power/delay_off
```

## Module parameters

| Parameter | Default | Description |
| --- | --- | --- |
| `sio_port` | `0` | SuperIO base port (`0x2e` or `0x4e`; `0` auto-probes both) |
| `gpled` | `2` | GPLED channel (`1` = `0xF8`/`0xF9`, `2` = `0xFA`/`0xFB`) |
| `gpio_pin` | `0x20` | GPIO pin mapping code (`0x01`–`0x3f`; `0x20` = `GP50`) |
| `sleep_off` | `1` | Force LED off during suspend (writable at runtime in sysfs) |
| `force` | `0` | Bypass DMI board check |
| `force_id` | `0` | Override expected ITE chip ID (`0` expects `0x8613`) |

## Register map (`LDN 0x07`, `GPLED2`)

| `0xFA` | `0xFB` | State |
| --- | --- | --- |
| `0x00` | `0x00` | Solid on (unmapped) |
| `0x20` | `0x01` | Off (forced low) |
| `0x20` | `0x00` | Blink 4 Hz |
| `0x20` | `0x02` | Blink 1 Hz |
| `0x20` | `0x04` | Blink 0.25 Hz (untested) |
| `0x20` | `0x06` | Blink 0.125 Hz (untested) |

## Caveats

- **S3 `deep` suspend:** `sleep_off=1` is verified under `s2idle`. In S3 `deep`, Linux runs ACPI `_PTS` after device suspend; on AMI boards where `SIOS` ORs `0xFB |= 0x02`, `0xFB` becomes `0x03` (untested). If the LED still blinks in S3, boot with `acpi_sleep=old_ordering`.
- **Trigger switching:** Due to an LED core race in blocking drivers with `blink_set`, switching straight from a software blink to a hardware blink can drop the hardware blink if a queued `LED_OFF` runs afterward. Set `trigger` to `none` first if that happens.

## License

GPL-2.0-only
