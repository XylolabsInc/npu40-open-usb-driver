// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <linux/build_bug.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "npu40_drv.h"

/* Compile-time ABI and wire layout assertions (LP64 little-endian). */
static_assert(sizeof(void *) == 8);
static_assert(sizeof(struct npu40_usb_ctrl_msg) == 10);
static_assert(sizeof(struct npu40_usb_pkt_hdr) == 16);
static_assert(sizeof(struct npu40_usb_host_info) == 36);
static_assert(offsetof(struct npu40_usb_host_info, product) == 16);
static_assert(offsetof(struct npu40_usb_host_info, dev_revision) == 32);
static_assert(sizeof(struct npu40_usb_drv_info) == 96);
static_assert(offsetof(struct npu40_usb_drv_info, device_flags) == 24);
static_assert(offsetof(struct npu40_usb_drv_info, cma_total_pages) == 32);
static_assert(offsetof(struct npu40_usb_drv_info, release_ver) == 36);
static_assert(offsetof(struct npu40_usb_drv_info, build_date) == 40);
static_assert(sizeof(struct npu40_usb_cma_alloc) == 16);
static_assert(sizeof(struct npu40_usb_cma_free) == 8);
static_assert(sizeof(struct npu40_usb_cma_io) == 32);
static_assert(sizeof(struct npu40_usb_mem_wr) == 32);
static_assert(sizeof(struct npu40_usb_core_sel) == 4);
static_assert(sizeof(struct npu40_usb_core_wait) == 12);
static_assert(sizeof(struct npu40_usb_core_lock) == 13);

static_assert(NPU40_USB_IOC_HOST_INFO == 0x80244800U);
static_assert(NPU40_USB_IOC_ALLOC_CMA == 0xc0105202U);
static_assert(NPU40_USB_IOC_FREE_CMA == 0x40085203U);
static_assert(NPU40_USB_IOC_WRITE_CMA == 0x40205204U);
static_assert(NPU40_USB_IOC_READ_CMA == 0xc0205205U);
static_assert(NPU40_USB_IOC_WRITE_MEM == 0x40205206U);
static_assert(NPU40_USB_IOC_POST_INFER == 0x40045207U);
static_assert(NPU40_USB_IOC_WAIT_DONE == 0x400c5208U);
static_assert(NPU40_USB_IOC_LOCK_CORE == 0xc00d520cU);
static_assert(NPU40_USB_IOC_UNLOCK_CORE == 0x4004520dU);
static_assert(NPU40_USB_IOC_DRIVER_INFO == 0x80605213U);

static int npu40_open(struct inode *inode, struct file *filp)
{
	struct npu40_dev *dev;
	struct npu40_session *sess;
	unsigned long flags;
	int ret;

	nonseekable_open(inode, filp);

	dev = npu40_dev_get_by_minor(iminor(inode));
	if (!dev)
		return -ENODEV;

	sess = kzalloc(sizeof(*sess), GFP_KERNEL);
	if (!sess) {
		npu40_dev_put(dev);
		return -ENOMEM;
	}

	kref_init(&sess->kref);
	INIT_HLIST_NODE(&sess->hnode);
	sess->dev = dev;
	sess->opener_pid = (u32)task_tgid_nr(current);
	atomic_set(&sess->next_cmd_id, 0);
	atomic_set(&sess->tx_inflight, 0);
	init_waitqueue_head(&sess->tx_done_wq);
	spin_lock_init(&sess->req_lock);
	INIT_LIST_HEAD(&sess->reqs);
	init_rwsem(&sess->cma_lock);

	spin_lock_irqsave(&dev->session_lock, flags);
	if (atomic_read(&dev->gone)) {
		spin_unlock_irqrestore(&dev->session_lock, flags);
		kfree(sess);
		npu40_dev_put(dev);
		return -ENODEV;
	}
	ret = npu40_sid_alloc(dev->sid_alloc, &sess->id);
	if (ret == 0)
		hlist_add_head(&sess->hnode,
			       &dev->session_ht[sess->id % NPU40_SESSION_BUCKETS]);
	spin_unlock_irqrestore(&dev->session_lock, flags);

	if (ret < 0) {
		kfree(sess);
		npu40_dev_put(dev);
		return -EBUSY;
	}

	ret = npu40_ep0_send(dev, NPU40_USB_CTRL_OPEN, sess->id,
			     sess->opener_pid, (u32)filp->f_flags);
	if (ret < 0) {
		spin_lock_irqsave(&dev->session_lock, flags);
		hlist_del_init(&sess->hnode);
		npu40_sid_free(dev->sid_alloc, sess->id);
		spin_unlock_irqrestore(&dev->session_lock, flags);
		kfree(sess);
		npu40_dev_put(dev);
		return ret;
	}

	filp->private_data = sess;
	return 0;
}

static int npu40_release(struct inode *inode, struct file *filp)
{
	struct npu40_session *sess = filp->private_data;
	struct npu40_dev *dev;
	unsigned long flags;
	unsigned int attempt;
	int ret;

	if (!sess)
		return 0;

	dev = sess->dev;

	/* Wait up to 10,000 ms for in-flight Bulk OUT packets before EP0 close. */
	wait_event_timeout(sess->tx_done_wq,
			   atomic_read(&sess->tx_inflight) == 0,
			   msecs_to_jiffies(NPU40_CLOSE_DRAIN_MS));

	for (attempt = 0; attempt <= NPU40_EP0_CLOSE_RETRIES; attempt++) {
		ret = npu40_ep0_send(dev, NPU40_USB_CTRL_CLOSE, sess->id,
				     sess->opener_pid, 0U);
		if (ret == 0 || ret == -ENODEV)
			break;
	}

	/* Clear core-lock ownership after EP0 close released the device lock. */
	if (atomic_long_cmpxchg(&dev->core_owner, (long)sess,
				NPU40_CORE_FREE) == (long)sess)
		wake_up_all(&dev->core_lock_wq);

	spin_lock_irqsave(&dev->session_lock, flags);
	hlist_del_init(&sess->hnode);
	npu40_sid_free(dev->sid_alloc, sess->id);
	spin_unlock_irqrestore(&dev->session_lock, flags);

	filp->private_data = NULL;
	kref_put(&sess->kref, npu40_session_release);
	return 0;
}

static int npu40_check_user_buf(u64 user_ptr, u64 data_size)
{
	int ret;

	ret = npu40_validate_user_span(user_ptr, data_size);
	if (ret < 0)
		return ret;

	if (user_ptr != 0ULL &&
	    !access_ok((const void __user *)(uintptr_t)user_ptr, data_size))
		return -EFAULT;

	return 0;
}

static int npu40_ioctl_host_info(struct npu40_dev *dev, void __user *uarg)
{
	struct npu40_usb_host_info info;

	memset(&info, 0, sizeof(info));
	info.version[0] = 1;
	info.version[1] = 1;
	info.version[2] = 2;
	info.version[3] = 0;
	info.product = dev->model_id & 0xFU;
	info.dev_revision = 1;

	if (copy_to_user(uarg, &info, sizeof(info)))
		return -EFAULT;

	return 0;
}

static int npu40_ioctl_alloc_cma(struct npu40_session *sess, void __user *uarg)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_usb_cma_alloc req;
	struct npu40_usb_cma_alloc reply;
	int ret;

	if (copy_from_user(&req, uarg, sizeof(req)))
		return -EFAULT;
	if (atomic_read(&dev->gone))
		return -ENODEV;

	if (down_write_killable(&sess->cma_lock))
		return -EINTR;

	ret = npu40_cma_reserve_slot(sess);
	if (ret < 0) {
		up_write(&sess->cma_lock);
		return ret;
	}

	memset(&reply, 0, sizeof(reply));
	ret = npu40_rpc_call(sess, NPU40_CMD_ALLOC_CMA,
			     &req, sizeof(req),
			     &reply, sizeof(reply), sizeof(reply),
			     NPU40_RPC_TIMEOUT_MS, false, NULL, NULL);
	if (ret < 0) {
		up_write(&sess->cma_lock);
		return ret;
	}

	if (copy_to_user(uarg, &reply, sizeof(reply))) {
		if (reply.phys_addr != 0ULL) {
			struct npu40_usb_cma_free undo;

			undo.phys_addr = reply.phys_addr;
			npu40_rpc_status(sess, NPU40_CMD_FREE_CMA,
					 &undo, sizeof(undo),
					 NPU40_RPC_TIMEOUT_MS, true);
		}
		up_write(&sess->cma_lock);
		return -EFAULT;
	}

	if (reply.phys_addr != 0ULL) {
		u64 tracked = npu40_calc_tracked_cma_size(req.alloc_size,
							  reply.alloc_size);

		npu40_cma_track_add(sess, reply.phys_addr, tracked);
	}

	up_write(&sess->cma_lock);
	return 0;
}

static int npu40_ioctl_free_cma(struct npu40_session *sess, void __user *uarg)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_usb_cma_free arg;
	__le32 raw_status = 0;
	bool tx_ok = false;
	u32 rx_len = 0;
	bool reply_neg1;
	int ret;

	if (copy_from_user(&arg, uarg, sizeof(arg)))
		return -EFAULT;
	if (atomic_read(&dev->gone))
		return -ENODEV;

	if (down_write_killable(&sess->cma_lock))
		return -EINTR;

	if (npu40_check_ranges && !npu40_cma_has_exact(sess, arg.phys_addr)) {
		up_write(&sess->cma_lock);
		return -EFAULT;
	}

	ret = npu40_rpc_call(sess, NPU40_CMD_FREE_CMA,
			     &arg, sizeof(arg),
			     &raw_status, sizeof(raw_status),
			     sizeof(raw_status), NPU40_RPC_TIMEOUT_MS, false,
			     &tx_ok, &rx_len);

	reply_neg1 = (ret == 0 && rx_len >= sizeof(raw_status) &&
		      le32_to_cpu(raw_status) == 0xFFFFFFFFU);
	if (tx_ok && !reply_neg1)
		npu40_cma_untrack_exact(sess, arg.phys_addr);

	up_write(&sess->cma_lock);

	if (ret < 0)
		return ret;

	return npu40_decode_status(le32_to_cpu(raw_status));
}

static int npu40_ioctl_write_cma(struct npu40_session *sess, void __user *uarg)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_usb_cma_io io;
	int ret;

	if (copy_from_user(&io, uarg, sizeof(io)))
		return -EFAULT;
	if (atomic_read(&dev->gone))
		return -ENODEV;

	ret = npu40_check_user_buf(io.user_ptr, io.data_size);
	if (ret < 0)
		return ret;

	if (down_read_killable(&sess->cma_lock))
		return -EINTR;

	if (npu40_check_ranges &&
	    !npu40_cma_check_io(sess, io.phys_addr, io.offset, io.data_size)) {
		up_read(&sess->cma_lock);
		return -EFAULT;
	}

	ret = npu40_write_cma(sess, &io);
	up_read(&sess->cma_lock);
	return ret;
}

static int npu40_ioctl_read_cma(struct npu40_session *sess, void __user *uarg)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_usb_cma_io io;
	int ret;

	if (copy_from_user(&io, uarg, sizeof(io)))
		return -EFAULT;
	if (atomic_read(&dev->gone))
		return -ENODEV;

	ret = npu40_validate_read_args(io.data_size, io.offset);
	if (ret < 0)
		return ret;

	ret = npu40_check_user_buf(io.user_ptr, io.data_size);
	if (ret < 0)
		return ret;

	if (down_read_killable(&sess->cma_lock))
		return -EINTR;

	if (npu40_check_ranges &&
	    !npu40_cma_check_io(sess, io.phys_addr, io.offset, io.data_size)) {
		up_read(&sess->cma_lock);
		return -EFAULT;
	}

	/* Leave the userspace ioctl argument struct untouched on return. */
	ret = npu40_read_cma(sess, &io);
	up_read(&sess->cma_lock);
	return ret;
}

static int npu40_ioctl_write_mem(struct npu40_session *sess, void __user *uarg)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_usb_mem_wr wr;
	int ret;

	if (copy_from_user(&wr, uarg, sizeof(wr)))
		return -EFAULT;
	if (atomic_read(&dev->gone))
		return -ENODEV;

	ret = npu40_check_user_buf(wr.user_ptr, wr.data_size);
	if (ret < 0)
		return ret;

	return npu40_write_mem(sess, &wr);
}

static int npu40_ioctl_post_infer(struct npu40_session *sess, void __user *uarg)
{
	struct npu40_usb_core_sel sel;

	if (copy_from_user(&sel, uarg, sizeof(sel)))
		return -EFAULT;
	if (atomic_read(&sess->dev->gone))
		return -ENODEV;

	return npu40_rpc_status(sess, NPU40_CMD_POST_INFER,
				&sel, sizeof(sel),
				NPU40_RPC_TIMEOUT_MS, false);
}

static int npu40_ioctl_wait_done(struct npu40_session *sess, void __user *uarg)
{
	struct npu40_usb_core_wait wait_arg;
	u32 usb_timeout_ms;

	if (copy_from_user(&wait_arg, uarg, sizeof(wait_arg)))
		return -EFAULT;
	if (atomic_read(&sess->dev->gone))
		return -ENODEV;

	usb_timeout_ms = npu40_clamp_wait_timeout_ms(wait_arg.timeout_ms);
	return npu40_rpc_status(sess, NPU40_CMD_WAIT_DONE,
				&wait_arg, sizeof(wait_arg),
				usb_timeout_ms, false);
}

static int npu40_ioctl_lock_core(struct file *filp, struct npu40_session *sess,
				 void __user *uarg)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_usb_core_lock req;
	struct npu40_usb_core_lock reply;
	struct npu40_usb_core_sel undo;
	int ret;

	if (copy_from_user(&req, uarg, sizeof(req)))
		return -EFAULT;

	for (;;) {
		if (atomic_read(&dev->gone))
			return -ENODEV;

		if (atomic_long_cmpxchg(&dev->core_owner, NPU40_CORE_FREE,
					NPU40_CORE_CHANGING) == NPU40_CORE_FREE)
			break;

		if (filp->f_flags & O_NONBLOCK)
			return -EBUSY;

		ret = wait_event_interruptible(dev->core_lock_wq,
					       atomic_read(&dev->gone) ||
					       atomic_long_read(&dev->core_owner) ==
					       NPU40_CORE_FREE);
		if (ret < 0)
			return ret;
	}

	memset(&reply, 0, sizeof(reply));
	ret = npu40_rpc_call(sess, NPU40_CMD_LOCK_CORE,
			     &req, sizeof(req),
			     &reply, sizeof(reply), sizeof(reply),
			     NPU40_RPC_TIMEOUT_MS, false, NULL, NULL);
	if (ret < 0) {
		memset(&undo, 0, sizeof(undo));
		npu40_rpc_status(sess, NPU40_CMD_UNLOCK_CORE,
				 &undo, sizeof(undo),
				 NPU40_RPC_TIMEOUT_MS, true);
		atomic_long_set(&dev->core_owner, NPU40_CORE_FREE);
		wake_up_all(&dev->core_lock_wq);
		return ret;
	}

	if (copy_to_user(uarg, &reply, sizeof(reply))) {
		undo.cluster_id = reply.cluster_id;
		undo.core_id = reply.core_id;
		npu40_rpc_status(sess, NPU40_CMD_UNLOCK_CORE,
				 &undo, sizeof(undo),
				 NPU40_RPC_TIMEOUT_MS, true);
		atomic_long_set(&dev->core_owner, NPU40_CORE_FREE);
		wake_up_all(&dev->core_lock_wq);
		return -EFAULT;
	}

	/* Keep host lock held even if reply.selected == 0 until UNLOCK_CORE. */
	atomic_long_set(&dev->core_owner, (long)sess);
	return 0;
}

static int npu40_ioctl_unlock_core(struct npu40_session *sess,
				   void __user *uarg)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_usb_core_sel sel;
	int ret;

	if (copy_from_user(&sel, uarg, sizeof(sel)))
		return -EFAULT;

	if (atomic_read(&dev->gone)) {
		if (atomic_long_cmpxchg(&dev->core_owner, (long)sess,
					NPU40_CORE_FREE) == (long)sess)
			wake_up_all(&dev->core_lock_wq);
		return -ENODEV;
	}

	if (atomic_long_cmpxchg(&dev->core_owner, (long)sess,
				NPU40_CORE_CHANGING) != (long)sess)
		return -EPERM;

	ret = npu40_rpc_status(sess, NPU40_CMD_UNLOCK_CORE,
			       &sel, sizeof(sel),
			       NPU40_RPC_TIMEOUT_MS, true);

	atomic_long_set(&dev->core_owner, NPU40_CORE_FREE);
	wake_up_all(&dev->core_lock_wq);
	return ret;
}

static int npu40_ioctl_driver_info(struct npu40_session *sess,
				   void __user *uarg)
{
	struct npu40_usb_drv_info info;
	int ret;

	if (atomic_read(&sess->dev->gone))
		return -ENODEV;

	memset(&info, 0, sizeof(info));
	ret = npu40_rpc_call(sess, NPU40_CMD_DRIVER_INFO,
			     NULL, 0U,
			     &info, sizeof(info), NPU40_DRV_INFO_MIN_LEN,
			     NPU40_RPC_TIMEOUT_MS, false, NULL, NULL);
	if (ret < 0)
		return ret;

	if (copy_to_user(uarg, &info, sizeof(info)))
		return -EFAULT;

	return 0;
}

static long npu40_unlocked_ioctl(struct file *filp, unsigned int cmd,
				 unsigned long arg)
{
	struct npu40_session *sess = filp->private_data;
	void __user *uarg = (void __user *)arg;

	if (!sess)
		return -ENODEV;

	switch (cmd) {
	case NPU40_USB_IOC_HOST_INFO:
		return npu40_ioctl_host_info(sess->dev, uarg);
	case NPU40_USB_IOC_ALLOC_CMA:
		return npu40_ioctl_alloc_cma(sess, uarg);
	case NPU40_USB_IOC_FREE_CMA:
		return npu40_ioctl_free_cma(sess, uarg);
	case NPU40_USB_IOC_WRITE_CMA:
		return npu40_ioctl_write_cma(sess, uarg);
	case NPU40_USB_IOC_READ_CMA:
		return npu40_ioctl_read_cma(sess, uarg);
	case NPU40_USB_IOC_WRITE_MEM:
		return npu40_ioctl_write_mem(sess, uarg);
	case NPU40_USB_IOC_POST_INFER:
		return npu40_ioctl_post_infer(sess, uarg);
	case NPU40_USB_IOC_WAIT_DONE:
		return npu40_ioctl_wait_done(sess, uarg);
	case NPU40_USB_IOC_LOCK_CORE:
		return npu40_ioctl_lock_core(filp, sess, uarg);
	case NPU40_USB_IOC_UNLOCK_CORE:
		return npu40_ioctl_unlock_core(sess, uarg);
	case NPU40_USB_IOC_DRIVER_INFO:
		return npu40_ioctl_driver_info(sess, uarg);
	default:
		return -ENOTTY;
	}
}

const struct file_operations npu40_fops = {
	.owner = THIS_MODULE,
	.open = npu40_open,
	.release = npu40_release,
	.unlocked_ioctl = npu40_unlocked_ioctl,
};
