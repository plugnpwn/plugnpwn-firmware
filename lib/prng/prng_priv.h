/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The first step of the seeding, for the library's test, which checks the hash of a seed's
 * bytes on its own.
 */

#ifndef PLUGNPWN_LIB_PRNG_PRNG_PRIV_H_
#define PLUGNPWN_LIB_PRNG_PRNG_PRIV_H_

#include <stddef.h>
#include <stdint.h>

/* The 64-bit FNV-1a hash of len bytes; data may be NULL when len is 0. */
uint64_t prng_hash(const uint8_t *data, size_t len);

#endif /* PLUGNPWN_LIB_PRNG_PRNG_PRIV_H_ */
