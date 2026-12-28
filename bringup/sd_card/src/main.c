/*
 * Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * One pass over the board's card at each start, one line per step: the card
 * detect, the pads and the PLLs as the chip holds them, the card's
 * initialisation through the SD stack with what the stack gave the host, two
 * reads of the same blocks, and the application's own read of its two files.
 * Only the SD stack's card structure shows the bus width, the clock, the
 * timing and the signalling voltage given to the host for this card, so the
 * image initialises the card itself; then it makes the application's call for
 * the files, by default after its own session with the card and with an option
 * directly after the start line, as the application's start reads the card.
 * The image writes no card, file or flash, and no pad, clock or power register
 * itself; besides the console it drives only the LED, through the PWM driver.
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/disk.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/pwm.h>
#include <zephyr/drivers/sdhc.h>
#include <zephyr/kernel.h>
#include <zephyr/sd/sd.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sd/sdmmc.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <plugnpwn/build_text.h>
#include <plugnpwn/card.h>

#include "regs.h"

#define SDHC_NODE DT_ALIAS(sdhc0)

#if !DT_NODE_HAS_STATUS_OKAY(SDHC_NODE)
#error "the board needs the alias sdhc0 on an enabled SD host"
#endif

#if !DT_NODE_HAS_PROP(SDHC_NODE, cd_gpios)
#error "the SD host needs cd-gpios: the image samples the card detect"
#endif

/*
 * The node of the host's cd-gpios. Where it is a debounce filter, its pin
 * gives the debounced level, and a read of it that finds the line changed can
 * wait up to the debounce time and about a millisecond more: the image samples
 * the filter's input line instead, the card detect's own pin.
 */
#define CD_CTLR_NODE DT_GPIO_CTLR(SDHC_NODE, cd_gpios)

#if DT_NODE_HAS_COMPAT(CD_CTLR_NODE, plugnpwn_gpio_debounce)
#define CD_PIN_NODE CD_CTLR_NODE
#define CD_PIN_PROP input_gpios
#else
#define CD_PIN_NODE SDHC_NODE
#define CD_PIN_PROP cd_gpios
#endif

/*
 * The files' disk is the host's own enabled zephyr,sdmmc-disk child. Two walks
 * over the host's enabled children pick it: one counts such children, the
 * other gives the node of each.
 */
#define CHILD_IS_DISK(child)    DT_NODE_HAS_COMPAT(child, zephyr_sdmmc_disk)
#define DISK_CHILD_COUNT(child) CHILD_IS_DISK(child) +
#define DISK_CHILD_NODE(child)  COND_CODE_1(CHILD_IS_DISK(child), (child), ())

#if (DT_FOREACH_CHILD_STATUS_OKAY(SDHC_NODE, DISK_CHILD_COUNT) 0) != 1
#error "the SD host needs exactly one enabled zephyr,sdmmc-disk child: the files are read from it"
#endif

/* The disk that the disk access layer registers for the card. */
#define DISK_NODE DT_FOREACH_CHILD_STATUS_OKAY(SDHC_NODE, DISK_CHILD_NODE)

/* The disk's name, and the mount point and paths formed from it as FAT names its volumes. */
#define CARD_DISK  DT_PROP(DISK_NODE, disk_name)
#define CARD_MOUNT "/" CARD_DISK ":"
#define FILE_PATH  CARD_MOUNT "/" CONFIG_BRINGUP_SD_CARD_FILE_NAME
#define HEAD_PATH  CARD_MOUNT "/" CONFIG_BRINGUP_SD_CARD_HEAD_NAME

/* The red and the green half of the LED. */
#define RED_NODE   DT_ALIAS(pwm_led0)
#define GREEN_NODE DT_ALIAS(pwm_led1)

/* An LED can be driven when its node has "pwms" and its PWM controller is enabled. */
#define PWM_LED_USABLE(node_id)                                                                    \
	UTIL_AND(DT_NODE_HAS_PROP(node_id, pwms), DT_NODE_HAS_STATUS_OKAY(DT_PWMS_CTLR(node_id)))

#if !PWM_LED_USABLE(RED_NODE)
#error "pwm-led0 must name a PWM LED whose controller is enabled"
#endif

#if !PWM_LED_USABLE(GREEN_NODE)
#error "pwm-led1 must name a PWM LED whose controller is enabled"
#endif

/* The times are whole microseconds of the system timer's 64-bit cycle count. */
BUILD_ASSERT(IS_ENABLED(CONFIG_TIMER_HAS_64BIT_CYCLE_COUNTER),
	     "the image's times need the system timer's 64-bit cycle count");

/* The card detect's second sampling: 100 reads, one millisecond apart. */
#define CD_SLOW_SAMPLES   100U
#define CD_SLOW_PERIOD_MS 1

/* Each read call moves eight blocks into the one static buffer. */
#define READ_CALL_BLOCKS 8U

/* Without a card the green half blinks once a second. */
#define BLINK_PERIOD_MS 1000
#define BLINK_ON_MS     500

/* Every step name joined by "+" fits. */
#define STEPS_TEXT_SIZE 80

/* The steps that have a verdict, in the order of the pass. */
enum step {
	STEP_HOST,
	STEP_CD,
	STEP_PADS_START,
	STEP_CLOCKS,
	STEP_INIT,
	STEP_PADS_INIT,
	STEP_READ,
	STEP_PADS_READ,
	STEP_PADS_RELEASE,
	STEP_COUNT,
};

static const char *const step_names[STEP_COUNT] = {
	[STEP_HOST] = "host",
	[STEP_CD] = "cd",
	[STEP_PADS_START] = "pads_start",
	[STEP_CLOCKS] = "clocks",
	[STEP_INIT] = "init",
	[STEP_PADS_INIT] = "pads_init",
	[STEP_READ] = "read",
	[STEP_PADS_READ] = "pads_read",
	[STEP_PADS_RELEASE] = "pads_release",
};

/* What the pass ends in, on the console and on the LED. */
enum outcome {
	OUTCOME_PASS,
	OUTCOME_NO_CARD,
	OUTCOME_FAIL,
};

/* The names of the SD stack's values on the card's line. */
static const char *const card_type_names[] = {
	[CARD_SDMMC] = "sdmmc",
	[CARD_SDIO] = "sdio",
	[CARD_COMBO] = "combo",
	[CARD_MMC] = "mmc",
};

static const char *const timing_names[] = {
	[SDHC_TIMING_LEGACY] = "legacy", [SDHC_TIMING_HS] = "hs",
	[SDHC_TIMING_SDR12] = "sdr12",   [SDHC_TIMING_SDR25] = "sdr25",
	[SDHC_TIMING_SDR50] = "sdr50",   [SDHC_TIMING_SDR104] = "sdr104",
	[SDHC_TIMING_DDR50] = "ddr50",   [SDHC_TIMING_DDR52] = "ddr52",
	[SDHC_TIMING_HS200] = "hs200",   [SDHC_TIMING_HS400] = "hs400",
};

/* In volts. */
static const char *const voltage_names[] = {
	[SD_VOL_3_3_V] = "3.3",
	[SD_VOL_3_0_V] = "3.0",
	[SD_VOL_1_8_V] = "1.8",
	[SD_VOL_1_2_V] = "1.2",
};

/* The card library's statuses, by the names of its enumeration. */
static const char *const status_names[] = {
	[PNP_CARD_OK] = "ok",
	[PNP_CARD_NO_CARD] = "no_card",
	[PNP_CARD_NO_VOLUME] = "no_volume",
	[PNP_CARD_NO_FILE] = "no_file",
	[PNP_CARD_BAD_FILE] = "bad_file",
	[PNP_CARD_BUSY] = "busy",
	[PNP_CARD_FULL] = "full",
	[PNP_CARD_FAILED] = "failed",
};

/* The card detect's own pin, with its flags */
static const struct gpio_dt_spec cd = GPIO_DT_SPEC_GET(CD_PIN_NODE, CD_PIN_PROP);
static const struct pwm_dt_spec red = PWM_DT_SPEC_GET(RED_NODE);
static const struct pwm_dt_spec green = PWM_DT_SPEC_GET(GREEN_NODE);

/*
 * The image's own card structure: it initialises, reads and releases the card,
 * and is never used after the release.
 */
static struct sd_card card;

/* Eight blocks per read call, aligned as the SD stack aligns its own buffer. */
static uint8_t read_buf[READ_CALL_BLOCKS * SDMMC_DEFAULT_BLOCK_SIZE]
	__aligned(MAX(4, CONFIG_SDHC_BUFFER_ALIGNMENT));

static uint8_t head_buf[CONFIG_BRINGUP_SD_CARD_HEAD_SIZE];

/* One bit per step of enum step whose verdict failed. */
static uint32_t failed_steps;

/* The levels that one sampling of the card detect found. */
struct cd_count {
	uint32_t low;
	uint32_t high;
};

static const char *pass_text(bool pass)
{
	return pass ? "pass" : "fail";
}

static const char *name_of(const char *const names[], size_t count, uint32_t value)
{
	return ((value < count) && (names[value] != NULL)) ? names[value] : "other";
}

static void judge(enum step step, bool pass)
{
	if (!pass) {
		failed_steps |= BIT(step);
	}
}

static uint64_t now_us(void)
{
	return k_cyc_to_us_floor64(k_cycle_get_64());
}

static const char *sd_version_text(uint8_t version)
{
	const char *text;

	switch (version) {
	case SD_SPEC_VER1_0:
		text = "1.0";
		break;
	case SD_SPEC_VER1_1:
		text = "1.1";
		break;
	case SD_SPEC_VER2_0:
		text = "2.0";
		break;
	case SD_SPEC_VER3_0:
		text = "3.0";
		break;
	default:
		text = "other";
		break;
	}

	return text;
}

static void cd_sample(struct cd_count *count)
{
	/* The physical level, from the pin as the host's start configured it. */
	int ret = gpio_pin_get_raw(cd.port, cd.pin);

	if (ret == 0) {
		count->low++;
	} else if (ret > 0) {
		count->high++;
	} else {
		/* Neither level: the counts then fall short of the samples. */
	}
}

/*
 * The host's own reading of the card detect, then the physical level of the
 * card detect's own pin, read raw without configuring the pin again: in a
 * tight loop, then one millisecond apart. Where the host's cd-gpios names a
 * debounce filter, the host reads through it, and the pin is the filter's
 * input line, which the host's start configured through the filter. The
 * verdict asks for one level in every sample, and for that level to agree
 * with the host's reading by the active level of the pin's flags.
 */
static bool cd_step(const struct device *host, bool *present)
{
	/* The level of the pin while a card is in the socket. */
	const int card_level = ((cd.dt_flags & GPIO_ACTIVE_LOW) != 0U) ? 0 : 1;
	const uint32_t samples = CONFIG_BRINGUP_SD_CARD_CD_SAMPLES + CD_SLOW_SAMPLES;
	struct cd_count tight = {0};
	struct cd_count slow = {0};
	uint64_t tight_us = 0U;
	uint64_t slow_us = 0U;
	bool all_low;
	bool all_high;
	bool pass;

	*present = sd_is_card_present(host);

	if (gpio_is_ready_dt(&cd)) {
		uint64_t start_us = now_us();
		int64_t start_ms;

		for (uint32_t i = 0U; i < CONFIG_BRINGUP_SD_CARD_CD_SAMPLES; i++) {
			cd_sample(&tight);
		}

		tight_us = now_us() - start_us;

		start_ms = k_uptime_get();
		start_us = now_us();

		for (uint32_t i = 0U; i < CD_SLOW_SAMPLES; i++) {
			if (i > 0U) {
				/* An absolute deadline keeps the period whatever a read takes. */
				k_sleep(K_TIMEOUT_ABS_MS(start_ms +
							 (int64_t)i * CD_SLOW_PERIOD_MS));
			}

			cd_sample(&slow);
		}

		slow_us = now_us() - start_us;
	}

	all_low = (tight.low + slow.low) == samples;
	all_high = (tight.high + slow.high) == samples;
	pass = (all_low || all_high) && (*present == ((all_high ? 1 : 0) == card_level));

	printk("sd_card: step=cd present=%d tight_low=%u tight_high=%u tight_us=%llu slow_low=%u"
	       " slow_high=%u slow_us=%llu cd=%s\n",
	       *present ? 1 : 0, tight.low, tight.high, tight_us, slow.low, slow.high, slow_us,
	       pass_text(pass));

	return pass;
}

/*
 * sd_init() on the image's card structure, then what the stack found and gave
 * the host. The verdict asks for the host node's bus width, a clock above
 * neither the node's highest clock nor the SD specification's limit of the
 * legacy timing, the legacy timing and 3.3 V.
 */
static bool init_step(const struct device *host, bool *initialised)
{
	const struct sdhc_io *io = &card.bus_io;
	uint64_t start_us;
	uint64_t time_us;
	bool pass;
	int ret;

	start_us = now_us();
	ret = sd_init(host, &card);
	time_us = now_us() - start_us;

	*initialised = (ret == 0);

	if (ret != 0) {
		/* The card structure is not valid: no card line follows. */
		printk("sd_card: step=init ret=%d time_us=%llu init=fail\n", ret, time_us);
		pass = false;
	} else {
		printk("sd_card: step=init ret=%d time_us=%llu\n", ret, time_us);

		pass = (io->bus_width == DT_PROP(SDHC_NODE, bus_width)) &&
		       ((uint32_t)io->clock <= DT_PROP(SDHC_NODE, max_bus_freq)) &&
		       ((uint32_t)io->clock <= (uint32_t)SD_CLOCK_25MHZ) &&
		       (io->timing == SDHC_TIMING_LEGACY) && (io->signal_voltage == SD_VOL_3_3_V);

		printk("sd_card: step=card type=%s blocks=%u block_size=%u ocr=0x%08x sd_version=%s"
		       " bus_width=%u clock_hz=%u timing=%s signal_voltage=%s init=%s\n",
		       name_of(card_type_names, ARRAY_SIZE(card_type_names), card.type),
		       card.block_count, (uint32_t)card.block_size, card.ocr,
		       sd_version_text(card.sd_version), (uint32_t)io->bus_width,
		       (uint32_t)io->clock,
		       name_of(timing_names, ARRAY_SIZE(timing_names), io->timing),
		       name_of(voltage_names, ARRAY_SIZE(voltage_names), io->signal_voltage),
		       pass_text(pass));
	}

	return pass;
}

/* One read call of the image's card into the static buffer, timed in cycles. */
static int read_call(uint32_t start, uint32_t count, uint64_t *cycles)
{
	uint64_t begin;
	int ret;

	/* The buffer holds blocks of the stack's default size, which an SD memory card uses. */
	if (card.block_size != SDMMC_DEFAULT_BLOCK_SIZE) {
		return -ENOTSUP;
	}

	begin = k_cycle_get_64();
	ret = sdmmc_read_blocks(&card, read_buf, start, count);
	*cycles += k_cycle_get_64() - begin;

	return ret;
}

/* What one pass over the run of blocks found. */
struct read_result {
	uint32_t blocks;
	uint64_t time_us;
	uint32_t crc;
	int ret;
};

/*
 * One pass over the run of blocks from block 0, in calls of eight blocks, up
 * to the first call that fails. The time is that of the read calls alone: the
 * CRC is computed between them.
 */
static void read_pass(uint32_t run, struct read_result *res)
{
	uint64_t cycles = 0U;

	*res = (struct read_result){0};

	for (uint32_t block = 0U; (res->ret == 0) && (block < run); block += READ_CALL_BLOCKS) {
		res->ret = read_call(block, READ_CALL_BLOCKS, &cycles);
		if (res->ret == 0) {
			res->crc = crc32_ieee_update(res->crc, read_buf, sizeof(read_buf));
			res->blocks += READ_CALL_BLOCKS;
		}
	}

	res->time_us = k_cyc_to_us_floor64(cycles);
}

/* Prints a pass's line up to its last field, which the caller adds. */
static void read_print(uint32_t pass_no, const struct read_result *res)
{
	uint64_t bytes = (uint64_t)res->blocks * SDMMC_DEFAULT_BLOCK_SIZE;
	uint64_t kib_s = 0U;

	if (res->time_us > 0U) {
		kib_s = (bytes * USEC_PER_SEC) / (res->time_us * 1024U);
	}

	printk("sd_card: step=read pass=%u blocks=%u ret=%d time_us=%llu kib_s=%llu crc32=0x%08x",
	       pass_no, res->blocks, res->ret, res->time_us, kib_s, res->crc);
}

/*
 * Block 0 alone, then the run of blocks twice. The verdict asks for every call
 * to succeed and for the two passes to give the same CRC. The content itself
 * is not judged: the card is the user's.
 */
static bool read_step(void)
{
	uint32_t run =
		ROUND_DOWN(MIN((uint32_t)CONFIG_BRINGUP_SD_CARD_READ_BLOCKS, card.block_count),
			   READ_CALL_BLOCKS);
	struct read_result first;
	struct read_result second;
	uint64_t cycles = 0U;
	bool pass;
	int ret;

	ret = read_call(0U, 1U, &cycles);
	printk("sd_card: step=read block=0 ret=%d time_us=%llu\n", ret,
	       k_cyc_to_us_floor64(cycles));

	read_pass(run, &first);
	read_print(1U, &first);
	printk("\n");

	read_pass(run, &second);
	pass = (ret == 0) && (first.ret == 0) && (second.ret == 0) && (first.crc == second.crc);
	read_print(2U, &second);
	printk(" read=%s\n", pass_text(pass));

	return pass;
}

/*
 * The image's own session with the card: initialisation, reads and release,
 * with the pads read back after each. After a failed initialisation the card
 * structure is not valid, so nothing reads or releases through it.
 */
static void card_steps(const struct device *host)
{
	bool initialised;
	int ret;

	judge(STEP_INIT, init_step(host, &initialised));
	judge(STEP_PADS_INIT, regs_pads("init"));

	if (initialised) {
		judge(STEP_READ, read_step());
		judge(STEP_PADS_READ, regs_pads("read"));

		ret = sdmmc_ioctl(&card, DISK_IOCTL_CTRL_DEINIT, NULL);
		printk("sd_card: step=release ret=%d\n", ret);

		judge(STEP_PADS_RELEASE, regs_pads("release"));
	}
}

/*
 * The application's read of its two files, with its call: one session that
 * initialises the card's disk, mounts its volume read-only, reads one file
 * whole and the first bytes of the other, and releases the disk. Nothing is
 * judged: a card without a volume or without the files is a result.
 */
static void files_step(void)
{
	struct pnp_card_result file_res = {0};
	struct pnp_card_result head_res = {0};
	uint64_t start_us;
	uint64_t end_us;

	start_us = now_us();
	pnp_card_read_with_head(CARD_DISK, CARD_MOUNT, FILE_PATH, HEAD_PATH, head_buf,
				sizeof(head_buf), &file_res, &head_res);
	end_us = now_us();

	printk("sd_card: step=files file_status=%s file_len=%zu head_status=%s head_len=%zu"
	       " time_us=%llu uptime_us=%llu\n",
	       name_of(status_names, ARRAY_SIZE(status_names), file_res.status), file_res.len,
	       name_of(status_names, ARRAY_SIZE(status_names), head_res.status), head_res.len,
	       end_us - start_us, end_us);
}

static const char *steps_text(char *buf, size_t size)
{
	size_t len = 0U;
	int ret;

	buf[0] = '\0';

	ARRAY_FOR_EACH(step_names, i) {
		if ((failed_steps & BIT(i)) == 0U) {
			continue;
		}

		ret = snprintk(&buf[len], size - len, "%s%s", (len > 0U) ? "+" : "", step_names[i]);
		if ((ret < 0) || ((size_t)ret >= (size - len))) {
			break;
		}

		len += (size_t)ret;
	}

	return buf;
}

static const char *stack_text(char *buf, size_t size)
{
	size_t unused;
	int ret;

	ret = k_thread_stack_space_get(k_current_get(), &unused);
	if (ret != 0) {
		return "n/a";
	}

	/* The buffer holds any 32-bit value. */
	(void)snprintk(buf, size, "%zu", unused);

	return buf;
}

/*
 * The main thread's unused stack, after the drivers' start and the card work
 * of the pass, then the result: a pass needs a card and no failed verdict.
 */
static enum outcome result_step(bool present)
{
	char stack_buf[sizeof("4294967295")];
	char steps_buf[STEPS_TEXT_SIZE];
	const char *stack = stack_text(stack_buf, sizeof(stack_buf));
	enum outcome outcome;

	if (failed_steps != 0U) {
		outcome = OUTCOME_FAIL;
		printk("sd_card: step=result stack_main=%s result=fail steps=%s\n", stack,
		       steps_text(steps_buf, sizeof(steps_buf)));
	} else if (!present) {
		outcome = OUTCOME_NO_CARD;
		printk("sd_card: step=result stack_main=%s result=no_card\n", stack);
	} else {
		outcome = OUTCOME_PASS;
		printk("sd_card: step=result stack_main=%s result=pass\n", stack);
	}

	return outcome;
}

/* Lights one half of the LED at full duty, or neither; both go off first. */
static int led_show(const struct pwm_dt_spec *on)
{
	int ret;

	ret = pwm_set_pulse_dt(&red, 0U);
	if (ret == 0) {
		ret = pwm_set_pulse_dt(&green, 0U);
	}

	if ((ret == 0) && (on != NULL)) {
		ret = pwm_set_pulse_dt(on, on->period);
	}

	if (ret < 0) {
		printk("sd_card: led_error=%d\n", ret);
	}

	return ret;
}

/*
 * Green steady on a pass, green blinking once a second without a card, red
 * steady on a failure. A failed write is printed and ends the LED's part.
 */
static void led_result(enum outcome outcome)
{
	int64_t start;
	int ret;

	if (!pwm_is_ready_dt(&red) || !pwm_is_ready_dt(&green)) {
		printk("sd_card: led_error=%d\n", -ENODEV);
		return;
	}

	if (outcome == OUTCOME_PASS) {
		(void)led_show(&green);
	} else if (outcome == OUTCOME_FAIL) {
		(void)led_show(&red);
	} else {
		start = k_uptime_get();
		ret = 0;

		for (int64_t n = 0; ret == 0; n++) {
			/* Absolute deadlines keep the period whatever a write takes. */
			k_sleep(K_TIMEOUT_ABS_MS(start + (n * BLINK_PERIOD_MS)));
			ret = led_show(&green);
			if (ret == 0) {
				k_sleep(K_TIMEOUT_ABS_MS(start + (n * BLINK_PERIOD_MS) +
							 BLINK_ON_MS));
				ret = led_show(NULL);
			}
		}
	}
}

int main(void)
{
	const struct device *const host = DEVICE_DT_GET(SDHC_NODE);
	bool host_ready = device_is_ready(host);
	bool present = false;

	printk("sd_card: build=%s host=%s host_ready=%d uptime_us=%llu\n", PNP_BUILD_TEXT,
	       DT_NODE_FULL_NAME(SDHC_NODE), host_ready ? 1 : 0, now_us());
	judge(STEP_HOST, host_ready);

	/* As the application's start reads the card: before anything else touches it. */
	if (IS_ENABLED(CONFIG_BRINGUP_SD_CARD_FILE_FIRST)) {
		files_step();
	}

	/* A host that is not ready reads as a missing card: then no step uses the card. */
	if (host_ready) {
		judge(STEP_CD, cd_step(host, &present));
	}

	judge(STEP_PADS_START, regs_pads("start"));
	judge(STEP_CLOCKS, regs_clocks());

	if (host_ready) {
		if (present) {
			card_steps(host);

			/* The image's card structure is done: the library has the card alone. */
			if (!IS_ENABLED(CONFIG_BRINGUP_SD_CARD_FILE_FIRST)) {
				files_step();
			}
		} else {
			printk("sd_card: step=no_card\n");
		}
	}

	led_result(result_step(present));

	return 0;
}
