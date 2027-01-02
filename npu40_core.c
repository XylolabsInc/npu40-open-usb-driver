// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include "npu40_core.h"

int npu40_calc_geometry(enum npu40_link_speed speed,
			struct npu40_pkt_geom *geom)
{
	u32 frame_bytes;
	u32 body_bytes;
	u32 bitmap_bytes;
	u64 bits;
	u64 max_by_bitmap;

	if (!geom)
		return -EINVAL;

	switch (speed) {
	case NPU40_SPEED_HIGH:
		frame_bytes = NPU40_HS_FRAME_BYTES;
		break;
	case NPU40_SPEED_SUPER:
		frame_bytes = NPU40_SS_FRAME_BYTES;
		break;
	default:
		return -ENODEV;
	}

	body_bytes = frame_bytes - NPU40_PKT_HDR_SIZE;
	/* Reserve 4 bytes for the write-state word; round down to 8-byte bitmap words. */
	bitmap_bytes = ((body_bytes - 4U) / 8U) * 8U;
	bits = (u64)bitmap_bytes * 8ULL;
	max_by_bitmap = (bits - 1ULL) * (u64)body_bytes;

	geom->frame_bytes = frame_bytes;
	geom->body_bytes = body_bytes;
	if (max_by_bitmap > (u64)NPU40_MAX_CHUNK_BYTES)
		geom->max_wr_chunk = NPU40_MAX_CHUNK_BYTES;
	else
		geom->max_wr_chunk = (u32)max_by_bitmap;

	return 0;
}

u32 npu40_wr_pkt_count(u64 chunk_len, u32 body_bytes)
{
	u64 data_pkts;

	if (body_bytes == 0U)
		return 0U;
	if (chunk_len == 0ULL)
		return 1U;

	data_pkts = (chunk_len - 1ULL) / (u64)body_bytes + 1ULL;
	return (u32)(1ULL + data_pkts);
}

u32 npu40_rd_pkt_count(u64 chunk_len, u32 body_bytes)
{
	u64 data_pkts;

	if (body_bytes == 0U || chunk_len == 0ULL)
		return 0U;

	data_pkts = (chunk_len - 1ULL) / (u64)body_bytes + 1ULL;
	return (u32)data_pkts;
}

u32 npu40_bitmap_words(u32 bit_count)
{
	if (bit_count == 0U)
		return 0U;
	return (bit_count - 1U) / 64U + 1U;
}

u32 npu40_wr_state_min_len(u32 pkt_count)
{
	return 4U + npu40_bitmap_words(pkt_count) * 8U;
}

int npu40_decode_status(u32 raw_status)
{
	if (raw_status == NPU40_STATUS_OK)
		return 0;
	if (raw_status == 0xFFFFFFFFU)
		return -EFAULT;
	return -EPROTO;
}

u32 npu40_clamp_wait_timeout_ms(u64 timeout_ms)
{
	u64 max_user_ms = (u64)INT_MAX - (u64)NPU40_WAIT_MARGIN_MS;
	u64 clamped = timeout_ms > max_user_ms ? max_user_ms : timeout_ms;

	return (u32)clamped + NPU40_WAIT_MARGIN_MS;
}

u64 npu40_calc_tracked_cma_size(u64 req_size, u64 reply_size)
{
	if (reply_size == 0ULL)
		return req_size;
	return reply_size < req_size ? reply_size : req_size;
}

int npu40_validate_read_args(u64 data_size, s64 offset)
{
	if (data_size > NPU40_MAX_RD_BYTES)
		return -EINVAL;
	if (data_size > (u64)S64_MAX)
		return -EINVAL;
	if (offset > S64_MAX - (s64)data_size)
		return -EINVAL;
	return 0;
}

int npu40_validate_user_span(u64 user_ptr, u64 data_size)
{
	if (data_size > 0ULL && user_ptr == 0ULL)
		return -EFAULT;
	if (user_ptr != 0ULL && data_size > U64_MAX - user_ptr)
		return -EFAULT;
	return 0;
}

bool npu40_cma_block_contains(const struct npu40_cma_block *blk,
			      u64 phys_addr, s64 offset, u64 data_size)
{
	u64 base_rel;
	u64 eff_rel;
	u64 uoff;
	u64 eff_addr;

	if (!blk || blk->size == 0ULL)
		return false;

	/* Reject phys_addr outside [start, start + size). */
	if (phys_addr < blk->start)
		return false;
	base_rel = phys_addr - blk->start;
	if (base_rel >= blk->size)
		return false;

	/* Reject phys_addr + offset outside [start, start + size) or wrapping u64. */
	if (offset >= 0) {
		uoff = (u64)offset;
		if (uoff > U64_MAX - phys_addr)
			return false;
		if (uoff >= blk->size - base_rel)
			return false;
		eff_rel = base_rel + uoff;
		eff_addr = phys_addr + uoff;
	} else {
		/* Avoid signed negation overflow on INT64_MIN. */
		uoff = (u64)(-(offset + 1)) + 1ULL;
		if (uoff > base_rel)
			return false;
		eff_rel = base_rel - uoff;
		eff_addr = phys_addr - uoff;
	}

	/* Check (phys_addr + offset - start) + data_size <= size and no u64 wrap. */
	if (data_size > blk->size - eff_rel)
		return false;
	if (data_size > 0ULL && data_size - 1ULL > U64_MAX - eff_addr)
		return false;

	return true;
}

bool npu40_cma_range_valid(const struct npu40_cma_block *blocks, size_t count,
			   u64 phys_addr, s64 offset, u64 data_size)
{
	size_t i;

	if (!blocks)
		return false;

	for (i = 0; i < count; i++) {
		if (npu40_cma_block_contains(&blocks[i], phys_addr,
					     offset, data_size))
			return true;
	}
	return false;
}

bool npu40_cma_find_exact(const struct npu40_cma_block *blocks, size_t count,
			  u64 phys_addr, size_t *index_out)
{
	size_t i;

	if (!blocks)
		return false;

	for (i = 0; i < count; i++) {
		if (blocks[i].start == phys_addr) {
			if (index_out)
				*index_out = i;
			return true;
		}
	}
	return false;
}

bool npu40_cma_remove_exact(struct npu40_cma_block *blocks, size_t *count,
			    u64 phys_addr)
{
	size_t idx = 0;
	size_t n;

	if (!blocks || !count)
		return false;

	n = *count;
	if (!npu40_cma_find_exact(blocks, n, phys_addr, &idx))
		return false;

	if (idx + 1U < n)
		blocks[idx] = blocks[n - 1U];
	*count = n - 1U;
	return true;
}

void npu40_sid_init(struct npu40_sid_alloc *alloc)
{
	if (!alloc)
		return;
	memset(alloc, 0, sizeof(*alloc));
}

int npu40_sid_alloc(struct npu40_sid_alloc *alloc, u16 *id_out)
{
	u32 step;
	u16 cand;

	if (!alloc || !id_out)
		return -EINVAL;
	if (alloc->count >= NPU40_SID_CAPACITY)
		return -ENOSPC;

	cand = alloc->next_id;
	for (step = 0; step < NPU40_SID_CAPACITY; step++) {
		if (!npu40_bm_test(alloc->active, (u32)cand)) {
			npu40_bm_set(alloc->active, (u32)cand);
			alloc->count++;
			alloc->next_id = (u16)(cand + 1U);
			*id_out = cand;
			return 0;
		}
		cand = (u16)(cand + 1U);
	}

	return -ENOSPC;
}

bool npu40_sid_free(struct npu40_sid_alloc *alloc, u16 id)
{
	u32 word = (u32)id / 64U;
	u64 mask = 1ULL << ((u32)id % 64U);

	if (!alloc)
		return false;
	if ((alloc->active[word] & mask) == 0ULL)
		return false;

	alloc->active[word] &= ~mask;
	if (alloc->count > 0U)
		alloc->count--;
	return true;
}

void npu40_minor_init(struct npu40_minor_alloc *alloc)
{
	if (!alloc)
		return;
	alloc->mask = 0U;
}

int npu40_minor_alloc(struct npu40_minor_alloc *alloc, int *minor_out)
{
	u32 i;

	if (!alloc || !minor_out)
		return -EINVAL;

	for (i = 0; i < NPU40_MAX_MINORS; i++) {
		u8 bit = (u8)(1U << i);

		if ((alloc->mask & bit) == 0U) {
			alloc->mask |= bit;
			*minor_out = (int)i;
			return 0;
		}
	}

	return -ENOSPC;
}

bool npu40_minor_free(struct npu40_minor_alloc *alloc, int minor)
{
	u8 bit;

	if (!alloc || minor < 0 || (u32)minor >= NPU40_MAX_MINORS)
		return false;

	bit = (u8)(1U << (u32)minor);
	if ((alloc->mask & bit) == 0U)
		return false;

	alloc->mask &= (u8)~bit;
	return true;
}

bool npu40_bm_test(const u64 *words, u32 bit)
{
	return (words[bit / 64U] & (1ULL << (bit % 64U))) != 0ULL;
}

void npu40_bm_set(u64 *words, u32 bit)
{
	words[bit / 64U] |= (1ULL << (bit % 64U));
}

void npu40_bm_load_le64(u64 *dst, const u8 *src, u32 nwords)
{
	u32 i;

	for (i = 0; i < nwords; i++) {
		const u8 *p = src + (size_t)i * 8U;
		u64 v = ((u64)p[0]) |
			((u64)p[1] << 8) |
			((u64)p[2] << 16) |
			((u64)p[3] << 24) |
			((u64)p[4] << 32) |
			((u64)p[5] << 40) |
			((u64)p[6] << 48) |
			((u64)p[7] << 56);

		dst[i] = v;
	}
}

void npu40_rd_state_init(struct npu40_rd_state *st, u64 chunk_len,
			 u32 body_bytes)
{
	if (!st)
		return;
	st->total_pkts = npu40_rd_pkt_count(chunk_len, body_bytes);
	st->body_bytes = body_bytes;
	st->chunk_len = chunk_len;
	st->received = 0U;
	st->numbered = false;
}

int npu40_rd_pkt_validate(struct npu40_rd_state *st, u64 *seen_bm,
			  u32 pkt_no, u32 pkt_count, u32 data_len,
			  u32 *idx_out, u64 *off_out, u32 *copy_len_out)
{
	u32 idx;
	u64 off;
	u64 remain;
	u32 expected;

	if (!st || !seen_bm || !idx_out || !off_out || !copy_len_out)
		return -EINVAL;
	if (st->received >= st->total_pkts)
		return -EIO;

	if (st->received == 0U)
		st->numbered = (pkt_count == st->total_pkts);

	if (st->numbered) {
		if (pkt_count != st->total_pkts)
			return -EIO;
		idx = pkt_no;
	} else {
		idx = st->received;
	}

	if (idx >= st->total_pkts)
		return -EIO;
	if (npu40_bm_test(seen_bm, idx))
		return -EIO;

	off = (u64)idx * (u64)st->body_bytes;
	remain = st->chunk_len - off;
	expected = remain < (u64)st->body_bytes ? (u32)remain : st->body_bytes;
	if (data_len < expected)
		return -EIO;

	npu40_bm_set(seen_bm, idx);
	st->received++;

	*idx_out = idx;
	*off_out = off;
	*copy_len_out = expected;
	return 0;
}
