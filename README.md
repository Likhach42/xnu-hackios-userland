# HackiOS XNU userland

The user space of HackiOS XNU: what Darwin 26 and 27 need on a Qualcomm phone besides the kernel.

It is the `userland/` submodule of the kernel's tree and is built from there: the scripts take the cross compiler, the
board tables, the APFS tools and the GPU driver (`gpu/`) from the kernel around them.

| Directory | What |
| --- | --- |
| `darwin/` | Darwin 26 and 27: the scripts that build the images, the libraries put into Apple's programs, the tools that unpack an IPSW. [Its README](darwin/README.md) |
| `components/` | What makes a subsystem work, a directory each: sound, camera, location, wallpaper, the status bar, tweaks |
| `init/` | The first programs: `stage0`, `init` (process 1 until Apple's launchd), `var_store` |
| `base/` | The small image's own programs, its job lists (`rc.jobs.*`) and `build.sh`, which builds it |
| `libsyscall/` | `libmini`, the small C library of the first programs |
| `tools/` | `arm64/` (`pacstrip`), `sapd/`, `font_trim.py`, `samples.py` |
| `tests/` | Host tests, none of which needs a phone: `tests/run.sh` |

`base/` and `tools/` began with the port of Darwin 16.5. Darwin 26 and 27 still take the injected libraries, the audio
plug-in and the job lists from there.

There are no Apple files here. The system comes from your own IPSW.

## The phone's firmware

It belongs to the phone's maker and is not in the repository. Take it from the phone it will run on:

```sh
adb pull /vendor/firmware/a660_{gmu.bin,sqe.fw,zap.mdt,zap.b00,zap.b01,zap.b02} fw-gpu/      # GPU (gpu=1)
adb pull /vendor/firmware_mnt/image/wpss.{mdt,b02,b03,b04,b05,b06,b07} fw-wifi/              # Wi-Fi (wifi=1)
adb pull /vendor/firmware_mnt/image/adsp.{mdt,b02,...,b36} fw-audio/                         # sound (adsp=1)
adb pull /vendor/firmware/aw8697_haptic.bin fw-haptic/                                       # haptics
adb pull /vendor/bt_firmware/image/ fw-bt/                                                   # Bluetooth (bt=2)
```

The names are the POCO X5 Pro's. The `fw-*` directories go at the top of this repository, beside `base/`, whose
`build.sh` reads `../fw-*` and prints which of them went in. `.gitignore` keeps them out of commits. Wi-Fi also needs
`fw-wifi/mac`, the radio's address on one line, and `fw-wifi/network`, the network's name and password.

## License

The [Apple Public Source License 2.0](LICENSE). Files with an `SPDX-License-Identifier` say their own.

By OOSEX GANG: [@oodze](https://t.me/oodze), [@netusd](https://t.me/netusd), [@wannqn](https://t.me/wannqn),
[@hxfuxyyXD](https://t.me/hxfuxyyXD). News: [t.me/oosexgangdevs](https://t.me/oosexgangdevs).
