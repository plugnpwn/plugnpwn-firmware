# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Tests of check_board_contract.py.

Run them from the top of the repository::

    python3 -m unittest discover -s scripts -p 'test_*.py'

They need no toolchain. fixtures/board_contract holds excerpts of two builds
for plugnpwn/rp2350a/m33_0, with the paths moved under /workdir: app, the
application's image of app.default, and boot_marker_clk_sys_125mhz, the boot
marker built with the snippet clk-sys-125mhz, the image of
bringup.boot_marker.clk_sys_125mhz. Of each build, devicetree_generated.txt
keeps the lines of zephyr/include/generated/zephyr/devicetree_generated.h that
define the labels, the chosen nodes, the compatibles with an enabled node, and
the nodes and properties that the script reads, with a few lines that it must
pass over; config.txt keeps the lines of zephyr/.config for the options that
the script reads and some beside them; cmake_cache.txt keeps the entries of
CMakeCache.txt for the project, the board and the snippets, each with the
comment above it. Each file starts with two lines, its copyright and its
licence; the script skips them as it skips every line that it does not
parse. The tests check both builds, copies of them changed by hand to break
or to keep one rule each, and the script itself on build directories that
they assemble from the fixture.
"""

import os
import subprocess
import sys
import tempfile
import unittest
from collections.abc import Sequence
from pathlib import Path

import check_board_contract
from test_check_usb_early_wraps import changed

SCRIPT = Path(__file__).resolve().with_name("check_board_contract.py")
FIXTURES = SCRIPT.parent / "fixtures" / "board_contract"
APP = "app"
SNIPPET = "boot_marker_clk_sys_125mhz"
HEADER = "devicetree_generated.txt"
CONFIG = "config.txt"
CACHE = "cmake_cache.txt"
APP_LINE = "project app, with the application's rules; sdhc0 enabled; SD stack; hwinfo driver"
SNIPPET_LINE = (
    "project boot_marker, without the application's rules; snippet clk-sys-125mhz; sdhc0 enabled; "
    "hwinfo driver"
)
SD_HOST = "DT_N_S_soc_S_pio_50200000_S_sdhc"
GPIO0 = "DT_N_S_soc_S_gpio_40028000_S_gpio_port_0"
CLK_PINS = "DT_N_S_pin_controller_S_sdhc0_default_S_clk_pins"
LED_PINS = "DT_N_S_pin_controller_S_pwm_default_S_group1"


def read_fixture(image: str, file: str) -> str:
    """Return a file of the fixture of one build."""
    return (FIXTURES / image / file).read_text(encoding="utf-8")


def define(name: str, value: object) -> str:
    """Return the line of the generated header that defines a macro."""
    return f"#define {name} {value}"


def edit(image: str, file: str, *changes: tuple[str, str]) -> str:
    """Return a file of the fixture with lines replaced, each change as (old, new)."""
    text = read_fixture(image, file)
    for old, new in changes:
        text = changed(text, old, new)
    return text


def added(image: str, file: str, line: str) -> str:
    """Return a file of the fixture with one line added at its end."""
    return read_fixture(image, file) + f"{line}\n"


def analyse(
    image: str = APP, header: str | None = None, config: str | None = None, cache: str | None = None
) -> check_board_contract.Image:
    """Run the checks on the files of a build, as the script does for one image."""
    return check_board_contract.check_board(
        check_board_contract.Devicetree(read_fixture(image, HEADER) if header is None else header),
        check_board_contract.parse_options(
            read_fixture(image, CONFIG) if config is None else config
        ),
        check_board_contract.parse_cache(read_fixture(image, CACHE) if cache is None else cache),
    )


def failures(image: str = APP, **files: str) -> list[str]:
    """Return the failures of a build of the fixture with some of its files replaced."""
    return analyse(image, **files).failures


class ParseTest(unittest.TestCase):
    """The parsers of the files of a build."""

    def test_header(self) -> None:
        tree = check_board_contract.Devicetree(
            "/* A comment */\n"
            "#define DT_N_NODELABEL_vreg                           DT_N_S_soc_S_vreg_40100000\n"
            "#define DT_N_S_soc_S_vreg_40100000_REG_IDX_0_VAL_ADDRESS 1074790400 /* 0x40100000 */\n"
            '#define DT_N_S_node_P_old __WARN("old is deprecated") 7\n'
            "#define DT_N_S_node_FOREACH_CHILD(fn) fn(DT_N_S_node_S_child)\n"
            "#define DT_N_S_node_REQUIRES_ORDS \\\n"
            "\t4, /* /soc */\n"
            "#define DT_N_S_node_EMPTY\n"
        )
        self.assertEqual(
            tree.macros,
            {
                "DT_N_NODELABEL_vreg": "DT_N_S_soc_S_vreg_40100000",
                "DT_N_S_soc_S_vreg_40100000_REG_IDX_0_VAL_ADDRESS": "1074790400",
                "DT_N_S_node_P_old": "7",
                "DT_N_S_node_REQUIRES_ORDS": "\\",
                "DT_N_S_node_EMPTY": "",
            },
        )
        self.assertEqual(tree.label("vreg"), "DT_N_S_soc_S_vreg_40100000")
        self.assertIsNone(tree.label("vre"))
        self.assertEqual(tree.value("DT_N_S_node", "old"), 7)

    def test_label_is_its_whole_macro(self) -> None:
        tree = check_board_contract.Devicetree(read_fixture(APP, HEADER))
        self.assertEqual(tree.label("sdhc0"), SD_HOST)
        self.assertEqual(tree.label("sdhc0_default"), "DT_N_S_pin_controller_S_sdhc0_default")
        self.assertIsNone(tree.label("sdhc"))
        self.assertEqual(tree.chosen("plugnpwn,button"), "DT_N_S_bootsel_button")

    def test_options(self) -> None:
        self.assertEqual(
            check_board_contract.parse_options(
                '# CONFIG_PM is not set\nCONFIG_BOARD_TARGET="plugnpwn/rp2350a/m33_0"\n'
                "CONFIG_SD_DATA_RETRIES=3\n#\n# CONFIG_X=y\n"
            ),
            {"CONFIG_BOARD_TARGET": '"plugnpwn/rp2350a/m33_0"', "CONFIG_SD_DATA_RETRIES": "3"},
        )

    def test_cache(self) -> None:
        self.assertEqual(
            check_board_contract.parse_cache(read_fixture(SNIPPET, CACHE)),
            {"CACHED_SNIPPET": "clk-sys-125mhz", "CMAKE_PROJECT_NAME": "boot_marker"},
        )

    def test_unpack(self) -> None:
        self.assertEqual(check_board_contract.unpack(550), (17, 6))
        self.assertEqual(check_board_contract.unpack(804), (25, 4))


class FixtureTest(unittest.TestCase):
    """The checks on the builds of the fixture and on changed copies of them."""

    def assertFailures(self, image: str, files: dict[str, str], *expected: str) -> None:
        self.assertEqual(failures(image, **files), list(expected))

    def test_application(self) -> None:
        image = analyse(APP)
        self.assertEqual(image.failures, [])
        self.assertEqual(check_board_contract.describe(image), APP_LINE)

    def test_snippet(self) -> None:
        image = analyse(SNIPPET)
        self.assertEqual(image.failures, [])
        self.assertEqual(check_board_contract.describe(image), SNIPPET_LINE)

    def test_pll_sys(self) -> None:
        line = "DT_N_S_clocks_S_pll_sys_P_fb_div"
        header = edit(APP, HEADER, (define(line, 75), define(line, 80)))
        self.assertFailures(
            APP,
            {"header": header},
            "rule 1: pll_sys has clock-div 1, fb-div 80, post-div1 6, post-div2 1, not the values "
            "of the board: clock-div 1, fb-div 75, post-div1 6, post-div2 1",
        )

    def test_pll_usb(self) -> None:
        line = "DT_N_S_clocks_S_pll_usb_P_post_div1"
        header = edit(APP, HEADER, (define(line, 4), define(line, 5)))
        self.assertFailures(
            APP,
            {"header": header},
            "rule 1: pll_usb has clock-div 1, fb-div 64, post-div1 5, post-div2 4, not the values "
            "of the board: clock-div 1, fb-div 64, post-div1 4, post-div2 4",
        )

    def test_pll_property_missing(self) -> None:
        header = edit(APP, HEADER, (define("DT_N_S_clocks_S_pll_usb_P_clock_div", 1), ""))
        self.assertFailures(
            APP,
            {"header": header},
            "rule 1: pll_usb has no clock-div, fb-div 64, post-div1 4, post-div2 4, not the values "
            "of the board: clock-div 1, fb-div 64, post-div1 4, post-div2 4",
        )

    def test_pll_label_missing(self) -> None:
        header = edit(
            APP, HEADER, ("#define DT_N_NODELABEL_pll_sys           DT_N_S_clocks_S_pll_sys", "")
        )
        self.assertFailures(APP, {"header": header}, "rule 1: no node is labelled pll_sys")

    def test_snippet_values_without_the_snippet(self) -> None:
        header = read_fixture(SNIPPET, HEADER)
        self.assertFailures(
            APP,
            {"header": header},
            "rule 1: pll_sys has clock-div 2, fb-div 125, post-div1 6, post-div2 1, not the values "
            "of the board: clock-div 1, fb-div 75, post-div1 6, post-div2 1",
        )

    def test_board_values_with_the_snippet(self) -> None:
        header = read_fixture(APP, HEADER)
        self.assertFailures(
            SNIPPET,
            {"header": header},
            "rule 1: pll_sys has clock-div 1, fb-div 75, post-div1 6, post-div2 1, not the values "
            "of the snippet clk-sys-125mhz: clock-div 2, fb-div 125, post-div1 6, post-div2 1",
        )

    def test_snippet_among_others(self) -> None:
        cache = edit(
            SNIPPET,
            CACHE,
            ("CACHED_SNIPPET:STRING=clk-sys-125mhz", "CACHED_SNIPPET:STRING=other;clk-sys-125mhz"),
        )
        self.assertEqual(failures(SNIPPET, cache=cache), [])

    def test_snippet_of_another_name(self) -> None:
        cache = edit(
            SNIPPET,
            CACHE,
            ("CACHED_SNIPPET:STRING=clk-sys-125mhz", "CACHED_SNIPPET:STRING=clk-sys-125mhz-x"),
        )
        self.assertFailures(
            SNIPPET,
            {"cache": cache},
            "rule 1: pll_sys has clock-div 2, fb-div 125, post-div1 6, post-div2 1, not the values "
            "of the board: clock-div 1, fb-div 75, post-div1 6, post-div2 1",
        )

    def test_drive_strength(self) -> None:
        line = f"{CLK_PINS}_P_drive_strength"
        header = edit(APP, HEADER, (define(line, 4), define(line, 8)))
        self.assertFailures(
            APP,
            {"header": header},
            "rule 2: /pin-controller/sdhc0_default/clk-pins holds GPIO17 and has drive-strength 8, "
            "not 4",
        )

    def test_slew_rate(self) -> None:
        line = f"{LED_PINS}_P_slew_rate"
        header = edit(APP, HEADER, (define(line, 0), define(line, 1)))
        self.assertFailures(
            APP,
            {"header": header},
            "rule 2: /pin-controller/pwm_default/group1 holds GPIO24 and GPIO25 and has "
            "slew-rate 1, not 0",
        )

    def test_pad_property_missing(self) -> None:
        line = "DT_N_S_pin_controller_S_sdhc0_default_S_dat_pins_P_slew_rate"
        header = edit(APP, HEADER, (define(line, 0), ""))
        self.assertFailures(
            APP,
            {"header": header},
            "rule 2: /pin-controller/sdhc0_default/dat-pins holds GPIO20, GPIO21, GPIO22 and "
            "GPIO23 and has no slew-rate, not 0",
        )

    def test_pad_outside_the_fixed_ones(self) -> None:
        # The console's transmit pin, GPIO14, is not one of GPIO17 to GPIO25.
        line = "DT_N_S_pin_controller_S_uart0_default_S_group1_P_drive_strength"
        header = edit(APP, HEADER, (define(line, 4), define(line, 8)))
        self.assertEqual(failures(APP, header=header), [])

    def test_pinmux_unreadable(self) -> None:
        header = edit(APP, HEADER, (define(f"{CLK_PINS}_P_pinmux_IDX_0", 550), ""))
        unreadable = check_board_contract.UNREADABLE
        self.assertFailures(
            APP,
            {"header": header},
            f"rule 2: /pin-controller/sdhc0_default/clk-pins {unreadable}",
            f"rule 3: /pin-controller/sdhc0_default/clk-pins {unreadable}",
        )

    def test_sd_pin_moved(self) -> None:
        header = edit(
            APP,
            HEADER,
            (define(f"{CLK_PINS}_P_pinmux_IDX_0", 550), define(f"{CLK_PINS}_P_pinmux_IDX_0", 518)),
        )
        self.assertFailures(
            APP,
            {"header": header},
            "rule 3: the pinctrl-0 of sdhc0 holds GPIO16 on PIO0, GPIO18 on PIO0, GPIO20 on PIO0, "
            "GPIO21 on PIO0, GPIO22 on PIO0, GPIO23 on PIO0, not GPIO17, GPIO18 and GPIO20 to "
            "GPIO23 on PIO0",
        )

    def test_sd_pin_on_another_function(self) -> None:
        line = "DT_N_S_pin_controller_S_sdhc0_default_S_cmd_pins_P_pinmux_IDX_0"
        header = edit(APP, HEADER, (define(line, 582), define(line, 583)))
        self.assertFailures(
            APP,
            {"header": header},
            "rule 3: the pinctrl-0 of sdhc0 holds GPIO17 on PIO0, GPIO18 on function 7, GPIO20 on "
            "PIO0, GPIO21 on PIO0, GPIO22 on PIO0, GPIO23 on PIO0, not GPIO17, GPIO18 and GPIO20 "
            "to GPIO23 on PIO0",
        )

    def test_sd_pin_added(self) -> None:
        # GPIO19, the card detect's line, lies between the pins of the SD bus.
        length = f"{CLK_PINS}_P_pinmux_LEN"
        header = edit(APP, HEADER, (define(length, 1), define(length, 2)))
        header += f"{define(f'{CLK_PINS}_P_pinmux_IDX_1', 614)}\n"
        self.assertFailures(
            APP,
            {"header": header},
            "rule 3: the pinctrl-0 of sdhc0 holds GPIO17 on PIO0, GPIO18 on PIO0, GPIO19 on PIO0, "
            "GPIO20 on PIO0, GPIO21 on PIO0, GPIO22 on PIO0, GPIO23 on PIO0, not GPIO17, GPIO18 "
            "and GPIO20 to GPIO23 on PIO0",
        )

    def test_led_pin_moved(self) -> None:
        line = f"{LED_PINS}_P_pinmux_IDX_1"
        header = edit(APP, HEADER, (define(line, 804), define(line, 836)))
        self.assertFailures(
            APP,
            {"header": header},
            "rule 3: the pinctrl-0 of pwm holds GPIO24 on PWM, GPIO26 on PWM, not GPIO24 and "
            "GPIO25 on PWM",
        )

    def test_led_pin_added(self) -> None:
        length = f"{LED_PINS}_P_pinmux_LEN"
        header = edit(APP, HEADER, (define(length, 2), define(length, 3)))
        header += f"{define(f'{LED_PINS}_P_pinmux_IDX_2', 836)}\n"
        self.assertFailures(
            APP,
            {"header": header},
            "rule 3: the pinctrl-0 of pwm holds GPIO24 on PWM, GPIO25 on PWM, GPIO26 on PWM, not "
            "GPIO24 and GPIO25 on PWM",
        )

    def other_state(self, pinmux: int, drive_strength: int) -> str:
        """Return the header of the application with a pin state that no node uses."""
        group = "DT_N_S_pin_controller_S_pwm_default_sleep_S_group1"
        return "".join(
            f"{line}\n"
            for line in (
                read_fixture(APP, HEADER).rstrip("\n"),
                define(f"{group}_PATH", '"/pin-controller/pwm_default_sleep/group1"'),
                define(f"{group}_P_pinmux_IDX_0", pinmux),
                define(f"{group}_P_pinmux_LEN", 1),
                define(f"{group}_P_drive_strength", drive_strength),
                define(f"{group}_P_slew_rate", 0),
            )
        )

    def test_state_that_no_node_uses(self) -> None:
        # Its name begins with the name of the LED's state, whose pins it does not join.
        self.assertEqual(failures(APP, header=self.other_state(836, 8)), [])
        self.assertFailures(
            APP,
            {"header": self.other_state(804, 8)},
            "rule 2: /pin-controller/pwm_default_sleep/group1 holds GPIO25 and has "
            "drive-strength 8, not 4",
        )

    def test_sd_host_without_pin_control(self) -> None:
        header = edit(APP, HEADER, (define(f"{SD_HOST}_P_pinctrl_0_LEN", 1), ""))
        self.assertFailures(APP, {"header": header}, "rule 3: sdhc0 has no pinctrl-0")

    def test_bus_width(self) -> None:
        line = f"{SD_HOST}_P_bus_width"
        header = edit(APP, HEADER, (define(line, 4), define(line, 1)))
        self.assertFailures(APP, {"header": header}, "rule 4: sdhc0 has bus-width 1, not 4")

    def test_bus_frequency(self) -> None:
        line = f"{SD_HOST}_P_max_bus_freq"
        header = edit(APP, HEADER, (define(line, 18750000), define(line, 25000000)))
        self.assertFailures(
            APP, {"header": header}, "rule 4: sdhc0 has max-bus-freq 25000000, not 18750000"
        )

    def test_card_detect_past_the_filter(self) -> None:
        line = f"{SD_HOST}_P_cd_gpios_IDX_0_PH"
        header = edit(APP, HEADER, (define(line, "DT_N_S_card_detect"), define(line, GPIO0)))
        self.assertFailures(
            APP,
            {"header": header},
            "rule 4: the cd-gpios of sdhc0 is a line of /soc/gpio@40028000/gpio-port@0, not of "
            "the node labelled card_detect",
        )

    def test_card_detect_cells(self) -> None:
        for cell in ("pin", "flags"):
            with self.subTest(cell):
                line = f"{SD_HOST}_P_cd_gpios_IDX_0_VAL_{cell}"
                header = edit(APP, HEADER, (define(line, 0), define(line, 1)))
                self.assertFailures(
                    APP, {"header": header}, f"rule 4: the cd-gpios of sdhc0 has {cell} 1, not 0"
                )

    def test_sd_host_without_card_detect(self) -> None:
        line = f"{SD_HOST}_P_cd_gpios_IDX_0_PH"
        header = edit(APP, HEADER, (define(line, "DT_N_S_card_detect"), ""))
        self.assertFailures(APP, {"header": header}, "rule 4: sdhc0 has no cd-gpios")

    def test_sd_host_disabled(self) -> None:
        header = edit(
            APP,
            HEADER,
            (define(f"{SD_HOST}_STATUS_okay", 1), define(f"{SD_HOST}_STATUS_disabled", 1)),
            (define(f"{SD_HOST}_P_bus_width", 4), define(f"{SD_HOST}_P_bus_width", 1)),
        )
        image = analyse(APP, header=header)
        self.assertEqual(image.failures, [])
        self.assertEqual(
            check_board_contract.describe(image),
            "project app, with the application's rules; sdhc0 not enabled; SD stack; hwinfo driver",
        )

    def test_board_image_without_card_detect(self) -> None:
        # Without the filter the SD host reads the socket's line itself.
        header = "".join(
            f"{line}\n"
            for line in read_fixture(APP, HEADER).splitlines()
            if "card_detect" not in line or "cd_gpios" in line
        )
        header = changed(
            header,
            define(f"{SD_HOST}_P_cd_gpios_IDX_0_PH", "DT_N_S_card_detect"),
            define(f"{SD_HOST}_P_cd_gpios_IDX_0_PH", GPIO0),
        )
        self.assertFailures(
            APP,
            {"header": header},
            "rule 4: the cd-gpios of sdhc0 is a line of /soc/gpio@40028000/gpio-port@0, not of "
            "the node labelled card_detect",
            "rule 5: no node is labelled card_detect",
        )

    def test_card_detect_line(self) -> None:
        for cell, value, expected in (
            ("pin", 18, "rule 5: the input-gpios of card_detect has pin 18, not 19"),
            (
                "flags",
                16,
                "rule 5: the input-gpios of card_detect has flags 16, not 17, GPIO_ACTIVE_LOW | "
                "GPIO_PULL_UP",
            ),
        ):
            with self.subTest(cell):
                line = f"DT_N_S_card_detect_P_input_gpios_IDX_0_VAL_{cell}"
                old = define(line, {"pin": 19, "flags": 17}[cell])
                header = edit(APP, HEADER, (old, define(line, value)))
                self.assertFailures(APP, {"header": header}, expected)

    def test_card_detect_controller(self) -> None:
        line = "DT_N_S_card_detect_P_input_gpios_IDX_0_PH"
        header = edit(APP, HEADER, (define(line, GPIO0), define(line, "DT_N_S_soc_S_pio_50200000")))
        self.assertFailures(
            APP,
            {"header": header},
            "rule 5: the input-gpios of card_detect is a line of DT_N_S_soc_S_pio_50200000, not of "
            "the node labelled gpio0",
        )

    def test_debounce(self) -> None:
        line = "DT_N_S_card_detect_P_debounce_ms"
        for new, expected in (
            (define(line, 1), []),
            (define(line, 0), ["rule 5: card_detect has debounce-ms 0, not 1 or more"]),
            ("", ["rule 5: card_detect has no debounce-ms, not 1 or more"]),
        ):
            with self.subTest(new):
                header = edit(APP, HEADER, (define(line, 5), new))
                self.assertEqual(failures(APP, header=header), expected)

    def test_board_image_without_the_chosen_button(self) -> None:
        line = "#define DT_CHOSEN_plugnpwn_button                DT_N_S_bootsel_button"
        header = edit(APP, HEADER, (line, ""))
        self.assertFailures(APP, {"header": header}, "rule 6: no node is chosen as plugnpwn,button")

    def test_button_times(self) -> None:
        for name, old, new, expected in (
            ("poll_period_ms", 5, 10, None),
            ("poll_period_ms", 5, 4, "poll-period-ms 4, not 5 to 10"),
            ("poll_period_ms", 5, 11, "poll-period-ms 11, not 5 to 10"),
            ("debounce_down_ms", 20, 19, "debounce-down-ms 19, not 20 or more"),
            ("debounce_up_ms", 20, 19, "debounce-up-ms 19, not 20 or more"),
            ("debounce_up_ms", 20, 100, None),
        ):
            with self.subTest(name=name, value=new):
                line = f"DT_N_S_bootsel_button_P_{name}"
                header = edit(APP, HEADER, (define(line, old), define(line, new)))
                self.assertEqual(
                    failures(APP, header=header),
                    [f"rule 6: /bootsel-button has {expected}"] if expected else [],
                )

    def test_regulator_enabled(self) -> None:
        line = "DT_N_S_soc_S_vreg_40100000_STATUS"
        header = edit(APP, HEADER, (define(f"{line}_disabled", 1), define(f"{line}_okay", 1)))
        self.assertFailures(APP, {"header": header}, "rule 7: vreg is enabled")

    def test_regulator_under_another_label(self) -> None:
        header = added(
            APP, HEADER, define("DT_COMPAT_HAS_OKAY_raspberrypi_core_supply_regulator", 1)
        )
        self.assertFailures(
            APP,
            {"header": header},
            "rule 7: a node with the compatible raspberrypi,core-supply-regulator is enabled",
        )

    def test_regulator_label_missing(self) -> None:
        line = "#define DT_N_NODELABEL_vreg                           DT_N_S_soc_S_vreg_40100000"
        header = edit(APP, HEADER, (line, ""))
        self.assertFailures(APP, {"header": header}, "rule 7: no node is labelled vreg")

    def test_power_states(self) -> None:
        for name in ("CONFIG_PM_S2RAM", "CONFIG_POWEROFF"):
            for image in (APP, SNIPPET):
                with self.subTest(name=name, image=image):
                    config = added(image, CONFIG, f"{name}=y")
                    self.assertFailures(image, {"config": config}, f"rule 7: {name} is set")

    def test_bus_current(self) -> None:
        # The option takes only even values, so 198 is the edge below the bound.
        for value, expected in (
            (200, []),
            (500, []),
            (198, ["rule 8: CONFIG_BRINGUP_USB_MAX_POWER_MA is 198, not 200 or more"]),
            (100, ["rule 8: CONFIG_BRINGUP_USB_MAX_POWER_MA is 100, not 200 or more"]),
        ):
            with self.subTest(value):
                config = added(SNIPPET, CONFIG, f"CONFIG_BRINGUP_USB_MAX_POWER_MA={value}")
                self.assertEqual(failures(SNIPPET, config=config), expected)

    def test_retries(self) -> None:
        for old, new, expected in (
            (
                "CONFIG_SD_CMD_RETRIES=0",
                "CONFIG_SD_CMD_RETRIES=1",
                "CONFIG_SD_CMD_RETRIES is 1, not 0",
            ),
            ("CONFIG_SD_CMD_RETRIES=0", "", "CONFIG_SD_CMD_RETRIES is not set, not 0"),
            (
                "CONFIG_SD_DATA_RETRIES=3",
                "CONFIG_SD_DATA_RETRIES=0",
                "CONFIG_SD_DATA_RETRIES is 0, not 3",
            ),
            ("CONFIG_SD_DATA_RETRIES=3", "", "CONFIG_SD_DATA_RETRIES is not set, not 3"),
        ):
            with self.subTest(new):
                config = edit(APP, CONFIG, (old, new))
                self.assertFailures(APP, {"config": config}, f"rule 9: {expected}")

    def test_retries_without_the_sd_stack(self) -> None:
        config = added(SNIPPET, CONFIG, "CONFIG_SD_CMD_RETRIES=1")
        self.assertEqual(failures(SNIPPET, config=config), [])

    def test_device_id(self) -> None:
        option = "CONFIG_HWINFO_RPI_PICO_CHIP_ID=y"
        expected = "rule 10: CONFIG_HWINFO_RPI_PICO_CHIP_ID is not set"
        for image in (APP, SNIPPET):
            for new in ("# CONFIG_HWINFO_RPI_PICO_CHIP_ID is not set", ""):
                with self.subTest(image=image, new=new):
                    config = edit(image, CONFIG, (option, new))
                    self.assertFailures(image, {"config": config}, expected)

    def test_device_id_without_the_hwinfo_driver(self) -> None:
        # A .config without the driver has no line for the option, which depends on it.
        for image in (APP, SNIPPET):
            with self.subTest(image):
                config = edit(
                    image,
                    CONFIG,
                    ("CONFIG_HWINFO_RPI_PICO=y", "# CONFIG_HWINFO_RPI_PICO is not set"),
                    ("CONFIG_HWINFO_RPI_PICO_CHIP_ID=y", ""),
                )
                result = analyse(image, config=config)
                self.assertEqual(result.failures, [])
                self.assertNotIn("hwinfo driver", check_board_contract.describe(result))

    def test_application_options(self) -> None:
        for old, new, expected in (
            ("# CONFIG_REBOOT is not set", "CONFIG_REBOOT=y", "CONFIG_REBOOT is set"),
            ("# CONFIG_PM is not set", "CONFIG_PM=y", "CONFIG_PM is set"),
            (
                "CONFIG_USBD_MSC_SCSI_BUFFER_SIZE=4096",
                "CONFIG_USBD_MSC_SCSI_BUFFER_SIZE=4095",
                "CONFIG_USBD_MSC_SCSI_BUFFER_SIZE is 4095, not 4096 or more",
            ),
            (
                "CONFIG_USBD_MSC_SCSI_BUFFER_SIZE=4096",
                "CONFIG_USBD_MSC_SCSI_BUFFER_SIZE=512",
                "CONFIG_USBD_MSC_SCSI_BUFFER_SIZE is 512, not 4096 or more",
            ),
            (
                "CONFIG_USBD_MSC_SCSI_BUFFER_SIZE=4096",
                "",
                "CONFIG_USBD_MSC_SCSI_BUFFER_SIZE is not set, not 4096 or more",
            ),
        ):
            with self.subTest(new):
                config = edit(APP, CONFIG, (old, new))
                self.assertFailures(APP, {"config": config}, f"rule 11: {expected}")

    def test_larger_buffer(self) -> None:
        config = edit(
            APP,
            CONFIG,
            ("CONFIG_USBD_MSC_SCSI_BUFFER_SIZE=4096", "CONFIG_USBD_MSC_SCSI_BUFFER_SIZE=8192"),
        )
        self.assertEqual(failures(APP, config=config), [])

    def test_application_options_in_another_project(self) -> None:
        # The boot marker's own image, and the application's options in a project of another name.
        config = edit(SNIPPET, CONFIG, ("# CONFIG_REBOOT is not set", "CONFIG_REBOOT=y"))
        self.assertEqual(failures(SNIPPET, config=config), [])
        config = edit(
            APP,
            CONFIG,
            ("# CONFIG_REBOOT is not set", "CONFIG_REBOOT=y"),
            ("CONFIG_USBD_MSC_SCSI_BUFFER_SIZE=4096", "CONFIG_USBD_MSC_SCSI_BUFFER_SIZE=512"),
        )
        cache = edit(
            APP, CACHE, ("CMAKE_PROJECT_NAME:STATIC=app", "CMAKE_PROJECT_NAME:STATIC=usb_drive")
        )
        image = analyse(APP, config=config, cache=cache)
        self.assertEqual(image.failures, [])
        self.assertEqual(
            check_board_contract.describe(image),
            "project usb_drive, without the application's rules; sdhc0 enabled; SD stack; "
            "hwinfo driver",
        )


class CommandTest(unittest.TestCase):
    """The script on build directories assembled from the fixture."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory(prefix="check-board-contract-")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()

    def image(
        self,
        name: str,
        fixture: str = APP,
        leave_out: Sequence[str] = (),
        **files: str,
    ) -> str:
        """Return a zephyr.elf in a build of its own with the files of a build of the fixture."""
        build = self.root / name
        places = {
            HEADER: build
            / "zephyr"
            / "include"
            / "generated"
            / "zephyr"
            / "devicetree_generated.h",
            CONFIG: build / "zephyr" / ".config",
            CACHE: build / "CMakeCache.txt",
        }
        texts = {"header": HEADER, "config": CONFIG, "cache": CACHE}
        for key, file in texts.items():
            if file in leave_out:
                continue
            path = places[file]
            path.parent.mkdir(parents=True, exist_ok=True)
            text = files.get(key)
            path.write_text(read_fixture(fixture, file) if text is None else text, encoding="utf-8")
        elf = build / "zephyr" / "zephyr.elf"
        elf.parent.mkdir(parents=True, exist_ok=True)
        elf.write_text("", encoding="utf-8")
        return str(elf)

    def run_script(self, *images: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(SCRIPT), *images],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            text=True,
            check=False,
            env={**os.environ, "PYTHONIOENCODING": "utf-8"},
        )

    def assertRun(self, images: Sequence[str], status: int, *lines: str) -> None:
        result = self.run_script(*images)
        expected = "".join(f"{line}\n" for line in lines)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (status, expected, ""))

    def test_sound_images(self) -> None:
        app = self.image("app")
        snippet = self.image("snippet", SNIPPET)
        self.assertRun(
            [app, snippet],
            0,
            f"PASS {app}: {APP_LINE}",
            f"PASS {snippet}: {SNIPPET_LINE}",
            "2 images checked",
        )

    def test_failing_image(self) -> None:
        sound = self.image("sound", SNIPPET)
        config = edit(APP, CONFIG, ("# CONFIG_REBOOT is not set", "CONFIG_REBOOT=y"))
        line = f"{SD_HOST}_P_bus_width"
        header = edit(APP, HEADER, (define(line, 4), define(line, 1)))
        failing = self.image("failing", config=config, header=header)
        self.assertRun(
            [sound, failing],
            1,
            f"PASS {sound}: {SNIPPET_LINE}",
            f"FAIL {failing}: {APP_LINE}",
            "  rule 4: sdhc0 has bus-width 1, not 4",
            "  rule 11: CONFIG_REBOOT is set",
            "1 of 2 images failed",
        )

    def test_application_from_another_checkout(self) -> None:
        # The application's rules follow the project's name, not the place of its sources.
        cache = edit(
            APP,
            CACHE,
            (
                "APPLICATION_SOURCE_DIR:PATH=/workdir/plugnpwn-firmware/app",
                "APPLICATION_SOURCE_DIR:PATH=/elsewhere/checkout/app",
            ),
            (
                "CMAKE_HOME_DIRECTORY:INTERNAL=/workdir/plugnpwn-firmware/app",
                "CMAKE_HOME_DIRECTORY:INTERNAL=/elsewhere/checkout/app",
            ),
        )
        config = edit(APP, CONFIG, ("# CONFIG_PM is not set", "CONFIG_PM=y"))
        elf = self.image("elsewhere", cache=cache, config=config)
        self.assertRun(
            [elf],
            1,
            f"FAIL {elf}: {APP_LINE}",
            "  rule 11: CONFIG_PM is set",
            "1 of 1 image failed",
        )

    def test_image_of_another_board(self) -> None:
        board = 'CONFIG_BOARD_TARGET="plugnpwn/rp2350a/m33_0"'
        other = self.image(
            "other",
            config=edit(APP, CONFIG, (board, 'CONFIG_BOARD_TARGET="rpi_pico2/rp2350a/m33_0"')),
        )
        # A skipped image needs no generated header and no cache.
        none = self.image("none", config=edit(APP, CONFIG, (board, "")), leave_out=(HEADER, CACHE))
        sound = self.image("sound")
        self.assertRun(
            [other, none, sound],
            0,
            f"SKIP {other}: board target rpi_pico2/rp2350a/m33_0",
            f"SKIP {none}: no board target",
            f"PASS {sound}: {APP_LINE}",
            "1 image checked, 2 skipped",
        )

    def test_only_images_of_other_boards(self) -> None:
        board = 'CONFIG_BOARD_TARGET="plugnpwn/rp2350a/m33_0"'
        config = edit(APP, CONFIG, (board, 'CONFIG_BOARD_TARGET="qemu_cortex_m3/ti_lm3s6965"'))
        elf = self.image("qemu", config=config)
        self.assertRun(
            [elf],
            1,
            f"SKIP {elf}: board target qemu_cortex_m3/ti_lm3s6965",
            "no image checked: no image is built for plugnpwn/rp2350a/m33_0, 1 skipped",
        )

    def test_no_image(self) -> None:
        self.assertRun([], 1, "no image checked: no image is built for plugnpwn/rp2350a/m33_0")

    def test_missing_files(self) -> None:
        for file, path in (
            (CONFIG, Path("zephyr", ".config")),
            (CACHE, Path("CMakeCache.txt")),
            (HEADER, Path("zephyr", "include", "generated", "zephyr", "devicetree_generated.h")),
        ):
            with self.subTest(file):
                name = file.replace(".", "-")
                elf = self.image(name, leave_out=(file,))
                result = self.run_script(elf)
                self.assertEqual((result.returncode, result.stderr), (1, ""))
                self.assertTrue(
                    result.stdout.startswith(
                        f"FAIL {elf}: cannot read {self.root / name / path}: "
                    ),
                    result.stdout,
                )
                self.assertTrue(result.stdout.endswith("\n1 of 1 image failed\n"), result.stdout)

    def test_cache_without_the_project(self) -> None:
        cache = edit(APP, CACHE, ("CMAKE_PROJECT_NAME:STATIC=app", ""))
        elf = self.image("nameless", cache=cache)
        self.assertRun(
            [elf],
            1,
            f"FAIL {elf}: {self.root / 'nameless' / 'CMakeCache.txt'} names no CMAKE_PROJECT_NAME",
            "1 of 1 image failed",
        )

    def test_missing_image(self) -> None:
        elf = str(self.root / "missing" / "zephyr" / "zephyr.elf")
        self.assertRun([elf], 1, f"FAIL {elf}: no such image", "1 of 1 image failed")

    def test_usage_error(self) -> None:
        result = self.run_script("--all")
        self.assertEqual((result.returncode, result.stdout), (2, ""))
        self.assertIn("unrecognized arguments: --all", result.stderr)


if __name__ == "__main__":
    unittest.main()
