/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/* Reads one file of the card in the board's microSD socket and prints the result. */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#include <plugnpwn/card.h>

int main(void)
{
	struct pnp_card_result res;

	pnp_card_read("SD", "/SD:", "/SD:/FILE.BIN", &res);
	printk("card: status %d, error %d, %zu bytes\n", (int)res.status, res.err, res.len);

	return 0;
}
