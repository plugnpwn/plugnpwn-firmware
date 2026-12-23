/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The start-up flow of the firmware.
 *
 * The flow connects the device to the host early and reads the cause of the
 * start. After a power-on it reads the payload file, inject.bin, and the
 * first bytes of the seed file, seed.bin, from the card while the host
 * waits, and runs the payload, a PnP Script image. What the device presents
 * to the host is the payload's choice: the keyboard, the drive, which lends
 * the card to the host, both, or nothing; a payload that does not choose
 * first gets the keyboard. Every other start, a power-on after a restart
 * during a card write, and a payload that cannot run or finds no host arm
 * the device. The flow recognises a restart during a card write by a record
 * in RAM, and so only where the RAM keeps its content through that restart:
 * elsewhere such a start is a power-on like any other, and the flow runs the
 * payload that it finds on the card.
 * A press of the button counts unless it comes within the payload's cooldown
 * of the last press that counted, and one that counts sets the payload's
 * press variable. A press that counts while the payload waits for the button
 * ends that wait, also with the button disabled, and does nothing more.
 * Otherwise, while the payload has the button enabled, the press asks for
 * the payload's handler, also after the payload's end, or, while the variable
 * that a handler's definition sets is 0 or after a fault, takes the button's
 * default action: it arms the device as well.
 * The flow answers the payload's reads of the variables that describe the
 * current persona, of the host's request count, of the storage time-out, with
 * the time left, of the storage activity, of the press variable, of the seed
 * of its draws, and of the host's lock keys, off until the host reports them
 * to the set presented, their saved state and whether the host has reported
 * them since the start; it saves the lock keys at the payload's request.
 * A wait of the payload for a lock key, for the button, for the host's next
 * command to the drive or for the end of its activity there holds the payload
 * until that event comes, unless the host is inactive already at a wait for
 * the end; an event during the statements before the wait does not end it.
 * During a wait for anything but the button, the payload's handler can run.
 * Every draw of the payload, a random value or a gap while jitter is on,
 * comes from one generator of seeded pseudo-random numbers, which a restart
 * of the payload does not start again. The seed file's first bytes, up to
 * 64, seed it before the payload's first step, so the same file replays the
 * same draws. Without them the first use, a draw or a read of the seed, makes
 * a seed of 16 bytes from the entropy source, or from the clocks where the
 * source fails. Where the card had no seed file, or an empty one, the flow
 * writes that seed to it once a host has the device configured, the bus is
 * not suspended, the flow owns the card and the keyboard's last report, if
 * any, let every key go, unless the read of one byte directly before the
 * write finds a byte in the seed file or fails otherwise than finding no
 * file; a hide of the payload's file gives that write up until a restore,
 * and arming gives it up unless a leave of a set that arming makes has made
 * it. A hide and a restore of the payload's file take the seed file along
 * where the seed is the file's.
 * The payload's exfil statement appends its value's two bytes, little-endian,
 * to the exfiltration buffer in RAM, and a write of $_EXFIL_MODE_ENABLED other
 * than 0 turns on the capture of the host's lock keys into the same buffer: a
 * Caps Lock change is a 0 bit, a Num Lock change a 1 bit, packed from the most
 * significant bit of a byte down, and Scroll Lock or the first report of a set
 * gives no bit. The buffer's bytes are appended to loot.bin at the root of the
 * card while a host has the device configured, the bus is not suspended and
 * the host does not have the card: at the card writer's own points, when the
 * buffer is at least half full, when its oldest byte is old enough, when a
 * capture has ended, and when a lend of the drive is owed; a capture that
 * fills the buffer under a lent drive is written by the drive leaving and
 * presenting again. A buffer that is full drops new bytes and counts them.
 * The status LED has an exfiltrating category, opened by each captured bit.
 * The flow reports its state and the error that it latched. The status LED
 * shows each stage, and a terminal indication when the payload could not run
 * or ended early, or when no card could be lent to the host. While a host has
 * a set with the drive configured, the LED also shows the host's activity on
 * the drive: red until the storage time-out has passed since the latest of
 * the configuration, the host's last command, the last piece of data that a
 * read or write of the host moved and the payload's last write of the
 * time-out, then green, and a red and green blink for 200 ms from each read
 * or write of the host and from each piece of data that it moves.
 */

#ifndef PLUGNPWN_APP_START_H_
#define PLUGNPWN_APP_START_H_

#include <zephyr/toolchain.h>

#include <plugnpwn/status_led.h>

/** The state of the flow. */
enum pnp_start_state {
	/** From the start until the payload's first identity is decided. */
	PNP_START_BOOT,
	/**
	 * The payload runs: its first identity is decided, and the runner steps
	 * the machine. After the payload's end, the state comes back while the
	 * runner steps the machine again for the payload's button handler.
	 */
	PNP_START_RUNNING,
	/**
	 * The payload has ended after its first identity: at its end, or by a
	 * fault, such as a statement that this firmware cannot carry out. The
	 * runner does not step the machine. A press that runs the payload's
	 * button handler turns the state back to #PNP_START_RUNNING until the
	 * payload has ended again.
	 */
	PNP_START_COMPLETE,
	/**
	 * The device is armed: the start was not a power-on, the power-on
	 * followed a restart during a card write, the start found an error, the
	 * payload ended before its first identity, no host configured the set
	 * presented three times in a row, or a press of the button took its
	 * default action. The payload does not run again.
	 * The flow recognises a restart during a card write by a record in RAM,
	 * and so only where the RAM keeps its content through that restart:
	 * elsewhere a power-on after it is one like any other, and the flow runs
	 * the payload that it finds on the card. An armed device presents the
	 * drive alone with the default identity, with the card lent to the host
	 * whenever it can be lent, until the power goes; when that presentation
	 * fails, it presents nothing. A lend that fails in this state latches
	 * #PNP_START_ERROR_NO_CARD when it ends, so a reader that finds the state
	 * with no error may find that error later.
	 */
	PNP_START_ARMING,
};

/** The error that the flow latched. The first one holds until the power goes. */
enum pnp_start_error {
	/** No error. */
	PNP_START_ERROR_NONE,
	/**
	 * No card, a card that could not be read, or a read past its deadline or
	 * its cap; in arming, also a card that could not be lent to the host.
	 */
	PNP_START_ERROR_NO_CARD,
	/** No FAT volume, or no payload file on it. */
	PNP_START_ERROR_NO_PAYLOAD,
	/** The payload file was refused, or the payload faulted. */
	PNP_START_ERROR_INVALID,
};

/**
 * @brief Make the output that drives the status LED.
 *
 * @param[out] output The output.
 *
 * @retval 0 The output is ready.
 * @retval -errno The flow runs without the LED.
 */
typedef int (*pnp_start_led_output_t)(struct pnp_status_led_output *output);

/**
 * @brief Read the state of the flow.
 *
 * May be called from any thread, also before pnp_start_run().
 *
 * @return The state: #PNP_START_BOOT until the flow has decided the payload's
 *         first identity or armed the device.
 */
enum pnp_start_state pnp_start_state(void);

/**
 * @brief Read the error that the flow latched.
 *
 * May be called from any thread, also before pnp_start_run().
 *
 * @return The first error latched, or #PNP_START_ERROR_NONE. In
 *         #PNP_START_ARMING a lend that fails can latch
 *         #PNP_START_ERROR_NO_CARD after the state was entered.
 */
enum pnp_start_error pnp_start_error(void);

/**
 * @brief Run the start-up flow.
 *
 * Called once per boot, from a preemptible thread, which becomes the payload's
 * runner. It first connects the device to the host. The runner carries out a
 * hide and a restore of the payload's file on the card, with the seed file
 * where the seed is the file's, while a host has the device configured and
 * the bus is not suspended, after it has taken the card back from the host
 * where the drive holds it, and keeps the request otherwise. It never
 * returns: once the payload has ended or the device has armed, the thread
 * goes on following the bus for the status LED, writes what the payload left
 * pending when it may, after the payload's end takes the presses of the
 * button, which end a wait of the payload's handler for the button, run the
 * handler or arm the device, and delivers the events that the handler waits
 * for, and in arming lends the card to the host, for as long as the device is
 * powered. While the payload runs, a wait of the payload holds the runner
 * until its event, the handler or a request for an end.
 *
 * @param led_output Makes the output of the status LED, after the early
 *                   connect.
 */
FUNC_NORETURN void pnp_start_run(pnp_start_led_output_t led_output);

#endif /* PLUGNPWN_APP_START_H_ */
