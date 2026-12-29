/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The test's disk "SD": absent, failing its initialisation, slow to
 * initialise, without a volume, or a FAT volume with or without the payload
 * file, and with or without the seed file. A run of initialisations can end
 * otherwise than the others: the card that a lend finds missing, or slow, or
 * a card that fails both tries of one call; and one write can fail. After an
 * initialisation that found no card the status reports no medium, and after
 * any other failure not initialised, as for a card that is there. The disk
 * counts its initialisations, its releases, its reads and its writes, and for
 * each write whether the flow's record of a card write was valid. A case
 * changes the seed file without a count moving.
 */

#ifndef TEST_APP_START_DISK_H_
#define TEST_APP_START_DISK_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The disk's sectors: their size, and their number. */
#define DISK_SECTOR_SIZE  512U
#define DISK_SECTOR_COUNT 128U

/* Registers the disk. Once, before any other function. */
void disk_register(void);

/* The disk holds no volume: all its sectors read as zeros. */
void disk_prepare_empty(void);

/* A FAT volume; with a file, /inject.bin holds the @p len bytes of @p data. */
void disk_prepare_volume(bool with_file, const uint8_t *data, size_t len);

/*
 * How the next initialisations end: with @p err, after @p delay_ms and, for
 * the first since the preparation when @p gated, once disk_open_gate() was
 * called. -ENODEV is the absent card, whose status reports no medium.
 */
void disk_set_init(int err, int32_t delay_ms, bool gated);

/*
 * The @p nth initialisation since the preparation, counted from 1, ends with
 * @p err after @p delay_ms instead.
 */
void disk_set_init_at(uint32_t nth, int err, int32_t delay_ms);

/*
 * The @p count initialisations from the @p nth since the preparation, counted
 * from 1, end with @p err after @p delay_ms instead.
 */
void disk_set_init_from(uint32_t nth, uint32_t count, int err, int32_t delay_ms);

/* Lets a gated initialisation go on. */
void disk_open_gate(void);

/* The uptime at which the first initialisation began, or -1 before it. */
int64_t disk_init_ms(void);

/* The initialisations and DEINITs that reached the disk since its last preparation. */
uint32_t disk_inits(void);
uint32_t disk_deinits(void);

/*
 * The reads of sectors that reached the disk since its last preparation, and
 * the uptime at which the first of them came, or -1 before it.
 */
uint32_t disk_reads(void);
int64_t disk_first_read_ms(void);

/*
 * The stack that the card worker had used at its first DEINIT since the
 * preparation, the release at the end of its read, and the stack's size: the
 * read's peak. Returns false before that DEINIT.
 */
bool disk_deinit_stack(size_t *used, size_t *size);

/* The @p nth write of sectors since the preparation, counted from 1, fails with @p err. */
void disk_set_write_fail(uint32_t nth, int err);

/*
 * The @p nth write of sectors since the preparation, counted from 1, waits
 * until disk_open_write_gate() is called: the card call then runs while the
 * case goes on.
 */
void disk_set_write_gate(uint32_t nth);

/* Lets a gated write go on. */
void disk_open_write_gate(void);

/*
 * The writes of sectors that reached the disk since its last preparation,
 * those during which the record of a card write was valid, and the uptimes at
 * which the first and the latest came, or -1 before the first.
 */
uint32_t disk_writes(void);
uint32_t disk_marked_writes(void);
int64_t disk_first_write_ms(void);
int64_t disk_last_write_ms(void);

/*
 * Reads /inject.bin from the sectors as they are, without the disk access
 * layer: no count changes, and the read works while the drive is lent. Copies
 * the file to @p buf, which holds @p size bytes, and its length to @p len.
 *
 * @retval 0 The file is there.
 * @retval -ENOENT No such file.
 */
int disk_file_read(uint8_t *buf, size_t size, size_t *len);

/* Reads /seed.bin in the same way. */
int disk_seed_read(uint8_t *buf, size_t size, size_t *len);

/* Reads /loot.bin in the same way. */
int disk_loot_read(uint8_t *buf, size_t size, size_t *len);

/*
 * Puts /seed.bin with the @p len bytes of @p data on the volume, a file of no
 * byte for a @p len of 0, through the sectors as they are: no count changes.
 * Only while the flow makes no card call and the drive is not lent, as the
 * file system of the tree caches nothing from one mount to the next.
 */
void disk_seed_put(const uint8_t *data, size_t len);

/* Takes /seed.bin off the volume in the same way. */
void disk_seed_remove(void);

/*
 * With @p unreadable, every read of the sectors of the first cluster of
 * /seed.bin, as the file is now, fails with -EIO, and reaches the disk's count
 * of reads as any read does; without it, they read again.
 */
void disk_seed_unreadable(bool unreadable);

#endif /* TEST_APP_START_DISK_H_ */
