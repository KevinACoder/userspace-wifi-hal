/* SPDX-License-Identifier: BSD-3-Clause */
/* The FreeBSD net80211<->HAL bridge: implements lkpi80211_bridge_ops on top
 * of the uwifi generic-netlink tunnel. */
#ifndef UWIFI_GENL_BRIDGE_H
#define UWIFI_GENL_BRIDGE_H

#include <stdint.h>

int uwifi_genl_bridge_register(void);
int uwifi_genl_bridge_start(void);
int uwifi_genl_bridge_poll(int timeout_ms);
void uwifi_genl_bridge_stop(void);

#endif
