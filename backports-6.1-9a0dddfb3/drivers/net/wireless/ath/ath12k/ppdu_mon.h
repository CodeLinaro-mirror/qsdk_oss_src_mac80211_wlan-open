/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * PPDU event infrastructure for ath12k.
 *
 * Provides:
 *  1. Atomic notifier chain for RX/TX PPDU completion events (DP side).
 *  2. CP monitor bridge: a single internal listener that parses a minimal
 *     ath12k_ppdu_core snapshot and dispatches it to registered CP monitors
 *     via an RCU-protected list.  CP monitors never touch DP objects.
 */

#ifndef ATH12K_PPDU_MON_H
#define ATH12K_PPDU_MON_H

#include <linux/rcupdate.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/list.h>
#include <linux/ieee80211.h>

struct ath12k_ppdu_core {
	u16 ppdu_id;
	u8  addr[ETH_ALEN];

	s8 rssi;
	s8  rssi_region_offset;

	u8  mcs;
	u8  nss;
	u8  bw;
	u8  preamble_type;
	u8  gi;
	u8  reception_type;

	u16 tid;
	u8  fc_valid;
	u8  frame_control;

	u64 ppdu_ts;
	u64 rx_duration;
	u16 num_mpdu_fcs_ok;
	u16 num_mpdu_fcs_err;

	u16 chan_num;
	u16 freq;
	u8  band;

	u8  is_stbc;
	u8  ldpc;
	u8  beamformed;
	bool is_eht;

	bool is_data_frame;
};

struct ath12k_ppdu_mon {
	struct list_head node;
	const struct ath12k_ppdu_mon_ops *ops;
};

struct ath12k_ppdu_mon_ops {
	const char *name;
	void (*atomic_update)(struct ath12k_ppdu_mon *mon,
			      const struct ath12k_ppdu_core *core);
};

int  ath12k_register_ppdu_mon(struct ath12k_ppdu_mon *mon,
			      unsigned long event_mask);
void ath12k_unregister_ppdu_mon(struct ath12k_ppdu_mon *mon,
				unsigned long event_mask);

#ifdef CPTCFG_ATH12K_DEBUGFS
int ath12k_ppdu_mon_debugfs_global_init(void);
void ath12k_ppdu_mon_debugfs_global_deint(void);
#else
static inline int ath12k_ppdu_mon_debugfs_global_init(void)
{
	return 0;
}

static inline void ath12k_ppdu_mon_debugfs_global_deint(void)
{
}
#endif

#endif /* ATH12K_PPDU_MON_H */
