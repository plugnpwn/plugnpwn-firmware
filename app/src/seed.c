/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The seed of the payload's draws, and the one generator that they come from.
 *
 * After a power-on the card worker reads the seed file's first bytes in the
 * session of the payload's read, and the runner takes that result here before
 * the machine's first step. A file of at least one byte gives the seed, its
 * first bytes up to SEED_MAX, and the generator is seeded at once: the same
 * file replays the same draws. No file, or a file of no byte, leaves no seed
 * yet, and so does a read that found the card or the file unusable. The start
 * of a payload that cannot run takes nothing.
 *
 * A use is a draw, which the machine makes for a random value and for each
 * gap while jitter is on, or a read of $_RANDOM_SEED. The first use that finds
 * no seed makes one of SEED_MADE bytes from the entropy source, or from the
 * clocks where the source fails, and seeds the generator; it makes no card
 * call and waits for nothing. Every later use finds the generator seeded, and
 * a restart of the payload changes nothing: its draws go on. A seed that a use
 * made stays in RAM only, so a start without a seed file makes a new seed at
 * each power-on.
 *
 * Only the runner's thread takes the result and makes the uses: the take from
 * the load of the payload, the uses from the machine's steps.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/entropy.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/card.h>
#include <plugnpwn/prng.h>

#include "start_priv.h"

LOG_MODULE_DECLARE(app, CONFIG_APP_LOG_LEVEL);

static uint8_t seed[SEED_MAX];
/* The bytes of the seed: 0 while there is none yet. */
static size_t seed_len;
static struct pnp_prng prng;

#if DT_HAS_CHOSEN(zephyr_entropy)
/* The devicetree's entropy device. The call comes in a step of the payload. */
bool start_seed_source(uint8_t bytes[SEED_MADE])
{
	const struct device *const dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_entropy));

	if (!device_is_ready(dev)) {
		return false;
	}

	return entropy_get_entropy(dev, bytes, SEED_MADE) == 0;
}
#endif

/*
 * Where the source fails: the cycle counter, the uptime in ticks and the cycle
 * counter again, each little-endian. The seed then depends on the moment of
 * the first use, and is as easy to guess as that moment.
 */
static void seed_from_clocks(uint8_t bytes[SEED_MADE])
{
	sys_put_le32(k_cycle_get_32(), &bytes[0]);
	sys_put_le64((uint64_t)k_uptime_ticks(), &bytes[4]);
	sys_put_le32(k_cycle_get_32(), &bytes[12]);
}

/* A use: the first that finds no seed makes one. */
static void seed_use(void)
{
	if (seed_len != 0U) {
		return;
	}

	if (!start_seed_source(seed)) {
		seed_from_clocks(seed);
		LOG_WRN("entropy source failed: the seed comes from the clocks");
	}

	seed_len = SEED_MADE;
	pnp_prng_seed(&prng, seed, seed_len);
	LOG_INF("seed of %u bytes made at the first use", SEED_MADE);
}

void start_seed_take(void)
{
	struct pnp_card_result res;
	const uint8_t *const head = start_card_seed(&res);

	if ((res.status == PNP_CARD_OK) && (res.len > 0U)) {
		seed_len = MIN(res.len, (size_t)SEED_MAX);
		memcpy(seed, head, seed_len);
		pnp_prng_seed(&prng, seed, seed_len);
		LOG_INF("seed of %zu bytes from the seed file", seed_len);
	} else if ((res.status == PNP_CARD_OK) || (res.status == PNP_CARD_NO_FILE)) {
		LOG_INF("no seed file, or an empty one: the first use makes a seed");
	} else {
		LOG_WRN("seed file not read: status %d, error %d", (int)res.status, res.err);
	}
}

uint32_t start_seed_random(uint32_t bound)
{
	seed_use();

	return pnp_prng_below(&prng, bound);
}

uint16_t start_seed_value(void)
{
	seed_use();

	/* A seed of one byte reads as that byte. */
	return (seed_len == 1U) ? seed[0] : sys_get_le16(seed);
}
