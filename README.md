# Linux 6.12 for the Allwinner F1C100s X8 handheld

Out-of-tree Linux 6.12 kernel for the **X8** handheld (Allwinner F1C100s / suniv),
used by the `Hedzin/MiyooCFW` `x8-port` branch (submodule `kernel_x8`).

The base is an upstream Linux **v6.12** tree
(`adc218676eef25575469234709c2d87185ca223a`), imported as a single shallow
snapshot commit (upstream history is not included).

## X8 support added on top of v6.12

- **Display / DRM** (`sun4i-drm`, `panel-x8-ili9806e`):
  suniv F1C100s display-engine/backend/TCON0 quirks (DCLK phase/divider,
  R/B swap), new `panel-x8-ili9806e.c` for the 480x800 RGB panel with 9-bit
  SPI init through GPIO bit-banging; simplefb handover from U-Boot works.
- **Backlight**: PE12 = PWM0 -> LT1937 SHDN, 1 kHz `pwm-backlight`
  (`/sys/class/backlight/backlight`, 0..10 levels).
- **Input** (`x8-input`): 2x4 GPIO key matrix plus PA3 (TPY2) ADC resistor
  ladder (R1/R2/L2/L1, SELECT, MENU/MODE, START, VOL+/VOL-), digital sticks
  as parallel matrix contacts, standard `EV_KEY` evdev events.
- **Power / battery** (`x8_power`): `x8-battery` power_supply (LRADC voltage,
  capacity, charging/full status, external power) and poweroff through PE2 to
  the power MCU.
- **Audio** (`sun4i-dma`, `sun4i-codec`): F1C100s support backported from
  v6.13 (sun4i DMA quirks/reset, suniv codec), ALSA card + OSS emulation
  (`/dev/dsp`, `/dev/mixer`). The LM4890 speaker amplifier is enabled by PE11
  through `allwinner,pa-gpios = <&pio 4 11 GPIO_ACTIVE_HIGH>` and DAPM
  `Speaker` routing; HP mute is released and `HPVOL=59/63` by default so
  stock-style playback works out of the box.
- **DTS / config**: `arch/arm/boot/dts/allwinner/suniv-f1c100s-x8.dts`,
  `arch/arm/configs/x8_defconfig` (includes ALSA/OSS emulation, DRM,
  backlight, input, power, USB CDC-ACM gadget and earlycon on UART2).
- **Early console**: UART2 8250 driver is kept disabled in DTS (it wedges on
  this SoC); boot console uses `earlycon=uart8250,mmio32,0x01c25800`.
  `arch/arm/kernel/setup.c` contains `CONFIG_DEBUG_LL` boot progress markers
  (`X8DBG ...`) used during bring-up.

## Build

Use a case-sensitive filesystem (Linux/WSL); Windows cannot check out kernel
files that differ only by case (e.g. `xt_MARK.h` / `xt_mark.h`).

Cross compiler: Ubuntu `gcc-arm-linux-gnueabi` (ARMv5 soft-float).

```sh
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- x8_defconfig
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- -j$(nproc) zImage dtbs
```

Outputs:

- `arch/arm/boot/zImage`
- `arch/arm/boot/dts/allwinner/suniv-f1c100s-x8.dtb`

The X8 U-Boot loads `zImage` and `suniv-f1c100s-x8.dtb` from the FAT boot
partition (see `rootfs-x8/build-sd-image.sh` in `Hedzin/MiyooCFW`).