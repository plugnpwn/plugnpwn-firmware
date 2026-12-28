/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief The decision of a start of the start records image.
 *
 * Whether a start runs the build's action follows from the image's record and the cause of the
 * start. The functions get everything as arguments, the build's option included, and read no
 * register, so that they run anywhere, a test in emulation too.
 */

#ifndef PLUGNPWN_BRINGUP_START_CAUSE_DECISION_H_
#define PLUGNPWN_BRINGUP_START_CAUSE_DECISION_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/sys/util.h>

#include <plugnpwn/supervisor.h>

/** The actions, by the code that the record carries for each. */
enum action {
	ACTION_NONE = 0,
	ACTION_PANIC = 1,
	ACTION_HANG = 2,
	ACTION_REBOOT = 3,
	ACTION_RESTART = 4,
};

/** The magic in the upper half of a record. */
#define RECORD_MAGIC      0xB34CU
/** The field of the magic. */
#define RECORD_MAGIC_MASK GENMASK(31, 16)
/** The field of the action's code. */
#define RECORD_CODE_MASK  GENMASK(15, 8)
/** The field of the count of the action's runs. */
#define RECORD_COUNT_MASK GENMASK(7, 0)

/**
 * @brief The count of a record of an action.
 *
 * @param record A value of the register that holds the record.
 * @param action The build's action.
 *
 * @return The count field when @p record holds the magic and the code of @p action, else 0: a
 *         value that is no record of this action counts zero.
 */
static inline uint32_t record_count(uint32_t record, enum action action)
{
	bool ours = (FIELD_GET(RECORD_MAGIC_MASK, record) == RECORD_MAGIC) &&
		    (FIELD_GET(RECORD_CODE_MASK, record) == (uint32_t)action);

	return ours ? (uint32_t)FIELD_GET(RECORD_COUNT_MASK, record) : 0U;
}

/**
 * @brief The record of an action and the count of its runs.
 *
 * @param action The build's action.
 * @param count The count of its runs, 255 at most.
 *
 * @return The value that the register takes.
 */
static inline uint32_t record_make(enum action action, uint32_t count)
{
	return (uint32_t)(FIELD_PREP(RECORD_MAGIC_MASK, RECORD_MAGIC) |
			  FIELD_PREP(RECORD_CODE_MASK, (uint32_t)action) |
			  FIELD_PREP(RECORD_COUNT_MASK, count));
}

/**
 * @brief Whether a cause lets an action run for the first time.
 *
 * @param cause The cause of the start.
 * @param after_other Whether the causes other and debug let it run too.
 *
 * @retval true The cause is power or update, or with @p after_other other or debug.
 * @retval false Any other cause.
 */
static inline bool first_run_cause(enum pnp_start_cause cause, bool after_other)
{
	bool first = (cause == PNP_START_CAUSE_POWER) || (cause == PNP_START_CAUSE_UPDATE);

	/* For a board whose power-on the library reads as other or debug. */
	if (after_other && ((cause == PNP_START_CAUSE_OTHER) || (cause == PNP_START_CAUSE_DEBUG))) {
		first = true;
	}

	return first;
}

/**
 * @brief The decision of a start.
 *
 * One branch per row of the table in the image's README, in its order: the first row that
 * matches decides, and no other start acts.
 *
 * @param action The build's action.
 * @param count The count of its record, as record_count() gives it.
 * @param cause The cause of the start.
 * @param after_other Whether the causes other and debug let an action run for the first time.
 * @param[out] why The reason when the start does not act: not_configured, cause or record. Left
 *                 as it was when the start acts.
 *
 * @retval 0 The start does not act.
 * @retval 1 The action's first run: the record takes the count 1.
 * @retval 2 The second run of the panic, in a start that followed its fault: the record takes
 *           the count 2.
 */
static inline uint32_t decide(enum action action, uint32_t count, enum pnp_start_cause cause,
			      bool after_other, const char **why)
{
	uint32_t next = 0U;

	if (action == ACTION_NONE) {
		*why = "not_configured";
	} else if ((count == 0U) && first_run_cause(cause, after_other)) {
		next = 1U;
	} else if (count == 0U) {
		*why = "cause";
	} else if ((action == ACTION_PANIC) && (count == 1U) && (cause == PNP_START_CAUSE_FAULT)) {
		next = 2U;
	} else if ((action == ACTION_PANIC) && (count == 1U)) {
		*why = "cause";
	} else {
		*why = "record";
	}

	return next;
}

#endif /* PLUGNPWN_BRINGUP_START_CAUSE_DECISION_H_ */
