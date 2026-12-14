/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <stdint.h>

#include <plugnpwn/prng.h>

#include "prng_priv.h"

/* The 64-bit FNV-1a hash: its start value and its prime. */
#define PRNG_FNV_START 0xCBF29CE484222325ULL
#define PRNG_FNV_PRIME 0x100000001B3ULL

/* SplitMix64: the step of its state and the two multipliers of its output. */
#define PRNG_SPLITMIX_STEP  0x9E3779B97F4A7C15ULL
#define PRNG_SPLITMIX_MUL_1 0xBF58476D1CE4E5B9ULL
#define PRNG_SPLITMIX_MUL_2 0x94D049BB133111EBULL

uint64_t prng_hash(const uint8_t *data, size_t len)
{
	uint64_t h = PRNG_FNV_START;

	for (size_t i = 0; i < len; i++) {
		h ^= data[i];
		h *= PRNG_FNV_PRIME;
	}

	return h;
}

/* The next output of SplitMix64, whose state is *x. */
static uint64_t prng_splitmix(uint64_t *x)
{
	uint64_t z;

	*x += PRNG_SPLITMIX_STEP;
	z = *x;
	z = (z ^ (z >> 30)) * PRNG_SPLITMIX_MUL_1;
	z = (z ^ (z >> 27)) * PRNG_SPLITMIX_MUL_2;

	return z ^ (z >> 31);
}

void pnp_prng_seed(struct pnp_prng *prng, const uint8_t *seed, size_t len)
{
	uint64_t x = prng_hash(seed, len);
	uint64_t a = prng_splitmix(&x);
	uint64_t b = prng_splitmix(&x);

	/*
	 * Never four zeros, which the step would keep for ever: the output of SplitMix64 is a
	 * one-to-one function of its state that gives 0 only for 0, and the two states differ.
	 */
	prng->s[0] = (uint32_t)a;
	prng->s[1] = (uint32_t)(a >> 32);
	prng->s[2] = (uint32_t)b;
	prng->s[3] = (uint32_t)(b >> 32);
}

static uint32_t prng_rotl(uint32_t x, unsigned int k)
{
	return (x << k) | (x >> (32U - k));
}

/* The step of xoshiro128**. */
uint32_t pnp_prng_next(struct pnp_prng *prng)
{
	uint32_t *s = prng->s;
	uint32_t result = prng_rotl(s[1] * 5U, 7U) * 9U;
	uint32_t t = s[1] << 9;

	s[2] ^= s[0];
	s[3] ^= s[1];
	s[1] ^= s[2];
	s[0] ^= s[3];
	s[2] ^= t;
	s[3] = prng_rotl(s[3], 11U);

	return result;
}

uint32_t pnp_prng_below(struct pnp_prng *prng, uint32_t bound)
{
	uint32_t threshold;
	uint32_t r;

	if (bound == 0U) {
		return 0U;
	}

	/* 2^32 modulo bound: the outputs below it would make the small results more likely. */
	threshold = (0U - bound) % bound;

	do {
		r = pnp_prng_next(prng);
	} while (r < threshold);

	return r % bound;
}
