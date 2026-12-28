/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The rules of the button press test image that need no chip.
 *
 * Two counts say whether the running test has failed, and three facts say what the LED shows:
 * whether the board has two colours, whether the test has failed, and whether the button is
 * pressed. A check of the start that fails is a failure too, without a count: the image gives it
 * to the LED's rule as it is. The functions get everything as arguments and read no register and
 * no option of the image, so that they run anywhere, a test in emulation too.
 */

#ifndef PLUGNPWN_BRINGUP_BUTTON_VERDICT_H_
#define PLUGNPWN_BRINGUP_BUTTON_VERDICT_H_

#include <stdbool.h>
#include <stdint.h>

/** What the LED shows: whether each of the image's two PWM LEDs is lit. */
struct led_lit {
	/** pwm-led0: the red half of a two-colour LED, or a board's one LED. */
	bool red;
	/** pwm-led1: the green half of a two-colour LED. */
	bool green;
};

/**
 * @brief Whether the counts of the test make it a failure.
 *
 * @param crc_bad The passes over the table whose CRC differed from that of the first pass.
 * @param lost The events of the button that found the queue full.
 *
 * @retval true A count is not zero: a pass gave another CRC than the first, or an event was
 *              lost.
 * @retval false Both counts are zero.
 */
static inline bool verdict_failed(uint32_t crc_bad, uint32_t lost)
{
	return (crc_bad != 0U) || (lost != 0U);
}

/**
 * @brief What the LED shows.
 *
 * On a board with two colours: red alone once the test has failed, whatever the button does;
 * until then green alone while the button is pressed, and nothing while it is released. On a
 * board with one LED: that LED, the red member, while the button is pressed, failed or not, and
 * the green member never. In no case are both lit.
 *
 * @param two_colours Whether the board has a two-colour LED; else it has one LED.
 * @param failed Whether the test has failed.
 * @param pressed Whether the button is pressed.
 *
 * @return The LEDs that are lit.
 */
static inline struct led_lit verdict_led(bool two_colours, bool failed, bool pressed)
{
	struct led_lit lit = {.red = false, .green = false};

	if (!two_colours) {
		lit.red = pressed;
	} else if (failed) {
		lit.red = true;
	} else {
		lit.green = pressed;
	}

	return lit;
}

#endif /* PLUGNPWN_BRINGUP_BUTTON_VERDICT_H_ */
