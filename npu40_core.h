// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#ifndef _NPU40_CORE_H
#define _NPU40_CORE_H

#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/limits.h>
#include <linux/string.h>
#include <linux/types.h>
#else
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t s32;
typedef int64_t s64;

#ifndef S64_MAX
#define S64_MAX		INT64_MAX
#endif
#ifndef U64_MAX
#define U64_MAX		UINT64_MAX
#endif
#endif /* __KERNEL__ */

#define NPU40_PKT_HDR_SIZE		16U
#define NPU40_HS_FRAME_BYTES		512U
#define NPU40_SS_FRAME_BYTES		65536U
#define NPU40_MAX_CHUNK_BYTES		(4U * 1024U * 1024U)
#define NPU40_MAX_RD_BYTES		(1ULL << 34)
#define NPU40_WAIT_MARGIN_MS		500U
#define NPU40_STATUS_OK			0x0000BEEFU

#define NPU40_MAX_MINORS		8U
#define NPU40_SID_CAPACITY		65536U
#define NPU40_SID_WORDS			(NPU40_SID_CAPACITY / 64U)

/* Abstract link speed classes mapped from USB speed enum. */
enum npu40_link_speed {
	NPU40_SPEED_UNSUPPORTED = 0,
	NPU40_SPEED_HIGH = 1,
	NPU40_SPEED_SUPER = 2,
};

struct npu40_pkt_geom {
	u32 frame_bytes;
	u32 body_bytes;
	u32 max_wr_chunk;
};

struct npu40_cma_block {
	u64 start;
	u64 size;
};

struct npu40_sid_alloc {
	u64 active[NPU40_SID_WORDS];
	u16 next_id;
	u32 count;
};

struct npu40_minor_alloc {
	u8 mask;
};

struct npu40_rd_state {
	u32 total_pkts;
	u32 body_bytes;
	u64 chunk_len;
	u32 received;
	bool numbered;
};

int npu40_calc_geometry(enum npu40_link_speed speed,
			struct npu40_pkt_geom *geom);
u32 npu40_wr_pkt_count(u64 chunk_len, u32 body_bytes);
u32 npu40_rd_pkt_count(u64 chunk_len, u32 body_bytes);
u32 npu40_bitmap_words(u32 bit_count);
u32 npu40_wr_state_min_len(u32 pkt_count);

int npu40_decode_status(u32 raw_status);
u32 npu40_clamp_wait_timeout_ms(u64 timeout_ms);
u64 npu40_calc_tracked_cma_size(u64 req_size, u64 reply_size);
int npu40_validate_read_args(u64 data_size, s64 offset);
int npu40_validate_user_span(u64 user_ptr, u64 data_size);

bool npu40_cma_block_contains(const struct npu40_cma_block *blk,
			      u64 phys_addr, s64 offset, u64 data_size);
bool npu40_cma_range_valid(const struct npu40_cma_block *blocks, size_t count,
			   u64 phys_addr, s64 offset, u64 data_size);
bool npu40_cma_find_exact(const struct npu40_cma_block *blocks, size_t count,
			  u64 phys_addr, size_t *index_out);
bool npu40_cma_remove_exact(struct npu40_cma_block *blocks, size_t *count,
			    u64 phys_addr);

void npu40_sid_init(struct npu40_sid_alloc *alloc);
int npu40_sid_alloc(struct npu40_sid_alloc *alloc, u16 *id_out);
bool npu40_sid_free(struct npu40_sid_alloc *alloc, u16 id);

void npu40_minor_init(struct npu40_minor_alloc *alloc);
int npu40_minor_alloc(struct npu40_minor_alloc *alloc, int *minor_out);
bool npu40_minor_free(struct npu40_minor_alloc *alloc, int minor);

bool npu40_bm_test(const u64 *words, u32 bit);
void npu40_bm_set(u64 *words, u32 bit);
void npu40_bm_load_le64(u64 *dst, const u8 *src, u32 nwords);

void npu40_rd_state_init(struct npu40_rd_state *st, u64 chunk_len,
			 u32 body_bytes);
int npu40_rd_pkt_validate(struct npu40_rd_state *st, u64 *seen_bm,
			  u32 pkt_no, u32 pkt_count, u32 data_len,
			  u32 *idx_out, u64 *off_out, u32 *copy_len_out);

#endif /* _NPU40_CORE_H */
