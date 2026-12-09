/*
 * Copyright (c) 2026 Avi Levi
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * EM9305 RF test commands. They go to the controller through Zephyr's
 * Bluetooth host, over the HCI transport chosen by zephyr,bt-hci.
 */

#ifndef EM9305_EM9305_H_
#define EM9305_EM9305_H_

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Number of BLE channel indexes (0-36 data, 37-39 advertising). */
#define EM9305_NUM_CHANNELS 40

/** HCI_Reset, the only standard HCI command the module sends. */
#define EM9305_OP_RESET 0x0C03

/**
 * EM System Radio Control (EMSRC) vendor commands, EM9305 datasheet
 * v4.5.3, section 11.2.5, Table 11-6. Every RF test runs on them.
 */
/** Transmitter Test: mode, RF channel, length, payload, PHY, TX power (dBm). */
#define EM9305_OP_VS_TX_TEST      0xFCC1
/** Transmitter Test End. Returns status and a 16-bit packet count. */
#define EM9305_OP_VS_TX_TEST_END  0xFCC2
/** Set RF Power: TX power in dBm (int8). Returns status, max and actual dBm. */
#define EM9305_OP_VS_SET_TX_POWER 0xFCC4
/** Receiver Test: RF channel, PHY, 32-bit sync word (little endian). */
#define EM9305_OP_VS_RX_TEST      0xFCC5
/** Receiver Test End. Returns status, 16-bit packet count, 16-bit RSSI. */
#define EM9305_OP_VS_RX_TEST_END  0xFCC6

/** EMSRC Transmitter Test mode for packet TX ("em9305 tx start"). */
#define EM9305_VS_TX_MODE_PACKET 0x00
/** EMSRC Transmitter Test mode used for the carrier ("em9305 cw on"). */
#define EM9305_VS_TX_MODE_CW     0x08

/** Sync word (access address) of the Bluetooth LE RF test mode. */
#define EM9305_VS_RX_SYNCWORD 0x71764129

/**
 * EM System Memory Management (EMSMM) vendor commands, datasheet v4.5.3,
 * section 11.2.6, Table 11-7. They read and write arbitrary addresses.
 */
/** Read At Address: start address (LE32), length (1). Returns status, data. */
#define EM9305_OP_VS_MEM_READ  0xFD01
/** Write At Address: start address (LE32), data. Returns status. */
#define EM9305_OP_VS_MEM_WRITE 0xFD03

/** Most bytes one Read At Address returns (bounded by the HCI event size). */
#define EM9305_MEM_READ_MAX  64
/** Most bytes one Write At Address takes. */
#define EM9305_MEM_WRITE_MAX 64

/**
 * Crystal oscillator (XO) trimming: a 6-bit field in the 32-bit register at
 * EM9305_XO_TRIM_REG, at bit offset EM9305_XO_TRIM_SHIFT. Read and written
 * through the EMSMM memory commands.
 */
#define EM9305_XO_TRIM_REG   0xF04B88
#define EM9305_XO_TRIM_SHIFT 7
#define EM9305_XO_TRIM_MASK  0x3F

/** PHY values, as the EMSRC test commands take them. */
enum em9305_phy {
	EM9305_PHY_1M = 1,
	EM9305_PHY_2M = 2,
	EM9305_PHY_CODED_S8 = 3,
	EM9305_PHY_CODED_S2 = 4,
};

/** DTM packet payload types (Core Vol 6 Part F). */
enum em9305_payload {
	EM9305_PAYLOAD_PRBS9 = 0,
	EM9305_PAYLOAD_11110000 = 1,
	EM9305_PAYLOAD_10101010 = 2,
	EM9305_PAYLOAD_PRBS15 = 3,
	EM9305_PAYLOAD_ALL_ONES = 4,
	EM9305_PAYLOAD_ALL_ZEROS = 5,
	EM9305_PAYLOAD_00001111 = 6,
	EM9305_PAYLOAD_01010101 = 7,
};

enum em9305_mode {
	EM9305_MODE_IDLE = 0,
	EM9305_MODE_CW,
	EM9305_MODE_TX,
	EM9305_MODE_RX,
};

/** Results of a receiver test, filled by em9305_rx_test_stop(). */
struct em9305_rx_stats {
	/** Packets the controller counted (16 bit; wraps after 65535). */
	uint16_t packets;
	/** How long the receiver ran, in ms. */
	uint32_t duration_ms;
	/** Packets the peer should have sent; 0 if no length was given. */
	uint32_t expected;
	/** Packet error rate in 1/100 % (0-10000); only if expected > 0. */
	uint32_t per_x100;
	/** Received packets per second. */
	uint32_t rate_pps;
	/** Average RSSI of the received packets, in 0.1 dBm. */
	int16_t rssi_dbm_x10;
	uint8_t ch_idx;
	uint8_t phy;
};

struct em9305_status {
	enum em9305_mode mode;
	uint8_t ch_idx;
	uint16_t freq_mhz;
	int8_t tx_power_dbm;
	uint8_t tx_len;
	uint8_t tx_payload;
	uint8_t phy;
	/** Commands sent, and how many of them failed. */
	uint32_t cmds_sent;
	uint32_t cmds_failed;
	/** Error of the last failed command (negative errno), or 0. */
	int last_err;
};

/**
 * @brief Map a BLE channel index to an RF channel (f = 2402 + 2 * rf MHz).
 * @return RF channel 0-39, or -EINVAL if @p ch_idx > 39.
 */
int em9305_ch_idx_to_rf_ch(uint8_t ch_idx);

/** @brief Frequency of a BLE channel index in MHz, or 0 if invalid. */
uint16_t em9305_ch_idx_to_mhz(uint8_t ch_idx);

/**
 * @brief DTM packet interval for a payload length and PHY, in us.
 *
 * I(L) = ceil((L + 249) / 625) * 625, where L is the packet airtime in us.
 * @return interval in us, or 0 if @p phy is invalid.
 */
uint32_t em9305_dtm_interval_us(uint8_t len, uint8_t phy);

/**
 * @brief Bring up the Bluetooth host if it is not up yet, and apply the
 * stored TX power.
 *
 * Every other command calls this first, so calling it is optional. It
 * calls bt_enable() if bt_is_ready() is false.
 * @return 0, or the error of bt_enable() or of the Set RF Power command
 */
int em9305_init(void);

/** @brief Send HCI_Reset, re-apply the TX power and return to idle. */
int em9305_reset(void);

/**
 * @brief Select the BLE channel index used by CW, TX and RX tests.
 *
 * If CW or packet TX is running, the test restarts on the new channel.
 * @retval -EINVAL bad index
 * @retval -EBUSY a receiver test is running (stop it to keep its stats)
 */
int em9305_set_channel(uint8_t ch_idx);

/**
 * @brief Set the TX power in dBm.
 *
 * Sends the EMSRC Set RF Power vendor command. If CW or packet TX is
 * running, the test restarts with the new power.
 * @retval -EINVAL outside CONFIG_EM9305_TX_POWER_MIN_DBM..MAX_DBM
 */
int em9305_set_tx_power(int8_t dbm);

/**
 * @brief Start an unmodulated carrier on the current channel.
 *
 * Sends the EMSRC Transmitter Test vendor command in mode
 * EM9305_VS_TX_MODE_CW, with the stored TX power.
 * @retval -EBUSY another test is running
 */
int em9305_cw_start(void);

/** @brief Stop the carrier. -EALREADY if no carrier is running. */
int em9305_cw_stop(void);

/**
 * @brief Start continuous DTM packet TX on the current channel.
 *
 * Sends the EMSRC Transmitter Test vendor command in mode
 * EM9305_VS_TX_MODE_PACKET, with the stored TX power.
 * @param len payload length, 0-255
 * @param payload enum em9305_payload
 * @param phy enum em9305_phy
 */
int em9305_tx_test_start(uint8_t len, uint8_t payload, uint8_t phy);

/**
 * @brief Stop packet TX.
 * @param packets set to the packet count that EMSRC Transmitter Test End
 *        returns (16 bit, wraps after 65535); may be NULL
 * @retval -EALREADY no packet TX is running
 */
int em9305_tx_test_stop(uint16_t *packets);

/**
 * @brief Start a receiver test on the current channel.
 *
 * Sends the EMSRC Receiver Test vendor command with the LE test sync
 * word, EM9305_VS_RX_SYNCWORD.
 * @param phy enum em9305_phy
 * @param expected_len payload length the peer sends, used to compute PER;
 *        negative if unknown
 */
int em9305_rx_test_start(uint8_t phy, int expected_len);

/** @brief Stop the receiver test and return its statistics. */
int em9305_rx_test_stop(struct em9305_rx_stats *stats);

/**
 * @brief Send any HCI command with bt_hci_cmd_send_sync().
 *
 * @param rsp buffer for the return parameters (status first), may be NULL
 * @param rsp_len set to the number of bytes copied to @p rsp, may be NULL
 * @retval 0 status 0x00
 * @retval -EINVAL, -EACCES, -ENOMEM, -ECONNREFUSED or -EIO for a non-zero
 *         HCI status, as bt_hci_cmd_send_sync() maps it
 */
int em9305_hci_cmd(uint16_t opcode, const uint8_t *params, uint8_t params_len, uint8_t *rsp,
		   size_t rsp_size, size_t *rsp_len);

/**
 * @brief Read @p len bytes at @p addr with EMSMM Read At Address (0xFD01).
 *
 * On a controller that enforces it, the EMSMM commands need USER
 * authentication; this module targets a board with it disabled.
 * @param addr start address
 * @param len number of bytes, 1..EM9305_MEM_READ_MAX
 * @param buf at least @p len bytes
 * @retval -EINVAL @p len is 0 or over EM9305_MEM_READ_MAX, or @p buf is NULL
 */
int em9305_mem_read(uint32_t addr, uint8_t len, uint8_t *buf);

/**
 * @brief Write @p len bytes at @p addr with EMSMM Write At Address (0xFD03).
 * @param addr start address
 * @param data bytes to write
 * @param len number of bytes, 1..EM9305_MEM_WRITE_MAX
 * @retval -EINVAL bad length, or @p data is NULL
 */
int em9305_mem_write(uint32_t addr, const uint8_t *data, uint8_t len);

/**
 * @brief Read the XO trim field (0..EM9305_XO_TRIM_MASK).
 *
 * Reads the register at EM9305_XO_TRIM_REG and returns the field at
 * EM9305_XO_TRIM_SHIFT.
 * @param trim set to the current trim value
 */
int em9305_xo_read(uint8_t *trim);

/**
 * @brief Write the XO trim field, preserving the other register bits.
 *
 * Reads the whole register at EM9305_XO_TRIM_REG, replaces the field at
 * EM9305_XO_TRIM_SHIFT with @p trim, then writes the register back.
 * @param trim new value, 0..EM9305_XO_TRIM_MASK
 * @retval -EINVAL @p trim is over EM9305_XO_TRIM_MASK
 */
int em9305_xo_write(uint8_t trim);

int em9305_get_status(struct em9305_status *status);

#ifdef __cplusplus
}
#endif

#endif /* EM9305_EM9305_H_ */
