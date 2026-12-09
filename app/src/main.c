/*
 * Copyright (c) 2026 Avi Levi
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * EM9305 RF test application. All work happens in the "em9305" shell
 * command.
 */

#include <zephyr/kernel.h>

#include <em9305/em9305.h>

int main(void)
{
	struct em9305_status st;
	int ret;

	ret = em9305_init();
	if (ret != 0) {
		printk("EM9305 not ready (%d)\n", ret);
		return 0;
	}

	em9305_get_status(&st);
	printk("EM9305 RF test ready: channel %u (%u MHz), %d dBm. Type \"em9305 help\".\n",
	       st.ch_idx, st.freq_mhz, st.tx_power_dbm);

	return 0;
}
