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
- **Hardware rotation / pillarbox** (`macc_suniv.c`, `sun4i-drm`):
  Allwinner MACC 2D rotation engine (`/dev/macc` + exported
  `macc_kernel_rotate()`).  With `x8,hw-rotate;` in the panel DTS node the
  DRM primary plane exposes a logical 320x240 XRGB8888 fb0; each atomic
  commit rotates it with MACC into one of two coherent scratch buffers and
  DE-FE scales it 2x into a 640x480 pillarbox centred on the physical
  480x800 panel.  Async pageflip completes on vblank after the scratch swap.
- **Backlight**: PE12 = PWM0 -> LT1937 SHDN, 1 kHz `pwm-backlight`
  (`/sys/class/backlight/backlight`, 0..10 levels).
- **Input** (`x8-input`): 2x4 GPIO key matrix plus PA3 (TPY2) ADC resistor
  ladder (R1/R2/L2/L1, SELECT, MENU/MODE, START, VOL+/VOL-), digital sticks
  as parallel matrix contacts, standard `EV_KEY` evdev events with
  Miyoo-compatible keycodes.  The ADC ladder is always scanned together with
  the matrix so MENU/RESET + matrix hotkey combos are recognized.  RESET/MENU
  + matrix combinations are suppressed from evdev and reported as MiyooCFW
  hotkey indices through `/dev/miyoo_kbd` (`x8_miyoo_hotkey_report()`);
  a lone RESET produces a short KEY_RIGHTCTRL tap.  VOL+/VOL- also step the
  `miyoo_snd` volume directly.
- **Power / battery** (`x8_power`): `miyoo-battery` power_supply at
  `/sys/devices/platform/soc/1c23400.battery/power_supply/miyoo-battery`
  (LRADC voltage in mV, capacity, charging/full status, external power) and
  poweroff through PE2 to the power MCU.
- **MiyooCFW compatibility devices** (`x8_miyoo_compat.c`):
  `/dev/miyoo_snd` (volume 0..9 -> F1C100s HP volume; jack/TV jack false),
  `/dev/miyoo_kbd` (`GET_HOTKEY` reads and clears the queued hotkey code,
  `SET_HOTKEY` toggles custom-hotkey mode, layout/version storage),
  `/dev/miyoo_fb0` (TEFIX storage, `GET_VER` returns 0 for the sysfs
  backlight-blink path; `PUT_OSD`/mode/flip/fp-bp are ABI-compatible no-ops,
  as in upstream MiyooCFW framebuffer drivers).
- **Audio** (`sun4i-dma`, `sun4i-codec`): F1C100s support backported from
  v6.13 (sun4i DMA quirks/reset, suniv codec), ALSA card + OSS emulation
  (`/dev/dsp`, `/dev/mixer`). The LM4890 speaker amplifier is enabled by PE11
  through `allwinner,pa-gpios = <&pio 4 11 GPIO_ACTIVE_HIGH>` and DAPM
  `Speaker` routing; HP mute is released and `HPVOL=59/63` by default so
  stock-style playback works out of the box.  `sun4i_codec_suniv_set_hp_volume()`
  exposes the Miyoo 0..9 volume scale to `/dev/miyoo_snd`.  On suniv the DAC
  FIFO uses the same settings as ePOS `audio.drv` and MiyooCFW `miyoo.c`:
  `TX_TRIG_LEVEL=0x3f` and `SEND_LASAT=1` (hold the last sample on underrun);
  other SoCs keep the mainline values.
- **SD cards**: SDC1 (`mmc1`, PC0-PC5) is the boot card.  The second user
  slot SDC0 (`mmc0`) works in 1-bit mode on PF1=D0 / PF2=CLK / PF3=CMD
  (`broken-cd`, no write-protect); PF0/PF4/PF5 stay GPIO for the key matrix.
- **DTS / config**: `arch/arm/boot/dts/allwinner/suniv-f1c100s-x8.dts`,
  `arch/arm/configs/x8_defconfig` (includes ALSA/OSS emulation, DRM, MACC,
  X8 Miyoo compatibility devices, backlight, input, power, USB CDC-ACM
  gadget and earlycon on UART2).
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
partition (see `rootfs-x8/build-miyoo-x8.sh` / `build-sd-image.sh` in
`Hedzin/MiyooCFW`).
