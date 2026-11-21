// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

#include "dp_stream_stats.h"
#include "dp.h"
#include "../debug.h"
#include "../qos.h"
#include "../dp_stats.h"

#include <linux/bitmap.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/rcupdate.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>

/* Stream stats window size: 1 second, programmed to HW in ms */
#define ATH12K_WIFI8_STREAM_STATS_WINDOW_SIZE_MS	1000

/* Number of frequency bands tracked per TX stream (matches HAL_MAX_TX_STREAM_BAND) */
#define ATH12K_TX_STREAM_BAND_MAX		HAL_MAX_TX_STREAM_BAND

/*
 * struct ath12k_dp_tx_stream_acc_band_stats - Per-band accumulated TX stream stats
 *
 * @egress_bytes:    Total egress bytes
 * @egress_packets:  Total egress (successfully transmitted) packets
 * @total_retransmissions:  Total retransmission count
 * @mcs_bins: MCS hist
 */
struct ath12k_dp_tx_stream_acc_band_stats {
	u64 egress_bytes;
	u64 egress_packets;
	u64 total_retransmissions;
	u64 mcs_bins[HAL_TX_STREAM_STATS_NUM_MCS_BINS];
	u64 num_windows;   /* rate stats windows accumulated (for avg_throughput) */
};

/*
 * struct ath12k_dp_tx_stream_acc_stats - Accumulated TX stream rate statistics
 *
 * @band:             Per-band accumulated counters
 * @ingress_bytes:    Total ingress bytes
 * @failed_packets:   Total lost packets
 */
struct ath12k_dp_tx_stream_acc_stats {
	struct ath12k_dp_tx_stream_acc_band_stats band[HAL_MAX_TX_STREAM_BAND];
	u64 ingress_bytes;
	u64 failed_packets;
};

struct ath12k_dp_tx_stream_inst_band_stats {
	u64 egress_bytes;
	u64 min_egress_bytes;   /* min per-window egress bytes (for min_throughput) */
	u64 max_egress_bytes;   /* max per-window egress bytes (for max_throughput) */
};

struct ath12k_dp_tx_stream_inst_stats {
	struct ath12k_dp_tx_stream_inst_band_stats band[HAL_MAX_TX_STREAM_BAND];
	u64 ingress_bytes;
};

/*
 * struct ath12k_dp_tx_stream_acc_lat_band_stats - Per-band accumulated TX latency stats
 *
 * @hist:              Latency hist
 * @sum_latency:       Sum of end-to-end latencies; used to derive avg delay
 * @num_packets:       Total packets; used to derive avg delay
 * @delay_bound_pass
 * #delay_bound_fail
 */
struct ath12k_dp_tx_stream_acc_lat_band_stats {
	u64 hist[HAL_TX_STREAM_STATS_NUM_LATENCY_BINS];
	u64 sum_latency;
	u64 num_packets;
	u64 delay_bound_pass;
	u64 delay_bound_fail;
};

/**
 * struct ath12k_dp_tx_stream_acc_lat_stats - Accumulated TX stream latency statistics
 *
 * @band:          Per-band accumulated latency counters
 */
struct ath12k_dp_tx_stream_acc_lat_stats {
	struct ath12k_dp_tx_stream_acc_lat_band_stats band[HAL_MAX_TX_STREAM_BAND];
};

/* Placeholder for non-link-specific Stream configuration. */
struct ath12k_wifi8_stream_config {
	u16 rate_win_size; /* in ms; set to ATH12K_WIFI8_STREAM_STATS_WINDOW_SIZE_MS */
	u16 lat_win_size;  /* in ms; set to ATH12K_WIFI8_STREAM_STATS_WINDOW_SIZE_MS */
	u32 delay_threshold;
	u16 bins[STREAM_MAX_LATENCY_BINS];
	u8 mcs_bin_starts[STREAM_MAX_MCS_BINS];
};

/* Private placeholder for TX Stream statistics. Replace with the real SDWF
 * TX statistics definition at integration time if an equivalent already
 * exists elsewhere in the tree; none was found for stream-level statistics
 * as of this module's creation.
 */
struct ath12k_wifi8_stream_tx_stats {
	struct ath12k_dp_tx_stream_acc_stats rate;
	struct ath12k_dp_tx_stream_acc_lat_stats latency;
	struct ath12k_dp_tx_stream_inst_stats i_rate;
};

/**
 * struct ath12k_wifi8_tx_stream - Per-Stream object, dynamically allocated
 *				    and published by the locked allocation path.
 * @stats_lock: Protects @stats (and any future per-stream counters) from
 *		concurrent update/query/reset. Never held across a sleeping
 *		HW helper.
 * @stream_id: Stream ID this object was configured for (0..255).
 * @num_bands: Number of fixed slots in @bands currently holding a valid
 *	       Band ID.
 * @bands: Fixed five-slot forward mapping, indexed by the band slot
 *	   selector (0=2G, 1=5GL, 2=5GH, 3=6GL, 4=6GH). Each entry is either
 *	   a valid Band ID (0..639) or ATH12K_WIFI8_INVALID_BAND_ID.
 * @config: Module-owned placeholder configuration; see struct
 *	    ath12k_wifi8_stream_config.
 * @stats: Module-owned placeholder TX statistics; see struct
 *	   ath12k_wifi8_stream_tx_stats.
 * @rcu: Used only by ath12k_wifi8_dp_tx_stream_release() to free this
 *	 object with kfree_rcu() once it has been unpublished. Never touched
 *	 after unpublish by anything other than the deferred free, since a
 *	 pre-existing lock-free reader may still be inspecting the rest of
 *	 this object at that point.
 *
 * Published into ath12k_wifi8_stream_ctx::tx_streams[stream_id] with
 * rcu_assign_pointer() once locked configuration succeeds,
 * and only ever read through the RCU accessors after that point. Once
 * unpublished, no field below is written again; the object is only freed,
 * asynchronously, after the RCU grace period elapses.
 */
struct ath12k_wifi8_tx_stream {
	spinlock_t stats_lock; /* protects stats from concurrent access */
	u8 stream_id;
	u8 num_bands;
	u16 bands[ATH12K_WIFI8_MAX_STREAM_BANDS];
	struct ath12k_wifi8_stream_config config;
	struct ath12k_wifi8_stream_tx_stats stats;
	struct rcu_head rcu;
};

/**
 * struct ath12k_wifi8_stream_ctx - Per-HW-group Stream/Band allocation
 *					 context.
 * @tx_stream_id_bitmap: One bit per configured Stream ID. During the locked
 *			 configuration transaction, it is set before publication and
 *			 rolled back on failure.
 * @tx_band_id_bitmap: One bit per mapped Band ID, with the same locked
 *			 transaction rule for initial Stream configuration.
 * @next_tx_stream_id: Circular Stream-ID allocation cursor.
 * @tx_streams: RCU-protected Stream pointer array, allocated on demand.
 */
struct ath12k_wifi8_stream_ctx {
	DECLARE_BITMAP(tx_stream_id_bitmap, ATH12K_WIFI8_MAX_STREAMS);
	DECLARE_BITMAP(tx_band_id_bitmap, ATH12K_WIFI8_MAX_BAND_IDS);
	u8 next_tx_stream_id;
	struct ath12k_wifi8_tx_stream __rcu **tx_streams;
};

static inline bool ath12k_wifi8_band_slot_valid(u8 band)
{
	return band < ATH12K_WIFI8_MAX_STREAM_BANDS;
}

static inline bool ath12k_wifi8_band_id_valid(u16 band_id)
{
	return band_id < ATH12K_WIFI8_MAX_BAND_IDS;
}

/* Caller holds the group's stream_lock. Every write path (config/add/remove
 * band/release) reads the pointer via this same accessor.
 * Safe to call before tx_streams[] itself has been allocated: that only
 * happens once the first Stream has been configured for this context, so a
 * NULL tx_streams[] means no Stream ID has ever been published yet.
 */
static inline struct ath12k_wifi8_tx_stream *
ath12k_wifi8_tx_stream_get_locked(struct ath12k_wifi8_stream_ctx *ctx,
				  u8 stream_id)
{
	if (!ctx->tx_streams)
		return NULL;

	return rcu_dereference_protected(ctx->tx_streams[stream_id],
					 1);
}

static void
ath12k_wifi8_tx_stream_obj_init(struct ath12k_wifi8_tx_stream *stream,
				u8 stream_id,
				const u16 band_ids[ATH12K_WIFI8_MAX_STREAM_BANDS],
				const struct ath12k_wifi8_stream_config *config)
{
	int i;

	spin_lock_init(&stream->stats_lock);
	stream->stream_id = stream_id;
	stream->num_bands = 0;

	for (i = 0; i < ATH12K_WIFI8_MAX_STREAM_BANDS; i++) {
		stream->bands[i] = band_ids[i];
		if (band_ids[i] != ATH12K_WIFI8_INVALID_BAND_ID)
			stream->num_bands++;
	}

	stream->config = *config;
	memset(&stream->stats, 0, sizeof(stream->stats));
}

/* Caller holds the group's stream_lock. Validates that every entry of
 * @band_ids is either ATH12K_WIFI8_INVALID_BAND_ID or a currently free Band
 * ID, with no duplicates across the array. The IDs are selected locally by
 * the allocation path and are not marked in the bitmap until configuration
 * commits them.
 */
static bool
ath12k_wifi8_band_ids_available_locked(struct ath12k_wifi8_stream_ctx *ctx,
				       const u16 band_ids[ATH12K_WIFI8_MAX_STREAM_BANDS])
{
	int i, j;

	for (i = 0; i < ATH12K_WIFI8_MAX_STREAM_BANDS; i++) {
		if (band_ids[i] == ATH12K_WIFI8_INVALID_BAND_ID)
			continue;

		if (!ath12k_wifi8_band_id_valid(band_ids[i]) ||
		    test_bit(band_ids[i], ctx->tx_band_id_bitmap))
			return false;

		for (j = i + 1; j < ATH12K_WIFI8_MAX_STREAM_BANDS; j++) {
			if (band_ids[j] == band_ids[i])
				return false;
		}
	}

	return true;
}

/* Caller holds the group's stream_lock. Reclaims every occupied fixed slot of
 * @stream into ctx->tx_band_id_bitmap. Walking the five fixed slots
 * (instead of scanning the full tx_band_id_bitmap for bits owned by this
 * stream) keeps this O(1) in the number of other live Streams.
 *
 * Only ever called on a Stream that has already been unpublished from
 * ctx->tx_streams[] (see ath12k_wifi8_dp_tx_stream_release()), so this only
 * reads @stream -- never writes it: a pre-existing lock-free reader that
 * obtained @stream before unpublish may still be inspecting its bands[]/
 * num_bands, and nothing will look them up through @ctx again once
 * unpublished, so there is nothing to gain by clearing them here.
 */
static void
ath12k_wifi8_tx_stream_release_bands_locked(struct ath12k_wifi8_stream_ctx *ctx,
					    struct ath12k_wifi8_tx_stream *stream)
{
	int i;
	u16 band_id;

	for (i = 0; i < ATH12K_WIFI8_MAX_STREAM_BANDS; i++) {
		band_id = stream->bands[i];

		if (band_id == ATH12K_WIFI8_INVALID_BAND_ID)
			continue;

		clear_bit(band_id, ctx->tx_band_id_bitmap);
	}
}

/* Validation helpers.
 *
 * ath12k_wifi8_band_slot_valid() is used inline by every public API that
 * takes a @band slot selector. The remaining checks are debug-only
 * consistency scans wired into ath12k_wifi8_dp_tx_stream_dump() below; they
 * are deliberately kept off the allocation fast paths so a debug dump
 * never adds latency to those paths.
 */

/* Caller holds the group's stream_lock. Validates @stream's forward mapping:
 * every occupied slot holds a Band ID in range with its bitmap bit set, no
 * two slots duplicate the same Band ID, and num_bands matches the occupied
 * slot count. Logs each inconsistency found. O(ATH12K_WIFI8_MAX_STREAM_BANDS).
 */
static void
ath12k_wifi8_tx_stream_check_mapping_locked(struct ath12k_wifi8_stream_ctx *ctx,
					    struct ath12k_wifi8_tx_stream *stream)
{
	u8 occupied = 0;
	int i, j;
	u16 band_id;

	for (i = 0; i < ATH12K_WIFI8_MAX_STREAM_BANDS; i++) {
		band_id = stream->bands[i];

		if (band_id == ATH12K_WIFI8_INVALID_BAND_ID)
			continue;

		occupied++;

		if (!ath12k_wifi8_band_id_valid(band_id)) {
			ath12k_err(NULL,
				   "wifi8 tx stream %u: slot %d has out-of-range band_id %u\n",
				   stream->stream_id, i, band_id);
			continue;
		}

		if (!test_bit(band_id, ctx->tx_band_id_bitmap))
			ath12k_err(NULL,
				   "wifi8 tx stream %u: slot %d band_id %u not reserved in tx_band_id_bitmap\n",
				   stream->stream_id, i, band_id);

		for (j = i + 1; j < ATH12K_WIFI8_MAX_STREAM_BANDS; j++) {
			if (stream->bands[j] == band_id)
				ath12k_err(NULL,
					   "wifi8 tx stream %u: duplicate band_id %u in slots %d and %d\n",
					   stream->stream_id, band_id, i, j);
		}
	}

	if (occupied != stream->num_bands)
		ath12k_err(NULL,
			   "wifi8 tx stream %u: num_bands %u does not match occupied slot count %u\n",
			   stream->stream_id, stream->num_bands, occupied);
}

/* Caller holds the group's stream_lock. Debug-only cross-stream scan: reports
 * whether any of @stream's Band IDs also appear in another live Stream's
 * bands[]. This walks every other Stream's five fixed slots rather than
 * the required allocation APIs' O(5) mapping, since it is a diagnostic
 * only ever invoked from ath12k_wifi8_dp_tx_stream_dump(), never from an
 * allocation path.
 */
static void
ath12k_wifi8_tx_stream_check_shared_bands_locked(struct ath12k_wifi8_stream_ctx *ctx,
						 struct ath12k_wifi8_tx_stream *stream)
{
	struct ath12k_wifi8_tx_stream *other;
	int i, j;
	int sid;

	for (i = 0; i < ATH12K_WIFI8_MAX_STREAM_BANDS; i++) {
		if (stream->bands[i] == ATH12K_WIFI8_INVALID_BAND_ID)
			continue;

		for (sid = 0; sid < ATH12K_WIFI8_MAX_STREAMS; sid++) {
			if (sid == stream->stream_id)
				continue;

			other = ath12k_wifi8_tx_stream_get_locked(ctx, sid);
			if (!other)
				continue;

			for (j = 0; j < ATH12K_WIFI8_MAX_STREAM_BANDS; j++) {
				if (other->bands[j] == stream->bands[i])
					ath12k_err(NULL,
						   "wifi8: band_id %u owned by both tx stream %u (slot %d) and tx stream %u (slot %d)\n",
						   stream->bands[i], stream->stream_id, i,
						   other->stream_id, j);
			}
		}
	}
}

/* Build the HAL band-valid mask from the complete five-slot software map.
 * A zero mask is valid as an intermediate result for final-band removal, but
 * must not be programmed as an active Stream configuration.
 */
static int
ath12k_wifi8_tx_stream_get_band_valid_mask(const u16 *band_ids,
					   u8 *band_valid)
{
	u8 valid = 0;
	int i;

	if (!band_ids || !band_valid)
		return -EINVAL;

	for (i = 0; i < ATH12K_WIFI8_MAX_STREAM_BANDS; i++) {
		if (band_ids[i] == ATH12K_WIFI8_INVALID_BAND_ID)
			continue;

		if (!ath12k_wifi8_band_id_valid(band_ids[i]))
			return -EINVAL;

		valid |= BIT(i);
	}

	*band_valid = valid;

	return 0;
}

/* Internal HW abstraction mapping. These helpers are called with
 * the group's stream_lock held, so the software Band map remains stable while the
 * complete map is passed to the HAL.
 */
static int
ath12k_wifi8_tx_stream_hw_config(struct ath12k_base *ab,
				 struct ath12k_wifi8_tx_stream *stream)
{
	u16 rate_window_size = ATH12K_WIFI8_STREAM_STATS_WINDOW_SIZE_MS;
	u16 latency_window_size = ATH12K_WIFI8_STREAM_STATS_WINDOW_SIZE_MS;
	u8 band_valid;
	int ret;

	if (!ab || !stream)
		return -EINVAL;

	ret = ath12k_wifi8_tx_stream_get_band_valid_mask(stream->bands,
							 &band_valid);
	if (ret)
		return ret;

	/* An active Stream must always have at least one valid Band. */
	if (!band_valid)
		return -EINVAL;

	ath12k_wifi8_hal_tasc_tx_stream_stats_band_cfg(ab, stream->stream_id,
						       band_valid, stream->bands);

	if (stream->config.delay_threshold) {
		ath12k_wifi8_hal_tasc_tx_latency_threshold_cfg
			(ab, stream->config.delay_threshold);
	}

	ath12k_wifi8_hal_tasc_tx_stream_rate_win_size_cfg(ab, stream->stream_id,
							  rate_window_size);
	ath12k_wifi8_hal_tasc_tx_stream_latency_win_size_cfg(ab, stream->stream_id,
							     latency_window_size);
	ath12k_wifi8_hal_tasc_tx_mcs_bin_cfg(ab, stream->config.mcs_bin_starts,
					     STREAM_MAX_MCS_BINS);
	ath12k_wifi8_hal_tasc_tx_latency_ts_mode_cfg(ab, 1);
	ath12k_wifi8_hal_tasc_tx_latency_bin_cfg(ab, stream->config.bins);

	/* Make the Stream visible only after all other configuration is ready. */
	ath12k_wifi8_hal_tasc_tx_stream_id_valid_cfg(ab, stream->stream_id, true);

	return 0;
}

static int
ath12k_wifi8_tx_stream_hw_release(struct ath12k_base *ab,
				  struct ath12k_wifi8_tx_stream *stream)
{
	if (!ab || !stream)
		return -EINVAL;

	ath12k_wifi8_hal_tasc_tx_stream_clear_stats(ab, stream->stream_id);
	ath12k_wifi8_hal_tasc_tx_stream_id_valid_cfg(ab, stream->stream_id, false);
	ath12k_wifi8_hal_tasc_tx_stream_rate_win_size_cfg(ab, stream->stream_id, 0);
	ath12k_wifi8_hal_tasc_tx_stream_latency_win_size_cfg(ab, stream->stream_id, 0);

	return 0;
}

static int
ath12k_wifi8_tx_stream_hw_add_band(struct ath12k_base *ab,
				   struct ath12k_wifi8_tx_stream *stream,
				   u8 band, u16 band_id)
{
	u8 band_valid;
	int ret;

	if (!ab || !stream || !ath12k_wifi8_band_slot_valid(band) ||
	    !ath12k_wifi8_band_id_valid(band_id) ||
	    stream->bands[band] != band_id)
		return -EINVAL;

	ret = ath12k_wifi8_tx_stream_get_band_valid_mask(stream->bands,
							 &band_valid);
	if (ret)
		return ret;

	/* The caller has already added this Band to stream->bands[]. */
	if (!band_valid)
		return -EINVAL;

	ath12k_wifi8_hal_tasc_tx_stream_stats_band_cfg(ab, stream->stream_id,
						       band_valid, stream->bands);

	return 0;
}

static int
ath12k_wifi8_tx_stream_hw_remove_band(struct ath12k_base *ab,
				      struct ath12k_wifi8_tx_stream *stream,
				      u8 band, u16 band_id)
{
	u16 band_ids[ATH12K_WIFI8_MAX_STREAM_BANDS];
	u8 band_valid;
	int ret;

	if (!ab || !stream || !ath12k_wifi8_band_slot_valid(band) ||
	    !ath12k_wifi8_band_id_valid(band_id) ||
	    stream->bands[band] != band_id)
		return -EINVAL;

	memcpy(band_ids, stream->bands, sizeof(band_ids));
	band_ids[band] = ATH12K_WIFI8_INVALID_BAND_ID;

	ret = ath12k_wifi8_tx_stream_get_band_valid_mask(band_ids, &band_valid);
	if (ret)
		return ret;

	/* Final-band removal is followed by Stream release. Do not program an
	 * active zero-band map; release invalidates the Stream and clears its
	 * remaining configuration.
	 */
	if (!band_valid)
		return 0;

	ath12k_wifi8_hal_tasc_tx_stream_stats_band_cfg(ab, stream->stream_id,
						       band_valid, band_ids);

	return 0;
}

int ath12k_wifi8_dp_stream_ctx_alloc(struct ath12k_dp_hw_group_wifi8 *dp_hw_grp_wifi8)
{
	struct ath12k_wifi8_stream_ctx *ctx, *old_ctx;

	if (!dp_hw_grp_wifi8)
		return -EINVAL;

	/* Idempotent: if a context is already installed, this is a no-op
	 * success. stream_lock serializes install/remove against every CP
	 * user of the pointer.
	 */
	spin_lock_bh(&dp_hw_grp_wifi8->stream_lock);
	if (dp_hw_grp_wifi8->stream_ctx) {
		spin_unlock_bh(&dp_hw_grp_wifi8->stream_lock);
		return 0;
	}
	spin_unlock_bh(&dp_hw_grp_wifi8->stream_lock);

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	bitmap_zero(ctx->tx_stream_id_bitmap, ATH12K_WIFI8_MAX_STREAMS);
	bitmap_zero(ctx->tx_band_id_bitmap, ATH12K_WIFI8_MAX_BAND_IDS);
	ctx->next_tx_stream_id = 0;
	ctx->tx_streams = NULL;

	/* Handle concurrent initialization without leaking the losing
	 * allocation. Datapath interrupts are enabled only after this
	 * returns, so no lock-free reader can observe the pointer early.
	 */
	spin_lock_bh(&dp_hw_grp_wifi8->stream_lock);
	old_ctx = dp_hw_grp_wifi8->stream_ctx;
	if (!old_ctx)
		dp_hw_grp_wifi8->stream_ctx = ctx;
	spin_unlock_bh(&dp_hw_grp_wifi8->stream_lock);

	if (old_ctx)
		kfree(ctx);

	return 0;
}

void ath12k_wifi8_dp_stream_ctx_free(struct ath12k_dp_hw_group_wifi8 *dp_hw_w8)
{
	struct ath12k_wifi8_tx_stream **saved = NULL;
	struct ath12k_wifi8_stream_ctx *ctx;
	struct ath12k_wifi8_tx_stream *stream;
	int stream_id;

	if (!dp_hw_w8)
		return;

	/* CP users look the context up and use it under stream_lock, so once
	 * the pointer is cleared under the lock no CP user can still hold
	 * @ctx.
	 */
	spin_lock_bh(&dp_hw_w8->stream_lock);
	ctx = dp_hw_w8->stream_ctx;
	dp_hw_w8->stream_ctx = NULL;
	spin_unlock_bh(&dp_hw_w8->stream_lock);

	if (!ctx)
		return;

	/* The datapath (telemetry ring interrupt) is disabled before this
	 * teardown, so nothing reads @ctx any more. Wait for readers that
	 * obtained a Stream object. Unlike
	 * ath12k_wifi8_dp_tx_stream_release(), this teardown path is only
	 * ever reached from ath12k_wifi8_dp_deinit() (process context, next
	 * to other sleeping calls such as cancel_delayed_work_sync()), so a
	 * blocking wait here is safe; might_sleep() asserts that contract
	 * under lock debugging instead of deferring reclamation.
	 */
	might_sleep();

	/* Null every slot before the single grace period below so the
	 * unpublish is visible per-Stream, not just at the top-level ctx
	 * pointer. The old values have to be stashed somewhere first since
	 * nulling a slot in place would otherwise lose the pointer needed to
	 * free it; fall back to reading tx_streams[] directly after the
	 * grace period if the stash allocation fails.
	 */
	if (ctx->tx_streams)
		saved = kmalloc_array(ATH12K_WIFI8_MAX_STREAMS, sizeof(*saved),
				      GFP_KERNEL);

	if (saved) {
		for (stream_id = 0; stream_id < ATH12K_WIFI8_MAX_STREAMS;
		     stream_id++) {
			saved[stream_id] =
				rcu_dereference_protected(ctx->tx_streams[stream_id],
							  1);
			RCU_INIT_POINTER(ctx->tx_streams[stream_id], NULL);
		}
	}

	synchronize_rcu();

	if (ctx->tx_streams) {
		for (stream_id = 0; stream_id < ATH12K_WIFI8_MAX_STREAMS;
		     stream_id++) {
			stream = saved ? saved[stream_id] :
				 rcu_dereference_protected(ctx->tx_streams[stream_id],
							   1);
			kfree(stream);
		}
		kfree(ctx->tx_streams);
	}

	kfree(saved);
	kfree(ctx);
}

/* Caller holds the group's stream_lock. Returns the stream context, or
 * NULL if it has not been initialized yet. The lock keeps the context from
 * being freed for as long as the caller holds it.
 */
static struct ath12k_wifi8_stream_ctx *
ath12k_wifi8_get_stream_ctx_locked(struct ath12k_dp_hw_group_wifi8 *dp_hw_grp_wifi8)
{
	lockdep_assert_held(&dp_hw_grp_wifi8->stream_lock);

	return dp_hw_grp_wifi8->stream_ctx;
}

/* Datapath lookup, lock-free. The context is installed before datapath
 * interrupts are enabled and only freed after the datapath has been
 * disabled, so it stays valid for the caller.
 */
static struct ath12k_wifi8_stream_ctx *
ath12k_wifi8_get_stream_ctx_lockless(struct ath12k_dp_hw_group *dp_hw_grp)
{
	return ath12k_get_dp_hw_group_wifi8(dp_hw_grp)->stream_ctx;
}

/* Caller holds the group's stream_lock. These lookup helpers are deliberately
 * read-only with respect to initial allocation state. Bitmap bits are
 * committed by ath12k_wifi8_dp_tx_stream_config_locked() only after the
 * complete selection has passed validation. The add-band path has its own
 * locked commit for a Band added to an already-published Stream.
 */
static int
ath12k_wifi8_dp_get_tx_stream_id_locked(struct ath12k_wifi8_stream_ctx *ctx,
					u8 *stream_id)
{
	int count;
	u8 id;

	for (count = 0; count < ATH12K_WIFI8_MAX_STREAMS; count++) {
		id = (u8)((ctx->next_tx_stream_id + count) %
			  ATH12K_WIFI8_MAX_STREAMS);

		if (!test_bit(id, ctx->tx_stream_id_bitmap)) {
			*stream_id = id;
			return 0;
		}
	}

	return -ENOSPC;
}

static bool
ath12k_wifi8_band_id_selected(const u16 band_ids[ATH12K_WIFI8_MAX_STREAM_BANDS],
			      u16 band_id)
{
	int i;

	for (i = 0; i < ATH12K_WIFI8_MAX_STREAM_BANDS; i++) {
		if (band_ids[i] == band_id)
			return true;
	}

	return false;
}

/* Caller holds the group's stream_lock. @selected_band_ids contains IDs selected
 * for the Stream currently being assembled, but not yet committed to the
 * global bitmap.
 */
static int
ath12k_wifi8_dp_get_tx_stream_band_id_locked(struct ath12k_wifi8_stream_ctx *ctx,
					     const u16 *selected_band_ids,
					     u16 *band_id)
{
	unsigned long id;

	for (id = 0; id < ATH12K_WIFI8_MAX_BAND_IDS; id++) {
		if (!test_bit(id, ctx->tx_band_id_bitmap) &&
		    !ath12k_wifi8_band_id_selected(selected_band_ids, (u16)id)) {
			*band_id = (u16)id;
			return 0;
		}
	}

	return -ENOSPC;
}

static int
ath12k_wifi8_dp_tx_stream_config_locked(struct ath12k_base *ab,
					struct ath12k_wifi8_stream_ctx *ctx,
					u8 stream_id,
					const u16 band_ids[ATH12K_WIFI8_MAX_STREAM_BANDS],
					const struct ath12k_wifi8_stream_config *config)
{
	struct ath12k_wifi8_tx_stream *stream;
	struct ath12k_wifi8_tx_stream __rcu **tx_streams;
	bool stream_id_set = false;
	int i;
	int ret;

	if (test_bit(stream_id, ctx->tx_stream_id_bitmap) ||
	    ath12k_wifi8_tx_stream_get_locked(ctx, stream_id))
		return -EBUSY;

	if (!ath12k_wifi8_band_ids_available_locked(ctx, band_ids))
		return -EINVAL;

	/* tx_streams[] is allocated on the first Stream ever
	 * configures, since its size depends on ATH12K_WIFI8_MAX_STREAMS
	 * pointers worth of memory that we'd rather not carry for the
	 * lifetime of a context that might never configure a Stream.
	 */
	if (!ctx->tx_streams) {
		tx_streams = kcalloc(ATH12K_WIFI8_MAX_STREAMS, sizeof(*tx_streams),
				     GFP_ATOMIC);
		if (!tx_streams)
			return -ENOMEM;
		ctx->tx_streams = tx_streams;
	}

	stream = kzalloc(sizeof(*stream), GFP_ATOMIC);
	if (!stream)
		return -ENOMEM;

	set_bit(stream_id, ctx->tx_stream_id_bitmap);
	stream_id_set = true;
	for (i = 0; i < ATH12K_WIFI8_MAX_STREAM_BANDS; i++) {
		if (band_ids[i] != ATH12K_WIFI8_INVALID_BAND_ID)
			set_bit(band_ids[i], ctx->tx_band_id_bitmap);
	}

	ath12k_wifi8_tx_stream_obj_init(stream, stream_id, band_ids, config);

	ret = ath12k_wifi8_tx_stream_hw_config(ab, stream);
	if (ret) {
		/* The object was never published. Roll back every bitmap commit. */
		ath12k_err(NULL, "wifi8 tx stream %u: hw_config failed, ret %d\n",
			   stream_id, ret);
		for (i = 0; i < ATH12K_WIFI8_MAX_STREAM_BANDS; i++) {
			if (band_ids[i] != ATH12K_WIFI8_INVALID_BAND_ID)
				clear_bit(band_ids[i], ctx->tx_band_id_bitmap);
		}
		if (stream_id_set)
			clear_bit(stream_id, ctx->tx_stream_id_bitmap);
		kfree(stream);
		return ret;
	}

	rcu_assign_pointer(ctx->tx_streams[stream_id], stream);
	ctx->next_tx_stream_id = (u8)((stream_id + 1) % ATH12K_WIFI8_MAX_STREAMS);

	return 0;
}

int ath12k_wifi8_dp_sdwf_stream_alloc(struct ath12k_dp_hw_group *dp_hw_grp,
				      struct ath12k_dp_peer *dp_peer,
				      u16 msduq, u16 qos_id,
				      u8 *stream_id)
{
	struct ath12k_dp_hw_group_wifi8 *w8;
	struct ath12k_wifi8_stream_ctx *ctx;
	struct ath12k_wifi8_stream_config stream_config = {};
	u32 delay_bound = QOS_PARAM_DEFAULT_DELAY_BOUND;
	u16 band_ids[ATH12K_WIFI8_MAX_STREAM_BANDS];
	struct ath12k_base *ab;
	unsigned long peer_links_map;
	int ret;
	u8 hw_link_id;
	u16 lat_res_us;

	if (!dp_hw_grp || !dp_peer || !stream_id)
		return -EINVAL;

	w8 = ath12k_get_dp_hw_group_wifi8(dp_hw_grp);

	ab = ath12k_dp_get_ab_from_dp_hw_group(dp_hw_grp);
	if (!ab)
		return -ENODEV;

	for (hw_link_id = 0; hw_link_id < ATH12K_WIFI8_MAX_STREAM_BANDS; hw_link_id++)
		band_ids[hw_link_id] = ATH12K_WIFI8_INVALID_BAND_ID;

	/* Selection and configuration are one serialized transaction. The
	 * lookup helpers only inspect bitmap availability; the configuration
	 * helper owns the initial Stream/Band bitmap commit.
	 */
	spin_lock_bh(&w8->stream_lock);

	ctx = ath12k_wifi8_get_stream_ctx_locked(w8);
	if (!ctx) {
		spin_unlock_bh(&w8->stream_lock);
		return -ENODEV;
	}

	ret = ath12k_wifi8_dp_get_tx_stream_id_locked(ctx, stream_id);
	if (ret)
		goto out_unlock;

	peer_links_map = dp_peer->peer_links_map;
	for_each_set_bit(hw_link_id, &peer_links_map, ATH12K_DP_PEER_MAX_MLO_LINKS) {
		if (hw_link_id >= ATH12K_WIFI8_MAX_STREAM_BANDS)
			continue;

		ret = ath12k_wifi8_dp_get_tx_stream_band_id_locked(ctx, band_ids,
								   &band_ids[hw_link_id]);
		if (ret)
			goto out_unlock;
	}

	/* Set delay threshold (optional) */
	ath12k_get_qos_params_delay_bound(ab, qos_id, &delay_bound);

	if (delay_bound != QOS_PARAM_DEFAULT_DELAY_BOUND) {
		/* Convert to us */
		delay_bound *= 1000;

		/* Round up delay bound to multiple of latency resolution */
		lat_res_us = HAL_TX_LATENCY_RESOLUTION_TO_US(HAL_TX_LATENCY_RESOLUTION);
		delay_bound = DIV_ROUND_UP(delay_bound, lat_res_us) * lat_res_us;

		stream_config.delay_threshold = delay_bound;
	}

	/* Initialize rate and latency window sizes (in ms) */
	stream_config.rate_win_size = ATH12K_WIFI8_STREAM_STATS_WINDOW_SIZE_MS;
	stream_config.lat_win_size  = ATH12K_WIFI8_STREAM_STATS_WINDOW_SIZE_MS;

	/* Set latency bins */
	ath12k_dp_fill_sdwf_latency_bins(stream_config.bins, STREAM_MAX_LATENCY_BINS);

	/* Set MCS bin boundaries */
	ath12k_dp_fill_mcs_bin_starts(stream_config.mcs_bin_starts, STREAM_MAX_MCS_BINS);

	ret = ath12k_wifi8_dp_tx_stream_config_locked(ab, ctx, *stream_id,
						      band_ids, &stream_config);

out_unlock:
	spin_unlock_bh(&w8->stream_lock);

	return ret;
}

int ath12k_wifi8_dp_tx_stream_add_band(struct ath12k_dp_hw_group *dp_hw_grp,
				       u8 stream_id, u8 band, u16 *band_id)
{
	struct ath12k_wifi8_tx_stream *stream;
	struct ath12k_dp_hw_group_wifi8 *w8;
	struct ath12k_wifi8_stream_ctx *ctx;
	struct ath12k_base *ab;
	u16 allocated_band_id;
	unsigned long id;
	int ret;

	if (!dp_hw_grp || !band_id ||
	    !ath12k_wifi8_band_slot_valid(band))
		return -EINVAL;

	w8 = ath12k_get_dp_hw_group_wifi8(dp_hw_grp);

	ab = ath12k_dp_get_ab_from_dp_hw_group(dp_hw_grp);
	if (!ab)
		return -ENODEV;

	spin_lock_bh(&w8->stream_lock);

	ctx = ath12k_wifi8_get_stream_ctx_locked(w8);
	if (!ctx) {
		spin_unlock_bh(&w8->stream_lock);
		return -ENODEV;
	}

	stream = ath12k_wifi8_tx_stream_get_locked(ctx, stream_id);
	if (!stream) {
		ret = -ENOENT;
		goto out_unlock;
	}

	if (stream->bands[band] != ATH12K_WIFI8_INVALID_BAND_ID) {
		ret = -EBUSY;
		goto out_unlock;
	}

	id = find_first_zero_bit(ctx->tx_band_id_bitmap,
				 ATH12K_WIFI8_MAX_BAND_IDS);
	if (id >= ATH12K_WIFI8_MAX_BAND_IDS) {
		ret = -ENOSPC;
		goto out_unlock;
	}

	set_bit(id, ctx->tx_band_id_bitmap);
	stream->bands[band] = (u16)id;
	stream->num_bands++;
	allocated_band_id = (u16)id;

	ret = ath12k_wifi8_tx_stream_hw_add_band(ab, stream, band,
						 allocated_band_id);

	if (ret) {
		stream->bands[band] = ATH12K_WIFI8_INVALID_BAND_ID;
		clear_bit(allocated_band_id, ctx->tx_band_id_bitmap);
		if (stream->num_bands)
			stream->num_bands--;
		goto out_unlock;
	}

	*band_id = allocated_band_id;

out_unlock:
	spin_unlock_bh(&w8->stream_lock);

	return ret;
}

int ath12k_wifi8_dp_tx_stream_remove_band(struct ath12k_dp_hw_group *dp_hw_grp,
					  u8 stream_id, u8 band)
{
	struct ath12k_wifi8_tx_stream *stream;
	struct ath12k_dp_hw_group_wifi8 *w8;
	struct ath12k_wifi8_stream_ctx *ctx;
	struct ath12k_base *ab;
	u16 band_id;
	int ret;

	if (!dp_hw_grp ||
	    !ath12k_wifi8_band_slot_valid(band))
		return -EINVAL;

	w8 = ath12k_get_dp_hw_group_wifi8(dp_hw_grp);

	ab = ath12k_dp_get_ab_from_dp_hw_group(dp_hw_grp);
	if (!ab)
		return -ENODEV;

	spin_lock_bh(&w8->stream_lock);

	ctx = ath12k_wifi8_get_stream_ctx_locked(w8);
	if (!ctx) {
		spin_unlock_bh(&w8->stream_lock);
		return -ENODEV;
	}

	stream = ath12k_wifi8_tx_stream_get_locked(ctx, stream_id);
	if (!stream) {
		spin_unlock_bh(&w8->stream_lock);
		return -ENOENT;
	}

	band_id = stream->bands[band];
	if (band_id == ATH12K_WIFI8_INVALID_BAND_ID) {
		spin_unlock_bh(&w8->stream_lock);
		return -EINVAL;
	}

	ret = ath12k_wifi8_tx_stream_hw_remove_band(ab, stream, band,
						    band_id);

	if (ret) {
		spin_unlock_bh(&w8->stream_lock);
		return ret;
	}

	stream->bands[band] = ATH12K_WIFI8_INVALID_BAND_ID;
	clear_bit(band_id, ctx->tx_band_id_bitmap);
	if (stream->num_bands)
		stream->num_bands--;

	spin_unlock_bh(&w8->stream_lock);

	return 0;
}

int ath12k_wifi8_dp_tx_stream_release(struct ath12k_dp_hw_group *dp_hw_grp,
				      u8 stream_id)
{
	struct ath12k_wifi8_tx_stream *stream;
	struct ath12k_dp_hw_group_wifi8 *w8;
	struct ath12k_wifi8_stream_ctx *ctx;
	struct ath12k_base *ab;
	int ret;

	if (!dp_hw_grp)
		return -EINVAL;

	w8 = ath12k_get_dp_hw_group_wifi8(dp_hw_grp);

	ab = ath12k_dp_get_ab_from_dp_hw_group(dp_hw_grp);
	if (!ab)
		return -ENODEV;

	spin_lock_bh(&w8->stream_lock);

	ctx = ath12k_wifi8_get_stream_ctx_locked(w8);
	if (!ctx) {
		spin_unlock_bh(&w8->stream_lock);
		return -ENODEV;
	}

	if (!test_bit(stream_id, ctx->tx_stream_id_bitmap)) {
		spin_unlock_bh(&w8->stream_lock);
		return -ENOENT;
	}

	stream = ath12k_wifi8_tx_stream_get_locked(ctx, stream_id);
	if (!stream) {
		/* A set bit without a published object is only a transient or
		 * corrupted state with the single-entry allocation flow. Clear
		 * the orphaned Stream-ID reservation so teardown remains safe.
		 */
		clear_bit(stream_id, ctx->tx_stream_id_bitmap);
		spin_unlock_bh(&w8->stream_lock);
		return 0;
	}

	ret = ath12k_wifi8_tx_stream_hw_release(ab, stream);

	if (ret) {
		/* Retain every mapping and allocation bit for a future retry. */
		spin_unlock_bh(&w8->stream_lock);
		return ret;
	}

	/* Unpublish and reclaim allocation state in the same critical
	 * section: no new lock-free reader can observe @stream, and
	 * Stream-ID/Band-ID reuse is safe, from this point on. @stream
	 * itself is only freed below, asynchronously, once the RCU grace
	 * period elapses -- see the kdoc on struct ath12k_wifi8_tx_stream
	 * and on this function for why its fields are never written again.
	 */
	RCU_INIT_POINTER(ctx->tx_streams[stream_id], NULL);
	ath12k_wifi8_tx_stream_release_bands_locked(ctx, stream);
	clear_bit(stream_id, ctx->tx_stream_id_bitmap);

	spin_unlock_bh(&w8->stream_lock);

	kfree_rcu(stream, rcu);

	return 0;
}

void ath12k_wifi8_dp_tx_stream_dump(struct ath12k_dp_hw_group *dp_hw_grp,
				    u8 stream_id)
{
	struct ath12k_wifi8_tx_stream *stream;
	struct ath12k_dp_hw_group_wifi8 *w8;
	struct ath12k_wifi8_stream_ctx *ctx;
	int i;

	if (!dp_hw_grp)
		return;

	w8 = ath12k_get_dp_hw_group_wifi8(dp_hw_grp);

	spin_lock_bh(&w8->stream_lock);

	ctx = ath12k_wifi8_get_stream_ctx_locked(w8);
	if (!ctx) {
		spin_unlock_bh(&w8->stream_lock);
		return;
	}

	stream = ath12k_wifi8_tx_stream_get_locked(ctx, stream_id);
	if (!stream) {
		spin_unlock_bh(&w8->stream_lock);
		return;
	}

	ath12k_err(NULL,
		   "wifi8 tx stream %u: num_bands %u\n",
		   stream->stream_id, stream->num_bands);

	for (i = 0; i < ATH12K_WIFI8_MAX_STREAM_BANDS; i++) {
		if (stream->bands[i] == ATH12K_WIFI8_INVALID_BAND_ID)
			continue;

		ath12k_err(NULL,
			   "wifi8 tx stream %u: slot %d band_id %u\n",
			   stream->stream_id, i, stream->bands[i]);
	}

	/* Cross-check the mapping while we already hold the lock and have
	 * the Stream in hand, rather than requiring a second lookup.
	 */
	ath12k_wifi8_tx_stream_check_mapping_locked(ctx, stream);
	ath12k_wifi8_tx_stream_check_shared_bands_locked(ctx, stream);

	spin_unlock_bh(&w8->stream_lock);
}

void
ath12k_wifi8_dp_stream_update_tx_rate_stats(struct ath12k_dp_hw_group *dp_hw_grp,
					    u16 stream_id,
					    struct ath12k_dp_tx_stream_rate_stat *stat)
{
	struct ath12k_wifi8_stream_ctx *ctx;
	struct ath12k_wifi8_stream_config *config;
	struct ath12k_wifi8_tx_stream *tx_stream;
	struct ath12k_wifi8_stream_tx_stats *tx_stats;
	struct ath12k_dp_tx_stream_acc_stats *as;
	struct ath12k_dp_tx_stream_acc_band_stats *abs;
	struct ath12k_dp_tx_stream_inst_stats *is;
	struct ath12k_dp_tx_stream_inst_band_stats *ibs;
	int bin, b;

	if (stream_id > ATH12K_MAX_STREAM_ID)
		return;

	guard(rcu)();

	ctx = ath12k_wifi8_get_stream_ctx_lockless(dp_hw_grp);
	if (!ctx)
		return;

	tx_stream = rcu_dereference(ctx->tx_streams[stream_id]);
	if (!tx_stream)
		return;

	tx_stats = &tx_stream->stats;
	config = &tx_stream->config;

	as = &tx_stats->rate;
	is = &tx_stats->i_rate;

	for (b = 0; b < ATH12K_TX_STREAM_BAND_MAX; b++) {
		ibs = &is->band[b];
		abs = &as->band[b];

		/* Store instantaneous window egress bytes */
		ibs->egress_bytes = stat->band[b].egress_bytes;

		/*
		 * Track min/max instantaneous egress bytes per window.
		 * These are used to compute min_throughput / max_throughput:
		 *   tput_kbps = egress_bytes * 8 / rate_win_size_ms
		 * Initialized from the first window (num_windows == 0 before increment).
		 */
		if (!abs->num_windows || ibs->egress_bytes < ibs->min_egress_bytes)
			ibs->min_egress_bytes = ibs->egress_bytes;
		if (ibs->egress_bytes > ibs->max_egress_bytes)
			ibs->max_egress_bytes = ibs->egress_bytes;

		/* Accumulate per-band counters */
		abs->egress_bytes         += stat->band[b].egress_bytes;
		abs->egress_packets       += stat->band[b].num_success_packets;
		abs->total_retransmissions += stat->band[b].num_retransmissions;
		/* for avg_throughput: total_egress / (num_windows * win_ms) */
		abs->num_windows++;

		for (bin = 0; bin < HAL_TX_STREAM_STATS_NUM_MCS_BINS; bin++)
			abs->mcs_bins[bin] += stat->band[b].num_mcs_bin_packets[bin];
	}

	is->ingress_bytes = stat->ingress_bytes;

	as->ingress_bytes += stat->ingress_bytes;
	as->failed_packets += stat->num_lost_packets;
}

void
ath12k_wifi8_dp_tx_stream_get_latency_stats(struct ath12k_dp_hw_group *dp_hw_grp,
					    u8 stream_id,
					    u8 hw_link_id,
					    struct ath12k_dp_qos_delay_stats *delay)
{
	struct ath12k_wifi8_stream_ctx *ctx;
	struct ath12k_wifi8_tx_stream *tx_stream;
	struct ath12k_dp_tx_stream_acc_lat_stats *lat;
	struct ath12k_dp_tx_stream_acc_lat_band_stats *bstat;
	u64 total_sum_latency = 0;
	u64 total_num_packets = 0;
	u64 total_pass = 0;
	u64 total_fail = 0;
	bool single_band;
	int b, bin;

	if (!delay)
		return;

	guard(rcu)();

	ctx = ath12k_wifi8_get_stream_ctx_lockless(dp_hw_grp);
	if (!ctx)
		return;

	tx_stream = rcu_dereference(ctx->tx_streams[stream_id]);
	if (!tx_stream)
		return;

	lat = &tx_stream->stats.latency;

	/*
	 * Single-band mode: hw_link_id is a valid stream band-slot index AND
	 * that slot has an allocated Band ID.  Mirrors the single link_id path
	 * in ath12k_telemetry_update_delay_stats() which reads one link peer.
	 *
	 * All-band mode: hw_link_id is out of range (e.g.
	 * ATH12K_DP_HW_LINK_ID_INVALID = 0xFF) — mirrors the
	 * INVALID_LINK_ID → multi-link accumulation in the SW path.
	 *
	 * Note: tx_stream->bands[] is indexed directly by hw_link_id because
	 * ath12k_wifi8_dp_sdwf_stream_alloc() stores band_ids[hw_link_id].
	 */
	single_band = (hw_link_id < ATH12K_WIFI8_MAX_STREAM_BANDS) &&
		      (tx_stream->bands[hw_link_id] != ATH12K_WIFI8_INVALID_BAND_ID);

	for (b = 0; b < ATH12K_TX_STREAM_BAND_MAX; b++) {
		/* In single-band mode skip all slots except the requested one */
		if (single_band && b != hw_link_id)
			continue;

		/* Skip unallocated band slots */
		if (tx_stream->bands[b] == ATH12K_WIFI8_INVALID_BAND_ID)
			continue;

		bstat = &lat->band[b];

		/*
		 * Map HAL stream latency bins (0..HAL_TX_STREAM_STATS_NUM_LATENCY_BINS-1)
		 * into delay_hist.hist.freq[].
		 * SDWF delay histogram boundaries {0, 512, 1024, 2048, 4096, 8192} µs
		 * produce 6 ranges that align with HAL_TX_STREAM_STATS_NUM_LATENCY_BINS.
		 * Remaining freq[] slots (6..HIST_BUCKET_MAX-1) are left at their
		 * SW-populated values.
		 */
		for (bin = 0; bin < HAL_TX_STREAM_STATS_NUM_LATENCY_BINS; bin++)
			delay->delay_hist.hist.freq[bin] += (u32)bstat->hist[bin];

		total_sum_latency += bstat->sum_latency;
		total_num_packets += bstat->num_packets;
		total_pass        += bstat->delay_bound_pass;
		total_fail        += bstat->delay_bound_fail;
	}

	/* Override HW-measured average end-to-end latency */
	if (total_num_packets)
		delay->hwdelay_avg = (u32)div64_u64(total_sum_latency,
						    total_num_packets);

	/* Override delay-bound SLA pass/fail counters */
	delay->delay_success = (u32)total_pass;
	delay->delay_failure = (u32)total_fail;
}

void
ath12k_wifi8_dp_tx_stream_get_rate_stats(struct ath12k_dp_hw_group *dp_hw_grp,
					 u8 stream_id,
					 u8 hw_link_id,
					 struct ath12k_dp_qos_tx_stats *tx,
					 u32 *mcs_bins_out)
{
	struct ath12k_wifi8_stream_ctx *ctx;
	struct ath12k_wifi8_tx_stream *tx_stream;
	struct ath12k_dp_tx_stream_acc_stats *rate;
	struct ath12k_dp_tx_stream_acc_band_stats *abs;
	struct ath12k_dp_tx_stream_inst_stats *i_rate;
	struct ath12k_dp_tx_stream_inst_band_stats *ibs;
	u64 total_egress_bytes = 0, total_egress_pkts = 0;
	u64 total_ingress_bytes, total_failed_pkts;
	u64 total_retransmissions = 0;
	u64 total_mcs_bins[ATH12K_SDWF_MCS_BIN_NUM] = {};
	u64 num_windows = 0;
	u64 inst_egress_bytes = 0;
	u64 min_egress_bytes = U64_MAX;
	u64 max_egress_bytes = 0;
	u16 win_ms;
	bool single_band;
	int b, bin;

	if (!tx)
		return;

	guard(rcu)();

	ctx = ath12k_wifi8_get_stream_ctx_lockless(dp_hw_grp);
	if (!ctx)
		return;

	tx_stream = rcu_dereference(ctx->tx_streams[stream_id]);
	if (!tx_stream)
		return;

	rate   = &tx_stream->stats.rate;
	i_rate = &tx_stream->stats.i_rate;
	win_ms = tx_stream->config.rate_win_size;
	if (!win_ms)
		return;

	/*
	 * Band selection: mirrors the latency stats pattern.
	 * single_band: hw_link_id is a valid slot with an allocated Band ID.
	 * all-band:    hw_link_id >= ATH12K_WIFI8_MAX_STREAM_BANDS (e.g. INVALID).
	 */
	single_band = (hw_link_id < ATH12K_WIFI8_MAX_STREAM_BANDS) &&
		      (tx_stream->bands[hw_link_id] != ATH12K_WIFI8_INVALID_BAND_ID);

	for (b = 0; b < ATH12K_TX_STREAM_BAND_MAX; b++) {
		if (single_band && b != hw_link_id)
			continue;
		if (tx_stream->bands[b] == ATH12K_WIFI8_INVALID_BAND_ID)
			continue;

		abs = &rate->band[b];
		ibs = &i_rate->band[b];

		total_egress_bytes    += abs->egress_bytes;
		total_egress_pkts     += abs->egress_packets;
		total_retransmissions += abs->total_retransmissions;
		/* All bands share the same num_windows since they are updated together */
		num_windows = abs->num_windows;

		for (bin = 0; bin < ATH12K_SDWF_MCS_BIN_NUM; bin++)
			total_mcs_bins[bin] += abs->mcs_bins[bin];

		inst_egress_bytes += ibs->egress_bytes;

		if (ibs->min_egress_bytes < min_egress_bytes)
			min_egress_bytes = ibs->min_egress_bytes;
		if (ibs->max_egress_bytes > max_egress_bytes)
			max_egress_bytes = ibs->max_egress_bytes;
	}

	total_ingress_bytes = i_rate->ingress_bytes;
	total_failed_pkts   = rate->failed_packets;

	/* Populate ath12k_dp_qos_tx_stats — HW-sourced fields only.
	 * formula: rate_kbps = bytes * 8 / win_ms
	 */
	tx->tx_success.bytes    = total_egress_bytes;
	tx->tx_success.packets  = (u32)total_egress_pkts;
	tx->tx_ingress.bytes    = total_ingress_bytes;
	tx->tx_ingress.packets  = (u32)(total_egress_pkts + total_failed_pkts);
	tx->tx_failed.packets   = (u32)total_failed_pkts;
	tx->tx_failed.bytes     = (total_ingress_bytes > total_egress_bytes) ?
				   (total_ingress_bytes - total_egress_bytes) : 0;
	tx->total_retries_count = (u32)total_retransmissions;

	/* Instantaneous rates (kbps) */
	tx->throughput   = (u32)div_u64(inst_egress_bytes * 8, win_ms);
	tx->ingress_rate = (u32)div_u64(total_ingress_bytes * 8, win_ms);

	/* Min/max throughput (kbps) */
	tx->min_throughput = (min_egress_bytes == U64_MAX) ? 0 :
			     (u32)div_u64(min_egress_bytes * 8, win_ms);
	tx->max_throughput = (u32)div_u64(max_egress_bytes * 8, win_ms);

	/* Cumulative average throughput (kbps) */
	if (num_windows)
		tx->avg_throughput = (u32)div64_u64(total_egress_bytes * 8,
						    (u64)num_windows * win_ms);

	if (total_egress_pkts)
		tx->per = (u32)div64_u64(total_retransmissions * 100,
					 total_egress_pkts);
	else
		tx->per = 0;

	/* Override 8-bin normalized MCS histogram */
	if (mcs_bins_out) {
		for (bin = 0; bin < ATH12K_SDWF_MCS_BIN_NUM; bin++)
			mcs_bins_out[bin] = (u32)total_mcs_bins[bin];
	}
}

void
ath12k_wifi8_dp_stream_update_tx_lat_stats(struct ath12k_dp_hw_group *dp_hw_grp,
					   u16 stream_id,
					   struct ath12k_dp_tx_stream_latency_stat *stat)
{
	struct ath12k_wifi8_stream_ctx *ctx;
	struct ath12k_wifi8_stream_config *config;
	struct ath12k_wifi8_tx_stream *tx_stream;
	struct ath12k_wifi8_stream_tx_stats *tx_stats;
	struct ath12k_dp_tx_stream_acc_lat_stats *as;
	struct ath12k_dp_tx_stream_acc_lat_band_stats *abs;
	int bin, b;

	if (stream_id > ATH12K_MAX_STREAM_ID)
		return;

	guard(rcu)();

	ctx = ath12k_wifi8_get_stream_ctx_lockless(dp_hw_grp);
	if (!ctx)
		return;

	tx_stream = rcu_dereference(ctx->tx_streams[stream_id]);
	if (!tx_stream)
		return;

	tx_stats = &tx_stream->stats;
	config = &tx_stream->config;

	as = &tx_stats->latency;

	for (b = 0; b < ATH12K_TX_STREAM_BAND_MAX; b++) {
		abs = &as->band[b];

		for (bin = 0; bin < HAL_TX_STREAM_STATS_NUM_LATENCY_BINS; bin++)
			abs->hist[bin] += stat->band[b].num_bin_packets[bin];

		abs->sum_latency += stat->band[b].latency;
		abs->num_packets += stat->band[b].num_packets;

		abs->delay_bound_pass += stat->band[b].num_pass_packets;
		abs->delay_bound_fail += stat->band[b].num_fail_packets;
	}
}
