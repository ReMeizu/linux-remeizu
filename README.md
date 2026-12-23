# ReMeizu kernel

Linux 6.18 for Meizu MediaTek phones. This is the `remeizu-6.18` branch.

- [Board descriptions](arch/arm64/boot/dts/mediatek/) cover the M3s, M5c,
  M5s, M6, M6T, M2 Note, M3 Note (M681 and L681), U10 and MX6.
- [Android device configurations](https://github.com/ReMeizu/android_device_meizu_a15)
  include prebuilt kernel images. The branch tip here may differ from
  those builds.
- The [Android branch](https://github.com/ReMeizu/linux-remeizu/tree/remeizu-6.18-android-full)
  adds the GPU, audio, sensors, chargers and Wi-Fi/Bluetooth drivers, and the
  configurations for Android 15 images.

This is an experimental port. No image built from this branch has been tested
on a phone yet.

## What is in this branch

| Part | State |
| --- | --- |
| Board device trees | Ten boards: MT6737M, MT6750, MT6753, MT6755 and MT6797 |
| Pin control and clocks | Drivers for these chips |
| Storage | eMMC wiring for the boards |
| Display | First code for the M5c and MX6, not finished |
| Modem, cameras, suspend | Not done |

All boards share one kernel and the same SoC drivers. Each board has its own
device tree, and M681 and L681 have separate ones too.

Known limits: on MT6755 the receive delay of GPIO32 and drive strength in
milliamps are not supported.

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
