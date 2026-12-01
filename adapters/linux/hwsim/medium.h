/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Linux mac80211_hwsim medium for the userspace RTL8821CU HAL.
 *
 * Development-only: this file is part of adapters/linux/hwsim and is never
 * linked into a product binary.  It makes the HAL look like a mac80211_hwsim
 * radio to the kernel: the kernel mac80211 stack owns scan/association/
 * keys/TCP/IP on the resulting wlanX, while every 802.11 frame crosses this
 * medium to the real chip.
 */
#ifndef UWIFI_HWSIM_MEDIUM_H
#define UWIFI_HWSIM_MEDIUM_H

#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct ieee80211_hw;
struct ieee80211_vif;
struct ieee80211_rx_status;
struct sk_buff;

struct uwifi_hwsim;

/* Opens the MAC80211_HWSIM generic-netlink family.  NULL with a message in
 * err when the kernel has no mac80211_hwsim (the family is absent). */
struct uwifi_hwsim *uwifi_hwsim_open(const char *name, char *err,
    size_t errlen);

/* From the 802.11 substitute's attach(): remember hw/mac.  The radio itself
 * is created later, once the HAL has finished probing and the efuse MAC is
 * known. */
int uwifi_hwsim_attach(struct uwifi_hwsim *m, struct ieee80211_hw *hw,
    const uint8_t mac[6]);

/* Creates the hwsim radio with `mac` and registers this process as its
 * medium.  Must be called after the HAL driver reported ready. */
int uwifi_hwsim_start(struct uwifi_hwsim *m, struct ieee80211_hw *hw,
    const uint8_t mac[6]);

/* Runs the medium until *stop is set.  When *stats is set the loop emits one
 * `uwifi-stats:` line and clears the flag. */
int uwifi_hwsim_run(struct uwifi_hwsim *m, volatile sig_atomic_t *stop,
    volatile sig_atomic_t *stats);

void uwifi_hwsim_close(struct uwifi_hwsim *m);

/* One line of medium/driver/linuxkpi counters, for the diagnostic harness
 * (SIGUSR1).  Reads the medium's own pending table and the linuxkpi counters
 * the driver keeps; the caller must have flushed the line after printing. */
void uwifi_hwsim_stats(struct uwifi_hwsim *m, FILE *out);

/* From the 802.11 substitute's bridge ops. */
void uwifi_hwsim_rx(struct uwifi_hwsim *m, struct ieee80211_rx_status *rs,
    struct sk_buff *skb);
void uwifi_hwsim_tx_complete(struct uwifi_hwsim *m, struct sk_buff *skb);

#endif /* UWIFI_HWSIM_MEDIUM_H */
