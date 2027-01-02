// SPDX-License-Identifier: GPL-2.0-only OR Apache-2.0
// Copyright (c) 2026 Jiyong Youn (hletrd), Xylolabs Inc.

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "npu40_core.h"

static int g_failures;
static int g_checks;

#define EXPECT_TRUE(cond) do { \
	g_checks++; \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		g_failures++; \
	} \
} while (0)

#define EXPECT_EQ_U64(got, want) do { \
	uint64_t _g = (uint64_t)(got); \
	uint64_t _w = (uint64_t)(want); \
	g_checks++; \
	if (_g != _w) { \
		fprintf(stderr, "FAIL %s:%d: %s == %llu, want %llu\n", \
			__FILE__, __LINE__, #got, \
			(unsigned long long)_g, (unsigned long long)_w); \
		g_failures++; \
	} \
} while (0)

#define EXPECT_EQ_INT(got, want) do { \
	int _g = (int)(got); \
	int _w = (int)(want); \
	g_checks++; \
	if (_g != _w) { \
		fprintf(stderr, "FAIL %s:%d: %s == %d, want %d\n", \
			__FILE__, __LINE__, #got, _g, _w); \
		g_failures++; \
	} \
} while (0)

static void test_geometry_and_counts(void)
{
	struct npu40_pkt_geom g;

	EXPECT_EQ_INT(npu40_calc_geometry(NPU40_SPEED_UNSUPPORTED, &g), -ENODEV);
	EXPECT_EQ_INT(npu40_calc_geometry(NPU40_SPEED_HIGH, NULL), -EINVAL);

	/* USB 2.0 High-Speed geometry (3903 * 496 = 1,935,888 = 0x1D8A10). */
	EXPECT_EQ_INT(npu40_calc_geometry(NPU40_SPEED_HIGH, &g), 0);
	EXPECT_EQ_U64(g.frame_bytes, 512U);
	EXPECT_EQ_U64(g.body_bytes, 496U);
	EXPECT_EQ_U64(g.max_wr_chunk, 1935888U);
	EXPECT_EQ_U64(g.max_wr_chunk, 0x1D8A10U);
	EXPECT_EQ_U64(npu40_wr_pkt_count(g.max_wr_chunk, g.body_bytes), 3904U);
	EXPECT_EQ_U64(npu40_bitmap_words(3904U), 61U);
	EXPECT_EQ_U64(npu40_wr_state_min_len(3904U), 492U);
	EXPECT_TRUE(npu40_wr_state_min_len(3904U) <= g.body_bytes);

	/* USB 3.x SuperSpeed geometry. */
	EXPECT_EQ_INT(npu40_calc_geometry(NPU40_SPEED_SUPER, &g), 0);
	EXPECT_EQ_U64(g.frame_bytes, 65536U);
	EXPECT_EQ_U64(g.body_bytes, 65520U);
	EXPECT_EQ_U64(g.max_wr_chunk, 0x400000U);
	EXPECT_EQ_U64(npu40_wr_pkt_count(g.max_wr_chunk, g.body_bytes), 66U);
	EXPECT_EQ_U64(npu40_bitmap_words(66U), 2U);
	EXPECT_EQ_U64(npu40_wr_state_min_len(66U), 20U);

	/* Boundary packet counts. */
	EXPECT_EQ_U64(npu40_wr_pkt_count(0U, 496U), 1U);
	EXPECT_EQ_U64(npu40_wr_pkt_count(1U, 496U), 2U);
	EXPECT_EQ_U64(npu40_wr_pkt_count(496U, 496U), 2U);
	EXPECT_EQ_U64(npu40_wr_pkt_count(497U, 496U), 3U);

	EXPECT_EQ_U64(npu40_rd_pkt_count(0U, 496U), 0U);
	EXPECT_EQ_U64(npu40_rd_pkt_count(1U, 496U), 1U);
	EXPECT_EQ_U64(npu40_rd_pkt_count(496U, 496U), 1U);
	EXPECT_EQ_U64(npu40_rd_pkt_count(497U, 496U), 2U);
	EXPECT_EQ_U64(npu40_rd_pkt_count(0x400000U, 496U), 8457U);
	EXPECT_EQ_U64(npu40_rd_pkt_count(0x400000U, 65520U), 65U);
}

static void test_status_and_size_arithmetic(void)
{
	/* 4-byte status decoding. */
	EXPECT_EQ_INT(npu40_decode_status(0x0000BEEFU), 0);
	EXPECT_EQ_INT(npu40_decode_status(0xFFFFFFFFU), -EFAULT);
	EXPECT_EQ_INT(npu40_decode_status(0U), -EPROTO);
	EXPECT_EQ_INT(npu40_decode_status(1U), -EPROTO);
	EXPECT_EQ_INT(npu40_decode_status(0xDEADBEEFU), -EPROTO);

	/* WAIT_DONE timeout clamping. */
	EXPECT_EQ_U64(npu40_clamp_wait_timeout_ms(0ULL), 500U);
	EXPECT_EQ_U64(npu40_clamp_wait_timeout_ms(2000ULL), 2500U);
	EXPECT_EQ_U64(npu40_clamp_wait_timeout_ms((uint64_t)INT_MAX - 500ULL),
		      (uint64_t)INT_MAX);
	EXPECT_EQ_U64(npu40_clamp_wait_timeout_ms((uint64_t)INT_MAX - 499ULL),
		      (uint64_t)INT_MAX);
	EXPECT_EQ_U64(npu40_clamp_wait_timeout_ms(UINT64_MAX),
		      (uint64_t)INT_MAX);

	/* ALLOC_CMA tracked size rule: min(req, reply_or_req). */
	EXPECT_EQ_U64(npu40_calc_tracked_cma_size(4096ULL, 0ULL), 4096ULL);
	EXPECT_EQ_U64(npu40_calc_tracked_cma_size(4096ULL, 2048ULL), 2048ULL);
	EXPECT_EQ_U64(npu40_calc_tracked_cma_size(4096ULL, 4096ULL), 4096ULL);
	EXPECT_EQ_U64(npu40_calc_tracked_cma_size(4096ULL, 8192ULL), 4096ULL);

	/* READ_CMA size and signed overflow checks. */
	EXPECT_EQ_INT(npu40_validate_read_args(0ULL, 0), 0);
	EXPECT_EQ_INT(npu40_validate_read_args(1ULL << 34, 0), 0);
	EXPECT_EQ_INT(npu40_validate_read_args((1ULL << 34) + 1ULL, 0), -EINVAL);
	EXPECT_EQ_INT(npu40_validate_read_args(UINT64_MAX, 0), -EINVAL);
	EXPECT_EQ_INT(npu40_validate_read_args(100ULL, INT64_MAX - 100), 0);
	EXPECT_EQ_INT(npu40_validate_read_args(100ULL, INT64_MAX - 99), -EINVAL);
	EXPECT_EQ_INT(npu40_validate_read_args(4096ULL, -1024), 0);
	EXPECT_EQ_INT(npu40_validate_read_args(4096ULL, INT64_MIN), 0);

	/* User-pointer span validation. */
	EXPECT_EQ_INT(npu40_validate_user_span(0ULL, 0ULL), 0);
	EXPECT_EQ_INT(npu40_validate_user_span(0ULL, 1ULL), -EFAULT);
	EXPECT_EQ_INT(npu40_validate_user_span(0x1000ULL, 4096ULL), 0);
	EXPECT_EQ_INT(npu40_validate_user_span(UINT64_MAX - 10ULL, 10ULL), 0);
	EXPECT_EQ_INT(npu40_validate_user_span(UINT64_MAX - 10ULL, 11ULL), -EFAULT);
}

static void test_cma_range_and_table(void)
{
	struct npu40_cma_block blocks[3];
	size_t count = 2;
	size_t idx = 99;

	blocks[0].start = 0x10000000ULL;
	blocks[0].size = 0x10000ULL; /* [0x10000000, 0x10010000) */
	blocks[1].start = 0x20000000ULL;
	blocks[1].size = 0x4000ULL;  /* [0x20000000, 0x20004000) */

	/* Basic valid transfers. */
	EXPECT_TRUE(npu40_cma_range_valid(blocks, count, 0x10000000ULL, 0, 0x10000ULL));
	EXPECT_TRUE(npu40_cma_range_valid(blocks, count, 0x10000000ULL, 0x8000, 0x8000ULL));
	EXPECT_TRUE(npu40_cma_range_valid(blocks, count, 0x10000000ULL, 0, 0ULL));
	EXPECT_TRUE(npu40_cma_range_valid(blocks, count, 0x1000FFFFULL, 0, 1ULL));
	EXPECT_TRUE(npu40_cma_range_valid(blocks, count, 0x20001000ULL, 0x1000, 0x2000ULL));

	/* Legal negative offsets staying inside the block. */
	EXPECT_TRUE(npu40_cma_range_valid(blocks, count, 0x10008000ULL, -0x8000, 0x10000ULL));
	EXPECT_TRUE(npu40_cma_range_valid(blocks, count, 0x1000FFFFULL, -0xFFFF, 0x10000ULL));
	EXPECT_TRUE(npu40_cma_range_valid(blocks, count, 0x10000100ULL, -0x100, 0x100ULL));

	/* Out-of-bounds phys_addr, offsets, and lengths. */
	EXPECT_TRUE(!npu40_cma_range_valid(blocks, count, 0x0FFFFFFFULL, 1, 1ULL));
	EXPECT_TRUE(!npu40_cma_range_valid(blocks, count, 0x10010000ULL, 0, 0ULL));
	EXPECT_TRUE(!npu40_cma_range_valid(blocks, count, 0x10010000ULL, -1, 1ULL));
	EXPECT_TRUE(!npu40_cma_range_valid(blocks, count, 0x10000000ULL, 0x10000, 0ULL));
	EXPECT_TRUE(!npu40_cma_range_valid(blocks, count, 0x10000000ULL, 0, 0x10001ULL));
	EXPECT_TRUE(!npu40_cma_range_valid(blocks, count, 0x10000100ULL, -0x101, 1ULL));
	EXPECT_TRUE(!npu40_cma_range_valid(blocks, count, 0x10000100ULL, INT64_MIN, 1ULL));
	EXPECT_TRUE(!npu40_cma_range_valid(blocks, count, 0x10000100ULL, INT64_MAX, 1ULL));
	EXPECT_TRUE(!npu40_cma_range_valid(blocks, count, 0x10000000ULL, 0, UINT64_MAX));

	/* High-address boundary near UINT64_MAX (no u64 wrap). */
	blocks[2].start = UINT64_MAX - 0xFFFULL;
	blocks[2].size = 0x1000ULL;
	EXPECT_TRUE(npu40_cma_block_contains(&blocks[2], UINT64_MAX - 0xFFFULL, 0, 0x1000ULL));
	EXPECT_TRUE(npu40_cma_block_contains(&blocks[2], UINT64_MAX, -0xFFF, 0x1000ULL));
	EXPECT_TRUE(!npu40_cma_block_contains(&blocks[2], UINT64_MAX, 1, 0ULL));
	EXPECT_TRUE(!npu40_cma_block_contains(&blocks[2], UINT64_MAX, 0, 2ULL));

	/* Exact-start lookup and removal for FREE_CMA. */
	EXPECT_TRUE(npu40_cma_find_exact(blocks, count, 0x10000000ULL, &idx));
	EXPECT_EQ_U64(idx, 0U);
	EXPECT_TRUE(!npu40_cma_find_exact(blocks, count, 0x10000001ULL, NULL));
	EXPECT_TRUE(npu40_cma_remove_exact(blocks, &count, 0x10000000ULL));
	EXPECT_EQ_U64(count, 1U);
	EXPECT_TRUE(!npu40_cma_find_exact(blocks, count, 0x10000000ULL, NULL));
	EXPECT_TRUE(npu40_cma_find_exact(blocks, count, 0x20000000ULL, &idx));
	EXPECT_EQ_U64(idx, 0U);
	EXPECT_TRUE(!npu40_cma_remove_exact(blocks, &count, 0x10000000ULL));
}

static void test_sid_allocator(void)
{
	struct npu40_sid_alloc *alloc;
	uint16_t id = 0;
	uint32_t i;

	alloc = calloc(1, sizeof(*alloc));
	EXPECT_TRUE(alloc != NULL);
	if (!alloc)
		return;

	npu40_sid_init(alloc);

	/* Allocate all 65536 IDs cyclically from 0 to 65535. */
	for (i = 0; i < NPU40_SID_CAPACITY; i++) {
		EXPECT_EQ_INT(npu40_sid_alloc(alloc, &id), 0);
		EXPECT_EQ_U64(id, i);
	}
	/* Exhausted. */
	EXPECT_EQ_INT(npu40_sid_alloc(alloc, &id), -ENOSPC);

	/* Free IDs 17 and 42; next cyclic allocation wraps to 0 and skips to 17. */
	EXPECT_TRUE(npu40_sid_free(alloc, 17U));
	EXPECT_TRUE(!npu40_sid_free(alloc, 17U));
	EXPECT_TRUE(npu40_sid_free(alloc, 42U));

	EXPECT_EQ_INT(npu40_sid_alloc(alloc, &id), 0);
	EXPECT_EQ_U64(id, 17U);
	EXPECT_EQ_INT(npu40_sid_alloc(alloc, &id), 0);
	EXPECT_EQ_U64(id, 42U);
	EXPECT_EQ_INT(npu40_sid_alloc(alloc, &id), -ENOSPC);

	/* Free 0 and 65535; cursor is at 43 so it picks 65535 first, then wraps to 0. */
	EXPECT_TRUE(npu40_sid_free(alloc, 0U));
	EXPECT_TRUE(npu40_sid_free(alloc, 65535U));
	EXPECT_EQ_INT(npu40_sid_alloc(alloc, &id), 0);
	EXPECT_EQ_U64(id, 65535U);
	EXPECT_EQ_INT(npu40_sid_alloc(alloc, &id), 0);
	EXPECT_EQ_U64(id, 0U);

	free(alloc);
}

static void test_minor_allocator(void)
{
	struct npu40_minor_alloc alloc;
	int m = -1;
	int i;

	npu40_minor_init(&alloc);
	for (i = 0; i < (int)NPU40_MAX_MINORS; i++) {
		EXPECT_EQ_INT(npu40_minor_alloc(&alloc, &m), 0);
		EXPECT_EQ_INT(m, i);
	}
	EXPECT_EQ_INT(npu40_minor_alloc(&alloc, &m), -ENOSPC);

	EXPECT_TRUE(!npu40_minor_free(&alloc, -1));
	EXPECT_TRUE(!npu40_minor_free(&alloc, 8));
	EXPECT_TRUE(npu40_minor_free(&alloc, 3));
	EXPECT_TRUE(!npu40_minor_free(&alloc, 3));
	EXPECT_EQ_INT(npu40_minor_alloc(&alloc, &m), 0);
	EXPECT_EQ_INT(m, 3);
}

static void test_bitmap_and_read_validation(void)
{
	uint8_t raw_bm[16] = {
		0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, /* bits 0, 2, 63 */
		0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* bits 64, 65 */
	};
	uint64_t words[2] = { 0, 0 };
	struct npu40_rd_state st;
	uint64_t seen[1];
	uint32_t idx = 0;
	uint64_t off = 0;
	uint32_t copy_len = 0;

	npu40_bm_load_le64(words, raw_bm, 2U);
	EXPECT_TRUE(npu40_bm_test(words, 0U));
	EXPECT_TRUE(!npu40_bm_test(words, 1U));
	EXPECT_TRUE(npu40_bm_test(words, 2U));
	EXPECT_TRUE(npu40_bm_test(words, 63U));
	EXPECT_TRUE(npu40_bm_test(words, 64U));
	EXPECT_TRUE(npu40_bm_test(words, 65U));
	EXPECT_TRUE(!npu40_bm_test(words, 66U));

	/* Numbered out-of-order READ_CMA: 1000 bytes with body_bytes = 496 -> 3 pkts (496, 496, 8). */
	memset(seen, 0, sizeof(seen));
	npu40_rd_state_init(&st, 1000ULL, 496U);
	EXPECT_EQ_U64(st.total_pkts, 3U);

	/* Packet 2 arrives first (partial last packet, 8 bytes). */
	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 2U, 3U, 8U,
					    &idx, &off, &copy_len), 0);
	EXPECT_TRUE(st.numbered);
	EXPECT_EQ_U64(idx, 2U);
	EXPECT_EQ_U64(off, 992U);
	EXPECT_EQ_U64(copy_len, 8U);

	/* Duplicate idx 2 rejected. */
	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 2U, 3U, 8U,
					    &idx, &off, &copy_len), -EIO);
	/* Mismatched pkt_count rejected. */
	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 0U, 2U, 496U,
					    &idx, &off, &copy_len), -EIO);
	/* Out-of-range idx rejected. */
	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 3U, 3U, 496U,
					    &idx, &off, &copy_len), -EIO);
	/* Short data_len rejected. */
	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 0U, 3U, 495U,
					    &idx, &off, &copy_len), -EIO);

	/* Remaining packets 0 and 1 succeed. */
	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 1U, 3U, 496U,
					    &idx, &off, &copy_len), 0);
	EXPECT_EQ_U64(idx, 1U);
	EXPECT_EQ_U64(off, 496U);
	EXPECT_EQ_U64(copy_len, 496U);

	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 0U, 3U, 496U,
					    &idx, &off, &copy_len), 0);
	EXPECT_EQ_U64(idx, 0U);
	EXPECT_EQ_U64(off, 0U);
	EXPECT_EQ_U64(copy_len, 496U);

	/* Extra packet after completion rejected. */
	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 0U, 3U, 496U,
					    &idx, &off, &copy_len), -EIO);

	/* Unnumbered sequential mode (pkt_count == 0 != total_pkts). */
	memset(seen, 0, sizeof(seen));
	npu40_rd_state_init(&st, 1000ULL, 496U);
	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 99U, 0U, 496U,
					    &idx, &off, &copy_len), 0);
	EXPECT_TRUE(!st.numbered);
	EXPECT_EQ_U64(idx, 0U);
	EXPECT_EQ_U64(off, 0U);
	EXPECT_EQ_U64(copy_len, 496U);

	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 99U, 0U, 496U,
					    &idx, &off, &copy_len), 0);
	EXPECT_EQ_U64(idx, 1U);
	EXPECT_EQ_U64(off, 496U);
	EXPECT_EQ_U64(copy_len, 496U);

	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 99U, 0U, 7U,
					    &idx, &off, &copy_len), -EIO);
	EXPECT_EQ_INT(npu40_rd_pkt_validate(&st, seen, 99U, 0U, 8U,
					    &idx, &off, &copy_len), 0);
	EXPECT_EQ_U64(idx, 2U);
	EXPECT_EQ_U64(off, 992U);
	EXPECT_EQ_U64(copy_len, 8U);
}

int main(void)
{
	test_geometry_and_counts();
	test_status_and_size_arithmetic();
	test_cma_range_and_table();
	test_sid_allocator();
	test_minor_allocator();
	test_bitmap_and_read_validation();

	if (g_failures != 0) {
		fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
		return EXIT_FAILURE;
	}

	printf("All %d checks passed.\n", g_checks);
	return EXIT_SUCCESS;
}
