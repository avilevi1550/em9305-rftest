/*
 * Copyright (c) 2026 Avi Levi
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * EM9305 RF test commands. Every command goes through Zephyr's Bluetooth
 * host (bt_hci_cmd_send_sync()), over the HCI driver chosen by
 * zephyr,bt-hci.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <em9305/em9305.h>

LOG_MODULE_REGISTER(em9305, CONFIG_EM9305_LOG_LEVEL);

/* EMSRC Transmitter Test: mode, rf channel, length, payload, phy, tx power. */
#define VS_TX_TEST_PARAMS_LEN 6
/* EMSRC Receiver Test: rf channel, phy, sync word (4 bytes). */
#define VS_RX_TEST_PARAMS_LEN 6

static K_MUTEX_DEFINE(lock);

static struct {
	bool power_applied;

	/* RF state. */
	enum em9305_mode mode;
	uint8_t ch_idx;
	int8_t tx_power;
	uint8_t tx_len_param;
	uint8_t tx_payload;
	uint8_t phy;
	uint8_t rx_phy;
	int rx_expected_len;
	int64_t rx_start_ms;

	/* Counters. */
	uint32_t cmds_sent;
	uint32_t cmds_failed;
	int last_err;
} st = {
	.mode = EM9305_MODE_IDLE,
	.ch_idx = CONFIG_EM9305_DEFAULT_CHANNEL,
	.tx_power = CONFIG_EM9305_TX_POWER_DEFAULT_DBM,
	.tx_len_param = 37,
	.tx_payload = EM9305_PAYLOAD_PRBS9,
	.phy = EM9305_PHY_1M,
	.rx_phy = EM9305_PHY_1M,
	.rx_expected_len = -1,
};

/* ------------------------------------------------------------------------ */
/* Pure helpers                                                             */
/* ------------------------------------------------------------------------ */

int em9305_ch_idx_to_rf_ch(uint8_t ch_idx)
{
	if (ch_idx <= 10) {
		return ch_idx + 1; /* 2404..2424 MHz */
	} else if (ch_idx <= 36) {
		return ch_idx + 2; /* 2428..2478 MHz */
	} else if (ch_idx == 37) {
		return 0; /* 2402 MHz */
	} else if (ch_idx == 38) {
		return 12; /* 2426 MHz */
	} else if (ch_idx == 39) {
		return 39; /* 2480 MHz */
	}

	return -EINVAL;
}

uint16_t em9305_ch_idx_to_mhz(uint8_t ch_idx)
{
	int rf = em9305_ch_idx_to_rf_ch(ch_idx);

	return (rf < 0) ? 0 : (uint16_t)(2402 + 2 * rf);
}

uint32_t em9305_dtm_interval_us(uint8_t len, uint8_t phy)
{
	uint32_t airtime;

	switch (phy) {
	case EM9305_PHY_1M:
		/* preamble 1 + AA 4 + header 2 + payload + CRC 3, 8 us/byte */
		airtime = 80U + 8U * len;
		break;
	case EM9305_PHY_2M:
		/* preamble 2 + AA 4 + header 2 + payload + CRC 3, 4 us/byte */
		airtime = 44U + 4U * len;
		break;
	case EM9305_PHY_CODED_S8:
		/* 80 + 256 + 16 + 24 us, then (header+payload+CRC) at 64 us/byte,
		 * then TERM2 24 us
		 */
		airtime = 720U + 64U * len;
		break;
	case EM9305_PHY_CODED_S2:
		airtime = 462U + 16U * len;
		break;
	default:
		return 0;
	}

	return DIV_ROUND_UP(airtime + 249U, 625U) * 625U;
}

/* ------------------------------------------------------------------------ */
/* HCI, through the Bluetooth host                                          */
/* ------------------------------------------------------------------------ */

static int send_cmd(uint16_t opcode, const uint8_t *params, uint8_t params_len, uint8_t *rsp,
		    size_t rsp_size, size_t *rsp_len)
{
	struct net_buf *buf;
	struct net_buf *rbuf = NULL;
	int ret;

	if (rsp_len != NULL) {
		*rsp_len = 0;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}
	if (params_len > 0) {
		net_buf_add_mem(buf, params, params_len);
	}

	st.cmds_sent++;
	LOG_DBG("cmd 0x%04x (%u bytes)", opcode, params_len);

	ret = bt_hci_cmd_send_sync(opcode, buf, (rsp != NULL) ? &rbuf : NULL);
	if (ret != 0) {
		st.cmds_failed++;
		st.last_err = ret;
		LOG_WRN("cmd 0x%04x failed (%d)", opcode, ret);
		return ret;
	}

	if (rbuf != NULL) {
		size_t n = MIN(rsp_size, (size_t)rbuf->len);

		memcpy(rsp, rbuf->data, n);
		if (rsp_len != NULL) {
			*rsp_len = n;
		}
		net_buf_unref(rbuf);
	}

	return 0;
}

static int cmd_simple(uint16_t opcode, const uint8_t *p, uint8_t len)
{
	return send_cmd(opcode, p, len, NULL, 0, NULL);
}

static int send_vs_tx_power(int8_t dbm)
{
	uint8_t p = (uint8_t)dbm;

	return cmd_simple(EM9305_OP_VS_SET_TX_POWER, &p, 1);
}

/* Bring up the host on first use and apply the stored TX power once. */
static int ensure_ready(void)
{
	int ret;

	if (!bt_is_ready()) {
		ret = bt_enable(NULL);
		if (ret != 0 && ret != -EALREADY) {
			LOG_ERR("bt_enable failed (%d)", ret);
			return ret;
		}
	}

	if (!st.power_applied) {
		ret = send_vs_tx_power(st.tx_power);
		if (ret != 0) {
			return ret;
		}
		st.power_applied = true;
	}

	return 0;
}

/* ------------------------------------------------------------------------ */
/* RF test commands                                                         */
/* ------------------------------------------------------------------------ */

/* Ends the running test. CW and packet TX end with Transmitter Test End
 * (status, packet count); RX ends with Receiver Test End (status, packet
 * count, average RSSI).
 */
static int test_end(uint16_t *packets, int16_t *rssi_x10)
{
	bool rx = (st.mode == EM9305_MODE_RX);
	uint16_t op = rx ? EM9305_OP_VS_RX_TEST_END : EM9305_OP_VS_TX_TEST_END;
	uint8_t rsp[5] = {0};
	size_t len = 0;
	int ret;

	ret = send_cmd(op, NULL, 0, rsp, sizeof(rsp), &len);
	if (ret != 0) {
		return ret;
	}
	if (packets != NULL) {
		*packets = (len >= 3) ? sys_get_le16(&rsp[1]) : 0;
	}
	if (rssi_x10 != NULL) {
		*rssi_x10 = (rx && len >= 5) ? (int16_t)sys_get_le16(&rsp[3]) : 0;
	}

	return 0;
}

static int vs_tx_test(uint8_t mode, uint8_t len, uint8_t payload, uint8_t phy)
{
	uint8_t p[VS_TX_TEST_PARAMS_LEN] = {
		mode,    (uint8_t)em9305_ch_idx_to_rf_ch(st.ch_idx),
		len,     /* packet mode only */
		payload, /* packet mode only */
		phy,     (uint8_t)st.tx_power,
	};

	return cmd_simple(EM9305_OP_VS_TX_TEST, p, sizeof(p));
}

static int do_cw_start(void)
{
	return vs_tx_test(EM9305_VS_TX_MODE_CW, 0, 0, EM9305_PHY_1M);
}

static int do_tx_start(void)
{
	return vs_tx_test(EM9305_VS_TX_MODE_PACKET, st.tx_len_param, st.tx_payload, st.phy);
}

/* Restart CW or packet TX after a channel or power change. */
static int restart_active(void)
{
	int ret;

	if (st.mode != EM9305_MODE_CW && st.mode != EM9305_MODE_TX) {
		return 0;
	}

	ret = test_end(NULL, NULL);
	if (ret != 0) {
		return ret;
	}

	ret = (st.mode == EM9305_MODE_CW) ? do_cw_start() : do_tx_start();
	if (ret != 0) {
		st.mode = EM9305_MODE_IDLE;
	}

	return ret;
}

int em9305_init(void)
{
	int ret;

	k_mutex_lock(&lock, K_FOREVER);
	ret = ensure_ready();
	k_mutex_unlock(&lock);

	return ret;
}

int em9305_reset(void)
{
	int ret;

	k_mutex_lock(&lock, K_FOREVER);

	ret = ensure_ready();
	if (ret != 0) {
		goto out;
	}

	ret = cmd_simple(EM9305_OP_RESET, NULL, 0);
	if (ret == 0) {
		st.mode = EM9305_MODE_IDLE;
		ret = send_vs_tx_power(st.tx_power);
	}

out:
	k_mutex_unlock(&lock);
	return ret;
}

int em9305_set_channel(uint8_t ch_idx)
{
	uint8_t old;
	int ret;

	if (em9305_ch_idx_to_rf_ch(ch_idx) < 0) {
		return -EINVAL;
	}

	k_mutex_lock(&lock, K_FOREVER);

	if (st.mode == EM9305_MODE_RX) {
		ret = -EBUSY;
		goto out;
	}

	old = st.ch_idx;
	st.ch_idx = ch_idx;
	ret = restart_active();
	if (ret != 0) {
		st.ch_idx = old;
	}

out:
	k_mutex_unlock(&lock);
	return ret;
}

int em9305_set_tx_power(int8_t dbm)
{
	int8_t old;
	int ret;

	if (dbm < CONFIG_EM9305_TX_POWER_MIN_DBM || dbm > CONFIG_EM9305_TX_POWER_MAX_DBM) {
		return -EINVAL;
	}

	k_mutex_lock(&lock, K_FOREVER);

	ret = ensure_ready();
	if (ret != 0) {
		goto out;
	}

	ret = send_vs_tx_power(dbm);
	if (ret != 0) {
		goto out;
	}

	old = st.tx_power;
	st.tx_power = dbm;
	ret = restart_active();
	if (ret != 0) {
		st.tx_power = old;
	}

out:
	k_mutex_unlock(&lock);
	return ret;
}

int em9305_cw_start(void)
{
	int ret;

	k_mutex_lock(&lock, K_FOREVER);

	if (st.mode != EM9305_MODE_IDLE) {
		ret = (st.mode == EM9305_MODE_CW) ? -EALREADY : -EBUSY;
		goto out;
	}

	ret = ensure_ready();
	if (ret == 0) {
		ret = do_cw_start();
	}
	if (ret == 0) {
		st.mode = EM9305_MODE_CW;
	}

out:
	k_mutex_unlock(&lock);
	return ret;
}

static int stop_mode(enum em9305_mode mode, uint16_t *packets, int16_t *rssi_x10)
{
	int ret;

	k_mutex_lock(&lock, K_FOREVER);

	if (st.mode != mode) {
		ret = -EALREADY;
		goto out;
	}

	ret = test_end(packets, rssi_x10);
	if (ret == 0) {
		st.mode = EM9305_MODE_IDLE;
	}

out:
	k_mutex_unlock(&lock);
	return ret;
}

int em9305_cw_stop(void)
{
	return stop_mode(EM9305_MODE_CW, NULL, NULL);
}

int em9305_tx_test_start(uint8_t len, uint8_t payload, uint8_t phy)
{
	int ret;

	if (payload > EM9305_PAYLOAD_01010101 || phy < EM9305_PHY_1M || phy > EM9305_PHY_CODED_S2) {
		return -EINVAL;
	}

	k_mutex_lock(&lock, K_FOREVER);

	if (st.mode != EM9305_MODE_IDLE) {
		ret = -EBUSY;
		goto out;
	}

	ret = ensure_ready();
	if (ret != 0) {
		goto out;
	}

	st.tx_len_param = len;
	st.tx_payload = payload;
	st.phy = phy;
	ret = do_tx_start();
	if (ret == 0) {
		st.mode = EM9305_MODE_TX;
	}

out:
	k_mutex_unlock(&lock);
	return ret;
}

int em9305_tx_test_stop(uint16_t *packets)
{
	return stop_mode(EM9305_MODE_TX, packets, NULL);
}

int em9305_rx_test_start(uint8_t phy, int expected_len)
{
	uint8_t p[VS_RX_TEST_PARAMS_LEN];
	int ret;

	if (phy < EM9305_PHY_1M || phy > EM9305_PHY_CODED_S2 || expected_len > 255) {
		return -EINVAL;
	}

	k_mutex_lock(&lock, K_FOREVER);

	if (st.mode != EM9305_MODE_IDLE) {
		ret = -EBUSY;
		goto out;
	}

	ret = ensure_ready();
	if (ret != 0) {
		goto out;
	}

	p[0] = (uint8_t)em9305_ch_idx_to_rf_ch(st.ch_idx);
	p[1] = phy;
	sys_put_le32(EM9305_VS_RX_SYNCWORD, &p[2]);
	ret = cmd_simple(EM9305_OP_VS_RX_TEST, p, sizeof(p));

	if (ret == 0) {
		st.mode = EM9305_MODE_RX;
		st.rx_phy = phy;
		st.rx_expected_len = expected_len;
		st.rx_start_ms = k_uptime_get();
	}

out:
	k_mutex_unlock(&lock);
	return ret;
}

int em9305_rx_test_stop(struct em9305_rx_stats *stats)
{
	uint16_t packets = 0;
	int16_t rssi_x10 = 0;
	int64_t now;
	int ret;

	k_mutex_lock(&lock, K_FOREVER);

	ret = stop_mode(EM9305_MODE_RX, &packets, &rssi_x10);
	if (ret != 0 || stats == NULL) {
		goto out;
	}

	now = k_uptime_get();
	memset(stats, 0, sizeof(*stats));
	stats->packets = packets;
	stats->rssi_dbm_x10 = rssi_x10;
	stats->duration_ms = (uint32_t)(now - st.rx_start_ms);
	stats->ch_idx = st.ch_idx;
	stats->phy = st.rx_phy;

	if (stats->duration_ms > 0) {
		stats->rate_pps = (uint32_t)(((uint64_t)packets * 1000U) / stats->duration_ms);
	}

	if (st.rx_expected_len >= 0) {
		uint32_t interval = em9305_dtm_interval_us((uint8_t)st.rx_expected_len, st.rx_phy);

		stats->expected = (uint32_t)(((uint64_t)stats->duration_ms * 1000U) / interval);
		if (stats->expected > 0) {
			uint32_t got = MIN((uint32_t)packets, stats->expected);

			stats->per_x100 = ((stats->expected - got) * 10000U) / stats->expected;
		}
	}

out:
	k_mutex_unlock(&lock);
	return ret;
}

int em9305_hci_cmd(uint16_t opcode, const uint8_t *params, uint8_t params_len, uint8_t *rsp,
		   size_t rsp_size, size_t *rsp_len)
{
	int ret;

	if (params_len > 0 && params == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&lock, K_FOREVER);

	ret = ensure_ready();
	if (ret == 0) {
		ret = send_cmd(opcode, params, params_len, rsp, rsp_size, rsp_len);
	}

	k_mutex_unlock(&lock);
	return ret;
}

int em9305_mem_read(uint32_t addr, uint8_t len, uint8_t *buf)
{
	uint8_t params[5];
	uint8_t rsp[1 + EM9305_MEM_READ_MAX];
	size_t rsp_len = 0;
	size_t avail;
	int ret;

	if (buf == NULL || len < 1 || len > EM9305_MEM_READ_MAX) {
		return -EINVAL;
	}

	/* params: addr (little-endian), then the number of bytes to read */
	sys_put_le32(addr, &params[0]);
	params[4] = len;

	ret = em9305_hci_cmd(EM9305_OP_VS_MEM_READ, params, sizeof(params), rsp, sizeof(rsp),
			     &rsp_len);
	if (ret != 0) {
		return ret;
	}

	/* rsp[0] is the HCI status; the read data follows at rsp[1..]. */
	avail = (rsp_len >= 1) ? rsp_len - 1 : 0;
	memcpy(buf, &rsp[1], MIN((size_t)len, avail));

	return 0;
}

int em9305_mem_write(uint32_t addr, const uint8_t *data, uint8_t len)
{
	uint8_t params[4 + EM9305_MEM_WRITE_MAX];

	if (data == NULL || len < 1 || len > EM9305_MEM_WRITE_MAX) {
		return -EINVAL;
	}

	/* params: addr (little-endian), then the data bytes to write */
	sys_put_le32(addr, &params[0]);
	memcpy(&params[4], data, len);

	return em9305_hci_cmd(EM9305_OP_VS_MEM_WRITE, params, 4 + len, NULL, 0, NULL);
}

int em9305_xo_read(uint8_t *trim)
{
	uint8_t reg[4];
	uint32_t val;
	int ret;

	if (trim == NULL) {
		return -EINVAL;
	}

	ret = em9305_mem_read(EM9305_XO_TRIM_REG, sizeof(reg), reg);
	if (ret != 0) {
		return ret;
	}

	val = sys_get_le32(reg);
	*trim = (uint8_t)((val >> EM9305_XO_TRIM_SHIFT) & EM9305_XO_TRIM_MASK);

	return 0;
}

int em9305_xo_write(uint8_t trim)
{
	uint8_t reg[4];
	uint32_t val;
	int ret;

	if (trim > EM9305_XO_TRIM_MASK) {
		return -EINVAL;
	}

	/* Read-modify-write: keep every bit but the trim field. */
	ret = em9305_mem_read(EM9305_XO_TRIM_REG, sizeof(reg), reg);
	if (ret != 0) {
		return ret;
	}

	val = sys_get_le32(reg);
	val &= ~((uint32_t)EM9305_XO_TRIM_MASK << EM9305_XO_TRIM_SHIFT);
	val |= (uint32_t)trim << EM9305_XO_TRIM_SHIFT;
	sys_put_le32(val, reg);

	return em9305_mem_write(EM9305_XO_TRIM_REG, reg, sizeof(reg));
}

int em9305_get_status(struct em9305_status *status)
{
	if (status == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&lock, K_FOREVER);
	status->mode = st.mode;
	status->ch_idx = st.ch_idx;
	status->freq_mhz = em9305_ch_idx_to_mhz(st.ch_idx);
	status->tx_power_dbm = st.tx_power;
	status->tx_len = st.tx_len_param;
	status->tx_payload = st.tx_payload;
	status->phy = st.phy;
	status->cmds_sent = st.cmds_sent;
	status->cmds_failed = st.cmds_failed;
	status->last_err = st.last_err;
	k_mutex_unlock(&lock);

	return 0;
}
