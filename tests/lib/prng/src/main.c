/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Known answers of the generator: from a state set directly, and from five seeds with the hash
 * and the state that each one gives. Then the draws below 1 and below 0.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <plugnpwn/prng.h>

#include "prng_priv.h"

/* A seed, the hash of its bytes, the state that it gives and the first outputs after it. */
struct seed_answer {
	const uint8_t *seed;
	size_t len;
	uint64_t hash;
	uint32_t state[4];
	uint32_t next[6];
};

/* Draws with one bound, one after the other. */
struct draw_run {
	uint32_t bound;
	size_t count;
	uint32_t values[8];
};

/* Runs of draws, in order, on one generator from a fresh seeding. */
struct draw_answer {
	const uint8_t *seed;
	size_t len;
	struct draw_run runs[2];
};

/* The bytes 00 to 3F, which the suite's setup writes: the seeds 00, 00 to 0F and 00 to 3F. */
static uint8_t counting[64];

static const uint8_t seed_3412[] = {0x34, 0x12};

static const struct seed_answer seed_answers[] = {
	{
		.seed = counting,
		.len = 1U,
		.hash = 0xAF63BD4C8601B7DFULL,
		.state = {0xB6E2E086U, 0x71B8262BU, 0xB755DBD9U, 0x2A20A505U},
		.next = {0xAF5AC87CU, 0x5416B2D8U, 0x7CB70647U, 0x686CB25AU, 0xC5FF939FU,
			 0xE4D75A2FU},
	},
	{
		.seed = seed_3412,
		.len = sizeof(seed_3412),
		.hash = 0x07EE9E07B4B1C883ULL,
		.state = {0xE4377C91U, 0xE4ED6C46U, 0x5AC617ABU, 0x9549C973U},
		.next = {0xDE04291CU, 0x76A86969U, 0x1C165E95U, 0xDE249D7DU, 0x2A281F05U,
			 0xFA4F0F06U},
	},
	{
		.seed = counting,
		.len = 16U,
		.hash = 0x7C84DC9477851775ULL,
		.state = {0x206939E1U, 0xA053264BU, 0xE19776AEU, 0x8130B5CBU},
		.next = {0x4EDD9810U, 0xBDBADE14U, 0x5ACCB199U, 0x885CD2C2U, 0x86605EF1U,
			 0x6079B1F5U},
	},
	{
		/* A seed of no byte: the hash is its start value. */
		.seed = NULL,
		.len = 0U,
		.hash = 0xCBF29CE484222325ULL,
		.state = {0x6BA4FF30U, 0xC3817C01U, 0xC0BC9316U, 0x100CDAACU},
		.next = {0xE1661A28U, 0x73EB6DADU, 0x8B7B37A7U, 0xD0A298D2U, 0x9AFE7993U,
			 0x28BAD018U},
	},
	{
		.seed = counting,
		.len = 64U,
		.hash = 0x8368214F77995EE5ULL,
		.state = {0x774AA4BEU, 0x218259C7U, 0x584CC86DU, 0xB706BB21U},
		.next = {0xF4E4006BU, 0x9EAA4344U, 0x764C7D4CU, 0xC37DBE24U, 0xA61BD3E6U,
			 0xC32A6E00U},
	},
};

static const struct draw_answer draw_answers[] = {
	{
		.seed = seed_3412,
		.len = sizeof(seed_3412),
		.runs = {{26U, 8U, {20U, 21U, 23U, 9U, 17U, 4U, 17U, 4U}}},
	},
	{
		/* 2^32 is a multiple of the bound: no output is passed over. */
		.seed = seed_3412,
		.len = sizeof(seed_3412),
		.runs = {{65536U, 4U, {10524U, 26985U, 24213U, 40317U}}},
	},
	{
		.seed = counting,
		.len = 16U,
		.runs = {{26U, 8U, {6U, 22U, 17U, 0U, 1U, 9U, 9U, 24U}}},
	},
	{
		/* Each draw below 1 takes one output, so the draws below 72 start at the fourth. */
		.seed = counting,
		.len = 16U,
		.runs = {{1U, 3U, {0U, 0U, 0U}}, {72U, 6U, {50U, 1U, 69U, 63U, 12U, 70U}}},
	},
};

static void *prng_suite_setup(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(counting); i++) {
		counting[i] = (uint8_t)i;
	}

	return NULL;
}

ZTEST_SUITE(prng, NULL, prng_suite_setup, NULL, NULL, NULL);

ZTEST(prng, test_next_from_set_state)
{
	static const uint32_t expected[] = {11520U,      0U,          5927040U,    70819200U,
					    2031721883U, 1637235492U, 1287239034U, 3734860849U,
					    3729100597U, 4258142804U};
	struct pnp_prng prng = {.s = {1U, 2U, 3U, 4U}};

	for (size_t i = 0; i < ARRAY_SIZE(expected); i++) {
		uint32_t out = pnp_prng_next(&prng);

		zassert_equal(out, expected[i], "output %zu is %u", i, out);
	}
}

ZTEST(prng, test_below_from_set_state)
{
	/*
	 * The threshold is 1294967296. Of the first twelve outputs the first four, the seventh and
	 * the eleventh fall below it, so the six draws end at outputs 5, 6, 8, 9, 10 and 12.
	 */
	static const uint32_t expected[] = {2031721883U, 1637235492U, 734860849U,
					    729100597U,  1258142804U, 2142557243U};
	static const size_t used[] = {5U, 6U, 8U, 9U, 10U, 12U};
	struct pnp_prng prng = {.s = {1U, 2U, 3U, 4U}};
	struct pnp_prng ref = prng;
	size_t taken = 0U;

	for (size_t i = 0; i < ARRAY_SIZE(expected); i++) {
		uint32_t value = pnp_prng_below(&prng, 3000000000U);

		zassert_equal(value, expected[i], "draw %zu is %u", i, value);

		/* The outputs are checked above: the reference only counts them. */
		while (taken < used[i]) {
			(void)pnp_prng_next(&ref);
			taken++;
		}
		zassert_mem_equal(prng.s, ref.s, sizeof(ref.s),
				  "draw %zu did not end at output %zu", i, used[i]);
	}
}

ZTEST(prng, test_seed_gives_hash_state_and_outputs)
{
	for (size_t i = 0; i < ARRAY_SIZE(seed_answers); i++) {
		const struct seed_answer *answer = &seed_answers[i];
		uint64_t hash = prng_hash(answer->seed, answer->len);
		struct pnp_prng prng;

		zassert_equal(hash, answer->hash, "seed of %zu bytes: hash 0x%016llx", answer->len,
			      hash);

		pnp_prng_seed(&prng, answer->seed, answer->len);
		zassert_mem_equal(prng.s, answer->state, sizeof(prng.s),
				  "seed of %zu bytes: state 0x%08x 0x%08x 0x%08x 0x%08x",
				  answer->len, prng.s[0], prng.s[1], prng.s[2], prng.s[3]);

		for (size_t j = 0; j < ARRAY_SIZE(answer->next); j++) {
			uint32_t out = pnp_prng_next(&prng);

			zassert_equal(out, answer->next[j],
				      "seed of %zu bytes: output %zu is 0x%08x", answer->len, j,
				      out);
		}
	}
}

ZTEST(prng, test_below_from_seed)
{
	for (size_t i = 0; i < ARRAY_SIZE(draw_answers); i++) {
		const struct draw_answer *answer = &draw_answers[i];
		struct pnp_prng prng;

		pnp_prng_seed(&prng, answer->seed, answer->len);

		for (size_t r = 0; r < ARRAY_SIZE(answer->runs); r++) {
			const struct draw_run *run = &answer->runs[r];

			for (size_t j = 0; j < run->count; j++) {
				uint32_t value = pnp_prng_below(&prng, run->bound);

				zassert_equal(value, run->values[j],
					      "case %zu: draw %zu below %u is %u", i, j, run->bound,
					      value);
			}
		}
	}
}

ZTEST(prng, test_below_one_is_zero_and_takes_one_output)
{
	struct pnp_prng prng = {.s = {1U, 2U, 3U, 4U}};
	struct pnp_prng ref = prng;

	/*
	 * Keep this state: its second output is 0, the threshold of a draw below 1, so the draws
	 * also show that an output equal to the threshold is taken.
	 */
	for (size_t i = 0; i < 3; i++) {
		uint32_t value = pnp_prng_below(&prng, 1U);

		zassert_equal(value, 0U, "draw %zu is %u", i, value);

		/* The reference takes the one output that the draw must have taken. */
		(void)pnp_prng_next(&ref);
		zassert_mem_equal(prng.s, ref.s, sizeof(ref.s),
				  "draw %zu did not take exactly one output", i);
	}
}

ZTEST(prng, test_below_zero_is_zero_and_takes_no_output)
{
	struct pnp_prng prng = {.s = {1U, 2U, 3U, 4U}};
	struct pnp_prng ref = prng;
	uint32_t value = pnp_prng_below(&prng, 0U);

	zassert_equal(value, 0U, "the draw is %u", value);
	zassert_mem_equal(prng.s, ref.s, sizeof(ref.s), "the draw took an output");
}
