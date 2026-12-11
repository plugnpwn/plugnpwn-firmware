/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The start-up flow of the firmware.
 *
 * The flow connects the device to the host early, reads the payload from the
 * card while the host waits, presents the payload's keyboard identity and runs
 * the payload, a PnP Script image, as a keyboard. The status LED shows each
 * stage, and a terminal indication when the device has stopped.
 */

#ifndef PLUGNPWN_APP_START_H_
#define PLUGNPWN_APP_START_H_

#include <plugnpwn/status_led.h>

/** How the flow ended. */
enum pnp_start_end {
	/** The payload ran to its end. */
	PNP_START_COMPLETE,
	/** No card, a card that could not be read, or a read past its deadline or its cap. */
	PNP_START_NO_CARD,
	/** No FAT volume, or no payload file on it. */
	PNP_START_NO_PAYLOAD,
	/** The image was refused, or it ended before any identity was presented. */
	PNP_START_INVALID,
	/** The payload ended early, after an identity was presented. */
	PNP_START_EARLY_END,
	/** The host did not take the keyboard three times in a row. */
	PNP_START_GAVE_UP,
	/** The host kept the bus suspended longer than the limit. */
	PNP_START_SUSPENDED,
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
 * @brief Run the start-up flow.
 *
 * Called once per boot, from a preemptible thread, which becomes the payload's
 * runner. It first connects the device to the host. It returns when the
 * payload has ended or the device has stopped; the device stays as the flow
 * left it, and the LED keeps showing its state.
 *
 * @param led_output Makes the output of the status LED, after the early
 *                   connect.
 *
 * @return How the flow ended.
 */
enum pnp_start_end pnp_start_run(pnp_start_led_output_t led_output);

#endif /* PLUGNPWN_APP_START_H_ */
