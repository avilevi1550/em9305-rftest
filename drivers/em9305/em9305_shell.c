/*
 * Copyright (c) 2026 Avi Levi
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shell commands for the EM9305 RF test module.
 *
 *   em9305 reset
 *   em9305 status
 *   em9305 cw <on|off>
 *   em9305 freq <ch_idx 0-39>
 *   em9305 power <dBm>
 *   em9305 tx start <len 0-255> [seconds] [payload 0-7] [phy 1-4]
 *   em9305 tx stop
 *   em9305 rx start [seconds] [phy 1-4] [expected_len 0-255]
 *   em9305 rx stop
 *   em9305 mem read <addr> <len 1-64>
 *   em9305 mem write <addr> <byte> [byte ...]
 *   em9305 xo read
 *   em9305 xo write <0-63>
 *   em9305 hci <opcode> [byte ...]
 */

#include <errno.h>
#include <stdlib.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_string_conv.h>

#include <em9305/em9305.h>

static const char *const mode_names[] = {
	[EM9305_MODE_IDLE] = "idle",
	[EM9305_MODE_CW] = "cw",
	[EM9305_MODE_TX] = "tx",
	[EM9305_MODE_RX] = "rx",
};

static const char *const phy_names[] = {"?", "1M", "2M", "Coded S8", "Coded S2"};

static const char *phy_name(uint8_t phy)
{
	return (phy < ARRAY_SIZE(phy_names)) ? phy_names[phy] : "?";
}

static int report(const struct shell *sh, const char *what, int ret)
{
	switch (ret) {
	case 0:
		return 0;
	case -EIO:
		shell_error(sh, "%s: controller returned an error", what);
		break;
	case -EACCES:
		shell_error(sh, "%s: controller says command disallowed", what);
		break;
	case -ETIMEDOUT:
		shell_error(sh, "%s: no response from controller", what);
		break;
	case -EBUSY:
		shell_error(sh, "%s: another test is running, stop it first", what);
		break;
	case -EALREADY:
		shell_error(sh, "%s: not in that state already", what);
		break;
	case -EINVAL:
		shell_error(sh, "%s: invalid argument or parameters", what);
		break;
	default:
		shell_error(sh, "%s: error %d", what, ret);
		break;
	}

	return ret;
}

/* Longest time limit for tx start and rx start: one day. */
#define TIME_LIMIT_MAX_S 86400

/*
 * A time limit stops the test from a work queue of its own, because the stop
 * waits on the controller's reply, which the system work queue may deliver.
 */
static K_THREAD_STACK_DEFINE(timer_stack, CONFIG_EM9305_SHELL_TIMER_STACK_SIZE);
static struct k_work_q timer_q;
static bool timer_q_started;
static struct k_work_delayable timer_work;
static const struct shell *timer_sh;
static enum em9305_mode timer_mode;

/* Parse an integer argument in [min, max]. */
static int parse_long(const struct shell *sh, const char *arg, const char *name, long min, long max,
		      long *out)
{
	int err = 0;
	long v = shell_strtol(arg, 0, &err);

	if (err != 0 || v < min || v > max) {
		shell_error(sh, "%s must be %ld..%ld", name, min, max);
		return -EINVAL;
	}

	*out = v;
	return 0;
}

/* Parse a 32-bit address, decimal or 0x-hex (parse_long is signed). */
static int parse_u32(const struct shell *sh, const char *arg, const char *name, uint32_t *out)
{
	char *end;
	unsigned long v = strtoul(arg, &end, 0);

	if (*arg == '\0' || *end != '\0') {
		shell_error(sh, "%s must be a number", name);
		return -EINVAL;
	}

	*out = (uint32_t)v;
	return 0;
}

static void print_rx_stats(const struct shell *sh, const struct em9305_rx_stats *s)
{
	unsigned int rssi_abs;

	shell_print(sh, "RX off. Statistics:");
	shell_print(sh, "  channel:   %u (%u MHz)", s->ch_idx, em9305_ch_idx_to_mhz(s->ch_idx));
	shell_print(sh, "  phy:       %s", phy_name(s->phy));
	shell_print(sh, "  duration:  %u.%03u s", s->duration_ms / 1000U, s->duration_ms % 1000U);
	shell_print(sh, "  packets:   %u", s->packets);
	shell_print(sh, "  rate:      %u pkt/s", s->rate_pps);
	rssi_abs = (unsigned int)((s->rssi_dbm_x10 < 0) ? -s->rssi_dbm_x10 : s->rssi_dbm_x10);
	shell_print(sh, "  RSSI:      %s%u.%u dBm (average)", (s->rssi_dbm_x10 < 0) ? "-" : "",
		    rssi_abs / 10U, rssi_abs % 10U);
	if (s->expected > 0) {
		shell_print(sh, "  expected:  %u", s->expected);
		shell_print(sh, "  PER:       %u.%02u %%", s->per_x100 / 100U, s->per_x100 % 100U);
	} else {
		shell_print(sh, "  PER:       n/a (give expected_len to rx start)");
	}
	if (s->expected > UINT16_MAX) {
		shell_warn(sh, "  the packet counter is 16 bit and may have wrapped");
	}
}

static void timer_expired(struct k_work *work)
{
	struct em9305_rx_stats s;
	uint16_t packets = 0;

	ARG_UNUSED(work);

	/* A stop that comes first returns -EALREADY here, and prints nothing. */
	if (timer_mode == EM9305_MODE_TX) {
		if (em9305_tx_test_stop(&packets) == 0) {
			shell_print(timer_sh, "TX off (time limit): %u packets sent", packets);
		}
	} else if (timer_mode == EM9305_MODE_RX) {
		if (em9305_rx_test_stop(&s) == 0) {
			shell_print(timer_sh, "Time limit reached.");
			print_rx_stats(timer_sh, &s);
		}
	}
}

static void timer_cancel(void)
{
	struct k_work_sync sync;

	/* Wait for a stop that is under way, so that it can't stop the next test. */
	if (timer_q_started) {
		k_work_cancel_delayable_sync(&timer_work, &sync);
	}
}

static void timer_arm(const struct shell *sh, enum em9305_mode mode, long seconds)
{
	if (!timer_q_started) {
		const struct k_work_queue_config cfg = {.name = "em9305_timer"};

		k_work_queue_start(&timer_q, timer_stack, K_THREAD_STACK_SIZEOF(timer_stack),
				   CONFIG_EM9305_SHELL_TIMER_PRIORITY, &cfg);
		k_work_init_delayable(&timer_work, timer_expired);
		timer_q_started = true;
	}

	timer_sh = sh;
	timer_mode = mode;
	k_work_reschedule_for_queue(&timer_q, &timer_work, K_SECONDS(seconds));
}

static int cmd_reset(const struct shell *sh, size_t argc, char **argv)
{
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	timer_cancel();
	ret = em9305_reset();
	if (ret == 0) {
		shell_print(sh, "EM9305 reset");
	}

	return report(sh, "reset", ret);
}

static int cmd_status(const struct shell *sh, size_t argc, char **argv)
{
	struct em9305_status st;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	em9305_get_status(&st);
	shell_print(sh, "mode:        %s", mode_names[st.mode]);
	shell_print(sh, "channel:     %u (%u MHz)", st.ch_idx, st.freq_mhz);
	shell_print(sh, "tx power:    %d dBm", st.tx_power_dbm);
	shell_print(sh, "tx packet:   len %u, payload %u, phy %s", st.tx_len, st.tx_payload,
		    phy_name(st.phy));
	shell_print(sh, "hci:         %u cmds, %u failed, last error %d", st.cmds_sent,
		    st.cmds_failed, st.last_err);

	return 0;
}

static int cmd_cw_on(const struct shell *sh, size_t argc, char **argv)
{
	struct em9305_status st;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = em9305_cw_start();
	if (ret == 0) {
		em9305_get_status(&st);
		shell_print(sh, "CW on: channel %u (%u MHz), %d dBm", st.ch_idx, st.freq_mhz,
			    st.tx_power_dbm);
	}

	return report(sh, "cw on", ret);
}

static int cmd_cw_off(const struct shell *sh, size_t argc, char **argv)
{
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = em9305_cw_stop();
	if (ret == 0) {
		shell_print(sh, "CW off");
	}

	return report(sh, "cw off", ret);
}

static int cmd_freq(const struct shell *sh, size_t argc, char **argv)
{
	long ch;
	int ret;

	ARG_UNUSED(argc);

	if (parse_long(sh, argv[1], "channel index", 0, EM9305_NUM_CHANNELS - 1, &ch) != 0) {
		return -EINVAL;
	}

	ret = em9305_set_channel((uint8_t)ch);
	if (ret == 0) {
		shell_print(sh, "channel %ld (%u MHz)", ch, em9305_ch_idx_to_mhz((uint8_t)ch));
	}

	return report(sh, "freq", ret);
}

static int cmd_power(const struct shell *sh, size_t argc, char **argv)
{
	long dbm;
	int ret;

	ARG_UNUSED(argc);

	if (parse_long(sh, argv[1], "tx power (dBm)", CONFIG_EM9305_TX_POWER_MIN_DBM,
		       CONFIG_EM9305_TX_POWER_MAX_DBM, &dbm) != 0) {
		return -EINVAL;
	}

	ret = em9305_set_tx_power((int8_t)dbm);
	if (ret == 0) {
		shell_print(sh, "tx power %ld dBm", dbm);
	}

	return report(sh, "power", ret);
}

static int cmd_tx_start(const struct shell *sh, size_t argc, char **argv)
{
	long len;
	long payload = EM9305_PAYLOAD_PRBS9;
	long phy = EM9305_PHY_1M;
	long seconds = 0;
	struct em9305_status st;
	int ret;

	if (parse_long(sh, argv[1], "length", 0, 255, &len) != 0) {
		return -EINVAL;
	}
	if (argc > 2 && parse_long(sh, argv[2], "seconds", 0, TIME_LIMIT_MAX_S, &seconds) != 0) {
		return -EINVAL;
	}
	if (argc > 3 && parse_long(sh, argv[3], "payload", 0, 7, &payload) != 0) {
		return -EINVAL;
	}
	if (argc > 4 && parse_long(sh, argv[4], "phy", 1, 4, &phy) != 0) {
		return -EINVAL;
	}

	ret = em9305_tx_test_start((uint8_t)len, (uint8_t)payload, (uint8_t)phy);
	if (ret == 0) {
		em9305_get_status(&st);
		shell_print(sh, "TX on: channel %u (%u MHz), len %ld, payload %ld, phy %s, %d dBm",
			    st.ch_idx, st.freq_mhz, len, payload, phy_name((uint8_t)phy),
			    st.tx_power_dbm);
		if (seconds > 0) {
			timer_arm(sh, EM9305_MODE_TX, seconds);
			shell_print(sh, "TX stops by itself after %ld s", seconds);
		}
	}

	return report(sh, "tx start", ret);
}

static int cmd_tx_stop(const struct shell *sh, size_t argc, char **argv)
{
	uint16_t packets = 0;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	timer_cancel();
	ret = em9305_tx_test_stop(&packets);
	if (ret == 0) {
		shell_print(sh, "TX off: %u packets sent", packets);
	}

	return report(sh, "tx stop", ret);
}

static int cmd_rx_start(const struct shell *sh, size_t argc, char **argv)
{
	long phy = EM9305_PHY_1M;
	long len = -1;
	long seconds = 0;
	struct em9305_status st;
	int ret;

	if (argc > 1 && parse_long(sh, argv[1], "seconds", 0, TIME_LIMIT_MAX_S, &seconds) != 0) {
		return -EINVAL;
	}
	if (argc > 2 && parse_long(sh, argv[2], "phy", 1, 4, &phy) != 0) {
		return -EINVAL;
	}
	if (argc > 3 && parse_long(sh, argv[3], "expected length", 0, 255, &len) != 0) {
		return -EINVAL;
	}

	ret = em9305_rx_test_start((uint8_t)phy, (int)len);
	if (ret == 0) {
		em9305_get_status(&st);
		shell_print(sh, "RX on: channel %u (%u MHz), phy %s", st.ch_idx, st.freq_mhz,
			    phy_name((uint8_t)phy));
		if (seconds > 0) {
			timer_arm(sh, EM9305_MODE_RX, seconds);
			shell_print(sh, "RX stops by itself after %ld s", seconds);
		}
	}

	return report(sh, "rx start", ret);
}

static int cmd_rx_stop(const struct shell *sh, size_t argc, char **argv)
{
	struct em9305_rx_stats s;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	timer_cancel();
	ret = em9305_rx_test_stop(&s);
	if (ret != 0) {
		return report(sh, "rx stop", ret);
	}

	print_rx_stats(sh, &s);
	return 0;
}

static int cmd_mem_read(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t buf[EM9305_MEM_READ_MAX];
	uint32_t addr;
	long len;
	int ret;

	ARG_UNUSED(argc);

	if (parse_u32(sh, argv[1], "address", &addr) != 0) {
		return -EINVAL;
	}
	if (parse_long(sh, argv[2], "length", 1, EM9305_MEM_READ_MAX, &len) != 0) {
		return -EINVAL;
	}

	ret = em9305_mem_read(addr, (uint8_t)len, buf);
	if (ret == 0) {
		shell_fprintf(sh, SHELL_NORMAL, "mem[0x%08x]:", addr);
		for (long i = 0; i < len; i++) {
			shell_fprintf(sh, SHELL_NORMAL, " %02x", buf[i]);
		}
		shell_fprintf(sh, SHELL_NORMAL, "\n");
	}

	return report(sh, "mem read", ret);
}

static int cmd_mem_write(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t data[EM9305_MEM_WRITE_MAX];
	uint32_t addr;
	long b;
	int ret;

	if (parse_u32(sh, argv[1], "address", &addr) != 0) {
		return -EINVAL;
	}
	if (argc - 2 < 1 || argc - 2 > EM9305_MEM_WRITE_MAX) {
		shell_error(sh, "write 1..%d bytes", EM9305_MEM_WRITE_MAX);
		return -EINVAL;
	}
	for (size_t i = 2; i < argc; i++) {
		if (parse_long(sh, argv[i], "byte", 0, 0xFF, &b) != 0) {
			return -EINVAL;
		}
		data[i - 2] = (uint8_t)b;
	}

	ret = em9305_mem_write(addr, data, (uint8_t)(argc - 2));
	if (ret == 0) {
		shell_print(sh, "wrote %u bytes at 0x%08x", (unsigned int)(argc - 2), addr);
	}

	return report(sh, "mem write", ret);
}

static int cmd_xo_read(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t trim;
	int ret;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	ret = em9305_xo_read(&trim);
	if (ret == 0) {
		shell_print(sh, "xo trim: %u", trim);
	}

	return report(sh, "xo read", ret);
}

static int cmd_xo_write(const struct shell *sh, size_t argc, char **argv)
{
	long trim;
	int ret;

	ARG_UNUSED(argc);

	if (parse_long(sh, argv[1], "xo trim", 0, EM9305_XO_TRIM_MASK, &trim) != 0) {
		return -EINVAL;
	}

	ret = em9305_xo_write((uint8_t)trim);
	if (ret == 0) {
		shell_print(sh, "xo trim set to %ld", trim);
	}

	return report(sh, "xo write", ret);
}

static int cmd_hci(const struct shell *sh, size_t argc, char **argv)
{
	uint8_t params[CONFIG_SHELL_ARGC_MAX];
	uint8_t rsp[64];
	size_t rsp_len = 0;
	long opcode;
	long b;
	int ret;

	/* The shell caps argc at CONFIG_SHELL_ARGC_MAX, so params always fits. */
	if (parse_long(sh, argv[1], "opcode", 0, 0xFFFF, &opcode) != 0) {
		return -EINVAL;
	}
	for (size_t i = 2; i < argc; i++) {
		if (parse_long(sh, argv[i], "parameter byte", 0, 0xFF, &b) != 0) {
			return -EINVAL;
		}
		params[i - 2] = (uint8_t)b;
	}

	ret = em9305_hci_cmd((uint16_t)opcode, params, (uint8_t)(argc - 2), rsp, sizeof(rsp),
			     &rsp_len);
	if (ret == 0) {
		shell_fprintf(sh, SHELL_NORMAL, "rsp:");
		for (size_t i = 0; i < rsp_len; i++) {
			shell_fprintf(sh, SHELL_NORMAL, " %02x", rsp[i]);
		}
		shell_fprintf(sh, SHELL_NORMAL, "\n");
	}

	return report(sh, "hci", ret);
}

SHELL_STATIC_SUBCMD_SET_CREATE(sub_cw,
			       SHELL_CMD(on, NULL, "Start an unmodulated carrier", cmd_cw_on),
			       SHELL_CMD(off, NULL, "Stop the carrier", cmd_cw_off),
			       SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_tx,
	SHELL_CMD_ARG(start, NULL,
		      "Continuous packet TX: <len 0-255> [seconds, 0=no limit] [payload 0-7] "
		      "[phy 1=1M 2=2M 3=S8 4=S2]",
		      cmd_tx_start, 2, 3),
	SHELL_CMD(stop, NULL, "Stop packet TX and print the packet count", cmd_tx_stop),
	SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_rx,
	SHELL_CMD_ARG(start, NULL,
		      "Continuous RX: [seconds, 0=no limit] [phy 1=1M 2=2M 3=S8 4=S2] "
		      "[expected_len 0-255 for PER]",
		      cmd_rx_start, 1, 3),
	SHELL_CMD(stop, NULL, "Stop RX and print statistics", cmd_rx_stop), SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_mem,
			       SHELL_CMD_ARG(read, NULL, "Read memory: <addr> <len 1-64>",
					     cmd_mem_read, 3, 0),
			       SHELL_CMD_ARG(write, NULL, "Write memory: <addr> <byte> [byte ...]",
					     cmd_mem_write, 3, EM9305_MEM_WRITE_MAX - 1),
			       SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(sub_xo, SHELL_CMD(read, NULL, "Read the XO trim value", cmd_xo_read),
			       SHELL_CMD_ARG(write, NULL, "Set the XO trim: <0-63>", cmd_xo_write,
					     2, 0),
			       SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(
	sub_em9305, SHELL_CMD(reset, NULL, "Send HCI_Reset and return to idle", cmd_reset),
	SHELL_CMD(status, NULL, "Show RF test state", cmd_status),
	SHELL_CMD(cw, &sub_cw, "Carrier wave on/off", NULL),
	SHELL_CMD_ARG(freq, NULL, "Set BLE channel index <0-39> (37=2402 ... 39=2480 MHz)",
		      cmd_freq, 2, 0),
	SHELL_CMD_ARG(power, NULL, "Set TX power <dBm>", cmd_power, 2, 0),
	SHELL_CMD(tx, &sub_tx, "Continuous packet TX test", NULL),
	SHELL_CMD(rx, &sub_rx, "Continuous RX test", NULL),
	SHELL_CMD(mem, &sub_mem, "Memory read/write (EMSMM)", NULL),
	SHELL_CMD(xo, &sub_xo, "Crystal oscillator trim", NULL),
	SHELL_CMD_ARG(hci, NULL, "Send a raw HCI command: <opcode> [byte ...]", cmd_hci, 2,
		      SHELL_OPT_ARG_CHECK_SKIP),
	SHELL_SUBCMD_SET_END);

SHELL_CMD_REGISTER(em9305, &sub_em9305, "EM9305 RF test", NULL);
