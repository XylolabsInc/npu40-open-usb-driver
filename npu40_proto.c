// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/usb.h>

#include "npu40_drv.h"

void npu40_req_release(struct kref *kref)
{
	struct npu40_req *req = container_of(kref, struct npu40_req, kref);

	kfree(req);
}

static u32 npu40_alloc_cmd_id(struct npu40_session *sess)
{
	return (u32)atomic_fetch_inc(&sess->next_cmd_id);
}

static struct npu40_req *npu40_req_register(struct npu40_session *sess,
					    u16 cmd, u32 cmd_id,
					    u32 max_packets)
{
	struct npu40_req *req;
	unsigned long flags;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return NULL;

	kref_init(&req->kref);
	INIT_LIST_HEAD(&req->list);
	INIT_LIST_HEAD(&req->rx_list);
	init_waitqueue_head(&req->wq);
	req->cmd = cmd;
	req->id = cmd_id;
	req->max_packets = max_packets;
	atomic_set(&req->rx_avail, 0);
	atomic_set(&req->tx_err, 0);

	spin_lock_irqsave(&sess->req_lock, flags);
	list_add_tail(&req->list, &sess->reqs);
	spin_unlock_irqrestore(&sess->req_lock, flags);

	return req;
}

static void npu40_req_unregister(struct npu40_session *sess,
				 struct npu40_req *req)
{
	LIST_HEAD(leftover);
	struct npu40_rx_buf *rx;
	struct npu40_rx_buf *tmp;
	unsigned long flags;

	spin_lock_irqsave(&sess->req_lock, flags);
	req->closed = true;
	list_del_init(&req->list);
	list_splice_init(&req->rx_list, &leftover);
	atomic_set(&req->rx_avail, 0);
	spin_unlock_irqrestore(&sess->req_lock, flags);

	list_for_each_entry_safe(rx, tmp, &leftover, list) {
		list_del_init(&rx->list);
		npu40_rx_recycle(sess->dev, rx);
	}

	kref_put(&req->kref, npu40_req_release);
}

static int npu40_req_wait_rx(struct npu40_session *sess, struct npu40_req *req,
			     u32 timeout_ms, bool unkillable,
			     struct npu40_rx_buf **rx_out)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_rx_buf *rx = NULL;
	unsigned long flags;
	unsigned long jiff = msecs_to_jiffies(timeout_ms);
	long wret;
	int tx_err;

	if (unkillable) {
		wret = wait_event_timeout(req->wq,
					  atomic_read(&req->rx_avail) > 0 ||
					  atomic_read(&req->tx_err) != 0 ||
					  atomic_read(&dev->gone),
					  jiff);
	} else {
		wret = wait_event_killable_timeout(req->wq,
						   atomic_read(&req->rx_avail) > 0 ||
						   atomic_read(&req->tx_err) != 0 ||
						   atomic_read(&dev->gone),
						   jiff);
		if (wret < 0)
			return -EINTR;
	}

	if (atomic_read(&dev->gone))
		return -ENODEV;

	spin_lock_irqsave(&sess->req_lock, flags);
	if (!list_empty(&req->rx_list)) {
		rx = list_first_entry(&req->rx_list, struct npu40_rx_buf, list);
		list_del_init(&rx->list);
		atomic_dec(&req->rx_avail);
	}
	spin_unlock_irqrestore(&sess->req_lock, flags);

	if (rx) {
		*rx_out = rx;
		return 0;
	}

	tx_err = atomic_read(&req->tx_err);
	if (tx_err != 0)
		return tx_err;

	if (wret == 0)
		return -ETIMEDOUT;

	return -ENODEV;
}

static int npu40_tx_submit(struct npu40_session *sess, struct npu40_req *req,
			   u16 cmd, u32 cmd_id, u32 pkt_no, u32 pkt_count,
			   const void *ksrc, const void __user *usrc,
			   u32 data_len, bool unkillable)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_tx_buf *tx;
	struct npu40_usb_pkt_hdr hdr;
	u8 *body;
	int ret;

	if (data_len > dev->geom.body_bytes)
		return -EINVAL;

	tx = npu40_tx_alloc(dev, unkillable);
	if (IS_ERR(tx))
		return PTR_ERR(tx);

	hdr.cmd = cpu_to_le16(cmd);
	hdr.session = cpu_to_le16(sess->id);
	hdr.id = cpu_to_le32(cmd_id);
	hdr.no = cpu_to_le32(pkt_no);
	hdr.count = cpu_to_le32(pkt_count);
	memcpy(tx->buf, &hdr, sizeof(hdr));

	body = tx->buf + NPU40_PKT_HDR_SIZE;
	if (data_len > 0U) {
		if (usrc) {
			if (copy_from_user(body, usrc, data_len)) {
				npu40_tx_return(dev, tx);
				return -EFAULT;
			}
		} else {
			memcpy(body, ksrc, data_len);
		}
	}

	if (data_len < dev->geom.body_bytes)
		memset(body + data_len, 0, dev->geom.body_bytes - data_len);

	usb_fill_bulk_urb(tx->urb, dev->udev, dev->bulk_out_pipe,
			  tx->buf, dev->geom.frame_bytes,
			  npu40_tx_complete, tx);
	tx->urb->transfer_flags = 0;

	kref_get(&sess->kref);
	atomic_inc(&sess->tx_inflight);
	tx->sess = sess;
	if (req) {
		kref_get(&req->kref);
		tx->req = req;
	} else {
		tx->req = NULL;
	}

	ret = usb_submit_urb(tx->urb, GFP_KERNEL);
	if (ret < 0) {
		tx->sess = NULL;
		tx->req = NULL;
		npu40_tx_return(dev, tx);
		if (req)
			kref_put(&req->kref, npu40_req_release);
		if (atomic_dec_and_test(&sess->tx_inflight))
			wake_up_all(&sess->tx_done_wq);
		kref_put(&sess->kref, npu40_session_release);
		return npu40_map_urb_err(ret);
	}

	return 0;
}

static bool npu40_try_take_slot(atomic_t *active, int limit)
{
	int cur = atomic_read(active);

	while (cur < limit) {
		if (atomic_try_cmpxchg(active, &cur, cur + 1))
			return true;
	}
	return false;
}

static int npu40_acquire_slot(struct npu40_dev *dev, atomic_t *active,
			      wait_queue_head_t *wq, int limit)
{
	int ret;

	for (;;) {
		if (atomic_read(&dev->gone))
			return -ENODEV;
		if (npu40_try_take_slot(active, limit))
			return 0;
		ret = wait_event_killable(*wq,
					  atomic_read(&dev->gone) ||
					  atomic_read(active) < limit);
		if (ret < 0)
			return -EINTR;
	}
}

static void npu40_release_slot(atomic_t *active, wait_queue_head_t *wq)
{
	atomic_dec(active);
	wake_up(wq);
}

int npu40_rpc_call(struct npu40_session *sess, u16 cmd,
		   const void *in_buf, u32 in_len,
		   void *out_buf, u32 out_len, u32 out_min,
		   u32 timeout_ms, bool unkillable,
		   bool *tx_ok_out, u32 *rx_len_out)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_req *req;
	struct npu40_rx_buf *rx = NULL;
	u32 cmd_id;
	u32 data_len;
	u32 copy_len;
	int ret;

	if (tx_ok_out)
		*tx_ok_out = false;
	if (rx_len_out)
		*rx_len_out = 0;

	if (atomic_read(&dev->gone))
		return -ENODEV;

	cmd_id = npu40_alloc_cmd_id(sess);
	req = npu40_req_register(sess, cmd, cmd_id, 1U);
	if (!req)
		return -ENOMEM;

	ret = npu40_tx_submit(sess, req, cmd, cmd_id, 0U, 1U,
			      in_buf, NULL, in_len, unkillable);
	if (ret < 0) {
		npu40_req_unregister(sess, req);
		return ret;
	}

	ret = npu40_req_wait_rx(sess, req, timeout_ms, unkillable, &rx);
	if (tx_ok_out)
		*tx_ok_out = (atomic_read(&req->tx_err) == 0);

	if (ret < 0) {
		npu40_req_unregister(sess, req);
		return ret;
	}

	data_len = rx->actual_len - NPU40_PKT_HDR_SIZE;
	if (data_len < out_min) {
		npu40_rx_recycle(dev, rx);
		npu40_req_unregister(sess, req);
		return -EIO;
	}

	if (out_buf && out_len > 0U) {
		copy_len = min(out_len, data_len);
		memcpy(out_buf, rx->buf + NPU40_PKT_HDR_SIZE, copy_len);
		if (out_len > copy_len)
			memset((u8 *)out_buf + copy_len, 0,
			       out_len - copy_len);
	}
	if (rx_len_out)
		*rx_len_out = data_len;

	npu40_rx_recycle(dev, rx);
	npu40_req_unregister(sess, req);
	return 0;
}

int npu40_rpc_status(struct npu40_session *sess, u16 cmd,
		     const void *in_buf, u32 in_len,
		     u32 timeout_ms, bool unkillable)
{
	__le32 raw_status = 0;
	int ret;

	ret = npu40_rpc_call(sess, cmd, in_buf, in_len,
			     &raw_status, sizeof(raw_status),
			     sizeof(raw_status), timeout_ms, unkillable,
			     NULL, NULL);
	if (ret < 0)
		return ret;

	return npu40_decode_status(le32_to_cpu(raw_status));
}

static int npu40_decode_rx_status(struct npu40_dev *dev,
				  struct npu40_rx_buf *rx)
{
	__le32 raw_status = 0;
	u32 data_len = rx->actual_len - NPU40_PKT_HDR_SIZE;

	if (data_len < sizeof(raw_status)) {
		npu40_rx_recycle(dev, rx);
		return -EIO;
	}

	memcpy(&raw_status, rx->buf + NPU40_PKT_HDR_SIZE, sizeof(raw_status));
	npu40_rx_recycle(dev, rx);
	return npu40_decode_status(le32_to_cpu(raw_status));
}

static int npu40_query_write_state(struct npu40_session *sess, u32 cmd_id,
				   u32 pkt_count, u32 nwords,
				   s32 *state_out, u64 *recv_mask)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_req *st_req;
	struct npu40_rx_buf *rx = NULL;
	__le32 raw_state = 0;
	u32 data_len;
	s32 state;
	int ret;

	st_req = npu40_req_register(sess, NPU40_CMD_WRITE_STATE, cmd_id, 1U);
	if (!st_req)
		return -ENOMEM;

	ret = npu40_tx_submit(sess, st_req, NPU40_CMD_WRITE_STATE, cmd_id,
			      0U, 1U, NULL, NULL, 0U, false);
	if (ret < 0) {
		npu40_req_unregister(sess, st_req);
		return ret;
	}

	ret = npu40_req_wait_rx(sess, st_req, NPU40_WR_TIMEOUT_MS, false, &rx);
	if (ret < 0) {
		npu40_req_unregister(sess, st_req);
		return ret;
	}

	data_len = rx->actual_len - NPU40_PKT_HDR_SIZE;
	if (data_len < sizeof(raw_state)) {
		npu40_rx_recycle(dev, rx);
		npu40_req_unregister(sess, st_req);
		return -EIO;
	}

	memcpy(&raw_state, rx->buf + NPU40_PKT_HDR_SIZE, sizeof(raw_state));
	state = (s32)le32_to_cpu(raw_state);

	if (state == NPU40_WR_STATE_RECEIVING) {
		u32 min_len = npu40_wr_state_min_len(pkt_count);

		if (data_len < min_len) {
			npu40_rx_recycle(dev, rx);
			npu40_req_unregister(sess, st_req);
			return -EIO;
		}
		npu40_bm_load_le64(recv_mask,
				   rx->buf + NPU40_PKT_HDR_SIZE + 4U, nwords);
	}

	npu40_rx_recycle(dev, rx);
	npu40_req_unregister(sess, st_req);
	*state_out = state;
	return 0;
}

static int npu40_write_chunk(struct npu40_session *sess, u16 cmd,
			     const void *hdr_struct, u32 hdr_len,
			     u64 user_ptr, u64 chunk_len)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_req *req;
	u64 *recv_mask;
	u32 body_bytes = dev->geom.body_bytes;
	u32 count = npu40_wr_pkt_count(chunk_len, body_bytes);
	u32 nwords = npu40_bitmap_words(count);
	u32 cmd_id;
	u32 pass;
	int ret;

	ret = npu40_acquire_slot(dev, &dev->wr_active, &dev->wr_slot_wq,
				 NPU40_MAX_WR_CONC);
	if (ret < 0)
		return ret;

	recv_mask = kcalloc(nwords, sizeof(*recv_mask), GFP_KERNEL);
	if (!recv_mask) {
		npu40_release_slot(&dev->wr_active, &dev->wr_slot_wq);
		return -ENOMEM;
	}

	cmd_id = npu40_alloc_cmd_id(sess);
	req = npu40_req_register(sess, cmd, cmd_id, 1U);
	if (!req) {
		kfree(recv_mask);
		npu40_release_slot(&dev->wr_active, &dev->wr_slot_wq);
		return -ENOMEM;
	}

	for (pass = 0; pass <= NPU40_WR_MAX_RETRIES; pass++) {
		struct npu40_rx_buf *rx = NULL;
		u32 pkt_no;
		s32 state = NPU40_WR_STATE_UNKNOWN;

		for (pkt_no = 0; pkt_no < count; pkt_no++) {
			int tx_err;

			if (npu40_bm_test(recv_mask, pkt_no))
				continue;
			if (fatal_signal_pending(current)) {
				ret = -EINTR;
				goto out;
			}
			if (atomic_read(&dev->gone)) {
				ret = -ENODEV;
				goto out;
			}
			tx_err = atomic_read(&req->tx_err);
			if (tx_err != 0) {
				ret = tx_err;
				goto out;
			}

			if (pkt_no == 0U) {
				ret = npu40_tx_submit(sess, req, cmd, cmd_id,
						      0U, count,
						      hdr_struct, NULL,
						      hdr_len, false);
			} else {
				u64 off = (u64)(pkt_no - 1U) * (u64)body_bytes;
				u32 seg_len = (u32)min_t(u64, body_bytes,
							 chunk_len - off);
				const void __user *uptr =
					(const void __user *)(uintptr_t)(user_ptr + off);

				ret = npu40_tx_submit(sess, req, cmd, cmd_id,
						      pkt_no, count,
						      NULL, uptr,
						      seg_len, false);
			}
			if (ret < 0)
				goto out;
		}

		ret = npu40_req_wait_rx(sess, req, NPU40_WR_TIMEOUT_MS,
					false, &rx);
		if (ret == 0) {
			ret = npu40_decode_rx_status(dev, rx);
			goto out;
		}
		if (ret != -ETIMEDOUT || pass == NPU40_WR_MAX_RETRIES)
			goto out;

		ret = npu40_query_write_state(sess, cmd_id, count, nwords,
					      &state, recv_mask);
		if (ret < 0)
			goto out;

		if (state == NPU40_WR_STATE_DONE) {
			rx = NULL;
			ret = npu40_req_wait_rx(sess, req, NPU40_WR_TIMEOUT_MS,
						false, &rx);
			if (ret == 0)
				ret = npu40_decode_rx_status(dev, rx);
			else if (ret == -ETIMEDOUT)
				ret = 0;
			goto out;
		}
		if (state != NPU40_WR_STATE_RECEIVING) {
			ret = -EFAULT;
			goto out;
		}
	}

out:
	npu40_req_unregister(sess, req);
	kfree(recv_mask);
	npu40_release_slot(&dev->wr_active, &dev->wr_slot_wq);
	return ret;
}

int npu40_write_cma(struct npu40_session *sess,
		    const struct npu40_usb_cma_io *io)
{
	struct npu40_dev *dev = sess->dev;
	u64 total = io->data_size;
	u64 done = 0;
	int ret;

	if (total > (u64)S64_MAX || io->offset > S64_MAX - (s64)total)
		return -EINVAL;

	/* Zero-length writes still emit 1 packet (no = 0, count = 1). */
	do {
		struct npu40_usb_cma_io chunk = *io;
		u64 chunk_len = min_t(u64, total - done,
				      dev->geom.max_wr_chunk);

		chunk.user_ptr = io->user_ptr + done;
		chunk.offset = io->offset + (s64)done;
		chunk.data_size = chunk_len;

		ret = npu40_write_chunk(sess, NPU40_CMD_WRITE_CMA,
					&chunk, sizeof(chunk),
					chunk.user_ptr, chunk_len);
		if (ret < 0)
			return ret;

		done += chunk_len;
	} while (done < total);

	return 0;
}

int npu40_write_mem(struct npu40_session *sess,
		    const struct npu40_usb_mem_wr *wr)
{
	struct npu40_dev *dev = sess->dev;
	u64 total = wr->data_size;
	u64 done = 0;
	int ret;

	if (total > (u64)S64_MAX || wr->offset > S64_MAX - (s64)total)
		return -EINVAL;

	do {
		struct npu40_usb_mem_wr chunk = *wr;
		u64 chunk_len = min_t(u64, total - done,
				      dev->geom.max_wr_chunk);

		chunk.user_ptr = wr->user_ptr + done;
		chunk.offset = wr->offset + (s64)done;
		chunk.data_size = chunk_len;

		ret = npu40_write_chunk(sess, NPU40_CMD_WRITE_MEM,
					&chunk, sizeof(chunk),
					chunk.user_ptr, chunk_len);
		if (ret < 0)
			return ret;

		done += chunk_len;
	} while (done < total);

	return 0;
}

static int npu40_read_chunk(struct npu40_session *sess,
			    const struct npu40_usb_cma_io *chunk)
{
	struct npu40_dev *dev = sess->dev;
	struct npu40_rd_state st;
	struct npu40_req *req;
	u64 *seen;
	u32 nwords;
	u32 cmd_id;
	int ret;

	npu40_rd_state_init(&st, chunk->data_size, dev->geom.body_bytes);
	nwords = npu40_bitmap_words(st.total_pkts);

	ret = npu40_acquire_slot(dev, &dev->rd_active, &dev->rd_slot_wq,
				 NPU40_MAX_RD_CONC);
	if (ret < 0)
		return ret;

	seen = kcalloc(nwords, sizeof(*seen), GFP_KERNEL);
	if (!seen) {
		npu40_release_slot(&dev->rd_active, &dev->rd_slot_wq);
		return -ENOMEM;
	}

	cmd_id = npu40_alloc_cmd_id(sess);
	req = npu40_req_register(sess, NPU40_CMD_READ_CMA, cmd_id,
				 st.total_pkts);
	if (!req) {
		kfree(seen);
		npu40_release_slot(&dev->rd_active, &dev->rd_slot_wq);
		return -ENOMEM;
	}

	ret = npu40_tx_submit(sess, req, NPU40_CMD_READ_CMA, cmd_id, 0U, 1U,
			      chunk, NULL, sizeof(*chunk), false);
	if (ret < 0)
		goto out;

	while (st.received < st.total_pkts) {
		struct npu40_rx_buf *rx = NULL;
		struct npu40_usb_pkt_hdr hdr;
		u32 idx = 0;
		u64 off = 0;
		u32 copy_len = 0;
		u32 data_len;
		void __user *dst;

		ret = npu40_req_wait_rx(sess, req, NPU40_RPC_TIMEOUT_MS,
					false, &rx);
		if (ret < 0)
			goto out;

		memcpy(&hdr, rx->buf, sizeof(hdr));
		data_len = rx->actual_len - NPU40_PKT_HDR_SIZE;

		ret = npu40_rd_pkt_validate(&st, seen,
					    le32_to_cpu(hdr.no),
					    le32_to_cpu(hdr.count),
					    data_len,
					    &idx, &off, &copy_len);
		if (ret < 0) {
			npu40_rx_recycle(dev, rx);
			goto out;
		}

		dst = (void __user *)(uintptr_t)(chunk->user_ptr + off);
		if (copy_to_user(dst, rx->buf + NPU40_PKT_HDR_SIZE, copy_len)) {
			npu40_rx_recycle(dev, rx);
			ret = -EFAULT;
			goto out;
		}

		npu40_rx_recycle(dev, rx);
	}

	ret = 0;

out:
	npu40_req_unregister(sess, req);
	kfree(seen);
	npu40_release_slot(&dev->rd_active, &dev->rd_slot_wq);
	return ret;
}

int npu40_read_cma(struct npu40_session *sess,
		   const struct npu40_usb_cma_io *io)
{
	u64 total = io->data_size;
	u64 done = 0;

	if (total == 0ULL)
		return 0;

	while (done < total) {
		struct npu40_usb_cma_io chunk = *io;
		u64 chunk_len = min_t(u64, total - done, NPU40_MAX_CHUNK_BYTES);
		int ret;

		chunk.user_ptr = io->user_ptr + done;
		chunk.offset = io->offset + (s64)done;
		chunk.data_size = chunk_len;

		ret = npu40_read_chunk(sess, &chunk);
		if (ret < 0)
			return ret;

		done += chunk_len;
	}

	return 0;
}
