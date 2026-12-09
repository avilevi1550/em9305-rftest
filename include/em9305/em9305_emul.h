/*
 * Copyright (c) 2026 Avi Levi
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Test controls for the EM9305 emulator (CONFIG_EM9305_EMUL).
 */

#ifndef EM9305_EM9305_EMUL_H_
#define EM9305_EM9305_EMUL_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** HCI status codes the emulator uses. */
#define EM9305_EMUL_ST_OK             0x00
#define EM9305_EMUL_ST_UNKNOWN_CMD    0x01
#define EM9305_EMUL_ST_DISALLOWED     0x0C
#define EM9305_EMUL_ST_INVALID_PARAMS 0x12

enum em9305_emul_mode {
	EM9305_EMUL_IDLE,
	EM9305_EMUL_CW,
	EM9305_EMUL_TX,
	EM9305_EMUL_RX,
};

/** What the emulated controller is doing. */
struct em9305_emul_state {
	enum em9305_emul_mode mode;
	uint8_t rf_ch;
	int8_t tx_power;
	uint8_t tx_len;
	uint8_t tx_payload;
	uint8_t phy;
	/** Sync word of the last EMSRC Receiver Test. */
	uint32_t syncword;
	uint32_t resets;
	uint32_t cmds;
	uint16_t last_opcode;
	uint8_t last_params[255];
	uint8_t last_params_len;
};

/** Faults the next commands will see. */
struct em9305_emul_faults {
	/** Answer commands with this opcode with fail_status (0 = off). */
	uint16_t fail_opcode;
	uint8_t fail_status;
};

/** @brief Clear the state, the counters and the faults. */
void em9305_emul_reset(void);
void em9305_emul_get_state(struct em9305_emul_state *state);
void em9305_emul_set_faults(const struct em9305_emul_faults *faults);

/** Average RSSI that EMSRC Receiver Test End reports after a reset, 0.1 dBm. */
#define EM9305_EMUL_RX_RSSI_DEFAULT (-600)

/**
 * @brief Make EMSRC Receiver Test End report this packet count.
 * @param packets count, or a negative value to count from elapsed time
 *        (one packet every 625 us)
 */
void em9305_emul_set_rx_packets(int32_t packets);

/**
 * @brief Make EMSRC Transmitter Test End report this packet count after
 * packet TX.
 * @param packets count, or a negative value to count one packet per DTM
 *        interval of the running test
 */
void em9305_emul_set_tx_packets(int32_t packets);

/** @brief Make EMSRC Receiver Test End report this average RSSI, 0.1 dBm. */
void em9305_emul_set_rx_rssi(int16_t rssi_dbm_x10);

/** Size of the emulator's memory window for EMSMM read and write. */
#define EM9305_EMUL_MEM_SIZE 256

/**
 * @brief Seed the emulator's memory so EMSMM Read At Address returns it.
 * @param addr offset into the window, 0..EM9305_EMUL_MEM_SIZE-1
 * @param data bytes to store (clipped to the window)
 * @param len number of bytes
 */
void em9305_emul_set_mem(uint32_t addr, const uint8_t *data, uint8_t len);

/**
 * @brief Read back the emulator's memory window (what writes have left).
 * @param addr offset into the window
 * @param data at least @p len bytes
 * @param len number of bytes
 */
void em9305_emul_get_mem(uint32_t addr, uint8_t *data, uint8_t len);

/** @brief Seed the XO trim register (at EM9305_XO_TRIM_REG). */
void em9305_emul_set_xo_reg(uint32_t value);

/** @brief Read back the XO trim register. */
uint32_t em9305_emul_get_xo_reg(void);

#ifdef __cplusplus
}
#endif

#endif /* EM9305_EM9305_EMUL_H_ */
