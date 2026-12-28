/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The decision of a start of the start records image. The cases hold the decision's table in
 * their own terms, row by row in its order, and compare the image's decision with it for every
 * action, every count, every cause of the library and both values of the option. They check the
 * record's layout by literal values, and that the record and the cause each bound the runs of an
 * action.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <plugnpwn/supervisor.h>

#include "decision.h"

/* The record's magic and the highest count of its field, as its layout gives them. */
#define MAGIC     0xB34CU
#define COUNT_MAX 255U

/* More runs than any chain of starts may have: a walk along a chain stops there. */
#define CHAIN_LIMIT 4U

/* The text of a start in a failure's message, and its arguments. */
#define START_FMT     "action %d count %u cause %d option %d"
#define START_ARGS(s) (int)(s)->action, (s)->count, (int)(s)->cause, (int)(s)->after_other

/* What the decision must leave in its reason when the start acts. */
static const char sentinel[] = "sentinel";

/* Every action, none included. */
static const enum action actions[] = {
	ACTION_NONE, ACTION_PANIC, ACTION_HANG, ACTION_REBOOT, ACTION_RESTART,
};

/* Every cause of the library. */
static const enum pnp_start_cause causes[] = {
	PNP_START_CAUSE_OTHER, PNP_START_CAUSE_UPDATE,   PNP_START_CAUSE_RESTART,
	PNP_START_CAUSE_DEBUG, PNP_START_CAUSE_WATCHDOG, PNP_START_CAUSE_POWER,
	PNP_START_CAUSE_FAULT,
};

/* Both values of the option that lets the causes other and debug start a first run. */
static const bool options[] = {false, true};

/* The code of each action that has a record, as the record's layout gives it. */
static const struct {
	enum action action;
	uint32_t code;
} codes[] = {
	{ACTION_PANIC, 1U},
	{ACTION_HANG, 2U},
	{ACTION_REBOOT, 3U},
	{ACTION_RESTART, 4U},
};

/* One start, as the decision sees it. */
struct start {
	enum action action;
	uint32_t count;
	enum pnp_start_cause cause;
	bool after_other;
};

/*
 * One row of the table: its condition, the count that the record takes when the start acts (0
 * when it does not) and the reason of a start that does not act.
 */
struct row {
	bool (*matches)(const struct start *start);
	uint32_t next;
	const char *why;
};

/* The build's action is none. */
static bool row_none(const struct start *start)
{
	return start->action == ACTION_NONE;
}

/* Count 0, and the cause is power or update, or with the option other or debug. */
static bool row_first_run(const struct start *start)
{
	bool power_or_update =
		(start->cause == PNP_START_CAUSE_POWER) || (start->cause == PNP_START_CAUSE_UPDATE);
	bool other_or_debug =
		(start->cause == PNP_START_CAUSE_OTHER) || (start->cause == PNP_START_CAUSE_DEBUG);

	return (start->count == 0U) && (power_or_update || (start->after_other && other_or_debug));
}

/* Count 0 otherwise. */
static bool row_count_zero(const struct start *start)
{
	return start->count == 0U;
}

/* The action is panic, count 1, and the cause is fault. */
static bool row_panic_after_fault(const struct start *start)
{
	return (start->action == ACTION_PANIC) && (start->count == 1U) &&
	       (start->cause == PNP_START_CAUSE_FAULT);
}

/* The action is panic, count 1, another cause. */
static bool row_panic_other_cause(const struct start *start)
{
	return (start->action == ACTION_PANIC) && (start->count == 1U);
}

/* Anything else. */
static bool row_anything_else(const struct start *start)
{
	ARG_UNUSED(start);

	return true;
}

/* The decision's table, in its order: the first row that matches decides. */
static const struct row table[] = {
	{.matches = row_none, .next = 0U, .why = "not_configured"},
	{.matches = row_first_run, .next = 1U, .why = NULL},
	{.matches = row_count_zero, .next = 0U, .why = "cause"},
	{.matches = row_panic_after_fault, .next = 2U, .why = NULL},
	{.matches = row_panic_other_cause, .next = 0U, .why = "cause"},
	{.matches = row_anything_else, .next = 0U, .why = "record"},
};

static const struct row *row_of(const struct start *start)
{
	const struct row *row = NULL;

	ARRAY_FOR_EACH(table, i) {
		if (table[i].matches(start)) {
			row = &table[i];
			break;
		}
	}

	return row;
}

/* A value of the record's register, from its three fields. */
static uint32_t value_of(uint32_t magic, uint32_t code, uint32_t count)
{
	return (magic << 16) | (code << 8) | count;
}

/* The decision of a start, with the sentinel in its reason before the call. */
static uint32_t decide_start(const struct start *start, const char **why)
{
	*why = sentinel;

	return decide(start->action, start->count, start->cause, start->after_other, why);
}

/* Calls a check for every action, every count, every cause and both values of the option. */
static void for_each_start(void (*check)(const struct start *start))
{
	struct start start;

	ARRAY_FOR_EACH(actions, a) {
		for (uint32_t count = 0U; count <= COUNT_MAX; count++) {
			ARRAY_FOR_EACH(causes, c) {
				ARRAY_FOR_EACH(options, o) {
					start.action = actions[a];
					start.count = count;
					start.cause = causes[c];
					start.after_other = options[o];
					check(&start);
				}
			}
		}
	}
}

/* The runs that an action may have from a power-on: the panic two, another action one. */
static uint32_t most_runs(enum action action)
{
	uint32_t most;

	if (action == ACTION_NONE) {
		most = 0U;
	} else if (action == ACTION_PANIC) {
		most = 2U;
	} else {
		most = 1U;
	}

	return most;
}

/*
 * The runs of the longest chain of starts from the register's reset value, when the record
 * survives every reset: each start has the first cause that makes it act, if one does. The walk
 * stops at CHAIN_LIMIT runs.
 */
static uint32_t longest_chain(enum action action, bool after_other)
{
	uint32_t record = 0U;
	uint32_t runs = 0U;
	bool acted = true;

	while (acted && (runs < CHAIN_LIMIT)) {
		acted = false;

		ARRAY_FOR_EACH(causes, c) {
			const char *why = sentinel;
			uint32_t next = decide(action, record_count(record, action), causes[c],
					       after_other, &why);

			if (next != 0U) {
				record = record_make(action, next);
				runs++;
				acted = true;
				break;
			}
		}
	}

	return runs;
}

static void check_table(const struct start *start)
{
	const struct row *row = row_of(start);
	const char *why;
	uint32_t next = decide_start(start, &why);

	zassert_not_null(row, START_FMT ": no row", START_ARGS(start));
	zassert_equal(next, row->next, START_FMT ": count %u, the table's %u", START_ARGS(start),
		      next, row->next);

	if (row->why != NULL) {
		zassert_str_equal(why, row->why, START_FMT ": why=%s, the table's %s",
				  START_ARGS(start), why, row->why);
	} else {
		zassert_equal_ptr(why, sentinel, START_FMT ": why=%s on a start that acts",
				  START_ARGS(start), why);
	}
}

static void check_bound(const struct start *start)
{
	const char *why;
	uint32_t next = decide_start(start, &why);

	if (next != 0U) {
		zassert_equal(next, start->count + 1U, START_FMT ": count %u", START_ARGS(start),
			      next);
		zassert_true(next <= 2U, START_FMT ": count %u", START_ARGS(start), next);

		if (start->action != ACTION_PANIC) {
			zassert_true(next <= 1U, START_FMT ": count %u", START_ARGS(start), next);
		}
	}
}

ZTEST(start_cause_decision, test_decide_follows_table)
{
	for_each_start(check_table);
}

ZTEST(start_cause_decision, test_record_make_gives_layout)
{
	/* The magic in the upper half, the action's code in bits 15 to 8, the count below. */
	zassert_equal(record_make(ACTION_PANIC, 1U), 0xB34C0101U);
	zassert_equal(record_make(ACTION_PANIC, 2U), 0xB34C0102U);
	zassert_equal(record_make(ACTION_HANG, 1U), 0xB34C0201U);
	zassert_equal(record_make(ACTION_REBOOT, 1U), 0xB34C0301U);
	zassert_equal(record_make(ACTION_RESTART, 1U), 0xB34C0401U);
	zassert_equal(record_make(ACTION_HANG, 0U), 0xB34C0200U);
	zassert_equal(record_make(ACTION_RESTART, COUNT_MAX), 0xB34C04FFU);

	ARRAY_FOR_EACH(codes, i) {
		for (uint32_t count = 0U; count <= COUNT_MAX; count++) {
			zassert_equal(record_make(codes[i].action, count),
				      value_of(MAGIC, codes[i].code, count), "action %d count %u",
				      (int)codes[i].action, count);
		}
	}
}

ZTEST(start_cause_decision, test_record_count_gives_own_count)
{
	zassert_equal(record_count(0xB34C0101U, ACTION_PANIC), 1U);
	zassert_equal(record_count(0xB34C0102U, ACTION_PANIC), 2U);
	zassert_equal(record_count(0xB34C0301U, ACTION_REBOOT), 1U);
	zassert_equal(record_count(0xB34C04FFU, ACTION_RESTART), COUNT_MAX);
	/* A record of this action whose count field is 0 counts zero. */
	zassert_equal(record_count(0xB34C0100U, ACTION_PANIC), 0U);

	ARRAY_FOR_EACH(codes, i) {
		for (uint32_t count = 0U; count <= COUNT_MAX; count++) {
			uint32_t value = value_of(MAGIC, codes[i].code, count);

			zassert_equal(record_count(value, codes[i].action), count,
				      "action %d count %u", (int)codes[i].action, count);
		}
	}
}

ZTEST(start_cause_decision, test_record_count_ignores_other_values)
{
	/* The registers' reset value, and a value with every bit set, are no record. */
	ARRAY_FOR_EACH(actions, a) {
		zassert_equal(record_count(0U, actions[a]), 0U, "action %d", (int)actions[a]);
		zassert_equal(record_count(0xFFFFFFFFU, actions[a]), 0U, "action %d",
			      (int)actions[a]);
	}

	ARRAY_FOR_EACH(codes, i) {
		enum action action = codes[i].action;
		uint32_t own = codes[i].code;

		/* This magic with another code: another action's record, or no action's. */
		for (uint32_t code = 0U; code <= 0xFFU; code++) {
			if (code == own) {
				continue;
			}

			zassert_equal(record_count(value_of(MAGIC, code, 1U), action), 0U,
				      "action %d code %u", (int)action, code);
			zassert_equal(record_count(value_of(MAGIC, code, COUNT_MAX), action), 0U,
				      "action %d code %u", (int)action, code);
		}

		/* This action's code with another magic: one bit of it changed, none, every bit. */
		for (uint32_t bit = 0U; bit < 16U; bit++) {
			zassert_equal(record_count(value_of(MAGIC ^ BIT(bit), own, 1U), action), 0U,
				      "action %d bit %u", (int)action, bit);
		}

		zassert_equal(record_count(value_of(0U, own, 1U), action), 0U, "action %d",
			      (int)action);
		zassert_equal(record_count(value_of(0xFFFFU, own, 1U), action), 0U, "action %d",
			      (int)action);
	}
}

ZTEST(start_cause_decision, test_surviving_record_bounds_chain)
{
	/* A start that acts raises the count by one, to 2 at most, and to 1 but for the panic. */
	for_each_start(check_bound);

	/* So the longest chain of a record that survives has the action's runs and no more. */
	ARRAY_FOR_EACH(actions, a) {
		ARRAY_FOR_EACH(options, o) {
			zassert_equal(longest_chain(actions[a], options[o]), most_runs(actions[a]),
				      "action %d option %d", (int)actions[a], (int)options[o]);
		}
	}
}

ZTEST(start_cause_decision, test_lost_record_leaves_cause_as_limit)
{
	/* The causes of the starts that follow the image's panic, hang and restart. */
	static const enum pnp_start_cause after_action[] = {
		PNP_START_CAUSE_FAULT,
		PNP_START_CAUSE_WATCHDOG,
		PNP_START_CAUSE_RESTART,
	};

	ARRAY_FOR_EACH(actions, a) {
		ARRAY_FOR_EACH(after_action, c) {
			ARRAY_FOR_EACH(options, o) {
				const char *why = sentinel;
				uint32_t next;

				next = decide(actions[a], 0U, after_action[c], options[o], &why);
				zassert_equal(next, 0U, "action %d cause %d option %d",
					      (int)actions[a], (int)after_action[c],
					      (int)options[o]);
			}
		}
	}
}

ZTEST(start_cause_decision, test_lost_record_reboot_acts_only_with_option)
{
	const char *why = sentinel;

	/* The start after a reset of the core alone can read as other or debug. */
	zassert_equal(decide(ACTION_REBOOT, 0U, PNP_START_CAUSE_OTHER, true, &why), 1U);
	zassert_equal(decide(ACTION_REBOOT, 0U, PNP_START_CAUSE_DEBUG, true, &why), 1U);
	zassert_equal(decide(ACTION_REBOOT, 0U, PNP_START_CAUSE_OTHER, false, &why), 0U);
	zassert_equal(decide(ACTION_REBOOT, 0U, PNP_START_CAUSE_DEBUG, false, &why), 0U);
}

ZTEST_SUITE(start_cause_decision, NULL, NULL, NULL, NULL, NULL);
