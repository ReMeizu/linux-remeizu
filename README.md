# ReMeizu kernel

Linux 6.18 for Meizu MediaTek phones. This is the `remeizu-6.18-android-full` branch.

- [Board descriptions](arch/arm64/boot/dts/mediatek/) cover the M3s, M5c,
  M5s, M6, M6T, M2 Note, M3 Note (M681 and L681), U10 and MX6.
- [Android device configurations](https://github.com/ReMeizu/android_device_meizu_a15)
  include prebuilt kernel images. The branch tip here may differ from
  those builds.
- The base is the [`remeizu-6.18`](https://github.com/ReMeizu/linux-remeizu/tree/remeizu-6.18) branch.

This is an experimental port. No image built from this branch has been tested
on a phone yet.

## What this branch adds

- Panfrost support for the Mali-T720, T860 and T880 GPUs.
- Audio drivers and codecs for MT6735, MT6755 and MT6797.
- Sensors, touch, infrared and SPI.
- Battery and charger drivers for MT6328, MT6351 and MT6353 boards.
- The MediaTek Wi-Fi and Bluetooth driver stack.
- Configurations for Android 15: `remeizu_mtk_only.config`, and the smaller
  `remeizu_mtk_slim16.config` for phones with a 16 MiB recovery partition.

## Build check

For an ARM64 cross-compilation check with GCC and the usual kernel build
dependencies installed:

```sh
make O=out ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- defconfig
make O=out ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- remeizu.config
make O=out ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- -j4 Image dtbs
```

The resulting `Image` is a development artifact. Reference-board DTBs are
compile controls and must not be substituted for Meizu board descriptions.

Upstream kernel documentation remains in [README](README) and
[Documentation](Documentation/). Original driver authorship and licenses are
retained in the source files.
