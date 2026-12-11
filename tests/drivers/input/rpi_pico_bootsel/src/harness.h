/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The button's line as the driver's window would read it, scripted against the uptime, and the
 * reports that the driver makes of it. The fake window logs every sample with its uptime, the
 * input callback logs every report with the sample that caused it, and the checks walk both
 * logs with the debounce rule. Each case of the logic and PM suites starts with the line high,
 * both nodes released and logs of its own.
 */

#ifndef HARNESS_H_
#define HARNESS_H_

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>

/* Levels of the scripted line, and what the window answers when it skips a sample */
#define LINE_LOW  0
#define LINE_HIGH 1
#define LINE_BUSY (-EBUSY)

/* The two nodes: the binding's defaults, and 10 ms down with 31 ms up */
#define NODE_DEFAULT DT_NODELABEL(bootsel_default)
#define NODE_CUSTOM  DT_NODELABEL(bootsel_custom)

enum {
	DEFAULT_NODE,
	CUSTOM_NODE,
	NODES,
};

/* Milliseconds in ticks, as a signed uptime difference */
#define MS_TICKS(ms) ((int64_t)k_ms_to_ticks_ceil64(ms))

/* Both nodes poll at this period */
#define POLL_MS DT_PROP(NODE_DEFAULT, poll_period_ms)

/* The longer debounce times of the two nodes, for waits that cover both */
#define DOWN_MAX_MS                                                                                \
	MAX(DT_PROP(NODE_DEFAULT, debounce_down_ms), DT_PROP(NODE_CUSTOM, debounce_down_ms))
#define UP_MAX_MS MAX(DT_PROP(NODE_DEFAULT, debounce_up_ms), DT_PROP(NODE_CUSTOM, debounce_up_ms))

struct node {
	const struct device *dev;
	uint16_t code;
	uint32_t down_ms;
	uint32_t up_ms;
};

extern const struct node nodes[NODES];

/* A change of the scripted line, in milliseconds after the script's first edge */
struct edge {
	uint32_t at_ms;
	int level;
};

struct report {
	int64_t tick;
	/* Index of the sample whose poll run made the report */
	uint32_t sample;
	int node;
	uint8_t type;
	uint16_t code;
	int32_t value;
	bool sync;
};

/* Called with each report, from the poll run that makes it */
extern void (*report_hook)(int node, int32_t value);

/*
 * Run a script. Its first edge falls just before the next round of samples, so that both nodes
 * see each edge as early as they can. Returns the uptime of the first edge, in ticks.
 */
int64_t line_script(const struct edge *edges, size_t count);

/* Set the line now */
void line_set(int level);

/* Sleep until some milliseconds after an uptime in ticks */
void sleep_until(int64_t tick, uint32_t ms);

/* Calls of the window and of the pad check since boot */
uint32_t samples_taken(void);
uint32_t pad_checks(void);

/* The result of a logged sample, and how many samples of the case had a result */
int sample_result(uint32_t sample);
uint32_t case_samples(int result);

/* Reports of a node in the case */
size_t report_count(int node);
const struct report *report_get(int node, size_t n);

/*
 * Check report n of a node: its value, and an uptime from min_ms to max_ms after the given
 * uptime in ticks.
 */
void expect_report(int node, size_t n, int32_t value, int64_t from, uint32_t min_ms,
		   uint32_t max_ms);

/*
 * Check the case's reports against its samples, each node against its own: a change is reported
 * at the first sample that lies at least the node's debounce time after the first sample of an
 * unbroken run of the new level, and at no other sample. The nodes start one after the other
 * with the same period, so they take turns: the node that starts first takes the even samples.
 */
void check_reports(void);

/*
 * The check when the nodes do not take turns, as when one is suspended: every report shows the
 * new level, and the samples of both nodes before it show that level for at least the debounce
 * time.
 */
void check_stable(void);

#endif /* HARNESS_H_ */
