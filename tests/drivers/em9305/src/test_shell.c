/*
 * Copyright (c) 2026 Avi Levi
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shell command tests on the dummy shell backend.
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <em9305/em9305.h>
#include <em9305/em9305_emul.h>

void em9305_test_reset_all(void);

static const struct shell *sh;

/* Run a command; return its result and leave its output in out. */
static const char *out;

static int run(const char *cmd)
{
	size_t len;
	int ret;

	shell_backend_dummy_clear_output(sh);
	ret = shell_execute_cmd(sh, cmd);
	out = shell_backend_dummy_get_output(sh, &len);
	return ret;
}

#define assert_out(s) zassert_not_null(strstr(out, s), "missing \"%s\" in:\n%s", s, out)

static void *setup(void)
{
	sh = shell_backend_dummy_get_ptr();
	zassert_true(WAIT_FOR(shell_ready(sh), 1000000, k_msleep(1)), "shell not ready");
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

ZTEST(em9305_shell, test_status)
{
	zassert_ok(run("em9305 status"));
	assert_out("mode:        idle");
	assert_out("channel:     19 (2444 MHz)");
	assert_out("tx power:    0 dBm");
	assert_out("tx packet:   len");
	assert_out("hci:         ");
}

ZTEST(em9305_shell, test_reset)
{
	zassert_ok(run("em9305 reset"));
	assert_out("EM9305 reset");

	em9305_emul_set_faults(
		&(struct em9305_emul_faults){.fail_opcode = EM9305_OP_RESET, .fail_status = 0x1F});
	zassert_equal(run("em9305 reset"), -EIO);
	assert_out("reset: controller returned an error");
}

ZTEST(em9305_shell, test_freq)
{
	zassert_ok(run("em9305 freq 37"));
	assert_out("channel 37 (2402 MHz)");
	zassert_ok(run("em9305 freq 0x27"));
	assert_out("channel 39 (2480 MHz)");

	zassert_not_equal(run("em9305 freq 40"), 0);
	assert_out("channel index must be 0..39");
	zassert_not_equal(run("em9305 freq abc"), 0);
	assert_out("channel index must be 0..39");
	zassert_not_equal(run("em9305 freq"), 0);
}

ZTEST(em9305_shell, test_power)
{
	zassert_ok(run("em9305 power -5"));
	assert_out("tx power -5 dBm");
	zassert_ok(run("em9305 status"));
	assert_out("tx power:    -5 dBm");

	zassert_not_equal(run("em9305 power 50"), 0);
	assert_out("tx power (dBm) must be");
}

ZTEST(em9305_shell, test_cw)
{
	zassert_ok(run("em9305 freq 10"));
	zassert_ok(run("em9305 cw on"));
	assert_out("CW on: channel 10 (2424 MHz), 0 dBm");
	zassert_ok(run("em9305 status"));
	assert_out("mode:        cw");

	zassert_equal(run("em9305 cw on"), -EALREADY);
	assert_out("not in that state");

	zassert_ok(run("em9305 freq 20"));
	struct em9305_emul_state es;

	em9305_emul_get_state(&es);
	zassert_equal(es.mode, EM9305_EMUL_CW);
	zassert_equal(es.rf_ch, 22);

	zassert_ok(run("em9305 cw off"));
	assert_out("CW off");
	zassert_equal(run("em9305 cw off"), -EALREADY);
}

ZTEST(em9305_shell, test_tx)
{
	zassert_ok(run("em9305 tx start 64"));
	assert_out("TX on: channel 19 (2444 MHz), len 64, payload 0, phy 1M, 0 dBm");
	zassert_equal(run("em9305 tx start 64"), -EBUSY);
	assert_out("another test is running");
	em9305_emul_set_tx_packets(1234);
	zassert_ok(run("em9305 tx stop"));
	assert_out("TX off: 1234 packets sent");
	zassert_equal(run("em9305 tx stop"), -EALREADY);

	/* Optional args are: [seconds] [payload] [phy]. */
	zassert_ok(run("em9305 tx start 255 0 3 2"));
	assert_out("len 255, payload 3, phy 2M");
	zassert_ok(run("em9305 tx stop"));

	zassert_not_equal(run("em9305 tx start 256"), 0);
	assert_out("length must be 0..255");
	zassert_not_equal(run("em9305 tx start 10 0 8"), 0);
	assert_out("payload must be 0..7");
	zassert_not_equal(run("em9305 tx start 10 0 0 5"), 0);
	assert_out("phy must be 1..4");
}

/* Output that a time limit printed from its own thread since the last run(). */
static const char *timer_out(void)
{
	size_t len;

	out = shell_backend_dummy_get_output(sh, &len);
	return out;
}

static enum em9305_mode mode_now(void)
{
	struct em9305_status st;

	em9305_get_status(&st);
	return st.mode;
}

ZTEST(em9305_shell, test_tx_time_limit)
{
	/* seconds is the first optional arg: tx start <len> [seconds] [payload] [phy]. */
	zassert_ok(run("em9305 tx start 37 1 0 1"));
	assert_out("TX stops by itself after 1 s");
	em9305_emul_set_tx_packets(1600);
	k_msleep(900);
	zassert_equal(mode_now(), EM9305_MODE_TX);
	k_msleep(300);
	zassert_equal(mode_now(), EM9305_MODE_IDLE);
	timer_out();
	assert_out("TX off (time limit): 1600 packets sent");
	zassert_equal(run("em9305 tx stop"), -EALREADY);

	/* 0 is no limit. */
	zassert_ok(run("em9305 tx start 37 0 0 1"));
	zassert_is_null(strstr(out, "stops by itself"));
	k_msleep(100);
	zassert_equal(mode_now(), EM9305_MODE_TX);
	zassert_ok(run("em9305 tx stop"));

	zassert_not_equal(run("em9305 tx start 37 86401"), 0);
	assert_out("seconds must be 0..86400");
}

ZTEST(em9305_shell, test_tx_stop_before_time_limit)
{
	zassert_ok(run("em9305 tx start 37 1"));
	zassert_ok(run("em9305 tx stop"));
	zassert_ok(run("em9305 rx start"));
	k_msleep(1200);
	/* The cancelled limit must not stop the RX test that followed. */
	zassert_equal(mode_now(), EM9305_MODE_RX);
	timer_out();
	zassert_is_null(strstr(out, "time limit"), "unexpected output:\n%s", out);
	zassert_ok(run("em9305 rx stop"));
}

ZTEST(em9305_shell, test_rx_time_limit)
{
	/* seconds is the first optional arg: rx start [seconds] [phy] [expected_len]. */
	zassert_ok(run("em9305 rx start 1 1 37"));
	assert_out("RX stops by itself after 1 s");
	em9305_emul_set_rx_packets(1200);
	k_msleep(1200);
	zassert_equal(mode_now(), EM9305_MODE_IDLE);
	timer_out();
	assert_out("Time limit reached.");
	assert_out("RX off. Statistics:");
	/* The work queue fires on the tick after the limit. */
	assert_out("duration:  1.00");
	assert_out("packets:   1200");
	assert_out("PER:       25.0");

	/* expected_len can simply be omitted now that seconds comes first. */
	zassert_ok(run("em9305 rx start 1 2"));
	k_msleep(1200);
	zassert_equal(mode_now(), EM9305_MODE_IDLE);
	timer_out();
	assert_out("PER:       n/a");

	zassert_not_equal(run("em9305 rx start x"), 0);
	assert_out("seconds must be 0..86400");
}

ZTEST(em9305_shell, test_reset_cancels_time_limit)
{
	zassert_ok(run("em9305 tx start 37 1"));
	zassert_ok(run("em9305 reset"));
	zassert_ok(run("em9305 tx start 37"));
	k_msleep(1200);
	zassert_equal(mode_now(), EM9305_MODE_TX);
	zassert_ok(run("em9305 tx stop"));
}

ZTEST(em9305_shell, test_rx_with_per)
{
	zassert_ok(run("em9305 rx start 0 1 37"));
	assert_out("RX on: channel 19 (2444 MHz), phy 1M");
	em9305_emul_set_rx_packets(1200);
	k_msleep(1000);
	zassert_ok(run("em9305 rx stop"));
	assert_out("RX off. Statistics:");
	assert_out("duration:  1.000 s");
	assert_out("packets:   1200");
	assert_out("RSSI:      -60.0 dBm (average)");
	assert_out("expected:  1600");
	assert_out("PER:       25.00 %");
}

ZTEST(em9305_shell, test_rx_without_per)
{
	zassert_ok(run("em9305 rx start"));
	zassert_ok(run("em9305 rx stop"));
	assert_out("PER:       n/a");

	zassert_ok(run("em9305 rx start 0 3"));
	assert_out("phy Coded S8");
	zassert_ok(run("em9305 rx stop"));
	assert_out("phy:       Coded S8");

	zassert_ok(run("em9305 rx start 0 4"));
	assert_out("phy Coded S2");
	em9305_emul_set_rx_rssi(-5);
	zassert_ok(run("em9305 rx stop"));
	assert_out("RSSI:      -0.5 dBm (average)");
}

ZTEST(em9305_shell, test_rx_long_run_warns_wrap)
{
	zassert_ok(run("em9305 rx start 0 2 0"));
	k_sleep(K_SECONDS(45));
	zassert_ok(run("em9305 rx stop"));
	assert_out("may have wrapped");
}

ZTEST(em9305_shell, test_rx_errors)
{
	zassert_equal(run("em9305 rx stop"), -EALREADY);
	zassert_not_equal(run("em9305 rx start 0 5"), 0);
	assert_out("phy must be 1..4");
	zassert_not_equal(run("em9305 rx start 0 1 300"), 0);
	assert_out("expected length must be 0..255");

	zassert_ok(run("em9305 rx start"));
	zassert_equal(run("em9305 freq 3"), -EBUSY);
	zassert_ok(run("em9305 rx stop"));
}

ZTEST(em9305_shell, test_hci_raw)
{
	zassert_ok(run("em9305 hci 0x0C03"));
	assert_out("rsp: 00");

	zassert_ok(run("em9305 hci 0xFCC4 0xFD"));
	assert_out("rsp: 00 14 fd");

	zassert_equal(run("em9305 hci 0xFC55 1 2 3"), -EIO);
	assert_out("hci: controller returned an error");

	zassert_not_equal(run("em9305 hci 0x10000"), 0);
	assert_out("opcode must be");
	zassert_not_equal(run("em9305 hci 0x0C03 0x100"), 0);
	assert_out("parameter byte must be");

	/* As many parameter bytes as the shell allows. */
	char cmd[160] = "em9305 hci 0xFC00";

	for (int i = 0; i < CONFIG_SHELL_ARGC_MAX - 3; i++) {
		strcat(cmd, " 1");
	}
	zassert_equal(run(cmd), -EIO);
}

ZTEST(em9305_shell, test_error_reporting)
{
	em9305_emul_set_faults(&(struct em9305_emul_faults){.fail_opcode = EM9305_OP_VS_TX_TEST,
							    .fail_status = 0x12});
	zassert_equal(run("em9305 tx start 37"), -EINVAL);
	assert_out("tx start: invalid argument or parameters");

	em9305_emul_set_faults(&(struct em9305_emul_faults){.fail_opcode = EM9305_OP_VS_TX_TEST,
							    .fail_status = 0x0C});
	zassert_equal(run("em9305 cw on"), -EACCES);
	assert_out("cw on: controller says command disallowed");
}

ZTEST(em9305_shell, test_mem)
{
	uint8_t seed[4] = {0xde, 0xad, 0xbe, 0xef};

	em9305_emul_set_mem(0, seed, 4);

	zassert_ok(run("em9305 mem read 0 4"));
	assert_out("de ad be ef");

	zassert_ok(run("em9305 mem write 16 0x11 0x22 0x33"));
	uint8_t back[3];

	em9305_emul_get_mem(16, back, 3);
	zassert_equal(back[0], 0x11);
	zassert_equal(back[1], 0x22);
	zassert_equal(back[2], 0x33);

	/* Hex address form. */
	zassert_ok(run("em9305 mem write 0x10 0xaa 0xbb"));
	uint8_t hexback[2];

	em9305_emul_get_mem(0x10, hexback, 2);
	zassert_equal(hexback[0], 0xaa);
	zassert_equal(hexback[1], 0xbb);
	zassert_ok(run("em9305 mem read 0x10 2"));
	assert_out("aa bb");

	/* Validation. */
	zassert_not_equal(run("em9305 mem read 0 0"), 0);
	assert_out("length must be 1..64");
	zassert_not_equal(run("em9305 mem read 0 65"), 0);
	zassert_not_equal(run("em9305 mem write 0 300"), 0);
	assert_out("byte must be 0..255");
}

ZTEST(em9305_shell, test_xo)
{
	/* Field is bits 7..12 (<<7, mask 0x3F). 0x1A80 decodes to 0x35. */
	em9305_emul_set_xo_reg(0x12340000 | (0x35 << 7));

	zassert_ok(run("em9305 xo read"));
	assert_out("xo trim: 53");

	zassert_ok(run("em9305 xo write 10"));
	assert_out("xo trim set to 10");
	/* Only the field changed; the surrounding bits are preserved. */
	zassert_equal(em9305_emul_get_xo_reg(), 0x12340000u | (10u << 7));

	zassert_ok(run("em9305 xo read"));
	assert_out("xo trim: 10");

	zassert_not_equal(run("em9305 xo write 64"), 0);
	assert_out("xo trim must be 0..63");
}

ZTEST_SUITE(em9305_shell, NULL, setup, before, after, NULL);
