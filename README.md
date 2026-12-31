<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/xylolabs-lockup-dark.svg">
    <img src="assets/xylolabs-lockup.svg" alt="Xylolabs" width="360">
  </picture>
</p>

<h1 align="center">npu40-open-usb-driver</h1>

Out-of-tree Linux kernel driver (`npu40_usb_open`, GPL-2.0-only) providing a character device interface for USB NPU devices on 64-bit little-endian Linux (`x86_64` and `aarch64`, kernels 5.15 through 7.0).

## Build

Requires kernel headers for the target kernel:

```sh
make
```

To build against a specific kernel tree:

```sh
make KDIR=/lib/modules/<kernel-version>/build
```

## Install

### DKMS (recommended)

```sh
sudo ./install.sh
```

To remove the DKMS installation:

```sh
sudo ./install.sh --uninstall
```

### Manual install / uninstall

```sh
sudo make install
sudo modprobe npu40_usb_open
```

To uninstall:

```sh
sudo modprobe -r npu40_usb_open
sudo make uninstall
```

## Usage

When a supported device is attached, the driver creates a character device node:

- Device node: `/dev/npu40_usb<N>` (`N = 0..7`)
- Permissions: mode `0660`, group `render` (via `99-npu40-usb-open.rules`)
- Sysfs class: `/sys/class/npu40_usb_open`

Add users who need device access to the `render` group:

```sh
sudo usermod -aG render "$USER"
```

### Module Parameters

- `check_ranges` (`bool`, default `Y`, read-only at `/sys/module/npu40_usb_open/parameters/check_ranges`): enables per-session address range validation on device memory transfers and releases.

### User-Space Interface

The user-space ABI is declared in `uapi/npu40_usb_open.h`. Only `open`, `close`, and `ioctl` are supported on `/dev/npu40_usb<N>`.

Available ioctls:

- `NPU40_USB_IOC_HOST_INFO`: query host driver version and device model identifier (available even after device disconnect)
- `NPU40_USB_IOC_DRIVER_INFO`: query device driver and firmware metadata
- `NPU40_USB_IOC_ALLOC_CMA` / `NPU40_USB_IOC_FREE_CMA`: allocate and release session-scoped device buffers
- `NPU40_USB_IOC_WRITE_CMA` / `NPU40_USB_IOC_READ_CMA`: transfer data to and from session-scoped device buffers
- `NPU40_USB_IOC_WRITE_MEM`: write core-local buffers
- `NPU40_USB_IOC_LOCK_CORE` / `NPU40_USB_IOC_UNLOCK_CORE`: acquire and release the exclusive core lock (honors `O_NONBLOCK` set via `fcntl`)
- `NPU40_USB_IOC_POST_INFER` / `NPU40_USB_IOC_WAIT_DONE`: submit execution and wait for completion

All ioctls return `0` on success or `-1` with `errno` set on error.

## Host-Side Unit Tests

Pure logic tests (range validation, allocators, and size/framing arithmetic) run without a device or kernel headers:

```sh
make test
```

## License

GPL-2.0-only. See [LICENSE](LICENSE). Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.
