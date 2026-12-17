# I2C controller

## Purpose and scope

The SoC's I2C controller is the board's only path to its real-time clock,
temperature sensor and, on the Time Capsule, the accelerometer. This page
specifies a polled master driver for it, including recovery when a device
is left holding the bus.

Left out: the controller's slave mode, its interrupts, SMBus packet error
checking (PEC), clock rates other than 100 and 400 kHz, 10-bit addresses,
writes longer than the TX FIFO, and the quick command with the read bit
(see Required behaviour for why).

## Hardware interface

The BCM53018 has one iProc I2C (SMBus) controller. The board's devices are
on it:

| Address | Device | Time Capsule (J28) | AirPort Extreme (J28E) |
|---|---|---|---|
| 0x1d | ST LIS3DSH accelerometer | fitted | not fitted |
| 0x68 | DS1307 real-time clock | fitted | fitted |
| 0x7c | SMSC EMC1414 temperature sensor | fitted | fitted |

Nothing else answers on either board. The controller's registers are at
physical address 0x18009000, 0x50 bytes. All registers are 32 bits wide.
Only the registers and fields below are used. Bits not listed are left as
they are (read-modify-write) or written as 0 where a whole register is
written.

| Offset | Register | Field | Bits | Use |
|---|---|---|---|---|
| 0x00 | CFG | RST | 31 | 1 = controller held in reset |
| | | SMBEN | 30 | 1 = controller enabled |
| | | BITBANGEN | 29 | 1 = SCL and SDA follow BITBANGCTL |
| 0x04 | TIMGCFG | MODE400 | 31 | 0 = 100 kHz, 1 = 400 kHz (nominal; see Timing) |
| 0x0c | MSTRFIFOCTL | MSTRRXFIFOFLSH | 31 | write 1: empty the master RX FIFO |
| | | MSTRTXFIFOFLSH | 30 | write 1: empty the master TX FIFO |
| 0x14 | BITBANGCTL | SMBCLKIN | 31 | SCL level, read |
| | | SMBCLKOUTEN | 30 | 0 = drive SCL low, 1 = release it |
| | | SMBDATAIN | 29 | SDA level, read |
| | | SMBDATAOUTEN | 28 | 0 = drive SDA low, 1 = release it |
| 0x30 | MSTRCMD | MSTRSTARTBUSYCMD | 31 | write 1: start; reads 1 until done |
| | | MSTRSTS | 27:25 | how the last transaction ended, below |
| | | MSTRSMBUSPROTO | 12:9 | protocol number, below |
| | | MSTRRDBYTECNT | 7:0 | number of bytes to read |
| 0x38 | EVTEN | (all) | 31:0 | event (interrupt) enables; written 0 |
| 0x3c | EVTSTS | (all) | 31:0 | event status, write 1 to clear |
| 0x40 | MSTRDATAWR | MSTRWRSTS | 31 | 1 = this is the transaction's last byte |
| | | data | 7:0 | one byte into the TX FIFO |
| 0x44 | MSTRDATARD | MSTRRDSTS | 31:30 | 0 = the RX FIFO was empty, no byte |
| | | data | 7:0 | one byte out of the RX FIFO |

SMBCLKIN and SMBDATAIN show the line levels whether or not BITBANGEN is
set. With nothing driving the bus, BITBANGCTL reads 0xd0000000 in normal
mode.

MSTRSTS values:

| Value | Meaning |
|---|---|
| 0 | success |
| 1 | lost arbitration |
| 2 | NACK on the first byte (the address) |
| 3 | NACK on a later byte |
| 4 | SMBus timeout exceeded: the controller gave up on its own |
| 5 | TX FIFO underrun (TF-A: transmit TLOW MEXT exceeded) |
| 6 | RX FIFO full (TF-A: receive TLOW MEXT exceeded) |
| 7 | not defined |

Protocol numbers used: 0 = quick command, 7 = block write, 8 = block read,
10 = block write-block read process call. The controller defines 1 to 6
and 9 as well (send byte, receive byte, write byte, read byte, write word,
read word, process call); this implementation does not use them.

Both FIFOs hold 64 entries. An address byte takes one TX FIFO entry. When
the RX FIFO is full the controller holds the transfer until software reads
from it: a 64-byte read that is only read out after the transfer never
finishes.

## Required behaviour

### Initialisation

1. Read CFG, set RST and clear SMBEN, write it back.
2. Wait at least 100 µs.
3. Clear RST, write CFG.
4. Write MSTRRXFIFOFLSH and MSTRTXFIFOFLSH to MSTRFIFOCTL.
5. Set SMBEN in CFG.
6. Wait at least 50 µs.
7. Set or clear MODE400 in TIMGCFG for the bus speed. Keep the other bits.
8. Write 0 to EVTEN. Read EVTSTS and write the value back to clear it.

The speed comes from the device tree, below. Any value of 400000 or more
selects 400 kHz; anything else, or no value, selects 100 kHz.

### One transaction

The address byte is the 7-bit address shifted left by one, with bit 0 = 1
for a read and 0 for a write. "Mark" means setting MSTRWRSTS in the same
write to MSTRDATAWR.

1. If MSTRSTARTBUSYCMD reads 1, wait for it to clear (see Timing). If it
   does not, recover (below) and check again; still busy: fail with
   "busy".
2. Flush both FIFOs (MSTRFIFOCTL, as in initialisation step 4).
3. Fill the TX FIFO and choose the protocol from the operation:

   | Operation | TX FIFO contents | Protocol | MSTRRDBYTECNT |
   |---|---|---|---|
   | write N > 0 bytes | address(W), N bytes, last one marked | 7 | 0 |
   | write 0 bytes (quick) | address(W) | 0 | 0 |
   | write C > 0 bytes, then read N > 0 bytes with a repeated start | address(W), C bytes, address(R) marked | 10 | N |
   | read N > 0 bytes | address(R) | 8 | N |

   The controller sends the TX FIFO as it is. Protocol 7 adds no byte count
   and protocol 10 none either: the bytes on the bus are the address bytes
   and data written to the FIFO, in order. A caller that wants an SMBus block
   transfer puts the count byte in the data itself.
4. Write the protocol, MSTRRDBYTECNT and MSTRSTARTBUSYCMD = 1 to MSTRCMD in
   one write.
5. Until MSTRSTARTBUSYCMD reads 0: read MSTRDATARD repeatedly while it
   gives bytes (MSTRRDSTS not 0) and more are expected, keeping them in
   order. This makes room in the RX FIFO so the transfer can go on.
6. Read MSTRSTS from the last MSTRCMD value, and drain the RX FIFO once
   more.
7. On MSTRSTS 0, a read must have produced exactly N bytes; otherwise
   fail with "I/O error".

Limits:

| Operation | Limit | Why |
|---|---|---|
| write | 63 bytes | address + 63 fill the 64-entry TX FIFO, which is not refilled |
| write then read | 62 bytes written, 255 read | two address bytes in the TX FIFO; MSTRRDBYTECNT is 8 bits |
| read | 255 bytes | MSTRRDBYTECNT is 8 bits |

A request over a limit fails with "invalid argument" before anything is put
on the bus. An address above 0x7f, or an operation that does not end with
a stop condition, fails with "not supported" (every transaction here ends
with one).

**No quick command with the read bit.** It fails with "not supported" and
nothing goes on the bus. A device that acknowledges a read address starts
sending its first data byte at once. If that byte's first bit is 0, the
device holds SDA low and the controller cannot send its stop condition.
Measured with the DS1307 (register pointer on the minutes): the
controller ends the command with MSTRSTS 4, and SDA stays low. Recovery
(below) frees the bus again, but refusing the command keeps the bus
undisturbed. Use a one-byte read where a device must be probed with a read.

### Recovery

Used when MSTRSTARTBUSYCMD does not clear, on MSTRSTS 7, and after any
failed transaction that leaves SDA low (SMBDATAIN = 0).

1. If SDA is low, clear the bus:
   1. Write BITBANGCTL = SMBCLKOUTEN | SMBDATAOUTEN (both released), then
      set BITBANGEN in CFG.
   2. Nine times: drive SCL low (BITBANGCTL = SMBDATAOUTEN), wait half a
      period, release it (both bits), wait half a period. Send all nine
      even if SDA reads high earlier.
   3. With SCL high: drive SDA low (BITBANGCTL = SMBCLKOUTEN), wait half a
      period (a start), release SDA, wait half a period (a stop).
   4. Clear BITBANGEN.
2. Initialise the controller (above).

Why all nine pulses: a device stopped in the middle of sending a byte
drives SDA for each 0 bit and ignores start and stop conditions while it
sends. SDA reading high may only be a 1 bit of the same byte. Nine pulses
with SDA released take it through the rest of the byte and the
acknowledge slot, where it reads "no acknowledge" and stops sending.
Stopping at the first high SDA left the DS1307 sending: it seized the bus
again on each of the next transfers until its byte ran out.

Why the bus clear comes first: initialising while a device holds SDA does
not clear the hung command. It resumes when the controller is enabled and
hangs again. Once SDA is free, initialising clears it (MSTRCMD reads 0).

## Timing and ordering

- Reset pulse: at least 100 µs (initialisation step 2).
- After enabling: at least 50 µs before the first transaction (step 6).
- Transaction timeout: the implementation polls MSTRSTARTBUSYCMD up to
  100,000 times with 1 µs between reads, which is at least 100 ms. The
  longest legal transaction, 255 bytes plus addresses at 100 kHz, takes
  about 23 ms without clock stretching (20.3 ms measured).
- The real clock is faster than the nominal one. Timing 64- and 255-byte
  reads (9 clocks a byte) gives about 116 kHz in 100 kHz mode and about
  500 kHz in 400 kHz mode, on the Time Capsule on 2026-12-17. The unit's
  own clock agreed with an outside one to within 1%. TIMGCFG has no
  divider: besides MODE400 it holds only slave-stretch and idle-time
  fields (0x99003200 read back in 400 kHz mode), so the rate cannot be
  trimmed in this block.
- Bus clear: half a period of 5 µs (100 kHz), so about 100 µs in all.
- One transaction at a time, recovery included. The driver does no locking
  of its own: the caller holds the bus (in NetBSD, `iic_acquire_bus`).
  Recovery must run with the bus held: poking the controller from outside
  while the kernel's own drivers use the bus made it hang again in the
  tests.

## Errors and recovery

| Detected by | Result | Then |
|---|---|---|
| MSTRSTS 1 | "try again" | recover if SDA is low, else flush both FIFOs |
| MSTRSTS 2 or 3 | "no device" | same |
| MSTRSTS 4, 5 or 6 | "timed out" | same |
| MSTRSTS 7 | "I/O error" | recover |
| MSTRSTARTBUSYCMD still 1 after the timeout | "timed out" | recover |
| busy before starting, and still busy after recovering | "busy" | none |
| fewer bytes read than asked, MSTRSTS 0 | "I/O error" | flush both FIFOs |

After every one of these the next transaction must work.

## External interface

Device tree: the SoC's node, from Linux's `bcm5301x.dtsi`, used unchanged:

```dts
i2c0: i2c@18009000 {
	compatible = "brcm,iproc-i2c";
	reg = <0x18009000 0x50>;
	interrupts = <GIC_SPI 89 IRQ_TYPE_LEVEL_HIGH>;
	#address-cells = <1>;
	#size-cells = <0>;
	clock-frequency = <100000>;
	status = "disabled";
};
```

The board file sets `status = "okay"` and lists the devices as child nodes.
`interrupts` is ignored: the driver polls. `clock-frequency` selects the
speed as described in Initialisation.

What the user sees: one attach line naming the speed, then the bus's
devices attaching below it. In NetBSD:

```
iproci2c0 at simplebus0: iProc I2C, 100000 Hz, polled
iic0 at iproci2c0: I2C bus
```

## Conformance tests

Setup: a unit running the kernel, reachable over SSH, and a tool that issues
one raw transfer at a time (NetBSD: the `I2C_IOCTL_EXEC` ioctl on
`/dev/iic0`). The writes go only to the DS1307's battery-backed RAM,
registers 0x08 to 0x3f, saved first and restored at the end. Tests of
limits and NACKs use address 0x50, where nothing answers on either board:
a limit not enforced shows up as "no device", never as a write.

| # | Steps | Expected |
|---|---|---|
| 1 | Boot | controller attaches at the device tree's speed; RTC, temperature sensor and (Time Capsule) accelerometer attach |
| 2 | Read 1 byte after command 0xfd, 0xfe, 0xff from 0x7c | 0x25, 0x5d, 0x04 |
| 3 | Time Capsule: read 1 byte after command 0x0f from 0x1d | 0x3f |
| 4 | Read 8 bytes after command 0x00 from 0x68; read registers 3-6 one at a time | bytes 3-6 equal |
| 5 | Write 56 pattern bytes after command 0x08 to 0x68, read 56 back; twice, different patterns | equal both times |
| 6 | Write command 0x08 alone to 0x68, then read 1, 8 and 56 bytes with no command (resetting the pointer each time) | the RAM's bytes |
| 7 | Read 64, 128 and 255 bytes after command 0x00 from 0x68 | every byte at position i with i mod 64 ≥ 8 equals RAM byte i mod 64 − 8 (the DS1307's 64 registers repeat) |
| 8 | Quick write to 0x68 | success |
| 9 | Quick read to 0x68, then read 0x7c register 0xfe | "not supported", then 0x5d: the bus was not touched |
| 10 | Quick write, write, and read-after-command to 0x50 | "no device" each; a read of 0x7c works afterwards |
| 11 | To 0x50: write 63 bytes; write 64; read 255; read 256; read 255 after a command; read 256 after a command | "no device", "invalid argument", "no device", "invalid argument", "no device", "invalid argument" |
| 12 | 500 back-to-back 1-byte reads of 0x7c register 0xfe | all 0x5d |
| 14 | Time 50 reads each of 64 and 255 bytes after command 0x08 from 0x68 | (t255 − t64) / (191 × 9) gives one clock period; about 8.7 µs (100 kHz mode) or 2.0 µs (400 kHz mode) |
| 13 | Recovery, with a test build that allows the quick read: set the DS1307 pointer to 0x01 (minutes, top bit always 0), quick read 0x68; then read 0x7c and 0x68. Eight rounds. Control: the same with the pointer on a RAM byte of 0xff | each quick read "timed out"; every following read works; the control quick read succeeds |

Examples, in the development notes repository: `tools/i2c_conformance.sh`
(tests 1-12) and `tools/i2c_recovery_test.sh` (test 13), with `iictest`
as the raw-transfer tool (`iictest -t COUNT` for test 14). All passed on
the Time Capsule on 2026-12-17, at 100 kHz and with a test device tree
at 400 kHz (`SPEED=400000` for the script). At 400 kHz a further 1000
rounds of a 56-byte RAM read and the two ID reads all matched.

## Sources and confidence

| Fact | Source | Licence | Public |
|---|---|---|---|
| Register offsets and fields, MSTRSTS codes, protocol numbers, bit-bang register | Broadcom's iProc I2C driver in Trusted Firmware-A: `include/drivers/brcm/i2c/i2c_regs.h`, `drivers/brcm/i2c/i2c.c`, commit 1b491eead580 | BSD-3-Clause | yes |
| Initialisation order, 100 µs reset, 50 µs after enable, polling timeout | the same TF-A driver, `iproc_i2c_init()`, `BUS_BUSY_COUNT` | BSD-3-Clause | yes |
| FIFO size 64; MSTRRDSTS 0 = empty; RX FIFO drained during the transfer; MSTRSTS 5 and 6 as underrun and RX FIFO full | Linux `i2c-bcm-iproc.c`, read as documentation only; nothing copied | GPL-2.0 (documentation use) | yes |
| A full RX FIFO stalls the transfer; draining fixes it | measured: 64-byte read times out when read only afterwards, 64-255 work when drained (test 7) | measurement | yes |
| Protocol 7 sends the FIFO with no count added | TF-A writes the count byte into the FIFO itself for block write; confirmed by test 5 | BSD-3-Clause; measurement | yes |
| TX FIFO layout for protocol 10 | measured: tests 2-5 and 7 | measurement | yes |
| Protocol 8 reads MSTRRDBYTECNT bytes, with no count byte from the device | measured: test 6 | measurement | yes |
| BITBANGCTL polarity (output enable 0 drives the line low) and levels readable in normal mode | measured 2026-12-16 | measurement | yes |
| Bus clear: nine clock pulses, then a stop | NXP UM10204, I2C-bus specification, "bus clear" | vendor document | yes |
| Quick read hangs the bus; bus clear before initialising; abort bit no help | measured 2026-12-16/17, test 13 | measurement | yes |
| Base address 0x18009000, size 0x50 | Linux `bcm5301x.dtsi` (used unchanged as an interface) and NetBSD `bcm53xx_reg.h` | GPL-2.0 / BSD | yes |
| TIMGCFG fields besides MODE400 (random and periodic slave stretch, idle time) | TF-A `i2c_regs.h` | BSD-3-Clause | yes |
| Real clock rate about 116 and 500 kHz | measured 2026-12-17, test 14 | measurement | yes |
| Bus contents | bus scans of both boards, HARDWARE.md | measurement | yes |

TF-A and Linux name MSTRSTS 5 and 6 differently. Both are treated as
"timed out", so the difference does not change behaviour.

## Known limits and open questions

- Both boards' device trees select 100 kHz. 400 kHz passes every test,
  but it should stay off: the DS1307 is a 100 kHz part, and 400 kHz mode
  really runs at about 500 kHz, past the 400 kHz limit of the EMC1414
  and LIS3DSH as well.
- Even 100 kHz mode runs at about 116 kHz, a little past the DS1307's
  and the standard-mode limit. Every device works at that rate. Slowing
  it would need the block's input clock changed, which is outside this
  driver; the source of that clock is not known.
- The TX FIFO is measured only to 58 entries; 64 rests on Linux's
  documentation. A longer test needs a device with more than 56 writable
  bytes in a row that can be safely overwritten; none on these boards has
  that.
- Writes longer than 63 bytes would need the TX FIFO refilled during the
  transfer (Linux does it on the TX-underrun event, EVTSTS bit 27).
  Nothing on these boards needs that.
- MSTRCMD bit 30, named "abort" in TF-A, did not end a hung command: the
  busy bit stayed set for over 100 ms, even with the bus free. Recovery
  does not use it.
- MSTRSTS 7 is not defined in any public source; it is treated as an
  unknown failure.

## Example implementation

NetBSD: `sys/arch/arm/broadcom/iproc_i2c.c`, device `iproci2c`, attached
from the device tree (`files.iproc`, included from `files.generic`).

- `iproci2c_init()`: initialisation.
- `iproci2c_recover()` and `iproci2c_bus_clear()`: recovery.
- `iproci2c_exec()`: one transaction, the `i2c_controller` `ic_exec` hook,
  with `iproci2c_drain()` emptying the RX FIFO while it polls. NetBSD's
  `i2c_exec()` passes a command buffer and a data buffer; for a write the
  driver sends them back to back, for a read the command bytes become the
  write half of protocol 10.
- Errors map to errno: "try again" = `EAGAIN`, "no device" = `ENXIO`,
  "timed out" = `ETIMEDOUT`, "invalid argument" = `EINVAL`, "busy" =
  `EBUSY`, "I/O error" = `EIO`, and `ENOTSUP` for a quick read, an
  operation without a stop, or an address above 0x7f.
- Choices the specification leaves free: polling instead of interrupts,
  the 5 µs bus-clear half period, and the polling timeout.
