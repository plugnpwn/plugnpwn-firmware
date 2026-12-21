/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The button of the test: a device that the devicetree chooses as the
 * device's button, whose key events the test reports itself, as the button's
 * driver reports them, in the caller's thread.
 */

#ifndef TEST_APP_START_FAKE_BUTTON_H_
#define TEST_APP_START_FAKE_BUTTON_H_

/* A press: the key event with the value 1. */
void fake_button_press(void);

/* A release: the key event with the value 0. */
void fake_button_release(void);

#endif /* TEST_APP_START_FAKE_BUTTON_H_ */
