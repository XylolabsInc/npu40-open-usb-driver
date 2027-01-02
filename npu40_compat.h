// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#ifndef _NPU40_COMPAT_H
#define _NPU40_COMPAT_H

#include <asm/byteorder.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/version.h>

#if !defined(CONFIG_64BIT) || !defined(__LITTLE_ENDIAN)
#error "npu40_usb_open requires a 64-bit little-endian kernel (x86_64 or aarch64)"
#endif

static inline struct class *npu40_class_create(const char *name)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	return class_create(name);
#else
	return class_create(THIS_MODULE, name);
#endif
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 2, 0)
typedef const struct device npu40_devnode_dev_t;
#else
typedef struct device npu40_devnode_dev_t;
#endif

#endif /* _NPU40_COMPAT_H */
