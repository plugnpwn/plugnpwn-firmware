/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * What the files of the start-up flow share. start.c runs the flow and the
 * payload, arms the device, and keeps the event object on which the runner
 * waits. card_read.c runs the card worker, which reads the card under its
 * deadline and lends the card for the first presentation. card_write.c holds
 * what the payload wants of its file on the card, and of the seed file, and
 * writes it when a host has the device configured, the bus is not suspended
 * and the firmware owns the card, a first seed only while the last report, if
 * any, let every key go. keyboard.c presents the personas, lends the card to
 * the host, looks at the set presented and waits for the host. port.c carries
 * out the payload's effects, and seed.c keeps the seed of the payload's draws
 * and their generator. led.c keeps the status LED's categories. storage.c
 * counts down the host's activity on the drive while a set with the drive is
 * configured, for the payload and the LED. button.c records the presses of
 * the device's button and keeps the payload's press variable.
 * locks.c keeps the host's lock keys as the host reports them, and their
 * saved state, and hands the changes to the capture. loot.c keeps the
 * exfiltration buffer and the capture of the lock keys.
 */

#ifndef PLUGNPWN_APP_START_PRIV_H_
#define PLUGNPWN_APP_START_PRIV_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <plugnpwn/card.h>
#include <plugnpwn/vm.h>

#include "start.h"

/* The card's disk, the mount point of its volume, and the payload's file on it. */
#define CARD_DISK  "SD"
#define CARD_MOUNT "/SD:"
#define CARD_PATH  CARD_MOUNT "/inject.bin"
/* The seed file: its first bytes seed the payload's draws. */
#define SEED_PATH  CARD_MOUNT "/seed.bin"
/* The loot file: the exfil statement's bytes and the captured lock keys. */
#define LOOT_PATH  CARD_MOUNT "/loot.bin"

/*
 * The most bytes of the seed file that the start reads, and the bytes of a
 * seed that a use makes.
 */
#define SEED_MAX  64U
#define SEED_MADE 16U

/* led.c */

/* The categories of the status LED, in rank order: the first is the highest. */
enum start_led_cat {
	/* Terminal: no card, or no payload on it. */
	START_LED_MISSING,
	/* Terminal: an invalid payload, or one that ended early. */
	START_LED_INVALID,
	/* From power-up to the card's result. */
	START_LED_BOOT,
	/* From the start of a change of persona until its presentation returns. */
	START_LED_ATTACKMODE,
	/*
	 * While a set is presented and not configured, and through the hold-off;
	 * in arming, without the hold-off.
	 */
	START_LED_ENUMERATION,
	/* In the host's storage countdown, from each read or write for its tail. */
	START_LED_STORAGE_TRANSFER,
	/* From each captured lock key bit for its tail. */
	START_LED_EXFILTRATING,
	/* While reports go out, and one blink period after the last. */
	START_LED_INJECTING,
	/* In the host's storage countdown, while time is left. */
	START_LED_STORAGE_ACTIVE,
	/* In the host's storage countdown, once it has run out. */
	START_LED_STORAGE_INACTIVE,
	/* While the runner steps, until the end or the payload's first LED command. */
	START_LED_PROCESSING,
	/* After the payload's end without a fault, without an LED command. */
	START_LED_IDLE,
	START_LED_COUNT,
};

void start_led_init(pnp_start_led_output_t led_output);
void start_led_open(enum start_led_cat cat);
void start_led_close(enum start_led_cat cat);
void start_led_latch(enum start_led_cat cat);
void start_led_user(enum pnp_vm_led led);
bool start_led_commanded(void);
void start_led_flag(uint16_t id, uint16_t value);
void start_led_running(bool running);
void start_led_waiting(bool waiting);
void start_led_injecting(bool sending);
void start_led_exfiltrating(void);
void start_led_arm(void);

/* card_read.c */

int64_t start_card_begin(bool read);
bool start_card_wait(int64_t read_start, struct pnp_card_result *res);
/*
 * The read of the seed file's first bytes, which the start made beside the
 * payload's: copies its result to @p res and returns the bytes, SEED_MAX of
 * room. Valid once start_card_wait() has returned true.
 */
const uint8_t *start_card_seed(struct pnp_card_result *res);
void start_card_word(bool lend);
void start_card_lend_wait_deadline(void);
void start_card_lend_wait(void);
bool start_card_lending(void);
bool start_card_lend_result(int *err);

/* card_write.c */

void start_write_image(uint8_t *buf, size_t size, size_t len, size_t head);
void start_write_hide(void);
void start_write_restore(void);
void start_write_keep(void);
void start_write_drop(void);
bool start_write_pending(void);
bool start_write_allowed(void);
/* May write: the predicate holds and the firmware owns the card. */
bool start_write_may(void);
/*
 * Writes the pending work, the payload file's intent then the seed file's
 * then the loot's bytes; @p lend_owed tells the loot's due rule whether a
 * lend is owed, @p force writes the loot's bytes whatever their age, @p loot
 * lets the call write them at all. Returns whether it made a card call.
 */
bool start_write_flush(bool lend_owed, bool force, bool loot);
/* The first seed that a use made: taken unless a hide holds or the seed file has work. */
void start_write_seed_first(void);
/* Arming's own call, after any leave of arming: gives up a first seed still pending. */
void start_write_seed_drop(void);
/* A first seed waits to be written. */
bool start_write_seed_pending(void);

/* keyboard.c */

/* The waits for the host, as the log names them. */
enum start_wait {
	/* The default keyboard, at the start or at a restart. */
	START_WAIT_FIRST,
	/* The set of an attack mode statement. */
	START_WAIT_STATEMENT,
	/* The set of a restore of the saved attack mode. */
	START_WAIT_RESTORE,
	/* The same set again, for a statement on the payload's file under a lent drive. */
	START_WAIT_WRITE,
};

/* A string of an identity, as the payload gave it. */
struct start_string {
	uint8_t len;
	uint16_t text[PNP_VM_STRING_MAX];
};

/* A persona: a mode and its identity, resolved from the payload's values and the defaults. */
struct start_identity {
	enum pnp_vm_mode mode;
	uint16_t vid;
	uint16_t pid;
	struct start_string manufacturer;
	struct start_string product;
	struct start_string serial;
};

void start_keyboard_init(void);
void start_identity_default(struct start_identity *id);
void start_identity_from(const struct pnp_vm_attackmode *mode, struct start_identity *id);
void start_present(const struct start_identity *id, enum start_wait kind);
void start_slot_save(void);
void start_slot_restore(void);
void start_leave_bus(void);
void start_usb_arm(void);
bool start_has_identity(void);
bool start_keyboard_presented(void);
bool start_drive_alone(void);
enum pnp_vm_mode start_persona(uint16_t *vid, uint16_t *pid);
void start_usb_look(void);
void start_usb_write(void);
bool start_keyboard_can_send(int64_t *deadline_ms);

/* port.c */

extern const struct pnp_vm_port start_port;
void start_release_keys(void);
/* No key is down at the host: the last report let every key go, or there was none. */
bool start_keys_up(void);

/* seed.c */

/* Takes the start's read of the seed file, before the machine's first step. */
void start_seed_take(void);
/* A draw below @p bound, from 1 to 65536: a use. */
uint32_t start_seed_random(uint32_t bound);
/* $_RANDOM_SEED: the seed's first two bytes, little-endian, or its one byte. A use. */
uint16_t start_seed_value(void);
/*
 * Fills @p bytes from the entropy source; true when it gave them. seed.c
 * defines it where the devicetree chooses an entropy device; an image without
 * one supplies it, or does not link.
 */
bool start_seed_source(uint8_t bytes[SEED_MADE]);
/* The seed's bytes for a write of the seed file; @p len is 0 while there is none yet. */
const uint8_t *start_seed_bytes(size_t *len);
/* The seed is the seed file's: read from it, or written to it since. */
bool start_seed_is_file(void);
/* A write of the seed file returned PNP_CARD_OK: the seed is the file's from now on. */
void start_seed_written(void);
/* The start found no seed file, or an empty one: a first seed may be written. */
bool start_seed_may_write(void);

/* storage.c */

void start_storage_command(bool read_write);
void start_storage_data(void);
void start_storage_configured(bool configured);
void start_storage_timeout(uint16_t ms);
uint16_t start_storage_left(void);
bool start_storage_active(void);

/* button.c */

/*
 * Takes the recorded presses, oldest first, up to the first that counts
 * against the cooldown given; true when one counted, which also sets the
 * press variable.
 */
bool start_button_next(uint16_t cooldown_ms);
/* Takes every recorded press, for no effect. */
void start_button_drop(void);
/* The presses that found the record full, since the start. */
uint32_t start_button_dropped(void);
uint16_t start_button_push(void);
void start_button_push_set(uint16_t value);

/* loot.c */

/* The exfil statement: the value's two bytes, little-endian; true when the buffer is full. */
bool start_loot_exfil(uint16_t value);
/* $_EXFIL_MODE_ENABLED written non-zero: the capture turns on. */
void start_loot_capture_on(void);
/* $_EXFIL_MODE_ENABLED written 0: the capture ends; true when it was on. */
bool start_loot_capture_end(void);
/* One captured bit; opens the LED for a bit that the capture took. */
void start_loot_bit(uint8_t bit);
/* The buffer holds a byte. */
bool start_loot_pending(void);
/* The pending bytes are due: half full, the flush time, a lend owed, a capture's end. */
bool start_loot_due(bool lend_owed);
/* The uptime at which the oldest pending byte is due; false when none is pending. */
bool start_loot_deadline(int64_t *deadline_ms);
/* Takes the pending bytes for a write: copies them out, clears the ended and "full now" flags. */
size_t start_loot_take(const uint8_t **bytes, int64_t *taken_ms);
/* After the card call: the stayed bytes move to the front and the count falls. */
void start_loot_written(size_t n, int64_t taken_ms);
/* At arming: the pending bytes are dropped and logged. */
void start_loot_drop(void);
/* Reads and clears the "full now" flag of the capture. */
bool start_loot_now_take(void);
/* The bytes dropped since the last write, for the log of the next write. */
uint32_t start_loot_dropped_take(void);

/* locks.c */

/* The listener of the host's output reports, in the device stack's thread. */
void start_locks_report(uint8_t leds, void *user_data);
/* Once a removal of a set has returned: three locks off until the next set's first report. */
void start_locks_reset(void);
/*
 * The variables of the lock keys by their offset from the first: Caps Lock,
 * Num Lock and Scroll Lock, the same three saved, then whether the host has
 * reported them since the chip's start. Each reads 0 or 1.
 */
uint16_t start_locks_read(uint16_t offset);
/* Copies the state to the saved state: three locks off while the set has no report. */
void start_locks_save(void);

/* start.c */

/* The deadline of a wait that only a wake ends. */
#define START_NO_DEADLINE INT64_MAX

/*
 * An end that the runner carries out: before the machine's next step, or once
 * the end of the payload is decided.
 */
enum start_request {
	START_REQUEST_NONE,
	/* Arming: no host configured the set presented, three times in a row. */
	START_REQUEST_NO_HOST,
	/*
	 * Arming: a press of the enabled button while the variable that a
	 * handler's definition sets is 0, or after a fault.
	 */
	START_REQUEST_BUTTON,
};

void start_request(enum start_request request);
bool start_requested(void);
void start_running(void);
void start_latch(enum pnp_start_error err);
void start_post_card(void);
/* After a piece of data that raised the host's activity: the runner's bit alone, with no event. */
void start_post_events(void);
void start_post_button(void);
void start_wait(int64_t deadline_ms);
void start_look(void);
/* Adds an event of a listener to the runner's pending set, for the next look. */
void start_event_add(enum pnp_vm_event event);

/*
 * The record of a card write, in RAM that the start of the chip neither
 * clears nor loads. It is valid while word holds START_MARK_WORD and check
 * its complement, from directly before a card write until it has returned: a
 * start that finds it valid follows a restart during a write.
 */
struct start_mark {
	uint32_t word;
	uint32_t check;
};

#define START_MARK_WORD 0x57524954U

extern struct start_mark start_mark;

void start_mark_valid(void);
void start_mark_clear(void);

#endif /* PLUGNPWN_APP_START_PRIV_H_ */
