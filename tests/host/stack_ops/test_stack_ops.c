/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Contract vectors for the HAL <-> stack seam.
 *
 * This test is deliberately adapter-free: it defines one fake stack adapter
 * and one fake HAL, drives the calls in both directions, and asserts the
 * contract the Linux hwsim and FreeBSD if_uwifi adapters must both honour.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <uwifi/stack.h>

#define TEST_FRAME_LEN 26

struct fake_hal {
	unsigned int	tx_status_calls;
	unsigned int	rx_frame_calls;
	unsigned int	set_channel_calls;
	uint64_t	last_cookie;
	int		last_acked;
	uint8_t		last_retries;
	uint16_t	last_freq;
	uint8_t		last_width;
	uint8_t		rx_frame[TEST_FRAME_LEN];
	size_t		rx_len;
	struct uwifi_rx_info rx_info;
};

struct fake_adapter {
	struct fake_hal	hal;
	unsigned int	tx_frame_calls;
	unsigned int	scan_hint_calls;
	unsigned int	set_rx_filter_calls;
	uint8_t		last_tx_frame[TEST_FRAME_LEN];
	size_t		last_tx_len;
	struct uwifi_tx_info last_tx_info;
	enum uwifi_scan_event last_scan_event;
	uint16_t	last_scan_freq;
	uint32_t	last_rx_filter;
};

static int
fake_hal_rx_frame(void *ctx, const uint8_t *mpdu, size_t len,
    const struct uwifi_rx_info *info)
{
	struct fake_hal *h = ctx;

	h->rx_frame_calls++;
	h->rx_len = len;
	memcpy(h->rx_frame, mpdu, len < sizeof(h->rx_frame) ? len :
	    sizeof(h->rx_frame));
	if (info != NULL)
		h->rx_info = *info;
	return UWIFI_OK;
}

static int
fake_hal_set_channel(void *ctx, uint16_t freq, uint8_t width)
{
	struct fake_hal *h = ctx;

	h->set_channel_calls++;
	h->last_freq = freq;
	h->last_width = width;
	return UWIFI_OK;
}

static int
fake_hal_tx_status(void *ctx, uint64_t cookie, int acked, uint8_t retries)
{
	struct fake_hal *h = ctx;

	h->tx_status_calls++;
	h->last_cookie = cookie;
	h->last_acked = acked;
	h->last_retries = retries;
	return UWIFI_OK;
}

static int
fake_adapter_tx_frame(void *ctx, const uint8_t *mpdu, size_t len,
    const struct uwifi_tx_info *info, uint64_t *cookie)
{
	struct fake_adapter *a = ctx;
	struct uwifi_hal_ops const *hal;

	a->tx_frame_calls++;
	a->last_tx_len = len;
	memcpy(a->last_tx_frame, mpdu, len < sizeof(a->last_tx_frame) ? len :
	    sizeof(a->last_tx_frame));
	if (info != NULL)
		a->last_tx_info = *info;
	if (cookie != NULL)
		*cookie = 0x5a5a0001u;

	/* The adapter reports the hardware result back through the HAL side. */
	hal = &(struct uwifi_hal_ops){
		.rx_frame = fake_hal_rx_frame,
		.set_channel = fake_hal_set_channel,
		.tx_status = fake_hal_tx_status,
		.ctx = &a->hal,
	};
	return hal->tx_status(&a->hal, *cookie, 1, 0);
}

static int
fake_adapter_scan_hint(void *ctx, enum uwifi_scan_event event, uint16_t freq)
{
	struct fake_adapter *a = ctx;

	a->scan_hint_calls++;
	a->last_scan_event = event;
	a->last_scan_freq = freq;
	return UWIFI_OK;
}

static int
fake_adapter_set_rx_filter(void *ctx, uint32_t filter)
{
	struct fake_adapter *a = ctx;

	a->set_rx_filter_calls++;
	a->last_rx_filter = filter;
	return UWIFI_OK;
}

int
main(void)
{
	struct fake_adapter a;
	struct uwifi_stack stack;
	static const uint8_t mpdu[TEST_FRAME_LEN] = {
		0x08, 0x01, 0x00, 0x00,		/* data, to DS */
		0x02, 0x11, 0x22, 0x33, 0x44, 0x55,
		0x02, 0x00, 0x00, 0x00, 0x00, 0x01,
		0x02, 0x00, 0x00, 0x00, 0x00, 0x02,
		0x00, 0x00,
		0xde, 0xad,
	};
	static const uint8_t rx_mpdu[TEST_FRAME_LEN] = {
		0x80, 0x00, 0x00, 0x00,		/* beacon */
		0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
		0x02, 0x11, 0x22, 0x33, 0x44, 0x55,
		0x02, 0x11, 0x22, 0x33, 0x44, 0x55,
		0x00, 0x00,
		0xbe, 0xef,
	};
	struct uwifi_tx_info tx = {
		.freq = 2432,
		.rate = 0,
		.flags = UWIFI_TX_F_MGMT,
	};
	struct uwifi_rx_info rx = {
		.freq = 2432,
		.rssi = -42,
		.nf = -95,
		.flags = UWIFI_RX_F_FCS_OK,
	};
	struct uwifi_hal_ops hal;
	struct uwifi_stack_ops adapter_ops;
	uint64_t cookie = 0;

	memset(&a, 0, sizeof(a));
	hal = (struct uwifi_hal_ops){
		.rx_frame = fake_hal_rx_frame,
		.set_channel = fake_hal_set_channel,
		.tx_status = fake_hal_tx_status,
		.ctx = &a.hal,
	};
	adapter_ops = (struct uwifi_stack_ops){
		.tx_frame = fake_adapter_tx_frame,
		.scan_hint = fake_adapter_scan_hint,
		.set_rx_filter = fake_adapter_set_rx_filter,
		.ctx = &a,
	};
	stack = (struct uwifi_stack){
		.ops = &adapter_ops,
		.hal = &hal,
		.hal_ctx = &a.hal,
	};

	/* HAL -> stack: transmit one management frame. */
	assert(stack.ops->tx_frame(stack.ops->ctx, mpdu, sizeof(mpdu), &tx,
	    &cookie) == UWIFI_OK);
	assert(a.tx_frame_calls == 1);
	assert(a.last_tx_len == sizeof(mpdu));
	assert(memcmp(a.last_tx_frame, mpdu, sizeof(mpdu)) == 0);
	assert(a.last_tx_info.freq == 2432);
	assert(a.last_tx_info.flags == UWIFI_TX_F_MGMT);

	/* The adapter must have reported status through the HAL side. */
	assert(a.hal.tx_status_calls == 1);
	assert(a.hal.last_cookie == cookie);
	assert(a.hal.last_acked == 1);
	assert(a.hal.last_retries == 0);

	/* HAL -> stack: scan hints carry the channel visit. */
	assert(stack.ops->scan_hint(stack.ops->ctx, UWIFI_SCAN_START, 2432) ==
	    UWIFI_OK);
	assert(stack.ops->scan_hint(stack.ops->ctx, UWIFI_SCAN_CURCHAN, 2432) ==
	    UWIFI_OK);
	assert(stack.ops->scan_hint(stack.ops->ctx, UWIFI_SCAN_END, 2432) ==
	    UWIFI_OK);
	assert(a.scan_hint_calls == 3);
	assert(a.last_scan_event == UWIFI_SCAN_END);
	assert(a.last_scan_freq == 2432);

	/* HAL -> stack: RX filter programming. */
	assert(stack.ops->set_rx_filter(stack.ops->ctx, 0x1u) == UWIFI_OK);
	assert(a.set_rx_filter_calls == 1);
	assert(a.last_rx_filter == 0x1u);

	/* stack -> HAL: received frame and channel change. */
	assert(stack.hal->rx_frame(stack.hal->ctx, rx_mpdu, sizeof(rx_mpdu),
	    &rx) == UWIFI_OK);
	assert(a.hal.rx_frame_calls == 1);
	assert(a.hal.rx_len == sizeof(rx_mpdu));
	assert(memcmp(a.hal.rx_frame, rx_mpdu, sizeof(rx_mpdu)) == 0);
	assert(a.hal.rx_info.rssi == -42);

	assert(stack.hal->set_channel(stack.hal->ctx, 5180, 1) == UWIFI_OK);
	assert(a.hal.set_channel_calls == 1);
	assert(a.hal.last_freq == 5180);
	assert(a.hal.last_width == 1);

	printf("stack_ops: all contract vectors passed\n");
	return 0;
}
