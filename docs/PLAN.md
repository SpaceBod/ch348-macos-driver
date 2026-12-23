# Driver design

## Goal

Every UART on a CH348, CH344 or CH9344 appears as a normal `/dev/cu.*` port and runs at the chip's limit on all ports at once.

## What limits the speed

| Stage | Limit |
| --- | --- |
| UART | 6 Mbaud, 600 KB/s each way per port at 8N1 |
| 8 UARTs | 4.8 MB/s each way |
| CH348 USB input | about 14.2 MB/s, measured |
| CH348 transmit | about 60 us lost per 509 byte packet, measured |
| CH348 buffers | 2048 bytes receive and 1024 bytes transmit per UART |

USB has room to spare. At 6 Mbaud a receive buffer overflows after 3.4 ms, so the driver always has reads queued.

## Two designs

The CH348 and CH9344 put every UART behind one shared pair of USB pipes. The CH344 gives each UART its own pipes. They need different code.

| | CH348, CH9344 | CH344 |
| --- | --- | --- |
| Classes | `MuxDevice`, `MuxPort` | `CdcDevice`, `CdcPort` |
| Who stops the driver from sending too much | the driver | the chip, by pausing USB |
| Reads queued | 64 of 512 bytes, shared | 16 of up to 512 bytes per port |
| Writes queued | 1 per port, 16 in total | 4 of 2048 bytes per port |

`protocol/` holds everything that does not need DriverKit, so `make test` covers it on the Mac. `port_support.hpp` and `usb_pipe.hpp` are shared by both designs. Each board runs on one dispatch queue, so the data path has no locks.

## What the CH348 does

None of this is in the datasheet. All of it was measured on a board with silicon version `0x90`.

1. It never pauses USB. It accepts data faster than the UARTs can send, and overwrites what it has not sent yet.
2. It stores two packets per port. A third one overwrites the first.
3. It reports a port as empty when it starts on the last stored packet, not when it finishes. The driver sends the next packet on that report, so the UART has about 0.75 ms of data left at 6 Mbaud.
4. A short packet can be reported before the packet in front of it has left. `Pacer` compares each report with the line time and waits when the report is too early.
5. U1 to U7 share a clock with two modes. The fast mode starts when all seven are set to 4.5 Mbaud or more and stops when none is. Each change leaves the other six at the wrong speed, although the chip confirms the right one. `SharedClock` stays in the mode it is in. It parks a closed port at 115200 in the slow mode and at 6 Mbaud in the fast mode, so opening and closing ports does not switch the clock. When a port needs the other mode it switches once and sets the neighbours again. Data moving on U1 to U7 at that moment can be damaged. When the last of the seven closes, it returns to the slow mode, because no data can be damaged then. The chip does not answer queries during a switch, so a port that causes one asks every 5 ms and sends nothing until it gets an answer.
6. It holds received data until it has 480 bytes or the line has been idle for a set time, in steps of 100 us. WCH uses 500 us or more. This driver uses 200.
7. It must be left alone while it is sending. Turning a port's interrupts off or clearing its buffer in that time damages the start of the next message or loses part of it. The driver lets the last two packets go out, then switches the port off.
8. A USB reset under full load can knock it off the bus until it is unplugged. The driver refuses to restart while a port is sending.

## What macOS does

1. `AsyncIOBundled` lost single completions under load. Each one leaked a buffer, and on the receive side 480 bytes. The driver uses `AsyncIO` with one action per buffer.
2. A buffer created for output only is read-only in the driver, so transmit buffers are created for both directions.
3. It decides that a port has finished sending from its own timer, not from the driver. Each write adds `ceil(bytes * 12000 / baud)` milliseconds, which is 12 bits per byte rounded up. During an unbroken send the errors add up, and `tcdrain` and `close` wait for the total. The driver gives space back in blocks of 1024 bytes so that fewer pieces are rounded. After 5 s at 6 Mbaud the wait is 2.9 s. It was 5.6 s with odd-sized pieces.
4. It keeps the ring positions from the last time the port was open, but the rings are new. The driver sets them to zero, or the next program would read up to 16 KB of zeros.
5. An upgrade leaves the old driver attached until the board reconnects. `make install` asks the running driver to reset the board.

## Sleep and wake

1. Before sleep the driver stops taking new data, lets the chip send what it holds (for at most 2.5 seconds), then cancels its USB transfers and keeps their data.
2. On wake it sets up the clock and every port again, closed ports first, with the speed, flow control and output pins each open port had.
3. It then asks each open port for its modem state and sends nothing until all of them answer. The chip handles set-up commands slowly and reports "empty" while it does. Sending on one of those reports overfills the chip and swaps bytes.
4. Only the answer to the question counts. The chip also sends modem reports unasked, and those can come first.
5. If any step fails, the driver resets the USB device, which has the same effect as replugging it.

A CH344 follows the same steps without the wait. That is untested.

In a real sleep of 16 seconds the CH348 stayed connected, all steps succeeded and 98 MB on eight ports came back correct. A sleep long enough for the Mac to cut USB power is not tested.

## Other drivers

These come from reading the code. Nothing here was measured on the same board.

| Driver | Reads in flight | Writes in flight |
| --- | --- | --- |
| idy/ch348-macos | 1 of 512 bytes | 1 for the whole chip |
| xdarklight/ch348 | USB serial core | 1 for the whole chip |
| WCH Linux, CH9344 family | 4 of 512 bytes | 1 for each port |
| WCH Linux, CH343 family | 2 for each port | 2 for each port |

## CH344 assumptions

No board was available. A board has to confirm these.

1. Interfaces come in pairs, and the port number is the interface number divided by two.
2. The chip sends a status report soon after it is configured. Until then the driver reports CTS, DSR and carrier as off.
3. This driver is chosen over the one in macOS because it names the exact product.
4. The CH344L reports only CTS. The CH344Q reports all four inputs.

## Targets

| Measure | Target | Result on the CH348 |
| --- | --- | --- |
| One port at 6 Mbaud | at least 95% of line rate, or the chip's limit | 93.9% sending, 92.4% both ways, limited by the pause between packets |
| Eight ports at 6 Mbaud | at least 95% of line rate, or the chip's limit | 82% both ways, limited by the same pause, which grows with more ports |
| Errors in 100 MB | 0 | 0 in 432 MB, all eight ports at once |
| Round trip of 1 byte at 6 Mbaud | under 1 ms at p99 | 0.35 ms, and 0.46 ms with six ports sending |
| CPU with eight busy ports | under 15% of one core | not met: 24% with eight ports, 39% with four |
