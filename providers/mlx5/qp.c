/*
 * Copyright (c) 2012 Mellanox Technologies, Inc.  All rights reserved.
 *
 * This software is available to you under a choice of one of two
 * licenses.  You may choose to be licensed under the terms of the GNU
 * General Public License (GPL) Version 2, available from the file
 * COPYING in the main directory of this source tree, or the
 * OpenIB.org BSD license below:
 *
 *     Redistribution and use in source and binary forms, with or
 *     without modification, are permitted provided that the following
 *     conditions are met:
 *
 *      - Redistributions of source code must retain the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer.
 *
 *      - Redistributions in binary form must reproduce the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer in the documentation and/or other materials
 *        provided with the distribution.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include <config.h>

#include <stdlib.h>
#include <pthread.h>
#include <sched.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <util/mmio.h>
#include <util/compiler.h>

#include "mlx5.h"
#include "mlx5-abi.h"
#include "mlx5_ifc.h"
#include "mlx5_trace.h"
#include "wqe.h"

#define MLX5_ATOMIC_SIZE 8

#define SRM_BACKOFF_SPIN_RETRIES 8
#define SRM_BACKOFF_YIELD_RETRIES 0
#define SRM_BACKOFF_BASE_NS 500ULL
#define SRM_BACKOFF_MAX_NS 1000ULL
#define SRM_RESERVE_MAX_WAIT_NS 5000000000ULL
#define MLX5_SRM_DIRECT_DB_STATS_FLUSH_WINDOW (1ULL << 20)

/* The shared SQ reserves exactly one 64-byte basic block per accepted WR.
 * Validate all layout failures before taking that reservation: an abandoned
 * reservation would leave a permanent publication gap for other producers.
 * Zero-length SGEs do not emit data segments in the existing WQE builder. */
static int mlx5_srm_adaptive_validate_wr(const struct ibv_send_wr *wr,
					int max_sge)
{
	unsigned int data_segments = 0, max_data_segments;
	int i;

	if (wr->num_sge < 0 || (wr->num_sge && !wr->sg_list))
		return EINVAL;
	/* Preserve the existing verbs capability check even when zero-length
	 * SGEs reduce the eventual physical WQE size. */
	if (wr->num_sge > max_sge)
		return ENOMEM;
	if (wr->send_flags & IBV_SEND_INLINE)
		return EOPNOTSUPP;
	switch (wr->opcode) {
	case IBV_WR_SEND:
	case IBV_WR_SEND_WITH_IMM:
		/* ctrl + XRC + at most two data segments. */
		max_data_segments = 2;
		break;
	case IBV_WR_RDMA_WRITE:
	case IBV_WR_RDMA_WRITE_WITH_IMM:
	case IBV_WR_RDMA_READ:
		/* ctrl + XRC + remote address + one data segment. */
		max_data_segments = 1;
		break;
	default:
		return EOPNOTSUPP;
	}
	/* The normal one-SGE RDMA/two-SGE SEND path needs no additional
	 * payload-array access. Only oversized logical lists need compaction
	 * accounting for zero-length elements. */
	if ((unsigned int)wr->num_sge <= max_data_segments)
		return 0;
	for (i = 0; i < wr->num_sge; ++i)
		if (wr->sg_list[i].length && ++data_segments > max_data_segments)
			return EOPNOTSUPP;
	return 0;
}

/* Jump consistent hashing preserves most routes when a candidate changes,
 * including non-power-of-two counts used by refinement probes. */
static uint32_t mlx5_srm_adaptive_target(uint32_t user_id, uint32_t seed,
				       uint32_t count)
{
	uint64_t key = ((uint64_t)seed << 32) | user_id;
	uint64_t next = 0;
	uint32_t bucket = 0;

	/* SplitMix finalizer avoids correlations in consecutive logical IDs. */
	key += 0x9e3779b97f4a7c15ULL;
	key = (key ^ (key >> 30)) * 0xbf58476d1ce4e5b9ULL;
	key = (key ^ (key >> 27)) * 0x94d049bb133111ebULL;
	key ^= key >> 31;
	while (next < count) {
		bucket = next;
		key = key * 2862933555777941757ULL + 1;
		next = ((uint64_t)(bucket + 1) << 31) / ((key >> 33) + 1);
	}
	return bucket;
}

/* Called under the logical SQ lock, before changing the route or reserving
 * anything on the target. EINPROGRESS is internal: the caller drops the lock
 * and backs off. Completion is a hardware watermark, not the doorbell tail
 * or an application CQ poll. Keep the same wrap/error rules as the DB gate. */
static int mlx5_srm_adaptive_predecessor_ready(struct mlx5_qp *qp,
	struct mlx5_srm_mapping_bundle *mapping)
{
	struct mlx5_sq_ctrl_page *source;
	uint64_t ticket, cons, error;

	if (!qp->srm_adaptive_has_last ||
	    qp->srm_adaptive_last_lane == mapping->slot_idx)
		return 0;
	if (!mapping->adaptive_ctrl_base ||
	    qp->srm_adaptive_last_lane >= mapping->adaptive_lane_count)
		return EPROTO;
	source = &mapping->adaptive_ctrl_base[qp->srm_adaptive_last_lane];
	if (__atomic_load_n(&source->adaptive_peer_id, __ATOMIC_ACQUIRE) !=
	    mapping->adaptive_peer_id)
		return EPROTO;
	ticket = qp->srm_adaptive_last;
	cons = __atomic_load_n(&source->cons_idx, __ATOMIC_ACQUIRE);
	if (__atomic_load_n(&source->adaptive_gate_error, __ATOMIC_ACQUIRE)) {
		error = __atomic_load_n(&source->adaptive_gate_error_idx,
					__ATOMIC_RELAXED);
		if ((int64_t)(ticket - error) >= 0)
			return (int64_t)(cons - (error - 1)) < 0 ? EINPROGRESS : EIO;
	}
	/* Error metadata is published before the release completion cursor. */
	error = __atomic_load_n(&source->completion_error_idx, __ATOMIC_RELAXED);
	if (error != UINT64_MAX && (int64_t)(ticket - error) >= 0)
		return (int64_t)(cons - ticket) < 0 ? EINPROGRESS : EIO;
	return (int64_t)(cons - ticket) < 0 ? EINPROGRESS : 0;
}

/* SQ lock serializes data and ACK. A changed route is committed only after
 * the last accepted WQE on the old lane has completed. Waiting never reserves
 * a target slot, so it cannot create a gated head for unrelated logical QPs. */
static int mlx5_srm_adaptive_route(struct mlx5_qp *qp)
{
	struct mlx5_context *ctx = to_mctx(qp->ibv_qp->context);
	struct mlx5_srm_peer_catalog *peer = qp->srm_peer;
	struct mlx5_sq_ctrl_page *base = ctx->srm_ctrl_map;
	struct mlx5_sq_ctrl_page *control = peer ? &base[peer->master_slot] : NULL;
	struct mlx5_srm_mapping_bundle *mapping;
	uint32_t epoch, count, seed, target;
	int err;

	if (!qp->srm_adaptive)
		return 0;
	if (!peer || !control)
		return EPROTO;
	if (__atomic_load_n(&qp->sq_ctrl->adaptive_gate_error, __ATOMIC_ACQUIRE))
		return EIO;
	epoch = __atomic_load_n(&control->adaptive_epoch, __ATOMIC_ACQUIRE);
	if (epoch & 1)
		return EAGAIN;
	if (epoch == qp->srm_adaptive_epoch)
		return 0;
	count = __atomic_load_n(&control->adaptive_count, __ATOMIC_RELAXED);
	seed = __atomic_load_n(&control->adaptive_seed, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
	if (__atomic_load_n(&control->adaptive_epoch, __ATOMIC_ACQUIRE) != epoch)
		return EAGAIN;
	if (!count || count > MLX5_SRM_ADAPTIVE_MAX_LANES)
		return EPROTO;
	/* Keep the sequential initial home whenever it is active. Only users
	 * displaced by shrink use consistent hashing. Later shrinks preserve
	 * every still-valid route; expansion restores homes and incrementally
	 * spreads overflow. No first-post random remap and no cross-peer route. */
	target = qp->srm_adaptive_home < count ? qp->srm_adaptive_home :
		mlx5_srm_adaptive_target(qp->usr_rc_cnt, seed, count);
	mapping = mlx5_srm_catalog_lane(peer, target);
	if (!mapping)
		return EAGAIN;
	if (__atomic_load_n(&base[mapping->slot_idx].adaptive_gate_error,
			    __ATOMIC_ACQUIRE))
		return EIO;
	err = mlx5_srm_adaptive_predecessor_ready(qp, mapping);
	if (err)
		return err;
	if (mapping != qp->srm_mapping) {
		/* Candidate geometry was checked equal before its publication. No
		 * metadata rings or logical application completion state are reset. */
		qp->srm_mapping = mapping;
		qp->srm_kernel_qpn = mapping->kernel_qpn;
		qp->sq_ctrl_slot_idx = mapping->slot_idx;
		qp->sq_ctrl = &((struct mlx5_sq_ctrl_page *)ctx->srm_ctrl_map)
			[mapping->slot_idx];
		qp->sq_mmap_buf = mapping->sq_map;
		qp->sq_mmap_len = mapping->sq_map_len;
		qp->sq_start = mapping->sq_map;
		qp->sq.qend = mapping->sq_map +
			((size_t)qp->sq.wqe_cnt << qp->sq.wqe_shift);
		qp->sq_publish_token = mapping->publish_map;
		qp->sq_publish_depth = mapping->publish_depth;
	}
	qp->srm_adaptive_epoch = epoch;
	return 0;
}

/* Called only after a complete WQE is constructed, before its token release.
 * Route admission has already drained the old ticket. Retain the immutable
 * dependency as a DB-side safety check and for error propagation. Subsequent
 * WRs already follow the first WR in that physical SQ's FIFO. */
static inline void mlx5_srm_adaptive_publish(struct mlx5_qp *qp,
	uint64_t *publish, uint32_t depth, uint64_t slot, uint64_t bytes)
{
	uint32_t index = slot & (depth - 1);
	uint64_t lane = 0;

	if (qp->srm_adaptive_has_last &&
	    qp->srm_adaptive_last_lane != qp->sq_ctrl_slot_idx) {
		lane = (uint64_t)qp->srm_adaptive_last_lane + 1;
		publish[(size_t)depth * 2 + index] = qp->srm_adaptive_last;
	}
	publish[(size_t)depth * 3 + index] = lane;
	publish[(size_t)depth + index] = bytes;
	qp->srm_adaptive_last = slot + 1;
	qp->srm_adaptive_last_lane = qp->sq_ctrl_slot_idx;
	qp->srm_adaptive_has_last = 1;
}

/* db_owner is held and the token was acquired. Match the kernel gate exactly:
 * 1=ready, 0=wait, -EIO=failed never-DB suffix. Earlier ready WQEs can still DB.
 * All dependencies point to older reservations, so cross-swaps stay acyclic. */
static inline int mlx5_srm_adaptive_gate(
	struct mlx5_srm_mapping_bundle *mapping, struct mlx5_sq_ctrl_page *ctrl,
	uint64_t *publish, uint32_t depth, uint64_t slot)
{
	struct mlx5_sq_ctrl_page *source;
	uint32_t index = slot & (depth - 1);
	uint64_t lane, ticket, cons, error;

	if (__atomic_load_n(&ctrl->adaptive_gate_error, __ATOMIC_ACQUIRE) &&
	    (int64_t)((slot + 1) - __atomic_load_n(
		&ctrl->adaptive_gate_error_idx, __ATOMIC_RELAXED)) >= 0)
		return -EIO;
	lane = publish[(size_t)depth * 3 + index];
	if (!lane)
		return 1;
	if (lane > mapping->adaptive_lane_count || !mapping->adaptive_ctrl_base)
		goto failed;
	source = &mapping->adaptive_ctrl_base[lane - 1];
	if (__atomic_load_n(&source->adaptive_peer_id, __ATOMIC_ACQUIRE) !=
	    mapping->adaptive_peer_id)
		goto failed;
	ticket = publish[(size_t)depth * 2 + index];
	cons = __atomic_load_n(&source->cons_idx, __ATOMIC_ACQUIRE);
	/* Local flush of a new signaled WR may also release buffers of older
	 * unsignaled WRs. Never propagate an error before their DMA has ended.
	 * A locally failed source suffix needs only its hardware prefix drained;
	 * an actually doorbelled source WR needs its own completion/flush. */
	if (__atomic_load_n(&source->adaptive_gate_error, __ATOMIC_ACQUIRE)) {
		error = __atomic_load_n(&source->adaptive_gate_error_idx,
					__ATOMIC_RELAXED);
		if ((int64_t)(ticket - error) >= 0) {
			if ((int64_t)(cons - (error - 1)) < 0)
				goto pending;
			goto failed;
		}
	}
	/* Check CQ errors after acquiring cons, including concurrent publication. */
	error = __atomic_load_n(&source->completion_error_idx, __ATOMIC_RELAXED);
	if (error != UINT64_MAX && (int64_t)(ticket - error) >= 0) {
		if ((int64_t)(cons - ticket) < 0)
			goto pending;
		goto failed;
	}
	if ((int64_t)(cons - ticket) >= 0)
		return 1;
pending:
	__atomic_fetch_add(&ctrl->adaptive_gate_wait_seq, 1, __ATOMIC_RELAXED);
	return 0;

failed:
	if (!__atomic_load_n(&ctrl->adaptive_gate_error, __ATOMIC_RELAXED) ||
	    (int64_t)((slot + 1) - __atomic_load_n(
		&ctrl->adaptive_gate_error_idx, __ATOMIC_RELAXED)) < 0) {
		__atomic_store_n(&ctrl->adaptive_gate_error_idx, slot + 1,
				 __ATOMIC_RELAXED);
		__atomic_store_n(&ctrl->adaptive_gate_error, 1, __ATOMIC_RELEASE);
	}
	return -EIO;
}

static int srm_wqe_debug_printed;

static const uint32_t mlx5_ib_opcode[] = {
	[IBV_WR_SEND]			= MLX5_OPCODE_SEND,
	[IBV_WR_SEND_WITH_INV]		= MLX5_OPCODE_SEND_INVAL,
	[IBV_WR_SEND_WITH_IMM]		= MLX5_OPCODE_SEND_IMM,
	[IBV_WR_RDMA_WRITE]		= MLX5_OPCODE_RDMA_WRITE,
	[IBV_WR_RDMA_WRITE_WITH_IMM]	= MLX5_OPCODE_RDMA_WRITE_IMM,
	[IBV_WR_RDMA_READ]		= MLX5_OPCODE_RDMA_READ,
	[IBV_WR_ATOMIC_CMP_AND_SWP]	= MLX5_OPCODE_ATOMIC_CS,
	[IBV_WR_ATOMIC_FETCH_AND_ADD]	= MLX5_OPCODE_ATOMIC_FA,
	[IBV_WR_BIND_MW]		= MLX5_OPCODE_UMR,
	[IBV_WR_LOCAL_INV]		= MLX5_OPCODE_UMR,
	[IBV_WR_TSO]			= MLX5_OPCODE_TSO,
	[IBV_WR_DRIVER1]		= MLX5_OPCODE_UMR,
};
static inline uint64_t rdtsc() {
  unsigned int lo, hi;
  __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
  return ((uint64_t)hi << 32) | lo;
}

#if MLX5_RC_POST_SEND_STATS
struct mlx5_rc_post_stats {
	uint64_t calls;
	uint64_t wrs;
	uint64_t post_to_enqueue_cycles;
	uint64_t enqueue_to_db_cycles;
};

static __thread struct mlx5_rc_post_stats rc_post_stats;

/* Reuse the existing TSC reader. Compiler barriers keep descriptor accesses
 * on their intended side of the timing boundaries without adding a new
 * device/store fence to the posting path. Like the existing SRM statistics,
 * these are raw TSC deltas, including measurement overhead.
 */
static inline uint64_t mlx5_rc_post_stats_cycles(void)
{
	uint64_t cycles;

	__asm__ __volatile__("" ::: "memory");
	cycles = rdtsc();
	__asm__ __volatile__("" ::: "memory");
	return cycles;
}

/* Called after the SQ lock is released and after the final timestamp, so
 * reporting is outside both measured phases and never holds a QP lock.
 */
static void mlx5_rc_post_stats_record(uint64_t start, uint64_t queued,
				     uint64_t db_done, unsigned int wrs)
{
	struct mlx5_rc_post_stats *stats = &rc_post_stats;

	stats->calls++;
	stats->wrs += wrs;
	stats->post_to_enqueue_cycles += queued - start;
	stats->enqueue_to_db_cycles += db_done - queued;
	if (stats->calls < MLX5_RC_POST_SEND_STATS_REPORT_CALLS)
		return;

	fprintf(stderr,
		"RC_POST_SEND_STATS pid=%ld thread=%lu calls=%llu wrs=%llu "
		"post_to_enqueue_avg_cycles=%.2f enqueue_to_db_avg_cycles=%.2f "
		"post_to_enqueue_per_wr_cycles=%.2f enqueue_to_db_per_wr_cycles=%.2f\n",
		(long)getpid(), (unsigned long)pthread_self(),
		(unsigned long long)stats->calls,
		(unsigned long long)stats->wrs,
		(double)stats->post_to_enqueue_cycles / stats->calls,
		(double)stats->enqueue_to_db_cycles / stats->calls,
		(double)stats->post_to_enqueue_cycles / stats->wrs,
		(double)stats->enqueue_to_db_cycles / stats->wrs);
	memset(stats, 0, sizeof(*stats));
}
#endif

static inline uint64_t srm_monotonic_ns(void);

struct srm_reserve_stats {
	uint64_t calls;
	uint64_t cycles;
	uint64_t waited;
	uint64_t retries;
	uint64_t timeouts;
	uint64_t max_occupancy;
	uint64_t phase_calls;
	uint64_t total_cycles;
	uint64_t pre_reserve_cycles;
	uint64_t lock_cycles;
	uint64_t post_reserve_cycles;
	uint64_t build_cycles;
	uint64_t publish_cycles;
	uint64_t ready_token_cycles;
	uint64_t ready_store_cycles;
	uint64_t post_publish_cycles;
	uint64_t cleanup_cycles;
	uint64_t unlock_cycles;
	uint64_t last_report_ns;
};

struct srm_direct_db_stats {
	struct mlx5_sq_ctrl_page *sink;
	uint64_t attempts;
	uint64_t not_head;
	uint64_t owner_busy;
	uint64_t owner_acquired;
	uint64_t no_pending;
	uint64_t scan_calls;
	uint64_t scan_ready_wqes;
	uint64_t no_ready;
	uint64_t credit_stalls;
	uint64_t partial_credit;
	uint64_t db_calls;
	uint64_t db_wqes;
	uint64_t db_max;
};

static pthread_once_t srm_stats_once = PTHREAD_ONCE_INIT;
static int srm_stats_enabled;
static __thread struct srm_reserve_stats srm_reserve_stats;
static __thread struct srm_direct_db_stats srm_direct_db_stats;

static void srm_stats_init(void)
{
	const char *value = getenv("MLX5_SRM_STATS");

	srm_stats_enabled = value && atoi(value) != 0;
}

static void srm_flush_direct_db_stats(struct srm_direct_db_stats *stats)
{
	struct mlx5_sq_ctrl_page *sink = stats->sink;
	uint32_t maximum;
	uint32_t observed;

	if (!sink || !stats->attempts)
		return;

#define SRM_DIRECT_STATS_ADD(member) \
	__atomic_fetch_add(&sink->direct_stats_##member, \
			   (uint32_t)stats->member, __ATOMIC_RELAXED)
	SRM_DIRECT_STATS_ADD(attempts);
	SRM_DIRECT_STATS_ADD(not_head);
	SRM_DIRECT_STATS_ADD(owner_busy);
	SRM_DIRECT_STATS_ADD(owner_acquired);
	SRM_DIRECT_STATS_ADD(no_pending);
	SRM_DIRECT_STATS_ADD(scan_calls);
	SRM_DIRECT_STATS_ADD(scan_ready_wqes);
	SRM_DIRECT_STATS_ADD(no_ready);
	SRM_DIRECT_STATS_ADD(credit_stalls);
	SRM_DIRECT_STATS_ADD(partial_credit);
	SRM_DIRECT_STATS_ADD(db_calls);
	SRM_DIRECT_STATS_ADD(db_wqes);
#undef SRM_DIRECT_STATS_ADD

	maximum = (uint32_t)stats->db_max;
	observed = __atomic_load_n(&sink->direct_stats_db_max,
				   __ATOMIC_RELAXED);
	while (maximum > observed &&
	       !__atomic_compare_exchange_n(&sink->direct_stats_db_max,
					    &observed, maximum, false,
					    __ATOMIC_RELAXED,
					    __ATOMIC_RELAXED))
		;

	memset(stats, 0, sizeof(*stats));
	stats->sink = sink;
}

static inline int srm_direct_db_stats_begin(
	struct mlx5_srm_mapping_bundle *mapping,
	struct mlx5_sq_ctrl_page *ctrl_page,
	struct srm_direct_db_stats *stats)
{
	struct mlx5_sq_ctrl_page *sink = mapping->farm_credit_ctrl;
	uint32_t flags = __atomic_load_n(&ctrl_page->flags,
					 __ATOMIC_RELAXED);

	if (!(flags & MLX5_SRM_CTRL_F_DIRECT_DB_STATS)) {
		if (unlikely(stats->sink || stats->attempts))
			memset(stats, 0, sizeof(*stats));
		return 0;
	}

	if (unlikely(stats->sink != sink)) {
		memset(stats, 0, sizeof(*stats));
		stats->sink = sink;
	}
	if (unlikely(stats->attempts ==
		     MLX5_SRM_DIRECT_DB_STATS_FLUSH_WINDOW))
		srm_flush_direct_db_stats(stats);
	stats->attempts++;
	return 1;
}

static inline int srm_stats_is_enabled(void)
{
	pthread_once(&srm_stats_once, srm_stats_init);
	return srm_stats_enabled;
}

static void srm_maybe_report_reserve_stats(void)
{
	struct srm_reserve_stats *stats = &srm_reserve_stats;
	uint64_t now_ns;
	uint64_t accounted_cycles;
	uint64_t unaccounted_cycles;

	if ((stats->calls & 0xffff) != 0)
		return;

	now_ns = srm_monotonic_ns();
	if (!stats->last_report_ns) {
		stats->last_report_ns = now_ns;
		return;
	}
	if (now_ns - stats->last_report_ns < 1000000000ULL)
		return;

	accounted_cycles = stats->cycles +
			   stats->pre_reserve_cycles +
			   stats->lock_cycles +
			   stats->post_reserve_cycles +
			   stats->build_cycles +
			   stats->publish_cycles +
			   stats->post_publish_cycles +
			   stats->cleanup_cycles +
			   stats->unlock_cycles;
	unaccounted_cycles = stats->total_cycles > accounted_cycles
				 ? stats->total_cycles - accounted_cycles
				 : 0;

	fprintf(stderr,
		"SRM_RDMA_STATS thread=%lu reserve_calls=%llu "
		"reserve_avg_cycles=%.2f waited_pct=%.2f retries=%llu "
		"timeouts=%llu max_occupancy=%llu phase_calls=%llu "
		"total_avg_cycles=%.2f pre_reserve_avg_cycles=%.2f "
		"lock_avg_cycles=%.2f post_reserve_avg_cycles=%.2f "
		"build_avg_cycles=%.2f publish_avg_cycles=%.2f "
		"ready_token_avg_cycles=%.2f ready_store_avg_cycles=%.2f "
		"post_publish_avg_cycles=%.2f cleanup_avg_cycles=%.2f "
		"unlock_avg_cycles=%.2f unaccounted_avg_cycles=%.2f\n",
		(unsigned long)pthread_self(),
		(unsigned long long)stats->calls,
		stats->calls ? (double)stats->cycles / stats->calls : 0.0,
		stats->calls ? 100.0 * (double)stats->waited / stats->calls : 0.0,
		(unsigned long long)stats->retries,
		(unsigned long long)stats->timeouts,
		(unsigned long long)stats->max_occupancy,
		(unsigned long long)stats->phase_calls,
		stats->phase_calls
			? (double)stats->total_cycles / stats->phase_calls : 0.0,
		stats->phase_calls
			? (double)stats->pre_reserve_cycles / stats->phase_calls : 0.0,
		stats->phase_calls
			? (double)stats->lock_cycles / stats->phase_calls : 0.0,
		stats->phase_calls
			? (double)stats->post_reserve_cycles / stats->phase_calls : 0.0,
		stats->phase_calls
			? (double)stats->build_cycles / stats->phase_calls : 0.0,
		stats->phase_calls
			? (double)stats->publish_cycles / stats->phase_calls : 0.0,
		stats->phase_calls
			? (double)stats->ready_token_cycles / stats->phase_calls : 0.0,
		stats->phase_calls
			? (double)stats->ready_store_cycles / stats->phase_calls : 0.0,
		stats->phase_calls
			? (double)stats->post_publish_cycles / stats->phase_calls : 0.0,
		stats->phase_calls
			? (double)stats->cleanup_cycles / stats->phase_calls : 0.0,
		stats->phase_calls
			? (double)stats->unlock_cycles / stats->phase_calls : 0.0,
		stats->phase_calls
			? (double)unaccounted_cycles / stats->phase_calls
			: 0.0);

	memset(stats, 0, sizeof(*stats));
	stats->last_report_ns = now_ns;
}
static void *get_recv_wqe(struct mlx5_qp *qp, int n)
{
	return qp->buf.buf + qp->rq.offset + (n << qp->rq.wqe_shift);
}

static void *get_wq_recv_wqe(struct mlx5_rwq *rwq, int n)
{
	return rwq->pbuff  + (n << rwq->rq.wqe_shift);
}

static int copy_to_scat(struct mlx5_wqe_data_seg *scat, void *buf, int *size,
			 int max, struct mlx5_context *ctx)
{
	int copy;
	int i;

	if (unlikely(!(*size)))
		return IBV_WC_SUCCESS;

	for (i = 0; i < max; ++i) {
		copy = min_t(long, *size, be32toh(scat->byte_count));

		/* When NULL MR is used can't copy to target,
		 * expected to be NULL.
		 */
		if (likely(scat->lkey != ctx->dump_fill_mkey_be))
			memcpy((void *)(unsigned long)be64toh(scat->addr),
			       buf, copy);

		*size -= copy;
		if (*size == 0)
			return IBV_WC_SUCCESS;

		buf += copy;
		++scat;
	}
	return IBV_WC_LOC_LEN_ERR;
}

int mlx5_copy_to_recv_wqe(struct mlx5_qp *qp, int idx, void *buf, int size)
{
	struct mlx5_context *ctx = to_mctx(qp->ibv_qp->pd->context);

	struct mlx5_wqe_data_seg *scat;
	int max = 1 << (qp->rq.wqe_shift - 4);

	scat = get_recv_wqe(qp, idx);
	if (unlikely(qp->wq_sig))
		++scat;

	return copy_to_scat(scat, buf, &size, max, ctx);
}

static inline void *mlx5_get_send_wqe_from(void *sq_start, struct mlx5_wq *wq,
					   int n)
{
	return sq_start + (n << wq->wqe_shift);
}

int mlx5_copy_to_send_wqe_from(struct mlx5_qp *qp, struct mlx5_wq *wq,
			       void *sq_start, int idx, void *buf, int size)
{
	struct mlx5_context *ctx = to_mctx(qp->ibv_qp->pd->context);
	struct mlx5_wqe_ctrl_seg *ctrl;
	struct mlx5_wqe_data_seg *scat;
	void *p;
	int max;

	idx &= (wq->wqe_cnt - 1);
	ctrl = mlx5_get_send_wqe_from(sq_start, wq, idx);
	if (qp->ibv_qp->qp_type != IBV_QPT_RC) {
		mlx5_err(ctx->dbg_fp, "scatter to CQE is supported only for RC QPs\n");
		return IBV_WC_GENERAL_ERR;
	}
	p = ctrl + 1;

	switch (be32toh(ctrl->opmod_idx_opcode) & 0xff) {
	case MLX5_OPCODE_RDMA_READ:
		p = p + sizeof(struct mlx5_wqe_raddr_seg);
		break;

	case MLX5_OPCODE_ATOMIC_CS:
	case MLX5_OPCODE_ATOMIC_FA:
		p = p + sizeof(struct mlx5_wqe_raddr_seg) +
			sizeof(struct mlx5_wqe_atomic_seg);
		break;

	default:
		mlx5_err(ctx->dbg_fp, "scatter to CQE for opcode %d\n",
			be32toh(ctrl->opmod_idx_opcode) & 0xff);
		return IBV_WC_REM_INV_REQ_ERR;
	}

	scat = p;
	max = (be32toh(ctrl->qpn_ds) & 0x3F) - (((void *)scat - (void *)ctrl) >> 4);
	if (unlikely((void *)(scat + max) > wq->qend)) {
		int tmp = ((void *)wq->qend - (void *)scat) >> 4;
		int orig_size = size;

		if (copy_to_scat(scat, buf, &size, tmp, ctx) == IBV_WC_SUCCESS)
			return IBV_WC_SUCCESS;
		max = max - tmp;
		buf += orig_size - size;
		scat = mlx5_get_send_wqe_from(sq_start, wq, 0);
	}

	return copy_to_scat(scat, buf, &size, max, ctx);
}

int mlx5_copy_to_send_wqe(struct mlx5_qp *qp, int idx, void *buf, int size)
{
	return mlx5_copy_to_send_wqe_from(qp, &qp->sq, qp->sq_start, idx, buf,
					  size);
}

void *mlx5_get_send_wqe(struct mlx5_qp *qp, int n)
{
	return qp->sq_start + (n << MLX5_SEND_WQE_SHIFT);
}

struct srm_qp_entry* mlx5_get_srm_qp_entry(struct mlx5_qp *qp, int n){
	return qp->sq_start + (n * sizeof(struct srm_qp_entry));
}

int mlx5_srm_add_tot_recv_cqes(struct ibv_qp *qp, uint64_t cqes)
{
	struct mlx5_qp *mqp;
	struct srm_xrc_table_entry *entry;

	if (!qp)
		return EINVAL;

	mqp = to_mqp(qp);
	if (!mqp->srm_proxy_enabled)
		return EINVAL;

	entry = ibv_srm_xrc_entry(qp, mqp->srm_thread_idx, 0, 0);
	if (!entry)
		return EINVAL;

	__atomic_fetch_add(&entry->tot_recv_cqes, cqes, __ATOMIC_RELAXED);
	return 0;
}

void mlx5_init_rwq_indices(struct mlx5_rwq *rwq)
{
	rwq->rq.head	 = 0;
	rwq->rq.tail	 = 0;
}

void mlx5_init_qp_indices(struct mlx5_qp *qp)
{
	qp->sq.head	 = 0;
	qp->sq.tail	 = 0;
	qp->rq.head	 = 0;
	qp->rq.tail	 = 0;
	qp->sq.cur_post  = 0;
}

static int mlx5_wq_overflow(struct mlx5_wq *wq, int nreq, struct mlx5_cq *cq)
{
	unsigned cur;

	cur = wq->head - wq->tail;
	if (cur + nreq < wq->max_post)
		return 0;

	mlx5_spin_lock(&cq->lock);
	cur = wq->head - wq->tail;
	mlx5_spin_unlock(&cq->lock);

	return cur + nreq >= wq->max_post;
}

static inline void set_raddr_seg(struct mlx5_wqe_raddr_seg *rseg,
				 uint64_t remote_addr, uint32_t rkey)
{
	rseg->raddr    = htobe64(remote_addr);
	rseg->rkey     = htobe32(rkey);
	rseg->reserved = 0;
}

static void set_tm_seg(struct mlx5_wqe_tm_seg *tmseg, int op,
		       struct ibv_ops_wr *wr, int index)
{
	tmseg->flags = 0;
	if (wr->flags & IBV_OPS_SIGNALED)
		tmseg->flags |= MLX5_SRQ_FLAG_TM_CQE_REQ;
	if (wr->flags & IBV_OPS_TM_SYNC) {
		tmseg->flags |= MLX5_SRQ_FLAG_TM_SW_CNT;
		tmseg->sw_cnt = htobe16(wr->tm.unexpected_cnt);
	}
	tmseg->opcode = op << 4;
	if (op == MLX5_TM_OPCODE_NOP)
		return;
	tmseg->index = htobe16(index);
	if (op == MLX5_TM_OPCODE_REMOVE)
		return;
	tmseg->append_tag = htobe64(wr->tm.add.tag);
	tmseg->append_mask = htobe64(wr->tm.add.mask);
}

static inline void _set_atomic_seg(struct mlx5_wqe_atomic_seg *aseg,
				   enum ibv_wr_opcode opcode,
				   uint64_t swap,
				   uint64_t compare_add)
				   ALWAYS_INLINE;
static inline void _set_atomic_seg(struct mlx5_wqe_atomic_seg *aseg,
				   enum ibv_wr_opcode opcode,
				   uint64_t swap,
				   uint64_t compare_add)
{
	if (opcode == IBV_WR_ATOMIC_CMP_AND_SWP) {
		aseg->swap_add = htobe64(swap);
		aseg->compare = htobe64(compare_add);
	} else {
		aseg->swap_add = htobe64(compare_add);
	}
}

static void set_atomic_seg(struct mlx5_wqe_atomic_seg *aseg,
			   enum ibv_wr_opcode opcode,
			   uint64_t swap,
			   uint64_t compare_add)
{
	_set_atomic_seg(aseg, opcode, swap, compare_add);
}

static inline void _set_datagram_seg(struct mlx5_wqe_datagram_seg *dseg,
				     struct mlx5_wqe_av *av,
				     uint32_t remote_qpn,
				     uint32_t remote_qkey)
{
	memcpy(&dseg->av, av, sizeof(dseg->av));
	dseg->av.dqp_dct = htobe32(remote_qpn | MLX5_EXTENDED_UD_AV);
	dseg->av.key.qkey.qkey = htobe32(remote_qkey);
}

static void set_datagram_seg(struct mlx5_wqe_datagram_seg *dseg,
			     struct ibv_send_wr *wr)
{
	_set_datagram_seg(dseg, &to_mah(wr->wr.ud.ah)->av, wr->wr.ud.remote_qpn,
			  wr->wr.ud.remote_qkey);
}

static void set_data_ptr_seg(struct mlx5_wqe_data_seg *dseg, struct ibv_sge *sg,
			     int offset)
{
	dseg->byte_count = htobe32(sg->length - offset);
	dseg->lkey       = htobe32(sg->lkey);
	dseg->addr       = htobe64(sg->addr + offset);
}

static void set_data_ptr_seg_atomic(struct mlx5_wqe_data_seg *dseg,
				    struct ibv_sge *sg)
{
	dseg->byte_count = htobe32(MLX5_ATOMIC_SIZE);
	dseg->lkey       = htobe32(sg->lkey);
	dseg->addr       = htobe64(sg->addr);
}

static void set_data_ptr_seg_end(struct mlx5_wqe_data_seg *dseg)
{
	dseg->byte_count = 0;
	dseg->lkey       = htobe32(MLX5_INVALID_LKEY);
	dseg->addr       = 0;
}

/*
 * Avoid using memcpy() to copy to BlueFlame page, since memcpy()
 * implementations may use move-string-buffer assembler instructions,
 * which do not guarantee order of copying.
 */
static void mlx5_bf_copy(uint64_t *dst, const uint64_t *src, unsigned bytecnt,
			 struct mlx5_qp *qp)
{
	do {
		mmio_memcpy_x64(dst, src, 64);
		bytecnt -= 64;
		dst += 8;
		src += 8;
		if (unlikely(src == qp->sq.qend))
			src = qp->sq_start;
	} while (bytecnt > 0);
}

static __be32 send_ieth(struct ibv_send_wr *wr)
{
	switch (wr->opcode) {
	case IBV_WR_SEND_WITH_IMM:
	case IBV_WR_RDMA_WRITE_WITH_IMM:
		return wr->imm_data;
	case IBV_WR_SEND_WITH_INV:
		return htobe32(wr->invalidate_rkey);
	default:
		return 0;
	}
}

static int set_data_inl_seg(struct mlx5_qp *qp, struct ibv_send_wr *wr,
			    void *wqe, int *sz,
			    struct mlx5_sg_copy_ptr *sg_copy_ptr)
{
	struct mlx5_wqe_inline_seg *seg;
	void *addr;
	int len;
	int i;
	int inl = 0;
	void *qend = qp->sq.qend;
	int copy;
	int offset = sg_copy_ptr->offset;

	seg = wqe;
	wqe += sizeof *seg;
	for (i = sg_copy_ptr->index; i < wr->num_sge; ++i) {
		addr = (void *) (unsigned long)(wr->sg_list[i].addr + offset);
		len  = wr->sg_list[i].length - offset;
		inl += len;
		offset = 0;

		if (unlikely(inl > qp->max_inline_data))
			return ENOMEM;

		if (unlikely(wqe + len > qend)) {
			copy = qend - wqe;
			memcpy(wqe, addr, copy);
			addr += copy;
			len -= copy;
			wqe = mlx5_get_send_wqe(qp, 0);
		}
		memcpy(wqe, addr, len);
		wqe += len;
	}

	if (likely(inl)) {
		seg->byte_count = htobe32(inl | MLX5_INLINE_SEG);
		*sz = align(inl + sizeof seg->byte_count, 16) / 16;
	} else
		*sz = 0;

	return 0;
}

static uint8_t wq_sig(struct mlx5_wqe_ctrl_seg *ctrl)
{
	return calc_sig(ctrl, (be32toh(ctrl->qpn_ds) & 0x3f) << 4);
}

#ifdef MLX5_DEBUG
static void dump_wqe(struct mlx5_context *mctx, int idx, int size_16, struct mlx5_qp *qp)
{
	uint32_t *uninitialized_var(p);
	int i, j;
	int tidx = idx;
	mlx5_err(mctx->dbg_fp, "dump wqe at %p\n", mlx5_get_send_wqe(qp, tidx));
	for (i = 0, j = 0; i < size_16 * 4; i += 4, j += 4) {
		if ((i & 0xf) == 0) {
			void *buf = mlx5_get_send_wqe(qp, tidx);
			tidx = (tidx + 1) & (qp->sq.wqe_cnt - 1);
			p = buf;
			j = 0;
		}
		mlx5_err(mctx->dbg_fp, "%08x %08x %08x %08x\n", be32toh(p[j]), be32toh(p[j + 1]),
			 be32toh(p[j + 2]), be32toh(p[j + 3]));
	}
}
#endif /* MLX5_DEBUG */


void *mlx5_get_atomic_laddr(struct mlx5_qp *qp, uint16_t idx, int *byte_count)
{
	struct mlx5_wqe_data_seg *dpseg;
	void *addr;

	dpseg = mlx5_get_send_wqe(qp, idx) + sizeof(struct mlx5_wqe_ctrl_seg) +
		sizeof(struct mlx5_wqe_raddr_seg) +
		sizeof(struct mlx5_wqe_atomic_seg);
	addr = (void *)(unsigned long)be64toh(dpseg->addr);

	/*
	 * Currently byte count is always 8 bytes. Fix this when
	 * we support variable size of atomics
	 */
	*byte_count = 8;
	return addr;
}

static inline int copy_eth_inline_headers(struct ibv_qp *ibqp,
					  const void *list,
					  size_t nelem,
					  struct mlx5_wqe_eth_seg *eseg,
					  struct mlx5_sg_copy_ptr *sg_copy_ptr,
					  bool is_sge)
					  ALWAYS_INLINE;
static inline int copy_eth_inline_headers(struct ibv_qp *ibqp,
					  const void *list,
					  size_t nelem,
					  struct mlx5_wqe_eth_seg *eseg,
					  struct mlx5_sg_copy_ptr *sg_copy_ptr,
					  bool is_sge)
{
	uint32_t inl_hdr_size = to_mctx(ibqp->context)->eth_min_inline_size;
	size_t inl_hdr_copy_size = 0;
	int j = 0;
	FILE *fp = to_mctx(ibqp->context)->dbg_fp;
	size_t length;
	void *addr;

	if (unlikely(nelem < 1)) {
		mlx5_dbg(fp, MLX5_DBG_QP_SEND,
			 "illegal num_sge: %zu, minimum is 1\n", nelem);
		return EINVAL;
	}

	if (is_sge) {
		addr = (void *)(uintptr_t)((struct ibv_sge *)list)[0].addr;
		length = (size_t)((struct ibv_sge *)list)[0].length;
	} else {
		addr = ((struct ibv_data_buf *)list)[0].addr;
		length = ((struct ibv_data_buf *)list)[0].length;
	}

	if (likely(length >= MLX5_ETH_L2_INLINE_HEADER_SIZE)) {
		inl_hdr_copy_size = inl_hdr_size;
		memcpy(eseg->inline_hdr_start, addr, inl_hdr_copy_size);
	} else {
		uint32_t inl_hdr_size_left = inl_hdr_size;

		for (j = 0; j < nelem && inl_hdr_size_left > 0; ++j) {
			if (is_sge) {
				addr = (void *)(uintptr_t)((struct ibv_sge *)list)[j].addr;
				length = (size_t)((struct ibv_sge *)list)[j].length;
			} else {
				addr = ((struct ibv_data_buf *)list)[j].addr;
				length = ((struct ibv_data_buf *)list)[j].length;
			}

			inl_hdr_copy_size = min_t(size_t, length, inl_hdr_size_left);
			memcpy(eseg->inline_hdr_start +
			       (MLX5_ETH_L2_INLINE_HEADER_SIZE - inl_hdr_size_left),
			       addr, inl_hdr_copy_size);
			inl_hdr_size_left -= inl_hdr_copy_size;
		}
		if (unlikely(inl_hdr_size_left)) {
			mlx5_dbg(fp, MLX5_DBG_QP_SEND, "Ethernet headers < 16 bytes\n");
			return EINVAL;
		}
		if (j)
			--j;
	}

	eseg->inline_hdr_sz = htobe16(inl_hdr_size);

	/* If we copied all the sge into the inline-headers, then we need to
	 * start copying from the next sge into the data-segment.
	 */
	if (unlikely(length == inl_hdr_copy_size)) {
		++j;
		inl_hdr_copy_size = 0;
	}

	sg_copy_ptr->index = j;
	sg_copy_ptr->offset = inl_hdr_copy_size;

	return 0;
}

#define ALIGN(x, log_a) ((((x) + (1 << (log_a)) - 1)) & ~((1 << (log_a)) - 1))

static inline __be16 get_klm_octo(int nentries)
{
	return htobe16(ALIGN(nentries, 3) / 2);
}

static void set_umr_data_seg(struct mlx5_qp *qp, enum ibv_mw_type type,
			     int32_t rkey,
			     const struct ibv_mw_bind_info *bind_info,
			     uint32_t qpn, void **seg, int *size)
{
	union {
		struct mlx5_wqe_umr_klm_seg	klm;
		uint8_t				reserved[64];
	} *data = *seg;

	data->klm.byte_count = htobe32(bind_info->length);
	data->klm.mkey = htobe32(bind_info->mr->lkey);
	data->klm.address = htobe64(bind_info->addr);

	memset(&data->klm + 1, 0, sizeof(data->reserved) -
	       sizeof(data->klm));

	*seg += sizeof(*data);
	*size += (sizeof(*data) / 16);
}

static void set_umr_mkey_seg(struct mlx5_qp *qp, enum ibv_mw_type type,
			     int32_t rkey,
			     const struct ibv_mw_bind_info *bind_info,
			     uint32_t qpn, void **seg, int *size)
{
	struct mlx5_wqe_mkey_context_seg	*mkey = *seg;

	mkey->qpn_mkey = htobe32((rkey & 0xFF) |
				   ((type == IBV_MW_TYPE_1 || !bind_info->length) ?
				    0xFFFFFF00 : qpn << 8));
	if (bind_info->length) {
		/* Local read is set in kernel */
		mkey->access_flags = 0;
		mkey->free = 0;
		if (bind_info->mw_access_flags & IBV_ACCESS_LOCAL_WRITE)
			mkey->access_flags |=
				MLX5_WQE_MKEY_CONTEXT_ACCESS_FLAGS_LOCAL_WRITE;
		if (bind_info->mw_access_flags & IBV_ACCESS_REMOTE_WRITE)
			mkey->access_flags |=
				MLX5_WQE_MKEY_CONTEXT_ACCESS_FLAGS_REMOTE_WRITE;
		if (bind_info->mw_access_flags & IBV_ACCESS_REMOTE_READ)
			mkey->access_flags |=
				MLX5_WQE_MKEY_CONTEXT_ACCESS_FLAGS_REMOTE_READ;
		if (bind_info->mw_access_flags & IBV_ACCESS_REMOTE_ATOMIC)
			mkey->access_flags |=
				MLX5_WQE_MKEY_CONTEXT_ACCESS_FLAGS_ATOMIC;
		if (bind_info->mw_access_flags & IBV_ACCESS_ZERO_BASED)
			mkey->start_addr = 0;
		else
			mkey->start_addr = htobe64(bind_info->addr);
		mkey->len = htobe64(bind_info->length);
	} else {
		mkey->free = MLX5_WQE_MKEY_CONTEXT_FREE;
	}

	*seg += sizeof(struct mlx5_wqe_mkey_context_seg);
	*size += (sizeof(struct mlx5_wqe_mkey_context_seg) / 16);
}

static inline void set_umr_control_seg(struct mlx5_qp *qp, enum ibv_mw_type type,
				       int32_t rkey,
				       const struct ibv_mw_bind_info *bind_info,
				       uint32_t qpn, void **seg, int *size)
{
	struct mlx5_wqe_umr_ctrl_seg		*ctrl = *seg;

	ctrl->flags = MLX5_WQE_UMR_CTRL_FLAG_TRNSLATION_OFFSET |
		MLX5_WQE_UMR_CTRL_FLAG_INLINE;
	ctrl->mkey_mask = htobe64(MLX5_WQE_UMR_CTRL_MKEY_MASK_FREE |
				     MLX5_WQE_UMR_CTRL_MKEY_MASK_MKEY);
	ctrl->translation_offset = 0;
	memset(ctrl->rsvd0, 0, sizeof(ctrl->rsvd0));
	memset(ctrl->rsvd1, 0, sizeof(ctrl->rsvd1));

	if (type == IBV_MW_TYPE_2)
		ctrl->mkey_mask |= htobe64(MLX5_WQE_UMR_CTRL_MKEY_MASK_QPN);

	if (bind_info->length) {
		ctrl->klm_octowords = get_klm_octo(1);
		if (type == IBV_MW_TYPE_2)
			ctrl->flags |=  MLX5_WQE_UMR_CTRL_FLAG_CHECK_FREE;
		ctrl->mkey_mask |= htobe64(MLX5_WQE_UMR_CTRL_MKEY_MASK_LEN	|
					      MLX5_WQE_UMR_CTRL_MKEY_MASK_START_ADDR |
					      MLX5_WQE_UMR_CTRL_MKEY_MASK_ACCESS_LOCAL_WRITE |
					      MLX5_WQE_UMR_CTRL_MKEY_MASK_ACCESS_REMOTE_READ |
					      MLX5_WQE_UMR_CTRL_MKEY_MASK_ACCESS_REMOTE_WRITE |
					      MLX5_WQE_UMR_CTRL_MKEY_MASK_ACCESS_ATOMIC);
	} else {
		ctrl->klm_octowords = get_klm_octo(0);
		if (type == IBV_MW_TYPE_2)
			ctrl->flags |= MLX5_WQE_UMR_CTRL_FLAG_CHECK_QPN;
	}

	*seg += sizeof(struct mlx5_wqe_umr_ctrl_seg);
	*size += sizeof(struct mlx5_wqe_umr_ctrl_seg) / 16;
}

static inline int set_bind_wr(struct mlx5_qp *qp, enum ibv_mw_type type,
			      int32_t rkey,
			      const struct ibv_mw_bind_info *bind_info,
			      uint32_t qpn, void **seg, int *size)
{
	void *qend = qp->sq.qend;

#ifdef MW_DEBUG
	if (bind_info->mw_access_flags &
	    ~(IBV_ACCESS_REMOTE_ATOMIC | IBV_ACCESS_REMOTE_READ |
	     IBV_ACCESS_REMOTE_WRITE))
		return EINVAL;

	if (bind_info->mr &&
	    (bind_info->mr->addr > (void *)bind_info->addr ||
	     bind_info->mr->addr + bind_info->mr->length <
	     (void *)bind_info->addr + bind_info->length ||
	     !(to_mmr(bind_info->mr)->alloc_flags &  IBV_ACCESS_MW_BIND) ||
	     (bind_info->mw_access_flags &
	      (IBV_ACCESS_REMOTE_ATOMIC | IBV_ACCESS_REMOTE_WRITE) &&
	      !(to_mmr(bind_info->mr)->alloc_flags & IBV_ACCESS_LOCAL_WRITE))))
		return EINVAL;

#endif

	/* check that len > 2GB because KLM support only 2GB */
	if (bind_info->length > 1UL << 31)
		return EOPNOTSUPP;

	set_umr_control_seg(qp, type, rkey, bind_info, qpn, seg, size);
	if (unlikely((*seg == qend)))
		*seg = mlx5_get_send_wqe(qp, 0);

	set_umr_mkey_seg(qp, type, rkey, bind_info, qpn, seg, size);
	if (!bind_info->length)
		return 0;

	if (unlikely((*seg == qend)))
		*seg = mlx5_get_send_wqe(qp, 0);

	set_umr_data_seg(qp, type, rkey, bind_info, qpn, seg, size);
	return 0;
}

/* Copy tso header to eth segment with considering padding and WQE
 * wrap around in WQ buffer.
 */
static inline int set_tso_eth_seg(void **seg, void *hdr, uint16_t hdr_sz,
				  uint16_t mss,
				  struct mlx5_qp *qp, int *size)
{
	struct mlx5_wqe_eth_seg *eseg = *seg;
	int size_of_inl_hdr_start = sizeof(eseg->inline_hdr_start);
	uint64_t left, left_len, copy_sz;
	FILE *fp = to_mctx(qp->ibv_qp->context)->dbg_fp;

	if (unlikely(hdr_sz < MLX5_ETH_L2_MIN_HEADER_SIZE ||
		     hdr_sz > qp->max_tso_header)) {
		mlx5_dbg(fp, MLX5_DBG_QP_SEND,
			 "TSO header size should be at least %d and at most %d\n",
			 MLX5_ETH_L2_MIN_HEADER_SIZE,
			 qp->max_tso_header);
		return EINVAL;
	}

	left = hdr_sz;
	eseg->mss = htobe16(mss);
	eseg->inline_hdr_sz = htobe16(hdr_sz);

	/* Check if there is space till the end of queue, if yes,
	 * copy all in one shot, otherwise copy till the end of queue,
	 * rollback and then copy the left
	 */
	left_len = qp->sq.qend - (void *)eseg->inline_hdr_start;
	copy_sz = min(left_len, left);

	memcpy(eseg->inline_hdr_start, hdr, copy_sz);

	/* The -1 is because there are already 16 bytes included in
	 * eseg->inline_hdr[16]
	 */
	*seg += align(copy_sz - size_of_inl_hdr_start, 16) - 16;
	*size += align(copy_sz - size_of_inl_hdr_start, 16) / 16 - 1;

	/* The last wqe in the queue */
	if (unlikely(copy_sz < left)) {
		*seg = mlx5_get_send_wqe(qp, 0);
		left -= copy_sz;
		hdr += copy_sz;
		memcpy(*seg, hdr, left);
		*seg += align(left, 16);
		*size += align(left, 16) / 16;
	}

	return 0;
}

static inline int mlx5_post_send_underlay(struct mlx5_qp *qp, struct ibv_send_wr *wr,
					  void **pseg, int *total_size,
					  struct mlx5_sg_copy_ptr *sg_copy_ptr)
{
	struct mlx5_wqe_eth_seg *eseg;
	int inl_hdr_copy_size;
	void *seg = *pseg;
	int size = 0;

	if (unlikely(wr->opcode == IBV_WR_SEND_WITH_IMM))
		return EINVAL;

	memset(seg, 0, sizeof(struct mlx5_wqe_eth_pad));
	size += sizeof(struct mlx5_wqe_eth_pad);
	seg += sizeof(struct mlx5_wqe_eth_pad);
	eseg = seg;
	*((uint64_t *)eseg) = 0;
	eseg->rsvd2 = 0;

	if (wr->send_flags & IBV_SEND_IP_CSUM) {
		if (!(qp->qp_cap_cache & MLX5_CSUM_SUPPORT_UNDERLAY_UD))
			return EINVAL;

		eseg->cs_flags |= MLX5_ETH_WQE_L3_CSUM | MLX5_ETH_WQE_L4_CSUM;
	}

	if (likely(wr->sg_list[0].length >= MLX5_SOURCE_QPN_INLINE_MAX_HEADER_SIZE))
		/* Copying the minimum required data unless inline mode is set */
		inl_hdr_copy_size = (wr->send_flags & IBV_SEND_INLINE) ?
				MLX5_SOURCE_QPN_INLINE_MAX_HEADER_SIZE :
				MLX5_IPOIB_INLINE_MIN_HEADER_SIZE;
	else {
		inl_hdr_copy_size = MLX5_IPOIB_INLINE_MIN_HEADER_SIZE;
		/* We expect at least 4 bytes as part of first entry to hold the IPoIB header */
		if (unlikely(wr->sg_list[0].length < inl_hdr_copy_size))
			return EINVAL;
	}

	memcpy(eseg->inline_hdr_start, (void *)(uintptr_t)wr->sg_list[0].addr,
	       inl_hdr_copy_size);
	eseg->inline_hdr_sz = htobe16(inl_hdr_copy_size);
	size += sizeof(struct mlx5_wqe_eth_seg);
	seg += sizeof(struct mlx5_wqe_eth_seg);

	/* If we copied all the sge into the inline-headers, then we need to
	 * start copying from the next sge into the data-segment.
	 */
	if (unlikely(wr->sg_list[0].length == inl_hdr_copy_size))
		sg_copy_ptr->index++;
	else
		sg_copy_ptr->offset = inl_hdr_copy_size;

	*pseg = seg;
	*total_size += (size / 16);
	return 0;
}
uint64_t lk_cycles[5000000],db_cycles[5000000];
int lk_idx,db_idx;



static inline uint64_t avg(uint64_t *arr, int n){
	uint64_t sum = 0;
	for(int i = 0; i < n; i++){
		sum += arr[i];
	}
	return sum / n;
}

static inline void post_send_db_ts_cycles(struct mlx5_qp *qp, struct mlx5_bf *bf,
				int nreq, int inl, int size, void *ctrl)
{
	uint64_t st_cycles,ed_cycles;
	st_cycles = rdtsc();
	ed_cycles = rdtsc();
	struct mlx5_context *ctx;

	if (unlikely(!nreq))
		return;

	qp->sq.head += nreq;

	/*
	 * Make sure that descriptors are written before
	 * updating doorbell record and ringing the doorbell
	 */
	udma_to_device_barrier();
	qp->db[MLX5_SND_DBR] = htobe32(qp->sq.cur_post & 0xffff);

	
	
	lk_cycles[lk_idx++] = ed_cycles - st_cycles;

	st_cycles = rdtsc();

	/* Make sure that the doorbell write happens before the memcpy
	 * to WC memory below
	 */
	ctx = to_mctx(qp->ibv_qp->context);
	if (bf->need_lock)
		mmio_wc_spinlock(&bf->lock.lock);
	else
		mmio_wc_start();

	ed_cycles = rdtsc();
	db_cycles[db_idx++] = ed_cycles - st_cycles;

	if (!ctx->shut_up_bf && nreq == 1 && bf->uuarn &&
	    (inl || ctx->prefer_bf) && size > 1 &&
	    size <= bf->buf_size / 16)
		mlx5_bf_copy(bf->reg + bf->offset, ctrl,
			     align(size * 16, 64), qp);
	else
		mmio_write64_be(bf->reg + bf->offset, *(__be64 *)ctrl);

	/*
	 * use mmio_flush_writes() to ensure write combining buffers are
	 * flushed out of the running CPU. This must be carried inside
	 * the spinlock. Otherwise, there is a potential race. In the
	 * race, CPU A writes doorbell 1, which is waiting in the WC
	 * buffer. CPU B writes doorbell 2, and it's write is flushed
	 * earlier. Since the mmio_flush_writes is CPU local, this will
	 * result in the HCA seeing doorbell 2, followed by doorbell 1.
	 * Flush before toggling bf_offset to be latency oriented.
	 */
	mmio_flush_writes();
	bf->offset ^= bf->buf_size;
	if (bf->need_lock)
		mlx5_spin_unlock(&bf->lock);



	if(db_idx == 5000000){
		uint64_t avg_lk = avg(lk_cycles, lk_idx);
		uint64_t avg_db = avg(db_cycles, db_idx);
		printf("Average lock1 cycles: %lu\t", avg_lk);
		printf("Average lock2 cycles: %lu\n", avg_db);
		db_idx = 0;
		lk_idx = 0;
	}
}
static inline void post_send_db(struct mlx5_qp *qp, struct mlx5_bf *bf,
				int nreq, int inl, int size, void *ctrl)
{
	uint64_t st_cycles,ed_cycles;
	struct mlx5_context *ctx;

	if (unlikely(!nreq))
		return;

	qp->sq.head += nreq;

	/*
	 * Make sure that descriptors are written before
	 * updating doorbell record and ringing the doorbell
	 */
	udma_to_device_barrier();
	qp->db[MLX5_SND_DBR] = htobe32(qp->sq.cur_post & 0xffff);

	/* Make sure that the doorbell write happens before the memcpy
	 * to WC memory below
	 */
	ctx = to_mctx(qp->ibv_qp->context);
	if (bf->need_lock)
		mmio_wc_spinlock(&bf->lock.lock);
	else
		mmio_wc_start();


	if (!ctx->shut_up_bf && nreq == 1 && bf->uuarn &&
	    (inl || ctx->prefer_bf) && size > 1 &&
	    size <= bf->buf_size / 16)
		mlx5_bf_copy(bf->reg + bf->offset, ctrl,
			     align(size * 16, 64), qp);
	else
		mmio_write64_be(bf->reg + bf->offset, *(__be64 *)ctrl);

	/*
	 * use mmio_flush_writes() to ensure write combining buffers are
	 * flushed out of the running CPU. This must be carried inside
	 * the spinlock. Otherwise, there is a potential race. In the
	 * race, CPU A writes doorbell 1, which is waiting in the WC
	 * buffer. CPU B writes doorbell 2, and it's write is flushed
	 * earlier. Since the mmio_flush_writes is CPU local, this will
	 * result in the HCA seeing doorbell 2, followed by doorbell 1.
	 * Flush before toggling bf_offset to be latency oriented.
	 */
	mmio_flush_writes();
	bf->offset ^= bf->buf_size;
	if (bf->need_lock)
		mlx5_spin_unlock(&bf->lock);
}

static inline uint64_t srm_monotonic_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static inline void srm_queue_backoff(unsigned int attempt,
				     uint64_t remaining_ns)
{
	unsigned int loops;
	unsigned int sleep_attempt;
	uint64_t sleep_ns;
	struct timespec ts;

	if (attempt < SRM_BACKOFF_SPIN_RETRIES) {
		loops = 16U << attempt;
		while (loops--)
			__asm__ __volatile__("pause");
		return;
	}

	attempt -= SRM_BACKOFF_SPIN_RETRIES;
#if SRM_BACKOFF_YIELD_RETRIES > 0
	if (attempt < SRM_BACKOFF_YIELD_RETRIES) {
		sched_yield();
		return;
	}
#endif

	sleep_attempt = attempt - SRM_BACKOFF_YIELD_RETRIES;
	sleep_ns = SRM_BACKOFF_BASE_NS;
	if (sleep_attempt < 6)
		sleep_ns <<= sleep_attempt;
	else
		sleep_ns = SRM_BACKOFF_MAX_NS;

	/* Desynchronize contending producers without exceeding the sleep cap. */
	sleep_ns += ((rdtsc() & 0xff) * sleep_ns) >> 10;
	if (sleep_ns > SRM_BACKOFF_MAX_NS)
		sleep_ns = SRM_BACKOFF_MAX_NS;
	if (sleep_ns > remaining_ns)
		sleep_ns = remaining_ns;
	if (!sleep_ns)
		return;

	ts.tv_sec = sleep_ns / 1000000000ULL;
	ts.tv_nsec = sleep_ns % 1000000000ULL;
	clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, NULL);
}

/* Success returns with the SQ lock held, errors with it released. In
 * particular, never sleep with this lock, a CQ lock or a physical DB owner
 * held. A concurrent data/ACK producer must recheck the same predecessor;
 * after each pause we also re-evaluate the newest routing epoch. */
static int mlx5_srm_adaptive_lock_route(struct mlx5_qp *qp)
{
	uint64_t start_ns = 0;
	unsigned int attempt = 0;
	bool waiting = false;

	for (;;) {
		struct mlx5_sq_ctrl_page *source;
		uint64_t ticket, cons, now_ns;
		uint32_t source_lane, source_qpn;
		int err;

		mlx5_spin_lock(&qp->sq.lock);
		err = mlx5_srm_adaptive_route(qp);
		if (!err)
			return 0;
		if (err != EINPROGRESS) {
			mlx5_spin_unlock(&qp->sq.lock);
			return err;
		}

		/* All diagnostic fields are captured while the logical QP is
		 * locked. No QP state is read unlocked during sleep or timeout. */
		source_lane = qp->srm_adaptive_last_lane;
		ticket = qp->srm_adaptive_last;
		source = &((struct mlx5_sq_ctrl_page *)
			to_mctx(qp->ibv_qp->context)->srm_ctrl_map)[source_lane];
		cons = __atomic_load_n(&source->cons_idx, __ATOMIC_ACQUIRE);
		source_qpn = qp->srm_kernel_qpn;
		/* Publish stalls on the source, without touching the target SQ.
		 * The probe must exclude windows containing migration waits. */
		__atomic_fetch_add(&source->adaptive_gate_wait_seq, 1, __ATOMIC_RELAXED);
		mlx5_spin_unlock(&qp->sq.lock);

		now_ns = srm_monotonic_ns();
		if (!waiting) {
			start_ns = now_ns;
			waiting = true;
		} else if (now_ns - start_ns >= SRM_RESERVE_MAX_WAIT_NS) {
			static unsigned int timeout_reports;
			unsigned int report = __atomic_fetch_add(&timeout_reports, 1,
							    __ATOMIC_RELAXED);

			if (report < 16)
				fprintf(stderr,
					"SRM adaptive migration timeout: old_slot=%u "
					"kernel_qpn=%u ticket=%llu cons=%llu; "
					"no target WQE reserved\n",
					source_lane, source_qpn,
					(unsigned long long)ticket,
					(unsigned long long)cons);
			/* Nothing was accepted. Preserve the old route/ticket and
			 * let the application's existing EAGAIN retry make progress. */
			return EAGAIN;
		}
		srm_queue_backoff(attempt,
			SRM_RESERVE_MAX_WAIT_NS - (now_ns - start_ns));
		if (attempt != UINT_MAX)
			attempt++;
	}
}

static inline uint32_t mlx5_srm_wr_data_bytes(const struct ibv_send_wr *wr)
{
	uint64_t bytes = 0;
	int i;

	for (i = 0; i < wr->num_sge; i++)
		bytes += wr->sg_list[i].length;

	return bytes > UINT32_MAX ? UINT32_MAX : (uint32_t)bytes;
}

static inline enum ibv_wc_opcode
mlx5_srm_wc_opcode(enum ibv_wr_opcode opcode)
{
	switch (opcode) {
	case IBV_WR_RDMA_WRITE:
	case IBV_WR_RDMA_WRITE_WITH_IMM:
		return IBV_WC_RDMA_WRITE;
	case IBV_WR_RDMA_READ:
		return IBV_WC_RDMA_READ;
	case IBV_WR_ATOMIC_CMP_AND_SWP:
		return IBV_WC_COMP_SWAP;
	case IBV_WR_ATOMIC_FETCH_AND_ADD:
		return IBV_WC_FETCH_ADD;
	case IBV_WR_BIND_MW:
		return IBV_WC_BIND_MW;
	case IBV_WR_LOCAL_INV:
		return IBV_WC_LOCAL_INV;
	default:
		return IBV_WC_SEND;
	}
}

static int mlx5_srm_ensure_completion_space(struct mlx5_qp *qp)
{
	struct mlx5_cq *cq = to_mcq(qp->ibv_qp->send_cq);
	struct mlx5_srm_completion_marker *new_ring;
	struct mlx5_srm_completion_marker *old_ring;
	struct mlx5_srm_dispatch_status *new_status = NULL;
	struct mlx5_srm_dispatch_status *old_status;
	uint32_t old_capacity;
	uint32_t new_capacity;
	uint32_t max_capacity;
	uint64_t head;
	uint64_t tail;
	uint64_t pending;
	uint64_t i;

	head = __atomic_load_n(&qp->srm_completion_head, __ATOMIC_ACQUIRE);
	tail = __atomic_load_n(&qp->srm_completion_tail, __ATOMIC_ACQUIRE);
	old_capacity = __atomic_load_n(&qp->srm_completion_capacity,
				       __ATOMIC_ACQUIRE);
	if (old_capacity && head - tail < old_capacity)
		return 0;

	/* Grow lazily so QPs that keep only one marker outstanding do not pay
	 * for a full physical-SQ-sized array.  The mapped SQ size is a power of
	 * two, so every ring generation can use a mask rather than division. */
	max_capacity = qp->sq.wqe_cnt;
	if (!max_capacity || (max_capacity & (max_capacity - 1)))
		return EINVAL;
	if (old_capacity >= max_capacity)
		return ENOMEM;
	new_capacity = old_capacity ? old_capacity << 1 : 8;
	if (new_capacity > max_capacity)
		new_capacity = max_capacity;
	if (new_capacity <= old_capacity)
		return ENOMEM;

	new_ring = calloc(new_capacity, sizeof(*new_ring));
	if (!new_ring)
		return ENOMEM;
	if (qp->srm_cq_dispatch || qp->srm_cq_direct) {
		new_status = calloc(new_capacity, sizeof(*new_status));
		if (!new_status) {
			free(new_ring);
			return ENOMEM;
		}
	}

	/* CQ polling consumes this ring under the same lock.  Recheck after
	 * taking it because a concurrent poll may already have made room. */
	mlx5_spin_lock(&cq->lock);
	head = qp->srm_completion_head;
	tail = qp->srm_completion_tail;
	old_capacity = qp->srm_completion_capacity;
	if (old_capacity && head - tail < old_capacity) {
		mlx5_spin_unlock(&cq->lock);
		free(new_ring);
		free(new_status);
		return 0;
	}

	pending = head - tail;
	if (unlikely(pending > old_capacity || pending >= new_capacity)) {
		mlx5_spin_unlock(&cq->lock);
		free(new_ring);
		free(new_status);
		return ENOMEM;
	}
	old_ring = qp->srm_completion_ring;
	old_status = qp->srm_dispatch_ring;
	for (i = 0; i < pending; i++) {
		new_ring[i] = old_ring[(tail + i) & (old_capacity - 1)];
		if (new_status)
			new_status[i] = old_status[(tail + i) & (old_capacity - 1)];
	}
	qp->srm_completion_ring = new_ring;
	qp->srm_dispatch_ring = new_status;
	if (new_status) {
		qp->srm_dispatch_small_cursor =
			(int64_t)(qp->srm_dispatch_small_cursor - tail) < 0 ? 0 :
			qp->srm_dispatch_small_cursor - tail;
		qp->srm_dispatch_large_cursor =
			(int64_t)(qp->srm_dispatch_large_cursor - tail) < 0 ? 0 :
			qp->srm_dispatch_large_cursor - tail;
	}
	qp->srm_completion_tail = 0;
	qp->srm_completion_head = pending;
	__atomic_store_n(&qp->srm_completion_capacity, new_capacity,
			 __ATOMIC_RELEASE);
	mlx5_spin_unlock(&cq->lock);
	free(old_ring);
	free(old_status);
	return 0;
}

static inline void mlx5_srm_queue_completion(
	struct mlx5_qp *qp, struct mlx5_sq_ctrl_page *ctrl, uint64_t slot,
	uint64_t wr_id, const struct ibv_send_wr *wr)
{
	struct mlx5_cq *cq = to_mcq(qp->ibv_qp->send_cq);
	struct mlx5_srm_completion_marker *marker;
	uint64_t head;

	mlx5_spin_lock(&cq->lock);
	/* Hollow RC fast posting is single-producer per logical QP.  CQ polling
	 * is serialized with this producer while the marker and list are updated. */
	qp->srm_completion_cq = cq;
	head = qp->srm_completion_head;
	marker = &qp->srm_completion_ring[
		head & (qp->srm_completion_capacity - 1)];
	marker->ctrl = ctrl;
	marker->idx = slot;
	marker->wr_id = wr_id;
	marker->byte_len = mlx5_srm_wr_data_bytes(wr);
	marker->opcode = mlx5_srm_wc_opcode(wr->opcode);
	if (qp->srm_cq_dispatch || qp->srm_cq_direct)
		qp->srm_dispatch_ring[
			head & (qp->srm_completion_capacity - 1)].dispatched = 0;
	__atomic_store_n(&qp->srm_completion_head, head + 1,
			 __ATOMIC_RELEASE);
	if (!qp->srm_cq_direct && !qp->srm_completion_queued) {
		qp->srm_completion_next = NULL;
		if (cq->srm_pending_tail)
			cq->srm_pending_tail->srm_completion_next = qp;
		else
			cq->srm_pending_head = qp;
		cq->srm_pending_tail = qp;
		qp->srm_completion_queued = 1;
	}
	mlx5_spin_unlock(&cq->lock);
}

/* Adaptive probing may intentionally concentrate producers on one SQ.
 * Temporary pressure must yield to the caller, not sleep a native worker
 * while holding its logical SQ lock. Failed CAS attempts accept no WR. */
static int srm_reserve_wqe_nonblocking(struct mlx5_sq_ctrl_page *ctrl,
				      uint32_t wqe_cnt, uint64_t *slot,
				      uint64_t *cons_out)
{
	uint64_t limit = ((uint64_t)wqe_cnt * 2) / 3;
	unsigned int attempt;

	for (attempt = 0; attempt < 64; ++attempt) {
		uint64_t cons = __atomic_load_n(&ctrl->cons_idx, __ATOMIC_ACQUIRE);
		uint64_t resv = __atomic_load_n(&ctrl->resv_idx, __ATOMIC_RELAXED);
		int64_t occupancy = (int64_t)(resv - cons);

		if (__atomic_load_n(&ctrl->completion_error_idx,
				    __ATOMIC_ACQUIRE) != UINT64_MAX || occupancy < 0 ||
		    __atomic_load_n(&ctrl->adaptive_gate_error, __ATOMIC_ACQUIRE))
			return EIO;
		if ((uint64_t)occupancy >= limit)
			return EAGAIN;
		if (__atomic_compare_exchange_n(&ctrl->resv_idx, &resv, resv + 1,
						false, __ATOMIC_RELAXED,
						__ATOMIC_RELAXED)) {
			*slot = resv;
			*cons_out = cons;
			return 0;
		}
	}
	return EAGAIN;
}

static inline int srm_reserve_wqe_blocking(struct mlx5_sq_ctrl_page *ctrl,
					    uint32_t wqe_cnt,
					    uint32_t ctrl_slot_idx,
					    uint32_t kernel_qpn,
					    uint64_t *slot,
					    uint64_t *cons_out)
{
	struct srm_reserve_stats *stats = &srm_reserve_stats;
	uint64_t stat_start = 0;
	uint64_t start_ns = 0;
	uint64_t now_ns;
	uint64_t resv;
	uint64_t cons;
	uint64_t limit;
	uint64_t occupancy;
	int64_t distance;
	unsigned int attempt = 0;
	int stats_enabled = srm_stats_is_enabled();

	limit = ((uint64_t)wqe_cnt * 2) / 3;
	if (stats_enabled)
		stat_start = rdtsc();

	for (;;) {
		/*
		 * Sample the consumer first.  The signed modular distance remains
		 * valid across a u64 wrap as long as the live window is below 2^63.
		 * It also distinguishes a real producer cursor regression from a
		 * legitimate wrap instead of turning it into a near-U64_MAX queue.
		 */
		cons = __atomic_load_n(&ctrl->cons_idx, __ATOMIC_ACQUIRE);
		resv = __atomic_load_n(&ctrl->resv_idx, __ATOMIC_ACQUIRE);
		distance = (int64_t)(resv - cons);
		if (unlikely(distance < 0)) {
			static unsigned int repair_reports;
			uint64_t expected = resv;

			if (__atomic_compare_exchange_n(&ctrl->resv_idx, &expected,
							cons, 0, __ATOMIC_ACQ_REL,
							__ATOMIC_ACQUIRE)) {
				unsigned int report = __atomic_fetch_add(
					&repair_reports, 1, __ATOMIC_RELAXED);

				if (report < 16)
					fprintf(stderr,
						"SRM reserve cursor repair: slot=%u "
						"kernel_qpn=%u ctrl=%p resv=%llu "
						"cons=%llu lag=%llu\n",
						ctrl_slot_idx, kernel_qpn,
						(void *)ctrl,
						(unsigned long long)resv,
						(unsigned long long)cons,
						(unsigned long long)(cons - resv));
			}
			continue;
		}
		occupancy = (uint64_t)distance;
		if (stats_enabled && occupancy > stats->max_occupancy)
			stats->max_occupancy = occupancy;
		if (occupancy < limit) {
			resv = __atomic_fetch_add(&ctrl->resv_idx, 1,
						  __ATOMIC_RELAXED);
			if (slot)
				*slot = resv;
			if (cons_out)
				*cons_out = cons;
			if (stats_enabled) {
				stats->calls++;
				stats->cycles += rdtsc() - stat_start;
				stats->waited += attempt != 0;
				stats->retries += attempt;
			}
			return 0;
		}

		now_ns = srm_monotonic_ns();
		if (!start_ns)
			start_ns = now_ns;
		else if (now_ns - start_ns >= SRM_RESERVE_MAX_WAIT_NS) {
			static unsigned int timeout_reports;
			unsigned int report = __atomic_fetch_add(&timeout_reports, 1,
								    __ATOMIC_RELAXED);

			if (report < 16)
				fprintf(stderr,
					"SRM reserve timeout: slot=%u kernel_qpn=%u "
					"ctrl=%p wqe_cnt=%u resv=%llu "
					"cons=%llu occupancy=%llu limit=%llu "
					"ready=%llu db_tail=%llu db_owner=%u\n",
					ctrl_slot_idx, kernel_qpn, (void *)ctrl,
					wqe_cnt, (unsigned long long)resv,
					(unsigned long long)cons,
					(unsigned long long)occupancy,
					(unsigned long long)limit,
					(unsigned long long)__atomic_load_n(
						&ctrl->ready_idx, __ATOMIC_ACQUIRE),
					(unsigned long long)__atomic_load_n(
						&ctrl->db_tail, __ATOMIC_ACQUIRE),
					__atomic_load_n(&ctrl->db_owner,
							__ATOMIC_ACQUIRE));
			if (stats_enabled) {
				stats->calls++;
				stats->cycles += rdtsc() - stat_start;
				stats->waited++;
				stats->retries += attempt;
				stats->timeouts++;
				srm_maybe_report_reserve_stats();
			}
			return ENOMEM;
		}

		srm_queue_backoff(attempt,
				  SRM_RESERVE_MAX_WAIT_NS - (now_ns - start_ns));
		if (attempt != UINT_MAX)
			attempt++;
	}
}

static inline void srm_mark_wqe_ready(struct mlx5_sq_ctrl_page *ctrl,
				      uint64_t *publish_token,
				      uint32_t publish_depth,
				      uint32_t usr_rc_cnt, uint64_t slot,
				      int phase_stats)
{
	uint32_t mask;
	uint64_t token;
	uint64_t start = 0;
	uint64_t before_store = 0;

	if (phase_stats)
		start = rdtsc();

	mask = publish_depth - 1;
	token = mlx5_srm_publish_token(slot, usr_rc_cnt);

	if (phase_stats) {
		before_store = rdtsc();
		srm_reserve_stats.ready_token_cycles += before_store - start;
	}

	__atomic_store_n(&publish_token[slot & mask], token, __ATOMIC_RELEASE);

#if MLX5_SRM_ENABLE_READY_FASTPATH
	/*
	 * Every reservation contributes exactly once after its WQE and publish
	 * token are visible.  ACQ_REL chains concurrent producers so an acquire
	 * load that observes ready_idx == resv_idx also observes every completed
	 * WQE in that reservation snapshot.
	 */
	__atomic_fetch_add(&ctrl->ready_idx, 1, __ATOMIC_ACQ_REL);
#else
	(void)ctrl;
#endif

	if (phase_stats)
		srm_reserve_stats.ready_store_cycles += rdtsc() - before_store;
}

static inline uint32_t
srm_claim_direct_db_credit(struct mlx5_sq_ctrl_page *credit,
			   uint32_t requested)
{
	uint64_t issued;
	uint64_t completed;
	uint64_t limit;
	uint64_t outstanding;
	uint32_t granted;

	while (requested) {
		issued = __atomic_load_n(&credit->issued_total, __ATOMIC_ACQUIRE);
		completed = __atomic_load_n(&credit->completed_total,
					    __ATOMIC_ACQUIRE);
		limit = __atomic_load_n(&credit->credit_limit, __ATOMIC_ACQUIRE);
		if (unlikely(completed > issued || !limit))
			return 0;
		outstanding = issued - completed;
		if (outstanding >= limit)
			return 0;
		granted = min_t(uint64_t, requested, limit - outstanding);
		if (__atomic_compare_exchange_n(&credit->issued_total, &issued,
						issued + granted, false,
						__ATOMIC_ACQ_REL,
						__ATOMIC_ACQUIRE))
			return granted;
	}

	return 0;
}

static inline void
srm_release_direct_db_credit(struct mlx5_sq_ctrl_page *credit,
			     uint32_t released)
{
	if (released)
		__atomic_fetch_sub(&credit->issued_total, released,
				   __ATOMIC_ACQ_REL);
}

static inline void srm_direct_ring_db(
	struct mlx5_srm_mapping_bundle *mapping,
	struct mlx5_sq_ctrl_page *ctrl_page, uint64_t new_tail,
	struct mlx5_wqe_ctrl_seg *last_ctrl)
{
	uint32_t bf_offset = __atomic_load_n(&ctrl_page->bf_offset,
					 __ATOMIC_RELAXED);

	udma_to_device_barrier();
	mapping->farm_db[MLX5_SND_DBR] = htobe32((uint32_t)new_tail);
	udma_to_device_barrier();

	mmio_wc_start();
	mmio_write64_be(mapping->farm_uar_reg + bf_offset,
			*(__be64 *)last_ctrl);
	mmio_flush_writes();
	__atomic_store_n(&ctrl_page->bf_offset,
			 bf_offset ^ mapping->farm_bf_buf_size,
			 __ATOMIC_RELAXED);
}

static inline void
srm_publish_kernel_hot_hint(struct mlx5_srm_mapping_bundle *mapping)
{
	/*
	 * The low 16 bits identify the global KQP/control slot.  The upper bits
	 * change on every fallback so repeated hints for the same IP are visible
	 * without an atomic read/modify/write or a syscall.
	 */
	uint64_t hint = (rdtsc() << 16) | (mapping->slot_idx & 0xffffU);

	__atomic_store_n(&mapping->farm_credit_ctrl->latest_hot_hint, hint,
			 __ATOMIC_RELEASE);
}

/* db_owner is held and the entire selected prefix will be doorbelled. */
static inline void mlx5_srm_adaptive_commit_db(
	struct mlx5_sq_ctrl_page *ctrl, uint64_t *publish, uint32_t depth,
	uint64_t tail, uint32_t sent, struct mlx5_wqe_ctrl_seg *last)
{
	uint64_t *prefix = publish + depth;
	uint64_t bytes = ctrl->adaptive_posted_bytes;
	uint8_t before = last->fm_ce_se;
	uint32_t j;

	for (j = 0; j < sent; ++j) {
		uint32_t index = (tail + j) & (depth - 1);

		bytes += prefix[index];
		prefix[index] = bytes;
	}
	ctrl->adaptive_posted_bytes = bytes;
	/* Reclamation is independent of application signaling. A real
	 * transport completion at every DB tail covers silent old lanes;
	 * no application completion marker is added. XOR preserves optional
	 * WQE signatures without having to rescan the complete WQE. */
	last->fm_ce_se |= MLX5_WQE_CTRL_CQ_UPDATE;
	last->signature ^= before ^ last->fm_ce_se;
}

static inline void srm_try_direct_user_db(
	struct mlx5_srm_mapping_bundle *mapping,
	struct mlx5_sq_ctrl_page *ctrl_page, uint64_t *publish_token,
	uint32_t publish_depth, struct mlx5_wq *wq, uint32_t kernel_qpn,
	uint64_t published_slot)
{
	struct srm_direct_db_stats *stats = &srm_direct_db_stats;
	struct mlx5_wqe_ctrl_seg *last_ctrl = NULL;
	uint64_t tail;
	uint64_t resv;
	int64_t pending;
	uint64_t target_tail = 0;
	uint32_t max_batch;
	uint32_t claimed;
	uint32_t sent = 0;
	uint32_t expected = MLX5_SRM_DB_OWNER_FREE;
	int stats_enabled;
	bool require_full_prefix;
	bool notify_kernel_hot = false;

	if (unlikely(!mapping || !mapping->farm_credit_ctrl ||
		     !mapping->farm_uar_reg || !mapping->farm_db))
		return;
	stats_enabled = srm_direct_db_stats_begin(mapping, ctrl_page, stats);

	/* Only the producer that closes the current head gap attempts ownership. */
	tail = __atomic_load_n(&ctrl_page->db_tail, __ATOMIC_ACQUIRE);
	resv = __atomic_load_n(&ctrl_page->resv_idx, __ATOMIC_ACQUIRE);
	require_full_prefix = published_slot != tail;
	/*
	 * Preserve the immediate head-producer path, but let later producers
	 * periodically help drain this KQP.  Qualify a helper using its own
	 * reservation endpoint rather than the concurrently moving resv_idx.
	 */
	if (require_full_prefix) {
		if (stats_enabled)
			stats->not_head++;
		if ((published_slot + 1) &
		    (MLX5_SRM_DIRECT_DB_HELP_STRIDE - 1))
			return;
	}
	if (!__atomic_compare_exchange_n(&ctrl_page->db_owner, &expected,
					     MLX5_SRM_DB_OWNER_USER, false,
					     __ATOMIC_ACQUIRE,
					     __ATOMIC_RELAXED)) {
		if (stats_enabled)
			stats->owner_busy++;
		return;
	}
	if (stats_enabled)
		stats->owner_acquired++;

	tail = __atomic_load_n(&ctrl_page->db_tail, __ATOMIC_ACQUIRE);
	resv = __atomic_load_n(&ctrl_page->resv_idx, __ATOMIC_ACQUIRE);
	pending = (int64_t)(resv - tail);
	if (unlikely(pending <= 0)) {
		if (stats_enabled)
			stats->no_pending++;
		goto out_unlock;
	}

	if (require_full_prefix) {
		int64_t target_pending =
			(int64_t)((published_slot + 1) - tail);

		/*
		 * A stride helper is useful only when it can close the whole prefix
		 * through its own reservation.  Never let it ring a short DB that
		 * steals part of the kernel's accumulated batch.
		 */
		if (unlikely(target_pending <= 0 ||
			     (uint64_t)target_pending > UINT32_MAX)) {
			if (stats_enabled)
				stats->no_pending++;
			goto out_unlock;
		}
		target_tail = published_slot + 1;
		max_batch = (uint32_t)target_pending;
	} else {
		max_batch = min_t(uint64_t, mapping->farm_direct_db_batch,
				  (uint64_t)pending);
	}
	/*
	 * Reserve shared outstanding credit before touching publish tokens or
	 * WQEs.  The old order scanned a ready prefix first and then discovered
	 * that the worker window was full, wasting the whole scan while holding
	 * db_owner.  As in the kernel fallback path, unused credit is returned
	 * after the scan.
	 */
	claimed = srm_claim_direct_db_credit(mapping->farm_credit_ctrl,
					     max_batch);
	if (!claimed) {
		if (stats_enabled)
			stats->credit_stalls++;
		goto out_unlock;
	}
	if (claimed < max_batch) {
		if (stats_enabled)
			stats->partial_credit++;
		if (require_full_prefix) {
			srm_release_direct_db_credit(mapping->farm_credit_ctrl,
						     claimed);
			goto out_unlock;
		}
	}

	if (stats_enabled)
		stats->scan_calls++;
	while (sent < claimed) {
		uint64_t post = tail + sent;
		uint32_t idx = post & (wq->wqe_cnt - 1);
		uint64_t token = __atomic_load_n(
			&publish_token[idx & (publish_depth - 1)],
			__ATOMIC_ACQUIRE);
		struct mlx5_wqe_ctrl_seg *wqe_ctrl;
		uint32_t opmod_idx_opcode;
		uint32_t qpn_ds;

		if (((token >> MLX5_SRM_PUBLISH_USR_BITS) &
		     MLX5_SRM_PUBLISH_SEQ_MASK) !=
		    ((post + 1) & MLX5_SRM_PUBLISH_SEQ_MASK))
			break;
		if (mapping->adaptive_pinned &&
		    mlx5_srm_adaptive_gate(mapping, ctrl_page, publish_token,
					   publish_depth, post) <= 0)
			break;
		wqe_ctrl = mapping->sq_map +
			((size_t)idx << wq->wqe_shift);
		opmod_idx_opcode = be32toh(
			__atomic_load_n(&wqe_ctrl->opmod_idx_opcode,
					__ATOMIC_RELAXED));
		qpn_ds = be32toh(__atomic_load_n(&wqe_ctrl->qpn_ds,
						 __ATOMIC_RELAXED));
		if (unlikely((uint16_t)(opmod_idx_opcode >> 8) !=
			     (uint16_t)post || (qpn_ds >> 8) != kernel_qpn))
			break;
		last_ctrl = wqe_ctrl;
		sent++;
	}
	if (stats_enabled)
		stats->scan_ready_wqes += sent;
	if (!sent) {
		if (stats_enabled)
			stats->no_ready++;
		srm_release_direct_db_credit(mapping->farm_credit_ctrl, claimed);
		goto out_unlock;
	}
	if (require_full_prefix && sent != claimed) {
		/* A hole before the helper's own slot: publish nothing. */
		srm_release_direct_db_credit(mapping->farm_credit_ctrl, claimed);
		notify_kernel_hot = true;
		goto out_unlock;
	}
	if (sent < claimed)
		srm_release_direct_db_credit(mapping->farm_credit_ctrl,
					     claimed - sent);

	/* A failed speculative helper scan must not convert lengths. */
	if (mapping->adaptive_pinned)
		mlx5_srm_adaptive_commit_db(ctrl_page, publish_token,
					    publish_depth, tail, sent, last_ctrl);
	if (require_full_prefix)
		assert(tail + sent == target_tail);
	srm_direct_ring_db(mapping, ctrl_page,
			   require_full_prefix ? target_tail : tail + sent,
			   last_ctrl);
	__atomic_store_n(&ctrl_page->db_tail,
			 require_full_prefix ? target_tail : tail + sent,
			 __ATOMIC_RELEASE);
	if (stats_enabled) {
		stats->db_calls++;
		stats->db_wqes += sent;
		if (sent > stats->db_max)
			stats->db_max = sent;
	}

out_unlock:
	__atomic_store_n(&ctrl_page->db_owner, MLX5_SRM_DB_OWNER_FREE,
			 __ATOMIC_RELEASE);
	/* Publish only after releasing db_owner so the scheduler never observes
	 * a freshly-hot IP that is still owned by this userspace producer. */
	if (notify_kernel_hot)
		srm_publish_kernel_hot_hint(mapping);
}

//dosen't write bf reg
static inline void fc_post_send_db(struct mlx5_qp *qp, struct mlx5_bf *bf,
				int nreq, int inl, int size, void *ctrl){

	
	struct mlx5_context *ctx;
	if (unlikely(!nreq))
		return;

	qp->sq.head += nreq;

	/*
	 * Make sure that descriptors are written before
	 * updating doorbell record and ringing the doorbell
	 */
	udma_to_device_barrier();
	if (qp->db)
		qp->db[MLX5_SND_DBR] = htobe32(qp->sq.cur_post & 0xffff);

	// /* Make sure that the doorbell write happens before the memcpy
	//  * to WC memory below
	//  */

	mmio_wc_start();
}

void print_wqe_info(void *seg, size_t size) {
    int exp_sz;

    exp_sz = sizeof(struct mlx5_wqe_ctrl_seg) +
             sizeof(struct mlx5_wqe_xrc_seg) +
             sizeof(struct mlx5_wqe_raddr_seg) +
             sizeof(struct mlx5_wqe_data_seg);

    printf("Expected size is %zu, real size is %zu\n", exp_sz, size);

    // Parse and print the WQE segments
    struct mlx5_wqe_ctrl_seg *ctrl_seg = (struct mlx5_wqe_ctrl_seg *)seg;
    printf("Control Segment:\n");
    printf("  opmod_idx_opcode: 0x%x\n", ntohl(ctrl_seg->opmod_idx_opcode));
    printf("  qpn_ds: 0x%x\n", ntohl(ctrl_seg->qpn_ds));
    printf("  signature: 0x%x\n", ctrl_seg->signature);
    printf("  dci_stream_channel_id: 0x%x\n", ntohs(ctrl_seg->dci_stream_channel_id));
    printf("  fm_ce_se: 0x%x\n", ctrl_seg->fm_ce_se);
    printf("  imm: 0x%x\n", ntohl(ctrl_seg->imm));

    struct mlx5_wqe_xrc_seg *xrc_seg = (struct mlx5_wqe_xrc_seg *)((char *)seg + sizeof(struct mlx5_wqe_ctrl_seg));
    printf("XRC Segment:\n");
    printf("  xrc_srqn: 0x%x\n", ntohl(xrc_seg->xrc_srqn));

    struct mlx5_wqe_raddr_seg *raddr_seg = (struct mlx5_wqe_raddr_seg *)((char *)xrc_seg + sizeof(struct mlx5_wqe_xrc_seg));
    printf("RADDR Segment:\n");
    printf("  raddr: 0x%lx\n", be64toh(raddr_seg->raddr));
    printf("  rkey: 0x%x\n", ntohl(raddr_seg->rkey));

    struct mlx5_wqe_data_seg *data_seg = (struct mlx5_wqe_data_seg *)((char *)raddr_seg + sizeof(struct mlx5_wqe_raddr_seg));
    printf("Data Segment:\n");
    printf("  byte_count: 0x%x\n", ntohl(data_seg->byte_count));
    printf("  lkey: 0x%x\n", ntohl(data_seg->lkey));
    printf("  addr: 0x%lx\n", be64toh(data_seg->addr));
}


static inline int _mlx5_post_send(struct ibv_qp *ibqp, struct ibv_send_wr *wr,
				  struct ibv_send_wr **bad_wr
#if MLX5_RC_POST_SEND_STATS
				  , uint64_t rc_post_start
#endif
				  )
{
#if MLX5_RC_POST_SEND_STATS
	uint64_t rc_queued = 0;
	uint64_t rc_db_done = 0;
#endif
	struct mlx5_qp *qp = to_mqp(ibqp);
	void *seg;
	struct mlx5_wqe_eth_seg *eseg;
	struct mlx5_wqe_ctrl_seg *ctrl = NULL;
	struct mlx5_wqe_data_seg *dpseg;
	struct mlx5_sg_copy_ptr sg_copy_ptr = {.index = 0, .offset = 0};
	struct ibv_send_wr_q *wrq;
	int nreq;
	int inl = 0;
	int err = 0;
	int size = 0;
	int i;
	unsigned idx;
	uint8_t opmod = 0;
	struct mlx5_bf *bf;
	void *qend;
	uint32_t mlx5_opcode;
	struct mlx5_wqe_xrc_seg *xrc = NULL;
	uint8_t fence;
	uint8_t next_fence;
	uint32_t max_tso = 0;
	FILE *fp; /* The compiler ignores in non-debug mode */
	uint32_t imm;
	bool xrc_wqe;

	uint64_t wr_id;
	bool srm_fast = qp->srm_fast_ready;
	/* A stream's data writer and receive-side ACK producer can post to
	 * the same logical QP concurrently. Protect its cur_post/markers while
	 * retaining the existing lock-free policy for non-ordered MPI QPs. */
	bool lock_sq = !srm_fast || qp->srm_adaptive ||
		(qp->flags & MLX5_QP_FLAGS_HOLLOW_ORDERED);
	int phase_stats =
		qp->hollow_rc && qp->sender_side && srm_stats_is_enabled();
	uint64_t phase_start = phase_stats ? rdtsc() : 0;
	uint64_t build_start = 0;
	uint64_t publish_start = 0;
	uint64_t total_start = phase_start;
	uint64_t iter_start = phase_start;
	uint64_t reserve_start = 0;
	uint64_t reserve_done = 0;
	uint64_t post_publish_start = 0;
	uint64_t cleanup_start = 0;
	uint64_t cleanup_done = 0;
	bf = qp->bf;
	qend = qp->sq.qend;
	fp = to_mctx(ibqp->context)->dbg_fp;
	/* Growing the retained peer pool may require mmap/control commands.
	 * Never hold the logical SQ spinlock while doing that setup work. */
	if (unlikely(qp->srm_adaptive && (err = mlx5_srm_adaptive_refresh(qp)))) {
		if (bad_wr)
			*bad_wr = wr;
		return err;
	}
retry_route:
	if (qp->srm_adaptive)
		err = mlx5_srm_adaptive_lock_route(qp);
	else if (lock_sq)
		mlx5_spin_lock(&qp->sq.lock);
	if (phase_stats && lock_sq)
		srm_reserve_stats.lock_cycles += rdtsc() - phase_start;

	if (unlikely(qp->srm_adaptive && err)) {
		if (bad_wr)
			*bad_wr = wr;
		/* lock_route has already released the SQ lock on failure. */
		if (err == EAGAIN && qp->srm_peer) {
			struct mlx5_sq_ctrl_page *master = &((struct mlx5_sq_ctrl_page *)
				to_mctx(ibqp->context)->srm_ctrl_map)[qp->srm_peer->master_slot];

			if (__atomic_load_n(&master->adaptive_capacity, __ATOMIC_ACQUIRE) >
			    __atomic_load_n(&qp->srm_peer->mapped_count, __ATOMIC_ACQUIRE)) {
				err = mlx5_srm_adaptive_refresh(qp);
				if (!err)
					goto retry_route;
			}
		}
		return err;
	}

	next_fence = qp->fm_cache;
	if (unlikely(qp->hollow_rc && qp->sender_side && !srm_fast)) {
		if (bad_wr)
			*bad_wr = wr;
		if (lock_sq)
			mlx5_spin_unlock(&qp->sq.lock);
		return EINVAL;
	}
	//uint64_t sq_rdmacore_addr=qp->sq_start;
	// printf("用户态sq地址:%p\n",sq_rdmacore_addr);
	// printf("用户态qpn:%d\n",ibqp->qp_num);

	struct ibv_send_wr *st_wr = wr;

	for (nreq = 0; wr; ++nreq, wr = wr->next) {
		uint64_t slot = 0;
		uint64_t cons = 0;
		struct mlx5_wq *post_wq = &qp->sq;
		void *post_sq_start = qp->sq_start;
		struct mlx5_sq_ctrl_page *post_ctrl = qp->sq_ctrl;
		uint64_t *post_publish_token = qp->sq_publish_token;
		uint32_t post_publish_depth = qp->sq_publish_depth;
		uint32_t post_kernel_qpn = qp->srm_kernel_qpn;
		uint32_t post_ctrl_slot_idx = qp->sq_ctrl_slot_idx;
		struct mlx5_srm_mapping_bundle *post_mapping = qp->srm_mapping;
		bool srm_signaled;

		if (qp->srm_adaptive &&
		    (err = mlx5_srm_adaptive_validate_wr(wr, qp->sq.qp_state_max_gs))) {
			if (bad_wr)
				*bad_wr = wr;
			goto out;
		}

		/* Ordered byte streams must never stripe one logical QP across
		 * independent small/large transport QPs. Ordinary/MPI defaults stay
		 * size-aware; the policy is captured once when creating the QP. */
		if (srm_fast && !(qp->flags & MLX5_QP_FLAGS_HOLLOW_ORDERED) && qp->srm_large_fast_ready &&
		    qp->srm_large_msg_threshold &&
		    mlx5_srm_wr_data_bytes(wr) >= qp->srm_large_msg_threshold) {
			post_wq = &qp->srm_large_sq;
			post_sq_start = qp->srm_large_sq_start;
			post_ctrl = qp->srm_large_sq_ctrl;
			post_publish_token = qp->srm_large_sq_publish_token;
			post_publish_depth = qp->srm_large_sq_publish_depth;
			post_kernel_qpn = qp->srm_large_kernel_qpn;
			post_ctrl_slot_idx = qp->srm_large_sq_ctrl_slot_idx;
			post_mapping = qp->srm_large_mapping;
		}
		srm_signaled = srm_fast &&
			((wr->send_flags & IBV_SEND_SIGNALED) ||
			 (qp->sq_signal_bits & MLX5_WQE_CTRL_CQ_UPDATE));
		if (srm_signaled &&
		    unlikely((err = mlx5_srm_ensure_completion_space(qp)))) {
			if (bad_wr)
				*bad_wr = wr;
			goto out;
		}

		if (srm_fast) {
			if (phase_stats) {
				reserve_start = rdtsc();
				srm_reserve_stats.pre_reserve_cycles +=
					reserve_start - iter_start;
			}
			if (qp->srm_adaptive)
				err = srm_reserve_wqe_nonblocking(post_ctrl,
					post_wq->wqe_cnt, &slot, &cons);
			else
				err = srm_reserve_wqe_blocking(post_ctrl,
					post_wq->wqe_cnt, post_ctrl_slot_idx,
					post_kernel_qpn, &slot, &cons);
			if (err) {
				if (bad_wr)
					*bad_wr = wr;
				goto out;
			}
			if (phase_stats)
				reserve_done = rdtsc();
			post_wq->cur_post = slot;
			post_wq->tail = cons;
			if (phase_stats) {
				build_start = rdtsc();
				srm_reserve_stats.post_reserve_cycles +=
					build_start - reserve_done;
			}
		}
		if (phase_stats && !srm_fast)
			build_start = rdtsc();
		wr_id = wr->wr_id;//for debug
		if (unlikely(wr->opcode < 0 ||
		    wr->opcode >= sizeof mlx5_ib_opcode / sizeof mlx5_ib_opcode[0])) {
			mlx5_dbg(fp, MLX5_DBG_QP_SEND, "bad opcode %d\n", wr->opcode);
			err = EINVAL;
			*bad_wr = wr;
			goto out;
		}

		if (!srm_fast &&
		    unlikely(mlx5_wq_overflow(&qp->sq, nreq,
				      to_mcq(qp->ibv_qp->send_cq)))) {
			mlx5_dbg(fp, MLX5_DBG_QP_SEND, "work queue overflow\n");
			printf("work queue overflow, head:%u,tail:%u,max_post:%u\n",qp->sq.head,qp->sq.tail,qp->sq.max_post);
			err = ENOMEM;
			*bad_wr = wr;
			goto out;
		}

		if (ibqp->qp_type!=IBV_QPT_SRM&&unlikely(wr->num_sge > qp->sq.qp_state_max_gs)) {
			mlx5_dbg(fp, MLX5_DBG_QP_SEND, "max gs exceeded %d (max = %d)\n",
				 wr->num_sge, qp->sq.max_gs);
			err = ENOMEM;
			*bad_wr = wr;
			goto out;
		}
		// if(ibqp->qp_type == IBV_QPT_SRM){
		// 	idx =qp->sq.cur_post&(qp->sq.wqe_cnt - 1);
		// 	seg = (qp->sq_start + sizeof(struct ibv_send_wr_q)*idx);
		// 	wrq = (struct ibv_send_wr_q *)seg;
		// 	wrq->opcode = wr->opcode;
		// 	wrq->send_flags = wr->send_flags;
		// 	wrq->imm_data = wr->imm_data;
		// 	memcpy(&wrq->wr,&wr->wr,sizeof(wr->wr));
		// 	memcpy(&wrq->qp_type,&wr->qp_type,sizeof(wr->qp_type));
		// 	memcpy(&wrq->sge,&wr->sg_list[0],sizeof(struct ibv_sge));
		// 	//printf("用户态驱动中，wrq sge addr: %p, wr remote addr : %p\n",wrq->sge.addr,wr->wr.rdma.remote_addr);
		// 	qp->sq.cur_post++;
		// 	qp->sq.wqe_head[idx] = qp->sq.head + nreq;//don't know why
		// 	qp->sq.head++;
		// 	wrq->wr_id = 1;
		// 	continue;
		// }

		if (wr->send_flags & IBV_SEND_FENCE)
			fence = MLX5_WQE_CTRL_FENCE;
		else
			fence = next_fence;
		next_fence = 0;
		idx = post_wq->cur_post & (post_wq->wqe_cnt - 1);
		ctrl = seg = mlx5_get_send_wqe_from(post_sq_start, post_wq, idx);
		qend = post_wq->qend;

		*(uint32_t *)(seg + 8) = 0;
		ctrl->imm = send_ieth(wr);
		ctrl->fm_ce_se = qp->sq_signal_bits | fence |
			(wr->send_flags & IBV_SEND_SIGNALED ?
			 MLX5_WQE_CTRL_CQ_UPDATE : 0) |
			(wr->send_flags & IBV_SEND_SOLICITED ?
			 MLX5_WQE_CTRL_SOLICITED : 0);

		seg += sizeof *ctrl;
		size = sizeof *ctrl / 16;
		if (!srm_fast)
			qp->sq.wr_data[idx] = 0;
		else
			post_wq->wr_data[idx] = 0;

		xrc_wqe = ibqp->qp_type == IBV_QPT_SRM ||
			  ibqp->qp_type == IBV_QPT_XRC_SEND ||
			  (ibqp->qp_type == IBV_QPT_RC && qp->hollow_rc);
		if (xrc_wqe && unlikely(wr->opcode != IBV_WR_BIND_MW &&
					 wr->opcode != IBV_WR_LOCAL_INV)) {
			xrc = seg;
			xrc->xrc_srqn = htobe32(wr->qp_type.xrc.remote_srqn);
			seg += sizeof(*xrc);
			size += sizeof(*xrc) / 16;
		}

		switch (ibqp->qp_type) {
		case IBV_QPT_SRM:
		case IBV_QPT_XRC_SEND:
		case IBV_QPT_RC:
			switch (wr->opcode) {
			case IBV_WR_RDMA_READ:
			case IBV_WR_RDMA_WRITE:
			case IBV_WR_RDMA_WRITE_WITH_IMM:
				set_raddr_seg(seg, wr->wr.rdma.remote_addr,
					      wr->wr.rdma.rkey);
				seg  += sizeof(struct mlx5_wqe_raddr_seg);
				size += sizeof(struct mlx5_wqe_raddr_seg) / 16;
				break;

			case IBV_WR_ATOMIC_CMP_AND_SWP:
			case IBV_WR_ATOMIC_FETCH_AND_ADD:
				if (unlikely(!qp->atomics_enabled)) {
					mlx5_dbg(fp, MLX5_DBG_QP_SEND, "atomic operations are not supported\n");
					err = EOPNOTSUPP;
					*bad_wr = wr;
					goto out;
				}
				set_raddr_seg(seg, wr->wr.atomic.remote_addr,
					      wr->wr.atomic.rkey);
				seg  += sizeof(struct mlx5_wqe_raddr_seg);

				set_atomic_seg(seg, wr->opcode,
					       wr->wr.atomic.swap,
					       wr->wr.atomic.compare_add);
				seg  += sizeof(struct mlx5_wqe_atomic_seg);

				size += (sizeof(struct mlx5_wqe_raddr_seg) +
				sizeof(struct mlx5_wqe_atomic_seg)) / 16;
				break;

			case IBV_WR_BIND_MW:
				next_fence = MLX5_WQE_CTRL_INITIATOR_SMALL_FENCE;
				ctrl->imm = htobe32(wr->bind_mw.mw->rkey);
				err = set_bind_wr(qp, wr->bind_mw.mw->type,
						  wr->bind_mw.rkey,
						  &wr->bind_mw.bind_info,
						  ibqp->qp_num, &seg, &size);
				if (err) {
					*bad_wr = wr;
					goto out;
				}

				post_wq->wr_data[idx] = IBV_WC_BIND_MW;
				break;
			case IBV_WR_LOCAL_INV: {
				struct ibv_mw_bind_info	bind_info = {};

				next_fence = MLX5_WQE_CTRL_INITIATOR_SMALL_FENCE;
				ctrl->imm = htobe32(wr->invalidate_rkey);
				err = set_bind_wr(qp, IBV_MW_TYPE_2, 0,
						  &bind_info, ibqp->qp_num,
						  &seg, &size);
				if (err) {
					*bad_wr = wr;
					goto out;
				}

				post_wq->wr_data[idx] = IBV_WC_LOCAL_INV;
				break;
			}

			default:
				break;
			}
			break;

		case IBV_QPT_UC:
			switch (wr->opcode) {
			case IBV_WR_RDMA_WRITE:
			case IBV_WR_RDMA_WRITE_WITH_IMM:
				set_raddr_seg(seg, wr->wr.rdma.remote_addr,
					      wr->wr.rdma.rkey);
				seg  += sizeof(struct mlx5_wqe_raddr_seg);
				size += sizeof(struct mlx5_wqe_raddr_seg) / 16;
				break;
			case IBV_WR_BIND_MW:
				next_fence = MLX5_WQE_CTRL_INITIATOR_SMALL_FENCE;
				ctrl->imm = htobe32(wr->bind_mw.mw->rkey);
				err = set_bind_wr(qp, wr->bind_mw.mw->type,
						  wr->bind_mw.rkey,
						  &wr->bind_mw.bind_info,
						  ibqp->qp_num, &seg, &size);
				if (err) {
					*bad_wr = wr;
					goto out;
				}

				post_wq->wr_data[idx] = IBV_WC_BIND_MW;
				break;
			case IBV_WR_LOCAL_INV: {
				struct ibv_mw_bind_info	bind_info = {};

				next_fence = MLX5_WQE_CTRL_INITIATOR_SMALL_FENCE;
				ctrl->imm = htobe32(wr->invalidate_rkey);
				err = set_bind_wr(qp, IBV_MW_TYPE_2, 0,
						  &bind_info, ibqp->qp_num,
						  &seg, &size);
				if (err) {
					*bad_wr = wr;
					goto out;
				}

				post_wq->wr_data[idx] = IBV_WC_LOCAL_INV;
				break;
			}

			default:
				break;
			}
			break;

		case IBV_QPT_UD:
			set_datagram_seg(seg, wr);
			seg  += sizeof(struct mlx5_wqe_datagram_seg);
			size += sizeof(struct mlx5_wqe_datagram_seg) / 16;
			if (unlikely((seg == qend)))
				seg = mlx5_get_send_wqe_from(post_sq_start,
							      post_wq, 0);

			if (unlikely(qp->flags & MLX5_QP_FLAGS_USE_UNDERLAY)) {
				err = mlx5_post_send_underlay(qp, wr, &seg, &size, &sg_copy_ptr);
				if (unlikely(err)) {
					*bad_wr = wr;
					goto out;
				}
			}
			break;

		case IBV_QPT_RAW_PACKET:
			memset(seg, 0, sizeof(struct mlx5_wqe_eth_seg));
			eseg = seg;

			if (wr->send_flags & IBV_SEND_IP_CSUM) {
				if (!(qp->qp_cap_cache & MLX5_CSUM_SUPPORT_RAW_OVER_ETH)) {
					err = EINVAL;
					*bad_wr = wr;
					goto out;
				}

				eseg->cs_flags |= MLX5_ETH_WQE_L3_CSUM | MLX5_ETH_WQE_L4_CSUM;
			}

			if (wr->opcode == IBV_WR_TSO) {
				max_tso = qp->max_tso;
				err = set_tso_eth_seg(&seg, wr->tso.hdr,
						      wr->tso.hdr_sz,
						      wr->tso.mss, qp, &size);
				if (unlikely(err)) {
					*bad_wr = wr;
					goto out;
				}

				/* For TSO WR we always copy at least MLX5_ETH_L2_MIN_HEADER_SIZE
				 * bytes of inline header which is included in struct mlx5_wqe_eth_seg.
				 * If additional bytes are copied, 'seg' and 'size' are adjusted
				 * inside set_tso_eth_seg().
				 */

				seg += sizeof(struct mlx5_wqe_eth_seg);
				size += sizeof(struct mlx5_wqe_eth_seg) / 16;
			} else {
				uint32_t inl_hdr_size =
					to_mctx(ibqp->context)->eth_min_inline_size;

				err = copy_eth_inline_headers(ibqp, wr->sg_list,
							      wr->num_sge, seg,
							      &sg_copy_ptr, 1);
				if (unlikely(err)) {
					*bad_wr = wr;
					mlx5_dbg(fp, MLX5_DBG_QP_SEND,
						 "copy_eth_inline_headers failed, err: %d\n",
						 err);
					goto out;
				}

				/* The eth segment size depends on the device's min inline
				 * header requirement which can be 0 or 18. The basic eth segment
				 * always includes room for first 2 inline header bytes (even if
				 * copy size is 0) so the additional seg size is adjusted accordingly.
				 */

				seg += (offsetof(struct mlx5_wqe_eth_seg, inline_hdr) +
						inl_hdr_size) & ~0xf;
				size += (offsetof(struct mlx5_wqe_eth_seg, inline_hdr) +
						inl_hdr_size) >> 4;
			}
			break;

		default:
			break;
		}

		if (wr->send_flags & IBV_SEND_INLINE && wr->num_sge) {
			int uninitialized_var(sz);

			err = set_data_inl_seg(qp, wr, seg, &sz, &sg_copy_ptr);
			if (unlikely(err)) {
				*bad_wr = wr;
				mlx5_dbg(fp, MLX5_DBG_QP_SEND,
					 "inline layout failed, err %d\n", err);
				goto out;
			}
			inl = 1;
			size += sz;
		} else {
			dpseg = seg;
			for (i = sg_copy_ptr.index; i < wr->num_sge; ++i) {
				if (unlikely(dpseg == qend)) {
					seg = mlx5_get_send_wqe_from(post_sq_start,
								      post_wq, 0);
					dpseg = seg;
				}
				if (likely(wr->sg_list[i].length)) {
					if (unlikely(wr->opcode ==
						   IBV_WR_ATOMIC_CMP_AND_SWP ||
						   wr->opcode ==
						   IBV_WR_ATOMIC_FETCH_AND_ADD))
						set_data_ptr_seg_atomic(dpseg, wr->sg_list + i);
					else {
						if (unlikely(wr->opcode == IBV_WR_TSO)) {
							if (max_tso < wr->sg_list[i].length) {
								err = EINVAL;
								*bad_wr = wr;
								goto out;
							}
							max_tso -= wr->sg_list[i].length;
						}
						set_data_ptr_seg(dpseg, wr->sg_list + i,
								 sg_copy_ptr.offset);
					}
					sg_copy_ptr.offset = 0;
					++dpseg;
					size += sizeof(struct mlx5_wqe_data_seg) / 16;
				}
			}
		}

		mlx5_opcode = mlx5_ib_opcode[wr->opcode];
		ctrl->opmod_idx_opcode = htobe32(((post_wq->cur_post & 0xffff) << 8) |
				       mlx5_opcode			 |
				       (opmod << 24));
		{
			uint32_t wqe_qpn = ibqp->qp_num;
			if (srm_fast)
				wqe_qpn = post_kernel_qpn;
			else if (qp->sender_side && qp->srm_kernel_qpn_valid)
				wqe_qpn = qp->srm_kernel_qpn;
			ctrl->qpn_ds = htobe32(size | (wqe_qpn << 8));
			if (srm_fast && xrc_wqe && xrc &&
			    !__atomic_load_n(&srm_wqe_debug_printed,
			                     __ATOMIC_RELAXED) &&
			    to_mctx(ibqp->context)->srm_wqe_debug &&
			    !__atomic_exchange_n(&srm_wqe_debug_printed, 1,
			                         __ATOMIC_RELAXED))
				fprintf(stderr,
					"HOLLOW_WQE_IDENTITY pid=%d logical_qpn=%u kernel_qpn=%u opcode=%d ds=%d wr_srqn=%u wqe_srqn=%u slot=%llu\n",
					getpid(), ibqp->qp_num, wqe_qpn,
					wr->opcode, size,
					wr->qp_type.xrc.remote_srqn,
					be32toh(xrc->xrc_srqn),
					(unsigned long long)slot);
		}

		if (unlikely(qp->wq_sig))
			ctrl->signature = wq_sig(ctrl);

		if (phase_stats) {
			publish_start = rdtsc();
			srm_reserve_stats.build_cycles +=
				publish_start - build_start;
		}
		post_wq->wrid[idx] = wr->wr_id;
		if (srm_fast)
			;
		else
			qp->sq.wqe_head[idx] = qp->sq.head + nreq;
		post_wq->cur_post += DIV_ROUND_UP(size * 16, MLX5_SEND_WQE_BB);
		/* A dispatched event may be polled as soon as the token is visible.
		 * Its immutable marker must already be linked into the CQ. */
		if (srm_signaled && (qp->srm_cq_dispatch || qp->srm_cq_direct))
			mlx5_srm_queue_completion(qp, post_ctrl, slot, wr_id, wr);
		if (qp->srm_adaptive) {
			if (qp->srm_adaptive_has_last && !qp->srm_adaptive_repeat_seen) {
				struct mlx5_sq_ctrl_page *global =
					((struct mlx5_sq_ctrl_page *)to_mctx(ibqp->context)->srm_ctrl_map) +
					qp->srm_peer->master_slot;

				__atomic_fetch_add(&global->adaptive_repeated, 1,
						   __ATOMIC_RELAXED);
				qp->srm_adaptive_repeat_seen = 1;
			}
			mlx5_srm_adaptive_publish(qp, post_publish_token,
				post_publish_depth, slot, mlx5_srm_wr_data_bytes(wr));
		}
		if (srm_fast)
			srm_mark_wqe_ready(post_ctrl, post_publish_token,
					   post_publish_depth,
					   qp->usr_rc_cnt, slot, phase_stats);
		if (MLX5_SRM_ENABLE_DIRECT_USER_DB && srm_fast)
			srm_try_direct_user_db(post_mapping, post_ctrl,
					       post_publish_token,
					       post_publish_depth, post_wq,
					       post_kernel_qpn, slot);
		if (srm_signaled && !qp->srm_cq_dispatch && !qp->srm_cq_direct)
			mlx5_srm_queue_completion(qp, post_ctrl, slot, wr_id, wr);
		if (phase_stats)
		{
			post_publish_start = rdtsc();
			srm_reserve_stats.publish_cycles +=
				post_publish_start - publish_start;
		}

		if (ibqp->qp_type == IBV_QPT_RC) {
			uint64_t ctrl_wr_id = *(__be64 *)ctrl;

			if (!qp->hollow_rc)
				wr->wr_id = ctrl_wr_id;
		}
		
 
#ifdef MLX5_DEBUG
		if (mlx5_debug_mask & MLX5_DBG_QP_SEND)
			dump_wqe(to_mctx(ibqp->context), idx, size, qp);
#endif

		rdma_tracepoint(rdma_core_mlx5, post_send,
				ibqp->context->device->name,
				ibqp->qp_num,
				(char *)ibv_wr_opcode_str(wr->opcode),
				wr->num_sge);
		if (phase_stats) {
			iter_start = rdtsc();
			srm_reserve_stats.post_publish_cycles +=
				iter_start - post_publish_start;
		}
	}

out:
	if (phase_stats)
		cleanup_start = rdtsc();
	qp->fm_cache = next_fence;
	if (!err && !(qp->hollow_rc && qp->sender_side)) {
#if MLX5_RC_POST_SEND_STATS
		/* All WR descriptors and cur_post are ready. The second phase
		 * includes the DB helper's SQ-head update, ordering barrier,
		 * DB record, BF lock/MMIO and write-combining flush.
		 */
		if (rc_post_start && nreq > 0)
			rc_queued = mlx5_rc_post_stats_cycles();
#endif
		if (ibqp->qp_type == IBV_QPT_RC && qp->sender_side)
			fc_post_send_db(qp, bf, nreq, inl, size, ctrl);
		else
			post_send_db(qp, bf, nreq, inl, size, ctrl);
#if MLX5_RC_POST_SEND_STATS
		if (rc_queued)
			rc_db_done = mlx5_rc_post_stats_cycles();
#endif
	}
	//st_wr->wr_id = rdtsc();
	if (phase_stats) {
		cleanup_done = rdtsc();
		srm_reserve_stats.cleanup_cycles += cleanup_done - cleanup_start;
	}

	if (phase_stats && lock_sq)
		phase_start = rdtsc();
	if (lock_sq)
		mlx5_spin_unlock(&qp->sq.lock);
	if (phase_stats) {
		if (lock_sq)
			srm_reserve_stats.unlock_cycles += rdtsc() - phase_start;
		srm_reserve_stats.total_cycles += rdtsc() - total_start;
		srm_reserve_stats.phase_calls += nreq;
		srm_maybe_report_reserve_stats();
	}
#if MLX5_RC_POST_SEND_STATS
	if (rc_db_done)
		mlx5_rc_post_stats_record(rc_post_start, rc_queued, rc_db_done, nreq);
#endif

	return err;
}

int mlx5_post_send(struct ibv_qp *ibqp, struct ibv_send_wr *wr,
		   struct ibv_send_wr **bad_wr)
{
	struct mlx5_qp *mqp = to_mqp(ibqp);
	int ret;
#if MLX5_RC_POST_SEND_STATS
	/* Only ordinary RC using post_send_db(): exclude the Hollow and
	 * legacy deferred-DB paths, which do not ring a native DB here.
	 */
	uint64_t rc_post_start =
		ibqp->qp_type == IBV_QPT_RC && !mqp->hollow_rc &&
		!mqp->sender_side && !mqp->srm_fast_ready && !mqp->srm_proxy_enabled
			? mlx5_rc_post_stats_cycles() : 0;
#endif
#ifdef MW_DEBUG
	if (wr->opcode == IBV_WR_BIND_MW) {
		if (wr->bind_mw.mw->type == IBV_MW_TYPE_1)
			return EINVAL;

		if (!wr->bind_mw.bind_info.mr ||
		    !wr->bind_mw.bind_info.addr ||
		    !wr->bind_mw.bind_info.length)
			return EINVAL;

		if (wr->bind_mw.bind_info.mr->pd != wr->bind_mw.mw->pd)
			return EINVAL;
	}
#endif
	if (unlikely(mqp->skip_kern_qp)) {
		if (bad_wr)
			*bad_wr = wr;
		return EINVAL;
	}
	if (ibqp->qp_type == IBV_QPT_RC) {
		ret = _mlx5_post_send(ibqp, wr, bad_wr
#if MLX5_RC_POST_SEND_STATS
				      , rc_post_start
#endif
				      );
		if (ret)
			return ret;
			

		// if (mqp->srm_proxy_enabled && mqp->srm_proxy_qp) {
		// 	struct ibv_send_wr *cur = wr;

		// 	uint32_t table_stride = SRM_NUM_SCHED * SRM_NUM_LEVEL;
		// 	struct srm_aligned_u32 *wqe_table =
		// 		(struct srm_aligned_u32 *)ibqp->srm_wqe_table;
		// 	struct srm_aligned_u32 *level_table =
		// 		(struct srm_aligned_u32 *)ibqp->srm_level_table;
		// 	struct srm_xrc_table_entry *xrc_table =
		// 		(struct srm_xrc_table_entry *)ibqp->srm_xrc_table;

		// 	while (cur) {
		// 		uint32_t bytes =
		// 			(cur->num_sge > 0 && cur->sg_list) ?
		// 			cur->sg_list[0].length : 0;
		// 		uint32_t group_idx =
		// 			( bytes >= 10 * 1024) ? 1 : 0;
		// 		uint32_t sched_idx = 0;//目前仅支持单调度器，写死了
		// 		uint32_t proxy_idx = group_idx * SRM_NUM_SCHED + sched_idx;
		// 		struct ibv_qp *srm_ibqp = mqp->srm_proxy_qp[proxy_idx];
		// 		struct mlx5_qp *srm_mqp;

		// 		if (unlikely(srm_ibqp == NULL)) {
		// 			*bad_wr = cur;
		// 			return EINVAL;
		// 		}

		// 		srm_mqp = to_mqp(srm_ibqp);
		// 		uint32_t xrc_qp_idx = mqp->srm_proxy_db_idx ;
		// 		uint32_t wqe_idx = mqp->srm_thread_idx * table_stride +
		// 			group_idx * SRM_NUM_SCHED + sched_idx;
		// 		uint32_t level_idx = group_idx + sched_idx * SRM_NUM_LEVEL;
		// 		uint64_t xrc_idx =
		// 			((uint64_t)mqp->srm_thread_idx * table_stride +
		// 			 group_idx * SRM_NUM_SCHED + sched_idx) * SRM_MAX_USER_XRC_QP_PER_SRM +
		// 			(xrc_qp_idx % SRM_MAX_USER_XRC_QP_PER_SRM);

		// 		uint32_t idx = srm_mqp->sq.cur_post &
		// 			       (srm_mqp->sq.srm_entries_cap - 1);
		// 		struct srm_qp_entry *entry =
		// 			mlx5_get_srm_qp_entry(srm_mqp, idx);

		// 		/* Keep producer and kernel consumer strictly in sync. */
		// 		while (__atomic_load_n(&entry->valid, __ATOMIC_ACQUIRE) != 0)
		// 			;

		// 		entry->qp_idx = xrc_qp_idx;
		// 		entry->ctrl = cur->wr_id;
		// 		entry->bytes = bytes;
		// 		__atomic_store_n(&entry->valid, 1, __ATOMIC_RELEASE);

		// 		// if (rc_srm_dbg_cnt < 16) {
		// 		// 	fprintf(stderr,
		// 		// 		"[mlx5-rc-post] qpn=%u thread_idx=%u db_idx=%u level=%u sched=%u entry_idx=%u xrc_qp_idx=%u wqe_idx=%u level_idx=%u wr_id=%llu bytes=%u,xrc_table_idx:%d\n",
		// 		// 		ibqp->qp_num,
		// 		// 		mqp->srm_thread_idx,
		// 		// 		mqp->srm_proxy_db_idx,
		// 		// 		group_idx,
		// 		// 		sched_idx,
		// 		// 		idx,
		// 		// 		xrc_qp_idx,
		// 		// 		wqe_idx,
		// 		// 		level_idx,
		// 		// 		(unsigned long long)cur->wr_id,
		// 		// 		bytes,
		// 		// 		(int)xrc_idx);
		// 		// 	rc_srm_dbg_cnt++;
		// 		// }

		// 		/* Publish table counters only after entry is visible. */
		// 		if (xrc_table) {
		// 			__atomic_store_n(&xrc_table[xrc_idx].tot_bytes,
		// 					xrc_table[xrc_idx].tot_bytes + bytes,
		// 					__ATOMIC_RELEASE);
		// 			__atomic_store_n(&xrc_table[xrc_idx].ctrl,
		// 					cur->wr_id, __ATOMIC_RELEASE);
		// 		}
		// 		if (wqe_table)
		// 			__atomic_fetch_add(&wqe_table[wqe_idx].val, 1,
		// 					   __ATOMIC_RELEASE);
		// 		if (level_table)
		// 			__atomic_fetch_add(&level_table[level_idx].val, 1,
		// 					   __ATOMIC_RELEASE);
		// 		//printf("level %d cnt:%d\n",level_idx, __atomic_load_n(&level_table[level_idx].val, __ATOMIC_ACQUIRE));

		// 		//for log
		// 		cur->wr_id = entry;

		// 		srm_mqp->sq.cur_post++;
		// 		cur = cur->next;
		// 	}
		// }

		return 0;
	}

	return _mlx5_post_send(ibqp, wr, bad_wr
#if MLX5_RC_POST_SEND_STATS
			       , 0
#endif
			       );
}

enum {
	WQE_REQ_SETTERS_UD_XRC_DC = 2,
};

static void mlx5_send_wr_start(struct ibv_qp_ex *ibqp)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	mlx5_spin_lock(&mqp->sq.lock);

	mqp->cur_post_rb = mqp->sq.cur_post;
	mqp->fm_cache_rb = mqp->fm_cache;
	mqp->err = 0;
	mqp->nreq = 0;
	mqp->inl_wqe = 0;
}

static int mlx5_send_wr_complete_error(struct ibv_qp_ex *ibqp)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	/* Rolling back */
	mqp->sq.cur_post = mqp->cur_post_rb;
	mqp->fm_cache = mqp->fm_cache_rb;
	mlx5_spin_unlock(&mqp->sq.lock);
	return EINVAL;
}

static int mlx5_send_wr_complete(struct ibv_qp_ex *ibqp)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	int err = mqp->err;

	if (unlikely(err)) {
		/* Rolling back */
		mqp->sq.cur_post = mqp->cur_post_rb;
		mqp->fm_cache = mqp->fm_cache_rb;
		goto out;
	}

	if (mqp->ibv_qp->qp_type == IBV_QPT_RC && mqp->srm_proxy_enabled)
		fc_post_send_db(mqp, mqp->bf, mqp->nreq, mqp->inl_wqe,
				mqp->cur_size, mqp->cur_ctrl);
	else
		post_send_db(mqp, mqp->bf, mqp->nreq, mqp->inl_wqe, mqp->cur_size,
			     mqp->cur_ctrl);

out:
	mlx5_spin_unlock(&mqp->sq.lock);

	return err;
}

static void mlx5_send_wr_abort(struct ibv_qp_ex *ibqp)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	/* Rolling back */
	mqp->sq.cur_post = mqp->cur_post_rb;
	mqp->fm_cache = mqp->fm_cache_rb;

	mlx5_spin_unlock(&mqp->sq.lock);
}

static inline void _common_wqe_init_op(struct ibv_qp_ex *ibqp,
				       int ib_op,
				       uint8_t mlx5_op)
				       ALWAYS_INLINE;
static inline void _common_wqe_init_op(struct ibv_qp_ex *ibqp, int ib_op,
				       uint8_t mlx5_op)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	struct mlx5_wqe_ctrl_seg *ctrl;
	uint8_t fence;
	uint32_t idx;

	if (unlikely(mlx5_wq_overflow(&mqp->sq, mqp->nreq, to_mcq(ibqp->qp_base.send_cq)))) {
		FILE *fp = to_mctx(((struct ibv_qp *)ibqp)->context)->dbg_fp;

		mlx5_dbg(fp, MLX5_DBG_QP_SEND, "Work queue overflow\n");

		if (!mqp->err)
			mqp->err = ENOMEM;

		return;
	}

	idx = mqp->sq.cur_post & (mqp->sq.wqe_cnt - 1);
	mqp->sq.wrid[idx] = ibqp->wr_id;
	mqp->sq.wqe_head[idx] = mqp->sq.head + mqp->nreq;
	if (ib_op == IBV_WR_BIND_MW)
		mqp->sq.wr_data[idx] = IBV_WC_BIND_MW;
	else if (ib_op == IBV_WR_LOCAL_INV)
		mqp->sq.wr_data[idx] = IBV_WC_LOCAL_INV;
	else if (ib_op == IBV_WR_DRIVER1)
		mqp->sq.wr_data[idx] = IBV_WC_DRIVER1;
	else if (mlx5_op == MLX5_OPCODE_MMO)
		mqp->sq.wr_data[idx] = IBV_WC_DRIVER3;
	else
		mqp->sq.wr_data[idx] = 0;

	ctrl = mlx5_get_send_wqe(mqp, idx);
	*(uint32_t *)((void *)ctrl + 8) = 0;

	fence = (ibqp->wr_flags & IBV_SEND_FENCE) ? MLX5_WQE_CTRL_FENCE :
						    mqp->fm_cache;
	mqp->fm_cache = 0;

	ctrl->fm_ce_se =
		mqp->sq_signal_bits | fence |
		(ibqp->wr_flags & IBV_SEND_SIGNALED ?
		 MLX5_WQE_CTRL_CQ_UPDATE : 0) |
		(ibqp->wr_flags & IBV_SEND_SOLICITED ?
		 MLX5_WQE_CTRL_SOLICITED : 0);

	ctrl->opmod_idx_opcode = htobe32(((mqp->sq.cur_post & 0xffff) << 8) |
					 mlx5_op);

	mqp->cur_ctrl = ctrl;
}

static inline void _common_wqe_init(struct ibv_qp_ex *ibqp,
				    enum ibv_wr_opcode ib_op)
				    ALWAYS_INLINE;
static inline void _common_wqe_init(struct ibv_qp_ex *ibqp,
				    enum ibv_wr_opcode ib_op)
{
	_common_wqe_init_op(ibqp, ib_op, mlx5_ib_opcode[ib_op]);
}
static inline void __wqe_finalize(struct mlx5_qp *mqp)
				  ALWAYS_INLINE;
static inline void __wqe_finalize(struct mlx5_qp *mqp)
{
	if (unlikely(mqp->wq_sig))
		mqp->cur_ctrl->signature = wq_sig(mqp->cur_ctrl);

#ifdef MLX5_DEBUG
	if (mlx5_debug_mask & MLX5_DBG_QP_SEND) {
		int idx = mqp->sq.cur_post & (mqp->sq.wqe_cnt - 1);

		dump_wqe(to_mctx(mqp->ibv_qp->context), idx, mqp->cur_size, mqp);
	}
#endif

	mqp->sq.cur_post += DIV_ROUND_UP(mqp->cur_size, 4);

}

static inline void _common_wqe_finalize(struct mlx5_qp *mqp)
{
	mqp->cur_ctrl->qpn_ds = htobe32(mqp->cur_size |
					(mqp->ibv_qp->qp_num << 8));
	__wqe_finalize(mqp);
}

static inline void _mlx5_send_wr_send(struct ibv_qp_ex *ibqp,
				      enum ibv_wr_opcode ib_op)
				      ALWAYS_INLINE;
static inline void _mlx5_send_wr_send(struct ibv_qp_ex *ibqp,
				      enum ibv_wr_opcode ib_op)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	size_t transport_seg_sz = 0;

	_common_wqe_init(ibqp, ib_op);

	if (ibqp->qp_base.qp_type == IBV_QPT_UD ||
	    ibqp->qp_base.qp_type == IBV_QPT_DRIVER)
		transport_seg_sz = sizeof(struct mlx5_wqe_datagram_seg);
	else if (ibqp->qp_base.qp_type == IBV_QPT_XRC_SEND)
		transport_seg_sz = sizeof(struct mlx5_wqe_xrc_seg);

	mqp->cur_data = (void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg) +
			transport_seg_sz;
	/* In UD/DC cur_data may overrun the SQ */
	if (unlikely(mqp->cur_data == mqp->sq.qend))
		mqp->cur_data = mlx5_get_send_wqe(mqp, 0);

	mqp->cur_size = (sizeof(struct mlx5_wqe_ctrl_seg) + transport_seg_sz) / 16;
	mqp->nreq++;

	/* Relevant just for WQE construction which requires more than 1 setter */
	mqp->cur_setters_cnt = 0;
}

static void mlx5_send_wr_send_other(struct ibv_qp_ex *ibqp)
{
	_mlx5_send_wr_send(ibqp, IBV_WR_SEND);
}

static void mlx5_send_wr_send_eth(struct ibv_qp_ex *ibqp)
{
	uint32_t inl_hdr_size =
		to_mctx(((struct ibv_qp *)ibqp)->context)->eth_min_inline_size;
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	struct mlx5_wqe_eth_seg *eseg;
	size_t eseg_sz;

	_common_wqe_init(ibqp, IBV_WR_SEND);

	eseg = (void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg);
	memset(eseg, 0, sizeof(struct mlx5_wqe_eth_seg));
	if (inl_hdr_size)
		mqp->cur_eth = eseg;

	if (ibqp->wr_flags & IBV_SEND_IP_CSUM) {
		if (unlikely(!(mqp->qp_cap_cache &
			       MLX5_CSUM_SUPPORT_RAW_OVER_ETH))) {
			if (!mqp->err)
				mqp->err = EINVAL;

			return;
		}

		eseg->cs_flags |= MLX5_ETH_WQE_L3_CSUM | MLX5_ETH_WQE_L4_CSUM;
	}

	/* The eth segment size depends on the device's min inline
	 * header requirement which can be 0 or 18. The basic eth segment
	 * always includes room for first 2 inline header bytes (even if
	 * copy size is 0) so the additional seg size is adjusted accordingly.
	 */
	eseg_sz = (offsetof(struct mlx5_wqe_eth_seg, inline_hdr) +
		   inl_hdr_size) & ~0xf;
	mqp->cur_data = (void *)eseg + eseg_sz;
	mqp->cur_size = (sizeof(struct mlx5_wqe_ctrl_seg) + eseg_sz) >> 4;
	mqp->nreq++;
}

static void mlx5_send_wr_send_imm(struct ibv_qp_ex *ibqp, __be32 imm_data)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	_mlx5_send_wr_send(ibqp, IBV_WR_SEND_WITH_IMM);

	mqp->cur_ctrl->imm = imm_data;
}

static void mlx5_send_wr_send_inv(struct ibv_qp_ex *ibqp,
				  uint32_t invalidate_rkey)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	_mlx5_send_wr_send(ibqp, IBV_WR_SEND_WITH_INV);

	mqp->cur_ctrl->imm = htobe32(invalidate_rkey);
}

static void mlx5_send_wr_send_tso(struct ibv_qp_ex *ibqp, void *hdr,
				  uint16_t hdr_sz, uint16_t mss)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	struct mlx5_wqe_eth_seg *eseg;
	int size = 0;
	int err;

	_common_wqe_init(ibqp, IBV_WR_TSO);

	eseg = (void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg);
	memset(eseg, 0, sizeof(struct mlx5_wqe_eth_seg));

	if (ibqp->wr_flags & IBV_SEND_IP_CSUM) {
		if (unlikely(!(mqp->qp_cap_cache & MLX5_CSUM_SUPPORT_RAW_OVER_ETH))) {
			if (!mqp->err)
				mqp->err = EINVAL;

			return;
		}

		eseg->cs_flags |= MLX5_ETH_WQE_L3_CSUM | MLX5_ETH_WQE_L4_CSUM;
	}

	err = set_tso_eth_seg((void *)&eseg, hdr, hdr_sz, mss, mqp, &size);
	if (unlikely(err)) {
		if (!mqp->err)
			mqp->err = err;

		return;
	}

	/* eseg and cur_size was updated with hdr size inside set_tso_eth_seg */
	mqp->cur_data = (void *)eseg + sizeof(struct mlx5_wqe_eth_seg);
	mqp->cur_size = size +
			((sizeof(struct mlx5_wqe_ctrl_seg) +
			  sizeof(struct mlx5_wqe_eth_seg)) >> 4);

	mqp->cur_eth = NULL;
	mqp->nreq++;
}

static inline void _mlx5_send_wr_rdma(struct ibv_qp_ex *ibqp,
				      uint32_t rkey,
				      uint64_t remote_addr,
				      enum ibv_wr_opcode ib_op)
				      ALWAYS_INLINE;
static inline void _mlx5_send_wr_rdma(struct ibv_qp_ex *ibqp,
				      uint32_t rkey,
				      uint64_t remote_addr,
				      enum ibv_wr_opcode ib_op)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	size_t transport_seg_sz = 0;
	void *raddr_seg;

	_common_wqe_init(ibqp, ib_op);

	if (ibqp->qp_base.qp_type == IBV_QPT_DRIVER)
		transport_seg_sz = sizeof(struct mlx5_wqe_datagram_seg);
	else if (ibqp->qp_base.qp_type == IBV_QPT_XRC_SEND)
		transport_seg_sz = sizeof(struct mlx5_wqe_xrc_seg);

	raddr_seg = (void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg) +
		    transport_seg_sz;
	/* In DC raddr_seg may overrun the SQ */
	if (unlikely(raddr_seg == mqp->sq.qend))
		raddr_seg = mlx5_get_send_wqe(mqp, 0);

	set_raddr_seg(raddr_seg, remote_addr, rkey);

	mqp->cur_data = raddr_seg + sizeof(struct mlx5_wqe_raddr_seg);
	mqp->cur_size = (sizeof(struct mlx5_wqe_ctrl_seg) + transport_seg_sz +
			 sizeof(struct mlx5_wqe_raddr_seg)) / 16;
	mqp->nreq++;

	/* Relevant just for WQE construction which requires more than 1 setter */
	mqp->cur_setters_cnt = 0;
}

static void mlx5_send_wr_rdma_write(struct ibv_qp_ex *ibqp, uint32_t rkey,
				    uint64_t remote_addr)
{
	_mlx5_send_wr_rdma(ibqp, rkey, remote_addr, IBV_WR_RDMA_WRITE);
}

static void mlx5_send_wr_rdma_write_imm(struct ibv_qp_ex *ibqp, uint32_t rkey,
					uint64_t remote_addr, __be32 imm_data)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	_mlx5_send_wr_rdma(ibqp, rkey, remote_addr, IBV_WR_RDMA_WRITE_WITH_IMM);

	mqp->cur_ctrl->imm = imm_data;
}

static void mlx5_send_wr_rdma_read(struct ibv_qp_ex *ibqp, uint32_t rkey,
				   uint64_t remote_addr)
{
	_mlx5_send_wr_rdma(ibqp, rkey, remote_addr, IBV_WR_RDMA_READ);
}

static inline void _mlx5_send_wr_atomic(struct ibv_qp_ex *ibqp, uint32_t rkey,
					uint64_t remote_addr,
					uint64_t compare_add,
					uint64_t swap, enum ibv_wr_opcode ib_op)
					ALWAYS_INLINE;
static inline void _mlx5_send_wr_atomic(struct ibv_qp_ex *ibqp, uint32_t rkey,
					uint64_t remote_addr,
					uint64_t compare_add,
					uint64_t swap, enum ibv_wr_opcode ib_op)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	size_t transport_seg_sz = 0;
	void *raddr_seg;

	_common_wqe_init(ibqp, ib_op);

	if (ibqp->qp_base.qp_type == IBV_QPT_DRIVER)
		transport_seg_sz = sizeof(struct mlx5_wqe_datagram_seg);
	else if (ibqp->qp_base.qp_type == IBV_QPT_XRC_SEND)
		transport_seg_sz = sizeof(struct mlx5_wqe_xrc_seg);

	raddr_seg = (void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg) +
		    transport_seg_sz;
	/* In DC raddr_seg may overrun the SQ */
	if (unlikely(raddr_seg == mqp->sq.qend))
		raddr_seg = mlx5_get_send_wqe(mqp, 0);

	set_raddr_seg(raddr_seg, remote_addr, rkey);

	_set_atomic_seg((struct mlx5_wqe_atomic_seg *)(raddr_seg + sizeof(struct mlx5_wqe_raddr_seg)),
			ib_op, swap, compare_add);

	mqp->cur_data = raddr_seg + sizeof(struct mlx5_wqe_raddr_seg) +
			sizeof(struct mlx5_wqe_atomic_seg);
	/* In XRC, cur_data may overrun the SQ */
	if (unlikely(mqp->cur_data == mqp->sq.qend))
		mqp->cur_data = mlx5_get_send_wqe(mqp, 0);

	mqp->cur_size = (sizeof(struct mlx5_wqe_ctrl_seg) + transport_seg_sz +
			 sizeof(struct mlx5_wqe_raddr_seg) +
			 sizeof(struct mlx5_wqe_atomic_seg)) / 16;
	mqp->nreq++;

	/* Relevant just for WQE construction which requires more than 1 setter */
	mqp->cur_setters_cnt = 0;
}

static void mlx5_send_wr_atomic_cmp_swp(struct ibv_qp_ex *ibqp, uint32_t rkey,
					uint64_t remote_addr, uint64_t compare,
					uint64_t swap)
{
	_mlx5_send_wr_atomic(ibqp, rkey, remote_addr, compare, swap,
			     IBV_WR_ATOMIC_CMP_AND_SWP);
}

static void mlx5_send_wr_atomic_fetch_add(struct ibv_qp_ex *ibqp, uint32_t rkey,
					  uint64_t remote_addr, uint64_t add)
{
	_mlx5_send_wr_atomic(ibqp, rkey, remote_addr, add, 0,
			     IBV_WR_ATOMIC_FETCH_AND_ADD);
}

static inline void _build_umr_wqe(struct ibv_qp_ex *ibqp, uint32_t orig_rkey,
				  uint32_t new_rkey,
				  const struct ibv_mw_bind_info *bind_info,
				  enum ibv_wr_opcode ib_op)
				  ALWAYS_INLINE;
static inline void _build_umr_wqe(struct ibv_qp_ex *ibqp, uint32_t orig_rkey,
				  uint32_t new_rkey,
				  const struct ibv_mw_bind_info *bind_info,
				  enum ibv_wr_opcode ib_op)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	void *umr_seg;
	int err = 0;
	int size = sizeof(struct mlx5_wqe_ctrl_seg) / 16;

	_common_wqe_init(ibqp, ib_op);

	mqp->cur_ctrl->imm = htobe32(orig_rkey);

	umr_seg = (void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg);
	err = set_bind_wr(mqp, IBV_MW_TYPE_2, new_rkey, bind_info,
			  ((struct ibv_qp *)ibqp)->qp_num, &umr_seg, &size);
	if (unlikely(err)) {
		if (!mqp->err)
			mqp->err = err;

		return;
	}

	mqp->cur_size = size;
	mqp->fm_cache = MLX5_WQE_CTRL_INITIATOR_SMALL_FENCE;
	mqp->nreq++;
	_common_wqe_finalize(mqp);
}

static void mlx5_send_wr_bind_mw(struct ibv_qp_ex *ibqp, struct ibv_mw *mw,
				 uint32_t rkey,
				 const struct ibv_mw_bind_info *bind_info)
{
	_build_umr_wqe(ibqp, mw->rkey, rkey, bind_info, IBV_WR_BIND_MW);
}

static void mlx5_send_wr_local_inv(struct ibv_qp_ex *ibqp,
				   uint32_t invalidate_rkey)
{
	const struct ibv_mw_bind_info bind_info = {};

	_build_umr_wqe(ibqp, invalidate_rkey, 0, &bind_info, IBV_WR_LOCAL_INV);
}

static inline void
_mlx5_send_wr_set_sge(struct mlx5_qp *mqp, uint32_t lkey, uint64_t addr,
		      uint32_t length)
{
	struct mlx5_wqe_data_seg *dseg;

	if (unlikely(!length))
		return;

	dseg = mqp->cur_data;
	dseg->byte_count = htobe32(length);
	dseg->lkey = htobe32(lkey);
	dseg->addr = htobe64(addr);
	mqp->cur_size += sizeof(*dseg) / 16;
}

static void
mlx5_send_wr_set_sge_rc_uc(struct ibv_qp_ex *ibqp, uint32_t lkey,
			   uint64_t addr, uint32_t length)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	_mlx5_send_wr_set_sge(mqp, lkey, addr, length);
	_common_wqe_finalize(mqp);
}

static void
mlx5_send_wr_set_sge_ud_xrc_dc(struct ibv_qp_ex *ibqp, uint32_t lkey,
			       uint64_t addr, uint32_t length)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	_mlx5_send_wr_set_sge(mqp, lkey, addr, length);

	if (mqp->cur_setters_cnt == WQE_REQ_SETTERS_UD_XRC_DC - 1)
		_common_wqe_finalize(mqp);
	else
		mqp->cur_setters_cnt++;
}

static void
mlx5_send_wr_set_sge_eth(struct ibv_qp_ex *ibqp, uint32_t lkey,
			 uint64_t addr, uint32_t length)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	struct mlx5_wqe_eth_seg *eseg = mqp->cur_eth;
	int err;

	if (eseg) { /* Inline-headers was set */
		struct mlx5_sg_copy_ptr sg_copy_ptr = {.index = 0, .offset = 0};
		struct ibv_sge sge = {.addr = addr, .length = length};

		err = copy_eth_inline_headers((struct ibv_qp *)ibqp, &sge, 1,
					      eseg, &sg_copy_ptr, 1);
		if (unlikely(err)) {
			if (!mqp->err)
				mqp->err = err;

			return;
		}

		addr += sg_copy_ptr.offset;
		length -= sg_copy_ptr.offset;
	}

	_mlx5_send_wr_set_sge(mqp, lkey, addr, length);

	_common_wqe_finalize(mqp);
}

static inline void
_mlx5_send_wr_set_sge_list(struct mlx5_qp *mqp, size_t num_sge,
			   const struct ibv_sge *sg_list)
{
	struct mlx5_wqe_data_seg *dseg = mqp->cur_data;
	size_t i;

	if (unlikely(num_sge > mqp->sq.max_gs)) {
		FILE *fp = to_mctx(mqp->ibv_qp->context)->dbg_fp;

		mlx5_dbg(fp, MLX5_DBG_QP_SEND, "Num SGEs %zu exceeds the maximum (%d)\n",
			 num_sge, mqp->sq.max_gs);

		if (!mqp->err)
			mqp->err = ENOMEM;

		return;
	}

	for (i = 0; i < num_sge; i++) {
		if (unlikely(dseg == mqp->sq.qend))
			dseg = mlx5_get_send_wqe(mqp, 0);

		if (unlikely(!sg_list[i].length))
			continue;

		dseg->byte_count = htobe32(sg_list[i].length);
		dseg->lkey = htobe32(sg_list[i].lkey);
		dseg->addr = htobe64(sg_list[i].addr);
		dseg++;
		mqp->cur_size += (sizeof(*dseg) / 16);
	}
}

static void
mlx5_send_wr_set_sge_list_rc_uc(struct ibv_qp_ex *ibqp, size_t num_sge,
				const struct ibv_sge *sg_list)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	_mlx5_send_wr_set_sge_list(mqp, num_sge, sg_list);
	_common_wqe_finalize(mqp);
}

static void
mlx5_send_wr_set_sge_list_ud_xrc_dc(struct ibv_qp_ex *ibqp, size_t num_sge,
				    const struct ibv_sge *sg_list)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	_mlx5_send_wr_set_sge_list(mqp, num_sge, sg_list);

	if (mqp->cur_setters_cnt == WQE_REQ_SETTERS_UD_XRC_DC - 1)
		_common_wqe_finalize(mqp);
	else
		mqp->cur_setters_cnt++;
}

static void
mlx5_send_wr_set_sge_list_eth(struct ibv_qp_ex *ibqp, size_t num_sge,
			      const struct ibv_sge *sg_list)
{
	struct mlx5_sg_copy_ptr sg_copy_ptr = {.index = 0, .offset = 0};
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	struct mlx5_wqe_data_seg *dseg = mqp->cur_data;
	struct mlx5_wqe_eth_seg *eseg = mqp->cur_eth;
	size_t i;

	if (unlikely(num_sge > mqp->sq.max_gs)) {
		FILE *fp = to_mctx(mqp->ibv_qp->context)->dbg_fp;

		mlx5_dbg(fp, MLX5_DBG_QP_SEND, "Num SGEs %zu exceeds the maximum (%d)\n",
			 num_sge, mqp->sq.max_gs);

		if (!mqp->err)
			mqp->err = ENOMEM;

		return;
	}

	if (eseg) { /* Inline-headers was set */
		int err;

		err = copy_eth_inline_headers((struct ibv_qp *)ibqp, sg_list,
					      num_sge, eseg, &sg_copy_ptr, 1);
		if (unlikely(err)) {
			if (!mqp->err)
				mqp->err = err;

			return;
		}
	}

	for (i = sg_copy_ptr.index; i < num_sge; i++) {
		uint32_t length = sg_list[i].length - sg_copy_ptr.offset;

		if (unlikely(!length))
			continue;

		if (unlikely(dseg == mqp->sq.qend))
			dseg = mlx5_get_send_wqe(mqp, 0);

		dseg->addr = htobe64(sg_list[i].addr + sg_copy_ptr.offset);
		dseg->byte_count = htobe32(length);
		dseg->lkey = htobe32(sg_list[i].lkey);
		dseg++;
		mqp->cur_size += (sizeof(*dseg) / 16);
		sg_copy_ptr.offset = 0;
	}

	_common_wqe_finalize(mqp);
}

static inline void memcpy_to_wqe(struct mlx5_qp *mqp, void *dest, void *src,
				 size_t n)
{
	if (unlikely(dest + n > mqp->sq.qend)) {
		size_t copy = mqp->sq.qend - dest;

		memcpy(dest, src, copy);
		src += copy;
		n -= copy;
		dest = mlx5_get_send_wqe(mqp, 0);
	}
	memcpy(dest, src, n);
}

static inline void memcpy_to_wqe_and_update(struct mlx5_qp *mqp, void **dest,
					    void *src, size_t n)
{
	if (unlikely(*dest + n > mqp->sq.qend)) {
		size_t copy = mqp->sq.qend - *dest;

		memcpy(*dest, src, copy);
		src += copy;
		n -= copy;
		*dest = mlx5_get_send_wqe(mqp, 0);
	}
	memcpy(*dest, src, n);

	*dest += n;
}

static inline void
_mlx5_send_wr_set_inline_data(struct mlx5_qp *mqp, void *addr, size_t length)
{
	struct mlx5_wqe_inline_seg *dseg = mqp->cur_data;

	if (unlikely(length > mqp->max_inline_data)) {
		FILE *fp = to_mctx(mqp->ibv_qp->context)->dbg_fp;

		mlx5_dbg(fp, MLX5_DBG_QP_SEND,
			 "Inline data %zu exceeds the maximum (%d)\n",
			 length, mqp->max_inline_data);

		if (!mqp->err)
			mqp->err = ENOMEM;

		return;
	}

	mqp->inl_wqe = 1; /* Encourage a BlueFlame usage */

	if (unlikely(!length))
		return;

	memcpy_to_wqe(mqp, (void *)dseg + sizeof(*dseg), addr, length);
	dseg->byte_count = htobe32(length | MLX5_INLINE_SEG);
	mqp->cur_size += DIV_ROUND_UP(length + sizeof(*dseg), 16);
}

static void
mlx5_send_wr_set_inline_data_rc_uc(struct ibv_qp_ex *ibqp, void *addr,
				   size_t length)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	_mlx5_send_wr_set_inline_data(mqp, addr, length);
	_common_wqe_finalize(mqp);
}

static void
mlx5_send_wr_set_inline_data_ud_xrc_dc(struct ibv_qp_ex *ibqp, void *addr,
				       size_t length)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	_mlx5_send_wr_set_inline_data(mqp, addr, length);

	if (mqp->cur_setters_cnt == WQE_REQ_SETTERS_UD_XRC_DC - 1)
		_common_wqe_finalize(mqp);
	else
		mqp->cur_setters_cnt++;
}

static void
mlx5_send_wr_set_inline_data_eth(struct ibv_qp_ex *ibqp, void *addr,
				 size_t length)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	struct mlx5_wqe_eth_seg *eseg = mqp->cur_eth;

	if (eseg) { /* Inline-headers was set */
		struct mlx5_sg_copy_ptr sg_copy_ptr = {.index = 0, .offset = 0};
		struct ibv_data_buf buf = {.addr = addr, .length = length};
		int err;

		err = copy_eth_inline_headers((struct ibv_qp *)ibqp, &buf, 1,
					      eseg, &sg_copy_ptr, 0);
		if (unlikely(err)) {
			if (!mqp->err)
				mqp->err = err;

			return;
		}

		addr += sg_copy_ptr.offset;
		length -= sg_copy_ptr.offset;
	}

	_mlx5_send_wr_set_inline_data(mqp, addr, length);
	_common_wqe_finalize(mqp);
}

static inline void
_mlx5_send_wr_set_inline_data_list(struct mlx5_qp *mqp,
				   size_t num_buf,
				   const struct ibv_data_buf *buf_list)
{
	struct mlx5_wqe_inline_seg *dseg = mqp->cur_data;
	void *wqe = (void *)dseg + sizeof(*dseg);
	size_t inl_size = 0;
	int i;

	for (i = 0; i < num_buf; i++) {
		size_t length = buf_list[i].length;

		inl_size += length;

		if (unlikely(inl_size > mqp->max_inline_data)) {
			FILE *fp = to_mctx(mqp->ibv_qp->context)->dbg_fp;

			mlx5_dbg(fp, MLX5_DBG_QP_SEND,
				 "Inline data %zu exceeds the maximum (%d)\n",
				 inl_size, mqp->max_inline_data);

			if (!mqp->err)
				mqp->err = ENOMEM;

			return;
		}

		memcpy_to_wqe_and_update(mqp, &wqe, buf_list[i].addr, length);
	}

	mqp->inl_wqe = 1; /* Encourage a BlueFlame usage */

	if (unlikely(!inl_size))
		return;

	dseg->byte_count = htobe32(inl_size | MLX5_INLINE_SEG);
	mqp->cur_size += DIV_ROUND_UP(inl_size + sizeof(*dseg), 16);
}

static void
mlx5_send_wr_set_inline_data_list_rc_uc(struct ibv_qp_ex *ibqp,
					size_t num_buf,
					const struct ibv_data_buf *buf_list)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	_mlx5_send_wr_set_inline_data_list(mqp, num_buf, buf_list);
	_common_wqe_finalize(mqp);
}

static void
mlx5_send_wr_set_inline_data_list_ud_xrc_dc(struct ibv_qp_ex *ibqp,
					    size_t num_buf,
					    const struct ibv_data_buf *buf_list)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);

	_mlx5_send_wr_set_inline_data_list(mqp, num_buf, buf_list);

	if (mqp->cur_setters_cnt == WQE_REQ_SETTERS_UD_XRC_DC - 1)
		_common_wqe_finalize(mqp);
	else
		mqp->cur_setters_cnt++;
}

static void
mlx5_send_wr_set_inline_data_list_eth(struct ibv_qp_ex *ibqp,
				      size_t num_buf,
				      const struct ibv_data_buf *buf_list)
{
	struct mlx5_sg_copy_ptr sg_copy_ptr = {.index = 0, .offset = 0};
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	struct mlx5_wqe_inline_seg *dseg = mqp->cur_data;
	struct mlx5_wqe_eth_seg *eseg = mqp->cur_eth;
	void *wqe = (void *)dseg + sizeof(*dseg);
	size_t inl_size = 0;
	size_t i;

	if (eseg) { /* Inline-headers was set */
		int err;

		err = copy_eth_inline_headers((struct ibv_qp *)ibqp, buf_list,
					      num_buf, eseg, &sg_copy_ptr, 0);
		if (unlikely(err)) {
			if (!mqp->err)
				mqp->err = err;

			return;
		}
	}

	for (i = sg_copy_ptr.index; i < num_buf; i++) {
		size_t length = buf_list[i].length - sg_copy_ptr.offset;

		inl_size += length;

		if (unlikely(inl_size > mqp->max_inline_data)) {
			FILE *fp = to_mctx(mqp->ibv_qp->context)->dbg_fp;

			mlx5_dbg(fp, MLX5_DBG_QP_SEND,
				 "Inline data %zu exceeds the maximum (%d)\n",
				 inl_size, mqp->max_inline_data);

			if (!mqp->err)
				mqp->err = EINVAL;

			return;
		}

		memcpy_to_wqe_and_update(mqp, &wqe,
					 buf_list[i].addr + sg_copy_ptr.offset,
					 length);

		sg_copy_ptr.offset = 0;
	}

	if (likely(inl_size)) {
		dseg->byte_count = htobe32(inl_size | MLX5_INLINE_SEG);
		mqp->cur_size += DIV_ROUND_UP(inl_size + sizeof(*dseg), 16);
	}

	mqp->inl_wqe = 1; /* Encourage a BlueFlame usage */
	_common_wqe_finalize(mqp);
}

static void
mlx5_send_wr_set_ud_addr(struct ibv_qp_ex *ibqp, struct ibv_ah *ah,
			 uint32_t remote_qpn, uint32_t remote_qkey)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	struct mlx5_wqe_datagram_seg *dseg =
		(void *)mqp->cur_ctrl +	sizeof(struct mlx5_wqe_ctrl_seg);
	struct mlx5_ah *mah = to_mah(ah);

	_set_datagram_seg(dseg, &mah->av, remote_qpn, remote_qkey);

	if (mqp->cur_setters_cnt == WQE_REQ_SETTERS_UD_XRC_DC - 1)
		_common_wqe_finalize(mqp);
	else
		mqp->cur_setters_cnt++;
}

static void
mlx5_send_wr_set_xrc_srqn(struct ibv_qp_ex *ibqp, uint32_t remote_srqn)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	struct mlx5_wqe_xrc_seg *xrc_seg =
		(void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg);

	xrc_seg->xrc_srqn = htobe32(remote_srqn);

	if (mqp->cur_setters_cnt == WQE_REQ_SETTERS_UD_XRC_DC - 1)
		_common_wqe_finalize(mqp);
	else
		mqp->cur_setters_cnt++;
}

static uint8_t get_umr_mr_flags(uint32_t acc)
{
	return ((acc & IBV_ACCESS_REMOTE_ATOMIC ?
		MLX5_WQE_MKEY_CONTEXT_ACCESS_FLAGS_ATOMIC : 0) |
		(acc & IBV_ACCESS_REMOTE_WRITE ?
		MLX5_WQE_MKEY_CONTEXT_ACCESS_FLAGS_REMOTE_WRITE : 0) |
		(acc & IBV_ACCESS_REMOTE_READ ?
		MLX5_WQE_MKEY_CONTEXT_ACCESS_FLAGS_REMOTE_READ  : 0) |
		(acc & IBV_ACCESS_LOCAL_WRITE ?
		MLX5_WQE_MKEY_CONTEXT_ACCESS_FLAGS_LOCAL_WRITE  : 0));
}

static int umr_sg_list_create(struct mlx5_qp *qp,
			      uint16_t num_sges,
			      const struct ibv_sge *sge,
			      void *seg,
			      void *qend, int *size, int *xlat_size,
			      uint64_t *reglen)
{
	struct mlx5_wqe_data_seg *dseg;
	int byte_count = 0;
	int i;
	size_t tmp;

	dseg = seg;

	for (i = 0; i < num_sges; i++, dseg++) {
		if (unlikely(dseg == qend))
			dseg = mlx5_get_send_wqe(qp, 0);

		dseg->addr =  htobe64(sge[i].addr);
		dseg->lkey = htobe32(sge[i].lkey);
		dseg->byte_count = htobe32(sge[i].length);
		byte_count += sge[i].length;
	}

	tmp = align(num_sges, 4) - num_sges;
	memset(dseg, 0, tmp * sizeof(*dseg));

	*size = align(num_sges * sizeof(*dseg), 64);
	*reglen = byte_count;
	*xlat_size = num_sges * sizeof(*dseg);

	return 0;
}

/* The strided block format is as the following:
 * | repeat_block | entry_block | entry_block |...| entry_block |
 * While the repeat entry contains details on the list of the block_entries.
 */
static void umr_strided_seg_create(struct mlx5_qp *qp,
				   uint32_t repeat_count,
				   uint16_t num_interleaved,
				   const struct mlx5dv_mr_interleaved *data,
				   void *seg,
				   void *qend, int *wqe_size, int *xlat_size,
				   uint64_t *reglen)
{
	struct mlx5_wqe_umr_repeat_block_seg *rb = seg;
	struct mlx5_wqe_umr_repeat_ent_seg *eb;
	uint64_t byte_count = 0;
	int tmp;
	int i;

	rb->op = htobe32(0x400);
	rb->reserved = 0;
	rb->num_ent = htobe16(num_interleaved);
	rb->repeat_count = htobe32(repeat_count);
	eb = rb->entries;

	/*
	 * ------------------------------------------------------------
	 * | repeat_block | entry_block | entry_block |...| entry_block
	 * ------------------------------------------------------------
	 */
	for (i = 0; i < num_interleaved; i++, eb++) {
		if (unlikely(eb == qend))
			eb = mlx5_get_send_wqe(qp, 0);

		byte_count += data[i].bytes_count;
		eb->va = htobe64(data[i].addr);
		eb->byte_count = htobe16(data[i].bytes_count);
		eb->stride = htobe16(data[i].bytes_count + data[i].bytes_skip);
		eb->memkey = htobe32(data[i].lkey);
	}

	rb->byte_count = htobe32(byte_count);
	*reglen = byte_count * repeat_count;

	tmp = align(num_interleaved + 1, 4) - num_interleaved - 1;
	memset(eb, 0, tmp * sizeof(*eb));

	*wqe_size = align(sizeof(*rb) + sizeof(*eb) * num_interleaved, 64);
	*xlat_size = (num_interleaved + 1) * sizeof(*eb);
}

static inline uint8_t bs_to_bs_selector(enum mlx5dv_block_size bs)
{
	static const uint8_t bs_selector[] = {
		[MLX5DV_BLOCK_SIZE_512] = 1,
		[MLX5DV_BLOCK_SIZE_520] = 2,
		[MLX5DV_BLOCK_SIZE_4048] = 6,
		[MLX5DV_BLOCK_SIZE_4096] = 3,
		[MLX5DV_BLOCK_SIZE_4160] = 4,
	};

	return bs_selector[bs];
}

static uint32_t mlx5_umr_crc_bfs(struct mlx5dv_sig_crc *crc)
{
	enum mlx5dv_sig_crc_type type = crc->type;
	uint32_t block_format_selector;

	switch (type) {
	case MLX5DV_SIG_CRC_TYPE_CRC32:
		block_format_selector = MLX5_BFS_CRC32_BASE;
		break;
	case MLX5DV_SIG_CRC_TYPE_CRC32C:
		block_format_selector = MLX5_BFS_CRC32C_BASE;
		break;
	case MLX5DV_SIG_CRC_TYPE_CRC64_XP10:
		block_format_selector = MLX5_BFS_CRC64_XP10_BASE;
		break;
	default:
		return 0;
	}

	if (!crc->seed)
		block_format_selector |= MLX5_BFS_CRC_SEED_BIT;

	block_format_selector |= MLX5_BFS_CRC_REPEAT_BIT;

	return block_format_selector << MLX5_BFS_SHIFT;
}

static void mlx5_umr_fill_inl_bsf_t10dif(struct mlx5dv_sig_t10dif *dif,
					 struct mlx5_bsf_inl *inl)
{
	uint8_t inc_ref_guard_check = 0;

	/* Valid inline section and allow BSF refresh */
	inl->vld_refresh = htobe16(MLX5_BSF_INL_VALID | MLX5_BSF_REFRESH_DIF);
	inl->dif_apptag = htobe16(dif->app_tag);
	inl->dif_reftag = htobe32(dif->ref_tag);
	/* repeating block */
	inl->rp_inv_seed = MLX5_BSF_REPEAT_BLOCK;
	if (dif->bg)
		inl->rp_inv_seed |= MLX5_BSF_SEED;
	inl->sig_type = dif->bg_type == MLX5DV_SIG_T10DIF_CRC ?
			MLX5_T10DIF_CRC : MLX5_T10DIF_IPCS;

	if (dif->flags & MLX5DV_SIG_T10DIF_FLAG_REF_REMAP)
		inc_ref_guard_check |= MLX5_BSF_INC_REFTAG;

	if (dif->flags & MLX5DV_SIG_T10DIF_FLAG_APP_REF_ESCAPE)
		inc_ref_guard_check |= MLX5_BSF_APPREF_ESCAPE;
	else if (dif->flags & MLX5DV_SIG_T10DIF_FLAG_APP_ESCAPE)
		inc_ref_guard_check |= MLX5_BSF_APPTAG_ESCAPE;

	inl->dif_inc_ref_guard_check |= inc_ref_guard_check;

	inl->dif_app_bitmask_check = htobe16(0xffff);
}

static bool mlx5_umr_block_crc_sbs(struct mlx5_sig_block_domain *mem,
				   struct mlx5_sig_block_domain *wire,
				   uint8_t *copy_mask)
{
	enum mlx5dv_sig_crc_type crc_type;
	*copy_mask = 0;

	if (mem->sig_type != wire->sig_type ||
	    mem->block_size != wire->block_size ||
	    mem->sig.crc.type != wire->sig.crc.type)
		return false;

	crc_type = wire->sig.crc.type;

	switch (crc_type) {
	case MLX5DV_SIG_CRC_TYPE_CRC32:
	case MLX5DV_SIG_CRC_TYPE_CRC32C:
		*copy_mask = MLX5DV_SIG_MASK_CRC32;
		break;
	case MLX5DV_SIG_CRC_TYPE_CRC64_XP10:
		*copy_mask = MLX5DV_SIG_MASK_CRC64_XP10;
		break;
	}

	return true;
}

static bool mlx5_umr_block_t10dif_sbs(struct mlx5_sig_block_domain *block_mem,
				      struct mlx5_sig_block_domain *block_wire,
				      uint8_t *copy_mask)
{
	struct mlx5dv_sig_t10dif *mem;
	struct mlx5dv_sig_t10dif *wire;
	*copy_mask = 0;

	if (block_mem->sig_type != block_wire->sig_type ||
	    block_mem->block_size != block_wire->block_size)
		return false;

	mem = &block_mem->sig.dif;
	wire = &block_wire->sig.dif;

	if (mem->bg_type == wire->bg_type && mem->bg == wire->bg)
		*copy_mask |= MLX5DV_SIG_MASK_T10DIF_GUARD;

	if (mem->app_tag == wire->app_tag)
		*copy_mask |= MLX5DV_SIG_MASK_T10DIF_APPTAG;

	if (mem->ref_tag == wire->ref_tag)
		*copy_mask |= MLX5DV_SIG_MASK_T10DIF_REFTAG;

	return true;
}

static int mlx5_umr_fill_sig_bsf(struct mlx5_bsf *bsf,
				 struct mlx5_sig_block *block,
				 bool have_crypto_bsf)
{
	struct mlx5_bsf_basic *basic = &bsf->basic;
	struct mlx5_sig_block_domain *block_mem = &block->attr.mem;
	struct mlx5_sig_block_domain *block_wire = &block->attr.wire;
	enum mlx5_sig_type type;
	uint32_t bfs_psv;
	bool sbs = false; /* Same Block Structure */
	uint8_t copy_mask = 0;

	memset(bsf, 0, sizeof(*bsf));

	basic->bsf_size_sbs |= (have_crypto_bsf ? MLX5_BSF_SIZE_SIG_AND_CRYPTO :
						  MLX5_BSF_SIZE_WITH_INLINE)
			       << MLX5_BSF_SIZE_SHIFT;
	basic->raw_data_size = htobe32(UINT32_MAX);
	if (block_wire->sig_type != MLX5_SIG_TYPE_NONE ||
	    block_mem->sig_type != MLX5_SIG_TYPE_NONE)
		basic->check_byte_mask = block->attr.check_mask;

	/* Sig block mem domain */
	type = block_mem->sig_type;
	if (type != MLX5_SIG_TYPE_NONE) {
		bfs_psv = 0;
		if (type == MLX5_SIG_TYPE_CRC)
			bfs_psv = mlx5_umr_crc_bfs(&block_mem->sig.crc);
		else
			mlx5_umr_fill_inl_bsf_t10dif(&block_mem->sig.dif,
						     &bsf->m_inl);

		bfs_psv |= block->mem_psv->index & MLX5_BSF_PSV_INDEX_MASK;
		basic->m_bfs_psv = htobe32(bfs_psv);
		basic->mem.bs_selector =
			bs_to_bs_selector(block_mem->block_size);
	}

	/* Sig block wire domain */
	type = block_wire->sig_type;
	if (type != MLX5_SIG_TYPE_NONE) {
		bfs_psv = 0;
		if (type == MLX5_SIG_TYPE_CRC) {
			bfs_psv = mlx5_umr_crc_bfs(&block_wire->sig.crc);
			sbs = mlx5_umr_block_crc_sbs(block_mem, block_wire,
						     &copy_mask);
		} else {
			mlx5_umr_fill_inl_bsf_t10dif(&block_wire->sig.dif,
						     &bsf->w_inl);
			sbs = mlx5_umr_block_t10dif_sbs(block_mem, block_wire,
							&copy_mask);
		}

		if (block->attr.flags & MLX5DV_SIG_BLOCK_ATTR_FLAG_COPY_MASK) {
			if (!sbs)
				return EINVAL;

			copy_mask = block->attr.copy_mask;
		}

		bfs_psv |= block->wire_psv->index & MLX5_BSF_PSV_INDEX_MASK;
		basic->w_bfs_psv = htobe32(bfs_psv);
		if (sbs) {
			basic->bsf_size_sbs |= 1 << MLX5_BSF_SBS_SHIFT;
			basic->wire.copy_byte_mask = copy_mask;
		} else {
			basic->wire.bs_selector =
				bs_to_bs_selector(block_wire->block_size);
		}
	}

	return 0;
}

static int get_crypto_order(bool encrypt_on_tx,
			    enum mlx5dv_signature_crypto_order sig_crypto_order,
			    struct mlx5_sig_block *block)
{
	int order = -1;

	if (encrypt_on_tx) {
		if (sig_crypto_order ==
		    MLX5DV_SIGNATURE_CRYPTO_ORDER_SIGNATURE_AFTER_CRYPTO_ON_TX)
			order = MLX5_ENCRYPTION_ORDER_ENCRYPTED_RAW_WIRE;
		else
			order = MLX5_ENCRYPTION_ORDER_ENCRYPTED_WIRE_SIGNATURE;
	} else {
		if (sig_crypto_order ==
		    MLX5DV_SIGNATURE_CRYPTO_ORDER_SIGNATURE_AFTER_CRYPTO_ON_TX)
			order = MLX5_ENCRYPTION_ORDER_ENCRYPTED_MEMORY_SIGNATURE;
		else
			order = MLX5_ENCRYPTION_ORDER_ENCRYPTED_RAW_MEMORY;
	}

	/*
	 * The combination of RAW_WIRE or RAW_MEMORY with signature configured
	 * in both memory and wire domains is not yet supported by the device.
	 * Return error if the user has mistakenly configured it.
	 */
	if (order == MLX5_ENCRYPTION_ORDER_ENCRYPTED_RAW_WIRE ||
	    order == MLX5_ENCRYPTION_ORDER_ENCRYPTED_RAW_MEMORY)
		if (block && block->attr.mem.sig_type != MLX5_SIG_TYPE_NONE &&
		    block->attr.wire.sig_type != MLX5_SIG_TYPE_NONE)
			return -1;

	return order;
}

static int mlx5_umr_fill_crypto_bsf(struct mlx5_context *ctx,
				    struct mlx5_crypto_bsf *crypto_bsf,
				    struct mlx5_crypto_attr *attr,
				    struct mlx5_sig_block *block)
{
	int order;

	memset(crypto_bsf, 0, sizeof(*crypto_bsf));

	crypto_bsf->bsf_size_type |= (block ? MLX5_BSF_SIZE_SIG_AND_CRYPTO :
					      MLX5_BSF_SIZE_WITH_INLINE)
				     << MLX5_BSF_SIZE_SHIFT;
	crypto_bsf->bsf_size_type |= MLX5_BSF_TYPE_CRYPTO;
	order = get_crypto_order(attr->encrypt_on_tx,
				 attr->signature_crypto_order, block);
	if (order < 0)
		return EINVAL;
	crypto_bsf->enc_order = order;
	crypto_bsf->enc_standard = MLX5_ENCRYPTION_STANDARD_AES_XTS;
	crypto_bsf->raw_data_size = htobe32(UINT32_MAX);
	crypto_bsf->bs_pointer = bs_to_bs_selector(attr->data_unit_size);

	/*
	 * Multi-block encryption requires big endian tweak. Thus,
	 * convert the tweak accordingly.
	 */
	if (ctx->crypto_caps.crypto_engines &
	    MLX5DV_CRYPTO_ENGINES_CAP_AES_XTS_MULTI_BLOCK) {
		int len = sizeof(attr->initial_tweak);

		for (int i = 0; i < len; i++)
			crypto_bsf->xts_init_tweak[i] =
				attr->initial_tweak[len - i - 1];
	} else {
		memcpy(crypto_bsf->xts_init_tweak, attr->initial_tweak,
		       sizeof(crypto_bsf->xts_init_tweak));
	}

	crypto_bsf->rsvd_dek_ptr =
		htobe32(attr->dek->devx_obj->object_id & 0x00FFFFFF);
	memcpy(crypto_bsf->keytag, attr->keytag, sizeof(crypto_bsf->keytag));

	return 0;
}

static void mlx5_umr_set_psv(struct mlx5_qp *mqp,
			     uint32_t psv_index,
			     uint64_t transient_signature,
			     bool reset_signal)
{
	struct ibv_qp_ex *ibqp = &mqp->verbs_qp.qp_ex;
	unsigned int wr_flags;
	void *seg;
	struct mlx5_wqe_set_psv_seg *psv;
	size_t wqe_size;

	if (reset_signal) {
		wr_flags = ibqp->wr_flags;
		ibqp->wr_flags &= ~IBV_SEND_SIGNALED;
	}
	_common_wqe_init_op(ibqp, IBV_WR_DRIVER1, MLX5_OPCODE_SET_PSV);
	if (reset_signal)
		ibqp->wr_flags = wr_flags;

	/* Prevent posted wqe corruption if WQ is full */
	if (mqp->err)
		return;

	seg = mqp->cur_ctrl;
	seg += sizeof(struct mlx5_wqe_ctrl_seg);
	wqe_size = sizeof(struct mlx5_wqe_ctrl_seg);

	psv = seg;
	seg += sizeof(struct mlx5_wqe_set_psv_seg);
	wqe_size += sizeof(struct mlx5_wqe_set_psv_seg);

	memset(psv, 0, sizeof(*psv));
	psv->psv_index = htobe32(psv_index);
	psv->transient_signature = htobe64(transient_signature);

	mqp->cur_size = wqe_size / 16;
	mqp->nreq++;
	mqp->fm_cache = MLX5_WQE_CTRL_INITIATOR_SMALL_FENCE;
	_common_wqe_finalize(mqp);
}

static inline void umr_transient_signature_crc(struct mlx5dv_sig_crc *crc,
					       uint64_t *ts)
{
	*ts = (crc->type == MLX5DV_SIG_CRC_TYPE_CRC64_XP10) ? crc->seed :
							      crc->seed << 32;
}

static inline void umr_transient_signature_t10dif(struct mlx5dv_sig_t10dif *dif,
						  uint64_t *ts)
{
	*ts = (uint64_t)dif->bg << 48 | (uint64_t)dif->app_tag << 32 |
	      dif->ref_tag;
}

static uint64_t psv_transient_signature(enum mlx5_sig_type type,
					void *sig)
{
	uint64_t ts;

	if (type == MLX5_SIG_TYPE_CRC)
		umr_transient_signature_crc(sig, &ts);
	else
		umr_transient_signature_t10dif(sig, &ts);

	return ts;
}

static inline int upd_mkc_sig_err_cnt(struct mlx5_mkey *mkey,
				      struct mlx5_wqe_umr_ctrl_seg *umr_ctrl,
				      struct mlx5_wqe_mkey_context_seg *mk)
{
	if (!mkey->sig->err_count_updated)
		return 0;

	umr_ctrl->mkey_mask |= htobe64(MLX5_WQE_UMR_CTRL_MKEY_MASK_SIG_ERR);
	mk->flags_pd |= htobe32(
		(mkey->sig->err_count & MLX5_WQE_MKEY_CONTEXT_SIG_ERR_CNT_MASK)
		<< MLX5_WQE_MKEY_CONTEXT_SIG_ERR_CNT_SHIFT);

	mkey->sig->err_count_updated = false;

	return 1;
}

static inline void suppress_umr_completion(struct mlx5_qp *mqp)
{
	struct mlx5_wqe_ctrl_seg *wqe_ctrl;

	/*
	 * Up to 3 WQEs can be posted to configure an MKEY with the signature
	 * attributes: 1 UMR + 1 or 2 SET_PSV. The MKEY is ready to use when the
	 * last WQE is completed. There is no reason to report 3 completions.
	 * One completion for the last SET_PSV WQE is enough. Reset the signal
	 * flag to suppress a completion for UMR WQE.
	 */
	wqe_ctrl = (void *)mqp->cur_ctrl;
	wqe_ctrl->fm_ce_se &= ~MLX5_WQE_CTRL_CQ_UPDATE;
}

static inline void umr_enable_bsf(struct mlx5_qp *mqp, size_t bsf_size,
				  struct mlx5_wqe_umr_ctrl_seg *umr_ctrl,
				  struct mlx5_wqe_mkey_context_seg *mk)
{
	mqp->cur_size += bsf_size / 16;

	umr_ctrl->bsf_octowords = htobe16(bsf_size / 16);
	umr_ctrl->mkey_mask |= htobe64(MLX5_WQE_UMR_CTRL_MKEY_MASK_BSF_ENABLE);
	mk->flags_pd |= htobe32(MLX5_WQE_MKEY_CONTEXT_FLAGS_BSF_ENABLE);
}

static inline void umr_finalize_common(struct mlx5_qp *mqp)
{
	mqp->nreq++;
	_common_wqe_finalize(mqp);
	mqp->cur_mkey = NULL;
}

static inline void umr_finalize_and_set_psvs(struct mlx5_qp *mqp,
					     struct mlx5_sig_block *block)
{
	uint64_t ts;
	bool mem_sig;
	bool wire_sig;

	suppress_umr_completion(mqp);

	umr_finalize_common(mqp);

	mem_sig = block->attr.mem.sig_type != MLX5_SIG_TYPE_NONE;
	wire_sig = block->attr.wire.sig_type != MLX5_SIG_TYPE_NONE;

	if (mem_sig) {
		ts = psv_transient_signature(block->attr.mem.sig_type,
					     &block->attr.mem.sig);
		mlx5_umr_set_psv(mqp, block->mem_psv->index, ts, wire_sig);
	}

	if (wire_sig) {
		ts = psv_transient_signature(block->attr.wire.sig_type,
					     &block->attr.wire.sig);
		mlx5_umr_set_psv(mqp, block->wire_psv->index, ts, false);
	}
}

static inline int block_size_to_bytes(enum mlx5dv_block_size data_unit_size)
{
	switch (data_unit_size) {
	case MLX5DV_BLOCK_SIZE_512:
		return 512;
	case MLX5DV_BLOCK_SIZE_520:
		return 520;
	case MLX5DV_BLOCK_SIZE_4048:
		return 4048;
	case MLX5DV_BLOCK_SIZE_4096:
		return 4096;
	case MLX5DV_BLOCK_SIZE_4160:
		return 4160;
	default:
		return -1;
	}
}

static void crypto_umr_wqe_finalize(struct mlx5_qp *mqp)
{
	struct mlx5_context *ctx = to_mctx(mqp->ibv_qp->context);
	struct mlx5_mkey *mkey = mqp->cur_mkey;
	void *seg;
	void *qend = mqp->sq.qend;
	struct mlx5_wqe_umr_ctrl_seg *umr_ctrl;
	struct mlx5_wqe_mkey_context_seg *mk;
	size_t cur_data_size;
	size_t max_data_size;
	size_t bsf_size = 0;
	bool set_crypto_bsf = false;
	bool set_psv = false;
	int ret;

	seg = (void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg);
	umr_ctrl = seg;
	seg += sizeof(struct mlx5_wqe_umr_ctrl_seg);
	if (unlikely(seg == qend))
		seg = mlx5_get_send_wqe(mqp, 0);
	mk = seg;

	if (mkey->sig && upd_mkc_sig_err_cnt(mkey, umr_ctrl, mk) &&
	    mkey->sig->block.state == MLX5_MKEY_BSF_STATE_SET)
		set_psv = true;

	/* Length must fit block size in single block encryption. */
	if ((mkey->crypto->state == MLX5_MKEY_BSF_STATE_UPDATED ||
	     mkey->crypto->state == MLX5_MKEY_BSF_STATE_SET) &&
	    (ctx->crypto_caps.crypto_engines &
		    MLX5DV_CRYPTO_ENGINES_CAP_AES_XTS_SINGLE_BLOCK) &&
	    !(ctx->crypto_caps.crypto_engines &
		    MLX5DV_CRYPTO_ENGINES_CAP_AES_XTS_MULTI_BLOCK)) {
		int block_size =
			block_size_to_bytes(mkey->crypto->data_unit_size);
		if (block_size < 0 || mkey->length > block_size) {
			mqp->err = EINVAL;
			return;
		}
	}

	if (!(mkey->sig &&
	      mkey->sig->block.state == MLX5_MKEY_BSF_STATE_UPDATED) &&
	    !(mkey->crypto->state == MLX5_MKEY_BSF_STATE_UPDATED) &&
	    !(mkey->sig && mkey->sig->block.state == MLX5_MKEY_BSF_STATE_RESET))
		goto umr_finalize;

	if (mkey->sig) {
		bsf_size += sizeof(struct mlx5_bsf);

		if (mkey->sig->block.state == MLX5_MKEY_BSF_STATE_UPDATED)
			set_psv = true;
	}

	if (mkey->crypto->state == MLX5_MKEY_BSF_STATE_UPDATED ||
	    mkey->crypto->state == MLX5_MKEY_BSF_STATE_SET) {
		bsf_size += sizeof(struct mlx5_crypto_bsf);
		set_crypto_bsf = true;
	}

	cur_data_size = be16toh(umr_ctrl->klm_octowords) * 16;
	max_data_size =
		mqp->max_inline_data + sizeof(struct mlx5_wqe_inl_data_seg);
	if (unlikely((cur_data_size + bsf_size) > max_data_size)) {
		mqp->err = ENOMEM;
		return;
	}

	/* The length must fit the raw_data_size of the BSF. */
	if (unlikely(mkey->length > UINT32_MAX)) {
		mqp->err = EINVAL;
		return;
	}

	/*
	 * Handle the case when the size of the previously written data segment
	 * was bigger than MLX5_SEND_WQE_BB and it overlapped the end of the SQ.
	 * The BSF segment needs to come just after it for this UMR WQE.
	 */
	seg = mqp->cur_data + cur_data_size;
	if (unlikely(seg >= qend))
		seg = seg - qend + mlx5_get_send_wqe(mqp, 0);

	if (mkey->sig) {
		/* If sig and crypto are enabled, sig BSF must be set */
		ret = mlx5_umr_fill_sig_bsf(seg, &mkey->sig->block,
					    set_crypto_bsf);
		if (ret) {
			mqp->err = ret;
			return;
		}

		seg += sizeof(struct mlx5_bsf);
		if (unlikely(seg == qend))
			seg = mlx5_get_send_wqe(mqp, 0);
	}

	if (set_crypto_bsf) {
		ret = mlx5_umr_fill_crypto_bsf(ctx, seg, mkey->crypto,
					       mkey->sig ? &mkey->sig->block :
							   NULL);
		if (ret) {
			mqp->err = ret;
			return;
		}
	}

	umr_enable_bsf(mqp, bsf_size, umr_ctrl, mk);
umr_finalize:
	if (set_psv)
		umr_finalize_and_set_psvs(mqp, &mkey->sig->block);
	else
		umr_finalize_common(mqp);
}

static void umr_wqe_finalize(struct mlx5_qp *mqp)
{
	struct mlx5_mkey *mkey = mqp->cur_mkey;
	struct mlx5_sig_block *block;
	void *seg;
	void *qend = mqp->sq.qend;
	struct mlx5_wqe_umr_ctrl_seg *umr_ctrl;
	struct mlx5_wqe_mkey_context_seg *mk;
	bool set_psv = false;
	size_t cur_data_size;
	size_t max_data_size;
	size_t bsf_size = sizeof(struct mlx5_bsf);
	int ret;

	if (!mkey->sig && !mkey->crypto) {
		umr_finalize_common(mqp);
		return;
	}

	if (mkey->crypto) {
		crypto_umr_wqe_finalize(mqp);
		return;
	}

	seg = (void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg);
	umr_ctrl = seg;
	seg += sizeof(struct mlx5_wqe_umr_ctrl_seg);
	if (unlikely(seg == qend))
		seg = mlx5_get_send_wqe(mqp, 0);
	mk = seg;

	block = &mkey->sig->block;
	/* Disable BSF for the MKEY if the block signature is not configured. */
	if (block->state != MLX5_MKEY_BSF_STATE_UPDATED &&
	    block->state != MLX5_MKEY_BSF_STATE_SET) {
		/*
		 * Set bsf_enable bit in the mask to update the
		 * corresponding bit in the MKEY context. The new value
		 * is 0 (BSF is disabled) because the MKEY context
		 * segment was zeroed in the mkey conf builder.
		 */
		umr_ctrl->mkey_mask |= htobe64(MLX5_WQE_UMR_CTRL_MKEY_MASK_BSF_ENABLE);
	}

	if (upd_mkc_sig_err_cnt(mkey, umr_ctrl, mk) &&
	    block->state == MLX5_MKEY_BSF_STATE_SET)
		set_psv = true;

	if (block->state != MLX5_MKEY_BSF_STATE_UPDATED) {
		if (set_psv)
			umr_finalize_and_set_psvs(mqp, block);
		else
			umr_finalize_common(mqp);
		return;
	}

	cur_data_size = be16toh(umr_ctrl->klm_octowords) * 16;
	max_data_size =
		mqp->max_inline_data + sizeof(struct mlx5_wqe_inl_data_seg);
	if (unlikely((cur_data_size + bsf_size) > max_data_size)) {
		mqp->err = ENOMEM;
		return;
	}

	/* The length must fit the raw_data_size of the BSF. */
	if (unlikely(mkey->length > UINT32_MAX)) {
		mqp->err = EINVAL;
		return;
	}

	/*
	 * Handle the case when the size of the previously written data segment
	 * was bigger than MLX5_SEND_WQE_BB and it overlapped the end of the SQ.
	 * The BSF segment needs to come just after it for this UMR WQE.
	 */
	seg = mqp->cur_data + cur_data_size;
	if (unlikely(seg >= qend))
		seg = seg - qend + mlx5_get_send_wqe(mqp, 0);

	ret = mlx5_umr_fill_sig_bsf(seg, &mkey->sig->block, false);
	if (ret) {
		mqp->err = ret;
		return;
	}

	umr_enable_bsf(mqp, bsf_size, umr_ctrl, mk);
	umr_finalize_and_set_psvs(mqp, block);
}

static void mlx5_send_wr_mkey_configure(struct mlx5dv_qp_ex *dv_qp,
					struct mlx5dv_mkey *dv_mkey,
					uint8_t num_setters,
					struct mlx5dv_mkey_conf_attr *attr)
{
	struct mlx5_qp *mqp = mqp_from_mlx5dv_qp_ex(dv_qp);
	struct mlx5_context *mctx = to_mctx(mqp->ibv_qp->context);
	struct ibv_qp_ex *ibqp = &mqp->verbs_qp.qp_ex;
	struct mlx5_wqe_umr_ctrl_seg *umr_ctrl;
	struct mlx5_wqe_mkey_context_seg *mk;
	struct mlx5_mkey *mkey = container_of(dv_mkey, struct mlx5_mkey,
					      dv_mkey);
	uint64_t mkey_mask;
	void *qend = mqp->sq.qend;
	void *seg;

	if (unlikely(!(ibqp->wr_flags & IBV_SEND_INLINE))) {
		mqp->err = EOPNOTSUPP;
		return;
	}

	if (unlikely(!check_comp_mask(attr->conf_flags,
				      MLX5DV_MKEY_CONF_FLAG_RESET_SIG_ATTR) ||
		     attr->comp_mask)) {
		mqp->err = EOPNOTSUPP;
		return;
	}

	_common_wqe_init(ibqp, IBV_WR_DRIVER1);
	mqp->cur_mkey = mkey;
	mqp->cur_size = sizeof(struct mlx5_wqe_ctrl_seg) / 16;
	mqp->cur_ctrl->imm = htobe32(dv_mkey->lkey);
	/*
	 * There is no need to check (umr_ctrl == qend) here because the WQE
	 * control and UMR control segments are always in the same WQEBB.
	 */
	seg = umr_ctrl =
		(void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg);
	memset(umr_ctrl, 0, sizeof(*umr_ctrl));
	mkey_mask = MLX5_WQE_UMR_CTRL_MKEY_MASK_FREE;

	seg += sizeof(struct mlx5_wqe_umr_ctrl_seg);
	mqp->cur_size += sizeof(struct mlx5_wqe_umr_ctrl_seg) / 16;

	if (unlikely(seg == qend))
		seg = mlx5_get_send_wqe(mqp, 0);

	mk = seg;
	memset(mk, 0, sizeof(*mk));
	if (unlikely(dv_mkey->lkey & 0xff &&
		     !(mctx->flags &
		       MLX5_CTX_FLAGS_MKEY_UPDATE_TAG_SUPPORTED))) {
		mqp->err = EOPNOTSUPP;
		return;
	}
	mk->qpn_mkey = htobe32(0xffffff00 | (dv_mkey->lkey & 0xff));
	mkey_mask |= MLX5_WQE_UMR_CTRL_MKEY_MASK_MKEY;

	seg += sizeof(*mk);
	mqp->cur_size += (sizeof(*mk) / 16);

	if (unlikely(seg == qend))
		seg = mlx5_get_send_wqe(mqp, 0);

	mqp->cur_data = seg;
	umr_ctrl->flags = MLX5_WQE_UMR_CTRL_FLAG_INLINE;

	if (mkey->sig) {
		if (attr->conf_flags & MLX5DV_MKEY_CONF_FLAG_RESET_SIG_ATTR) {
			mkey->sig->block.attr.mem.sig_type = MLX5_SIG_TYPE_NONE;
			mkey->sig->block.attr.wire.sig_type =
				MLX5_SIG_TYPE_NONE;
			mkey->sig->block.state = MLX5_MKEY_BSF_STATE_RESET;
		} else {
			if (mkey->sig->block.state ==
			    MLX5_MKEY_BSF_STATE_UPDATED)
				mkey->sig->block.state =
					MLX5_MKEY_BSF_STATE_SET;
			else if (mkey->sig->block.state ==
				 MLX5_MKEY_BSF_STATE_RESET)
				mkey->sig->block.state =
					MLX5_MKEY_BSF_STATE_INIT;
		}
	}

	if (mkey->crypto && mkey->crypto->state == MLX5_MKEY_BSF_STATE_UPDATED)
		mkey->crypto->state = MLX5_MKEY_BSF_STATE_SET;

	umr_ctrl->mkey_mask = htobe64(mkey_mask);

	mqp->fm_cache = MLX5_WQE_CTRL_INITIATOR_SMALL_FENCE;
	mqp->inl_wqe = 1;

	if (!num_setters) {
		umr_wqe_finalize(mqp);
	} else {
		mqp->cur_setters_cnt = 0;
		mqp->num_mkey_setters = num_setters;
	}
}

static void mlx5_send_wr_set_mkey_access_flags(struct mlx5dv_qp_ex *dv_qp,
					       uint32_t access_flags)
{
	struct mlx5_qp *mqp = mqp_from_mlx5dv_qp_ex(dv_qp);
	void *seg;
	void *qend = mqp->sq.qend;
	struct mlx5_wqe_umr_ctrl_seg *umr_ctrl;
	__be64 access_flags_mask =
		htobe64(MLX5_WQE_UMR_CTRL_MKEY_MASK_ACCESS_LOCAL_WRITE |
			MLX5_WQE_UMR_CTRL_MKEY_MASK_ACCESS_REMOTE_READ |
			MLX5_WQE_UMR_CTRL_MKEY_MASK_ACCESS_REMOTE_WRITE |
			MLX5_WQE_UMR_CTRL_MKEY_MASK_ACCESS_ATOMIC);
	struct mlx5_wqe_mkey_context_seg *mk;

	if (unlikely(mqp->err))
		return;

	if (unlikely(!mqp->cur_mkey)) {
		mqp->err = EINVAL;
		return;
	}

	if (unlikely(!check_comp_mask(access_flags,
				      IBV_ACCESS_LOCAL_WRITE |
				      IBV_ACCESS_REMOTE_WRITE |
				      IBV_ACCESS_REMOTE_READ |
				      IBV_ACCESS_REMOTE_ATOMIC))) {
		mqp->err = EINVAL;
		return;
	}

	seg = (void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg);
	umr_ctrl = seg;

	/* Return an error if the setter is called twice per WQE. */
	if (umr_ctrl->mkey_mask & access_flags_mask) {
		mqp->err = EINVAL;
		return;
	}

	umr_ctrl->mkey_mask |= access_flags_mask;
	seg += sizeof(struct mlx5_wqe_umr_ctrl_seg);
	if (unlikely(seg == qend))
		seg = mlx5_get_send_wqe(mqp, 0);
	mk = seg;
	mk->access_flags = get_umr_mr_flags(access_flags);

	mqp->cur_setters_cnt++;
	if (mqp->cur_setters_cnt == mqp->num_mkey_setters)
		umr_wqe_finalize(mqp);
}

static void mlx5_send_wr_set_mkey_layout(struct mlx5dv_qp_ex *dv_qp,
					 uint32_t repeat_count,
					 uint16_t num_entries,
					 const struct mlx5dv_mr_interleaved *data,
					 const struct ibv_sge *sge)
{
	struct mlx5_qp *mqp = mqp_from_mlx5dv_qp_ex(dv_qp);
	struct mlx5_mkey *mkey = mqp->cur_mkey;
	struct mlx5_wqe_umr_ctrl_seg *umr_ctrl;
	struct mlx5_wqe_mkey_context_seg *mk;
	int xlat_size;
	int size;
	uint64_t reglen = 0;
	void *qend = mqp->sq.qend;
	void *seg;
	uint16_t max_entries;

	if (unlikely(mqp->err))
		return;

	if (unlikely(!mkey)) {
		mqp->err = EINVAL;
		return;
	}

	max_entries = data ?
		min_t(size_t,
		      (mqp->max_inline_data + sizeof(struct mlx5_wqe_inl_data_seg)) /
				sizeof(struct mlx5_wqe_umr_repeat_ent_seg) - 1,
		      mkey->num_desc) :
		min_t(size_t,
		      (mqp->max_inline_data + sizeof(struct mlx5_wqe_inl_data_seg)) /
				sizeof(struct mlx5_wqe_data_seg),
		      mkey->num_desc);

	if (unlikely(num_entries > max_entries)) {
		mqp->err = ENOMEM;
		return;
	}

	seg = (void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg);
	umr_ctrl = seg;

	/* Check whether the data layout is already set. */
	if (umr_ctrl->klm_octowords) {
		mqp->err = EINVAL;
		return;
	}
	seg += sizeof(struct mlx5_wqe_umr_ctrl_seg);
	if (unlikely(seg == qend))
		seg = mlx5_get_send_wqe(mqp, 0);

	mk = seg;
	seg = mqp->cur_data;

	if (data)
		umr_strided_seg_create(mqp, repeat_count, num_entries, data,
				       seg, qend, &size, &xlat_size, &reglen);
	else
		umr_sg_list_create(mqp, num_entries, sge, seg, qend, &size,
				   &xlat_size, &reglen);

	mk->len = htobe64(reglen);
	umr_ctrl->mkey_mask |= htobe64(MLX5_WQE_UMR_CTRL_MKEY_MASK_LEN);
	umr_ctrl->klm_octowords = htobe16(align(xlat_size, 64) / 16);
	mqp->cur_size += size / 16;
	mkey->length = reglen;

	mqp->cur_setters_cnt++;
	if (mqp->cur_setters_cnt == mqp->num_mkey_setters)
		umr_wqe_finalize(mqp);
}

static void mlx5_send_wr_set_mkey_layout_interleaved(struct mlx5dv_qp_ex *dv_qp,
						     uint32_t repeat_count,
						     uint16_t num_interleaved,
						     const struct mlx5dv_mr_interleaved *data)
{
	mlx5_send_wr_set_mkey_layout(dv_qp, repeat_count, num_interleaved,
				     data, NULL);
}

static void mlx5_send_wr_mr_interleaved(struct mlx5dv_qp_ex *dv_qp,
					struct mlx5dv_mkey *mkey,
					uint32_t access_flags,
					uint32_t repeat_count,
					uint16_t num_interleaved,
					struct mlx5dv_mr_interleaved *data)
{
	struct mlx5dv_mkey_conf_attr attr = {};

	mlx5_send_wr_mkey_configure(dv_qp, mkey, 2, &attr);
	mlx5_send_wr_set_mkey_access_flags(dv_qp, access_flags);
	mlx5_send_wr_set_mkey_layout(dv_qp, repeat_count, num_interleaved,
				     data, NULL);
}

static void mlx5_send_wr_set_mkey_layout_list(struct mlx5dv_qp_ex *dv_qp,
					      uint16_t num_sges,
					      const struct ibv_sge *sge)
{
	mlx5_send_wr_set_mkey_layout(dv_qp, 0, num_sges, NULL, sge);
}

static inline void mlx5_send_wr_mr_list(struct mlx5dv_qp_ex *dv_qp,
					struct mlx5dv_mkey *mkey,
					uint32_t access_flags,
					uint16_t num_sges,
					struct ibv_sge *sge)
{
	struct mlx5dv_mkey_conf_attr attr = {};

	mlx5_send_wr_mkey_configure(dv_qp, mkey, 2, &attr);
	mlx5_send_wr_set_mkey_access_flags(dv_qp, access_flags);
	mlx5_send_wr_set_mkey_layout(dv_qp, 0, num_sges, NULL, sge);
}

static bool mlx5_validate_sig_t10dif(const struct mlx5dv_sig_t10dif *dif)
{
	if (unlikely(dif->bg != 0 && dif->bg != 0xffff))
		return false;

	if (unlikely(dif->bg_type != MLX5DV_SIG_T10DIF_CRC &&
		     dif->bg_type != MLX5DV_SIG_T10DIF_CSUM))
		return false;

	if (unlikely(!check_comp_mask(dif->flags,
				      MLX5DV_SIG_T10DIF_FLAG_REF_REMAP |
				      MLX5DV_SIG_T10DIF_FLAG_APP_ESCAPE |
				      MLX5DV_SIG_T10DIF_FLAG_APP_REF_ESCAPE)))
		return false;

	return true;
}

static bool mlx5_validate_sig_crc(const struct mlx5dv_sig_crc *crc)
{
	switch (crc->type) {
	case MLX5DV_SIG_CRC_TYPE_CRC32:
	case MLX5DV_SIG_CRC_TYPE_CRC32C:
		if (unlikely(crc->seed != 0 && crc->seed != UINT32_MAX))
			return false;
		break;
	case MLX5DV_SIG_CRC_TYPE_CRC64_XP10:
		if (unlikely(crc->seed != 0 && crc->seed != UINT64_MAX))
			return false;
		break;
	default:
		return false;
	}

	return true;
}

static bool mlx5_validate_sig_block_domain(const struct mlx5dv_sig_block_domain *domain)
{
	if (unlikely(domain->block_size < MLX5DV_BLOCK_SIZE_512 ||
		     domain->block_size > MLX5DV_BLOCK_SIZE_4160))
		return false;

	if (unlikely(domain->comp_mask))
		return false;

	switch (domain->sig_type) {
	case MLX5DV_SIG_TYPE_T10DIF:
		if (unlikely(!mlx5_validate_sig_t10dif(domain->sig.dif)))
			return false;
		break;
	case MLX5DV_SIG_TYPE_CRC:
		if (unlikely(!mlx5_validate_sig_crc(domain->sig.crc)))
			return false;
		break;
	default:
		return false;
	}

	return true;
}

static void mlx5_copy_sig_block_domain(const struct mlx5dv_sig_block_domain *src,
				       struct mlx5_sig_block_domain *dst)
{
	if (!src) {
		dst->sig_type = MLX5_SIG_TYPE_NONE;
		return;
	}

	if (src->sig_type == MLX5DV_SIG_TYPE_CRC) {
		dst->sig.crc = *src->sig.crc;
		dst->sig_type = MLX5_SIG_TYPE_CRC;
	} else {
		dst->sig.dif = *src->sig.dif;
		dst->sig_type = MLX5_SIG_TYPE_T10DIF;
	}

	dst->block_size = src->block_size;
}

static void mlx5_send_wr_set_mkey_sig_block(struct mlx5dv_qp_ex *dv_qp,
					    const struct mlx5dv_sig_block_attr *dv_attr)
{
	struct mlx5_qp *mqp = mqp_from_mlx5dv_qp_ex(dv_qp);
	struct mlx5_mkey *mkey = mqp->cur_mkey;
	struct mlx5_sig_block *sig_block;

	if (unlikely(mqp->err))
		return;

	if (unlikely(!mkey)) {
		mqp->err = EINVAL;
		return;
	}

	if (unlikely(!mkey->sig)) {
		mqp->err = EINVAL;
		return;
	}

	/* Check whether the setter is already called for the current UMR WQE. */
	sig_block = &mkey->sig->block;
	if (unlikely(sig_block->state == MLX5_MKEY_BSF_STATE_UPDATED)) {
		mqp->err = EINVAL;
		return;
	}

	if (unlikely(!dv_attr->mem && !dv_attr->wire)) {
		mqp->err = EINVAL;
		return;
	}

	if (unlikely(!check_comp_mask(dv_attr->flags,
				      MLX5DV_SIG_BLOCK_ATTR_FLAG_COPY_MASK))) {
		mqp->err = EINVAL;
		return;
	}

	if (unlikely(dv_attr->comp_mask)) {
		mqp->err = EINVAL;
		return;
	}

	if (dv_attr->mem) {
		if (unlikely(!mlx5_validate_sig_block_domain(dv_attr->mem))) {
			mqp->err = EINVAL;
			return;
		}
	}

	if (dv_attr->wire) {
		if (unlikely(!mlx5_validate_sig_block_domain(dv_attr->wire))) {
			mqp->err = EINVAL;
			return;
		}
	}

	sig_block = &mkey->sig->block;
	mlx5_copy_sig_block_domain(dv_attr->mem, &sig_block->attr.mem);
	mlx5_copy_sig_block_domain(dv_attr->wire, &sig_block->attr.wire);
	sig_block->attr.flags = dv_attr->flags;
	sig_block->attr.check_mask = dv_attr->check_mask;
	sig_block->attr.copy_mask = dv_attr->copy_mask;

	sig_block->state = MLX5_MKEY_BSF_STATE_UPDATED;

	mqp->cur_setters_cnt++;
	if (mqp->cur_setters_cnt == mqp->num_mkey_setters)
		umr_wqe_finalize(mqp);
}

static void
mlx5_send_wr_set_mkey_crypto(struct mlx5dv_qp_ex *dv_qp,
			     const struct mlx5dv_crypto_attr *dv_attr)
{
	struct mlx5_qp *mqp = mqp_from_mlx5dv_qp_ex(dv_qp);
	struct mlx5_mkey *mkey = mqp->cur_mkey;
	struct mlx5_crypto_attr *crypto_attr;

	if (unlikely(mqp->err))
		return;

	if (unlikely(!mkey)) {
		mqp->err = EINVAL;
		return;
	}

	if (unlikely(!mkey->crypto)) {
		mqp->err = EINVAL;
		return;
	}

	/* Check whether the setter is already called for the current UMR WQE */
	crypto_attr = mkey->crypto;
	if (unlikely(crypto_attr->state == MLX5_MKEY_BSF_STATE_UPDATED)) {
		mqp->err = EINVAL;
		return;
	}

	if (unlikely(dv_attr->comp_mask)) {
		mqp->err = EINVAL;
		return;
	}

	if (unlikely(dv_attr->crypto_standard !=
		     MLX5DV_CRYPTO_STANDARD_AES_XTS)) {
		mqp->err = EINVAL;
		return;
	}

	if (unlikely(
		    dv_attr->signature_crypto_order !=
			    MLX5DV_SIGNATURE_CRYPTO_ORDER_SIGNATURE_AFTER_CRYPTO_ON_TX &&
		    dv_attr->signature_crypto_order !=
			    MLX5DV_SIGNATURE_CRYPTO_ORDER_SIGNATURE_BEFORE_CRYPTO_ON_TX)) {
		mqp->err = EINVAL;
		return;
	}

	if (unlikely(dv_attr->data_unit_size < MLX5DV_BLOCK_SIZE_512 ||
		     dv_attr->data_unit_size > MLX5DV_BLOCK_SIZE_4160)) {
		mqp->err = EINVAL;
		return;
	}

	crypto_attr->crypto_standard = dv_attr->crypto_standard;
	crypto_attr->encrypt_on_tx = dv_attr->encrypt_on_tx;
	crypto_attr->signature_crypto_order = dv_attr->signature_crypto_order;
	crypto_attr->data_unit_size = dv_attr->data_unit_size;
	crypto_attr->dek = dv_attr->dek;
	memcpy(crypto_attr->initial_tweak, dv_attr->initial_tweak,
	       sizeof(crypto_attr->initial_tweak));
	memcpy(crypto_attr->keytag, dv_attr->keytag,
	       sizeof(crypto_attr->keytag));

	crypto_attr->state = MLX5_MKEY_BSF_STATE_UPDATED;

	mqp->cur_setters_cnt++;
	if (mqp->cur_setters_cnt == mqp->num_mkey_setters)
		umr_wqe_finalize(mqp);
}

static void mlx5_send_wr_set_dc_addr(struct mlx5dv_qp_ex *dv_qp,
				     struct ibv_ah *ah,
				     uint32_t remote_dctn,
				     uint64_t remote_dc_key)
{
	struct mlx5_qp *mqp = mqp_from_mlx5dv_qp_ex(dv_qp);
	struct mlx5_wqe_datagram_seg *dseg =
		(void *)mqp->cur_ctrl + sizeof(struct mlx5_wqe_ctrl_seg);
	struct mlx5_ah *mah = to_mah(ah);

	memcpy(&dseg->av, &mah->av, sizeof(dseg->av));
	dseg->av.dqp_dct |= htobe32(remote_dctn | MLX5_EXTENDED_UD_AV);
	dseg->av.key.dc_key = htobe64(remote_dc_key);

	if (mqp->cur_setters_cnt == WQE_REQ_SETTERS_UD_XRC_DC - 1)
		_common_wqe_finalize(mqp);
	else
		mqp->cur_setters_cnt++;
}

static void mlx5_send_wr_set_dc_addr_stream(struct mlx5dv_qp_ex *dv_qp,
					    struct ibv_ah *ah,
					    uint32_t remote_dctn,
					    uint64_t remote_dc_key,
					    uint16_t stream_id)
{
	struct mlx5_qp *mqp = mqp_from_mlx5dv_qp_ex(dv_qp);

	mqp->cur_ctrl->dci_stream_channel_id = htobe16(stream_id);
	mlx5_send_wr_set_dc_addr(dv_qp, ah, remote_dctn, remote_dc_key);
}

static inline void raw_wqe_init(struct ibv_qp_ex *ibqp)
{
	struct mlx5_qp *mqp = to_mqp((struct ibv_qp *)ibqp);
	uint32_t idx;

	if (unlikely(mlx5_wq_overflow(&mqp->sq, mqp->nreq,
				      to_mcq(ibqp->qp_base.send_cq)))) {
		FILE *fp = to_mctx(((struct ibv_qp *)ibqp)->context)->dbg_fp;

		mlx5_dbg(fp, MLX5_DBG_QP_SEND, "Work queue overflow\n");

		if (!mqp->err)
			mqp->err = ENOMEM;

		return;
	}

	idx = mqp->sq.cur_post & (mqp->sq.wqe_cnt - 1);
	mqp->sq.wrid[idx] = ibqp->wr_id;
	mqp->sq.wqe_head[idx] = mqp->sq.head + mqp->nreq;
	mqp->sq.wr_data[idx] = IBV_WC_DRIVER2;

	mqp->fm_cache = 0;
	mqp->cur_ctrl = mlx5_get_send_wqe(mqp, idx);
}

static void mlx5_wr_raw_wqe(struct mlx5dv_qp_ex *mqp_ex, const void *wqe)
{
	struct mlx5_wqe_ctrl_seg *ctrl = (struct mlx5_wqe_ctrl_seg *)wqe;
	struct mlx5_qp *mqp = mqp_from_mlx5dv_qp_ex(mqp_ex);
	struct ibv_qp_ex *ibqp = ibv_qp_to_qp_ex(mqp->ibv_qp);
	uint8_t ds = be32toh(ctrl->qpn_ds) & 0x3f;
	int wq_left;

	raw_wqe_init(ibqp);

	wq_left = mqp->sq.qend - (void *)mqp->cur_ctrl;
	if (likely(wq_left >= ds << 4)) {
		memcpy(mqp->cur_ctrl, wqe, ds << 4);
	} else {
		memcpy(mqp->cur_ctrl, wqe, wq_left);
		memcpy(mlx5_get_send_wqe(mqp, 0), wqe + wq_left,
		       (ds << 4) - wq_left);
	}
	mqp->cur_ctrl->opmod_idx_opcode =
		htobe32((be32toh(ctrl->opmod_idx_opcode) & 0xff0000ff) |
			((mqp->sq.cur_post & 0xffff) << 8));

	mqp->cur_size = ds;
	mqp->nreq++;
	__wqe_finalize(mqp);
}

static inline void mlx5_wr_memcpy(struct mlx5dv_qp_ex *mqp_ex,
				  uint32_t dest_lkey, uint64_t dest_addr,
				  uint32_t src_lkey, uint64_t src_addr,
				  size_t length)
				  ALWAYS_INLINE;
static inline void mlx5_wr_memcpy(struct mlx5dv_qp_ex *mqp_ex,
				  uint32_t dest_lkey, uint64_t dest_addr,
				  uint32_t src_lkey, uint64_t src_addr,
				  size_t length)
{
	struct mlx5_qp *mqp = mqp_from_mlx5dv_qp_ex(mqp_ex);
	struct ibv_qp_ex *ibqp = &mqp->verbs_qp.qp_ex;
	struct mlx5_pd *mpd = to_mpd(mqp->ibv_qp->pd);
	struct mlx5_mmo_wqe *dma_wqe;

	if (unlikely(!length || length > to_mctx(mqp->ibv_qp->context)
						 ->dma_mmo_caps.dma_max_size)) {
		if (!mqp->err)
			mqp->err = EINVAL;
		return;
	}

	if (length == MLX5_DMA_MMO_MAX_SIZE)
		/* 2 Gbyte is represented as 0 in data segment byte count */
		length = 0;

	_common_wqe_init_op(ibqp, -1, MLX5_OPCODE_MMO);
	mqp->cur_ctrl->opmod_idx_opcode =
		htobe32((be32toh(mqp->cur_ctrl->opmod_idx_opcode) & 0xffffff) |
			(MLX5_OPC_MOD_MMO_DMA << 24));

	dma_wqe = (struct mlx5_mmo_wqe *)mqp->cur_ctrl;
	dma_wqe->mmo_meta.mmo_control_31_0 = 0;
	dma_wqe->mmo_meta.local_key = htobe32(mpd->opaque_mr->lkey);
	dma_wqe->mmo_meta.local_address = htobe64((uint64_t)(uintptr_t)mpd->opaque_buf);

	mlx5dv_set_data_seg(&dma_wqe->src, length, src_lkey, src_addr);
	mlx5dv_set_data_seg(&dma_wqe->dest, length, dest_lkey, dest_addr);

	mqp->cur_size = sizeof(*dma_wqe) / 16;
	mqp->nreq++;
	_common_wqe_finalize(mqp);
}

enum {
	MLX5_SUPPORTED_SEND_OPS_FLAGS_RC =
		IBV_QP_EX_WITH_SEND |
		IBV_QP_EX_WITH_SEND_WITH_INV |
		IBV_QP_EX_WITH_SEND_WITH_IMM |
		IBV_QP_EX_WITH_RDMA_WRITE |
		IBV_QP_EX_WITH_RDMA_WRITE_WITH_IMM |
		IBV_QP_EX_WITH_RDMA_READ |
		IBV_QP_EX_WITH_ATOMIC_CMP_AND_SWP |
		IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD |
		IBV_QP_EX_WITH_LOCAL_INV |
		IBV_QP_EX_WITH_BIND_MW,
	MLX5_SUPPORTED_SEND_OPS_FLAGS_XRC =
		MLX5_SUPPORTED_SEND_OPS_FLAGS_RC,
	MLX5_SUPPORTED_SEND_OPS_FLAGS_DCI =
		MLX5_SUPPORTED_SEND_OPS_FLAGS_RC,
	MLX5_SUPPORTED_SEND_OPS_FLAGS_UD =
		IBV_QP_EX_WITH_SEND |
		IBV_QP_EX_WITH_SEND_WITH_IMM,
	MLX5_SUPPORTED_SEND_OPS_FLAGS_UC =
		IBV_QP_EX_WITH_SEND |
		IBV_QP_EX_WITH_SEND_WITH_INV |
		IBV_QP_EX_WITH_SEND_WITH_IMM |
		IBV_QP_EX_WITH_RDMA_WRITE |
		IBV_QP_EX_WITH_RDMA_WRITE_WITH_IMM |
		IBV_QP_EX_WITH_LOCAL_INV |
		IBV_QP_EX_WITH_BIND_MW,
	MLX5_SUPPORTED_SEND_OPS_FLAGS_RAW_PACKET =
		IBV_QP_EX_WITH_SEND |
		IBV_QP_EX_WITH_TSO,
};

static void fill_wr_builders_rc_xrc_dc(struct ibv_qp_ex *ibqp)
{
	ibqp->wr_send = mlx5_send_wr_send_other;
	ibqp->wr_send_imm = mlx5_send_wr_send_imm;
	ibqp->wr_send_inv = mlx5_send_wr_send_inv;
	ibqp->wr_rdma_write = mlx5_send_wr_rdma_write;
	ibqp->wr_rdma_write_imm = mlx5_send_wr_rdma_write_imm;
	ibqp->wr_rdma_read = mlx5_send_wr_rdma_read;
	ibqp->wr_atomic_cmp_swp = mlx5_send_wr_atomic_cmp_swp;
	ibqp->wr_atomic_fetch_add = mlx5_send_wr_atomic_fetch_add;
	ibqp->wr_bind_mw = mlx5_send_wr_bind_mw;
	ibqp->wr_local_inv = mlx5_send_wr_local_inv;
}

static void fill_wr_builders_uc(struct ibv_qp_ex *ibqp)
{
	ibqp->wr_send = mlx5_send_wr_send_other;
	ibqp->wr_send_imm = mlx5_send_wr_send_imm;
	ibqp->wr_send_inv = mlx5_send_wr_send_inv;
	ibqp->wr_rdma_write = mlx5_send_wr_rdma_write;
	ibqp->wr_rdma_write_imm = mlx5_send_wr_rdma_write_imm;
	ibqp->wr_bind_mw = mlx5_send_wr_bind_mw;
	ibqp->wr_local_inv = mlx5_send_wr_local_inv;
}

static void fill_wr_builders_ud(struct ibv_qp_ex *ibqp)
{
	ibqp->wr_send = mlx5_send_wr_send_other;
	ibqp->wr_send_imm = mlx5_send_wr_send_imm;
}

static void fill_wr_builders_eth(struct ibv_qp_ex *ibqp)
{
	ibqp->wr_send = mlx5_send_wr_send_eth;
	ibqp->wr_send_tso = mlx5_send_wr_send_tso;
}

static void fill_wr_setters_rc_uc(struct ibv_qp_ex *ibqp)
{
	ibqp->wr_set_sge = mlx5_send_wr_set_sge_rc_uc;
	ibqp->wr_set_sge_list = mlx5_send_wr_set_sge_list_rc_uc;
	ibqp->wr_set_inline_data = mlx5_send_wr_set_inline_data_rc_uc;
	ibqp->wr_set_inline_data_list = mlx5_send_wr_set_inline_data_list_rc_uc;
}

static void fill_wr_setters_ud_xrc_dc(struct ibv_qp_ex *ibqp)
{
	ibqp->wr_set_sge = mlx5_send_wr_set_sge_ud_xrc_dc;
	ibqp->wr_set_sge_list = mlx5_send_wr_set_sge_list_ud_xrc_dc;
	ibqp->wr_set_inline_data = mlx5_send_wr_set_inline_data_ud_xrc_dc;
	ibqp->wr_set_inline_data_list = mlx5_send_wr_set_inline_data_list_ud_xrc_dc;
}

static void fill_wr_setters_eth(struct ibv_qp_ex *ibqp)
{
	ibqp->wr_set_sge = mlx5_send_wr_set_sge_eth;
	ibqp->wr_set_sge_list = mlx5_send_wr_set_sge_list_eth;
	ibqp->wr_set_inline_data = mlx5_send_wr_set_inline_data_eth;
	ibqp->wr_set_inline_data_list = mlx5_send_wr_set_inline_data_list_eth;
}

void mlx5_qp_fill_wr_complete_error(struct mlx5_qp *mqp)
{
	struct ibv_qp_ex *ibqp = &mqp->verbs_qp.qp_ex;

	if (ibqp->wr_complete)
		ibqp->wr_complete = mlx5_send_wr_complete_error;
}

void mlx5_qp_fill_wr_complete_real(struct mlx5_qp *mqp)
{
	struct ibv_qp_ex *ibqp = &mqp->verbs_qp.qp_ex;

	if (ibqp->wr_complete)
		ibqp->wr_complete = mlx5_send_wr_complete;
}

int mlx5_qp_fill_wr_pfns(struct mlx5_qp *mqp,
			 const struct ibv_qp_init_attr_ex *attr,
			 const struct mlx5dv_qp_init_attr *mlx5_attr)
{
	struct ibv_qp_ex *ibqp = &mqp->verbs_qp.qp_ex;
	struct mlx5dv_qp_ex *dv_qp = &mqp->dv_qp;
	uint64_t ops = attr->send_ops_flags;
	uint64_t mlx5_ops = 0;

	ibqp->wr_start = mlx5_send_wr_start;
	ibqp->wr_complete = mlx5_send_wr_complete;
	ibqp->wr_abort = mlx5_send_wr_abort;

	if (!mqp->atomics_enabled &&
	    (ops & IBV_QP_EX_WITH_ATOMIC_CMP_AND_SWP ||
	     ops & IBV_QP_EX_WITH_ATOMIC_FETCH_AND_ADD))
		return EOPNOTSUPP;

	if (mlx5_attr &&
	    mlx5_attr->comp_mask & MLX5DV_QP_INIT_ATTR_MASK_SEND_OPS_FLAGS)
		mlx5_ops = mlx5_attr->send_ops_flags;

	if (mlx5_ops) {
		if (!check_comp_mask(mlx5_ops,
				     MLX5DV_QP_EX_WITH_MR_INTERLEAVED |
				     MLX5DV_QP_EX_WITH_MR_LIST |
				     MLX5DV_QP_EX_WITH_MKEY_CONFIGURE |
				     MLX5DV_QP_EX_WITH_RAW_WQE |
				     MLX5DV_QP_EX_WITH_MEMCPY))
			return EOPNOTSUPP;

		dv_qp->wr_raw_wqe = mlx5_wr_raw_wqe;
	}

	/* Set all supported micro-functions regardless user request */
	switch (attr->qp_type) {
	case IBV_QPT_RC:
		if (ops & ~MLX5_SUPPORTED_SEND_OPS_FLAGS_RC)
			return EOPNOTSUPP;

		fill_wr_builders_rc_xrc_dc(ibqp);
		fill_wr_setters_rc_uc(ibqp);

		if (mlx5_ops) {
			dv_qp->wr_mr_interleaved = mlx5_send_wr_mr_interleaved;
			dv_qp->wr_mr_list = mlx5_send_wr_mr_list;
			dv_qp->wr_mkey_configure = mlx5_send_wr_mkey_configure;
			dv_qp->wr_set_mkey_access_flags =
				mlx5_send_wr_set_mkey_access_flags;
			dv_qp->wr_set_mkey_layout_list =
				mlx5_send_wr_set_mkey_layout_list;
			dv_qp->wr_set_mkey_layout_interleaved =
				mlx5_send_wr_set_mkey_layout_interleaved;
			dv_qp->wr_set_mkey_sig_block =
				mlx5_send_wr_set_mkey_sig_block;
			dv_qp->wr_set_mkey_crypto =
				mlx5_send_wr_set_mkey_crypto;
			dv_qp->wr_memcpy = mlx5_wr_memcpy;
		}

		break;

	case IBV_QPT_UC:
		if (ops & ~MLX5_SUPPORTED_SEND_OPS_FLAGS_UC ||
		    (mlx5_ops & ~MLX5DV_QP_EX_WITH_RAW_WQE))
			return EOPNOTSUPP;

		fill_wr_builders_uc(ibqp);
		fill_wr_setters_rc_uc(ibqp);
		break;

	case IBV_QPT_XRC_SEND:
		if (ops & ~MLX5_SUPPORTED_SEND_OPS_FLAGS_XRC ||
		    (mlx5_ops & ~MLX5DV_QP_EX_WITH_RAW_WQE))
			return EOPNOTSUPP;

		fill_wr_builders_rc_xrc_dc(ibqp);
		fill_wr_setters_ud_xrc_dc(ibqp);
		ibqp->wr_set_xrc_srqn = mlx5_send_wr_set_xrc_srqn;
		break;

	case IBV_QPT_UD:
		if (ops & ~MLX5_SUPPORTED_SEND_OPS_FLAGS_UD ||
		    (mlx5_ops & ~MLX5DV_QP_EX_WITH_RAW_WQE))
			return EOPNOTSUPP;

		if (mqp->flags & MLX5_QP_FLAGS_USE_UNDERLAY)
			return EOPNOTSUPP;

		fill_wr_builders_ud(ibqp);
		fill_wr_setters_ud_xrc_dc(ibqp);
		ibqp->wr_set_ud_addr = mlx5_send_wr_set_ud_addr;
		break;

	case IBV_QPT_RAW_PACKET:
		if (ops & ~MLX5_SUPPORTED_SEND_OPS_FLAGS_RAW_PACKET ||
		    (mlx5_ops & ~MLX5DV_QP_EX_WITH_RAW_WQE))
			return EOPNOTSUPP;

		fill_wr_builders_eth(ibqp);
		fill_wr_setters_eth(ibqp);
		break;

	case IBV_QPT_DRIVER:
		if (!(mlx5_attr->comp_mask & MLX5DV_QP_INIT_ATTR_MASK_DC &&
		      mlx5_attr->dc_init_attr.dc_type == MLX5DV_DCTYPE_DCI))
			return EOPNOTSUPP;

		if (ops & ~MLX5_SUPPORTED_SEND_OPS_FLAGS_DCI ||
		    (mlx5_ops & ~(MLX5DV_QP_EX_WITH_RAW_WQE |
				  MLX5DV_QP_EX_WITH_MEMCPY)))
			return EOPNOTSUPP;

		fill_wr_builders_rc_xrc_dc(ibqp);
		fill_wr_setters_ud_xrc_dc(ibqp);
		dv_qp->wr_set_dc_addr = mlx5_send_wr_set_dc_addr;
		dv_qp->wr_set_dc_addr_stream = mlx5_send_wr_set_dc_addr_stream;
		dv_qp->wr_memcpy = mlx5_wr_memcpy;
		break;

	default:
		return EOPNOTSUPP;
	}

	return 0;
}

int mlx5_bind_mw(struct ibv_qp *qp, struct ibv_mw *mw,
		 struct ibv_mw_bind *mw_bind)
{
	struct ibv_mw_bind_info	*bind_info = &mw_bind->bind_info;
	struct ibv_send_wr wr = {};
	struct ibv_send_wr *bad_wr = NULL;
	int ret;

	if (bind_info->mw_access_flags & IBV_ACCESS_ZERO_BASED) {
		errno = EINVAL;
		return errno;
	}

	if (bind_info->mr) {
		if (verbs_get_mr(bind_info->mr)->mr_type != IBV_MR_TYPE_MR) {
			errno = ENOTSUP;
			return errno;
		}

		if (to_mmr(bind_info->mr)->alloc_flags & IBV_ACCESS_ZERO_BASED) {
			errno = EINVAL;
			return errno;
		}

	}

	wr.opcode = IBV_WR_BIND_MW;
	wr.next = NULL;
	wr.wr_id = mw_bind->wr_id;
	wr.send_flags = mw_bind->send_flags;
	wr.bind_mw.bind_info = mw_bind->bind_info;
	wr.bind_mw.mw = mw;
	wr.bind_mw.rkey = ibv_inc_rkey(mw->rkey);

	ret = _mlx5_post_send(qp, &wr, &bad_wr
#if MLX5_RC_POST_SEND_STATS
			      , 0
#endif
			      );
	if (ret)
		return ret;

	mw->rkey = wr.bind_mw.rkey;

	return 0;
}

static void set_sig_seg(struct mlx5_qp *qp, struct mlx5_rwqe_sig *sig,
			int size, uint16_t idx)
{
	uint8_t  sign;
	uint32_t qpn = qp->ibv_qp->qp_num;

	sign = calc_sig(sig, size);
	sign ^= calc_sig(&qpn, 4);
	sign ^= calc_sig(&idx, 2);
	sig->signature = sign;
}

static void set_wq_sig_seg(struct mlx5_rwq *rwq, struct mlx5_rwqe_sig *sig,
			   int size, uint16_t idx)
{
	uint8_t  sign;
	uint32_t qpn = rwq->wq.wq_num;

	sign = calc_sig(sig, size);
	sign ^= calc_sig(&qpn, 4);
	sign ^= calc_sig(&idx, 2);
	sig->signature = sign;
}

int mlx5_post_wq_recv(struct ibv_wq *ibwq, struct ibv_recv_wr *wr,
		      struct ibv_recv_wr **bad_wr)
{
	struct mlx5_rwq *rwq = to_mrwq(ibwq);
	struct mlx5_wqe_data_seg *scat;
	int err = 0;
	int nreq;
	int ind;
	int i, j;
	struct mlx5_rwqe_sig *sig;

	mlx5_spin_lock(&rwq->rq.lock);

	ind = rwq->rq.head & (rwq->rq.wqe_cnt - 1);

	for (nreq = 0; wr; ++nreq, wr = wr->next) {
		if (unlikely(mlx5_wq_overflow(&rwq->rq, nreq,
					      to_mcq(rwq->wq.cq)))) {
			err = ENOMEM;
			*bad_wr = wr;
			goto out;
		}

		if (unlikely(wr->num_sge > rwq->rq.max_gs)) {
			err = EINVAL;
			*bad_wr = wr;
			goto out;
		}

		scat = get_wq_recv_wqe(rwq, ind);
		sig = (struct mlx5_rwqe_sig *)scat;
		if (unlikely(rwq->wq_sig)) {
			memset(sig, 0, 1 << rwq->rq.wqe_shift);
			++scat;
		}

		for (i = 0, j = 0; i < wr->num_sge; ++i) {
			if (unlikely(!wr->sg_list[i].length))
				continue;
			set_data_ptr_seg(scat + j++, wr->sg_list + i, 0);
		}

		if (j < rwq->rq.max_gs) {
			scat[j].byte_count = 0;
			scat[j].lkey       = htobe32(MLX5_INVALID_LKEY);
			scat[j].addr       = 0;
		}

		if (unlikely(rwq->wq_sig))
			set_wq_sig_seg(rwq, sig, (wr->num_sge + 1) << 4,
				       rwq->rq.head & 0xffff);

		rwq->rq.wrid[ind] = wr->wr_id;

		ind = (ind + 1) & (rwq->rq.wqe_cnt - 1);
	}

out:
	if (likely(nreq)) {
		rwq->rq.head += nreq;
		/*
		 * Make sure that descriptors are written before
		 * doorbell record.
		 */
		udma_to_device_barrier();
		*(rwq->recv_db) = htobe32(rwq->rq.head & 0xffff);
	}

	mlx5_spin_unlock(&rwq->rq.lock);

	return err;
}

int mlx5_post_recv(struct ibv_qp *ibqp, struct ibv_recv_wr *wr,
		   struct ibv_recv_wr **bad_wr)
{
	struct mlx5_qp *qp = to_mqp(ibqp);
	struct mlx5_wqe_data_seg *scat;
	int err = 0;
	int nreq;
	int ind;
	int i, j;
	struct mlx5_rwqe_sig *sig;

	mlx5_spin_lock(&qp->rq.lock);

	ind = qp->rq.head & (qp->rq.wqe_cnt - 1);

	for (nreq = 0; wr; ++nreq, wr = wr->next) {
		if (unlikely(mlx5_wq_overflow(&qp->rq, nreq,
					      to_mcq(qp->ibv_qp->recv_cq)))) {
			err = ENOMEM;
			*bad_wr = wr;
			goto out;
		}

		if (unlikely(wr->num_sge > qp->rq.qp_state_max_gs)) {
			err = EINVAL;
			*bad_wr = wr;
			goto out;
		}

		scat = get_recv_wqe(qp, ind);
		sig = (struct mlx5_rwqe_sig *)scat;
		if (unlikely(qp->wq_sig)) {
			memset(sig, 0, 1 << qp->rq.wqe_shift);
			++scat;
		}

		for (i = 0, j = 0; i < wr->num_sge; ++i) {
			if (unlikely(!wr->sg_list[i].length))
				continue;
			set_data_ptr_seg(scat + j++, wr->sg_list + i, 0);
		}

		if (j < qp->rq.max_gs) {
			scat[j].byte_count = 0;
			scat[j].lkey       = htobe32(MLX5_INVALID_LKEY);
			scat[j].addr       = 0;
		}

		if (unlikely(qp->wq_sig))
			set_sig_seg(qp, sig, (wr->num_sge + 1) << 4,
				    qp->rq.head & 0xffff);

		qp->rq.wrid[ind] = wr->wr_id;

		ind = (ind + 1) & (qp->rq.wqe_cnt - 1);
	}

out:
	if (likely(nreq)) {
		qp->rq.head += nreq;

		/*
		 * Make sure that descriptors are written before
		 * doorbell record.
		 */
		udma_to_device_barrier();

		/*
		 * For Raw Packet QP, avoid updating the doorbell record
		 * as long as the QP isn't in RTR state, to avoid receiving
		 * packets in illegal states.
		 * This is only for Raw Packet QPs since they are represented
		 * differently in the hardware.
		 */
		if (likely(!((ibqp->qp_type == IBV_QPT_RAW_PACKET ||
			      qp->flags & MLX5_QP_FLAGS_USE_UNDERLAY) &&
			     ibqp->state < IBV_QPS_RTR)))
			qp->db[MLX5_RCV_DBR] = htobe32(qp->rq.head & 0xffff);
	}

	mlx5_spin_unlock(&qp->rq.lock);

	return err;
}

static void mlx5_tm_add_op(struct mlx5_srq *srq, struct mlx5_tag_entry *tag,
			   uint64_t wr_id, int nreq)
{
	struct mlx5_qp *qp = to_mqp(srq->cmd_qp);
	struct mlx5_srq_op *op;

	op = srq->op + (srq->op_tail++ & (qp->sq.wqe_cnt - 1));
	op->tag = tag;
	op->wr_id = wr_id;
	/* Will point to next available WQE */
	op->wqe_head = qp->sq.head + nreq;
	if (tag)
		tag->expect_cqe++;
}

int mlx5_post_srq_ops(struct ibv_srq *ibsrq, struct ibv_ops_wr *wr,
		      struct ibv_ops_wr **bad_wr)
{
	struct mlx5_context *ctx = to_mctx(ibsrq->context);
	struct mlx5_srq *srq = to_msrq(ibsrq);
	struct mlx5_wqe_ctrl_seg *ctrl = NULL;
	struct mlx5_tag_entry *tag;
	struct mlx5_bf *bf;
	struct mlx5_qp *qp;
	unsigned int idx;
	int size = 0;
	int nreq = 0;
	int err = 0;
	void *qend;
	void *seg;
	FILE *fp = ctx->dbg_fp;

	if (unlikely(!srq->cmd_qp)) {
		*bad_wr = wr;
		return EINVAL;
	}

	qp = to_mqp(srq->cmd_qp);
	bf = qp->bf;
	qend = qp->sq.qend;
	mlx5_spin_lock(&srq->lock);

	for (nreq = 0; wr; ++nreq, wr = wr->next) {
		if (unlikely(mlx5_wq_overflow(&qp->sq, nreq,
					      to_mcq(qp->ibv_qp->send_cq)))) {
			mlx5_dbg(fp, MLX5_DBG_QP_SEND, "work queue overflow\n");
			err = ENOMEM;
			*bad_wr = wr;
			goto out;
		}

		idx = qp->sq.cur_post & (qp->sq.wqe_cnt - 1);
		ctrl = seg = mlx5_get_send_wqe(qp, idx);
		*(uint32_t *)(seg + 8) = 0;
		ctrl->imm = 0;
		ctrl->fm_ce_se = 0;

		seg += sizeof(*ctrl);
		size = sizeof(*ctrl) / 16;

		switch (wr->opcode) {
		case IBV_WR_TAG_ADD:
			if (unlikely(!srq->tm_head->next)) {
				mlx5_dbg(fp, MLX5_DBG_QP_SEND, "tag matching list is full\n");
				err = ENOMEM;
				*bad_wr = wr;
				goto out;
			}
			tag = srq->tm_head;
#ifdef MLX5_DEBUG
			if (wr->tm.add.num_sge > 1) {
				mlx5_dbg(fp, MLX5_DBG_QP_SEND, "num_sge must be at most 1\n");
				err = EINVAL;
				*bad_wr = wr;
				goto out;
			}

			if (tag->expect_cqe) {
				mlx5_dbg(fp, MLX5_DBG_QP_SEND, "tag matching list is corrupted\n");
				err = ENOMEM;
				*bad_wr = wr;
				goto out;
			}
#endif
			srq->tm_head = tag->next;
			/* place index of next entry into TM segment */
			set_tm_seg(seg, MLX5_TM_OPCODE_APPEND, wr,
				   tag->next - srq->tm_list);
			tag->next = NULL;
			tag->wr_id = wr->tm.add.recv_wr_id;
			if (wr->flags & IBV_OPS_TM_SYNC)
				srq->unexp_out = wr->tm.unexpected_cnt;
			tag->phase_cnt = srq->unexp_out;
			tag->expect_cqe++;

			if (wr->flags & IBV_OPS_SIGNALED)
				mlx5_tm_add_op(srq, tag, wr->wr_id, nreq);

			wr->tm.handle = tag - srq->tm_list;
			seg += sizeof(struct mlx5_wqe_tm_seg);
			size += sizeof(struct mlx5_wqe_tm_seg) / 16;

			if (unlikely(seg == qend))
				seg = mlx5_get_send_wqe(qp, 0);

			/* message is allowed to be empty */
			if (wr->tm.add.num_sge && wr->tm.add.sg_list->length) {
				set_data_ptr_seg(seg, wr->tm.add.sg_list, 0);
				tag->ptr = (void *)(uintptr_t)wr->tm.add.sg_list->addr;
				tag->size = wr->tm.add.sg_list->length;
			} else {
				set_data_ptr_seg_end(seg);
			}
			size += sizeof(struct mlx5_wqe_data_seg) / 16;
			break;

		case IBV_WR_TAG_DEL:
			tag = &srq->tm_list[wr->tm.handle];

#ifdef MLX5_DEBUG
			if (!tag->expect_cqe) {
				mlx5_dbg(fp, MLX5_DBG_QP_SEND, "removing tag which isn't in HW ownership\n");
				err = ENOMEM;
				*bad_wr = wr;
				goto out;
			}
#endif
			set_tm_seg(seg, MLX5_TM_OPCODE_REMOVE, wr,
				   wr->tm.handle);

			if (wr->flags & IBV_OPS_SIGNALED)
				mlx5_tm_add_op(srq, tag, wr->wr_id, nreq);
			else
				mlx5_tm_release_tag(srq, tag);

			seg += sizeof(struct mlx5_wqe_tm_seg);
			size += sizeof(struct mlx5_wqe_tm_seg) / 16;
			break;

		case IBV_WR_TAG_SYNC:
			set_tm_seg(seg, MLX5_TM_OPCODE_NOP, wr, 0);

			if (wr->flags & IBV_OPS_SIGNALED)
				mlx5_tm_add_op(srq, NULL, wr->wr_id, nreq);

			seg += sizeof(struct mlx5_wqe_tm_seg);
			size += sizeof(struct mlx5_wqe_tm_seg) / 16;
			break;

		default:
			mlx5_dbg(fp, MLX5_DBG_QP_SEND, "bad opcode %d\n",
				 wr->opcode);
			err = EINVAL;
			*bad_wr = wr;
			goto out;
		}

		ctrl->opmod_idx_opcode = htobe32(MLX5_OPCODE_TAG_MATCHING |
				((qp->sq.cur_post & 0xffff) << 8));
		ctrl->qpn_ds = htobe32(size | (srq->cmd_qp->qp_num << 8));

		if (unlikely(qp->wq_sig))
			ctrl->signature = wq_sig(ctrl);

		qp->sq.cur_post += DIV_ROUND_UP(size * 16, MLX5_SEND_WQE_BB);

#ifdef MLX5_DEBUG
		if (mlx5_debug_mask & MLX5_DBG_QP_SEND)
			dump_wqe(ctx, idx, size, qp);
#endif
	}

out:
	qp->fm_cache = 0;
	post_send_db(qp, bf, nreq, 0, size, ctrl);

	mlx5_spin_unlock(&srq->lock);

	return err;
}

int mlx5_use_huge(const char *key)
{
	char *e;
	e = getenv(key);
	if (e && !strcmp(e, "y"))
		return 1;

	return 0;
}

struct mlx5_qp *mlx5_find_qp(struct mlx5_context *ctx, uint32_t qpn)
{
	int tind = qpn >> MLX5_QP_TABLE_SHIFT;

	if (ctx->qp_table[tind].refcnt)
		return ctx->qp_table[tind].table[qpn & MLX5_QP_TABLE_MASK];
	else
		return NULL;
}

int mlx5_store_qp(struct mlx5_context *ctx, uint32_t qpn, struct mlx5_qp *qp)
{
	int tind = qpn >> MLX5_QP_TABLE_SHIFT;

	if (!ctx->qp_table[tind].refcnt) {
		ctx->qp_table[tind].table = calloc(MLX5_QP_TABLE_MASK + 1,
						   sizeof(struct mlx5_qp *));
		if (!ctx->qp_table[tind].table)
			return -1;
	}

	++ctx->qp_table[tind].refcnt;
	ctx->qp_table[tind].table[qpn & MLX5_QP_TABLE_MASK] = qp;
	return 0;
}

void mlx5_clear_qp(struct mlx5_context *ctx, uint32_t qpn)
{
	int tind = qpn >> MLX5_QP_TABLE_SHIFT;

	if (!--ctx->qp_table[tind].refcnt)
		free(ctx->qp_table[tind].table);
	else
		ctx->qp_table[tind].table[qpn & MLX5_QP_TABLE_MASK] = NULL;
}

static int mlx5_qp_query_sqd(struct mlx5_qp *mqp, unsigned int *cur_idx)
{
	struct ibv_qp *ibqp = mqp->ibv_qp;
	uint32_t in[DEVX_ST_SZ_DW(query_qp_in)] = {};
	uint32_t out[DEVX_ST_SZ_DW(query_qp_out)] = {};
	int err;
	void *qpc;

	DEVX_SET(query_qp_in, in, opcode, MLX5_CMD_OP_QUERY_QP);
	DEVX_SET(query_qp_in, in, qpn, ibqp->qp_num);

	err = mlx5dv_devx_qp_query(ibqp, in, sizeof(in), out, sizeof(out));
	if (err) {
		err = mlx5_get_cmd_status_err(err, out);
		return -err;
	}

	qpc = DEVX_ADDR_OF(query_qp_out, out, qpc);
	if (DEVX_GET(qpc, qpc, state) != MLX5_QPC_STATE_SQDRAINED)
		return -EINVAL;

	*cur_idx =
		DEVX_GET(qpc, qpc, hw_sq_wqebb_counter) & (mqp->sq.wqe_cnt - 1);

	return 0;
}

static int mlx5_qp_sq_next_idx(struct mlx5_qp *mqp, unsigned int cur_idx,
			       unsigned int *next_idx)
{
	unsigned int *wqe_head = mqp->sq.wqe_head;
	unsigned int idx_mask = mqp->sq.wqe_cnt - 1;
	unsigned int idx = cur_idx;
	unsigned int next_head;

	next_head = wqe_head[idx] + 1;
	if (next_head == mqp->sq.head)
		return ENOENT;

	idx++;
	while (wqe_head[idx] != next_head)
		idx = (idx + 1) & idx_mask;

	*next_idx = idx;

	return 0;
}

static int mlx5dv_qp_cancel_wr(struct mlx5_qp *mqp, unsigned int idx)
{
	struct mlx5_wqe_ctrl_seg *ctrl;
	uint32_t opmod_idx_opcode;
	uint32_t *wr_data = &mqp->sq.wr_data[idx];

	ctrl = mlx5_get_send_wqe(mqp, idx);

	opmod_idx_opcode = be32toh(ctrl->opmod_idx_opcode);

	if (unlikely(*wr_data == IBV_WC_DRIVER2))
		goto out;

	/* Save the original opcode to return it in the work completion. */
	switch (opmod_idx_opcode & 0xff) {
	case MLX5_OPCODE_RDMA_WRITE_IMM:
	case MLX5_OPCODE_RDMA_WRITE:
		*wr_data = IBV_WC_RDMA_WRITE;
		break;
	case MLX5_OPCODE_SEND_IMM:
	case MLX5_OPCODE_SEND:
	case MLX5_OPCODE_SEND_INVAL:
		*wr_data = IBV_WC_SEND;
		break;
	case MLX5_OPCODE_RDMA_READ:
		*wr_data = IBV_WC_RDMA_READ;
		break;
	case MLX5_OPCODE_ATOMIC_CS:
		*wr_data = IBV_WC_COMP_SWAP;
		break;
	case MLX5_OPCODE_ATOMIC_FA:
		*wr_data = IBV_WC_FETCH_ADD;
		break;
	case MLX5_OPCODE_TSO:
		*wr_data = IBV_WC_TSO;
		break;
	case MLX5_OPCODE_UMR:
	case MLX5_OPCODE_SET_PSV:
	case MLX5_OPCODE_MMO:
		/* wr_data is already set at posting WQE */
		break;
	default:
		return -EINVAL;
	}
out:
	/* Reset opcode and opmod to 0 */
	opmod_idx_opcode &= 0xffff00;
	opmod_idx_opcode |= MLX5_OPCODE_NOP;

	ctrl->opmod_idx_opcode = htobe32(opmod_idx_opcode);

	return 0;
}

int mlx5dv_qp_cancel_posted_send_wrs(struct mlx5dv_qp_ex *dv_qp, uint64_t wr_id)
{
	struct mlx5_qp *mqp = mqp_from_mlx5dv_qp_ex(dv_qp);
	unsigned int idx;
	int ret;
	int num_canceled_wrs = 0;

	mlx5_spin_lock(&mqp->sq.lock);

	ret = mlx5_qp_query_sqd(mqp, &idx);
	if (ret)
		goto unlock_and_exit;

	if (idx == mqp->sq.cur_post)
		goto unlock_and_exit;

	while (!ret) {
		if (mqp->sq.wrid[idx] == wr_id) {
			num_canceled_wrs++;
			ret = mlx5dv_qp_cancel_wr(mqp, idx);
			if (ret)
				goto unlock_and_exit;
		}
		ret = mlx5_qp_sq_next_idx(mqp, idx, &idx);
	}
	ret = num_canceled_wrs;

unlock_and_exit:
	mlx5_spin_unlock(&mqp->sq.lock);

	return ret;
}
