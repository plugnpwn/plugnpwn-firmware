/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TEST_SUPERVISOR_FAKES_H_
#define TEST_SUPERVISOR_FAKES_H_

#include <stdbool.h>
#include <stdint.h>

#include <plugnpwn/supervisor.h>

/* What reached the test's capture of the records. */
struct fake_capture {
	uint32_t calls;
	bool pre_kernel;
};

extern struct fake_capture fake_capture;

/* The records that the test's capture gives. */
extern const struct pnp_start_records fake_records;

#endif /* TEST_SUPERVISOR_FAKES_H_ */
