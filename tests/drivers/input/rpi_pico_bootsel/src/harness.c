/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The fake window and pad check, the two logs, the checks, and the rule that starts each case of
 * the logic and PM suites. The window answers with the scripted level at the uptime of each call,
 * and says on every third sample that it waited for a flash access, which the driver must ignore.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "harness.h"
#include "input_rpi_pico_bootsel.h"

/* Samples kept: a case logs fewer, with room for the rounds that run during its check */
#define SAMPLE_MAX   1024U
#define SAMPLE_SLACK 64U
#define REPORT_MAX   64U
#define SCRIPT_MAX   8U

/* The window and the driver each read the uptime, a tick apart at most */
#define TICK_SKEW 1U

/* The node that starts first, in devicetree order, takes the first sample of every round */
#define FIRST_NODE                                                                                 \
	((DT_DEP_ORD(NODE_DEFAULT) < DT_DEP_ORD(NODE_CUSTOM)) ? DEFAULT_NODE : CUSTOM_NODE)

#define NODE_ENTRY(node_id)                                                                        \
	{                                                                                          \
		.dev = DEVICE_DT_GET(node_id),                                                     \
		.code = DT_PROP(node_id, zephyr_code),                                             \
		.down_ms = DT_PROP(node_id, debounce_down_ms),                                     \
		.up_ms = DT_PROP(node_id, debounce_up_ms),                                         \
	}

const struct node nodes[NODES] = {
	[DEFAULT_NODE] = NODE_ENTRY(NODE_DEFAULT),
	[CUSTOM_NODE] = NODE_ENTRY(NODE_CUSTOM),
};

void (*report_hook)(int node, int32_t value);

struct sample {
	uint32_t tick;
	int8_t result;
};

static struct k_spinlock lock;

static struct sample samples[SAMPLE_MAX];
static uint32_t sample_count;
static uint32_t sample_base;
static int64_t last_sample_tick;

static struct report reports[REPORT_MAX];
static size_t report_total;
static size_t report_base;
static bool reports_lost;

/* Each node's reported level after the reports so far, and at the start of the case */
static int reported[NODES] = {LINE_HIGH, LINE_HIGH};
static int initial[NODES] = {LINE_HIGH, LINE_HIGH};

static int64_t script_tick[SCRIPT_MAX];
static int script_level[SCRIPT_MAX];
static size_t script_len;
static int script_start_level =
	IS_ENABLED(CONFIG_TEST_RPI_PICO_BOOTSEL_HELD) ? LINE_LOW : LINE_HIGH;

static uint32_t pad_calls;

static uint32_t parity(int node)
{
	return (node == FIRST_NODE) ? 0U : 1U;
}

static uint32_t sample_tick(uint32_t sample)
{
	return samples[sample % SAMPLE_MAX].tick;
}

int sample_result(uint32_t sample)
{
	return samples[sample % SAMPLE_MAX].result;
}

/* The scripted level at an uptime, with the lock held */
static int line_level(int64_t tick)
{
	int level = script_start_level;

	for (size_t i = 0; i < script_len; i++) {
		if (tick < script_tick[i]) {
			break;
		}
		level = script_level[i];
	}

	return level;
}

int rpi_pico_bootsel_sample(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	int64_t now = k_uptime_ticks();
	int level = line_level(now);
	struct sample *s = &samples[sample_count % SAMPLE_MAX];
	int ret;

	if (level == LINE_BUSY) {
		ret = -EBUSY;
	} else {
		ret = (level == LINE_HIGH) ? RPI_PICO_BOOTSEL_SAMPLE_HIGH : 0;
		if ((sample_count % 3U) == 0U) {
			ret |= RPI_PICO_BOOTSEL_SAMPLE_WAITED;
		}
	}

	s->tick = (uint32_t)now;
	s->result = (int8_t)level;
	sample_count++;
	last_sample_tick = now;
	k_spin_unlock(&lock, key);

	return ret;
}

int rpi_pico_bootsel_pad_check(void)
{
	/* Called by each device's init, one after the other */
	pad_calls++;

	return IS_ENABLED(CONFIG_TEST_RPI_PICO_BOOTSEL_PAD_FAIL) ? -EIO : 0;
}

static int node_of(const struct device *dev)
{
	for (int n = 0; n < NODES; n++) {
		if (nodes[n].dev == dev) {
			return n;
		}
	}

	return -1;
}

static void on_input(struct input_event *evt, void *user_data)
{
	int node = node_of(evt->dev);
	k_spinlock_key_t key;

	ARG_UNUSED(user_data);

	key = k_spin_lock(&lock);
	if (report_total < REPORT_MAX) {
		reports[report_total] = (struct report){
			.tick = k_uptime_ticks(),
			.sample = sample_count - 1U,
			.node = node,
			.type = evt->type,
			.code = evt->code,
			.value = evt->value,
			.sync = evt->sync != 0U,
		};
		report_total++;
	} else {
		reports_lost = true;
	}

	if (node >= 0) {
		reported[node] = (evt->value != 0) ? LINE_LOW : LINE_HIGH;
	}
	k_spin_unlock(&lock, key);

	if ((report_hook != NULL) && (node >= 0)) {
		report_hook(node, evt->value);
	}
}

INPUT_CALLBACK_DEFINE(NULL, on_input, NULL);

/* Start a case: the samples and reports from here on are the case's own */
static void case_start(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	sample_base = sample_count;
	report_base = report_total;
	for (int n = 0; n < NODES; n++) {
		initial[n] = reported[n];
	}
	k_spin_unlock(&lock, key);
}

/* Replace the script, with the lock held; the line keeps its level until the first edge */
static void script_set(int64_t t0, const struct edge *edges, size_t count)
{
	script_start_level = line_level(k_uptime_ticks());
	for (size_t i = 0; i < count; i++) {
		script_tick[i] = t0 + (int64_t)k_ms_to_ticks_ceil64(edges[i].at_ms);
		script_level[i] = edges[i].level;
	}
	script_len = count;
}

int64_t line_script(const struct edge *edges, size_t count)
{
	k_spinlock_key_t key;
	int64_t t0;

	zassert_true(count <= SCRIPT_MAX, "a script of %u edges", (unsigned int)count);

	key = k_spin_lock(&lock);
	/* The next round comes a period and a tick after the last sample */
	t0 = last_sample_tick + (int64_t)k_ms_to_ticks_ceil64(POLL_MS) - 1;
	script_set(t0, edges, count);
	k_spin_unlock(&lock, key);

	return t0;
}

void line_set(int level)
{
	const struct edge edge = {.at_ms = 0U, .level = level};
	k_spinlock_key_t key = k_spin_lock(&lock);

	script_set(k_uptime_ticks(), &edge, 1U);
	k_spin_unlock(&lock, key);
}

void sleep_until(int64_t tick, uint32_t ms)
{
	/* Nothing wakes the test thread early */
	(void)k_sleep(K_TIMEOUT_ABS_TICKS(tick + (int64_t)k_ms_to_ticks_ceil64(ms)));
}

static bool all_released(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	bool released = true;

	for (int n = 0; n < NODES; n++) {
		if (reported[n] != LINE_HIGH) {
			released = false;
		}
	}
	k_spin_unlock(&lock, key);

	return released;
}

/*
 * Before each case of the logic and PM suites, so that a failed case does not carry its state
 * into the next: resume a node left suspended, set the line high, let every node sample it high,
 * which drops a low candidate that a failed case left pending, wait until every node has
 * reported released and start the case's logs. The held, padfail and queue suites start from
 * boot.
 */
static void case_rule_before(const struct ztest_unit_test *test, void *fixture)
{
	/* Samples come a period and a tick apart: a relative time-out adds a tick */
	const int64_t period = MS_TICKS(POLL_MS) + 1;
	/*
	 * The first high sample comes within a period, and the release within the debounce time
	 * and a period after it; the third period is a margin.
	 */
	const int64_t limit = MS_TICKS(UP_MAX_MS) + 3 * period;
	int64_t deadline;

	ARG_UNUSED(fixture);

	if ((strcmp(test->test_suite_name, "bootsel_logic") != 0) &&
	    (strcmp(test->test_suite_name, "bootsel_pm") != 0)) {
		return;
	}

	/* A hook that a failed case left set would act on the reports of the next */
	report_hook = NULL;

	if (IS_ENABLED(CONFIG_PM_DEVICE)) {
		for (int n = 0; n < NODES; n++) {
			enum pm_device_state state;
			int ret;

			ret = pm_device_state_get(nodes[n].dev, &state);
			zassert_ok(ret, "%s: no PM state", nodes[n].dev->name);
			if (state == PM_DEVICE_STATE_SUSPENDED) {
				ret = pm_device_action_run(nodes[n].dev, PM_DEVICE_ACTION_RESUME);
				zassert_ok(ret, "%s: RESUME failed", nodes[n].dev->name);
			}
		}
	}

	line_set(LINE_HIGH);
	deadline = k_uptime_ticks() + limit;

	/* One round, in which every node samples the line high */
	(void)k_sleep(K_TICKS(period + 1));

	while (!all_released()) {
		int64_t now = k_uptime_ticks();

		zassert_true(now < deadline, "the nodes did not report released within %d ticks",
			     (int)limit);
		(void)k_sleep(K_TIMEOUT_ABS_TICKS(MIN(now + MS_TICKS(1U), deadline)));
	}

	case_start();
}

ZTEST_RULE(bootsel_case, case_rule_before, NULL);

uint32_t samples_taken(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	uint32_t count = sample_count;

	k_spin_unlock(&lock, key);

	return count;
}

uint32_t pad_checks(void)
{
	return pad_calls;
}

uint32_t case_samples(int result)
{
	uint32_t end = samples_taken();
	uint32_t count = 0U;

	for (uint32_t i = sample_base; i < end; i++) {
		if (sample_result(i) == result) {
			count++;
		}
	}

	return count;
}

/* The next report of a node at index i or later, or rend */
static size_t next_report(int node, size_t i, size_t rend)
{
	while ((i < rend) && (reports[i].node != node)) {
		i++;
	}

	return i;
}

static size_t reports_end(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	size_t end = report_total;

	k_spin_unlock(&lock, key);

	return end;
}

size_t report_count(int node)
{
	size_t rend = reports_end();
	size_t count = 0U;

	for (size_t i = next_report(node, report_base, rend); i < rend;
	     i = next_report(node, i + 1U, rend)) {
		count++;
	}

	return count;
}

const struct report *report_get(int node, size_t n)
{
	size_t rend = reports_end();
	size_t i = next_report(node, report_base, rend);

	while ((i < rend) && (n > 0U)) {
		i = next_report(node, i + 1U, rend);
		n--;
	}

	return (i < rend) ? &reports[i] : NULL;
}

void expect_report(int node, size_t n, int32_t value, int64_t from, uint32_t min_ms,
		   uint32_t max_ms)
{
	const char *name = nodes[node].dev->name;
	const struct report *r = report_get(node, n);
	int64_t after;

	zassert_not_null(r, "%s: no report %u", name, (unsigned int)n);
	zassert_equal(r->value, value, "%s: report %u has value %d", name, (unsigned int)n,
		      r->value);

	after = r->tick - from;
	zassert_true(after >= (int64_t)k_ms_to_ticks_ceil64(min_ms),
		     "%s: report %u after %d ticks, sooner than %u ms", name, (unsigned int)n,
		     (int)after, min_ms);
	zassert_true(after <= (int64_t)k_ms_to_ticks_ceil64(max_ms),
		     "%s: report %u after %d ticks, later than %u ms", name, (unsigned int)n,
		     (int)after, max_ms);
}

static void check_node(int node, uint32_t end, size_t rend)
{
	const struct node *nd = &nodes[node];
	const char *name = nd->dev->name;
	size_t r = next_report(node, report_base, rend);
	int level = initial[node];
	bool run = false;
	uint32_t first = 0U;
	uint32_t i = sample_base;

	if ((i % 2U) != parity(node)) {
		i++;
	}

	for (; i < end; i += 2U) {
		int result = sample_result(i);
		bool report = (r < rend) && (reports[r].sample == i);
		uint32_t stable;
		uint32_t need;

		if ((result == LINE_BUSY) || (result == level)) {
			zassert_false(report, "%s: report at sample %u, which %s", name, i,
				      (result == LINE_BUSY) ? "was skipped" : "shows no change");
			/* A skipped sample keeps the run, one of the reported level ends it */
			run = run && (result == LINE_BUSY);
			continue;
		}

		if (!run) {
			run = true;
			first = i;
		}

		stable = sample_tick(i) - sample_tick(first);
		need = k_ms_to_ticks_ceil32((result == LINE_LOW) ? nd->down_ms : nd->up_ms);

		if (report) {
			zassert_equal(reports[r].value, (result == LINE_LOW) ? 1 : 0,
				      "%s: report at sample %u has value %d", name, i,
				      reports[r].value);
			zassert_true(stable + TICK_SKEW >= need,
				     "%s: report at sample %u, %u ticks into the run, %u needed",
				     name, i, stable, need);
			level = result;
			run = false;
			r = next_report(node, r + 1U, rend);
		} else {
			zassert_true(stable < need + TICK_SKEW,
				     "%s: no report at sample %u, %u ticks into the run, %u needed",
				     name, i, stable, need);
		}
	}

	zassert_true(r == rend, "%s: report at sample %u, not one of its own samples", name,
		     (r < rend) ? reports[r].sample : 0U);
}

void check_reports(void)
{
	uint32_t half = k_ms_to_ticks_ceil32(POLL_MS) / 2U;
	k_spinlock_key_t key;
	uint32_t end;
	size_t rend;

	key = k_spin_lock(&lock);
	end = sample_count;
	rend = report_total;
	k_spin_unlock(&lock, key);

	zassert_false(reports_lost, "more reports than the log holds");
	zassert_true((end - sample_base) <= (SAMPLE_MAX - SAMPLE_SLACK),
		     "%u samples, more than the log holds", end - sample_base);

	/* Each sample of the first node is followed within half a period by one of the other */
	for (uint32_t i = sample_base; (i + 1U) < end; i++) {
		if ((i % 2U) == 0U) {
			zassert_true((sample_tick(i + 1U) - sample_tick(i)) < half,
				     "samples %u and %u are not one round", i, i + 1U);
		}
	}

	for (size_t i = report_base; i < rend; i++) {
		const struct report *r = &reports[i];

		zassert_true(r->node >= 0, "a report from another device");
		zassert_equal(r->type, INPUT_EV_KEY, "%s: event type %u", nodes[r->node].dev->name,
			      r->type);
		zassert_equal(r->code, nodes[r->node].code, "%s: code %u", nodes[r->node].dev->name,
			      r->code);
		zassert_true(r->sync, "%s: report without sync", nodes[r->node].dev->name);
		zassert_equal(r->sample % 2U, parity(r->node),
			      "%s: report at sample %u, which the other node took",
			      nodes[r->node].dev->name, r->sample);
	}

	for (int n = 0; n < NODES; n++) {
		check_node(n, end, rend);
	}
}

void check_stable(void)
{
	size_t rend = reports_end();

	zassert_false(reports_lost, "more reports than the log holds");

	for (size_t i = report_base; i < rend; i++) {
		const struct report *r = &reports[i];
		int level = (r->value != 0) ? LINE_LOW : LINE_HIGH;
		uint32_t first = r->sample;
		const struct node *nd;
		uint32_t need;

		zassert_true(r->node >= 0, "a report from another device");
		nd = &nodes[r->node];
		need = k_ms_to_ticks_ceil32((level == LINE_LOW) ? nd->down_ms : nd->up_ms);

		zassert_equal(sample_result(r->sample), level,
			      "%s: report at sample %u, which shows the other level", nd->dev->name,
			      r->sample);

		/* Back over the samples of either node that show the new level or were skipped */
		while ((first > sample_base) && ((sample_result(first - 1U) == level) ||
						 (sample_result(first - 1U) == LINE_BUSY))) {
			first--;
		}
		while (sample_result(first) == LINE_BUSY) {
			first++;
		}

		zassert_true((sample_tick(r->sample) - sample_tick(first) + TICK_SKEW) >= need,
			     "%s: report at sample %u after %u ticks of the new level, %u needed",
			     nd->dev->name, r->sample, sample_tick(r->sample) - sample_tick(first),
			     need);
	}
}
