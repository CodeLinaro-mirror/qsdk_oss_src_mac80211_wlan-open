// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * PPDU Mon listener framework for ath12k.
 *
 * This module provides a bridge between the DP layer's PPDU notification
 * system and Control Path (CP) monitors that need PPDU information.
 *
 * Thread Safety:
 * - ath12k_cp_ppdu_mon_lock: Protects list modifications and bridge registration state
 * - RCU: Protects list traversal in atomic context (DP callback)
 */

#include <linux/notifier.h>
#include <linux/rcupdate.h>
#include <linux/spinlock.h>
#include <linux/ieee80211.h>

#include "ppdu_mon.h"
#include "ath12k_notif.h"
#include "mac.h"
#include "debug.h"

/* Global CP bridge state - shared across all radios */
static LIST_HEAD(ath12k_cp_ppdu_mon_list);
static DEFINE_SPINLOCK(ath12k_cp_ppdu_mon_lock);
static struct notifier_block ath12k_cp_ppdu_bridge_nb;
static bool ath12k_cp_ppdu_bridge_registered;

#ifdef CPTCFG_ATH12K_DEBUGFS
struct ath12k_ppdu_mon_stats {
	u64 rx_events;
	u64 tx_events;
	u64 ignored_events;
	u64 invalid_events;
	u64 parse_failures;
	u64 total_deliveries;
	u32 num_monitors;
};

static struct ath12k_ppdu_mon_stats ath12k_cp_ppdu_bridge_stats;
static struct dentry *ath12k_cp_ppdu_mon_debugfs_dir;
#endif

static bool ath12k_cp_ppdu_bridge_is_active(void)
{
	lockdep_assert_held(&ath12k_cp_ppdu_mon_lock);
	return ath12k_cp_ppdu_bridge_registered;
}

static bool ath12k_cp_ppdu_bridge_has_monitors(void)
{
	lockdep_assert_held(&ath12k_cp_ppdu_mon_lock);
	return !list_empty(&ath12k_cp_ppdu_mon_list);
}

static bool ath12k_cp_ppdu_is_data_frame(const struct hal_rx_mon_ppdu_info *ppdu_info)
{
	if (!ppdu_info->fc_valid)
		return false;

	switch (ppdu_info->frame_control & 0x00F0) {
	case IEEE80211_STYPE_DATA:
	case IEEE80211_STYPE_DATA_CFACK:
	case IEEE80211_STYPE_DATA_CFPOLL:
	case IEEE80211_STYPE_DATA_CFACKPOLL:
	case IEEE80211_STYPE_QOS_DATA:
	case IEEE80211_STYPE_QOS_DATA_CFACK:
	case IEEE80211_STYPE_QOS_DATA_CFPOLL:
	case IEEE80211_STYPE_QOS_DATA_CFACKPOLL:
		break;
	default:
		return false;
	}

	if (ppdu_info->preamble_type == HAL_RX_PREAMBLE_11A ||
	    ppdu_info->preamble_type == HAL_RX_PREAMBLE_11B)
		return false;

	return true;
}

static void ath12k_cp_ppdu_parse_core_common(const struct ath12k_ppdu_rx_info *rx_info,
					     struct ath12k_ppdu_core *core)
{
	const struct hal_rx_mon_ppdu_info *ppdu_info = &rx_info->ppdu_info;

	core->ppdu_id          = ppdu_info->ppdu_id;

	core->rssi_region_offset = ppdu_info->rssi_region_offset;
	core->mcs              = ppdu_info->mcs;
	core->nss              = ppdu_info->nss;
	core->bw               = ppdu_info->bw;
	core->chan_num         = ppdu_info->chan_num;
	core->freq             = ppdu_info->freq;
	core->band             = ath12k_get_band_based_on_freq(ppdu_info->freq);

	core->preamble_type    = ppdu_info->preamble_type;
	core->gi               = ppdu_info->sgi;
	core->reception_type   = ppdu_info->reception_type;

	core->tid              = ppdu_info->tid;
	core->fc_valid         = ppdu_info->fc_valid;
	core->frame_control    = ppdu_info->frame_control;

	core->ppdu_ts          = ppdu_info->ppdu_ts;
	core->rx_duration      = ppdu_info->rx_duration;
	core->num_mpdu_fcs_ok  = ppdu_info->num_mpdu_fcs_ok;
	core->num_mpdu_fcs_err = ppdu_info->num_mpdu_fcs_err;

	core->beamformed       = ppdu_info->beamformed;
	core->is_eht           = ppdu_info->is_eht;

	core->is_data_frame    = ath12k_cp_ppdu_is_data_frame(ppdu_info);
}

static int ath12k_cp_bridge_notify(struct notifier_block *nb,
				   unsigned long val, void *data)
{
	struct hal_rx_mon_ppdu_info *ppdu_info;
	struct ath12k_ppdu_event *ev = data;
	struct ath12k_ppdu_rx_info *rx_info;
	struct ath12k_ppdu_core core;
	struct ath12k_ppdu_mon *mon;
	int num_notified = 0;
	u32 num_users, uid;

	if (val != ATH12K_EVENT_PPDU_RX_COMPLETE &&
	    val != ATH12K_EVENT_PPDU_TX_COMPLETE) {
		ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L2,
				   "ppdu_mon: ignoring event type %lu\n", val);
#ifdef CPTCFG_ATH12K_DEBUGFS
		ath12k_cp_ppdu_bridge_stats.ignored_events++;
#endif
		return NOTIFY_OK;
	}

#ifdef CPTCFG_ATH12K_DEBUGFS
	if (val == ATH12K_EVENT_PPDU_RX_COMPLETE)
		ath12k_cp_ppdu_bridge_stats.rx_events++;
	else if (val == ATH12K_EVENT_PPDU_TX_COMPLETE)
		ath12k_cp_ppdu_bridge_stats.tx_events++;
#endif

	/* Only RX PPDUs carry hal_rx_mon_ppdu_info; TX events are accounted
	 * in stats above but not dispatched to CP monitors.
	 */
	if (val != ATH12K_EVENT_PPDU_RX_COMPLETE)
		return NOTIFY_OK;

	if (!ev || !ev->skb) {
		ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L0,
				   "ppdu_mon: invalid event data (ev=%p, skb=%p)\n",
				   ev, ev ? ev->skb : NULL);
#ifdef CPTCFG_ATH12K_DEBUGFS
		ath12k_cp_ppdu_bridge_stats.invalid_events++;
#endif
		return NOTIFY_OK;
	}

	/* Parse DP-layer PPDU info into lightweight CP structure. Fields
	 * shared across all users of this PPDU are filled once; the peer
	 * MAC is per-user and filled inside the loop below.
	 */
	rx_info = (struct ath12k_ppdu_rx_info *)ev->skb->data;
	ppdu_info = &rx_info->ppdu_info;
	ath12k_cp_ppdu_parse_core_common(rx_info, &core);

	/* SU PPDUs carry exactly one user (userstats[0]); MU PPDUs carry
	 * up to num_users, each with its own peer MAC in
	 * userstats[uid].peer_mac (populated by DP before this event is
	 * dispatched). Notify once per active user so MU peers beyond
	 * index 0 are not silently dropped.
	 */
	if (ppdu_info->reception_type == HAL_RX_RECEPTION_TYPE_SU) {
		num_users = 1;
	} else {
		num_users = ppdu_info->num_users;
		if (num_users > HAL_MAX_UL_MU_USERS)
			num_users = HAL_MAX_UL_MU_USERS;
		else if (num_users == 0)
			num_users = 1;
	}

	rcu_read_lock();
	for (uid = 0; uid < num_users; uid++) {
		if (ppdu_info->userstats[uid].sw_peer_id == HAL_INVALID_PEERID)
			continue;

		ether_addr_copy(core.addr, ppdu_info->userstats[uid].peer_mac);
		core.rssi = ppdu_info->userstats[uid].rssi;
		core.mcs = ppdu_info->userstats[uid].mcs;
		core.nss = ppdu_info->userstats[uid].nss - 1;
		list_for_each_entry_rcu(mon, &ath12k_cp_ppdu_mon_list, node) {
			if (mon->ops && mon->ops->atomic_update) {
				mon->ops->atomic_update(mon, &core);
				num_notified++;
			}
		}
	}
	rcu_read_unlock();

#ifdef CPTCFG_ATH12K_DEBUGFS
	ath12k_cp_ppdu_bridge_stats.total_deliveries += num_notified;
#endif

	ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L2,
			   "ppdu_mon: delivered event type %lu (ppdu_id=%u num_users=%u freq=%u) to %d monitor-calls\n",
			   val, core.ppdu_id, num_users, core.freq, num_notified);

	return NOTIFY_OK;
}

static int ath12k_cp_ppdu_bridge_register(unsigned long event_mask)
{
	int ret;

	lockdep_assert_held(&ath12k_cp_ppdu_mon_lock);

	if (ath12k_cp_ppdu_bridge_is_active()) {
		ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L1,
				   "ppdu_mon: CP bridge already registered\n");
		return 0;
	}

	ath12k_cp_ppdu_bridge_nb.notifier_call = ath12k_cp_bridge_notify;
	ret = atomic_notifier_chain_register(&ath12k_ppdu_notifier_chain,
					     &ath12k_cp_ppdu_bridge_nb);
	if (ret) {
		ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L0,
				   "ppdu_mon: failed to register CP bridge: %d\n", ret);
		return ret;
	}

	ath12k_cp_ppdu_bridge_registered = true;
	ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L1,
			   "ppdu_mon: CP bridge registered (event_mask=0x%lx)\n",
			   event_mask);
	return 0;
}

static bool ath12k_cp_ppdu_bridge_deactivate(void)
{
	lockdep_assert_held(&ath12k_cp_ppdu_mon_lock);

	if (!ath12k_cp_ppdu_bridge_is_active())
		return false;

	ath12k_cp_ppdu_bridge_registered = false;
	return true;
}

int ath12k_register_ppdu_mon(struct ath12k_ppdu_mon *mon,
			     unsigned long event_mask)
{
	int ret = 0;

	if (!mon || !mon->ops || !mon->ops->atomic_update)
		return -EINVAL;

	spin_lock(&ath12k_cp_ppdu_mon_lock);

	if (!ath12k_cp_ppdu_bridge_is_active()) {
		ret = ath12k_cp_ppdu_bridge_register(event_mask);
		if (ret) {
			spin_unlock(&ath12k_cp_ppdu_mon_lock);
			return ret;
		}
	}

	list_add_tail_rcu(&mon->node, &ath12k_cp_ppdu_mon_list);

#ifdef CPTCFG_ATH12K_DEBUGFS
	ath12k_cp_ppdu_bridge_stats.num_monitors++;
#endif

	spin_unlock(&ath12k_cp_ppdu_mon_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(ath12k_register_ppdu_mon);

void ath12k_unregister_ppdu_mon(struct ath12k_ppdu_mon *mon,
				unsigned long event_mask)
{
	bool need_notifier_unregister = false;

	if (!mon)
		return;

	spin_lock(&ath12k_cp_ppdu_mon_lock);

	list_del_rcu(&mon->node);

#ifdef CPTCFG_ATH12K_DEBUGFS
	if (ath12k_cp_ppdu_bridge_stats.num_monitors > 0)
		ath12k_cp_ppdu_bridge_stats.num_monitors--;
#endif

	if (!ath12k_cp_ppdu_bridge_has_monitors())
		need_notifier_unregister = ath12k_cp_ppdu_bridge_deactivate();

	spin_unlock(&ath12k_cp_ppdu_mon_lock);

	synchronize_rcu();

	if (need_notifier_unregister) {
		if (atomic_notifier_chain_unregister(&ath12k_ppdu_notifier_chain,
						       &ath12k_cp_ppdu_bridge_nb)) {
			ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L0,
					   "ppdu_mon: failed to un-register CP bridge\n");
			return;
		}
		ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L1,
				   "ppdu_mon: CP bridge unregistered (event_mask=0x%lx)\n",
				   event_mask);
	}
}
EXPORT_SYMBOL_GPL(ath12k_unregister_ppdu_mon);

#ifdef CPTCFG_ATH12K_DEBUGFS
static int ath12k_cp_ppdu_mon_stats_show(struct seq_file *file, void *data)
{
	u64 total_events;
	struct ath12k_ppdu_mon *mon;
	int mon_idx = 0;

	seq_printf(file, "registered = %u\n", ath12k_cp_ppdu_bridge_registered ? 1 : 0);
	seq_printf(file, "num_monitors = %u\n",
		   ath12k_cp_ppdu_bridge_stats.num_monitors);

	spin_lock(&ath12k_cp_ppdu_mon_lock);
	list_for_each_entry(mon, &ath12k_cp_ppdu_mon_list, node) {
		const char *name = (mon->ops && mon->ops->name) ?
				   mon->ops->name : "unknown";
		seq_printf(file, "monitor_%d = %s\n", mon_idx++, name);
	}
	spin_unlock(&ath12k_cp_ppdu_mon_lock);

	seq_printf(file, "rx_events = %llu\n", ath12k_cp_ppdu_bridge_stats.rx_events);
	seq_printf(file, "tx_events = %llu\n", ath12k_cp_ppdu_bridge_stats.tx_events);

	total_events = ath12k_cp_ppdu_bridge_stats.rx_events +
		       ath12k_cp_ppdu_bridge_stats.tx_events;
	seq_printf(file, "total_events = %llu\n", total_events);
	seq_printf(file, "ignored_events = %llu\n",
		   ath12k_cp_ppdu_bridge_stats.ignored_events);
	seq_printf(file, "invalid_events = %llu\n",
		   ath12k_cp_ppdu_bridge_stats.invalid_events);
	seq_printf(file, "parse_failures = %llu\n",
		   ath12k_cp_ppdu_bridge_stats.parse_failures);
	seq_printf(file, "total_deliveries = %llu\n",
		   ath12k_cp_ppdu_bridge_stats.total_deliveries);

	return 0;
}

static int ath12k_cp_ppdu_mon_stats_open(struct inode *inode, struct file *file)
{
	return single_open(file, ath12k_cp_ppdu_mon_stats_show, inode->i_private);
}

static const struct file_operations fops_ppdu_mon_stats = {
	.open = ath12k_cp_ppdu_mon_stats_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
	.owner = THIS_MODULE,
};

static ssize_t ath12k_cp_ppdu_mon_stats_reset_write(struct file *file,
						    const char __user *user_buf,
						    size_t count, loff_t *ppos)
{
	memset(&ath12k_cp_ppdu_bridge_stats, 0, sizeof(ath12k_cp_ppdu_bridge_stats));

	spin_lock(&ath12k_cp_ppdu_mon_lock);
	if (!list_empty(&ath12k_cp_ppdu_mon_list)) {
		struct ath12k_ppdu_mon *mon;

		list_for_each_entry(mon, &ath12k_cp_ppdu_mon_list, node)
			ath12k_cp_ppdu_bridge_stats.num_monitors++;
	}
	spin_unlock(&ath12k_cp_ppdu_mon_lock);

	return count;
}

static const struct file_operations fops_ppdu_mon_stats_reset = {
	.write = ath12k_cp_ppdu_mon_stats_reset_write,
	.open = simple_open,
	.owner = THIS_MODULE,
	.llseek = default_llseek,
};

int ath12k_ppdu_mon_debugfs_global_init(void)
{
	struct dentry *debugfs_ath12k;

	if (ath12k_cp_ppdu_mon_debugfs_dir)
		return 0;

	debugfs_ath12k = debugfs_lookup("ath12k", NULL);
	if (!debugfs_ath12k) {
		ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L0,
				   "ppdu_mon: ath12k debugfs dir not found\n");
		return -ENOENT;
	}

	ath12k_cp_ppdu_mon_debugfs_dir = debugfs_create_dir("ppdu_mon", debugfs_ath12k);

	dput(debugfs_ath12k);

	if (IS_ERR_OR_NULL(ath12k_cp_ppdu_mon_debugfs_dir)) {
		ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L0,
				   "ppdu_mon: failed to create ppdu_mon debugfs dir\n");
		ath12k_cp_ppdu_mon_debugfs_dir = NULL;
		return -ENOMEM;
	}

	debugfs_create_file("stats", 0400, ath12k_cp_ppdu_mon_debugfs_dir,
			    NULL, &fops_ppdu_mon_stats);
	debugfs_create_file("reset_stats", 0200, ath12k_cp_ppdu_mon_debugfs_dir,
			    NULL, &fops_ppdu_mon_stats_reset);

	ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L1,
			   "ppdu_mon: global debugfs created at /sys/kernel/debug/ath12k/ppdu_mon/\n");
	return 0;
}
EXPORT_SYMBOL_GPL(ath12k_ppdu_mon_debugfs_global_init);

void ath12k_ppdu_mon_debugfs_global_deint(void)
{
	if (!ath12k_cp_ppdu_mon_debugfs_dir)
		return;

	debugfs_remove_recursive(ath12k_cp_ppdu_mon_debugfs_dir);
	ath12k_cp_ppdu_mon_debugfs_dir = NULL;

	ath12k_generic_dbg(ATH12K_DBG_TELEMETRY, ATH12K_DBG_L1,
			   "ppdu_mon: global debugfs destroyed\n");
}
EXPORT_SYMBOL_GPL(ath12k_ppdu_mon_debugfs_global_deint);
#endif /* CPTCFG_ATH12K_DEBUGFS */
