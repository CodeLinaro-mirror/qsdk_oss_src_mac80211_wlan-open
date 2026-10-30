// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * PPDU event notifier framework for ath12k.
 *
 * Provides atomic notifier chain for RX/TX PPDU completion events,
 * and an SRCU notifier chain for extended monitor MPDU delivery,
 * allowing external modules to subscribe to data path events without
 * modifying core driver code. Uses per-event reference counting to
 * enable fast listener checks in hot paths.
 */

#include <linux/notifier.h>
#include "ath12k_notif.h"
#include "telemetry_agent_if.h"
#include "debug.h"
#include "dp.h"

/*
 * Global notifier chain for ath12k PPDU events.
 * Uses atomic notifier chain because PPDU notifications are
 * triggered from atomic context.
 */
ATOMIC_NOTIFIER_HEAD(ath12k_ppdu_notifier_chain);
EXPORT_SYMBOL_GPL(ath12k_ppdu_notifier_chain);

ATOMIC_NOTIFIER_HEAD(ath12k_fse_update_notifier_chain);
/* Export notifier chain for FSE listeners */
EXPORT_SYMBOL_GPL(ath12k_fse_update_notifier_chain);

struct atomic_notifier_head ath12k_vif_state_notifier_chain =
		ATOMIC_NOTIFIER_INIT(ath12k_vif_state_notifier_chain);
EXPORT_SYMBOL_GPL(ath12k_vif_state_notifier_chain);

/**
 * ath12k_ppdu_notifier_call_chain - Dispatch PPDU event
 * @val: Event type (ATH12K_EVENT_PPDU_RX_COMPLETE or
 *       ATH12K_EVENT_PPDU_TX_COMPLETE)
 * @v: Event payload (struct ath12k_ppdu_event)
 *
 * Invokes all registered listeners synchronously. The payload
 * is valid only during the callback.
 *
 * Return: NOTIFY_DONE if all listeners processed the event,
 *         NOTIFY_STOP_MASK if any listener requested to stop
 *         the chain
 */
int ath12k_ppdu_notifier_call_chain(unsigned long val, void *v)
{
	return atomic_notifier_call_chain(&ath12k_ppdu_notifier_chain, val, v);
}
EXPORT_SYMBOL_GPL(ath12k_ppdu_notifier_call_chain);

/* Notifier chain for parsed PPDU and sojourn statistics. */
struct atomic_notifier_head ath12k_ppdu_stats_notifier_chain =
	ATOMIC_NOTIFIER_INIT(ath12k_ppdu_stats_notifier_chain);
EXPORT_SYMBOL_GPL(ath12k_ppdu_stats_notifier_chain);

int ath12k_ppdu_stats_notifier_call_chain(unsigned long val, void *v)
{
	return atomic_notifier_call_chain(&ath12k_ppdu_stats_notifier_chain,
					  val, v);
}
EXPORT_SYMBOL_GPL(ath12k_ppdu_stats_notifier_call_chain);

int ath12k_fse_update_notif_call_chain(void *v)
{
	return atomic_notifier_call_chain(&ath12k_fse_update_notifier_chain,
					  ATH12K_EVENT_FSE_UPDATE, v);
}

/*
 * PPDU TX notification workqueue.
 *
 * Producer (CE SOFTIRQ, ppdu_list_lock held):
 *   - list_add_tail -> ctx->queue
 *   - queue_depth++  (counts items in ingress queue)
 *   - wiphy_work_queue()
 *
 * Consumer (WQ thread, process context):
 *   - O(1) splice ctx->queue -> local_list under lock; queue_depth reset to 0
 *     at splice time — producer starts counting from 0 again immediately.
 *   - dispatch each item and release its owned payload after the callback
 *
 * New TX ingress goes into ctx->queue while the worker drains local_list
 * concurrently. Parsed stats SKBs use ctx->stats_queue and are bounded by
 * the same ATH12K_PPDU_NOTIFY_MAX_DEPTH limit.
 */
static void ath12k_ppdu_notify_work_fn(struct wiphy *wiphy,
				       struct wiphy_work *work)
{
	struct ath12k_ppdu_notify_ctx *ctx =
		container_of(work, struct ath12k_ppdu_notify_ctx, work);
	struct ath12k_ppdu_notify_item *item, *tmp;
	struct ath12k_ppdu_tx_info *ppdu_evt_data;
	struct ath12k_ppdu_event event;
	struct ath12k_ppdu_stats_event stats_event;
	struct sk_buff *skb;
	LIST_HEAD(local_list);
	struct sk_buff_head stats_local_queue;

	skb_queue_head_init(&stats_local_queue);

	spin_lock_bh(&ctx->lock);
	list_splice_tail_init(&ctx->queue, &local_list);
	ctx->queue_depth = 0;
	while ((skb = __skb_dequeue(&ctx->stats_queue)))
		__skb_queue_tail(&stats_local_queue, skb);
	spin_unlock_bh(&ctx->lock);

	while ((skb = __skb_dequeue(&stats_local_queue))) {
		memset(&stats_event, 0, sizeof(stats_event));
		stats_event.skb = skb;
		ath12k_ppdu_stats_notifier_call_chain
			(ATH12K_EVENT_TX_PPDU_STATS, &stats_event);

		/* The driver owns the SKB for the duration of the callback only. */
		kfree_skb(skb);
	}

	list_for_each_entry_safe(item, tmp, &local_list, node) {
		list_del(&item->node);

		skb = alloc_skb(sizeof(*ppdu_evt_data), GFP_KERNEL);
		if (unlikely(!skb)) {
			kfree(item->ppdu_info);
			kfree(item);
			continue;
		}

		ppdu_evt_data = skb_put_zero(skb, sizeof(*ppdu_evt_data));
		memcpy(&ppdu_evt_data->ppdu_info, item->ppdu_info,
		       sizeof(struct htt_ppdu_stats_info));
		ppdu_evt_data->device_id = item->device_id;

		kfree(item->ppdu_info);
		kfree(item);

		memset(&event, 0, sizeof(event));
		event.skb = skb;
		atomic_notifier_call_chain(&ath12k_ppdu_notifier_chain,
					   ATH12K_EVENT_PPDU_TX_COMPLETE,
					   &event);
		kfree_skb(skb);
	}
}

/**
 * ath12k_ppdu_notify_ctx_init - initialise TX PPDU notify context
 * @ctx: notify context embedded in ath12k_pdev_dp
 */
void ath12k_ppdu_notify_ctx_init(struct ath12k_ppdu_notify_ctx *ctx)
{
	spin_lock_init(&ctx->lock);
	INIT_LIST_HEAD(&ctx->queue);
	ctx->queue_depth = 0;
	skb_queue_head_init(&ctx->stats_queue);
	wiphy_work_init(&ctx->work, ath12k_ppdu_notify_work_fn);
}
EXPORT_SYMBOL(ath12k_ppdu_notify_ctx_init);

/**
 * ath12k_ppdu_notify_ctx_deinit - tear down TX PPDU notify context
 * @wiphy: the wiphy whose workqueue hosts the work item
 * @ctx:   notify context embedded in ath12k_pdev_dp
 */
void ath12k_ppdu_notify_ctx_deinit(struct wiphy *wiphy,
				   struct ath12k_ppdu_notify_ctx *ctx)
{
	struct ath12k_ppdu_notify_item *item, *tmp;
	LIST_HEAD(drain_list);
	struct sk_buff_head stats_drain_queue;
	struct sk_buff *skb;

	skb_queue_head_init(&stats_drain_queue);

	/* Step 1: cancel pending/running work */
	wiphy_work_cancel(wiphy, &ctx->work);

	/* Step 2: drain both ingress queues.
	 * wiphy_work_cancel ensures the worker has finished — local_list inside
	 * the work_fn is fully drained, so only the context queues can hold
	 * residual items.
	 */
	spin_lock_bh(&ctx->lock);
	list_splice_tail_init(&ctx->queue, &drain_list);
	ctx->queue_depth = 0;
	while ((skb = __skb_dequeue(&ctx->stats_queue)))
		__skb_queue_tail(&stats_drain_queue, skb);
	spin_unlock_bh(&ctx->lock);

	list_for_each_entry_safe(item, tmp, &drain_list, node) {
		list_del(&item->node);
		kfree(item->ppdu_info);
		kfree(item);
	}

	skb_queue_purge(&stats_drain_queue);

	/* Step 3: flush work queued in the splice->cancel window */
	wiphy_work_flush(wiphy, &ctx->work);
}
EXPORT_SYMBOL(ath12k_ppdu_notify_ctx_deinit);

/*
 * Helper to construct and dispatch a VIF_STATE notifier event.
 * Centralizes building of struct ath12k_vif_state_event so that
 * vdev start/stop/restart paths can simply pass VIF and vdev_id.
 */
void ath12k_mac_dispatch_vif_state_event(struct ath12k_link_vif *arvif,
					 enum ath12k_vif_op op)
{
	struct ath12k_vif_state_event ev = {};
	struct ath12k_vif *ahvif = arvif->ahvif;
	struct ath12k *ar = arvif->ar;
	const char *vif_type_str;

	ev.vif = ahvif->vif;
	ev.vdev_id = arvif->vdev_id;
	ev.op = op;
	ether_addr_copy(ev.bssid, arvif->bssid);

	if (arvif->chanctx.def.chan) {
		ev.freq = arvif->chanctx.def.chan->center_freq;
		ev.band = arvif->chanctx.def.chan->band;
	} else {
		ev.freq = 0;
		ev.band = NUM_NL80211_BANDS; /* channel not available */
	}

	switch (ev.vif->type) {
	case NL80211_IFTYPE_MESH_POINT:
		vif_type_str = "mesh";
		break;
	case NL80211_IFTYPE_MONITOR:
		vif_type_str = "monitor";
		break;
	case NL80211_IFTYPE_AP:
		vif_type_str = "ap";
		break;
	case NL80211_IFTYPE_STATION:
		vif_type_str = "sta";
		break;
	default:
		vif_type_str = "other";
		break;
	}

	ath12k_dbg(ar->ab, ATH12K_DBG_MAC,
		   "[radio_idx : %u] dispatch vdev %d op %u freq %u vif_type %s\n",
		   ar->radio_idx, ev.vdev_id, ev.op, ev.freq, vif_type_str);

	atomic_notifier_call_chain(&ath12k_vif_state_notifier_chain,
				   ATH12K_EVENT_VIF_STATE, &ev);
}
