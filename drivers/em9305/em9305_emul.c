/*
 * Copyright (c) 2026 Avi Levi
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * EM9305 emulator. It plays the controller on the far side of the UART
 * emulator that the zephyr,bt-hci-uart node sits on: it reads the H:4
 * commands that Zephyr's HCI driver writes and answers them like the chip.
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <em9305/em9305.h>
#include <em9305/em9305_emul.h>

LOG_MODULE_REGISTER(em9305_emul, CONFIG_EM9305_LOG_LEVEL);

#define BT_HCI_NODE DT_CHOSEN(zephyr_bt_hci)
BUILD_ASSERT(DT_NODE_HAS_COMPAT(BT_HCI_NODE, zephyr_bt_hci_uart),
	     "zephyr,bt-hci must point at a zephyr,bt-hci-uart node");
BUILD_ASSERT(DT_NODE_HAS_COMPAT(DT_PARENT(BT_HCI_NODE), zephyr_uart_emul),
	     "the zephyr,bt-hci-uart node must sit on a zephyr,uart-emul device");

/* H:4 packet types and HCI events. */
#define H4_CMD           0x01
#define H4_EVT           0x04
#define H4_CMD_HDR_LEN   4
#define EVT_CMD_COMPLETE 0x0E

/* Commands the Bluetooth host sends while it starts. */
#define OP_SET_EVENT_MASK      0x0C01
#define OP_READ_LOCAL_VERSION  0x1001
#define OP_READ_SUPPORTED_CMDS 0x1002
#define OP_READ_LOCAL_FEATURES 0x1003
#define OP_READ_BD_ADDR        0x1009
#define OP_LE_SET_EVENT_MASK   0x2001
#define OP_LE_READ_BUFFER_SIZE 0x2002
#define OP_LE_READ_FEATURES    0x2003

/* Highest TX power the EMSRC commands accept (datasheet section 11.2.5). */
#define EMUL_TX_POWER_MAX_DBM 20

/* EM Microelectronic-Marin SA, Bluetooth SIG company identifier. */
#define EMUL_MANUFACTURER 0x005A

static const struct device *const uart = DEVICE_DT_GET(DT_PARENT(BT_HCI_NODE));

static struct {
	struct em9305_emul_state st;
	struct em9305_emul_faults faults;
	int32_t rx_packets;
	int32_t tx_packets;
	int16_t rx_rssi_x10;
	int64_t rx_start_ms;
	int64_t tx_start_ms;

	/* Vendor memory space and the pending USER auth challenge. */
	uint8_t mem[EM9305_EMUL_MEM_SIZE];
	/* The XO trim register, byte-addressed at EM9305_XO_TRIM_REG. */
	uint8_t xo_reg[4];

	/* Command parser. */
	uint8_t cmd[H4_CMD_HDR_LEN + 255];
	size_t cmd_pos;
} d;

/* Command Complete with a status and up to 64 bytes of return parameters. */
static void send_cc(uint16_t opcode, uint8_t status, const uint8_t *extra, uint8_t extra_len)
{
	uint8_t buf[7 + 64];
	uint8_t n = 0;
	uint32_t put;

	buf[n++] = H4_EVT;
	buf[n++] = EVT_CMD_COMPLETE;
	buf[n++] = 4 + extra_len;
	buf[n++] = 1; /* Num_HCI_Command_Packets */
	buf[n++] = opcode & 0xFF;
	buf[n++] = opcode >> 8;
	buf[n++] = status;
	memcpy(&buf[n], extra, extra_len);
	n += extra_len;

	put = uart_emul_put_rx_data(uart, buf, n);
	if (put != n) {
		LOG_WRN("RX FIFO full, lost %u bytes", (unsigned int)(n - put));
	}
}

static uint8_t start_test(enum em9305_emul_mode mode, uint8_t rf, uint8_t len, uint8_t payload,
			  uint8_t phy)
{
	if (d.st.mode != EM9305_EMUL_IDLE) {
		return EM9305_EMUL_ST_DISALLOWED;
	}
	if (rf > 39 || payload > 7 || phy < 1 || phy > 4) {
		return EM9305_EMUL_ST_INVALID_PARAMS;
	}

	d.st.mode = mode;
	d.st.rf_ch = rf;
	d.st.tx_len = len;
	d.st.tx_payload = payload;
	d.st.phy = phy;
	if (mode == EM9305_EMUL_RX) {
		d.rx_start_ms = k_uptime_get();
	} else if (mode == EM9305_EMUL_TX) {
		d.tx_start_ms = k_uptime_get();
	}

	return EM9305_EMUL_ST_OK;
}

static uint16_t rx_packet_count(void)
{
	int64_t us;

	if (d.rx_packets >= 0) {
		return (uint16_t)MIN(d.rx_packets, UINT16_MAX);
	}

	us = (k_uptime_get() - d.rx_start_ms) * 1000;
	return (uint16_t)MIN(us / 625, UINT16_MAX);
}

/* Packets sent in packet mode: the set count, or one per DTM interval. */
static uint16_t tx_packet_count(void)
{
	uint32_t interval;
	int64_t us;

	if (d.tx_packets >= 0) {
		return (uint16_t)MIN(d.tx_packets, UINT16_MAX);
	}

	interval = em9305_dtm_interval_us(d.st.tx_len, d.st.phy);
	if (interval == 0) {
		return 0;
	}
	us = (k_uptime_get() - d.tx_start_ms) * 1000;
	return (uint16_t)MIN(us / interval, UINT16_MAX);
}

/* Answers to what the Bluetooth host asks while it starts. Return false
 * for any other opcode.
 */
static bool host_init_cmd(uint16_t op, uint8_t *extra, uint8_t *extra_len)
{
	switch (op) {
	case OP_SET_EVENT_MASK:
	case OP_LE_SET_EVENT_MASK:
		*extra_len = 0;
		return true;
	case OP_READ_LOCAL_VERSION:
		/* HCI version 5.4, revision, LMP version 5.4, manufacturer,
		 * LMP subversion
		 */
		extra[0] = 0x0D;
		sys_put_le16(0x0001, &extra[1]);
		extra[3] = 0x0D;
		sys_put_le16(EMUL_MANUFACTURER, &extra[4]);
		sys_put_le16(0x0001, &extra[6]);
		*extra_len = 8;
		return true;
	case OP_READ_SUPPORTED_CMDS:
		memset(extra, 0, 64);
		*extra_len = 64;
		return true;
	case OP_READ_LOCAL_FEATURES:
		/* LE supported (controller), BR/EDR not supported. */
		memset(extra, 0, 8);
		extra[4] = BIT(5) | BIT(6);
		*extra_len = 8;
		return true;
	case OP_READ_BD_ADDR:
		/* A fixed public address, so the host needs no random one. */
		extra[0] = 0x05;
		extra[1] = 0x93;
		extra[2] = 0x00;
		extra[3] = 0x5A;
		extra[4] = 0x00;
		extra[5] = 0xC0;
		*extra_len = 6;
		return true;
	case OP_LE_READ_BUFFER_SIZE:
		/* 27 byte ACL packets, 4 of them. */
		sys_put_le16(27, &extra[0]);
		extra[2] = 4;
		*extra_len = 3;
		return true;
	case OP_LE_READ_FEATURES:
		memset(extra, 0, 8);
		*extra_len = 8;
		return true;
	default:
		return false;
	}
}

/*
 * Backing bytes for an EMSMM read or write of @p n bytes at @p a: the low
 * memory window, or the XO trim register. NULL if the range is out of bounds.
 */
static uint8_t *emul_region(uint32_t a, uint8_t n)
{
	if (n == 0) {
		return NULL;
	}
	if (a < EM9305_EMUL_MEM_SIZE && n <= EM9305_EMUL_MEM_SIZE - a) {
		return &d.mem[a];
	}
	if (a >= EM9305_XO_TRIM_REG && a < EM9305_XO_TRIM_REG + sizeof(d.xo_reg) &&
	    n <= EM9305_XO_TRIM_REG + sizeof(d.xo_reg) - a) {
		return &d.xo_reg[a - EM9305_XO_TRIM_REG];
	}
	return NULL;
}

static void handle_cmd(uint16_t op, const uint8_t *p, uint8_t len)
{
	uint8_t status = EM9305_EMUL_ST_OK;
	uint8_t extra[64];
	uint8_t extra_len = 0;

	d.st.cmds++;
	d.st.last_opcode = op;
	d.st.last_params_len = len;
	memcpy(d.st.last_params, p, len);

	if (d.faults.fail_opcode != 0 && d.faults.fail_opcode == op) {
		send_cc(op, d.faults.fail_status, NULL, 0);
		return;
	}

	if (host_init_cmd(op, extra, &extra_len)) {
		/* answered */
	} else if (op == EM9305_OP_RESET) {
		d.st.mode = EM9305_EMUL_IDLE;
		d.st.resets++;
	} else if (op == EM9305_OP_VS_SET_TX_POWER) {
		if (len != 1) {
			status = EM9305_EMUL_ST_INVALID_PARAMS;
		} else {
			d.st.tx_power = (int8_t)p[0];
			/* Max and actual TX power, dBm. */
			extra[0] = (uint8_t)EMUL_TX_POWER_MAX_DBM;
			extra[1] = p[0];
			extra_len = 2;
		}
	} else if (op == EM9305_OP_VS_TX_TEST) {
		/* mode 0 is packet mode; 1-8 are continuous modes */
		if (len != 6 || p[0] > 8) {
			status = EM9305_EMUL_ST_INVALID_PARAMS;
		} else {
			enum em9305_emul_mode m =
				(p[0] == EM9305_VS_TX_MODE_CW) ? EM9305_EMUL_CW : EM9305_EMUL_TX;

			status = start_test(m, p[1], p[2], p[3], p[4]);
			if (status == EM9305_EMUL_ST_OK) {
				d.st.tx_power = (int8_t)p[5];
				extra[0] = (uint8_t)EMUL_TX_POWER_MAX_DBM;
				extra[1] = p[5];
				extra_len = 2;
			}
		}
	} else if (op == EM9305_OP_VS_TX_TEST_END) {
		if (d.st.mode != EM9305_EMUL_CW && d.st.mode != EM9305_EMUL_TX) {
			status = EM9305_EMUL_ST_DISALLOWED;
		} else {
			/* Packets sent; a carrier sends none. */
			uint16_t pk = (d.st.mode == EM9305_EMUL_TX) ? tx_packet_count() : 0;

			sys_put_le16(pk, extra);
			extra_len = 2;
			d.st.mode = EM9305_EMUL_IDLE;
		}
	} else if (op == EM9305_OP_VS_RX_TEST) {
		/* rf channel, phy, sync word */
		if (len != 6) {
			status = EM9305_EMUL_ST_INVALID_PARAMS;
		} else {
			status = start_test(EM9305_EMUL_RX, p[0], 0, 0, p[1]);
			if (status == EM9305_EMUL_ST_OK) {
				d.st.syncword = sys_get_le32(&p[2]);
			}
		}
	} else if (op == EM9305_OP_VS_RX_TEST_END) {
		if (d.st.mode != EM9305_EMUL_RX) {
			status = EM9305_EMUL_ST_DISALLOWED;
		} else {
			sys_put_le16(rx_packet_count(), extra);
			sys_put_le16((uint16_t)d.rx_rssi_x10, &extra[2]);
			extra_len = 4;
			d.st.mode = EM9305_EMUL_IDLE;
		}
	} else if (op == EM9305_OP_VS_MEM_READ) {
		/* This board has USER authentication disabled, so no auth gate. */
		if (len != 5) {
			status = EM9305_EMUL_ST_INVALID_PARAMS;
		} else {
			uint32_t a = sys_get_le32(p);
			uint8_t n = p[4];
			uint8_t *region = (n <= 64) ? emul_region(a, n) : NULL;

			if (region == NULL) {
				status = EM9305_EMUL_ST_INVALID_PARAMS;
			} else {
				memcpy(extra, region, n);
				extra_len = n;
			}
		}
	} else if (op == EM9305_OP_VS_MEM_WRITE) {
		if (len < 5) {
			status = EM9305_EMUL_ST_INVALID_PARAMS;
		} else {
			uint32_t a = sys_get_le32(p);
			uint8_t n = len - 4;
			uint8_t *region = emul_region(a, n);

			if (region == NULL) {
				status = EM9305_EMUL_ST_INVALID_PARAMS;
			} else {
				memcpy(region, &p[4], n);
			}
		}
	} else {
		status = EM9305_EMUL_ST_UNKNOWN_CMD;
	}

	/* A failed command carries no return parameters. */
	send_cc(op, status, extra, (status == EM9305_EMUL_ST_OK) ? extra_len : 0);
}

static void feed(uint8_t byte)
{
	if (d.cmd_pos == 0 && byte != H4_CMD) {
		return; /* only commands go to the controller here */
	}

	d.cmd[d.cmd_pos++] = byte;
	if (d.cmd_pos >= H4_CMD_HDR_LEN && d.cmd_pos == (size_t)H4_CMD_HDR_LEN + d.cmd[3]) {
		uint16_t op = sys_get_le16(&d.cmd[1]);

		d.cmd_pos = 0;
		handle_cmd(op, &d.cmd[H4_CMD_HDR_LEN], d.cmd[3]);
	}
}

static void tx_ready(const struct device *dev, size_t size, void *user_data)
{
	uint8_t byte;

	ARG_UNUSED(size);
	ARG_UNUSED(user_data);

	while (uart_emul_get_tx_data(dev, &byte, 1) == 1) {
		feed(byte);
	}
}

void em9305_emul_reset(void)
{
	memset(&d.st, 0, sizeof(d.st));
	memset(&d.faults, 0, sizeof(d.faults));
	d.rx_packets = -1;
	d.tx_packets = -1;
	d.rx_rssi_x10 = EM9305_EMUL_RX_RSSI_DEFAULT;
	memset(d.mem, 0, sizeof(d.mem));
	memset(d.xo_reg, 0, sizeof(d.xo_reg));
}

void em9305_emul_get_state(struct em9305_emul_state *state)
{
	*state = d.st;
}

void em9305_emul_set_faults(const struct em9305_emul_faults *faults)
{
	d.faults = *faults;
}

void em9305_emul_set_rx_packets(int32_t packets)
{
	d.rx_packets = packets;
}

void em9305_emul_set_tx_packets(int32_t packets)
{
	d.tx_packets = packets;
}

void em9305_emul_set_rx_rssi(int16_t rssi_dbm_x10)
{
	d.rx_rssi_x10 = rssi_dbm_x10;
}

void em9305_emul_set_mem(uint32_t addr, const uint8_t *data, uint8_t len)
{
	if (addr >= EM9305_EMUL_MEM_SIZE) {
		return;
	}
	uint32_t n = MIN((uint32_t)len, EM9305_EMUL_MEM_SIZE - addr);

	memcpy(&d.mem[addr], data, n);
}

void em9305_emul_get_mem(uint32_t addr, uint8_t *data, uint8_t len)
{
	if (addr >= EM9305_EMUL_MEM_SIZE) {
		return;
	}
	uint32_t n = MIN((uint32_t)len, EM9305_EMUL_MEM_SIZE - addr);

	memcpy(data, &d.mem[addr], n);
}

void em9305_emul_set_xo_reg(uint32_t value)
{
	sys_put_le32(value, d.xo_reg);
}

uint32_t em9305_emul_get_xo_reg(void)
{
	return sys_get_le32(d.xo_reg);
}

static int em9305_emul_init(void)
{
	em9305_emul_reset();
	d.cmd_pos = 0;
	uart_emul_callback_tx_data_ready_set(uart, tx_ready, NULL);

	return 0;
}

/* After the UART emulator and the HCI driver, before main() can start the
 * Bluetooth host.
 */
SYS_INIT(em9305_emul_init, APPLICATION, 0);
