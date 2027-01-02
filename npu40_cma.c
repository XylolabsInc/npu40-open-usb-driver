// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <linux/errno.h>
#include <linux/slab.h>

#include "npu40_drv.h"

/* Must be called with sess->cma_lock held for write. */
int npu40_cma_reserve_slot(struct npu40_session *sess)
{
	struct npu40_cma_block *new_blocks;
	size_t new_cap;

	if (sess->cma_count < sess->cma_cap)
		return 0;

	new_cap = sess->cma_cap ? sess->cma_cap * 2U : 8U;
	if (new_cap < sess->cma_cap)
		return -ENOMEM;

	new_blocks = krealloc_array(sess->cma_blocks, new_cap,
				    sizeof(*new_blocks), GFP_KERNEL);
	if (!new_blocks)
		return -ENOMEM;

	sess->cma_blocks = new_blocks;
	sess->cma_cap = new_cap;
	return 0;
}

/* Must be called with sess->cma_lock held for write after reserve_slot. */
void npu40_cma_track_add(struct npu40_session *sess, u64 start, u64 size)
{
	size_t idx = 0;

	if (npu40_cma_find_exact(sess->cma_blocks, sess->cma_count,
				 start, &idx)) {
		sess->cma_blocks[idx].size = size;
		return;
	}

	if (sess->cma_count >= sess->cma_cap)
		return;

	sess->cma_blocks[sess->cma_count].start = start;
	sess->cma_blocks[sess->cma_count].size = size;
	sess->cma_count++;
}

/* Must be called with sess->cma_lock held for read or write. */
bool npu40_cma_has_exact(struct npu40_session *sess, u64 phys_addr)
{
	return npu40_cma_find_exact(sess->cma_blocks, sess->cma_count,
				    phys_addr, NULL);
}

/* Must be called with sess->cma_lock held for write. */
bool npu40_cma_untrack_exact(struct npu40_session *sess, u64 phys_addr)
{
	return npu40_cma_remove_exact(sess->cma_blocks, &sess->cma_count,
				      phys_addr);
}

/* Must be called with sess->cma_lock held for read or write. */
bool npu40_cma_check_io(struct npu40_session *sess, u64 phys_addr,
			s64 offset, u64 data_size)
{
	return npu40_cma_range_valid(sess->cma_blocks, sess->cma_count,
				     phys_addr, offset, data_size);
}

void npu40_cma_free_all(struct npu40_session *sess)
{
	kfree(sess->cma_blocks);
	sess->cma_blocks = NULL;
	sess->cma_count = 0;
	sess->cma_cap = 0;
}
