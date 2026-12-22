# GameCube Broadband Gateway (Raspberry Pi Pico 2, USB network)

Connect the GameCube to a PC over USB. A Raspberry Pi Pico 2 sits in
between: on the console's **Serial Port 1** it acts as the original Broadband
Adapter (DOL-015). On the USB side the PC sees it as a **USB network
adapter**. The console finds a real BBA (EXI ID `0x04020200`), so retail
LAN/online games, Swiss and homebrew need no patches.

```text
PC  <-- USB cable (CDC-NCM) -->  Pico 2  <-- Serial Port 1 (EXI, up to 27 MHz) -->  GameCube
    network adapter              BBA model + PIO bus                                 "Broadband Adapter"
```

The PC decides where the console's frames go: share the PC's internet
connection with it, bridge it onto your LAN, or just watch everything in
Wireshark. No Wi-Fi chip and no Ethernet chip are needed: the PC's own
network adapter does that job.

Free software under the [GNU GPL v3 or later](#licence). An unofficial hobby
project, not affiliated with or endorsed by Nintendo.

> **Use at your own risk.** You connect home-made hardware to your console.
> Wrong wiring can damage the console, the Pico or the PC's USB port. There
> is no warranty.

## Compatibility

### Console software

Every program brings its own BBA driver, and the drivers set up the
adapter's receive memory differently. The Pico accepts the layouts of these
drivers:

| Driver                  | Used by                           | Receive ring                       |
| ----------------------- | --------------------------------- | ---------------------------------- |
| Nintendo SDK (original) | retail games (Mario Kart, PSO, …) | pages 0x01–0x0f                    |
| devkitPro libogc        | older homebrew                    | pages 0x01–0x0f                    |
| libogc2 (since 2023)    | newer homebrew, e.g. gcremote     | pages 0x01–0x10, read in one sweep |
| Swiss                   | network loading, game patches     | its own driver                     |

### Other network adapters

The Pico emulates **only the original Broadband Adapter**. Swiss can also
drive other adapters: the W5500/W6100 (ETH2GC) and ENC28J60 (GCNet) chips.
For those, Swiss patches games so they believe a BBA is present. The Pico
needs none of that: to Swiss and to games it is a real BBA.

- Serial Port 1 holds one device: unplug a real BBA or an ETH2GC adapter
  before you connect the Pico.
- Remove any other network adapter in Serial Port 2 or a memory card slot
  while testing, so you know which one the software uses.
- The Modem Adapter (DOL-012) is not emulated.

## Supported boards

| Board                   | Chip   | Notes                                             |
| ----------------------- | ------ | ------------------------------------------------- |
| Raspberry Pi Pico 2     | RP2350 | default, recommended. Built for the Arm cores     |
| Raspberry Pi Pico 2 W   | RP2350 | works, the radio stays off. No status LED         |
| Raspberry Pi Pico       | RP2040 | builds with `-DPICO_BOARD=pico`, untested         |

A Linux Raspberry Pi (Pi 4, Pi 5, Zero) cannot do this job: its SPI
controller has no usable slave mode at 27 MHz, and Linux cannot guarantee an
answer within a microsecond.

## Wiring

Serial Port 1 is on the underside of the console. The bus is 3.3 V, so no level shifters.

|   SP1 pin | Signal | Pico 2 | Pico pin | Direction       | Notes                          |
| --------: | ------ | ------ | -------: | --------------- | ------------------------------ |
|        10 | CS     | GP4    |        6 | console to Pico |                                |
|         4 | CLK    | GP3    |        5 | console to Pico | up to 27 MHz                   |
|         6 | DO     | GP2    |        4 | console to Pico | MOSI                           |
|         9 | DI     | GP5    |        7 | Pico to console | MISO, 33 or 47 ohm in series   |
|         3 | INT    | GP7    |       10 | Pico to console | open drain, active low         |
|         1 | EXTIN  | -      |        - | -               | tie to GND at the connector    |
| 2, 11, 12 | GND    | GND    |     3, 8 | -               | all of them if you can         |
|      7, 8 | 3.3 V  | -      |        - | -               | not connected, see power below |
|         5 | 12 V   | -      |        - | -               | **never connect**              |

All signals and ground sit on pins 3 to 10 of one header row. Pins are set in
[include/config.h](include/config.h). Any GPIO 0–22 or 26–28 works, but
**CLK must be an odd GPIO**: the firmware counts clock edges with a PWM
slice, and only odd pins are PWM counter inputs.

- Keep the wires a few centimetres long. This is a 27 MHz bus; long jumper
  wires will not work.
- **Power:** the Pico runs from the PC's USB port and shares only ground
  with the console. Leave the console's 3.3 V pins unconnected.
- **Power order:** the Pico must be running before the console is switched
  on. Software reads the Serial Port 1 device ID once at start-up and caches
  it. Plug the Pico into the PC first, then switch the console on.
- DI is shared with other devices, so the PIO drives it only while CS is low.
  The series resistor limits the damage if that ever goes wrong.
- The on-board LED is on while the PC has the network adapter up and
  flickers on traffic.

### PCB

You can use the [SP1ETH PCB layout](https://github.com/silverstee1/SP1ETH/tree/main/pcb)
as a connector for the GameCube's Serial Port 1.

## Build and flash

The easy way is the VS Code extension **Raspberry Pi Pico**: it installs the
SDK, the compiler and the tools.

1. *Import Project* on this folder. Board **Pico 2**, SDK 2.3.1 or later.
   Use the **Arm** toolchain, not RISC-V: the bus timing was worked out for
   the Arm cores. (RISC-V builds, but is not the tested way.)
2. *Compile Project*. The result is `build/gcbba.uf2`.
3. The first time: hold **BOOTSEL** while plugging the Pico into USB, and
   copy `build/gcbba.uf2` onto the drive that appears. After that,
   *Run Project* in VS Code flashes it: picotool restarts the running Pico
   into BOOTSEL through its reset interface, no button needed.

This is a release build, without the serial console. For the console commands
below, use a [diagnostic build](#build-options).

From the command line, with the SDK checked out (submodule `lib/tinyusb` is
needed):

```sh
export PICO_SDK_PATH=/path/to/pico-sdk
cmake -B build -G Ninja
cmake --build build                     # -> build/gcbba.uf2
```

If you switch the board or the toolchain, delete the `build` folder first:
CMake keeps the old choice in its cache.

## Set up the PC

Plugged in, the Pico shows up as two devices on one cable:

- a **serial port** "GameCube BBA console": the console commands below. In a
  release build it is there, but silent. Any baud rate works **except 1200**,
  which restarts the Pico into BOOTSEL (the usual Pico SDK reset trick);
- a **network adapter** "GameCube BBA network", about 12 Mbit/s (USB full
  speed). The console itself sees a 100 Mbit link;
- a small "Reset" interface that picotool uses for flashing (Windows binds
  its WinUSB driver to it by itself).

## First run

With a [diagnostic build](#build-options):

1. Plug the Pico into the PC. `status` should show `USB network   up`.
2. Switch the console on and start something that uses the adapter (Swiss
   shows the detected BBA; a game's LAN mode works too).
3. `bus` shows what happened on the wire, `log` shows the last 64 frames.

| Command   | Shows                                                                 |
| --------- | --------------------------------------------------------------------- |
| `status`  | USB network state, both MAC addresses, frame counters                 |
| `bus`     | frame counts, **late reads**, how early replies were, console's pause |
| `log`     | last EXI frames, decoded (register, value, timing), repeats counted   |
| `setup`   | last writes that set the adapter up, with the time                    |
| `late`    | last late reads, each after the frame before it                       |
| `regs`    | the adapter's main registers                                          |
| `clear`   | reset the bus counters                                                |
| `usb`     | what the PC asked of the USB network adapter (`usb clear` empties it) |
| `reboot`  | restart                                                               |
| `bootsel` | restart into the USB drive for flashing                               |

## Build options

Set in [include/config.h](include/config.h), or on the CMake command line as a
list, for example `-DGCBBA_DEFINES="ENABLE_LED=0;EXI_SYS_CLOCK_KHZ=200000"`.

By default you get a release build, without the console and the bus statistics.
The network adapter, the LED and flashing without the button work as usual. For a
diagnostic build, with both, switch the CMake option `GCBBA_RELEASE` off in a
build folder of its own:

```sh
cmake -B build-diag -G Ninja -DGCBBA_RELEASE=OFF
cmake --build build-diag                # -> build-diag/gcbba.uf2
```

Either build can be flashed over the other with `picotool load -fx <file>`. The
PC keeps the settings of the network adapter.

| Option                | Default                  | Meaning                                         |
| --------------------- | ------------------------ | ----------------------------------------------- |
| `ENABLE_CONSOLE`      | 0 (1 if diagnostic)      | serial console and boot messages                |
| `ENABLE_BUS_STATS`    | same as `ENABLE_CONSOLE` | `bus`, `log`, `setup`, `late`, `regs`, `clear`  |
| `ENABLE_LED`          | 1                        | status LED on GP25                              |
| `EXI_SYS_CLOCK_KHZ`   | 250000                   | CPU and PIO clock                               |
| `EXI_VREG_VOLTAGE`    | `VREG_VOLTAGE_1_20`      | core voltage for that clock                     |
| `EXI_PIO_SYNC_BYPASS` | 0                        | skip the input synchroniser (about 8 ns)        |
| `USB_VID`, `USB_PID`  | `1209`, `0001`           | USB IDs (pid.codes test ID, private use only)   |
| `NET_TX_STALL_MS`     | 200                      | drop console frames if the PC stalls this long  |
| `NET_RX_STALL_MS`     | 100                      | drop PC frames if the console stalls this long  |
| `NET_RX_REUSE_US`     | 1000                     | pause before receive memory is used again       |

- **`ENABLE_BUS_STATS`** notes each frame while it is still running, and the
  other core works the notes off, so it hardly delays the next frame.
- **`EXI_SYS_CLOCK_KHZ`**: 250 MHz is an overclock (the RP2350 is rated for
  150 MHz) that almost every chip handles at 1.20 V. The PIO needs about 4
  cycles to react to a clock edge, so a faster clock leaves more margin at
  27 MHz: about 15 ns at 250 MHz, about 10 ns at 200 MHz. If a board is
  unstable, use 200000 with `VREG_VOLTAGE_1_10`. USB has its own clock and
  is not affected.
- **`USB_VID` / `USB_PID`**: the default is the pid.codes test ID, which is
  meant for private testing. Use an ID of your own before handing out
  devices.

Use a diagnostic build until `bus` shows 0 late reads on your console.

## Layout

```text
lib/bba/              BBA register and packet-memory model (portable C)
src/exi_phy.c         EXI bus: the PIO programs and the bus loop (core 1)
src/net_usb.c         USB network adapter (CDC-NCM), bridged to the model
src/usb_descriptors.c USB device: serial console, network adapter, reset
src/main.c            start-up, clock, LED, console commands
include/config.h      pins, clock, USB IDs, build options
include/tusb_config.h TinyUSB settings
test/test_bba/        host tests for the model
```

The host tests run on a PC with any C compiler:

```sh
gcc -std=c11 -Wall -Wextra -Ilib/bba test/test_bba/test_bba.c lib/bba/bba.c -o test_bba && ./test_bba
```

## Contributing

Contributions are welcome under the same licence, GPL-3.0-or-later. Please do
not submit code, symbols or disassembly taken from Nintendo's SDK or from games.

## Licence

Copyright (C) 2026 The GameCube Broadband Gateway authors

This program is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version.

This program is distributed in the hope that it will be useful, but WITHOUT ANY
WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
PARTICULAR PURPOSE. See the GNU General Public License for more details.

The full text is in [LICENSE](LICENSE). It is also available at
<https://www.gnu.org/licenses/>.

## Credits

Code this project is based on (details and licence texts in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)):

- [Dolphin Emulator](https://github.com/dolphin-emu/dolphin), GPL-2.0-or-later:
  parts of the adapter model in `lib/bba`.
- [libogc](https://github.com/devkitPro/libogc), Zlib: register names and the
  register sequences used in the tests.
- [libogc2](https://github.com/extremscorner/libogc2): its BBA driver's
  receive-ring layout, which the model supports.
- [Raspberry Pi Pico SDK](https://github.com/raspberrypi/pico-sdk),
  BSD-3-Clause: `pico_sdk_import.cmake`.

Hardware reference:

- [SP1ETH](https://github.com/silverstee1/SP1ETH): Serial Port 1 pinout and
  connector PCB.

Nintendo and GameCube are trademarks of Nintendo. They are used here
only to describe compatibility.
