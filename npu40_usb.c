// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/usb.h>

#include "npu40_drv.h"

bool npu40_check_ranges = true;
module_param_named(check_ranges, npu40_check_ranges, bool, 0444);
MODULE_PARM_DESC(check_ranges,
		 "Validate per-session CMA address ranges (default: Y)");

static DEFINE_MUTEX(npu40_minor_mutex);
static struct npu40_minor_alloc npu40_minors;
static struct npu40_dev *npu40_dev_table[NPU40_MAX_MINORS];
static dev_t npu40_base_devt;
static struct class *npu40_class;

bool npu40_is_link_lost(int err)
{
	switch (err) {
	case -ENODEV:
	case -ESHUTDOWN:
	case -EPERM:
	case -ENOENT:
	case -ECONNRESET:
		return true;
	default:
		return false;
	}
}

int npu40_map_urb_err(int err)
{
	if (npu40_is_link_lost(err))
		return -ENODEV;
	return err;
}

static void npu40_dev_release(struct kref *kref)
{
	struct npu40_dev *dev = container_of(kref, struct npu40_dev, kref);
	u32 i;

	if (dev->tx_pool) {
		for (i = 0; i < NPU40_TX_POOL_SIZE; i++) {
			usb_free_urb(dev->tx_pool[i].urb);
			kfree(dev->tx_pool[i].buf);
		}
		kfree(dev->tx_pool);
	}

	if (dev->rx_slots) {
		for (i = 0; i < dev->rx_alloc_count; i++) {
			struct npu40_rx_buf *rx = dev->rx_slots[i];

			if (!rx)
				continue;
			usb_free_urb(rx->urb);
			kfree(rx->buf);
			kfree(rx);
		}
		kfree(dev->rx_slots);
	}

	kfree(dev->sid_alloc);
	kfree(dev->ep0_buf);
	if (dev->udev)
		usb_put_dev(dev->udev);
	kfree(dev);
}

void npu40_dev_put(struct npu40_dev *dev)
{
	if (dev)
		kref_put(&dev->kref, npu40_dev_release);
}

void npu40_session_release(struct kref *kref)
{
	struct npu40_session *sess =
		container_of(kref, struct npu40_session, kref);
	struct npu40_dev *dev = sess->dev;

	npu40_cma_free_all(sess);
	kfree(sess);
	npu40_dev_put(dev);
}

struct npu40_dev *npu40_dev_get_by_minor(int minor)
{
	struct npu40_dev *dev = NULL;

	if (minor < 0 || (u32)minor >= NPU40_MAX_MINORS)
		return NULL;

	mutex_lock(&npu40_minor_mutex);
	dev = npu40_dev_table[minor];
	if (dev && !atomic_read(&dev->gone))
		kref_get(&dev->kref);
	else
		dev = NULL;
	mutex_unlock(&npu40_minor_mutex);

	return dev;
}

int npu40_ep0_send(struct npu40_dev *dev, u16 wvalue, u16 session_id,
		   u32 pid, u32 flags)
{
	int ret;

	mutex_lock(&dev->ep0_mutex);
	if (atomic_read(&dev->gone)) {
		mutex_unlock(&dev->ep0_mutex);
		return -ENODEV;
	}

	dev->ep0_buf->session = cpu_to_le16(session_id);
	dev->ep0_buf->pid = cpu_to_le32(pid);
	dev->ep0_buf->flags = cpu_to_le32(flags);

	ret = usb_control_msg(dev->udev, usb_sndctrlpipe(dev->udev, 0),
			      NPU40_USB_CTRL_REQ,
			      USB_DIR_OUT | USB_TYPE_VENDOR | USB_RECIP_DEVICE,
			      wvalue, 0, dev->ep0_buf, sizeof(*dev->ep0_buf),
			      NPU40_EP0_TIMEOUT_MS);
	mutex_unlock(&dev->ep0_mutex);

	if (ret < 0)
		return npu40_map_urb_err(ret);
	if (ret != (int)sizeof(*dev->ep0_buf))
		return -EIO;

	return 0;
}

struct npu40_tx_buf *npu40_tx_alloc(struct npu40_dev *dev, bool unkillable)
{
	struct npu40_tx_buf *tx;
	unsigned long deadline = jiffies + msecs_to_jiffies(NPU40_RPC_TIMEOUT_MS);
	unsigned long flags;
	long wret;

	for (;;) {
		if (atomic_read(&dev->gone))
			return ERR_PTR(-ENODEV);

		tx = NULL;
		spin_lock_irqsave(&dev->tx_lock, flags);
		if (!list_empty(&dev->tx_free)) {
			tx = list_first_entry(&dev->tx_free,
					      struct npu40_tx_buf, list);
			list_del_init(&tx->list);
			atomic_dec(&dev->tx_free_count);
		}
		spin_unlock_irqrestore(&dev->tx_lock, flags);

		if (tx)
			return tx;

		if (unkillable) {
			unsigned long now = jiffies;
			unsigned long rem;

			if (!time_before(now, deadline))
				return ERR_PTR(-ETIMEDOUT);
			rem = deadline - now;
			wret = wait_event_timeout(dev->tx_wq,
						  atomic_read(&dev->gone) ||
						  atomic_read(&dev->tx_free_count) > 0,
						  rem);
			if (wret == 0 && !atomic_read(&dev->gone) &&
			    atomic_read(&dev->tx_free_count) == 0)
				return ERR_PTR(-ETIMEDOUT);
		} else {
			wret = wait_event_killable(dev->tx_wq,
						   atomic_read(&dev->gone) ||
						   atomic_read(&dev->tx_free_count) > 0);
			if (wret < 0)
				return ERR_PTR(-EINTR);
		}
	}
}

void npu40_tx_return(struct npu40_dev *dev, struct npu40_tx_buf *tx)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->tx_lock, flags);
	list_add_tail(&tx->list, &dev->tx_free);
	atomic_inc(&dev->tx_free_count);
	spin_unlock_irqrestore(&dev->tx_lock, flags);
	wake_up(&dev->tx_wq);
}

void npu40_tx_complete(struct urb *urb)
{
	struct npu40_tx_buf *tx = urb->context;
	struct npu40_dev *dev = tx->dev;
	struct npu40_session *sess = tx->sess;
	struct npu40_req *req = tx->req;
	int status = urb->status;

	tx->sess = NULL;
	tx->req = NULL;

	npu40_tx_return(dev, tx);

	if (status != 0 && req) {
		int mapped = npu40_map_urb_err(status);

		atomic_cmpxchg(&req->tx_err, 0, mapped);
		wake_up_all(&req->wq);
	}

	if (req)
		kref_put(&req->kref, npu40_req_release);

	if (sess) {
		if (atomic_dec_and_test(&sess->tx_inflight))
			wake_up_all(&sess->tx_done_wq);
		kref_put(&sess->kref, npu40_session_release);
	}
}

static void npu40_schedule_rx_refill(struct npu40_dev *dev, unsigned long delay)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->rx_lock, flags);
	if (!dev->rx_work_disabled && !atomic_read(&dev->gone))
		schedule_delayed_work(&dev->rx_refill_work, delay);
	spin_unlock_irqrestore(&dev->rx_lock, flags);
}

static void npu40_rx_complete(struct urb *urb);

static int npu40_rx_submit(struct npu40_dev *dev, struct npu40_rx_buf *rx,
			   gfp_t gfp)
{
	unsigned long flags;
	int ret;

	usb_fill_bulk_urb(rx->urb, dev->udev, dev->bulk_in_pipe,
			  rx->buf, dev->geom.frame_bytes,
			  npu40_rx_complete, rx);
	rx->urb->transfer_flags = 0;

	ret = usb_submit_urb(rx->urb, gfp);
	if (ret == 0)
		return 0;

	spin_lock_irqsave(&dev->rx_lock, flags);
	if (dev->rx_posted > 0U)
		dev->rx_posted--;
	list_add_tail(&rx->list, &dev->rx_free);
	spin_unlock_irqrestore(&dev->rx_lock, flags);

	if (!atomic_read(&dev->gone) && !npu40_is_link_lost(ret))
		npu40_schedule_rx_refill(dev,
					 msecs_to_jiffies(NPU40_RX_BACKOFF_MS));

	return ret;
}

static void npu40_rx_repost_or_free(struct npu40_dev *dev,
				    struct npu40_rx_buf *rx, gfp_t gfp)
{
	unsigned long flags;
	bool repost = false;

	spin_lock_irqsave(&dev->rx_lock, flags);
	if (!atomic_read(&dev->gone) && dev->rx_posted < NPU40_RX_POSTED_TARGET) {
		dev->rx_posted++;
		repost = true;
	} else {
		list_add_tail(&rx->list, &dev->rx_free);
	}
	spin_unlock_irqrestore(&dev->rx_lock, flags);

	if (repost)
		npu40_rx_submit(dev, rx, gfp);
}

void npu40_rx_recycle(struct npu40_dev *dev, struct npu40_rx_buf *rx)
{
	npu40_rx_repost_or_free(dev, rx, GFP_KERNEL);
}

static bool npu40_deliver_rx(struct npu40_dev *dev, struct npu40_rx_buf *rx)
{
	struct npu40_usb_pkt_hdr hdr;
	struct npu40_session *sess;
	struct npu40_req *req;
	unsigned long flags;
	u16 cmd;
	u16 sess_id;
	u32 req_id;
	bool delivered = false;

	memcpy(&hdr, rx->buf, sizeof(hdr));
	cmd = le16_to_cpu(hdr.cmd);
	sess_id = le16_to_cpu(hdr.session);
	req_id = le32_to_cpu(hdr.id);

	/* Strict lock order: dev->session_lock outer, sess->req_lock inner. */
	spin_lock_irqsave(&dev->session_lock, flags);
	hlist_for_each_entry(sess,
			     &dev->session_ht[sess_id % NPU40_SESSION_BUCKETS],
			     hnode) {
		if (sess->id != sess_id)
			continue;

		spin_lock(&sess->req_lock);
		list_for_each_entry(req, &sess->reqs, list) {
			if (req->cmd == cmd && req->id == req_id) {
				if (!req->closed &&
				    req->rx_queued < req->max_packets) {
					list_add_tail(&rx->list, &req->rx_list);
					req->rx_queued++;
					atomic_inc(&req->rx_avail);
					wake_up(&req->wq);
					delivered = true;
				}
				break;
			}
		}
		spin_unlock(&sess->req_lock);
		break;
	}
	spin_unlock_irqrestore(&dev->session_lock, flags);

	return delivered;
}

static void npu40_rx_complete(struct urb *urb)
{
	struct npu40_rx_buf *rx = urb->context;
	struct npu40_dev *dev = rx->dev;
	struct npu40_rx_buf *repl = NULL;
	unsigned long flags;
	int status = urb->status;
	bool need_refill = false;

	spin_lock_irqsave(&dev->rx_lock, flags);
	if (dev->rx_posted > 0U)
		dev->rx_posted--;
	spin_unlock_irqrestore(&dev->rx_lock, flags);

	if (status != 0) {
		spin_lock_irqsave(&dev->rx_lock, flags);
		list_add_tail(&rx->list, &dev->rx_free);
		spin_unlock_irqrestore(&dev->rx_lock, flags);

		if (!atomic_read(&dev->gone) && !npu40_is_link_lost(status))
			npu40_schedule_rx_refill(dev,
						 msecs_to_jiffies(NPU40_RX_BACKOFF_MS));
		return;
	}

	/* Drop runt frames shorter than the 16-byte packet header. */
	if (urb->actual_length < NPU40_PKT_HDR_SIZE) {
		npu40_rx_repost_or_free(dev, rx, GFP_ATOMIC);
		return;
	}

	rx->actual_len = urb->actual_length;
	if (!npu40_deliver_rx(dev, rx)) {
		npu40_rx_repost_or_free(dev, rx, GFP_ATOMIC);
		return;
	}

	/* Packet delivered to a waiting request; top up posted IN URBs. */
	spin_lock_irqsave(&dev->rx_lock, flags);
	if (!atomic_read(&dev->gone) && dev->rx_posted < NPU40_RX_POSTED_TARGET) {
		if (!list_empty(&dev->rx_free)) {
			repl = list_first_entry(&dev->rx_free,
						struct npu40_rx_buf, list);
			list_del_init(&repl->list);
			dev->rx_posted++;
		} else if (dev->rx_alloc_count < NPU40_RX_MAX_BUFS) {
			need_refill = true;
		}
	}
	spin_unlock_irqrestore(&dev->rx_lock, flags);

	if (repl)
		npu40_rx_submit(dev, repl, GFP_ATOMIC);
	else if (need_refill)
		npu40_schedule_rx_refill(dev, 0);
}

static struct npu40_rx_buf *npu40_rx_buf_alloc(struct npu40_dev *dev)
{
	struct npu40_rx_buf *rx;

	rx = kzalloc(sizeof(*rx), GFP_KERNEL);
	if (!rx)
		return NULL;

	rx->buf = kmalloc(dev->geom.frame_bytes, GFP_KERNEL);
	if (!rx->buf) {
		kfree(rx);
		return NULL;
	}

	rx->urb = usb_alloc_urb(0, GFP_KERNEL);
	if (!rx->urb) {
		kfree(rx->buf);
		kfree(rx);
		return NULL;
	}

	INIT_LIST_HEAD(&rx->list);
	rx->dev = dev;
	return rx;
}

static void npu40_rx_refill_workfn(struct work_struct *work)
{
	struct npu40_dev *dev =
		container_of(work, struct npu40_dev, rx_refill_work.work);
	unsigned long flags;

	while (!atomic_read(&dev->gone)) {
		struct npu40_rx_buf *rx = NULL;
		bool can_alloc = false;

		spin_lock_irqsave(&dev->rx_lock, flags);
		if (dev->rx_posted >= NPU40_RX_POSTED_TARGET) {
			spin_unlock_irqrestore(&dev->rx_lock, flags);
			return;
		}
		if (!list_empty(&dev->rx_free)) {
			rx = list_first_entry(&dev->rx_free,
					      struct npu40_rx_buf, list);
			list_del_init(&rx->list);
			dev->rx_posted++;
		} else if (dev->rx_alloc_count < NPU40_RX_MAX_BUFS) {
			can_alloc = true;
		}
		spin_unlock_irqrestore(&dev->rx_lock, flags);

		if (rx) {
			if (npu40_rx_submit(dev, rx, GFP_KERNEL) != 0)
				return;
			continue;
		}

		if (!can_alloc)
			return;

		rx = npu40_rx_buf_alloc(dev);
		if (!rx) {
			npu40_schedule_rx_refill(dev,
						 msecs_to_jiffies(NPU40_RX_BACKOFF_MS));
			return;
		}

		spin_lock_irqsave(&dev->rx_lock, flags);
		if (atomic_read(&dev->gone) ||
		    dev->rx_alloc_count >= NPU40_RX_MAX_BUFS) {
			spin_unlock_irqrestore(&dev->rx_lock, flags);
			usb_free_urb(rx->urb);
			kfree(rx->buf);
			kfree(rx);
			return;
		}
		dev->rx_slots[dev->rx_alloc_count++] = rx;
		if (dev->rx_posted < NPU40_RX_POSTED_TARGET) {
			dev->rx_posted++;
			spin_unlock_irqrestore(&dev->rx_lock, flags);
			if (npu40_rx_submit(dev, rx, GFP_KERNEL) != 0)
				return;
		} else {
			list_add_tail(&rx->list, &dev->rx_free);
			spin_unlock_irqrestore(&dev->rx_lock, flags);
			return;
		}
	}
}

static enum npu40_link_speed npu40_usb_speed_class(enum usb_device_speed speed)
{
	if (speed == USB_SPEED_HIGH)
		return NPU40_SPEED_HIGH;
	if (speed >= USB_SPEED_SUPER)
		return NPU40_SPEED_SUPER;
	return NPU40_SPEED_UNSUPPORTED;
}

static int npu40_find_endpoints(struct usb_interface *intf,
				u8 *in_addr_out, u8 *out_addr_out)
{
	struct usb_host_interface *alt = intf->cur_altsetting;
	u8 bulk_in = 0;
	u8 bulk_out = 0;
	unsigned int n_in = 0;
	unsigned int n_out = 0;
	unsigned int i;

	if (!alt)
		return -ENODEV;
	if (alt->desc.bInterfaceClass != NPU40_USB_IFACE_CLASS ||
	    alt->desc.bNumEndpoints != 2)
		return -ENODEV;

	for (i = 0; i < alt->desc.bNumEndpoints; i++) {
		const struct usb_endpoint_descriptor *epd =
			&alt->endpoint[i].desc;

		if (usb_endpoint_is_bulk_in(epd)) {
			bulk_in = (u8)usb_endpoint_num(epd);
			n_in++;
		} else if (usb_endpoint_is_bulk_out(epd)) {
			bulk_out = (u8)usb_endpoint_num(epd);
			n_out++;
		} else {
			return -ENODEV;
		}
	}

	if (n_in != 1U || n_out != 1U)
		return -ENODEV;

	*in_addr_out = bulk_in;
	*out_addr_out = bulk_out;
	return 0;
}

static int npu40_alloc_pools(struct npu40_dev *dev)
{
	u32 i;

	dev->tx_pool = kcalloc(NPU40_TX_POOL_SIZE, sizeof(*dev->tx_pool),
			       GFP_KERNEL);
	if (!dev->tx_pool)
		return -ENOMEM;

	for (i = 0; i < NPU40_TX_POOL_SIZE; i++) {
		struct npu40_tx_buf *tx = &dev->tx_pool[i];

		INIT_LIST_HEAD(&tx->list);
		tx->dev = dev;
		tx->buf = kmalloc(dev->geom.frame_bytes, GFP_KERNEL);
		if (!tx->buf)
			return -ENOMEM;
		tx->urb = usb_alloc_urb(0, GFP_KERNEL);
		if (!tx->urb)
			return -ENOMEM;
		list_add_tail(&tx->list, &dev->tx_free);
		atomic_inc(&dev->tx_free_count);
	}

	dev->rx_slots = kcalloc(NPU40_RX_MAX_BUFS, sizeof(*dev->rx_slots),
				GFP_KERNEL);
	if (!dev->rx_slots)
		return -ENOMEM;

	for (i = 0; i < NPU40_RX_INIT_BUFS; i++) {
		struct npu40_rx_buf *rx = npu40_rx_buf_alloc(dev);

		if (!rx)
			return -ENOMEM;
		dev->rx_slots[dev->rx_alloc_count++] = rx;
		list_add_tail(&rx->list, &dev->rx_free);
	}

	return 0;
}

static int npu40_start_rx(struct npu40_dev *dev)
{
	unsigned long flags;
	u32 i;

	for (i = 0; i < NPU40_RX_POSTED_TARGET; i++) {
		struct npu40_rx_buf *rx = NULL;
		int ret;

		spin_lock_irqsave(&dev->rx_lock, flags);
		if (!list_empty(&dev->rx_free)) {
			rx = list_first_entry(&dev->rx_free,
					      struct npu40_rx_buf, list);
			list_del_init(&rx->list);
			dev->rx_posted++;
		}
		spin_unlock_irqrestore(&dev->rx_lock, flags);

		if (!rx)
			break;

		ret = npu40_rx_submit(dev, rx, GFP_KERNEL);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static void npu40_poison_all_urbs(struct npu40_dev *dev)
{
	u32 i;

	if (dev->tx_pool) {
		for (i = 0; i < NPU40_TX_POOL_SIZE; i++) {
			if (dev->tx_pool[i].urb)
				usb_poison_urb(dev->tx_pool[i].urb);
		}
	}

	if (dev->rx_slots) {
		for (i = 0; i < dev->rx_alloc_count; i++) {
			if (dev->rx_slots[i] && dev->rx_slots[i]->urb)
				usb_poison_urb(dev->rx_slots[i]->urb);
		}
	}
}

static void npu40_wake_all_reqs(struct npu40_dev *dev)
{
	struct npu40_session *sess;
	struct npu40_req *req;
	unsigned long flags;
	u32 b;

	spin_lock_irqsave(&dev->session_lock, flags);
	for (b = 0; b < NPU40_SESSION_BUCKETS; b++) {
		hlist_for_each_entry(sess, &dev->session_ht[b], hnode) {
			spin_lock(&sess->req_lock);
			list_for_each_entry(req, &sess->reqs, list)
				wake_up_all(&req->wq);
			spin_unlock(&sess->req_lock);
		}
	}
	spin_unlock_irqrestore(&dev->session_lock, flags);
}

static int npu40_probe(struct usb_interface *intf,
		       const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct npu40_dev *dev;
	struct npu40_pkt_geom geom;
	struct device *cdev_node;
	u8 ep_in = 0;
	u8 ep_out = 0;
	int minor = -1;
	int ret;
	u32 b;
	unsigned long flags;

	ret = npu40_find_endpoints(intf, &ep_in, &ep_out);
	if (ret < 0)
		return ret;

	ret = npu40_calc_geometry(npu40_usb_speed_class(udev->speed), &geom);
	if (ret < 0)
		return -ENODEV;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	kref_init(&dev->kref);
	dev->udev = usb_get_dev(udev);
	dev->intf = intf;
	dev->minor = -1;
	dev->model_id = (u32)id->driver_info;
	dev->geom = geom;
	dev->bulk_in_pipe = usb_rcvbulkpipe(udev, ep_in);
	dev->bulk_out_pipe = usb_sndbulkpipe(udev, ep_out);

	atomic_set(&dev->gone, 0);
	mutex_init(&dev->ep0_mutex);
	spin_lock_init(&dev->session_lock);
	for (b = 0; b < NPU40_SESSION_BUCKETS; b++)
		INIT_HLIST_HEAD(&dev->session_ht[b]);

	spin_lock_init(&dev->tx_lock);
	INIT_LIST_HEAD(&dev->tx_free);
	atomic_set(&dev->tx_free_count, 0);
	init_waitqueue_head(&dev->tx_wq);

	spin_lock_init(&dev->rx_lock);
	INIT_LIST_HEAD(&dev->rx_free);
	INIT_DELAYED_WORK(&dev->rx_refill_work, npu40_rx_refill_workfn);

	atomic_set(&dev->wr_active, 0);
	init_waitqueue_head(&dev->wr_slot_wq);
	atomic_set(&dev->rd_active, 0);
	init_waitqueue_head(&dev->rd_slot_wq);

	atomic_long_set(&dev->core_owner, NPU40_CORE_FREE);
	init_waitqueue_head(&dev->core_lock_wq);

	dev->ep0_buf = kzalloc(sizeof(*dev->ep0_buf), GFP_KERNEL);
	if (!dev->ep0_buf) {
		ret = -ENOMEM;
		goto err_put;
	}

	dev->sid_alloc = kzalloc(sizeof(*dev->sid_alloc), GFP_KERNEL);
	if (!dev->sid_alloc) {
		ret = -ENOMEM;
		goto err_put;
	}
	npu40_sid_init(dev->sid_alloc);

	ret = npu40_alloc_pools(dev);
	if (ret < 0)
		goto err_put;

	ret = npu40_start_rx(dev);
	if (ret < 0)
		goto err_stop_rx;

	mutex_lock(&npu40_minor_mutex);
	ret = npu40_minor_alloc(&npu40_minors, &minor);
	if (ret == 0) {
		dev->minor = minor;
		dev->devt = MKDEV(MAJOR(npu40_base_devt),
				  MINOR(npu40_base_devt) + (u32)minor);
		npu40_dev_table[minor] = dev;
	}
	mutex_unlock(&npu40_minor_mutex);
	if (ret < 0) {
		ret = -ENOSPC;
		goto err_stop_rx;
	}

	dev->cdev = cdev_alloc();
	if (!dev->cdev) {
		ret = -ENOMEM;
		goto err_minor;
	}
	dev->cdev->ops = &npu40_fops;
	dev->cdev->owner = THIS_MODULE;
	ret = cdev_add(dev->cdev, dev->devt, 1);
	if (ret < 0) {
		kobject_put(&dev->cdev->kobj);
		dev->cdev = NULL;
		goto err_minor;
	}

	cdev_node = device_create(npu40_class, &intf->dev, dev->devt, dev,
				  "npu40_usb%d", dev->minor);
	if (IS_ERR(cdev_node)) {
		ret = PTR_ERR(cdev_node);
		goto err_cdev;
	}

	usb_set_intfdata(intf, dev);
	return 0;

err_cdev:
	atomic_set(&dev->gone, 1);
	smp_mb();
	cdev_del(dev->cdev);
	dev->cdev = NULL;
err_minor:
	mutex_lock(&npu40_minor_mutex);
	npu40_dev_table[minor] = NULL;
	npu40_minor_free(&npu40_minors, minor);
	mutex_unlock(&npu40_minor_mutex);
err_stop_rx:
	atomic_set(&dev->gone, 1);
	smp_mb();
	spin_lock_irqsave(&dev->rx_lock, flags);
	dev->rx_work_disabled = true;
	spin_unlock_irqrestore(&dev->rx_lock, flags);
	cancel_delayed_work_sync(&dev->rx_refill_work);
	wake_up_all(&dev->tx_wq);
	npu40_poison_all_urbs(dev);
	npu40_wake_all_reqs(dev);
	wake_up_all(&dev->wr_slot_wq);
	wake_up_all(&dev->rd_slot_wq);
	wake_up_all(&dev->core_lock_wq);
	mutex_lock(&dev->ep0_mutex);
	mutex_unlock(&dev->ep0_mutex);
err_put:
	npu40_dev_put(dev);
	return ret;
}

static void npu40_disconnect(struct usb_interface *intf)
{
	struct npu40_dev *dev = usb_get_intfdata(intf);
	unsigned long flags;

	if (!dev)
		return;

	usb_set_intfdata(intf, NULL);

	/* 1. Mark device gone, cancel RX refill work synchronously, wake TX waiters. */
	atomic_set(&dev->gone, 1);
	smp_mb();

	spin_lock_irqsave(&dev->rx_lock, flags);
	dev->rx_work_disabled = true;
	spin_unlock_irqrestore(&dev->rx_lock, flags);
	cancel_delayed_work_sync(&dev->rx_refill_work);
	wake_up_all(&dev->tx_wq);

	/* 2. Poison every TX and RX URB so callbacks drain and new submits fail. */
	npu40_poison_all_urbs(dev);

	/* 3. Wake all request, read/write slot, and core-lock waiters. */
	npu40_wake_all_reqs(dev);

	wake_up_all(&dev->wr_slot_wq);
	wake_up_all(&dev->rd_slot_wq);
	wake_up_all(&dev->core_lock_wq);

	/* 4. Drain any in-flight EP0 control transfer. */
	mutex_lock(&dev->ep0_mutex);
	mutex_unlock(&dev->ep0_mutex);

	/* 5. Delete char device node and release minor immediately. */
	device_destroy(npu40_class, dev->devt);
	if (dev->cdev) {
		cdev_del(dev->cdev);
		dev->cdev = NULL;
	}

	mutex_lock(&npu40_minor_mutex);
	if (dev->minor >= 0 && (u32)dev->minor < NPU40_MAX_MINORS) {
		npu40_dev_table[dev->minor] = NULL;
		npu40_minor_free(&npu40_minors, dev->minor);
		dev->minor = -1;
	}
	mutex_unlock(&npu40_minor_mutex);

	npu40_dev_put(dev);
}

static const struct usb_device_id npu40_usb_ids[] = {
	{
		USB_DEVICE_AND_INTERFACE_INFO(NPU40_USB_VID, NPU40_USB_PID_M1,
					      NPU40_USB_IFACE_CLASS,
					      NPU40_USB_IFACE_SUBCLASS,
					      NPU40_USB_IFACE_PROTOCOL),
		.driver_info = NPU40_MODEL_1,
	},
	{
		USB_DEVICE_AND_INTERFACE_INFO(NPU40_USB_VID, NPU40_USB_PID_M2,
					      NPU40_USB_IFACE_CLASS,
					      NPU40_USB_IFACE_SUBCLASS,
					      NPU40_USB_IFACE_PROTOCOL),
		.driver_info = NPU40_MODEL_2,
	},
	{ }
};
MODULE_DEVICE_TABLE(usb, npu40_usb_ids);

static struct usb_driver npu40_usb_driver = {
	.name = NPU40_DRV_NAME,
	.probe = npu40_probe,
	.disconnect = npu40_disconnect,
	.id_table = npu40_usb_ids,
};

static char *npu40_devnode(npu40_devnode_dev_t *dev, umode_t *mode)
{
	if (mode)
		*mode = 0660;
	return NULL;
}

static int __init npu40_init(void)
{
	int ret;

	npu40_minor_init(&npu40_minors);

	ret = alloc_chrdev_region(&npu40_base_devt, 0, NPU40_MAX_MINORS,
				  NPU40_DRV_NAME);
	if (ret < 0)
		return ret;

	npu40_class = npu40_class_create(NPU40_DRV_NAME);
	if (IS_ERR(npu40_class)) {
		ret = PTR_ERR(npu40_class);
		npu40_class = NULL;
		unregister_chrdev_region(npu40_base_devt, NPU40_MAX_MINORS);
		return ret;
	}
	npu40_class->devnode = npu40_devnode;

	ret = usb_register(&npu40_usb_driver);
	if (ret < 0) {
		class_destroy(npu40_class);
		npu40_class = NULL;
		unregister_chrdev_region(npu40_base_devt, NPU40_MAX_MINORS);
		return ret;
	}

	return 0;
}

static void __exit npu40_exit(void)
{
	usb_deregister(&npu40_usb_driver);
	class_destroy(npu40_class);
	npu40_class = NULL;
	unregister_chrdev_region(npu40_base_devt, NPU40_MAX_MINORS);
}

module_init(npu40_init);
module_exit(npu40_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Jiyong Youn <01@0101010101.com>");
MODULE_DESCRIPTION("USB NPU character device driver");
MODULE_VERSION(NPU40_DRV_VERSION);
