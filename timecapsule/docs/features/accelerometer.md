# Accelerometer (LIS3DSH)

## Purpose and scope

The Time Capsule carries an ST LIS3DSH three-axis accelerometer; the
AirPort Extreme has none. Apple's firmware uses it to park the disk's
heads when the unit falls or is knocked. This page specifies a driver
that reports the three axes and the chip's temperature, and reports
free fall and motion as they happen, through the chip's INT1 output.

The free-fall and motion detection runs inside the chip: its two state
machines run ST's own example programs from application note AN3393.

Left out: parking the disk's heads (a later feature can listen for the
events), full scales other than ±2 g, the FIFO, INT2, the chip's other
programs, and power-down.

## Hardware interface

The chip is at I2C address 0x1d on the SoC's I2C controller (see
`i2c-controller.md`), Time Capsule only. Every register is one byte, read
and written with a register number followed by the data. With CTRL6's
ADD_INC set, a read of several bytes walks through consecutive
registers.

Identification:

| Register | Meaning | Value read |
|---|---|---|
| 0x0f | WHO_AM_I | 0x3f |
| 0x0d | INFO1 | 0x21 |

Registers used:

| Register | Name | Use |
|---|---|---|
| 0x0c | OUT_T | temperature: two's complement, 1 °C per step, 0 = 25 °C |
| 0x18 | STAT | bit 3 INT_SM1, bit 2 INT_SM2: which state machine raised the interrupt |
| 0x20 | CTRL4 | bits 7:4 output rate, bit 3 BDU (block data update), bits 2:0 Z/Y/X enable |
| 0x21 | CTRL1 | state machine 1: bit 3 = 0 sends it to INT1, bit 0 enables it |
| 0x22 | CTRL2 | state machine 2, same bits |
| 0x23 | CTRL3 | bit 6 IEA (INT1 active high), bit 5 IEL (1 = pulsed, 0 = latched), bit 3 INT1 enable |
| 0x24 | CTRL5 | bits 7:6 filter bandwidth, bits 5:3 full scale |
| 0x25 | CTRL6 | bit 4 ADD_INC (auto-increment) |
| 0x28-0x2d | OUT_X/Y/Z | each axis 16 bits, low byte first, two's complement |

Each state machine has a block of 32 registers: state machine 1 at
0x40, state machine 2 at 0x60. Offsets within a block:

| Offset | Name | Use |
|---|---|---|
| 0x00-0x0f | ST1-ST16 | the program: 16 one-byte steps |
| 0x14, 0x15 | TIM1 | timer 1, low and high byte, in samples |
| 0x16 | THRS2 | threshold 2 |
| 0x17 | THRS1 | threshold 1 |
| 0x19 | MASK_B | axis mask B |
| 0x1a | MASK_A | axis mask A |
| 0x1b | SETT | settings: bit 1 R_TAM, bit 0 SITR |
| 0x1f | OUTS | which axes triggered; reading it releases the interrupt |

Mask and OUTS bits: 7 +X, 6 −X, 5 +Y, 4 −Y, 3 +Z, 2 −Z. A threshold step
is full scale / 128: 15.625 mg at ±2 g.

Axis sensitivity, by CTRL5 full scale: ±2 g = 0.06 mg per step, ±4 g =
0.12, ±6 g = 0.18, ±8 g = 0.24, ±16 g = 0.73.

INT1 is wired to ChipCommon GPIO 14. Configured as below it is active
high and stays high until the interrupt is released. GPIO 14 reads low at
rest.

Mounting: with the unit standing upright, +X points up, so X reads about
+1000 mg at rest. The board sits at 45° in the case, so Y and Z are at
45° to the case's faces (HARDWARE.md has the full map).

## Required behaviour

### Match

Attach only when the device tree names the chip and WHO_AM_I reads 0x3f.
One device tree can then serve both boards: on the AirPort Extreme
nothing answers at 0x1d and the driver does not attach.

### Attach

1. Read INFO1 and report it.
2. Write CTRL1 = 0 and CTRL2 = 0 (both state machines off), then read
   OUTS of both, dropping anything latched.
3. Write, in this order:

   | Register | Value | Meaning |
   |---|---|---|
   | CTRL4 | 0x7f | 400 Hz, BDU, X, Y and Z on |
   | CTRL5 | 0x00 | 800 Hz filter, ±2 g |
   | CTRL6 | 0x10 | auto-increment |
   | CTRL3 | 0x40 | INT1 active high, latched, not yet enabled |
   | SM1 TIM1 | 0x28, 0x00 | 40 samples = 100 ms |
   | SM1 THRS2 | 0x18 | 24 steps = 375 mg |
   | SM1 MASK_B, MASK_A | 0xa8, 0xa8 | +X, +Y, +Z |
   | SM1 SETT | 0x03 | R_TAM, SITR |
   | SM2 THRS1 | 0x55 | 85 steps = 1.33 g |
   | SM2 MASK_B, MASK_A | 0xfc, 0xfc | all six directions |
   | SM2 SETT | 0x01 | SITR |

4. Load the programs, filling the steps not listed with 0:

   | State machine | Steps | Meaning |
   |---|---|---|
   | 1, free fall | 0x0a, 0x61, 0x11 | wait until every axis is at or below THRS2; stay there for TIM1 (back to the start if any axis goes above THRS2); interrupt |
   | 2, motion | 0x05, 0x11 | wait until any axis is above THRS1; interrupt |

   A step's high nibble is the reset condition and its low nibble the
   condition to move on: 0x0 NOP, 0x1 TI1 (timer 1 ran out), 0x5 GNTH1
   (any axis above THRS1), 0x6 GNTH2 (any axis above THRS2), 0xa LLTH2
   (every axis at or below THRS2). 0x11 is CONT: raise the interrupt and
   start again.

5. Write CTRL1 = 0x01 and CTRL2 = 0x01: both on, both to INT1.
6. Read CTRL5 and take the sensitivity from its full-scale field.
7. Offer four sensors: X, Y and Z in milli-g, and the temperature.
8. If the device tree gives an interrupt: set up the handler, then set
   INT1 enable in CTRL3 (0x48), then handle INT1 once at once, to collect
   anything latched before the handler was in place.

State machine 1's settings are AN3393's free-fall example as published.
AN3393's motion example leaves state machine 2's masks and SETT at their
defaults; they are set here, because without SITR, CONT raises no
interrupt.

### Reading

- An axis: read its two bytes in one transfer (register 0x28 + 2 × axis,
  auto-increment). With BDU set, the chip holds that axis's registers
  between the two bytes, so both come from the same sample. mg = value ×
  sensitivity in µg / 1000, rounded toward zero.
- The temperature: read OUT_T. °C = 25 + OUT_T (signed).

If a read fails, report that sensor as invalid, not as 0.

### INT1

On a rising edge of INT1:

1. Outside interrupt context, read STAT.
2. If INT_SM1 is set: read state machine 1's OUTS (this releases its
   interrupt). Count a free fall.
3. If INT_SM2 is set: read state machine 2's OUTS, count a motion event,
   then pause state machine 2 (CTRL2 = 0) and read its OUTS again, to
   drop an interrupt latched in between. Resume it (CTRL2 = 0x01) 1 s
   later, unless motion came again in the meantime.
4. An edge with neither bit set, and not caused by the attach-time check
   or the resume, counts as "other interrupt".
5. Log a line naming the event and both OUTS values, at most once a
   second.

The pause exists because, while something shakes the unit, the motion
program would fire on nearly every sample (400 a second). Free fall has
no pause: it fires every 100 ms while it lasts.

## Timing and ordering

- Output rate 400 Hz: a new sample every 2.5 ms; the free-fall timer
  counts these.
- Motion hold-off: 1 s. Log rate: at most one line a second.
- Every access holds the I2C bus for its whole sequence: one axis's two
  bytes, the whole attach configuration, one interrupt's reads and
  writes.
- The interrupt itself does no I2C: the bus can't be used from interrupt
  context. It queues the work and returns. Several edges before the work
  runs need only one pass.
- BDU must be on. Without it an axis's two bytes can come from
  consecutive samples; when the high byte differs between them the
  reading is off by up to 256 steps (15 mg). At rest the high byte
  changed between reads 8 to 23% of the time, depending on the noise.
- Measurements, X axis at rest, 2026-12-17: with noise of 35 steps
  (2.1 mg), 3000 reads each, 6 reads with BDU off stood more than 128
  steps out from both neighbours and none with BDU on. Repeated with
  noise of 57 steps (cause not checked), 7500 reads each in alternating
  blocks: no outliers either way, as the effect is then inside the
  noise. So the case for BDU rests on the data sheet; the measurements
  agree but do not prove it. Reading only X with BDU on, X kept
  updating: the hold ends when the high byte is read.

## Errors and recovery

| Failure | Result |
|---|---|
| WHO_AM_I read fails or is not 0x3f | no attach |
| Configuration write fails at attach | error logged, no sensors offered |
| Axis or temperature read fails | that sensor invalid until the next good read |
| No interrupt, or it can't be set up | sensors work; no events |
| I2C failure in the interrupt work | that event is lost, and INT1 may stay high: no new edge comes until something reads OUTS (see Known limits) |

## External interface

Device tree, under the I2C controller's node:

```dts
accelerometer@1d {
	compatible = "st,lis3dsh-accel";	/* "st,lis3dsh" also matches */
	reg = <0x1d>;
	/* optional: INT1, active high, latched */
	interrupts-extended = <&chipcommon 14 IRQ_TYPE_EDGE_RISING>;
};
```

The driver attaches only through the compatible string; it does not
probe other addresses.

What the user sees, in NetBSD:

```
lis3dsh0 at iic0 addr 0x1d: LIS3DSH accelerometer (INFO1 0x21)
lis3dsh0: free fall and motion on INT1, chipcommon gpio 14
```

Four `envstat` sensors: X-axis, Y-axis, Z-axis (plain integers in
milli-g; envsys has no unit for acceleration) and temperature. Event
counters in `vmstat -ev`: "free fall", "motion", "other interrupt".
Events log, for example, `lis3dsh0: motion (OUTS1 0x00, OUTS2 0x80)`.

## Conformance tests

Setup: a Time Capsule running the kernel, standing upright and still; a
raw I2C tool as for the controller's tests; `envstat` and `vmstat`. The
interrupt tests change one threshold for a moment so a program fires on
the 1 g the unit always feels: no need to move it. Each threshold is put
back to its value above.

| # | Steps | Expected |
|---|---|---|
| 1 | Boot | attach line with INFO1 0x21; INT1 line |
| 2 | Read WHO_AM_I, INFO1 | 0x3f, 0x21 |
| 3 | Read CTRL4, CTRL5, CTRL6, CTRL3, CTRL1, CTRL2 | 0x7f 0x00 0x10 0x48 0x01 0x01 |
| 4 | Read both state machine blocks | programs, TIM1, thresholds, masks and SETT as in Attach |
| 5 | Read X, Y, Z through the framework | √(X² + Y² + Z²) between 900 and 1100 mg |
| 6 | Per axis: framework reading, the registers, the framework again | register value × 0.06 lies between the two readings ±30 mg |
| 7 | Temperature: framework reading, OUT_T, the framework again | 0 to 85 °C; 25 + OUT_T between the two readings ±3 °C |
| 8 | Write SM2 THRS1 = 0x01; read CTRL2 until 0; write THRS1 = 0x55; wait 2 s | CTRL2 reads 0 (paused); then 0x01 again; motion counted once to three times; logged |
| 9 | Write SM1 THRS2 = 0x7f; wait 1 s; write THRS2 = 0x18; wait 1 s | free fall counted 5 to 25 times (every 100 ms); 1 to 3 log lines |
| 10 | AirPort Extreme: boot | no lis3dsh attach line |
| 11 | After 8 and 9 | "other interrupt" unchanged; CTRL1 and CTRL2 = 0x01 |

The ±3 °C in test 7 is measured, not from ST: OUT_T stayed at one value
for a dozen reads and then moved 3 °C at once.

Example: `tools/lis3dsh_conformance.sh` in the development notes
repository (tests 1-9 and 11 on a Time Capsule, test 10 on an Extreme).
Tests 1-9 and 11 passed on the Time Capsule on 2026-12-17, three runs,
both before and after BDU was turned on.
Test 10 was not run that day (the Extreme was offline); earlier kernels
with this driver did not attach on the Extreme.

## Sources and confidence

| Fact | Source | Licence | Public |
|---|---|---|---|
| Register map, bits, sensitivity, OUT_T format | ST LIS3DSH data sheet, DocID 022405 | vendor document | yes |
| State machine registers, operation codes, SITR, the free-fall and motion programs | ST AN3393, DocID 018750, sections 4, 6 and 9 | vendor document | yes |
| Address 0x1d, IDs, mounting and orientation | register reads and tilt tests on the Time Capsule (HARDWARE.md) | measurement | yes |
| INT1 on GPIO 14, rising edge; stock CTRL3 = 0x48 | ChipCommon GPIO registers and chip registers read under the stock firmware (HARDWARE.md) | measurement | yes |
| Both programs fire as specified; hold-off and log rate | conformance tests 8 and 9 | measurement | yes |
| OUT_T moves in steps of up to 3 °C | measured 2026-12-17 | measurement | yes |
| BDU keeps an axis's two bytes from one sample | ST data sheet, CTRL_REG4 | vendor document | yes |
| Torn reads seen with BDU off, none with it on (one run); the hold ends with the high byte | measured 2026-12-17 (Timing) | measurement | yes |

Linux has a driver for the same family (`st_accel`) that was not used.

## Known limits and open questions

- Only ±2 g; other full scales would need the sensitivity table, which
  is there, and the thresholds rescaled.
- The free-fall program checks only the positive directions, as AN3393
  publishes it.
- OUT_T is not calibrated: it read about a degree below the temperature
  sensor's internal diode in the two comparisons made.
- If the interrupt work fails to read OUTS, INT1 stays high, the edge
  interrupt never fires again, and events stop until a later pass reads
  OUTS (a motion resume does, but only after motion). A periodic check of
  STAT, or a level-triggered interrupt, would close this. Not seen in
  the tests.
- Nothing acts on the events yet. Parking the disk's heads belongs with
  the disk feature.

## Example implementation

NetBSD: `sys/dev/i2c/lis3dsh.c`, device `lis3dsh`, `attach lis3dsh at
iic` in `files.i2c`.

- `lis3dsh_match()`: compatible string plus WHO_AM_I.
- `lis3dsh_attach()`, `lis3dsh_configure()`, `lis3dsh_load_prog()`:
  attach.
- `lis3dsh_refresh()`: the envsys reading hook.
- `lis3dsh_intr()` queues `lis3dsh_work()` on a workqueue; a callout,
  `lis3dsh_holdoff_done()`, ends the motion pause.
- The interrupt code is under `#ifdef FDT` and used only when the device
  came from the device tree; the event counters exist either way.
- Choices left free: the workqueue, logging rate, and the 1 s hold-off.
