<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/xylolabs-lockup-dark.svg">
    <img src="assets/xylolabs-lockup.svg" alt="Xylolabs" width="360">
  </picture>
</p>

<h1 align="center">npu40-open-usb-driver</h1>

Out-of-tree Linux kernel driver (`npu40_usb_open`, GPL-2.0-only) providing a character device interface for USB NPU devices on 64-bit little-endian Linux (`x86_64` and `aarch64`, kernels 5.15 through 7.0).

## Build and install

Requires kernel headers for the target kernel:

```sh
make                          # or make KDIR=/lib/modules/<kernel-version>/build
make test                     # host-side pure logic unit tests (no device or headers needed)
sudo ./install.sh             # DKMS install (recommended); --uninstall removes it
```

Manual install without DKMS:

```sh
sudo make install && sudo modprobe npu40_usb_open
# Uninstall: sudo modprobe -r npu40_usb_open && sudo make uninstall
```

## Documentation

Device nodes, permissions, module parameters, and the user-space ioctl interface
are documented in the
[unified runtime documentation](https://github.com/XylolabsInc/xylo-npu-runtime/blob/main/docs/device-interface.md#npu40-usb-driver-interface).

## License

GPL-2.0-only. See [LICENSE](LICENSE). Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.
