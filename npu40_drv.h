// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#ifndef _NPU40_DRV_H
#define _NPU40_DRV_H

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/usb.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "npu40_compat.h"
#include "npu40_core.h"
#include "uapi/npu40_usb_open.h"

#define NPU40_DRV_NAME			"npu40_usb_open"
#define NPU40_DRV_VERSION		"1.0.0"

#define NPU40_USB_VID			0x3949U
#define NPU40_USB_PID_M1		0x0001U
#define NPU40_USB_PID_M2		0x0002U
#define NPU40_MODEL_1			1U
#define NPU40_MODEL_2			2U

#define NPU40_USB_IFACE_CLASS		0xFFU
#define NPU40_USB_IFACE_SUBCLASS	0xFFU
#define NPU40_USB_IFACE_PROTOCOL	0xFFU

/* EP0 vendor control protocol. */
#define NPU40_USB_CTRL_REQ		0x01U
#define NPU40_USB_CTRL_OPEN		16U
#define NPU40_USB_CTRL_CLOSE		17U
#define NPU40_EP0_TIMEOUT_MS		2000U
#define NPU40_EP0_CLOSE_RETRIES		3U
#define NPU40_CLOSE_DRAIN_MS		10000U

/* Bulk RPC opcodes and timeouts. */
#define NPU40_CMD_ALLOC_CMA		2U
#define NPU40_CMD_FREE_CMA		3U
#define NPU40_CMD_WRITE_CMA		4U
#define NPU40_CMD_READ_CMA		5U
#define NPU40_CMD_WRITE_MEM		6U
#define NPU40_CMD_POST_INFER		7U
#define NPU40_CMD_WAIT_DONE		8U
#define NPU40_CMD_LOCK_CORE		12U
#define NPU40_CMD_UNLOCK_CORE		13U
#define NPU40_CMD_DRIVER_INFO		19U
#define NPU40_CMD_WRITE_STATE		0x00FFU

#define NPU40_WR_STATE_RECEIVING	0
#define NPU40_WR_STATE_DONE		1
#define NPU40_WR_STATE_UNKNOWN		2

#define NPU40_RPC_TIMEOUT_MS		2000U
#define NPU40_WR_TIMEOUT_MS		500U
#define NPU40_WR_MAX_RETRIES		3U
#define NPU40_RX_BACKOFF_MS		100U

#define NPU40_DRV_INFO_MIN_LEN		24U

/* Pool sizing and concurrency bounds. */
#define NPU40_TX_POOL_SIZE		64U
#define NPU40_RX_POSTED_TARGET		64U
#define NPU40_RX_SPARE_TARGET		32U
#define NPU40_RX_INIT_BUFS \
	(NPU40_RX_POSTED_TARGET + NPU40_RX_SPARE_TARGET)
#define NPU40_MAX_WR_CONC		32
#define NPU40_MAX_RD_CONC		8
/* Covers posted + spare + 8 concurrent 4 MiB SuperSpeed read chunks (65 pkts each). */
#define NPU40_RX_MAX_BUFS		(NPU40_RX_INIT_BUFS + 8U * 65U)

#define NPU40_SESSION_BUCKETS		64U

/* 3-state exclusive core-lock owner encoding. */
#define NPU40_CORE_FREE			0L
#define NPU40_CORE_CHANGING		1L

/* 10-byte packed EP0 control message. */
struct npu40_usb_ctrl_msg {
	__le16 session;
	__le32 pid;
	__le32 flags;
} __packed;

/* 16-byte packed bulk packet header. */
struct npu40_usb_pkt_hdr {
	__le16 cmd;
	__le16 session;
	__le32 id;
	__le32 no;
	__le32 count;
} __packed;

struct npu40_dev;
struct npu40_session;
struct npu40_req;

struct npu40_tx_buf {
	struct list_head list;
	struct npu40_dev *dev;
	struct npu40_session *sess;
	struct npu40_req *req;
	struct urb *urb;
	u8 *buf;
};

struct npu40_rx_buf {
	struct list_head list;
	struct npu40_dev *dev;
	struct urb *urb;
	u8 *buf;
	u32 actual_len;
};

struct npu40_req {
	struct kref kref;
	struct list_head list;
	u16 cmd;
	u32 id;
	u32 max_packets;
	u32 rx_queued;
	bool closed;
	atomic_t rx_avail;
	atomic_t tx_err;
	struct list_head rx_list;
	wait_queue_head_t wq;
};

struct npu40_session {
	struct kref kref;
	struct hlist_node hnode;
	struct npu40_dev *dev;
	u16 id;
	u32 opener_pid;
	atomic_t next_cmd_id;
	atomic_t tx_inflight;
	wait_queue_head_t tx_done_wq;

	/* Inner lock under dev->session_lock. */
	spinlock_t req_lock;
	struct list_head reqs;

	/* Per-session CMA tracking table. */
	struct rw_semaphore cma_lock;
	struct npu40_cma_block *cma_blocks;
	size_t cma_count;
	size_t cma_cap;
};

struct npu40_dev {
	struct kref kref;
	struct usb_device *udev;
	struct usb_interface *intf;
	struct cdev *cdev;
	dev_t devt;
	int minor;
	u32 model_id;

	struct npu40_pkt_geom geom;
	unsigned int bulk_in_pipe;
	unsigned int bulk_out_pipe;

	atomic_t gone;

	/* EP0 control serialization and DMA buffer. */
	struct mutex ep0_mutex;
	struct npu40_usb_ctrl_msg *ep0_buf;

	/* Active session table and cyclic 16-bit ID allocator. */
	spinlock_t session_lock;
	struct hlist_head session_ht[NPU40_SESSION_BUCKETS];
	struct npu40_sid_alloc *sid_alloc;

	/* Bulk OUT URB pool. */
	spinlock_t tx_lock;
	struct list_head tx_free;
	atomic_t tx_free_count;
	wait_queue_head_t tx_wq;
	struct npu40_tx_buf *tx_pool;

	/* Bulk IN URB pool and refill work. */
	spinlock_t rx_lock;
	struct list_head rx_free;
	u32 rx_posted;
	u32 rx_alloc_count;
	bool rx_work_disabled;
	struct npu40_rx_buf **rx_slots;
	struct delayed_work rx_refill_work;

	/* Bulk read/write concurrency slots. */
	atomic_t wr_active;
	wait_queue_head_t wr_slot_wq;
	atomic_t rd_active;
	wait_queue_head_t rd_slot_wq;

	/* Exclusive single-core lock state. */
	atomic_long_t core_owner;
	wait_queue_head_t core_lock_wq;
};

extern bool npu40_check_ranges;
extern const struct file_operations npu40_fops;

/* Link error helpers (npu40_usb.c). */
bool npu40_is_link_lost(int err);
int npu40_map_urb_err(int err);

/* Device lifetime and lookup (npu40_usb.c). */
struct npu40_dev *npu40_dev_get_by_minor(int minor);
void npu40_dev_put(struct npu40_dev *dev);
void npu40_session_release(struct kref *kref);

/* EP0 and Bulk URB pool primitives (npu40_usb.c). */
int npu40_ep0_send(struct npu40_dev *dev, u16 wvalue, u16 session_id,
		   u32 pid, u32 flags);
struct npu40_tx_buf *npu40_tx_alloc(struct npu40_dev *dev, bool unkillable);
void npu40_tx_return(struct npu40_dev *dev, struct npu40_tx_buf *tx);
void npu40_tx_complete(struct urb *urb);
void npu40_rx_recycle(struct npu40_dev *dev, struct npu40_rx_buf *rx);

/* Protocol and bulk RPC engine (npu40_proto.c). */
void npu40_req_release(struct kref *kref);
int npu40_rpc_call(struct npu40_session *sess, u16 cmd,
		   const void *in_buf, u32 in_len,
		   void *out_buf, u32 out_len, u32 out_min,
		   u32 timeout_ms, bool unkillable,
		   bool *tx_ok_out, u32 *rx_len_out);
int npu40_rpc_status(struct npu40_session *sess, u16 cmd,
		     const void *in_buf, u32 in_len,
		     u32 timeout_ms, bool unkillable);
int npu40_write_cma(struct npu40_session *sess,
		    const struct npu40_usb_cma_io *io);
int npu40_write_mem(struct npu40_session *sess,
		    const struct npu40_usb_mem_wr *wr);
int npu40_read_cma(struct npu40_session *sess,
		   const struct npu40_usb_cma_io *io);

/* Per-session CMA tracking (npu40_cma.c). */
int npu40_cma_reserve_slot(struct npu40_session *sess);
void npu40_cma_track_add(struct npu40_session *sess, u64 start, u64 size);
bool npu40_cma_has_exact(struct npu40_session *sess, u64 phys_addr);
bool npu40_cma_untrack_exact(struct npu40_session *sess, u64 phys_addr);
bool npu40_cma_check_io(struct npu40_session *sess, u64 phys_addr,
			s64 offset, u64 data_size);
void npu40_cma_free_all(struct npu40_session *sess);

#endif /* _NPU40_DRV_H */
