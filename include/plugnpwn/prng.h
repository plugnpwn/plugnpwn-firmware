/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief A seeded generator of pseudo-random numbers.
 *
 * The generator is plain C: it allocates nothing, keeps no global state and
 * calls no kernel service. A seed fixes the whole sequence, the same on every
 * device and every host, so a run that starts from the same seed replays the
 * same numbers. It is not for keys or secrets: its purpose is variation that a
 * seed replays, and whoever knows the seed knows every number.
 *
 * The state is that of xoshiro128**. The seed reaches it through the 64-bit
 * FNV-1a hash of its bytes and two outputs of SplitMix64 started at the hash.
 */

#ifndef PLUGNPWN_PRNG_H_
#define PLUGNPWN_PRNG_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup pnp_prng Seeded pseudo-random numbers
 * @{
 */

/**
 * @brief The state of one generator.
 *
 * The caller provides the storage. pnp_prng_seed() gives the state its start
 * value, which is never four zeros: from four zeros the generator would give
 * zeros for ever.
 */
struct pnp_prng {
	/** The four words of the state, in the order of the algorithm's definition. */
	uint32_t s[4];
};

/**
 * @brief Start the sequence that belongs to a seed.
 *
 * The same bytes always start the same sequence. A seed may have any length,
 * none included.
 *
 * @param prng The generator.
 * @param seed The bytes of the seed; may be NULL when @p len is 0.
 * @param len Their number.
 */
void pnp_prng_seed(struct pnp_prng *prng, const uint8_t *seed, size_t len);

/**
 * @brief The next 32 bits of the sequence.
 *
 * @param prng The generator.
 *
 * @return The next output.
 */
uint32_t pnp_prng_next(struct pnp_prng *prng);

/**
 * @brief A number below a bound, each one equally likely.
 *
 * Takes outputs of pnp_prng_next() until one is at least 2^32 modulo @p bound,
 * and returns that one modulo @p bound: the outputs below that threshold would
 * make the small results more likely. It takes at least one output. For a
 * bound of at most 65,536 it takes a second one less often than once in 65,536
 * calls, and for a bound that is a power of two never.
 *
 * A bound of 0 is an error of the caller: no number fits it. The function then
 * returns 0 and takes no output.
 *
 * @param prng The generator.
 * @param bound The number of possible results.
 *
 * @return A number from 0 to @p bound - 1; 0 for a bound of 0.
 */
uint32_t pnp_prng_below(struct pnp_prng *prng, uint32_t bound);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* PLUGNPWN_PRNG_H_ */
