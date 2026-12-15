<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# 125 MHz system clock

Diagnostic only: never the build of the board's emission measurements or of a release.

The snippet `clk-sys-125mhz` runs the system clock of the PlugnPwn board at 125 MHz instead
of 150 MHz, for one diagnostic measurement. Any image of the repository builds this way, for
example the boot marker:

```sh
west build -b plugnpwn/rp2350a/m33_0 -d build/boot_marker_125mhz -S clk-sys-125mhz bringup/boot_marker
```

## What it changes

| | The board | With the snippet |
|---|---|---|
| System PLL | 12 MHz × 75 = 900 MHz VCO, / 6 / 1 = 150 MHz | 12 MHz / 2 × 125 = 750 MHz VCO, / 6 / 1 = 125 MHz |
| `clk_sys`, `clk_peri`, `clk_gpout0` to `clk_gpout3`, `clk_hstx` | 150 MHz | 125 MHz |

From the 12 MHz crystal only a VCO at 750 MHz or at 1500 MHz gives 125 MHz, and only 750 MHz
stays below the 900 MHz VCO of the board's emission measurements. The USB PLL and the clocks
it feeds keep the board's settings.

Only `plugnpwn/rp2350a/m33_0` gets these settings: they belong to its crystal and its
limits. A build for another board accepts `-S clk-sys-125mhz` and leaves that board's
devicetree as it is.

## What to look at

- `zephyr/zephyr.dts` in the build directory: the four values of `pll_sys` and the 125 MHz
  rates, each marked with the snippet's overlay as its source.
- The boot marker's line on the console: `clk_sys=125000000`. Any other number means that
  the system clock does not run at 125 MHz; `n/a` means that the clock controller is not
  ready or cannot report the rate.
