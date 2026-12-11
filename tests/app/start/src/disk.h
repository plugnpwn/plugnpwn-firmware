/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The test's disk "SD": absent, failing its initialisation, slow to
 * initialise, without a volume, or a FAT volume with or without the payload
 * file.
 */

#ifndef TEST_APP_START_DISK_H_
#define TEST_APP_START_DISK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Registers the disk. Once, before any other function. */
void disk_register(void);

/* The disk holds no volume: all its sectors read as zeros. */
void disk_prepare_empty(void);

/* A FAT volume; with a file, /inject.bin holds the @p len bytes of @p data. */
void disk_prepare_volume(bool with_file, const uint8_t *data, size_t len);

/*
 * How the next initialisations end: with @p err, after @p delay_ms and, when
 * @p gated, once disk_open_gate() was called. -ENODEV is the absent card.
 */
void disk_set_init(int err, int32_t delay_ms, bool gated);

/* Lets a gated initialisation go on. */
void disk_open_gate(void);

/* The uptime at which the first initialisation began, or -1 before it. */
int64_t disk_init_ms(void);

/* The initialisations and DEINITs that reached the disk since its last preparation. */
uint32_t disk_inits(void);
uint32_t disk_deinits(void);

/*
 * The stack that the thread of the latest DEINIT had used by then, and its
 * size. The card's thread gives the disk back last, so this is its peak.
 * Returns false before the first DEINIT since the preparation.
 */
bool disk_deinit_stack(size_t *used, size_t *size);

#endif /* TEST_APP_START_DISK_H_ */
