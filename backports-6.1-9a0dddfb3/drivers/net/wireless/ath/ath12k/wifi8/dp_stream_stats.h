/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/* SDWF Stream Statistics core for ath12k wifi8.
 *
 * Flow -> MSDUQ -> Stream ID -> Band IDs for active MLO links.
 *
 * The Stream/Band allocation context and all ID lookup/configuration helpers
 * are private to dp_stream_stats.c. A Stream is selected, configured, and
 * published by ath12k_wifi8_dp_sdwf_stream_alloc() as one transaction.
 */

#ifndef ATH12K_WIFI8_DP_STREAM_STATS_H
#define ATH12K_WIFI8_DP_STREAM_STATS_H

#include <linux/types.h>

/* Valid Stream IDs: 0..255. */
#define ATH12K_WIFI8_MAX_STREAMS		256

/* Valid Band IDs: 0..639. */
#define ATH12K_WIFI8_MAX_BAND_IDS		640

/* Fixed band slots per Stream, indexed directly by the "band" argument:
 *   0 = 2G, 1 = 5GL, 2 = 5GH, 3 = 6GL, 4 = 6GH
 */
#define ATH12K_WIFI8_MAX_STREAM_BANDS		5
#define STREAM_MAX_LATENCY_BINS			5
#define STREAM_MAX_MCS_BINS			8

/* Band IDs are u16 values in range 0..639. */
#define ATH12K_WIFI8_INVALID_BAND_ID		((u16)0xffff)

/* Invalid Stream ID sentinel. */
#define ATH12K_WIFI8_INVALID_STREAM_ID		((u16)0xffff)

struct ath12k_dp_hw_group_wifi8;
struct ath12k_dp_hw_group;
struct ath12k_dp_peer;
struct ath12k_wifi8_stream_ctx;

/**
 * ath12k_wifi8_dp_stream_ctx_alloc() - Allocate a Stream/Band context.
 * @dp_hw_w8: HW group that receives the allocated context.
 *
 * Allocates and initializes the context, its lock, both bitmaps, and the
 * Stream-ID allocation cursor.
 */
int ath12k_wifi8_dp_stream_ctx_alloc(struct ath12k_dp_hw_group_wifi8 *dp_hw_w8)
	__must_check;

/**
 * ath12k_wifi8_dp_stream_ctx_free() - Free a Stream/Band context.
 * @dp_hw_w8: HW group whose context (allocated by
 *	      ath12k_wifi8_dp_stream_ctx_alloc()) is to be freed.
 */
void ath12k_wifi8_dp_stream_ctx_free(struct ath12k_dp_hw_group_wifi8 *dp_hw_w8);

/**
 * ath12k_wifi8_dp_sdwf_stream_alloc() - Allocate and configure a Stream.
 * @dp_hw_grp: Generic HW group owning the Wi-Fi 8 context.
 * @dp_peer: Peer whose SDWF information populates the Stream configuration.
 * @msduq: MSDU queue this Stream backs.
 * @qos_id: SDWF QoS ID this Stream backs.
 * @stream_id: Output Stream ID on success.
 *
 * Finds a free Stream ID and one free Band ID for each valid peer link, then
 * configures and publishes the Stream as one locked transaction. The output
 * ID is returned only after successful configuration.
 */
int ath12k_wifi8_dp_sdwf_stream_alloc(struct ath12k_dp_hw_group *dp_hw_grp,
				      struct ath12k_dp_peer *dp_peer,
				      u16 msduq, u16 qos_id,
				      u8 *stream_id) __must_check;

/**
 * ath12k_wifi8_dp_tx_stream_add_band() - Add a Band to a Stream.
 * @dp_hw_grp: Generic HW group owning the Wi-Fi 8 context.
 * @stream_id: Target configured Stream ID.
 * @band: Fixed slot selector, 0..4; must not already be occupied.
 * @band_id: Output Band ID on success.
 *
 * Allocates a Band ID, reserves the fixed slot, and calls the internal HW
 * add-band operation. On HW failure the slot and Band-ID bit are rolled back.
 */
int ath12k_wifi8_dp_tx_stream_add_band(struct ath12k_dp_hw_group *dp_hw_grp,
				       u8 stream_id, u8 band, u16 *band_id);

/**
 * ath12k_wifi8_dp_tx_stream_remove_band() - Remove a Band from a Stream.
 * @dp_hw_grp: Generic HW group owning the Wi-Fi 8 context.
 * @stream_id: Target configured Stream ID.
 * @band: Fixed slot selector, 0..4; must currently be occupied.
 */
int ath12k_wifi8_dp_tx_stream_remove_band(struct ath12k_dp_hw_group *dp_hw_grp,
					  u8 stream_id, u8 band);

/**
 * ath12k_wifi8_dp_tx_stream_release() - Release a Stream and its resources.
 * @dp_hw_grp: Generic HW group owning the Wi-Fi 8 context.
 * @stream_id: Target allocated Stream ID.
 *
 * On successful HW release, unpublishes the Stream, releases all mapped Band
 * IDs, and clears the Stream-ID bit before returning.
 */
int ath12k_wifi8_dp_tx_stream_release(struct ath12k_dp_hw_group *dp_hw_grp,
				      u8 stream_id);

/**
 * ath12k_wifi8_dp_tx_stream_dump() - Dump one Stream's Band mapping.
 * @dp_hw_grp: Generic HW group owning the Wi-Fi 8 context.
 * @stream_id: Target Stream ID.
 */
void ath12k_wifi8_dp_tx_stream_dump(struct ath12k_dp_hw_group *dp_hw_grp,
				    u8 stream_id);

struct ath12k_dp_tx_stream_rate_stat;
struct ath12k_dp_tx_stream_latency_stat;

/**
 * ath12k_wifi8_dp_stream_update_tx_rate_stats() - Accumulate one TX rate
 *	stats window into the per-stream accumulators.
 * @dp_hw_grp: HW group that owns the stream context.
 * @stream_id: Target stream ID (0..ATH12K_MAX_STREAM_ID).
 * @stat: Parsed rate stats for this window, as produced by
 *	  ath12k_wifi8_dp_process_tx_rate_stats().
 */
void
ath12k_wifi8_dp_stream_update_tx_rate_stats(struct ath12k_dp_hw_group *dp_hw_grp,
					    u16 stream_id,
					    struct ath12k_dp_tx_stream_rate_stat *stat);

/**
 * ath12k_wifi8_dp_stream_update_tx_lat_stats() - Accumulate one TX latency
 *	stats window into the per-stream accumulators.
 * @dp_hw_grp: HW group that owns the stream context.
 * @stream_id: Target stream ID (0..ATH12K_MAX_STREAM_ID).
 * @stat: Parsed latency stats for this window, as produced by
 *	  ath12k_wifi8_dp_process_tx_latency_stats().
 */
void
ath12k_wifi8_dp_stream_update_tx_lat_stats(struct ath12k_dp_hw_group *dp_hw_grp,
					   u16 stream_id,
					   struct ath12k_dp_tx_stream_latency_stat *stat);

struct ath12k_dp_qos_delay_stats;

/**
 * ath12k_wifi8_dp_tx_stream_get_latency_stats() - Fetch HW-accumulated TX
 *	latency stats for a stream and override HW-sourced fields in @delay.
 * @dp_hw_grp:   HW group owning the stream context.
 * @stream_id:   Target stream ID from qos->msduq_map[tid][q_idx].stream_id.
 * @hw_link_id:  Hardware link ID from dp_link_peer->hw_link_id.
 *               If < ATH12K_WIFI8_MAX_STREAM_BANDS and the band slot is
 *               allocated in the stream → use only that band's stats
 *               (single-link / per-band query).
 *               Otherwise (e.g. ATH12K_DP_HW_LINK_ID_INVALID = 0xFF) →
 *               accumulate across all allocated bands (MLD-level query).
 * @delay:       ath12k_dp_qos_delay_stats; HW-sourced fields overridden
 *               in-place:
 *               - delay_hist.hist.freq[0..5]: summed latency histogram
 *               - hwdelay_avg: total_sum_latency / total_num_packets
 *               - delay_success: sum of delay_bound_pass (all selected bands)
 *               - delay_failure: sum of delay_bound_fail (all selected bands)
 *               Fields nwdelay_avg and swdelay_avg are left unchanged.
 */
void ath12k_wifi8_dp_tx_stream_get_latency_stats(struct ath12k_dp_hw_group *dp_hw_grp,
						 u8 stream_id,
						 u8 hw_link_id,
						 struct ath12k_dp_qos_delay_stats *delay);

struct ath12k_dp_qos_tx_stats;

/**
 * ath12k_wifi8_dp_tx_stream_get_rate_stats() - Fetch HW-accumulated TX stream
 *	rate stats, override HW-sourced fields in @tx, and fill @mcs_bins_out.
 * @dp_hw_grp:    HW group owning the stream context.
 * @stream_id:    Target stream ID from qos->msduq_map[tid][q_idx].stream_id.
 * @hw_link_id:   Hardware link ID from dp_link_peer->hw_link_id.
 *                ATH12K_DP_HW_LINK_ID_INVALID triggers all-band accumulation.
 * @tx:           ath12k_dp_qos_tx_stats; HW-sourced fields overridden in-place:
 *                - tx_success.{bytes,packets}, tx_ingress.{bytes,packets}
 *                - tx_failed.{bytes,packets}, total_retries_count
 *                - throughput, ingress_rate (kbps = bytes*8/rate_win_ms)
 *                - min_throughput, max_throughput, avg_throughput (kbps)
 *                Fields retry_count, failed_retry_count, multiple_retry_count,
 *                retries_pct, per are not set from stream (SW path only).
 * @mcs_bins_out: Output array of ATH12K_SDWF_MCS_BIN_NUM u32 MCS bin counts.
 *                May be NULL (skipped). Overrides SW-compacted pkt_type bins.
 */
void ath12k_wifi8_dp_tx_stream_get_rate_stats(struct ath12k_dp_hw_group *dp_hw_grp,
					      u8 stream_id,
					      u8 hw_link_id,
					      struct ath12k_dp_qos_tx_stats *tx,
					      u32 *mcs_bins_out);

#endif /* ATH12K_WIFI8_DP_STREAM_STATS_H */
