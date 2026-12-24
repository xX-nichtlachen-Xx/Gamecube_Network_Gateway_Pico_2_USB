# EXI bus timing: what was tried

Work log for getting the ESP32-S3 to answer the GameCube's EXI reads in
time. The current state first, then the facts measured so far, then
everything tried, in order, with the result, then the open ideas.
Test setup unless noted: Mario Kart Double Dash (SDK driver) in LAN mode,
second console on COM13 (MAC 44:1b:f6:d4:3c:f0), cold boot with the ESP
already running and the serial monitor closed.

## State on 2026-12-21 (end of day)

Nothing committed yet (HEAD is still `428839c Fix`). The last build that
was tested is step 15; step 16 (lost-unmask repair) is written but not
yet built or tested.

### How the firmware answers the bus now

- SPI2 does everything: it receives each frame's header while sending
  preloaded guesses behind it (full duplex). The header is read from
  SPI2's buffer while it comes in ("live"); its first bit gives the
  length (2 or 4 bytes).
- Writes: SPI2 runs on to CS high, the data is copied out of its buffer.
  TX FIFO writes (packet data): SPI3 is switched in after the header and
  takes the data by DMA.
- Reads: if the live header matches the preloaded guess, SPI2 just runs
  on (no turnaround). Otherwise SPI2 is stopped, reset and loaded with the
  reply (the normal path, about 1.3–1.4 µs, too slow for the console's
  pause of under 1 µs).
- Guesses: the device ID before the driver is up, then the interrupt
  status (2-byte), the SDK handler's next register read (4-byte), and the
  learned successors ("after frame X the console read Y").
- Frame end: CS high, write data copied out, SPI2 reset, write applied,
  next guesses loaded, SPI2 back on the pin, precise late check. A frame
  that started clocking before that is let pass (its write is lost).
- Statistics and the log are queued and worked off between frames.
- Repairs for lost writes: an INT edge on every unmask (lost "mask 00"),
  INT pulse after 2 ms unserved, lost unmask (step 16).

### Switches (include/config.h)

| Switch | Value | What |
| --- | --- | --- |
| `EXI_PREDICT` | 1 | preloaded guesses |
| `EXI_LEARN` | 1 | learned successors (step 14) |
| `EXI_LIVE_REPLY` | 1 | answer from the live header (step 10) |
| `EXI_LIVE_TX` | 0 | failed experiment, keep 0 (step 11) |
| `EXI_VERIFY_REPLY` | 1 | third pulse counter checks DI (step 11) |
| `EXI_LOG_FREEZE_AFTER_TX` | 1 | log stops only after the first packet sent |
| `EXI_NUM_BUFFERS` | 6 | TX FIFO capture buffers |

### Last measured (step 15 build)

What works:

- Learned guesses: 626 reads answered from a learned guess, 0 wrong
  guesses, only 4 late reads left (step 14: 657 of 678 reads from a
  learned guess, 17 normal-path reads).
- TX FIFO packet captured by SPI3 and handled in under 1 µs (983 ns in
  step 14); packets reach the console (25 delivered, 0 "ring invalid");
  ring registers set up.

What does not:

- **Writes sent back to back are let pass** (23 frames; 14–16 of them
  during the console's device probing). The console selects us again less
  than about 1.6 µs after CS high; SPI2 is ready about 1.6 µs after a
  write. Lost this way: the ring set-up writes RWP and RHBP, and the
  interrupt handler's closing unmask.
- **The hang:** the receive handler (RD ISTAT, WR IMASK 00, WR ISTAT 80,
  RD IR 02, WR IR 01) lost its closing unmask (IMASK f8, a 3-byte frame let
  pass). The mask stayed 00, the INT line never went active again:
  mask 00, IR 06, ring full, NWAYS polled forever. Step 16 repairs this
  one write; the cause (back-to-back writes) remains.
- **Frames noticed late:** after a frame end the loop looks at the next
  frame about 0.9 µs after SPI2's re-arm; by then up to 32 clocks have
  gone. Harmless for writes and for guessed reads (DI is now switched on
  at the re-arm's end), but a normal-path read noticed that late is late.
- **±1-bit miscounts on DI:** about 19–21 % of the NWAYS reads (`1e`, 4
  one bits; 509 of 628 equal in step 15) count 3 or 5 in the data phase,
  while bytes without bit changes
  (ff) always count right. Either DI changes close to the console's
  sampling edge (then the console sometimes reads wrong bits) or the
  counter cannot resolve it. Not settled.
- 14–16 frames let pass during device probing (a 16-byte frame after each
  `WR exi 000 00 00 00 95`), before the driver starts; effect unknown.

## Facts that hold (measured)

- Peripheral access costs measured in a loop: PCNT / GPIO / SPI register /
  SPI buffer read 87 ns, SPI2 / SPI3 / DMA / matrix write 54–58 ns.
- Register writes are buffered: the CPU moves on before they reach the
  peripheral, and the next peripheral read waits for them. Counted to the
  point where they have landed, a write costs about 100 ns. CPU timestamps
  taken right after writes are too early; reply timing is taken after a
  read since step 10.
- **SPI2 takes the bytes it will send when its transaction starts.**
  Writing its buffer during a transaction changes nothing on DI, even 2 µs
  ahead (step 11). A reply after the header always needs a stop, reset
  and restart (or a preloaded guess).
- SPI2's buffer shows received bytes within a few clocks, so the live
  header works; after CS high it holds the whole frame up to 64 bytes.
- Console timing:
  - pause between header and data: the console's CPU time between two
    transfers, under 1 µs for 1-byte register reads (REVID: noticed at its
    header end, ready after 1283 ns, still 8 clocks late); 2–3 µs for the
    NWAYS polling;
  - from CS high to the next frame's first clock after a write: under
    about 1.6 µs when writes come back to back (ring set-up, end of the
    interrupt handler);
  - every driver (SDK, libogc 3.2.1, libogc2, Swiss's BBA driver) sends
    header and data as two separate transfers.
- The EXI clock setting the game uses is nominally 32 MHz, really 27 MHz.
  Swiss cannot change it for the game's own driver (its "SD/IDE-EXI
  Speed" option and its BBA speed table only apply to Swiss itself).
- The EXI interrupt is edge triggered (EXIIntrruptHandler clears the latch
  before calling the driver; the driver writes mask 00 at entry and f8 at
  exit to make a new edge). See docs/sdk-eth-driver.md, section 7.
- SPI3 capture after CS high: trans_done about 490 ns, then DMA EOF about
  170 ns. Re-arming SPI3 is about a dozen register writes.
- The "gap" figure in `bus` / `log` is meaningless for late or late-noticed
  reads (the loop exits at once).
- A frame noticed late has DI undriven during its header phase; the reply
  check then has to use the data phase alone.
- The model is right: compared with Swiss's in-console emulator
  (emulator_eth.c), libogc 3.2.1 and libogc2.
- The classic ESP32 is no alternative: its SPI slave is specified up to
  10 MHz (MISO output delay 43.75 ns with IO_MUX, 68.75 ns through the GPIO
  matrix); the ESP32-S3 slave is specified up to 40 MHz. The S3 pins in
  use (10–13) are SPI2's own IO_MUX pins, but the signals go through the
  GPIO matrix (needed to hold CS high internally and to switch DI on and
  off, because DI is shared with the memory card and the IPL chip).
- Closing the PlatformIO serial monitor can restart the ESP. A check right
  after that shows no start-up in the log and is worthless.

## What was tried, in order

1. **Predicted replies (`EXI_PREDICT`).** SPI2's header transaction is full
   duplex with guessed replies preloaded behind the header: the device ID,
   then the interrupt status; a 4-byte guess follows the SDK's handler (IR,
   LTPS, RWP, RRP, descriptor, EtherType). A header with the guessed length
   and number of 1 bits is answered with no turnaround.
   Result (COM12): 6,675 of 7,023 reads predicted, 1 wrong guess, 40 late.
   Still stuck later with mask 00, IR 06, ring full.

2. **gcremote (libogc, 32 MHz) as a second test program.**
   Result: its init fails (writes lost, REVID / NCRA late, ring never set
   up); re-arm 2.7 µs average, late in 28 of 41 frames.

3. **Frame-end reorder.** After CS high: capture wait, re-arm the capture
   into a spare buffer first, then apply the write, then re-arm SPI2.
   Result: steps 0.4–1.0 µs, 0.95 µs, 0.3–0.7 µs, 1.15–1.3 µs; in a storm
   (3.6M frames) 83 % of frames found the ESP not re-armed; mask / ack
   writes lost, garbage IR reads.

4. **Test build: can SPI2's buffer replace the capture?** Compared SPI2's
   buffer with SPI3's capture on predicted hits.
   Result: 2-byte headers 100 % equal, live and after CS high, header and
   data (5,016,015 of 5,016,015). 4-byte not covered (no hits).

5. **Review of the original SDK driver (decompiled eth.c / EXIBios.c).**
   Result: the model and the handler sequence are right; found that the
   interrupt is edge triggered and estimated the inter-frame time from the
   code (0.6–1 µs). Documented in docs/sdk-eth-driver.md.

6. **Interrupt-edge fix.** The INT line is released for 2 µs on every
   unmask (so a lost "mask 00" cannot leave the console without an edge),
   and pulsed if asserted for 2 ms without being served.
   Result: 4,154 unmasks repaired, 8 watchdog pulses in a storm, but the
   game slowed down and aborted the connection attempt. The real problem
   was still the frame-end time (4.5 µs average re-arm).

7. **Redesign: SPI2 does everything, SPI3 only TX FIFO data.** The header
   is read live from SPI2's buffer; writes leave SPI2 running and are taken
   from its buffer after CS high; reads end SPI2's header transaction and
   arm the reply as before. SPI3's chip select is held high and switched to
   the pin only for a TX FIFO write, between header and data. SPI2 is
   re-armed with its chip select held high (so a re-arm finishing after CS
   fell, but before the first clock, still works). The next prediction is
   worked out during a read's data phase. Frames let pass and frames gone
   by unseen are detected and counted.
   Result: re-arm 1.6 µs average (from 3.3–4.5 µs), packet captured by
   SPI3, but stuck after the first send; log stopped too early to show
   why.

8. **Log and timing diagnostics.** Log stops on lost frames after driver
   start-up; header re-arm timed per step; identical frames folded into one
   log line with a count (polling no longer pushes the history out); log
   stops on late reads after driver start-up again; late reads show how
   many clocks the console was ahead.
   Result: showed (a) the late NCRA read-modify-write after the TX FIFO
   write that resets the adapter, (b) 3-byte EXI register writes (IMASK
   f8!) dropped as "short/undecoded", (c) that the late start-up reads are
   real, (d) that the re-arm time is register writes, not computation.

9. **Fix 1: header length from the header's first bit.** Read SPI2's buffer
   after 16 clocks; bit 7 of byte 0 gives 2 or 4 bytes. Before, the length
   was guessed from whether the clock kept running after 16 bits, which
   took register writes sent with no pause for 4-byte headers. Frames still
   undecoded are recovered from SPI2's buffer after CS high if SPI2 was not
   stopped. `EXI_HDR_SETTLE_READS` removed.
   Result: IMASK f8, DEVID, START arrive; 0 short frames apart from the
   probing; predictions active again (9 predicted).

10. **Fix 2: answer reads from the live header (`EXI_LIVE_REPLY`).** No
    wait for SPI2's header transaction to end and no second fetch (about
    650 ns less). Reply timing now taken after a peripheral read, so it
    includes the buffered writes.
    Result: reply set-up 1.20–1.34 µs real (was about 2.1 µs real); INIT
    in time; 4-byte start-up reads still late (see above).

11. **Experiment: reply into the running transaction (`EXI_LIVE_TX`), and
    a check of what the console got (`EXI_VERIFY_REPLY`).** Checked against
    Swiss's emulator, libogc 3.2.1 and libogc2 first: the model is right, and
    every driver sends the header and the data as two transfers, so the
    pause is the console's CPU time between them (about 0.9 µs) everywhere.
    The normal path needs about 1.26 µs. For 4-byte register reads SPI2 is
    now left running and the reply written into data_buf[1..2] behind the
    header instead of stopping, resetting and restarting SPI2. It works only
    if SPI2 has not fetched those bytes yet; when no 4-byte guess is loaded
    they are preloaded as ff, so a too-early fetch shows. A third pulse
    counter (CLK while DI high) counts the bits the console really got, and
    each read is compared with what was meant (`Reply check` in `bus`,
    `** BAD REPLY **` in `log`, which also stops the log).
    Result: **failed.** 351 live-TX reads had the reply written before the
    first data clock (ready after 708 ns), yet 339 of them gave the console
    exactly the preloaded ff bytes, even NWAYS reads with 2.0–2.7 µs to
    spare (expected 4 one bits for `1e`, counted 8). SPI2 takes what it
    sends at the transaction start; its buffer cannot be changed during a
    transaction. The console read ff everywhere and refused the
    connection. `EXI_LIVE_TX` is back to 0.
    The reply check itself works (header phase 345/358 equal, the stale ff
    bytes counted exactly) and found something new: the late start-up reads
    (MAC +32; 05b, 05c, NCRB +8) all counted 40 one bits, every clock of
    the frame, header phase included, with the same fake "gap" of 929 ns.
    DI was not driven at all: the loop only looked at these frames after
    they were over. They all come right after a write, while the loop was
    still doing the previous frame's statistics and log. The 3 frames taken
    by the 4-byte guess failed the same way (0/3).

12. **Fix 3: statistics and log queued, worked off between frames.** The
    frame end only copies the frame's facts into a queue (8 entries); the
    idle loop does timing, classification, reply check and log entry in
    four steps, each only while CS is high. New counter `Noticed late`
    (frames first looked at after 16+ clocks, by what the loop had been
    doing) and `** NOTICED LATE **` in the log, to confirm the cause.
    Result: statistics steps never delayed a frame (0), but 29 frames were
    still noticed late "after the last frame's end" (16–32 clocks gone),
    4 while waiting (probing). Every late read was one of them (MAC +18,
    REVID +8, 05b +8), all right after writes. The console's next frame
    starts after SPI2's re-arm (not let pass) but before the loop looks:
    the time goes on copying the frame's record into the queue (about 60
    fields, `-Os`) and the idle loop's counter reads. Queue (8) overflowed:
    23 frames not counted. Packet sent, 0 dropped by adapter this time; the
    game still stuck (mask 00, IR 06, ring full).
    Also seen: REVID noticed right at its header end, ready after 1283 ns,
    still 8 clocks late: the console's pause before its data is under
    1 µs, so the normal reply path is too slow on its own as well. And the
    reply check counts ±1 bit on on-time reads whose bits change (NWAYS
    `1e` counted 3 or 5, 76 of 395); the ff bytes of entry 11 were counted
    exactly. Either DI changes close to the console's sampling edge or the
    counter's input sampling (APB, 12.5 ns) cannot resolve it: not settled.

13. **Fix 4: no copying after the re-arm.** The record is reserved at the
    frame start and filled in place while the frame runs (timings, reply
    bytes while the console clocks the data, the preloaded words); after
    the re-arm only the facts known at CS high are written (about 25
    values). The idle loop checks CS before reading its counters, so a
    frame already started costs one GPIO read there. Queue 16 entries.
    Result: no change: 32 noticed late "after the last frame's end", 1
    while waiting, 1 after a stats step; 10 frames not counted (queue full
    at 16). Some "bad replies" turned out to be a checker artefact: frames
    noticed late have DI undriven in the header phase, which the console
    ignores (MAC read: in time, yet counted 53 against 26). Packet sent,
    0 dropped; still stuck (mask 00, IR 06, ring full). The log froze at
    start-up again, so the hang itself was never seen.

14. **Fix 5 plus frame-end rebuild plus learned guesses.**
    - Frame end: SPI2 is reset first, the write applied while that reset
      lands (register writes are buffered), then the rest of the re-arm;
      the ones and DI references are taken at the late check, which waits
      for the writes anyway (two counter reads less before the re-arm).
    - TX FIFO write: SPI3 is no longer re-armed at the frame end (a dozen
      register writes, right before the console's NCRA read), but between
      frames once the bus has been quiet for 3 µs.
    - Learned successors (`EXI_LEARN`): the read that followed each frame
      (header plus first written byte) is remembered and preloaded the next
      time the same frame comes, where the driver-state guess has none.
      Covers the start-up reads that came late (MAC, REVID, 05b, 05c, NCRB)
      from the console's second attempt on.
    - Diagnostics: time from re-arm to frame noticed (`Noticed late`, and
      in the log); the reply check compares the data phase alone where
      possible; the log stops only after the first packet sent
      (`EXI_LOG_FREEZE_AFTER_TX`), to show the hang.
    Result: learned guesses work: 657 of 678 reads answered by one, 0 wrong
    guesses, late reads down to 2, only 17 normal-path reads; TX FIFO
    handling 983 ns (was 1.7 µs). Frames noticed late after a frame end
    are noticed 904 ns after SPI2's re-arm. **Regression:** 29 frames let
    pass (14–16 before), among them the ring set-up writes RWP and RHBP:
    ring "not set up", 270 frames "ring invalid", 0 delivered. Cause: the
    counter reads moved in front of the late check, so it looked about
    170 ns later; after writes the console selects again about 1.8 µs
    after CS high, right where the re-arm ends, and such frames were
    flagged late although SPI2 was probably ready. Also: the ±1-bit
    miscounts stay with the data phase alone (NWAYS, 520/657 equal).

15. **Fix 6: precise late check.** The clock count is read right before
    SPI2's chip select goes back onto the pin and right after; only a clock
    up to then counts as late (the window is one register write). The ones
    and DI references come after that; a clock during those reads only
    switches off the 2-byte bit-count guess and the reply check for that
    frame instead of letting it pass. DI is driven at the re-arm's end if
    CS is already low. "Noticed ... after re-arm" now counts only frames
    noticed right after a frame end (the average was a display bug).
    Result: let pass 23 (from 29); 25 packets delivered, ring set up, but
    in the log the ring set-up writes RWP and RHBP were still let pass:
    back-to-back writes come less than about 1.6 µs apart, which is when
    SPI2 is ready after a write. **The hang found:** the receive handler
    ran (RD ISTAT, WR IMASK 00, WR ISTAT 80, RD IR 02, WR IR 01), then a
    3-byte frame was let pass: the closing unmask (IMASK f8). The mask
    stayed 00, the INT line never went active again: mask 00, IR 06, ring
    full, NWAYS polling forever.

16. **Lost-unmask repair.** Once the driver is up, a 3-byte frame let pass
    while the mask is 00 (after a mask-00 write) is taken as the handler's
    unmask with the console's last unmask value; a mask left at 00 for
    10 ms is restored as well. Shown as `Lost unmask` in `bus` and
    `-> taken as the lost unmask` in `log`.
    Result: not yet tested.

## Ideas not tried yet

In the order they seem most useful:

- **Faster frame end after writes** (the cause of the lost writes): work
  out the next guesses during the write itself, while its data is still
  coming in, and only check them quickly after the write is applied; copy
  the write data from SPI2's buffer live during the frame instead of after
  CS high. Estimated about 0.4 µs less.
- **Fewer register writes per re-arm and per normal reply** (now soft
  reset ×2, data ×2–3, FIFO reset ×2, interrupt clear, start, CS ×2): test
  which of them SPI2 really needs. At about 100 ns a write this is the
  biggest remaining lever.
- **Early arm:** a 2-byte header's register is known after its first byte,
  a 4-byte header's address after three; the last header byte is always 0.
  Stop SPI2 there, load the reply while the console sends that byte, and
  switch CS back exactly at the header's end. About 0.3 µs at 27 MHz.
- **Ping-pong SPI2 / SPI3:** one of them always armed for the next frame
  while the other is re-armed; the frame end would shrink to one chip
  select switch. Large rebuild (SPI3 would also need DI and the guesses).
- **±1-bit test:** change SPI2's output timing (the slave's transmit edge
  settings) behind a switch, or drive DI through the IO_MUX, and see
  whether the miscounts go away.
- **Slower EXI clock (13.5 MHz) as a test:** only possible with a patched
  game driver or a rebuilt libogc test program (gcremote); would double the
  header time and the DI timing margin, but not the console's pause.
- **Other hardware:** a small logic helper in front of the ESP, or an MCU
  whose pins follow the clock directly (RP2040 / RP2350 PIO; a Pico 2 W
  port was started on 2026-12-20 and dropped).
- Check what the 16-byte frames during device probing are and whether
  letting them pass matters.

Done since the first version of this list: learned start-up sequence
(step 14), log freeze after the first packet (step 14).
