import csv
from collections import defaultdict
from pathlib import Path
from statistics import median

ROOT = Path(__file__).resolve().parent.parent
DATA = ROOT / "docs/data"
OUT = ROOT / "docs/images"
FONT = "system-ui, -apple-system, 'Segoe UI', sans-serif"
THEMES = {
    "light": {
        "surface": "#ffffff", "ink": "#1f2328", "muted": "#59636e", "grid": "#eaeef2", "axis": "#c8d1da",
        "border": "#d1d9e0", "panel": "#f6f8fa", "onfill": "#ffffff", "blue": "#257de0", "orange": "#f47230", "aqua": "#00b894",
    },
    "dark": {
        "surface": "#0d1117", "ink": "#f0f6fc", "muted": "#9198a1", "grid": "#1f252d", "axis": "#3d444d",
        "border": "#3d444d", "panel": "#151b23", "onfill": "#ffffff", "blue": "#257de0", "orange": "#e76624", "aqua": "#00a888",
    },
}
CHECKED = ("U0", "U1")
LINE_RATE = 600.0


class Canvas:
    def __init__(self, theme, width, height, title, subtitle, description):
        self.c = THEMES[theme]
        self.width, self.height = width, height
        self.parts = [
            f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {width} {height}" width="{width}" height="{height}" '
            f'role="img" aria-label="{description}" font-family="{FONT}">',
            f'<rect x="0.5" y="0.5" width="{width - 1}" height="{height - 1}" rx="12" fill="{self.c["surface"]}" stroke="{self.c["border"]}"/>',
        ]
        self.text(28, 38, title, 17, weight=600)
        self.text(28, 60, subtitle, 13, "muted")

    def text(self, x, y, value, size=12, color="ink", anchor="start", weight=400, halo=False):
        outline = f' stroke="{self.c["surface"]}" stroke-width="5" paint-order="stroke"' if halo else ""
        self.parts.append(
            f'<text x="{x:.1f}" y="{y:.1f}" font-size="{size}" fill="{self.c[color]}" text-anchor="{anchor}" '
            f'font-weight="{weight}"{outline}>{value}</text>')

    def line(self, x1, y1, x2, y2, color="grid", width=1.0, dash=""):
        extra = f' stroke-dasharray="{dash}"' if dash else ""
        self.parts.append(f'<line x1="{x1:.1f}" y1="{y1:.1f}" x2="{x2:.1f}" y2="{y2:.1f}" stroke="{self.c[color]}" stroke-width="{width}"{extra}/>')

    def rect(self, x, y, width, height, color, radius=0, opacity=1.0, stroke=""):
        outline = f' stroke="{self.c[stroke]}"' if stroke else ""
        self.parts.append(
            f'<rect x="{x:.1f}" y="{y:.1f}" width="{width:.1f}" height="{height:.1f}" rx="{radius}" fill="{self.c[color]}" '
            f'fill-opacity="{opacity}"{outline}/>')

    def bar(self, x, y, width, height, color):
        r = min(4, width)
        self.parts.append(
            f'<path d="M{x:.1f},{y:.1f}h{width - r:.1f}q{r},0 {r},{r}v{height - 2 * r:.1f}q0,{r} -{r},{r}h-{width - r:.1f}z" fill="{self.c[color]}"/>')

    def column(self, x, base, width, height, color):
        r = min(2.0, height, width / 2)
        self.parts.append(
            f'<path d="M{x:.1f},{base:.1f}v-{height - r:.2f}q0,-{r} {r},-{r}h{width - 2 * r:.2f}q{r},0 {r},{r}v{height - r:.2f}z" fill="{self.c[color]}"/>')

    def series(self, points, base, color):
        path = "L".join(f"{x:.1f},{y:.1f}" for x, y in points)
        self.parts.append(f'<path d="M{points[0][0]:.1f},{base:.1f}L{path}L{points[-1][0]:.1f},{base:.1f}z" fill="{self.c[color]}" fill-opacity="0.1"/>')
        self.parts.append(f'<path d="M{path}" fill="none" stroke="{self.c[color]}" stroke-width="2" stroke-linejoin="round" stroke-linecap="round"/>')

    def arrow(self, points, color="muted", both=False):
        path = "L".join(f"{x:.1f},{y:.1f}" for x, y in points)
        self.parts.append(f'<path d="M{path}" fill="none" stroke="{self.c[color]}" stroke-width="1.5" stroke-linejoin="round"/>')
        self.head(points[-2], points[-1], color)
        if both:
            self.head(points[1], points[0], color)

    def head(self, start, end, color):
        dx, dy = end[0] - start[0], end[1] - start[1]
        length = (dx * dx + dy * dy) ** 0.5
        dx, dy = dx / length, dy / length
        left = (end[0] - 8 * dx - 4 * dy, end[1] - 8 * dy + 4 * dx)
        right = (end[0] - 8 * dx + 4 * dy, end[1] - 8 * dy - 4 * dx)
        self.parts.append(f'<path d="M{end[0]:.1f},{end[1]:.1f}L{left[0]:.1f},{left[1]:.1f}L{right[0]:.1f},{right[1]:.1f}z" fill="{self.c[color]}"/>')

    def box(self, x, y, width, height, title, lines=(), accent=""):
        self.rect(x, y, width, height, "panel", 8, stroke="border")
        if accent:
            self.rect(x, y + 8, 3, height - 16, accent, 1.5)
        top = y + height / 2 - (len(lines) * 16) / 2 + 5
        self.text(x + width / 2, top, title, 13, anchor="middle", weight=600)
        for i, value in enumerate(lines):
            self.text(x + width / 2, top + 17 + 16 * i, value, 12, "muted", "middle")

    def save(self, name, theme):
        OUT.mkdir(parents=True, exist_ok=True)
        (OUT / f"{name}-{theme}.svg").write_text("\n".join(self.parts + ["</svg>\n"]))


def rows(name):
    with open(DATA / name) as file:
        return list(csv.DictReader(file))


def timeline(theme, data):
    ports = defaultdict(lambda: defaultdict(float))
    span = {}
    wrong = []
    for row in data:
        if row["test"] != "timeline":
            continue
        if row["metric"] in ("on", "off"):
            span[row["metric"]] = float(row["value"])
        elif row["metric"] == "wrong":
            wrong.append(int(float(row["value"])))
        else:
            group = row["port"] if row["port"] in CHECKED else "others"
            ports[group][int(row["baud"])] += float(row["value"]) / 1000
    if len(wrong) != len(CHECKED):
        raise SystemExit("load.csv has no error counts for the timeline, run build/bench load again")
    compared = sum(sum(ports[port].values()) for port in CHECKED) / 1000
    c = Canvas(theme, 860, 500, "Two checked ports keep receiving while six others send flat out",
               f"6 Mbaud on all eight UARTs. Received data on U0 and U1 is compared byte for byte: {compared:.2f} MB, {sum(wrong)} wrong.",
               "Throughput over nine seconds for U0, U1 and the six loaded ports")
    left, right, seconds = 74, 832, 9.0
    x = lambda t: left + (right - left) * t / seconds
    c.rect(x(span["on"]), 84, x(span["off"]) - x(span["on"]), 366, "orange", opacity=0.07)
    c.text((x(span["on"]) + x(span["off"])) / 2, 99, "U2 to U7 sending", 12, "muted", "middle")
    panels = [("U0", "U0 received, KB/s", 600, 300, "blue", 112), ("U1", "U1 received, KB/s", 600, 300, "blue", 230),
              ("others", "U2 to U7 sent, MB/s", 3600, 1800, "orange", 348)]
    for key, label, top, step, color, y in panels:
        height = 84
        base = y + 18 + height
        c.text(left, y + 8, label, 12, "ink", weight=600)
        for value in range(0, top + 1, step):
            level = base - height * value / top
            c.line(left, level, right, level, "axis" if value == 0 else "grid")
            c.text(left - 8, level + 4, f"{value / 1000:.1f}" if key == "others" and value else f"{value}", 11, "muted", "end")
        if key == "others":
            points = [(x(span["on"]), base)] + [(x(w / 10 + 0.05), base - height * ports[key][w] * 10 / top) for w in range(30, 60)] + [(x(span["off"]), base)]
        else:
            points = [(x(w / 10 + 0.05), base - height * ports[key][w] * 10 / top) for w in range(0, 90)]
        c.series(points, base, color)
    for t in range(0, 10):
        c.text(x(t), 468, f"{t}", 11, "muted", "middle")
    c.text((left + right) / 2, 486, "seconds", 11, "muted", "middle")
    c.save("load-timeline", theme)


def latency(theme, data):
    times = defaultdict(list)
    for row in data:
        if row["test"] == "roundtrip" and row["baud"] == "6000000":
            times[row["condition"]].append(float(row["value"]))
    c = Canvas(theme, 860, 400, "Median reply time stays at 0.3 ms under load",
               "Time to send one byte and get it back, 6 Mbaud, 1,000 trips on each of U0 and U1.",
               "Histogram of one-byte round trips with six other ports idle and sending")
    left, right, low, high, step = 74, 832, 100, 550, 10
    x = lambda us: left + (right - left) * (us - low) / (high - low)
    groups = [("idle", "Other six ports idle", "blue", 88), ("loaded", "Other six ports sending at 6 Mbaud", "orange", 228)]
    counts = {}
    for key, *_ in groups:
        bins = defaultdict(int)
        for value in times[key]:
            bins[int(value // step) * step] += 1
        counts[key] = {k: 100 * n / len(times[key]) for k, n in bins.items()}
    top = max(max(b.values()) for b in counts.values())
    limit = 10 * (int(top // 10) + 1)
    for key, label, color, y in groups:
        base, height = y + 112, 88
        ordered = sorted(times[key])
        c.text(left, y + 8, label, 12, weight=600)
        c.text(right, y + 8, f"median {ordered[len(ordered) // 2]:.0f} us, 99th percentile {ordered[len(ordered) * 99 // 100]:.0f} us, "
                             f"slowest {ordered[-1]:.0f} us", 12, "muted", "end")
        for value in (0, limit / 2, limit):
            level = base - height * value / limit
            c.line(left, level, right, level, "axis" if value == 0 else "grid")
            c.text(left - 8, level + 4, f"{value:.0f}%", 11, "muted", "end")
        for start, share in counts[key].items():
            if low <= start < high:
                c.column(x(start) + 1, base, x(start + step) - x(start) - 2, height * share / limit, color)
    for us in range(low, high + 1, 50):
        c.text(x(us), 358, f"{us}", 11, "muted", "middle")
    c.text((left + right) / 2, 378, "microseconds", 11, "muted", "middle")
    c.save("latency", theme)


def throughput(theme, data):
    shares = defaultdict(list)
    for row in data:
        if row["test"] == "transmit":
            shares[int(row["baud"]), int(row["condition"])].append(float(row["value"]))
    bauds = [("921600", 921600), ("2,000,000", 2000000), ("6,000,000", 6000000)]
    c = Canvas(theme, 860, 330, f"One port reaches {median(shares[6000000, 1]):.0f}% of line rate at 6 Mbaud, eight reach {median(shares[6000000, 8]):.0f}% each",
               "Sustained transmit, median of 5 runs. Every port also receives its own data back.",
               "Bar chart of transmit speed for one port and eight ports at three baud rates")
    left, right, y = 118, 770, 112
    c.rect(28, 78, 10, 10, "blue", 2)
    c.text(44, 87, "1 port", 12, "muted")
    c.rect(98, 78, 10, 10, "orange", 2)
    c.text(114, 87, "8 ports", 12, "muted")
    for value in range(0, 101, 25):
        at = left + (right - left) * value / 100
        c.line(at, y, at, 290, "axis" if value == 0 else "grid")
        c.text(at, 308, f"{value}%", 11, "muted", "middle")
    for label, baud in bauds:
        c.text(left - 12, y + 30, label, 12, "ink", "end")
        for i, (count, color) in enumerate(((1, "blue"), (8, "orange"))):
            share = median(shares[baud, count])
            width = (right - left) * share / 100
            c.bar(left, y + 6 + 20 * i, width, 18, color)
            c.text(left + width + 8, y + 20 + 20 * i, f"{share:.1f}%", 12, "ink", halo=True)
        y += 60
    c.save("throughput", theme)


class Scale:
    def __init__(self, data):
        self.rates = defaultdict(lambda: defaultdict(list))
        self.wrong = 0
        for row in data:
            if row["metric"] == "wrong":
                self.wrong += int(float(row["value"]))
            elif row["metric"] == "rate":
                self.rates[int(row["condition"])][row["port"]].append(float(row["value"]))
        self.counts = sorted(self.rates)
        self.runs = len(self.rates[1]["U0"])
        self.alone = median(self.rates[1]["U0"])

    def totals(self, count):
        return [sum(run) / 1e6 for run in zip(*self.rates[count].values())]

    def losses(self, count):
        return [100 * (1 - sum(run) / count / self.alone) for run in zip(*self.rates[count].values())]


def ports_axis(c, counts, left, right, y):
    slot = (right - left) / len(counts)
    centres = {count: left + slot * (i + 0.5) for i, count in enumerate(counts)}
    for count, x in centres.items():
        c.text(x, y, f"{count}", 12, "muted", "middle")
    c.text((left + right) / 2, y + 22, "ports running at 6 Mbaud", 12, "muted", "middle")
    return centres


def scaling(theme, scale):
    most = scale.counts[-1]
    c = Canvas(theme, 860, 440, f"{most} ports move {median(scale.totals(most)):.2f} MB/s in each direction at once",
               f"Every port sends and receives at 6 Mbaud. Median of {scale.runs} runs, {scale.wrong} wrong bytes.",
               "Total throughput for one to eight ports against the line rate")
    left, right, base, height, top = 64, 832, 376, 260, 5
    c.rect(64, 82, 10, 10, "blue", 2)
    c.text(80, 91, "measured", 12, "muted")
    c.rect(150, 82, 10, 10, "blue", 2, 0.16)
    c.text(166, 91, "line rate, with no pauses", 12, "muted")
    for value in range(0, top + 1):
        level = base - height * value / top
        c.line(left, level, right, level, "axis" if value == 0 else "grid")
        c.text(left - 10, level + 4, f"{value}", 12, "muted", "end")
    c.text(right, 91, "MB/s each way", 12, "muted", "end")
    for count, x in ports_axis(c, scale.counts, left, right, 396).items():
        total = median(scale.totals(count))
        ideal = count * LINE_RATE / 1000
        c.parts.append('<g opacity="0.16">')
        c.column(x - 28, base, 56, height * ideal / top, "blue")
        c.parts.append("</g>")
        c.column(x - 28, base, 56, height * total / top, "blue")
        c.text(x, base - height * total / top + 19, f"{total:.2f}", 13, "onfill", "middle", 600)
    c.save("scaling", theme)


def rate_loss(theme, scale):
    most = scale.counts[-1]
    c = Canvas(theme, 860, 400, f"Each port gives up {median(scale.losses(most)):.0f}% of its speed when all {most} run",
               f"Average speed per port compared with one port running alone ({scale.alone / 1000:.0f} KB/s). Median of {scale.runs} runs, lines show the range.",
               "Speed lost per port for one to eight ports")
    left, right, base, height, top = 64, 832, 336, 230, 15
    for value in range(0, top + 1, 5):
        level = base - height * value / top
        c.line(left, level, right, level, "axis" if value == 0 else "grid")
        c.text(left - 10, level + 4, f"{value}%", 12, "muted", "end")
    for count, x in ports_axis(c, scale.counts, left, right, 356).items():
        losses = scale.losses(count)
        middle = median(losses)
        y = lambda value: base - height * value / top
        if count > 1:
            c.column(x - 28, base, 56, height * middle / top, "orange")
            c.line(x, y(min(losses)), x, y(max(losses)), "ink", 1.5)
            for edge in (min(losses), max(losses)):
                c.line(x - 5, y(edge), x + 5, y(edge), "ink", 1.5)
        c.text(x, y(max(max(losses), 0)) - 9, f"{middle:.1f}%" if count > 1 else "baseline", 13 if count > 1 else 12,
               "ink" if count > 1 else "muted", "middle", 600 if count > 1 else 400, True)
    c.save("rate-loss", theme)


def architecture(theme):
    c = Canvas(theme, 860, 560, "How data moves",
               "The driver runs in user space, as one DriverKit extension.",
               "Diagram of the driver for the CH348 family and for the CH344")
    c.box(330, 84, 200, 48, "Your program", ("/dev/cu.usbserial-*",))
    c.box(330, 158, 200, 48, "macOS serial", ("16 KB ring each way",))
    c.arrow([(430, 132), (430, 158)], both=True)
    for x, chip, accent in ((28, "CH348 and CH9344", "blue"), (458, "CH344", "aqua")):
        c.rect(x, 226, 374, 306, "surface", 10, stroke="border")
        c.rect(x + 14, 508, 10, 10, accent, 2)
        c.text(x + 30, 517, chip, 12, "muted")
    c.arrow([(330, 182), (215, 182), (215, 240)], both=True)
    c.arrow([(530, 182), (645, 182), (645, 240)], both=True)
    c.box(48, 240, 334, 50, "MuxPort for each UART", ("releases one packet per chip report",), "blue")
    c.box(48, 316, 334, 50, "MuxDevice", ("adds the port number, takes ports in turn",), "blue")
    c.box(48, 392, 334, 50, "One shared pipe each way", ("64 reads always queued",), "blue")
    c.box(478, 240, 334, 126, "CdcPort for each UART", ("4 writes and 16 reads queued", "the chip pauses USB when it is full", "CdcDevice sends speed and flow settings"), "aqua")
    for start, end in ((290, 316), (366, 392)):
        c.arrow([(215, start), (215, end)], both=True)
    for i in range(4):
        c.arrow([(478 + 85.5 * i + 38.7, 366), (478 + 85.5 * i + 38.7, 392)], both=True)
        c.box(478 + 85.5 * i, 392, 77.5, 50, f"Pipes {i}", (), "aqua")
    for i in range(8):
        x = 48 + 42.3 * i
        c.line(x + 19, 442, x + 19, 462, "muted", 1.5)
        c.box(x, 462, 38, 28, f"U{i}")
    for i in range(4):
        x = 478 + 85.5 * i
        c.line(x + 38.7, 442, x + 38.7, 462, "muted", 1.5)
        c.box(x, 462, 77.5, 28, f"U{i}")
    c.save("architecture", theme)


def setup(theme):
    c = Canvas(theme, 860, 316, "All eight ports send and receive",
               "Every UART has TX joined to RX, so each port gets back what it sends.",
               "Diagram of the test board with all eight ports looped")
    c.box(28, 150, 150, 80, "Mac", ("tools/bench",))
    c.box(290, 84, 150, 208, "CH348 board", ("8 UARTs",))
    c.arrow([(178, 190), (290, 190)], both=True)
    c.text(234, 180, "USB", 12, "muted", "middle")
    for i in range(8):
        y = 104 + 24 * i
        c.parts.append(f'<path d="M440,{y - 5}h47a5,5 0 0 1 0,10h-47" fill="none" stroke="{c.c["blue"]}" stroke-width="2"/>')
        c.text(508, y + 4, f"U{i}", 12, weight=600)
    c.text(560, 138, "1 to 8 port test and long run", 13, weight=600)
    c.text(560, 158, "Every byte on every port is compared.", 12, "muted")
    c.text(560, 212, "Load test", 13, weight=600)
    c.text(560, 232, "U0 and U1 are compared. U2 to U7", 12, "muted")
    c.text(560, 248, "send flat out to add traffic.", 12, "muted")
    c.save("test-setup", theme)


def main():
    load, transmit, scale = rows("load.csv"), rows("transmit.csv"), Scale(rows("scale.csv"))
    for theme in THEMES:
        timeline(theme, load)
        latency(theme, load)
        throughput(theme, transmit)
        scaling(theme, scale)
        rate_loss(theme, scale)
        architecture(theme)
        setup(theme)


if __name__ == "__main__":
    main()
