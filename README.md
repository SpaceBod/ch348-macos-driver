# CH348 macOS driver

I designed my own CH348 board to send 24 V and serial to eight devices at once. It is a hub of sorts: one USB cable to the Mac, eight devices on the other side. It needed a macOS driver, and WCH's does not support the chip.

So here is one that does, with all eight ports running flat out.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/scaling-dark.svg">
  <img src="docs/images/scaling-light.svg" alt="Total throughput with one to eight ports running">
</picture>

Each port is an ordinary `/dev/cu.*` device, so your existing serial tools work. The driver is a DriverKit extension and runs outside the kernel.

## Supported chips

| Chip | USB ID | Ports | Top speed | Tested on |
| --- | --- | --- | --- | --- |
| CH348 | `1a86:55d9` | 8 | 6 Mbaud per port | my own board, at length |
| CH344 | `1a86:55d5` | 4 | 6 Mbaud per port | a simulated chip |
| CH9344 | `1a86:e018` | 4 | 12 Mbaud per port | unit tests |

The CH344 and CH9344 code follows WCH's Linux drivers and has never met the real chips. If you have one, congratulations, you are the test plan. Single-port chips such as the CH340 (`1a86:7523`) are not covered, because macOS already includes a driver for them.

## Install

You need Xcode with the DriverKit SDK, and an Apple Developer team that can sign drivers. Create two provisioning profiles: one for the driver, which grants DriverKit, the serial family and USB transport, and one for the app, which grants installing system extensions. The app identifier is the driver identifier followed by `.HOST`.

Put your driver identifier in `signing.mk`. Git ignores that file.

```sh
cp signing.mk.example signing.mk
make test
make install
```

Approve the driver in System Settings the first time. Increase `BUILD` in the `Makefile` before you install a new version, or macOS will quietly keep the old one and let you debug the wrong driver. `make uninstall` removes the driver.

## Use

```python
import serial

port = serial.Serial("/dev/cu.usbserial-CH348-021-U3", 6_000_000)
```

That name means UART3 of the CH348 at USB location `021`. The location belongs to the socket, so two boards never swap names while they stay plugged in where they are.

In C, speeds above 230400 need the `IOSSIOSPEED` call, as on any macOS serial port. `IOSSDATALAT` sets how long a CH348 waits for more data before it passes on what it has. The default is 200 microseconds. At 100, a long stream at 115200 baud starts to arrive after 0.7 ms instead of 42 ms, for about 7% of a core per busy port.

## Is it really 6 Mbaud?

Yes, but the chip stops for breath. Baud is the speed of each bit, and every port sends its bits at 6 Mbaud. The CH348 sends about 509 bytes, pauses, then sends the next 509. The pauses bring down the average:

| Both directions at 6 Mbaud | Average per port | Share of line rate |
| --- | --- | --- |
| 1 port | 5.5 Mbit/s | 92% |
| 8 ports | 4.9 Mbit/s | 82% |

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/rate-loss-dark.svg">
  <img src="docs/images/rate-loss-light.svg" alt="Speed lost per port as more ports run">
</picture>

The limit is per port, not shared. The pauses grow as more ports run, and the timing points to the chip: the next packet arrives within about 0.5 ms, while the current one takes 0.85 ms to send. I have not put a logic analyser on the wire to confirm it.

The pauses cost time, not data. A device set to 6 Mbaud sees normal serial data with short gaps. At 115200 all eight ports reach 99.6%, so if that is your speed, forget you read this section.

## Measured on a CH348

All tests ran on my custom CH348 board, with TX soldered to RX on every port. Whatever goes out has to come back, byte for byte.

- **No wrong bytes.** 432 MB crossed all eight ports at once in 109 seconds. Another 389 MB crossed in 80 shorter runs, 10 for each number of ports.
- **Quick replies.** One byte goes out and comes back in 0.29 ms, or 0.31 ms while six other ports send flat out. Both are medians of 2,000 trips.
- **CPU use.** The driver takes 15% of one core with one port, 39% with four and 24% with eight. Yes, four ports cost more than eight. No, I do not know why yet.

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/load-timeline-dark.svg">
  <img src="docs/images/load-timeline-light.svg" alt="Throughput of two checked ports before, during and after six other ports send at full speed">
</picture>

<details>
<summary>More charts, and how to run the tests</summary>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/test-setup-dark.svg">
  <img src="docs/images/test-setup-light.svg" alt="All eight ports are looped and send and receive">
</picture>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/latency-dark.svg">
  <img src="docs/images/latency-light.svg" alt="Round trip times with six other ports idle and sending">
</picture>

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/throughput-dark.svg">
  <img src="docs/images/throughput-light.svg" alt="Transmit speed for one port and for eight ports at three speeds">
</picture>

The tests transmit on every port, so disconnect anything that should not receive test data.

```sh
make bench
build/bench scale
build/bench load 0 1
build/bench sleep
```

`scale` runs one to eight ports. `load 0 1` checks ports 0 and 1 while the rest send. `sleep` pauses and wakes the driver in the middle of a stream, without putting the Mac to sleep. `BENCH_CSV=file.csv` saves the samples and `python3 scripts/figures.py` redraws the charts from [docs/data](docs/data). The charts come from driver build 29 on an Apple silicon Mac with macOS 26.6.

</details>

## Known limits

- **Mixed speeds.** U1 to U7 of a CH348 share one clock. If one of them needs 4.5 Mbaud or more while the others run slower, data moving on those ports can be damaged. Put the fast device on U0, which has its own clock.
- **Slow close.** After a long send, `close` and `tcdrain` can block for half the send time or more, because macOS overestimates how long the data takes. Set `O_NONBLOCK` before `close` to skip the wait. `tcdrain` has no way around it.
- **Flush.** `tcflush` cannot recall the last two packets in the chip, or up to 16 KB that macOS has already received.
- **Flow control.** RTS/CTS works. XON/XOFF is accepted and does nothing. U4 to U7 of the CH348Q have no RTS, CTS or DTR pins.
- **Sleep and wake.** The driver pauses before sleep, sets the chip up again on wake and carries on, so open ports do not need reopening. It passed one real sleep of 16 seconds and 28 simulated ones, all with eight busy ports and no wrong bytes. Longer sleeps, where the Mac may cut power to the board, are not tested. If that happens, expect to reopen your ports, as after a replug. Nothing arrives while the Mac sleeps, so whatever your devices send in that time is lost. If RTS/CTS was holding data back, up to 1,018 bytes per port are lost too.

## How it works

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/images/architecture-dark.svg">
  <img src="docs/images/architecture-light.svg" alt="Data path for the CH348 family and for the CH344">
</picture>

[docs/PLAN.md](docs/PLAN.md) covers the design, and what the CH348 does that its datasheet does not mention. The code has no comments, on purpose. Every decision, measurement and wrong turn is in [decisions.tsv](decisions.tsv) instead.

## Credits

I learned the protocol from WCH's [ch9344ser_linux](https://github.com/WCHSoftGroup/ch9344ser_linux) and [ch343ser_linux](https://github.com/WCHSoftGroup/ch343ser_linux) and the community [ch348](https://github.com/xdarklight/ch348) driver, and copied no code from them. [idy/ch348-macos](https://github.com/idy/ch348-macos) showed which DriverKit structure works.

## Licence

[MIT](LICENSE). Use it, change it, ship it.
