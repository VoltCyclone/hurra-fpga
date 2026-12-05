# hurra-cynthion

hurra-cynthion is gateware for a [Cynthion](https://greatscottgadgets.com/cynthion/) r1.4
that sits between a USB HID device and a PC. The Cynthion enumerates the device on its
TARGET-A port and presents a clone of it to the PC on AUX, with the device's own VID/PID and
descriptors, at the same link speed. Reports pass through as they arrive. The PC's HID class
requests and interrupt-OUT reports, such as rumble or keyboard LEDs, reach the real device.
An optional NXP FRDM-MCXN947 on PMOD-A can add motion and clicks to a mouse's reports or set
a gamepad's sticks, driven by the `km.*` and `pad.*` serial commands that KMBox and MAKCU host
tooling already sends.

## Hardware

You need a Cynthion r1.4 and a USB HID device that runs at Full or High Speed (check it
against [Supported devices](#supported-devices)). AUX goes to the PC and CONTROL to a build
machine. The board and the device on TARGET-A both draw power from CONTROL. Injection adds an
NXP FRDM-MCXN947 and some jumper wires.

```
HID device ──> TARGET-A  [ Cynthion r1.4 ]  AUX ──> PC
                            CONTROL ──> build machine (power and apollo)
                            PMOD-A  ──> FRDM-MCXN947 (optional)
                                          J11 ──> host running KMBox/MAKCU tooling
```

### Wiring

The FPGA is the SPI master and runs SPI mode 0 at 15 MHz. It clocks one 32-byte slot every
125 µs. PMOD-A numbers are physical connector pins. J5 and J6 are the two rows of the MCXN947
board's mikroBUS socket.

| Signal | Driven by | Cynthion PMOD-A | FRDM-MCXN947 |
|---|---|---|---|
| `sck` | FPGA | 1 | J6 pin 4 (P3_21) |
| `mosi` | FPGA | 2 | J6 pin 6 (P3_20) |
| `miso` | MCU | 3 | J6 pin 5 (P3_22) |
| `cs_n` | FPGA | 4 | J6 pin 3 (P3_23) |
| `mcu_ready` | MCU | 7 | J5 pin 2 (P5_7) |
| `usb_sync` | FPGA | 8 | J3 pin 3 (P1_22) |
| GND | | 5 or 11 | J6 pin 8 |

Join the grounds and keep the two 3.3 V rails apart. PMOD-A pins 9 and 10 are unused, and the
current firmware does not read `usb_sync`. The FPGA pulls its inputs down, so an unplugged MCU
reads as absent.

## Build

```sh
python3 -m venv .venv && . .venv/bin/activate
python3 -m pip install -e .
yosys -V && which yosys nextpnr-ecp5 ecppack
LUNA_PLATFORM=cynthion.gateware.platform:CynthionPlatformRev1D4 make build
```

The install needs Python 3.11 or newer and brings the pinned dependencies, including the
`apollo` CLI. Bitstream builds also need `yosys`, `nextpnr-ecp5` and `ecppack` from a single
OSS CAD Suite release, with yosys 0.60 or newer; the build refuses an older yosys, which rarely
closes timing on this design. The tested release is oss-cad-suite 2026-09-01 (yosys 0.68). The
third line shows what the build will find; if `YOSYS` is set, the build uses that binary instead
of the one on `PATH`. The Makefile stops if `LUNA_PLATFORM` is unset. The bitstream lands in
`build/hurra-cynthion.bit`, and it exists only if timing passed.

## Flash

```sh
apollo configure build/hurra-cynthion.bit       # SRAM; lost on reset or power cycle
apollo flash-program build/hurra-cynthion.bit   # configuration flash
apollo reconfigure                              # load from flash now
```

Use `configure` to try a build and the other two to keep one. With the bitstream in flash the
board relays from power-up, and CONTROL can go to any USB supply.

## Supported devices

Any HID device with an interrupt-IN endpoint on a HID interface works, within these limits:

| | Limit |
|---|---|
| Speed | High, Full or Low Speed. AUX mirrors TARGET, so a Low Speed device is presented to the PC as a genuine Low Speed device (D- pull-up), never as Full Speed. Low Speed is simulation-tested only; see below. |
| Topology | One device, plugged straight into TARGET-A. A hub fails enumeration. |
| Interfaces | Up to 4. Alternate settings other than 0 are skipped. |
| Interrupt-IN endpoints | Up to 4 on HID interfaces, max packet 64 bytes (8 at Low Speed). Numbers 1..15, each used once. |
| Descriptors | Configuration up to 1024 bytes. Report descriptor up to 2048 bytes per interface. |
| Audio interfaces | Tolerated, as on a DS4. Their endpoints are not relayed. |

A device outside these limits, or one that fails enumeration six times running, lights LED 4.
On the PC's side:

- HID class requests on EP0 reach the device, SET_IDLE and SET_PROTOCOL included. A response
  over 64 bytes is STALLed.
- The first interrupt-OUT endpoint on a HID interface is relayed. Further ones get no handshake.
- When a BIOS puts an interface in boot protocol, reports on that interface pass through
  unmodified. A PC bus reset or SET_CONFIGURATION returns the device to report protocol and
  discards queued reports.
- Vendor requests are STALLed, which keeps the PC away from the device's firmware-update path.

### Low Speed

A device that attaches with D- high is hosted at Low Speed: the USB3343 runs in its Host LS
setting (XcvrSelect 10b, TermSelect 1, both pull-downs), the host uses Low Speed turnaround
and interpacket timing, and it sends the SOF PID alone, which the USB3343 turns into the Low
Speed keep-alive. The clone on AUX then attaches to the PC with the USB3343's Peripheral LS
setting, which switches in the 1.5 kOhm pull-up on D-. LUNA 0.2.3 times Low Speed packets
with its High Speed constants; `luna_compat` replaces that timer.

None of this has run on hardware yet. Before relying on it, check with a real Low Speed mouse
and a protocol analyser that the keep-alive is a bare EOP every millisecond, that the PC
reports the clone as Low Speed (USBView "Low", or 1.5M in `lsusb -t`), and that the device's
turnaround timing holds.

## Injection

The FRDM-MCXN947 firmware compiles a field map from the device's report descriptors and
uploads it to the Cynthion. Commands on its MAKCU-compatible port then become injection
requests. With no MCU
attached no map is ever active and every report passes through unmodified.

### Firmware

Building needs `arm-none-eabi-gcc` and `python3` on `PATH`. Flashing needs NXP LinkServer and
a cable to J17, the board's MCU-Link debug probe.

```sh
make -C firmware/mcxn947 check    # build both core images, then inspect them
make -C firmware/mcxn947 flash    # program both cores through the MCU-Link
make -C firmware/mcxn947 probes   # list the probes LinkServer can see
```

The Makefile looks for `/Applications/LinkServer_24.12.21/LinkServer`; set `LINKSERVER` to use
another. J17 also
carries a diagnostic UART at 115200 8N1. `firmware/ch32h417/` holds firmware for the earlier
controller, a WCH CH32H417, on the same link contract.

### USB ports

The J11 Type-C connector (J17 is the probe) enumerates as `hurra-adapter` (VID:PID 1209:0001)
with two CDC serial ports:

| Interface | Name | Speaks |
|---|---|---|
| 0 | `hurra-adapter km port` | the MAKCU V4 protocol, from power-up |
| 2 | `hurra-adapter console` | the debug console |

Point MAKCU client software at the km port. It needs no setup command: a MAKCU client never
sends one. The debug console is a separate port, so it stays usable while a client is
connected, and nothing it prints can reach the client's byte stream. The baud rate is
virtual on USB. `km.baud()` and the `0xA4`/`0xA5` frames read back and set the rate a
client asked for, and the port ignores it.

### Debug console

The console echoes input and prompts with `hurra> `. `help` lists the commands. `stats`
prints link counters and the `km_*` tallies. `km_last` names the reason for the last `ERR`
on the km port. `kmmode makcu|kmbox|off` switches the km port's protocol. `makcu` is the
default; `kmbox` drops the prompt and echo; `off` ignores the port. `km.*` lines typed here
are not commands.

### MAKCU protocol

The km port follows the official MAKCU V4 API (makcu.com/api, V4.122) in both its text
commands and its `DE AD` binary frames:

| Text | Reply bytes |
|---|---|
| a query, such as `km.left()` | `<result>\r\n>>> ` |
| a setter, such as `km.move(10,0)` | nothing; with `km.echo(1)`, the line and `\r\n>>> ` |
| an error, or a command the hardware lacks | `ERR\r\n>>> ` |
| `km.version()` | `km.MAKCU\r\n>>> `, never echoed |

Echo is off at boot. The `km.` prefix is optional, and a leading `.` also works. Blanks, junk
after the closing `)` (such as the py-lib's `#id` tags), a missing `)` and decimal arguments
are tolerated. Binary frames are `DE AD`, a little-endian u16 length, the opcode, and the
payload. An accepted setter answers nothing, and a refused frame answers `DE AD 01 00 <op> FF`.
A frame may arrive between text lines or in the middle of one.

The MCU uploads the map after the device's first report, so move the mouse or press something
on the pad once after plugging it in, and again after any link drop. Until then, motion and
button commands answer `ERR` (`km_last=notready`). `km.*` on a gamepad answers `ERR`
(`nomouse`), and so does `pad.*` on a mouse (`nopad`).

### Mouse commands

A mouse qualifies when its report descriptor has a Generic Desktop Mouse collection with
relative X and Y in one report, each able to hold ±127. Motion adds to what the mouse reports
and works on a stationary mouse too.

| Command (binary opcode) | Effect |
|---|---|
| `km.move(x,y)`, `km.move_now(x,y)` (`0x18`, `0x67`) | Adds `x`,`y` (-32768..32767), at most 64 per axis per report. A third argument is a minimum step count; later Bezier arguments are ignored. |
| `km.wheel(n)` (`0x19`), `km.pan(n)` | Scrolls `n` notches, one per report. `pan` is this device's addition. |
| `km.left(s)`, `right`, `middle`, `side1`/`ms1`, `side2`/`ms2` (`0x11`..`0x15`) | `1` presses, `0` releases, and `2` releases without a report. The text query answers `0` none, `1` physical, `2` injected, `3` both. The binary GET answers the injected state only. |
| `km.click(b[,count[,hold]])` (`0x61`) | Button 1..5, count 1..255, hold 1..5000 ms, or random 35..75 ms when omitted (`0` in binary). The gap between clicks equals the hold. |
| `km.left_mask(s)`..`side2_mask`, `km.lock_ml(s)`..`lock_ms2` (`0x1A`..`0x1E`, `0x60` targets 0..4) | `1` hides that real button from the PC. The query answers `1` if it is hidden. |
| `km.moveto(x,y)`, `km.getpos()`, `km.screen([w,h])`, `km.silent(x,y)` (`0x62`..`0x65`) | Use a pointer estimate built from every report the PC accepted, clamped to the screen size (default 1920x1080). `screen(w,h)` centres the estimate. `silent` moves there, clicks left, and moves back. |
| `km.moving()` (`0x66`) | Answers `1` while motion is still queued. |
| `km.buttons(mode[,period])` | `1`/`2` streams `km.` + mask byte + `\r\n` when a physical button changes; `3` streams the bare mask byte; `0` stops. |
| `km.stream(mouse[,en])` (`0x52` kind 1, `0x10`) | Binary `DE AD 03 00 53 01 <id> <state>` events for physical button changes. |
| `km.autorelease([ms])` (`0x6E`), `km.heartbeat()` (`0x6F`) | Releases injected buttons after `ms` (0..60000, 0 = off) without a command. |
| `km.echo([0/1])`, `km.baud([rate])` (`0xA4`/`0xA5`), `km.api_version()` (`0x70`, answers 1), `0x02` DEVICE, `0x04` FIRMWARE_VERSION (this firmware's build, 1), `0x56` INJECT_SNAPSHOT | As the MAKCU spec describes. |

The MCU sees the physical mouse only through the FPGA's copy of each forwarded report. That
copy comes after injection and masking, so a physical button is visible only while it is
neither injected nor hidden. The copy is best effort, and a dropped report can shift the
pointer estimate.

The hardware has no motion mask, no keyboard or controller injection, no interpolation, and
no raw-XY receipts. Those commands answer `ERR` in text and `FF` in binary, as the spec says
a device without the capability answers:

- Keyboard: `down`, `up`, `init`, `press`, `string`, `isdown`, `multidown`, `multiup`,
  `multipress`, `mask`, `remap`, `keys` (`0x20`..`0x2B`)
- Controller: `controller*`, `stream(keyboard|controller)` (`0x40`, `0x41`, `0x51`, `0x54`,
  `0x71`..`0x75`)
- Axis locks: `move_mask`, `wheel_mask`, `lock_mx`/`my`/`mw` and their `+`/`-` forms set to
  `1` (`0x16`, `0x17`, `0x60` targets 5..13). Setting one to `0` is accepted, and reading
  one answers `0`.
- `0x1F` INTERPOLATE accepts and reads back only `0`
- `km.device()`, `km.serial()`, `km.info()`, `km.help()`, `km.catch_*`, `km.flick` (`0x68`),
  `km.turbo`, raw XY (`0x69`, `0x6A`, `0x6C`), and CONNECT (`0x09`, payload undocumented)

### Gamepad commands

A pad qualifies when its report descriptor has a Generic Desktop Game Pad or Joystick
collection, or a Multi-axis Controller, with absolute X and Y in one report. Pad commands set
the field to the value given, where mouse commands add to it.

| Command | Effect |
|---|---|
| `pad.lx(v)`, `pad.ly(v)`, `pad.rx(v)`, `pad.ry(v)` | Holds a left or right stick axis at `v`. With no argument, answers the held value. |
| `pad.lt(v)`, `pad.rt(v)` | Holds the left or right trigger at `v`. With no argument, answers as above. |
| `pad.hat(d)` | Holds the hat at `d`, `0`..`7` clockwise from up, or `8` for centred. |
| `pad.btn(n,s)` | Presses (`1`) or releases (`0`) button `n`, 1..32. |
| `pad.release()` | Returns every held axis and the hat to the pad's own values. Buttons keep their state. |
| `pad.hold(ms)` | Releases every held axis and the hat after `ms` milliseconds. A later axis or hat command cancels it. |

`v` runs from -32768 to 32767 and is scaled to the field's logical range. -32768 is the field's
minimum and 32767 its maximum, so 0 centres a stick. Channels map to HID usages as on a DS4:
`lx` X, `ly` Y, `rx` Z, `ry` Rz, `lt` Rx, `rt` Ry. On a report without Rx and Ry, Accelerator
becomes `lt` and Brake becomes `rt`. A channel the pad does not have is dropped.

`pad.*` is this device's own namespace. A real MAKCU answers `ERR` to it, and no MAKCU command
starts with `pad.`. A pad command takes effect on the pad's next report. The MCU accepts it at
once, and a pad that is not reporting shows nothing on the PC until it reports again.

## LEDs

| LED | Signal |
|---:|---|
| 0 | TARGET device attached |
| 1 | enumeration in progress |
| 2 | enumerated |
| 3 | report activity (toggles per report) |
| 4 | host error |
| 5 | AUX clone configured by the PC |

## Diagnostics

`regdebug` reads the debug registers over JTAG through CONTROL. From the repository root:

```sh
alias regdebug='PYTHONPATH=src python3 -m hurra_cynthion.regdebug --no-force-offline --map report-injection'
regdebug dump
regdebug read usb_speed
regdebug watch native_reports polls_issued
regdebug write speed_policy 2
```

Keep both flags. Without `--no-force-offline` regdebug forces the FPGA offline before
connecting, which stops the relay you meant to watch. Without `--map` it decodes against the
`capture` map, which does not match this bitstream.

`speed_policy` is the one writable register, 0 after configuration. Bit 0 forces AUX to Full
Speed. Bit 1 skips the TARGET chirp, so the device runs at Full Speed and AUX follows; writing
2 does that from the next replug. `usb_speed.aux_speed` reads 0 at High Speed, 1 at Full.

For a low report rate, `native_reports` alone cannot tell a poll never issued from one the
device NAKed. Read `polls_issued` and `poll_naks` as deltas against `spi_slots`, which ticks
every 125 µs; polls short of the device's interval point at the host, and NAKs filling the gap
point at a device with nothing to send.

`relay_drops` is the only record of a report the relay discarded. Its `unmatched` field counts
reports for an endpoint the clone does not serve, and `congested` counts reports dropped on a
full endpoint queue. Both should read 0.

## Development

```sh
python3 -m pip install -e '.[dev]'
make lint                      # ruff check and ruff format --check over src and tests
make test                      # pytest; Amaranth simulation, no hardware
make rtlil                     # host core to build/host.il; no FPGA toolchain
make verify                    # lint, test, rtlil, CH32H417 firmware; needs riscv-none-elf-gcc
make -C firmware/mcxn947 test  # MCXN947 host tests; a C compiler and python3 only
make firmware-test             # CH32H417 host tests; a C compiler only
```

The MCU link's wire format lives in `protocol/report_injection_wire.json`. Edit the JSON and run
`tools/generate_report_injection_wire.py` (it needs `ruff` on `PATH`), which rewrites
`src/hurra_cynthion/injection_wire.py` and both firmware `injection_wire.h` headers. Never edit
those by hand; `tests/test_injection_wire.py` fails when they drift.

`make -C firmware/mcxn947 DEMO=1 check` builds the bench image instead of the shipping one. It
drifts a mouse cursor up and left at about 80 counts per second. Twenty seconds after boot it
breaks the SPI link on purpose, runs recovery, breaks it again and leaves the fault monitor to
repair it. Rebuild without `DEMO=1` before flashing a board anyone else will use.

## Layout

| Path | Contents |
|---|---|
| `src/hurra_cynthion/` | Amaranth gateware and the host-side Python tools, `regdebug` among them |
| `tests/` | pytest simulation suite |
| `protocol/` | `report_injection_wire.json`, the wire contract for the MCU link |
| `tools/` | the wire-contract generator and a DS4 descriptor-to-fixture converter |
| `firmware/mcxn947/` | FRDM-MCXN947 controller firmware |
| `firmware/ch32h417/` | firmware for the earlier CH32H417 controller |
| `firmware/mcxn947/include/injection_wire.h` | generated, like its CH32H417 twin and `src/hurra_cynthion/injection_wire.py` |
| `firmware/teensy_hs_mouse/` | a synthetic High Speed mouse used as a bench instrument |
| `docker/` | pinned ECP5 toolchain image for synthesis and seed sweeps; see `docker/README.md` |

## Licence

MIT. See `LICENSE`.
