/*
 * Copyright (c) 2026 Avi Levi
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Module tests: the RF test commands go through the Bluetooth host and
 * its H:4 driver, over a UART emulator, to the EM9305 emulator.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <em9305/em9305.h>
#include <em9305/em9305_emul.h>

#define VS_POWER   EM9305_OP_VS_SET_TX_POWER
#define VS_TX_TEST EM9305_OP_VS_TX_TEST

static struct em9305_emul_state emul_state(void)
{
	struct em9305_emul_state st;

	em9305_emul_get_state(&st);
	return st;
}

static struct em9305_status drv_status(void)
{
	struct em9305_status st;

	zassert_ok(em9305_get_status(&st));
	return st;
}

static void set_faults(struct em9305_emul_faults f)
{
	em9305_emul_set_faults(&f);
}

/* Shared with test_shell.c: put driver and emulator back to a known state. */
void em9305_test_reset_all(void)
{
	em9305_emul_reset();
	zassert_ok(em9305_reset());
	zassert_ok(em9305_set_channel(19));
	zassert_ok(em9305_set_tx_power(0));
}

static void *setup(void)
{
	zassert_ok(em9305_init());
	return NULL;
}

static void before(void *f)
{
	ARG_UNUSED(f);
	em9305_test_reset_all();
}

static void after(void *f)
{
	ARG_UNUSED(f);
	em9305_emul_reset();
}

ZTEST(em9305_driver, test_host_up)
{
	/* The host came up through the emulator, and init is idempotent. */
	zassert_true(bt_is_ready());
	zassert_ok(em9305_init());
}

ZTEST(em9305_driver, test_init_state)
{
	struct em9305_status st = drv_status();

	zassert_equal(st.mode, EM9305_MODE_IDLE);
	zassert_equal(st.ch_idx, 19);
	zassert_equal(st.freq_mhz, 2444);
	zassert_equal(st.tx_power_dbm, 0);
	zassert_equal(em9305_get_status(NULL), -EINVAL);
}

ZTEST(em9305_driver, test_reset)
{
	uint32_t resets = emul_state().resets;

	zassert_ok(em9305_reset());
	zassert_equal(emul_state().resets, resets + 1);

	/* Reset re-applies the stored TX power. */
	zassert_equal(emul_state().last_opcode, VS_POWER);
}

ZTEST(em9305_driver, test_cw_on_off)
{
	struct em9305_emul_state es;

	zassert_ok(em9305_set_channel(37));
	zassert_ok(em9305_set_tx_power(4));

	zassert_ok(em9305_cw_start());
	es = emul_state();
	zassert_equal(es.mode, EM9305_EMUL_CW);
	zassert_equal(es.last_opcode, VS_TX_TEST);
	zassert_equal(es.last_params_len, 6);
	zassert_mem_equal(es.last_params, ((uint8_t[]){EM9305_VS_TX_MODE_CW, 0, 0, 0, 1, 4}), 6);
	zassert_equal(drv_status().mode, EM9305_MODE_CW);

	zassert_equal(em9305_cw_start(), -EALREADY);
	zassert_equal(em9305_tx_test_start(37, 0, 1), -EBUSY);
	zassert_equal(em9305_rx_test_start(1, -1), -EBUSY);
	zassert_equal(em9305_tx_test_stop(NULL), -EALREADY);

	zassert_ok(em9305_cw_stop());
	zassert_equal(emul_state().mode, EM9305_EMUL_IDLE);
	zassert_equal(emul_state().last_opcode, EM9305_OP_VS_TX_TEST_END);
	zassert_equal(em9305_cw_stop(), -EALREADY);
}

ZTEST(em9305_driver, test_freq_restarts_cw)
{
	zassert_ok(em9305_cw_start());
	zassert_ok(em9305_set_channel(39));
	zassert_equal(emul_state().mode, EM9305_EMUL_CW);
	zassert_equal(emul_state().rf_ch, 39);
	zassert_equal(drv_status().freq_mhz, 2480);

	zassert_ok(em9305_set_channel(0));
	zassert_equal(emul_state().rf_ch, 1);
	zassert_ok(em9305_cw_stop());
}

ZTEST(em9305_driver, test_freq_invalid_and_busy)
{
	zassert_equal(em9305_set_channel(40), -EINVAL);
	zassert_equal(drv_status().ch_idx, 19);

	zassert_ok(em9305_rx_test_start(1, -1));
	zassert_equal(em9305_set_channel(5), -EBUSY);
	zassert_ok(em9305_rx_test_stop(NULL));
}

ZTEST(em9305_driver, test_freq_idle_sends_nothing)
{
	uint32_t cmds = emul_state().cmds;

	zassert_ok(em9305_set_channel(12));
	zassert_equal(emul_state().cmds, cmds);
	zassert_equal(drv_status().freq_mhz, 2430);
}

ZTEST(em9305_driver, test_power_range)
{
	zassert_equal(em9305_set_tx_power(CONFIG_EM9305_TX_POWER_MAX_DBM + 1), -EINVAL);
	zassert_equal(em9305_set_tx_power(CONFIG_EM9305_TX_POWER_MIN_DBM - 1), -EINVAL);
	zassert_ok(em9305_set_tx_power(CONFIG_EM9305_TX_POWER_MAX_DBM));
	zassert_equal(drv_status().tx_power_dbm, CONFIG_EM9305_TX_POWER_MAX_DBM);
	zassert_ok(em9305_set_tx_power(-7));
	zassert_equal(drv_status().tx_power_dbm, -7);

	zassert_equal(emul_state().last_opcode, VS_POWER);
	zassert_equal(emul_state().tx_power, -7);
}

ZTEST(em9305_driver, test_power_vs_failure_keeps_old)
{
	set_faults((struct em9305_emul_faults){.fail_opcode = VS_POWER, .fail_status = 0x12});
	zassert_equal(em9305_set_tx_power(3), -EINVAL);
	zassert_equal(drv_status().tx_power_dbm, 0);
	zassert_equal(drv_status().last_err, -EINVAL);
}

ZTEST(em9305_driver, test_power_restarts_tx)
{
	struct em9305_emul_state es;

	zassert_ok(em9305_tx_test_start(100, EM9305_PAYLOAD_10101010, EM9305_PHY_1M));
	zassert_ok(em9305_set_tx_power(6));
	es = emul_state();
	zassert_equal(es.mode, EM9305_EMUL_TX);
	zassert_equal(es.tx_len, 100);
	zassert_equal(es.tx_payload, EM9305_PAYLOAD_10101010);

	zassert_equal(es.tx_power, 6);
	zassert_ok(em9305_tx_test_stop(NULL));
}

ZTEST(em9305_driver, test_restart_end_fails)
{
	zassert_ok(em9305_tx_test_start(37, 0, 1));
	set_faults((struct em9305_emul_faults){.fail_opcode = EM9305_OP_VS_TX_TEST_END,
					       .fail_status = 0x0C});
	zassert_equal(em9305_set_channel(3), -EACCES);
	zassert_equal(drv_status().ch_idx, 19, "channel must not change");
	zassert_equal(drv_status().mode, EM9305_MODE_TX, "test still runs");

	set_faults((struct em9305_emul_faults){0});
	zassert_ok(em9305_tx_test_stop(NULL));
}

ZTEST(em9305_driver, test_restart_start_fails)
{
	zassert_ok(em9305_tx_test_start(37, 0, 1));
	set_faults((struct em9305_emul_faults){.fail_opcode = VS_TX_TEST, .fail_status = 0x12});
	zassert_equal(em9305_set_tx_power(2), -EINVAL);
	zassert_equal(drv_status().tx_power_dbm, 0);
	zassert_equal(drv_status().mode, EM9305_MODE_IDLE, "test ended and did not restart");
	zassert_equal(emul_state().mode, EM9305_EMUL_IDLE);
}

ZTEST(em9305_driver, test_tx_start_stop)
{
	struct em9305_emul_state es;

	zassert_ok(em9305_set_channel(38));
	zassert_ok(em9305_set_tx_power(-3));
	zassert_ok(em9305_tx_test_start(255, EM9305_PAYLOAD_PRBS9, EM9305_PHY_1M));
	es = emul_state();
	zassert_equal(es.mode, EM9305_EMUL_TX);
	zassert_equal(es.rf_ch, 12);
	zassert_equal(es.tx_len, 255);

	zassert_equal(es.last_opcode, VS_TX_TEST);
	zassert_equal(es.last_params_len, 6);
	zassert_mem_equal(es.last_params,
			  ((uint8_t[]){EM9305_VS_TX_MODE_PACKET, 12, 255, 0, 1, 0xFD}), 6);

	zassert_equal(em9305_cw_start(), -EBUSY);
	zassert_equal(em9305_tx_test_start(37, 0, 1), -EBUSY);
	zassert_ok(em9305_tx_test_stop(NULL));
	zassert_equal(emul_state().mode, EM9305_EMUL_IDLE);
	zassert_equal(em9305_tx_test_stop(NULL), -EALREADY);
}

ZTEST(em9305_driver, test_tx_phy_2m)
{
	struct em9305_emul_state es;

	zassert_ok(em9305_tx_test_start(20, EM9305_PAYLOAD_ALL_ONES, EM9305_PHY_2M));
	es = emul_state();
	zassert_equal(es.phy, EM9305_PHY_2M);
	zassert_equal(es.last_opcode, VS_TX_TEST);
	zassert_mem_equal(es.last_params, ((uint8_t[]){EM9305_VS_TX_MODE_PACKET, 21, 20, 4, 2, 0}),
			  6);
	zassert_ok(em9305_tx_test_stop(NULL));
	zassert_equal(emul_state().last_opcode, EM9305_OP_VS_TX_TEST_END);
}

ZTEST(em9305_driver, test_tx_stop_packet_count)
{
	uint16_t packets = 1;

	/* 37 byte packets on 1M: one every 625 us, 1600 in a second. */
	zassert_ok(em9305_tx_test_start(37, EM9305_PAYLOAD_PRBS9, EM9305_PHY_1M));
	k_msleep(1000);
	zassert_ok(em9305_tx_test_stop(&packets));
	zassert_within(packets, 1600, 4);

	em9305_emul_set_tx_packets(0xABCD);
	zassert_ok(em9305_tx_test_start(37, EM9305_PAYLOAD_PRBS9, EM9305_PHY_1M));
	zassert_ok(em9305_tx_test_stop(&packets));
	zassert_equal(packets, 0xABCD);
	zassert_equal(em9305_tx_test_stop(&packets), -EALREADY);
}

ZTEST(em9305_driver, test_tx_phy_coded_s2)
{
	zassert_ok(em9305_tx_test_start(10, EM9305_PAYLOAD_PRBS15, EM9305_PHY_CODED_S2));
	zassert_mem_equal(emul_state().last_params,
			  ((uint8_t[]){EM9305_VS_TX_MODE_PACKET, 21, 10, 3, 4, 0}), 6);
	zassert_ok(em9305_tx_test_stop(NULL));
}

ZTEST(em9305_driver, test_tx_invalid_args)
{
	zassert_equal(em9305_tx_test_start(37, 8, 1), -EINVAL);
	zassert_equal(em9305_tx_test_start(37, 0, 0), -EINVAL);
	zassert_equal(em9305_tx_test_start(37, 0, 5), -EINVAL);
}

ZTEST(em9305_driver, test_tx_controller_error)
{
	set_faults((struct em9305_emul_faults){.fail_opcode = VS_TX_TEST, .fail_status = 0x12});
	zassert_equal(em9305_tx_test_start(37, 0, 1), -EINVAL);
	zassert_equal(drv_status().last_err, -EINVAL);
	zassert_equal(drv_status().mode, EM9305_MODE_IDLE);
}

ZTEST(em9305_driver, test_rx_stats_with_per)
{
	struct em9305_rx_stats s;

	zassert_ok(em9305_set_channel(0));
	zassert_ok(em9305_rx_test_start(EM9305_PHY_1M, 37));
	zassert_equal(emul_state().mode, EM9305_EMUL_RX);
	zassert_equal(emul_state().last_opcode, EM9305_OP_VS_RX_TEST);
	zassert_equal(emul_state().last_params_len, 6);
	zassert_mem_equal(emul_state().last_params, ((uint8_t[]){1, 1, 0x29, 0x41, 0x76, 0x71}), 6);
	zassert_equal(emul_state().syncword, EM9305_VS_RX_SYNCWORD);
	zassert_equal(emul_state().rf_ch, 1);

	em9305_emul_set_rx_packets(1000);
	k_msleep(1000);
	zassert_ok(em9305_rx_test_stop(&s));

	zassert_equal(emul_state().last_opcode, EM9305_OP_VS_RX_TEST_END);
	zassert_equal(s.packets, 1000);
	zassert_equal(s.rssi_dbm_x10, EM9305_EMUL_RX_RSSI_DEFAULT);
	zassert_within(s.duration_ms, 1000, 2);
	/* 37 byte packets on 1M: one every 625 us, 1600 in a second */
	zassert_within(s.expected, 1600, 4);
	zassert_within(s.per_x100, 3750, 10);
	zassert_within(s.rate_pps, 1000, 3);
	zassert_equal(s.ch_idx, 0);
	zassert_equal(s.phy, EM9305_PHY_1M);
	zassert_equal(drv_status().mode, EM9305_MODE_IDLE);
}

ZTEST(em9305_driver, test_rx_perfect_link)
{
	struct em9305_rx_stats s;

	/* Packet count from elapsed time: one per 625 us, so PER is 0. */
	zassert_ok(em9305_rx_test_start(EM9305_PHY_1M, 37));
	k_msleep(500);
	zassert_ok(em9305_rx_test_stop(&s));
	zassert_within(s.packets, 800, 2);
	zassert_true(s.per_x100 <= 25);
}

ZTEST(em9305_driver, test_rx_more_than_expected)
{
	struct em9305_rx_stats s;

	zassert_ok(em9305_rx_test_start(EM9305_PHY_1M, 255));
	em9305_emul_set_rx_packets(5000);
	k_msleep(100);
	zassert_ok(em9305_rx_test_stop(&s));
	zassert_equal(s.expected, 40);
	zassert_equal(s.per_x100, 0, "PER is clamped at 0");
}

ZTEST(em9305_driver, test_rx_no_expected_len)
{
	struct em9305_rx_stats s;

	zassert_ok(em9305_rx_test_start(EM9305_PHY_2M, -1));
	zassert_mem_equal(emul_state().last_params, ((uint8_t[]){21, 2, 0x29, 0x41, 0x76, 0x71}),
			  6);
	em9305_emul_set_rx_packets(42);
	em9305_emul_set_rx_rssi(-725);
	k_msleep(10);
	zassert_ok(em9305_rx_test_stop(&s));
	zassert_equal(s.packets, 42);
	zassert_equal(s.rssi_dbm_x10, -725);
	zassert_equal(s.expected, 0);
	zassert_equal(s.per_x100, 0);
	zassert_equal(s.phy, EM9305_PHY_2M);

	/* Regression: an RX test must not change the packet TX PHY. */
	zassert_equal(drv_status().phy, EM9305_PHY_1M);
}

ZTEST(em9305_driver, test_rx_coded_s2)
{
	struct em9305_rx_stats s;

	zassert_ok(em9305_rx_test_start(EM9305_PHY_CODED_S2, 0));
	zassert_equal(emul_state().phy, EM9305_PHY_CODED_S2);
	em9305_emul_set_rx_packets(0);
	k_msleep(1000);
	zassert_ok(em9305_rx_test_stop(&s));
	/* S2 with 0 byte payload: 1250 us interval */
	zassert_within(s.expected, 800, 2);
	zassert_equal(s.phy, EM9305_PHY_CODED_S2);
}

ZTEST(em9305_driver, test_rx_coded_s8)
{
	struct em9305_rx_stats s;

	zassert_ok(em9305_rx_test_start(EM9305_PHY_CODED_S8, 0));
	em9305_emul_set_rx_packets(0);
	k_msleep(1000);
	zassert_ok(em9305_rx_test_stop(&s));
	/* S8 with 0 byte payload: 1250 us interval */
	zassert_within(s.expected, 800, 2);
	zassert_equal(s.per_x100, 10000);
}

ZTEST(em9305_driver, test_rx_zero_duration)
{
	struct em9305_rx_stats s;

	zassert_ok(em9305_rx_test_start(EM9305_PHY_1M, 37));
	em9305_emul_set_rx_packets(3);
	zassert_ok(em9305_rx_test_stop(&s));
	zassert_equal(s.duration_ms, 0);
	zassert_equal(s.rate_pps, 0);
	zassert_equal(s.expected, 0);
}

ZTEST(em9305_driver, test_rx_invalid_and_idle)
{
	struct em9305_rx_stats s;

	zassert_equal(em9305_rx_test_start(0, -1), -EINVAL);
	zassert_equal(em9305_rx_test_start(5, -1), -EINVAL);
	zassert_equal(em9305_rx_test_start(1, 256), -EINVAL);
	zassert_equal(em9305_rx_test_stop(&s), -EALREADY);

	zassert_ok(em9305_rx_test_start(1, -1));
	zassert_equal(em9305_rx_test_start(1, -1), -EBUSY);
	zassert_ok(em9305_rx_test_stop(&s));
}

ZTEST(em9305_driver, test_raw_hci)
{
	const uint8_t params[] = {0x01, 0x02};
	uint32_t failed = drv_status().cmds_failed;
	uint8_t rsp[5];
	size_t len = 99;

	/* Unknown command: the host maps status 0x01 to -EIO. */
	zassert_equal(em9305_hci_cmd(0xFCFF, params, 2, rsp, sizeof(rsp), &len), -EIO);
	zassert_equal(len, 0);
	zassert_equal(emul_state().last_opcode, 0xFCFF);
	zassert_mem_equal(emul_state().last_params, params, 2);
	zassert_equal(drv_status().cmds_failed, failed + 1);
	zassert_equal(drv_status().last_err, -EIO);

	/* Return parameters, status first. */
	zassert_ok(em9305_rx_test_start(1, -1));
	em9305_emul_set_rx_packets(0x1234);
	zassert_ok(em9305_hci_cmd(EM9305_OP_VS_RX_TEST_END, NULL, 0, rsp, sizeof(rsp), &len));
	zassert_equal(len, 5);
	/* status, packets 0x1234, RSSI -600 (0xFDA8), little endian */
	zassert_mem_equal(rsp, ((uint8_t[]){0x00, 0x34, 0x12, 0xA8, 0xFD}), 5);

	/* They are cut to the buffer size. */
	zassert_ok(em9305_hci_cmd(EM9305_OP_VS_SET_TX_POWER, (uint8_t[]){0}, 1, rsp, 1, &len));
	zassert_equal(len, 1);

	/* No response buffer. */
	len = 99;
	zassert_ok(em9305_hci_cmd(EM9305_OP_RESET, NULL, 0, NULL, 0, &len));
	zassert_equal(len, 0);
	zassert_ok(em9305_hci_cmd(EM9305_OP_RESET, NULL, 0, NULL, 0, NULL));
	zassert_ok(em9305_hci_cmd(EM9305_OP_RESET, NULL, 0, rsp, sizeof(rsp), NULL));

	zassert_equal(em9305_hci_cmd(EM9305_OP_RESET, NULL, 1, NULL, 0, NULL), -EINVAL);

	/* Resync the module state: the raw Test End bypassed it. */
	zassert_ok(em9305_reset());
}

ZTEST(em9305_driver, test_mem)
{
	uint8_t seed[8] = {1, 2, 3, 4, 5, 6, 7, 8};
	uint8_t buf[8];

	em9305_emul_set_mem(0x20, seed, 8);

	zassert_ok(em9305_mem_read(0x20, 8, buf));
	zassert_mem_equal(buf, seed, 8);

	uint8_t w[3] = {0xaa, 0xbb, 0xcc};

	zassert_ok(em9305_mem_write(0x40, w, 3));
	uint8_t rb[3];

	em9305_emul_get_mem(0x40, rb, 3);
	zassert_mem_equal(rb, w, 3);

	zassert_equal(em9305_mem_read(0, 0, buf), -EINVAL);
	zassert_equal(em9305_mem_read(0, 65, buf), -EINVAL);
}

ZTEST(em9305_driver, test_xo)
{
	uint8_t trim;

	/* Seed the register with a trim of 0x2A and some surrounding bits. */
	em9305_emul_set_xo_reg(0xABCD0000 | (0x2A << EM9305_XO_TRIM_SHIFT));

	zassert_ok(em9305_xo_read(&trim));
	zassert_equal(trim, 0x2A);

	/* Write a new trim; only the field changes. */
	zassert_ok(em9305_xo_write(0x15));
	zassert_equal(em9305_emul_get_xo_reg(), 0xABCD0000u | (0x15u << EM9305_XO_TRIM_SHIFT));

	zassert_ok(em9305_xo_read(&trim));
	zassert_equal(trim, 0x15);

	/* Out of range. */
	zassert_equal(em9305_xo_write(EM9305_XO_TRIM_MASK + 1), -EINVAL);
}

ZTEST_SUITE(em9305_driver, NULL, setup, before, after, NULL);
