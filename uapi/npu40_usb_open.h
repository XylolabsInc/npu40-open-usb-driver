// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#ifndef _UAPI_NPU40_USB_OPEN_H
#define _UAPI_NPU40_USB_OPEN_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define NPU40_USB_HOST_MAGIC		'H'
#define NPU40_USB_DEV_MAGIC		'R'

/* Core-local memory types for NPU40_USB_IOC_WRITE_MEM. */
#define NPU40_USB_MEM_CTRL		0U
#define NPU40_USB_MEM_IMEM		1U
#define NPU40_USB_MEM_CMEM		2U
#define NPU40_USB_MEM_DMEM		3U
#define NPU40_USB_MEM_WMEM		4U
#define NPU40_USB_MEM_RMEM		5U
#define NPU40_USB_MEM_L2SRAM		6U

/* Host driver metadata (natural C alignment, 36 bytes). */
struct npu40_usb_host_info {
	__u16 version[4];
	__u32 drv_pad[2];
	__u32 product;
	__u32 prod_pad[3];
	__u16 dev_revision;
	__u16 tail_pad;
};

/* Device driver and chip identity (packed, 96 bytes). */
struct npu40_usb_drv_info {
	__u16 version[4];
	__u32 drv_pad[4];
	__u32 device_flags;
	__u32 device_pad;
	__u32 cma_total_pages;
	__u8 release_ver[4];
	__u64 build_date;
	__u32 reserved[12];
} __attribute__((packed));

/* Contiguous device memory allocation (packed, 16 bytes). */
struct npu40_usb_cma_alloc {
	__u64 alloc_size;
	__u64 phys_addr;
} __attribute__((packed));

/* Contiguous device memory release (packed, 8 bytes). */
struct npu40_usb_cma_free {
	__u64 phys_addr;
} __attribute__((packed));

/* Contiguous device memory read/write request (packed, 32 bytes). */
struct npu40_usb_cma_io {
	__u64 user_ptr;
	__u64 data_size;
	__s64 offset;
	__u64 phys_addr;
} __attribute__((packed));

/* Core-local memory write request (packed, 32 bytes). */
struct npu40_usb_mem_wr {
	__u64 user_ptr;
	__u64 data_size;
	__s64 offset;
	__u16 cluster_id;
	__u16 core_id;
	__u32 mem_type;
} __attribute__((packed));

/* Core selector for program start and unlock (packed, 4 bytes). */
struct npu40_usb_core_sel {
	__u16 cluster_id;
	__u16 core_id;
} __attribute__((packed));

/* Completion wait request (packed, 12 bytes). */
struct npu40_usb_core_wait {
	__u64 timeout_ms;
	__u16 cluster_id;
	__u16 core_id;
} __attribute__((packed));

/* Exclusive core lock request/reply (packed, 13 bytes). */
struct npu40_usb_core_lock {
	__u64 lock_count;
	__u16 cluster_id;
	__u16 core_id;
	__u8 selected;
} __attribute__((packed));

#define NPU40_USB_IOC_HOST_INFO \
	_IOR(NPU40_USB_HOST_MAGIC, 0, struct npu40_usb_host_info)
#define NPU40_USB_IOC_ALLOC_CMA \
	_IOWR(NPU40_USB_DEV_MAGIC, 2, struct npu40_usb_cma_alloc)
#define NPU40_USB_IOC_FREE_CMA \
	_IOW(NPU40_USB_DEV_MAGIC, 3, struct npu40_usb_cma_free)
#define NPU40_USB_IOC_WRITE_CMA \
	_IOW(NPU40_USB_DEV_MAGIC, 4, struct npu40_usb_cma_io)
#define NPU40_USB_IOC_READ_CMA \
	_IOWR(NPU40_USB_DEV_MAGIC, 5, struct npu40_usb_cma_io)
#define NPU40_USB_IOC_WRITE_MEM \
	_IOW(NPU40_USB_DEV_MAGIC, 6, struct npu40_usb_mem_wr)
#define NPU40_USB_IOC_POST_INFER \
	_IOW(NPU40_USB_DEV_MAGIC, 7, struct npu40_usb_core_sel)
#define NPU40_USB_IOC_WAIT_DONE \
	_IOW(NPU40_USB_DEV_MAGIC, 8, struct npu40_usb_core_wait)
#define NPU40_USB_IOC_LOCK_CORE \
	_IOWR(NPU40_USB_DEV_MAGIC, 12, struct npu40_usb_core_lock)
#define NPU40_USB_IOC_UNLOCK_CORE \
	_IOW(NPU40_USB_DEV_MAGIC, 13, struct npu40_usb_core_sel)
#define NPU40_USB_IOC_DRIVER_INFO \
	_IOR(NPU40_USB_DEV_MAGIC, 19, struct npu40_usb_drv_info)

#endif /* _UAPI_NPU40_USB_OPEN_H */
