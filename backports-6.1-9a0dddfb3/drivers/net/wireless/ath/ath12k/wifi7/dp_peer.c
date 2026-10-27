// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * Copyright (c) 2018-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
#include "../core.h"
#include "../debug.h"
#include "../dp_cmn.h"
#include "../dp_peer.h"
#include "../dp_rx.h"
#include "../dp.h"
#include "dp.h"
#include "../telemetry_agent_if.h"
#include "../dp_stats.h"

static u16 ath12k_wifi7_peer_ml_id_alloc(struct ath12k_hw *ah)
{
	u16 ml_peer_id;
	int i;

	lockdep_assert_wiphy(ah->hw->wiphy);

	if (ah->num_ml_peers >= ah->max_ml_peers_supported) {
		ath12k_err(NULL, "Failed to create ML peer limit %d[%d]\n",
			   ah->max_ml_peers_supported, ah->num_ml_peers);
		return ATH12K_MLO_PEER_ID_INVALID;
	}

	ml_peer_id = ah->last_ml_peer_id;
	for (i = 0; i <= ah->max_ml_peer_ids; i++) {
		ml_peer_id = (ml_peer_id + 1) % ah->max_ml_peer_ids;

		if (!ml_peer_id)
			continue;

		if (test_bit(ml_peer_id, ah->free_ml_peer_id_map))
			continue;

		set_bit(ml_peer_id, ah->free_ml_peer_id_map);
		break;
	}

	ah->last_ml_peer_id = ml_peer_id;
	if (i == ah->max_ml_peer_ids)
		ml_peer_id = ATH12K_MLO_PEER_ID_INVALID;

	ath12k_dbg_level(NULL, ATH12K_DBG_PEER, ATH12K_DBG_L2,
			 "Allocated ml_peer_id:%d", ml_peer_id);

	return ml_peer_id;
}

static void ath12k_wifi7_peer_ml_id_free(struct ath12k_hw *ah,
					 struct ath12k_sta *ahsta)
{
	if (ahsta->ml_peer_id == ATH12K_MLO_PEER_ID_INVALID)
		return;

	clear_bit(ahsta->ml_peer_id, ah->free_ml_peer_id_map);
	ahsta->ml_peer_id = ATH12K_MLO_PEER_ID_INVALID;
	ah->num_ml_peers--;
}

static int
ath12k_wifi7_dp_peer_stats_alloc(struct ath12k_dp_peer *dp_peer,
				 struct ath12k_pdev_dp *dp_pdev)
{
	int ret;

	ret = ath12k_dp_peer_stats_alloc(dp_peer, dp_pdev);
	if (ret)
		return ret;

	if (dp_peer->mld_stats.mld_qos_stats) {
		dp_peer->mld_stats.mld_qos_stats->lat_hist_type =
			HIST_TYPE_HW_TX_COMP_DELAY;
	}

	return 0;
}

int ath12k_wifi7_dp_peer_create(struct ath12k_hw *ah, u8 *addr,
				struct ath12k_dp_peer_create_params *params,
				struct ieee80211_vif *vif)
{
	u8 i = 0;
	struct ath12k_vif *ahvif = ath12k_vif_to_ahvif(vif);
	struct ath12k_dp_peer *dp_peer;
	struct ieee80211_sta *sta = NULL;
	struct ath12k_sta *ahsta = NULL;
	struct ath12k_dp_hw *dp_hw = &ah->dp_hw;
	struct wireless_dev *wdev;
	struct ath12k_pdev_dp *dp_pdev;
	int ret;

	if (params->sta) {
		sta = params->sta;
		ahsta = ath12k_sta_to_ahsta(sta);
	}

	spin_lock_bh(&dp_hw->peer_hash_lock);

	if (!params->is_vdev_peer)
		dp_peer = ath12k_dp_peer_create_find(dp_hw, addr, params->sta,
						     params->is_mlo);
	else
		dp_peer = ath12k_dp_vdev_peer_check(dp_hw, addr, params->hw_link_id);

	if (dp_peer) {
		ath12k_hw_warn(ah, "wifi7: dp peer already exists %pM vdev_peer %d\n",
			       addr, dp_peer->is_vdev_peer);
		spin_unlock_bh(&dp_hw->peer_hash_lock);
		return -EEXIST;
	}

	spin_unlock_bh(&dp_hw->peer_hash_lock);

	if (sta && sta->mlo) {
		ahsta->ml_peer_id = ath12k_wifi7_peer_ml_id_alloc(ah);

		if (ahsta->ml_peer_id == ATH12K_MLO_PEER_ID_INVALID) {
			ath12k_hw_warn(ah, "unable to allocate ML peer id for sta %pM",
				       sta->addr);
			return -ENOMEM;
		}
		params->peer_id = ahsta->ml_peer_id | ATH12K_PEER_ML_ID_VALID;
		ah->num_ml_peers++;
	}

	dp_peer = kzalloc(sizeof(*dp_peer), GFP_KERNEL);
	if (!dp_peer) {
		if (sta && sta->mlo)
			ath12k_wifi7_peer_ml_id_free(ah, ahsta);
		return -ENOMEM;
	}

	dp_peer->qos = kzalloc(sizeof(*dp_peer->qos), GFP_KERNEL);
	if (!dp_peer->qos) {
		if (sta && sta->mlo)
			ath12k_wifi7_peer_ml_id_free(ah, ahsta);
		kfree(dp_peer);
		return -ENOMEM;
	}

	spin_lock_init(&dp_peer->qos->lock);
	spin_lock_init(&dp_peer->keys_lock);
	spin_lock_init(&dp_peer->rx_tid_lock);
	ether_addr_copy(dp_peer->addr, addr);
	dp_peer->sta = params->sta;
	dp_peer->vif = vif;
	dp_peer->is_mlo = params->is_mlo;
	dp_peer->peer_id = params->is_mlo ? params->peer_id : ATH12K_DP_PEER_ID_INVALID;
	dp_peer->is_epp_peer = params->is_epp_peer;
	dp_peer->sta_id = ATH12K_DP_PEER_ID_INVALID;
	dp_peer->hw_link_id = ATH12K_INVALID_HW_LINKID;
	dp_peer->is_vdev_peer = params->is_vdev_peer;
	/* Update hw_link_id for self bss peer */
	if (dp_peer->is_vdev_peer)
		dp_peer->hw_link_id = params->hw_link_id;
	else
		dp_peer->assoc_hw_link_id = params->hw_link_id;
	dp_peer->sec_type = HAL_ENCRYPT_TYPE_OPEN;
	dp_peer->sec_type_grp = HAL_ENCRYPT_TYPE_OPEN;
	dp_peer->tx_encap_type = ahvif->dp_vif.tx_encap_type;
	dp_peer->rx_decap_type = ahvif->dp_vif.rx_decap_type;

#ifdef CPTCFG_QCN_EXTN
	if (vif->type == NL80211_IFTYPE_STATION && ath12k_vif_has_extap(ahvif))
		dp_peer->dp_peer_flags |= DP_PEER_FEATURE_EXTAP;

	if (ahvif->vap_submode == IEEE80211_EXTN_VAP_SUBMODE_ETH_OFFLOAD_MESH) {
		if (ahsta) {
			wiphy_work_queue(ah->hw->wiphy, &ahsta->set_4addr_wk);
			ahsta->use_4addr_set = true;
		}
	}
#endif

	for (i = 0; i < ATH12K_NUM_MAX_LINKS; i++)
		dp_peer->l2h_link_map[i] = ATH12K_DP_HW_LINK_ID_INVALID;

	/* cache net dev here and reuse it during process rx */
	wdev = ieee80211_vif_to_wdev(vif);
	if (wdev)
		dp_peer->dev = wdev->netdev;

	rcu_read_lock();
	dp_pdev = ath12k_dp_hw_grp_to_dp_pdev(ah->ag->dp_hw_grp, params->hw_link_id);
	ret = ath12k_wifi7_dp_peer_stats_alloc(dp_peer, dp_pdev);
	if (ret) {
		rcu_read_unlock();
		if (sta && sta->mlo)
			ath12k_wifi7_peer_ml_id_free(ah, ahsta);
		kfree(dp_peer->qos);
		kfree(dp_peer);
		return ret;
	}
	dp_peer->rx_tid = kzalloc(array_size(dp_pdev->dp->ab->hal.hal_params->num_tids,
					     sizeof(*dp_peer->rx_tid)), GFP_ATOMIC);
	rcu_read_unlock();

	if (!dp_peer->rx_tid) {
		if (sta && sta->mlo)
			ath12k_wifi7_peer_ml_id_free(ah, ahsta);
		ath12k_dp_peer_stats_free(dp_peer);
		kfree(dp_peer->qos);
		kfree(dp_peer);
		return -ENOMEM;
	}

	spin_lock_bh(&dp_hw->peer_hash_lock);

	/* Add ath12k_dp_peer to the linked list taking peer_list_lock */
	spin_lock_bh(&dp_hw->peer_list_lock);
	list_add(&dp_peer->list, &dp_hw->peers);
	spin_unlock_bh(&dp_hw->peer_list_lock);

	ath12k_dp_peer_hash_table_add(dp_hw, dp_peer);

	if (dp_peer->is_mlo && dp_peer->peer_id < MAX_DP_PEER_LIST_SIZE)
		rcu_assign_pointer(dp_hw->dp_peer_list[dp_peer->peer_id], dp_peer);

	if (ahsta)
		rcu_assign_pointer(ahsta->dp_peer, dp_peer);

	spin_unlock_bh(&dp_hw->peer_hash_lock);

	params->peer_id = ATH12K_DP_PEER_ID_INVALID;
	params->sta_id = ATH12K_DP_PEER_ID_INVALID;

	return 0;
}

void ath12k_wifi7_dp_peer_unregister(struct ath12k_hw *ah, struct ath12k_dp *dp,
				     struct ath12k_dp_peer *dp_peer)
{
	u16 peerid_index;
	struct ath12k_sta *ahsta = NULL;
	struct ieee80211_sta *sta = NULL;
	struct ath12k_dp_hw *dp_hw = &ah->dp_hw;

	sta = ath12k_dp_peer_get_sta(dp_peer);
	if (sta) {
		ahsta = ath12k_sta_to_ahsta(sta);
		/*
		 * ahsta->dp_peer was already cleared in
		 * sta_pre_rcu_remove() before mac80211's synchronize_net().
		 * This rcu_assign_pointer() is a no-op in that case but is
		 * kept as a safety net for paths where sta_pre_rcu_remove()
		 * was not called.
		 */
		rcu_assign_pointer(ahsta->dp_peer, NULL);
	}

	if (dp_peer->peer_id != ATH12K_MLO_PEER_ID_INVALID) {
		if (dp_peer->is_mlo && ahsta)
			ath12k_wifi7_peer_ml_id_free(ah, ahsta);

		peerid_index = ath12k_dp_peer_get_peerid_index(dp, dp_peer->peer_id);
		rcu_assign_pointer(dp_hw->dp_peer_list[peerid_index], NULL);
	}

	ath12k_dp_peer_hash_table_delete(dp_hw, dp_peer);

	/* Remove ath12k_dp_peer from linked list holding peer_list_lock */
	spin_lock_bh(&dp_hw->peer_list_lock);
	list_del(&dp_peer->list);
	spin_unlock_bh(&dp_hw->peer_list_lock);
}

void ath12k_wifi7_dp_peer_reo_cmd_flush(struct ath12k_dp *dp,
					u16 peer_id)
{
	ath12k_dp_rx_peer_reo_cmd_flush(dp, peer_id);
}

void ath12k_wifi7_dp_peer_delete(struct ath12k_dp *dp, struct ath12k_hw *ah, u8 *addr,
				 struct ieee80211_sta *sta, u8 hw_link_id,
				 struct ieee80211_vif *vif)
{
	struct ath12k_dp_peer *dp_peer;
	struct ath12k_dp_rx_tid *rx_tid;
	struct ath12k_dp_hw *dp_hw = &ah->dp_hw;
	bool pre_rcu_remove_done = false;
	int i, num_tids;

	spin_lock_bh(&dp_hw->peer_hash_lock);

	if (sta)
		dp_peer = ath12k_dp_peer_find_by_addr_and_sta(dp_hw, addr, sta);
	else
		dp_peer = ath12k_dp_peer_find_by_addr(dp_hw, addr, vif);

	if (!dp_peer) {
		spin_unlock_bh(&dp_hw->peer_hash_lock);
		ath12k_dbg_level(NULL, ATH12K_DBG_PEER, ATH12K_DBG_L0,
				 "Failed to find peer:%pM", addr);
		return;
	}

	ath12k_wifi7_dp_peer_unregister(ah, dp, dp_peer);

	/*
	 * pre_rcu_remove mutate under wiphy->mtx
	 * since this function is under wiphy lock reading this flag here is safe
	 */
	pre_rcu_remove_done = dp_peer->pre_rcu_remove_done;

	spin_unlock_bh(&dp_hw->peer_hash_lock);

	if (!pre_rcu_remove_done) {
		/*
		 * sta_pre_rcu_remove() was not called (unlikely).
		 * Wait for all RCU readers that may hold a reference to dp_peer
		 * (via dp_peer_list[] or ahsta->dp_peer) before freeing it.
		 */

		synchronize_net();
	}

	num_tids = dp->ab->hal.hal_params->num_tids;
	for (i = 0; i < num_tids; i++) {
		spin_lock_bh(&dp_peer->rx_tid_lock);
		rx_tid = dp_peer->rx_tid[i];
		dp_peer->rx_tid[i] = NULL;
		spin_unlock_bh(&dp_peer->rx_tid_lock);
		if (!rx_tid)
			continue;
		del_timer_sync(&rx_tid->frag_timer);
		ath12k_dp_rx_frags_cleanup(rx_tid, true);
		if (rx_tid->vaddr)
			ath12k_dp_rx_tid_free_desc(dp->ab, rx_tid);
		kfree(rx_tid);
	}
	ath12k_dp_peer_free(dp_peer);
}

void ath12k_wifi7_dp_peer_pre_rcu_remove(struct ieee80211_hw *hw,
					 struct ath12k_sta *ahsta)
{
	struct ath12k_hw *ah = ath12k_hw_to_ah(hw);
	struct ath12k_dp_hw *dp_hw = &ah->dp_hw;
	struct ath12k_dp_peer *dp_peer;
	int i;

	lockdep_assert_wiphy(hw->wiphy);

	/*
	 * ── DP layer: clear dp_peer_list[] and link_peers[] ──
	 */
	dp_peer = ath12k_sta_get_dp_peer_wiphy_locked(hw->wiphy, ahsta);
	if (!dp_peer)
		return;

	if (dp_peer->is_mlo && dp_peer->peer_id < MAX_DP_PEER_LIST_SIZE) {
		rcu_assign_pointer(dp_hw->dp_peer_list[dp_peer->peer_id], NULL);
		ath12k_dbg_level(NULL, ATH12K_DBG_PEER, ATH12K_DBG_L1,
				 "%s: sta=%pM cleared dp_peer_list[%u] mlo_peer_id\n",
				 __func__, dp_peer->addr, dp_peer->peer_id);
	}

	for (i = 0; i < ATH12K_DP_PEER_MAX_MLO_LINKS; i++) {
		struct ath12k_dp_link_peer *link_peer;
		u16 peerid_index;

		link_peer = wiphy_dereference(hw->wiphy, dp_peer->link_peers[i]);
		if (!link_peer)
			continue;

		dp_peer->teardown_link_peers[i] = link_peer;
		rcu_assign_pointer(dp_peer->link_peers[i], NULL);

		if (link_peer->peer_id == ATH12K_MLO_PEER_ID_INVALID)
			continue;

		peerid_index = ath12k_dp_peer_get_peerid_index(link_peer->dp,
							       link_peer->peer_id);

		rcu_assign_pointer(dp_hw->dp_peer_list[peerid_index], NULL);

		ath12k_dbg_level(NULL, ATH12K_DBG_PEER, ATH12K_DBG_L1,
				 "%s: sta=%pM cleared dp_peer_list[%u] hw_link_id=%u peer_id=%u\n",
				 __func__, link_peer->addr, peerid_index, i,
				 link_peer->peer_id);
	}

	rcu_assign_pointer(ahsta->dp_peer, NULL);

	dp_peer->pre_rcu_remove_done = true;

	ath12k_dbg_level(NULL, ATH12K_DBG_PEER, ATH12K_DBG_L1,
			 "%s: dp_peer=%pM done mlo=%d\n",
			 __func__, dp_peer->addr, dp_peer->is_mlo);
}

int ath12k_wifi7_dp_peer_assoc(struct ath12k_dp *dp, struct ath12k_dp_hw *dp_hw,
			       struct ath12k_dp_vif *dp_vif, u8 *addr,
			       struct ath12k_dp_peer_create_params *params)
{
	return 0;
}
