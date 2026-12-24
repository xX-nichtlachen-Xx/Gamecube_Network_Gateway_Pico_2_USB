# Third-party notices

This project as a whole is licensed under GPL-3.0-or-later (see
[LICENSE](LICENSE)). It builds on the following work.

## Dolphin Emulator

- Copyright 2008 Dolphin Emulator Project
- Licence: GPL-2.0-or-later, used here under version 3
- Source: <https://github.com/dolphin-emu/dolphin>, files
  `Source/Core/Core/HW/EXI/EXI_DeviceEthernet.cpp` and `.h`
- Used in: `lib/bba/bba.c` and `lib/bba/bba.h`. The register behaviour, the
  multicast hash, the address filter and the receive logic are based on it.
- Changes (November 2026): rewritten in C, separated from the emulator, split
  into a lock-free bus side and network side, with level-sensitive interrupts.

## libogc

- Source: <https://github.com/devkitPro/libogc>, file `libogc/bba.c`
- Used in: register names in `lib/bba/bba.h`, register sequences in
  `test/test_bba/test_bba.c`. Both are altered and are not the original software.
- Licence (Zlib):

> Copyright fincs, devkitPro
>
> This software is provided 'as-is', without any express or implied warranty.
> In no event will the authors be held liable for any damages arising from the
> use of this software.
>
> Permission is granted to anyone to use this software for any purpose,
> including commercial applications, and to alter it and redistribute it
> freely, subject to the following restrictions:
>
> 1. The origin of this software must not be misrepresented; you must not claim
>    that you wrote the original software. If you use this software in a
>    product, an acknowledgment in the product documentation would be
>    appreciated but is not required.
> 2. Altered source versions must be plainly marked as such, and must not be
>    misrepresented as being the original software.
> 3. This notice may not be removed or altered from any source distribution.

## Raspberry Pi Pico SDK

- Copyright 2020 (c) 2020 Raspberry Pi (Trading) Ltd.
- Licence: BSD-3-Clause, see the comment at the top of the file
- Source: <https://github.com/raspberrypi/pico-sdk>, file
  `external/pico_sdk_import.cmake`
- Used in: `pico_sdk_import.cmake`, an unmodified copy that lets CMake find
  the SDK.

## In the firmware (not part of this repository)

The firmware image (`gcbba.uf2`) is linked with the following libraries.
Their notices below apply to every copy of the firmware. Built and checked
with Pico SDK 2.3.1 and the TinyUSB 0.18.0 it contains.

### Raspberry Pi Pico SDK

- Source: <https://github.com/raspberrypi/pico-sdk>
- Used for: start-up code, clocks, PIO, multicore, USB reset interface,
  stdio over USB.
- Licence (BSD-3-Clause):

> Copyright 2020 (c) 2020 Raspberry Pi (Trading) Ltd.
>
> Redistribution and use in source and binary forms, with or without
> modification, are permitted provided that the following conditions are met:
>
> 1. Redistributions of source code must retain the above copyright notice,
>    this list of conditions and the following disclaimer.
>
> 2. Redistributions in binary form must reproduce the above copyright notice,
>    this list of conditions and the following disclaimer in the documentation
>    and/or other materials provided with the distribution.
>
> 3. Neither the name of the copyright holder nor the names of its contributors
>    may be used to endorse or promote products derived from this software
>    without specific prior written permission.
>
> THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
> AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
> IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
> DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
> FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
> DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
> SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
> CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
> OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
> OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

### TinyUSB

- Source: <https://github.com/hathach/tinyusb>, as shipped in the Pico SDK
  (`lib/tinyusb`)
- Used for: the USB device stack, the serial console (CDC-ACM) and the network
  adapter (CDC-NCM).
- Copyright holders named in the files the firmware uses (`device/usbd.c`,
  `class/cdc/cdc_device.c`, `class/net/ncm_device.c`,
  `portable/raspberrypi/rp2040/`):
  - Copyright (c) 2018-2021 Ha Thach (tinyusb.org)
  - Copyright (c) 2020 Raspberry Pi (Trading) Ltd.
  - Copyright (c) 2020 Peter Lawrence
  - Copyright (c) 2020 Jacob Berg Potter
  - Copyright (c) 2024 Hardy Griech
- Licence (MIT):

> The MIT License (MIT)
>
> Copyright (c) 2018, hathach (tinyusb.org)
>
> Permission is hereby granted, free of charge, to any person obtaining a copy
> of this software and associated documentation files (the "Software"), to deal
> in the Software without restriction, including without limitation the rights
> to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
> copies of the Software, and to permit persons to whom the Software is
> furnished to do so, subject to the following conditions:
>
> The above copyright notice and this permission notice shall be included in
> all copies or substantial portions of the Software.
>
> THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
> IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
> FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
> LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
> OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
> THE SOFTWARE.

## Distributing the firmware

Whoever passes on a firmware image must, under GPL-3.0 section 6, include or
link to the matching source code: this repository at the same commit or tag.
Put this file and [LICENSE](LICENSE) next to the image, for example as assets
of the same release.
