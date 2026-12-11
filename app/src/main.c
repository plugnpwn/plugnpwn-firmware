/*
 * Copyright (c) 2021 Nordic Semiconductor ASA
 * Modifications Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/drivers/led.h>

#include <plugnpwn/status_led.h>

#include "start.h"

/* The two halves of the status LED. */
static struct pnp_status_led_leds leds = {
	.red = LED_DT_SPEC_GET(DT_ALIAS(pwm_led0)),
	.green = LED_DT_SPEC_GET(DT_ALIAS(pwm_led1)),
};

static int led_output(struct pnp_status_led_output *output)
{
	return pnp_status_led_leds_output(&leds, output);
}

int main(void)
{
	/* The flow has logged how it ended; the device stays as the flow left it. */
	(void)pnp_start_run(led_output);

	return 0;
}
