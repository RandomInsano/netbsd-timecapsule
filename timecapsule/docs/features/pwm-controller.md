# PWM controller

## Purpose and scope

The SoC's PWM controller drives the fan on both boards. This page
specifies a driver that offers its channels to the system's PWM
framework: a consumer such as the fan driver asks for a period, a duty
cycle and a polarity, and the driver turns them into register values.

Left out: the drive-type bits (open drain), reading back what the
hardware does, and power management. Only channel 0 is wired to
anything known; channels 1 to 3 are driven by the same code but untested.

## Hardware interface

The BCM53018's iProc PWM block is at physical address 0x18002000. Its
clock is the 25 MHz reference oscillator. All registers are 32 bits.

| Offset | Register | Bits | Use |
|---|---|---|---|
| 0x00 | CTRL | ch | channel enable: 1 = running |
| | | 8 + ch | polarity: 1 = normal (output high for the duty part), 0 = inverted |
| | | 15 + ch | drive type: 0 = full drive (left as found) |
| 0x04 + 8 × ch | PERIOD | 15:0 | period, in prescaled clock counts, at least 2 |
| 0x08 + 8 × ch | DUTY | 15:0 | high time, in prescaled clock counts, at most the period |
| 0x24 | PRESCALE | 6 bits per channel | divider − 1: channel 0 in bits 23:18, 1 in 17:12, 2 in 11:6, 3 in 5:0 |

    period (ns) = 10^9 × (prescale + 1) × PERIOD / clock (Hz)
    duty (ns)   = 10^9 × (prescale + 1) × DUTY / clock (Hz)

**A new period, duty, prescale or polarity takes effect only when the
channel's enable bit goes from 0 to 1.** Writing the registers of a
running channel changes nothing until then. Linux's driver waits 400 ns
between clearing and setting the enable bit.

Left by the boot loader, on both boards: CTRL 0x101 (channel 0 enabled,
normal polarity, full drive), channel 0 period 100 counts (4000 ns), duty
0, channel 0's prescale field 0. PRESCALE read 0x18 on the Time Capsule
(channel 3's field holds 24).

Pads (Linux's pin controller data, `pinctrl-ns.c`): channels 0 to 3 on
GPIO 8 to 11. Channel 0's pad drives the fan; GPIO 10 and 11 are the
status LEDs.

## Required behaviour

### Attach

1. Map the registers and enable the clock named in the device tree; read
   its rate. No clock: fail to attach. A rate of 0: attach, but refuse
   every configuration.
2. Offer four channels. Touch no register: the boot loader's settings
   stay until a consumer configures a channel.

### Configuring a channel

Given a period and a duty cycle in nanoseconds and a polarity:

1. Fail with "invalid argument" if the duty cycle exceeds the period.
2. Find the smallest prescale from 0 to 63 for which the period fits:
   PERIOD = period × clock / (prescale + 1) / 10^9, rounded down, at most
   0xffff. DUTY is computed the same way. None fits, or PERIOD comes out
   below 2: fail with "invalid argument".
3. Note whether the channel is enabled, then clear its enable bit and
   wait at least 400 ns.
4. Write the channel's prescale field (keeping the other channels'),
   PERIOD and DUTY.
5. Write CTRL with the channel's polarity bit set for normal polarity,
   cleared for inverted, and its enable bit as noted in step 3. Wait at
   least 400 ns.
6. Remember the configuration, to report it when asked.

A channel that was disabled stays disabled: its new settings take effect
when it is enabled.

### Enabling and disabling

Set or clear the channel's enable bit, then wait at least 400 ns. Writing
the same value again is skipped.

## Timing and ordering

- At least 400 ns between clearing and setting an enable bit. The
  implementation waits 1 µs.
- CTRL and PRESCALE hold bits of all four channels: every change is a
  read-modify-write under one lock.
- Configuring a channel restarts its output: one period may be cut
  short.

## Errors and recovery

| Failure | Result |
|---|---|
| Duty cycle longer than the period | "invalid argument", nothing written |
| Period too long for prescale 63, or shorter than 2 counts | "invalid argument", nothing written |
| No clock in the device tree, or rate 0 | attach fails, or every configuration fails |
| Device tree asks for channel 4 or above | the consumer gets no channel |

## External interface

Device tree: the SoC's node, from Linux's `bcm-ns.dtsi`, used
unchanged (the board enables it with `status = "okay"`):

```dts
pwm: pwm@18002000 {
	compatible = "brcm,iproc-pwm";
	reg = <0x18002000 0x28>;
	clocks = <&osc>;
	#pwm-cells = <3>;
	status = "disabled";
};
```

A consumer names a channel with three cells: channel number, period in
nanoseconds, and flags (bit 0 = inverted polarity), for example
`pwms = <&pwm 0 4000 0>`.

What the user sees, in NetBSD:

```
iprocpwm0 at simplebus0: PWM (25000000 Hz clock)
```

## Conformance tests

Setup: a unit running the kernel with the fan driver (`fan.md`). The fan
on channel 0 is the load: its tachometer shows what the output does, and
the fan driver's fixed-duty setting drives channel 0 through this
driver. Register pokes go straight to channel 0 (NetBSD: `devmem`).

| # | Steps | Expected |
|---|---|---|
| 1 | Boot | attach line with a 25 MHz clock; the fan driver attaches to channel 0 |
| 2 | Read channel 0's registers | PERIOD 100 counts (4000 ns); channel 0's prescale 0; CTRL bits 0 and 8 set, bit 15 clear |
| 3 | Fixed duty 255, 128, 64 of 255 | DUTY 100, 50, 25 counts; fan 6300-8600, 3400-4800, 1700-2500 rpm |
| 4 | At duty 64: write DUTY = 100 directly; then clear and set the enable bit | speed unchanged (±15%); then full speed |
| 5 | Clear the polarity bit directly; then clear and set the enable bit; then set polarity and toggle enable again | still full speed; then the fan slows below 3000 rpm (output inverted, 100% becomes 0%); then full speed |
| 6 | Fixed duty 63, then 64; then automatic | DUTY 25 counts, CTRL 0x101: the driver configures the channel again after the pokes |

The speed ranges come from the fan's measured curve (`fan.md`) with room
for unit-to-unit spread: duty 255, 128 and 64 gave 7395, 4079 and 2070
rpm on the Time Capsule.

Example: `tools/pwm_conformance.sh` in the development notes repository.
All passed on the Time Capsule on 2026-12-17, twice.

## Sources and confidence

| Fact | Source | Licence | Public |
|---|---|---|---|
| Base address 0x18002000 | NetBSD `bcm53xx_reg.h` (`PWM_BASE` in ChipCommon B) and Linux `bcm5301x.dtsi` | BSD / GPL-2.0 (interface) | yes |
| Register layout, period formula, 400 ns between enable changes, drive-type bits | Linux `drivers/pwm/pwm-bcm-iproc.c`, read as documentation only. **Flagged**: no BSD-licensed source describes the block | GPL-2.0 (documentation use) | yes |
| CTRL, PERIOD, DUTY and channel 0's prescale field as above; clock 25 MHz (100 counts = the DT's 4000 ns) | measured 2026-12-17: register reads against the fan driver's settings, tests 2 and 3 | measurement | yes |
| New settings take effect only on the enable edge, polarity included | measured 2026-12-17, tests 4 and 5 | measurement | yes |
| Boot loader's settings | register reads at boot on both boards (HARDWARE.md) | measurement | yes |
| Channels 0-3 on GPIO 8-11 | Linux `pinctrl-ns.c`, read as documentation; channel 0 on GPIO 8 confirmed by the fan | GPL-2.0 (documentation use); measurement | yes |

The flagged source is confirmed by measurement for everything channel 0
uses. Not confirmed: channels 1 to 3, prescale values other than 0, the
drive-type bits, and the 400 ns figure (the implementation waits longer).

## Known limits and open questions

- Channels 1 to 3 are unconfirmed. An earlier test (2026-11-22, HARDWARE.md)
  muxed channels 2 and 3 onto the status-LED pads (GPIO 10, 11) and saw
  no output at any setting, while channel 0 drove the fan in the same
  test. Whether those channels drive their pads at all on this chip is
  open; it needs a logic probe.
- Prescale above 0 is untested: a 4000 ns period needs none.
- The PWM frequency itself was not measured (no oscilloscope); it
  follows from the 25 MHz clock in the device tree, which matches the
  boot loader's 100-count period for Apple's 4000 ns.
- The driver does not read back the boot loader's settings: until a
  consumer configures a channel, the framework reports what the device
  tree asked for, not what runs.

## Example implementation

NetBSD: `sys/arch/arm/broadcom/iproc_pwm.c`, device `iprocpwm`, attached
from the device tree (`files.iproc`), a `pwm(9)` provider. Written from
this page: Linux's driver and the earlier version were not consulted
while writing it.

- `ipwm_attach()`: attach; registers the controller with
  `fdtbus_register_pwm_controller()`.
- `ipwm_get_tag()`: turns a consumer's cells into a channel and its
  starting period and polarity.
- `ipwm_set_config()`: configuring. The divider is computed directly,
  as the smallest that brings the period within 16 bits:
  ⌈counts at full rate / 0xffff⌉. Polarity and the old enable state go
  back in a single CTRL write.
- `ipwm_enable()`, `ipwm_get_config()`: enabling, reporting.
- Choices left free: the 1 µs wait, and how the prescale is found (any
  method that gives the smallest that fits).
