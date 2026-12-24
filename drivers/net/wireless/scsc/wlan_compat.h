/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Forced include for the SCSC wlan driver: names the 4.4-era code uses that
 * mainline renamed. Anything whose semantics changed is fixed at the call site.
 */
#pragma once

#include <linux/netdevice.h>
#include <linux/timer.h>
#include <net/cfg80211.h>

#define ieee80211_band		nl80211_band
#define IEEE80211_BAND_2GHZ	NL80211_BAND_2GHZ
#define IEEE80211_BAND_5GHZ	NL80211_BAND_5GHZ
#define IEEE80211_NUM_BANDS	NUM_NL80211_BANDS

#define del_timer_sync		timer_delete_sync
#define del_timer		timer_delete
#define netif_rx_ni		netif_rx

/* cfg80211_scan_done() takes struct cfg80211_scan_info since 4.8 */
static inline void slsi_cfg80211_scan_done(struct cfg80211_scan_request *req, bool aborted)
{
	struct cfg80211_scan_info info = { .aborted = aborted };

	cfg80211_scan_done(req, &info);
}
