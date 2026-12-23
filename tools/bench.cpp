#include <IOKit/serial/ioss.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/ioctl.h>
#include <termios.h>
#include <thread>
#include <unistd.h>
#include <vector>

using Clock = std::chrono::steady_clock;

static double secondsSince(Clock::time_point start) { return std::chrono::duration<double>(Clock::now() - start).count(); }

static FILE *csv = nullptr;

static void record(const char *test, unsigned long baud, const char *condition, const std::string &port, const char *metric, double value) {
    if (csv != nullptr) fprintf(csv, "%s,%lu,%s,%s,%s,%.4f\n", test, baud, condition, port.c_str(), metric, value);
}

static std::string shortName(const std::string &path) { return path.substr(path.rfind('-') + 1); }

static double driverSeconds() {
    FILE *pipe = popen("ps -axo time=,command= | grep '[K]AIKAKU.CH338.dext' | head -1", "r");
    int minutes = 0;
    double seconds = 0;
    const bool found = pipe != nullptr && fscanf(pipe, "%d:%lf", &minutes, &seconds) == 2;
    if (pipe != nullptr) pclose(pipe);
    return found ? 60 * minutes + seconds : 0;
}

static std::vector<std::string> findPorts() {
    std::vector<std::string> paths;
    for (const char *pattern : {"/dev/cu.usbserial-CH348-*", "/dev/cu.usbserial-CH344-*", "/dev/cu.usbserial-CH9344-*"}) {
        glob_t found{};
        if (glob(pattern, 0, nullptr, &found) == 0)
            for (size_t i = 0; i < found.gl_pathc; ++i) paths.push_back(found.gl_pathv[i]);
        globfree(&found);
    }
    return paths;
}

static int openPort(const std::string &path, speed_t baud, bool hardwareFlow = false) {
    const int fd = open(path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return -1;
    termios settings{};
    tcgetattr(fd, &settings);
    cfmakeraw(&settings);
    settings.c_cflag |= CLOCAL | CREAD | (hardwareFlow ? CRTSCTS : 0);
    cfsetspeed(&settings, B115200);
    const bool ready = tcsetattr(fd, TCSANOW, &settings) == 0 && ioctl(fd, IOSSIOSPEED, &baud) == 0;
    if (ready && fcntl(fd, F_SETFL, 0) == 0) return fd;
    const int error = errno;
    close(fd);
    errno = error;
    return -1;
}

constexpr size_t kBufferedBytes = 48 * 1024;

struct Rate {
    double efficiency = 0;
    bool ok = false;
};

static Rate transmit(const std::string &path, speed_t baud, double seconds) {
    constexpr size_t kChunk = 512;
    const int fd = openPort(path, baud);
    if (fd < 0) return {};
    const uint8_t data[kChunk] = {0x55};
    const auto deadline = Clock::now() + std::chrono::duration<double>(kBufferedBytes * 10.0 / double(baud) + seconds);
    size_t sent = 0;
    size_t settledBytes = 0;
    Clock::time_point settledAt, last;
    bool ok = true;
    while (ok && Clock::now() < deadline) {
        ok = write(fd, data, kChunk) == ssize_t(kChunk);
        sent += kChunk;
        last = Clock::now();
        if (settledBytes == 0 && sent >= kBufferedBytes) {
            settledBytes = sent;
            settledAt = last;
        }
    }
    tcflush(fd, TCOFLUSH);
    close(fd);
    const double elapsed = std::chrono::duration<double>(last - settledAt).count();
    ok &= settledBytes != 0 && elapsed > 0;
    return {ok ? 100 * double(sent - settledBytes) * 10 / double(baud) / elapsed : 0, ok};
}

static void report(const char *label, std::vector<double> values, bool ok) {
    std::sort(values.begin(), values.end());
    printf("%-34s median %6.1f%%  min %6.1f%%  max %6.1f%% of line rate  n=%zu %s\n", label, values[values.size() / 2], values.front(),
           values.back(), values.size(), ok ? "ok" : "FAILED");
    fflush(stdout);
}

static bool measureTransmit(const std::vector<std::string> &ports, const std::vector<speed_t> &bauds, const char *label, int runs,
                            double seconds) {
    std::vector<double> values;
    bool ok = true;
    for (int run = 0; run < runs; ++run) {
        std::vector<Rate> rates(ports.size());
        std::vector<std::thread> threads;
        for (size_t i = 0; i < ports.size(); ++i)
            threads.emplace_back([&, i] { rates[i] = transmit(ports[i], bauds[i % bauds.size()], seconds); });
        for (auto &thread : threads) thread.join();
        for (size_t i = 0; i < rates.size(); ++i) {
            values.push_back(rates[i].efficiency);
            ok &= rates[i].ok;
            const unsigned long baud = bauds[i % bauds.size()];
            record("transmit", baud, std::to_string(ports.size()).c_str(), shortName(ports[i]), "percent", rates[i].efficiency);
        }
    }
    report(label, values, ok);
    return ok;
}

static bool verifyMixedSpeeds(const std::vector<std::string> &ports, int rounds) {
    const speed_t bauds[] = {921600, 2000000, 3000000, 4000000, 4500000, 5000000, 6000000};
    uint32_t random = 1;
    int wrong = 0;
    std::vector<double> values;
    for (int round = 0; round < rounds; ++round) {
        std::vector<Rate> rates(ports.size());
        std::vector<speed_t> chosen(ports.size());
        std::vector<std::thread> threads;
        for (size_t i = 0; i < ports.size(); ++i) {
            random = random * 1664525 + 1013904223;
            chosen[i] = bauds[(random >> 16) % 7];
            threads.emplace_back([&, i] { rates[i] = transmit(ports[i], chosen[i], 0.3); });
        }
        for (auto &thread : threads) thread.join();
        for (size_t i = 0; i < ports.size(); ++i) {
            values.push_back(rates[i].efficiency);
            if (rates[i].efficiency > 78 && rates[i].efficiency < 103) continue;
            ++wrong;
            printf("  %s at %lu ran at %.1f%%\n", ports[i].c_str(), (unsigned long)chosen[i], rates[i].efficiency);
        }
    }
    report("random speed on every port", values, wrong == 0);
    return wrong == 0;
}

static bool measureOpenClose(const std::vector<std::string> &ports, int rounds) {
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    const auto start = Clock::now();
    for (const auto &path : ports)
        threads.emplace_back([&, path] {
            for (int i = 0; i < rounds; ++i) {
                const int fd = openPort(path, i % 2 ? 9600 : 3000000);
                if (fd < 0 || write(fd, "x", 1) != 1) ++failures;
                if (fd >= 0) close(fd);
            }
        });
    for (auto &thread : threads) thread.join();
    printf("open, set speed, write, close: %zu cycles, %d failures, %.1f ms per cycle\n", ports.size() * size_t(rounds), failures.load(),
           1000 * secondsSince(start) / rounds);
    fflush(stdout);
    return failures == 0;
}

static bool measureSmallWrite(const std::string &path, int runs) {
    const int fd = openPort(path, 6000000);
    if (fd < 0) return false;
    std::vector<double> times;
    for (int i = 0; i < runs; ++i) {
        const auto start = Clock::now();
        if (write(fd, "x", 1) != 1 || tcdrain(fd) != 0) break;
        times.push_back(1e6 * secondsSince(start));
    }
    close(fd);
    if (times.size() != size_t(runs)) return false;
    std::sort(times.begin(), times.end());
    printf("1-byte write and drain at 6 Mbaud: median %.0f us, p99 %.0f us, n=%d\n", times[times.size() / 2], times[times.size() * 99 / 100],
           runs);
    fflush(stdout);
    return true;
}

static bool measureLoopback(const std::string &path, speed_t baud, double seconds) {
    const int fd = openPort(path, baud);
    if (fd < 0) return false;
    tcflush(fd, TCIOFLUSH);
    std::vector<uint8_t> out(size_t(baud / 10.0 * seconds)), in;
    uint32_t state = 0x12345678;
    for (auto &byte : out) {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        byte = uint8_t(state);
    }
    const auto start = Clock::now();
    std::thread writer([&] {
        for (size_t sent = 0; sent < out.size();) {
            const ssize_t written = write(fd, out.data() + sent, std::min<size_t>(out.size() - sent, 16384));
            if (written <= 0) return;
            sent += size_t(written);
        }
    });
    uint8_t chunk[16384];
    while (in.size() < out.size()) {
        pollfd waiting{fd, POLLIN, 0};
        if (poll(&waiting, 1, 1500) <= 0) break;
        const ssize_t count = read(fd, chunk, sizeof(chunk));
        if (count <= 0) break;
        in.insert(in.end(), chunk, chunk + count);
    }
    const double elapsed = secondsSince(start);
    writer.join();
    close(fd);
    const bool ok = in == out;
    const size_t firstBad = size_t(std::mismatch(in.begin(), in.end(), out.begin()).first - in.begin());
    printf("%s loopback at %lu: %zu of %zu bytes, first difference at %zu, %.1f%% of line rate %s\n", path.c_str(), (unsigned long)baud, in.size(), out.size(), firstBad,
           100 * (double(in.size()) * 10 / baud) / elapsed, ok ? "ok" : in.empty() ? "no jumper" : "FAILED");
    fflush(stdout);
    return ok;
}

static bool measureRoundTrip(const std::string &path, speed_t baud, int runs) {
    const int fd = openPort(path, baud);
    if (fd < 0) return false;
    tcflush(fd, TCIOFLUSH);
    std::vector<double> times;
    for (int i = 0; i < runs; ++i) {
        const uint8_t out = uint8_t(i);
        uint8_t in = 0;
        const auto start = Clock::now();
        pollfd waiting{fd, POLLIN, 0};
        if (write(fd, &out, 1) != 1 || poll(&waiting, 1, 500) != 1 || read(fd, &in, 1) != 1 || in != out) break;
        times.push_back(1e6 * secondsSince(start));
    }
    close(fd);
    if (times.size() != size_t(runs)) return false;
    std::sort(times.begin(), times.end());
    printf("1-byte round trip at %lu: median %.0f us, p99 %.0f us, max %.0f us, n=%d\n", (unsigned long)baud, times[times.size() / 2],
           times[times.size() * 99 / 100], times.back(), runs);
    fflush(stdout);
    return true;
}

struct Sequence {
    uint32_t state = 0x12345678;
    uint8_t next() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return uint8_t(state);
    }
};

static void closeNow(int fd) {
    fcntl(fd, F_SETFL, O_NONBLOCK);
    close(fd);
}

class Flood {
public:
    explicit Flood(const std::vector<std::string> &paths) : counts_(paths.size()) {
        for (size_t i = 0; i < paths.size(); ++i)
            threads_.emplace_back([this, i, path = paths[i]] {
                const int fd = openPort(path, 6000000);
                if (fd < 0) return;
                uint8_t data[4096];
                memset(data, 0x55, sizeof(data));
                while (running_) {
                    const ssize_t written = write(fd, data, sizeof(data));
                    if (written <= 0) break;
                    counts_[i] += size_t(written);
                }
                tcflush(fd, TCOFLUSH);
                closeNow(fd);
            });
        if (!paths.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    ~Flood() {
        running_ = false;
        for (auto &thread : threads_) thread.join();
    }
    std::vector<size_t> counts() const { return {counts_.begin(), counts_.end()}; }

private:
    std::atomic<bool> running_{true};
    std::vector<std::atomic<size_t>> counts_;
    std::vector<std::thread> threads_;
};

struct Stream {
    size_t received = 0;
    size_t wrong = 0;
    size_t sent = 0;
    double seconds = 0;
    std::vector<size_t> windows;
};

static Stream checkStream(const std::string &path, speed_t baud, double seconds, Clock::time_point origin) {
    Stream result;
    const int fd = openPort(path, baud);
    if (fd < 0) return result;
    tcflush(fd, TCIOFLUSH);
    const size_t total = size_t(baud / 10.0 * seconds * 0.9);
    const auto start = Clock::now();
    std::thread writer([&] {
        Sequence sequence;
        uint8_t data[4096];
        while (result.sent < total) {
            const size_t size = std::min(sizeof(data), total - result.sent);
            for (size_t i = 0; i < size; ++i) data[i] = sequence.next();
            for (size_t done = 0; done < size;) {
                const ssize_t written = write(fd, data + done, size - done);
                if (written <= 0) return;
                done += size_t(written);
            }
            result.sent += size;
        }
    });
    Sequence expected;
    uint8_t data[16384];
    Clock::time_point last = start;
    while (result.received < total) {
        pollfd waiting{fd, POLLIN, 0};
        if (poll(&waiting, 1, 5000) <= 0) break;
        const ssize_t count = read(fd, data, sizeof(data));
        if (count <= 0) break;
        last = Clock::now();
        for (ssize_t i = 0; i < count; ++i) result.wrong += data[i] != expected.next();
        result.received += size_t(count);
        const size_t window = size_t(10 * std::chrono::duration<double>(last - origin).count());
        if (result.windows.size() <= window) result.windows.resize(window + 1);
        result.windows[window] += size_t(count);
    }
    writer.join();
    closeNow(fd);
    result.seconds = std::chrono::duration<double>(last - start).count();
    return result;
}

static std::vector<double> roundTrips(const std::string &path, speed_t baud, int runs) {
    std::vector<double> times;
    const int fd = openPort(path, baud);
    if (fd < 0) return times;
    tcflush(fd, TCIOFLUSH);
    for (int i = 0; i < runs; ++i) {
        const uint8_t out = uint8_t(i);
        uint8_t in = 0;
        const auto start = Clock::now();
        pollfd waiting{fd, POLLIN, 0};
        if (write(fd, &out, 1) != 1 || poll(&waiting, 1, 500) != 1 || read(fd, &in, 1) != 1 || in != out) break;
        times.push_back(1e6 * secondsSince(start));
    }
    close(fd);
    return times;
}

static bool soak(const std::vector<std::string> &checked, const std::vector<std::string> &others, double seconds) {
    Flood flood(others);
    const auto origin = Clock::now();
    std::vector<Stream> streams(checked.size());
    std::vector<std::thread> threads;
    for (size_t i = 0; i < checked.size(); ++i) threads.emplace_back([&, i] { streams[i] = checkStream(checked[i], 6000000, seconds, origin); });
    for (auto &thread : threads) thread.join();
    size_t sent = 0;
    for (const size_t count : flood.counts()) sent += count;
    bool ok = true;
    for (size_t i = 0; i < checked.size(); ++i) {
        const bool intact = streams[i].received == streams[i].sent && streams[i].wrong == 0 && streams[i].sent != 0;
        printf("soak %s: %zu of %zu bytes, %zu wrong, %.1f s %s\n", shortName(checked[i]).c_str(), streams[i].received, streams[i].sent,
               streams[i].wrong, streams[i].seconds, intact ? "ok" : "FAILED");
        ok &= intact;
    }
    printf("soak: the other ports sent %.1f MB\n", double(sent) / 1e6);
    return ok;
}

static bool measureScaling(const std::vector<std::string> &ports, size_t limit, int runs) {
    bool ok = true;
    for (int run = 0; run < runs; ++run) {
        for (size_t count = 1; count <= limit; ++count) {
            const double cpu = driverSeconds();
            const auto start = Clock::now();
            std::vector<Stream> streams(count);
            std::vector<std::thread> threads;
            for (size_t i = 0; i < count; ++i) threads.emplace_back([&, i] { streams[i] = checkStream(ports[i], 6000000, 2, start); });
            for (auto &thread : threads) thread.join();
            const double cpuPercent = 100 * (driverSeconds() - cpu) / secondsSince(start);
            double total = 0, slowest = 1e9;
            size_t wrong = 0;
            bool intact = true;
            const std::string condition = std::to_string(count);
            for (size_t i = 0; i < count; ++i) {
                const double rate = double(streams[i].received) / streams[i].seconds;
                total += rate;
                slowest = std::min(slowest, rate);
                wrong += streams[i].wrong;
                intact &= streams[i].received == streams[i].sent && streams[i].wrong == 0 && streams[i].sent != 0;
                record("scale", 6000000, condition.c_str(), shortName(ports[i]), "rate", rate);
                record("scale", 6000000, condition.c_str(), shortName(ports[i]), "bytes", double(streams[i].received));
                record("scale", 6000000, condition.c_str(), shortName(ports[i]), "wrong", double(streams[i].wrong));
            }
            record("scale", 6000000, condition.c_str(), "driver", "cpu", cpuPercent);
            printf("%zu ports, both ways: %.2f MB/s each way, slowest port %.1f%% of line rate, %zu wrong, driver CPU %.0f%% %s\n", count,
                   total / 1e6, slowest / 6000, wrong, cpuPercent, intact ? "ok" : "FAILED");
            ok &= intact;
        }
    }
    return ok;
}

static bool measureUnderLoad(const std::vector<std::string> &checked, const std::vector<std::string> &others) {
    constexpr int kRuns = 1000;
    bool ok = true;
    for (speed_t baud : {115200, 921600, 6000000}) {
        for (const bool loaded : {false, true}) {
            const char *condition = loaded ? "loaded" : "idle";
            Flood flood(loaded ? others : std::vector<std::string>{});
            const auto before = flood.counts();
            const double cpu = driverSeconds();
            const auto start = Clock::now();
            std::vector<Stream> streams(checked.size());
            std::vector<std::thread> threads;
            for (size_t i = 0; i < checked.size(); ++i)
                threads.emplace_back([&, i] { streams[i] = checkStream(checked[i], baud, 3, start); });
            for (auto &thread : threads) thread.join();
            const double elapsed = secondsSince(start);
            const auto after = flood.counts();
            const double cpuPercent = 100 * (driverSeconds() - cpu) / elapsed;
            threads.clear();
            std::vector<std::vector<double>> times(checked.size());
            for (size_t i = 0; i < checked.size(); ++i) threads.emplace_back([&, i] { times[i] = roundTrips(checked[i], baud, kRuns); });
            for (auto &thread : threads) thread.join();
            for (size_t i = 0; i < checked.size(); ++i) {
                const auto &stream = streams[i];
                const std::string name = shortName(checked[i]);
                const bool intact = stream.sent != 0 && stream.received == stream.sent && stream.wrong == 0;
                const double percent = stream.seconds > 0 ? 100.0 * double(stream.received) * 10 / double(baud) / stream.seconds : 0;
                auto sorted = times[i];
                std::sort(sorted.begin(), sorted.end());
                const bool answered = sorted.size() == size_t(kRuns);
                printf("%7lu baud, others %-7s %s: %zu of %zu bytes, %zu wrong, %.1f%% of line rate; ", (unsigned long)baud, condition,
                       name.c_str(), stream.received, stream.sent, stream.wrong, percent);
                if (answered) printf("round trip median %.0f us, p99 %.0f us, max %.0f us", sorted[kRuns / 2], sorted[kRuns * 99 / 100], sorted.back());
                printf(" %s\n", intact && answered ? "ok" : "FAILED");
                record("load", baud, condition, name, "percent", percent);
                record("load", baud, condition, name, "bytes", double(stream.received));
                record("load", baud, condition, name, "wrong", double(stream.wrong + stream.sent - stream.received));
                for (const double time : times[i]) record("roundtrip", baud, condition, name, "us", time);
                ok &= intact && answered;
            }
            for (size_t i = 0; i < after.size(); ++i) {
                const double percent = 100.0 * double(after[i] - before[i]) * 10 / 6000000 / elapsed;
                printf("%s%s %.1f%%", i == 0 ? "        others at 6000000: " : ", ", shortName(others[i]).c_str(), percent);
                record("load", baud, condition, shortName(others[i]), "percent", percent);
                ok &= percent > 80;
            }
            printf("%sdriver CPU %.0f%% of one core\n", after.empty() ? "        " : "; ", cpuPercent);
            record("load", baud, condition, "driver", "cpu", cpuPercent);
            fflush(stdout);
        }
    }
    const auto origin = Clock::now();
    std::vector<Stream> streams(checked.size());
    std::vector<std::thread> threads;
    for (size_t i = 0; i < checked.size(); ++i) threads.emplace_back([&, i] { streams[i] = checkStream(checked[i], 6000000, 9, origin); });
    std::this_thread::sleep_until(origin + std::chrono::milliseconds(2800));
    size_t flooded = 0;
    double on = 0, off = 0;
    {
        Flood flood(others);
        on = secondsSince(origin) - 0.2;
        std::vector<size_t> previous = flood.counts();
        for (int window = 30; window < 60; ++window) {
            std::this_thread::sleep_until(origin + std::chrono::milliseconds(100 * (window + 1)));
            const auto counts = flood.counts();
            for (size_t i = 0; i < counts.size(); ++i) {
                record("timeline", (unsigned long)window, "loaded", shortName(others[i]), "bytes", double(counts[i] - previous[i]));
                flooded += counts[i] - previous[i];
            }
            previous = counts;
        }
        off = secondsSince(origin);
    }
    for (auto &thread : threads) thread.join();
    for (size_t i = 0; i < checked.size(); ++i) {
        const bool intact = streams[i].received == streams[i].sent && streams[i].wrong == 0 && streams[i].sent != 0;
        printf("timeline %s: %zu bytes in %.2f s, %zu wrong %s\n", shortName(checked[i]).c_str(), streams[i].received, streams[i].seconds,
               streams[i].wrong, intact ? "ok" : "FAILED");
        for (size_t window = 0; window < streams[i].windows.size(); ++window)
            record("timeline", window, "checked", shortName(checked[i]), "bytes", double(streams[i].windows[window]));
        ok &= intact;
    }
    printf("timeline load: on at %.2f s, off at %.2f s, %.2f MB/s\n", on, off, double(flooded) / 3e6);
    for (size_t i = 0; i < checked.size(); ++i) record("timeline", 0, "checked", shortName(checked[i]), "wrong", double(streams[i].wrong));
    record("timeline", 0, "loaded", "all", "on", on);
    record("timeline", 0, "loaded", "all", "off", off);
    return ok;
}

static bool requestPower(const std::string &path, unsigned long request) {
    const int fd = open(path.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return false;
    const bool sent = ioctl(fd, IOSSDATALAT, &request) == 0;
    closeNow(fd);
    return sent;
}

static double sleptSeconds() {
    return double(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9;
}

static bool streamThroughSleep(const std::vector<std::string> &ports, const std::vector<speed_t> &bauds, double seconds, int cycles) {
    const double slept = sleptSeconds();
    const auto origin = Clock::now();
    std::vector<Stream> streams(ports.size());
    std::vector<std::thread> threads;
    for (size_t i = 0; i < ports.size(); ++i)
        threads.emplace_back([&, i] { streams[i] = checkStream(ports[i], bauds[i % bauds.size()], seconds, origin); });
    bool ok = true;
    for (int cycle = 0; cycle < cycles; ++cycle) {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        ok &= requestPower(ports[0], 0xfffffffe);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        ok &= requestPower(ports[0], 0xfffffffd);
    }
    for (auto &thread : threads) thread.join();
    for (size_t i = 0; i < ports.size(); ++i) {
        const auto &stream = streams[i];
        const speed_t baud = bauds[i % bauds.size()];
        const double percent = stream.seconds > 0 ? 1000.0 * double(stream.received) / double(baud) / stream.seconds : 0;
        const bool intact = stream.sent != 0 && stream.received == stream.sent && stream.wrong == 0 && (cycles == 0 || percent > 50);
        printf("sleep %s at %lu: %zu of %zu bytes, %zu wrong, %.0f%% of line rate %s\n", shortName(ports[i]).c_str(), (unsigned long)baud,
               stream.received, stream.sent, stream.wrong, percent, intact ? "ok" : "FAILED");
        ok &= intact;
    }
    printf("sleep: %d simulated, the Mac itself slept %.0f s, %s\n", cycles, std::max(0.0, sleptSeconds() - slept), ok ? "ok" : "FAILED");
    fflush(stdout);
    return ok;
}

int main(int argc, char **argv) {
    const auto ports = findPorts();
    printf("%zu ports\n", ports.size());
    if (ports.empty()) return 1;
    const std::string mode = argc > 1 ? argv[1] : "transmit";
    bool ok = true;
    if (const char *path = getenv("BENCH_CSV"); path != nullptr) {
        csv = fopen(path, "w");
        if (csv == nullptr) return 1;
        fputs("test,baud,condition,port,metric,value\n", csv);
    }
    if (mode == "load" || mode == "soak") {
        std::vector<std::string> checked, others;
        for (size_t i = 0; i < ports.size(); ++i) {
            bool isChecked = false;
            for (int arg = 2; arg < argc; ++arg) isChecked |= size_t(atoi(argv[arg])) == i;
            (isChecked ? checked : others).push_back(ports[i]);
        }
        if (checked.empty()) return 2;
        ok = mode == "load" ? measureUnderLoad(checked, others) : soak(checked, others, 100);
    } else if (mode == "loopback") {
        std::vector<std::string> wired;
        for (int i = 2; i < argc; ++i)
            if (const size_t index = size_t(atoi(argv[i])); index < ports.size()) wired.push_back(ports[index]);
        if (wired.empty()) wired = ports;
        ok &= measureRoundTrip(wired[0], 115200, 300);
        ok &= measureRoundTrip(wired[0], 6000000, 1000);
        for (speed_t baud : {9600, 115200, 921600, 2000000, 3000000, 4500000, 6000000}) {
            std::atomic<bool> all{true};
            std::vector<std::thread> threads;
            for (const auto &path : wired) threads.emplace_back([&, path] { if (!measureLoopback(path, baud, 1)) all = false; });
            for (auto &thread : threads) thread.join();
            ok &= all;
        }
    } else if (mode == "scale") {
        ok = measureScaling(ports, argc > 2 ? std::min(size_t(atoi(argv[2])), ports.size()) : ports.size(), argc > 3 ? atoi(argv[3]) : 10);
    } else if (mode == "sleep" && argc > 2) {
        ok = streamThroughSleep(ports, {115200, 921600, 2000000, 3000000}, atof(argv[2]), 0);
    } else if (mode == "sleep") {
        ok &= streamThroughSleep(ports, {6000000}, 4, 4);
        ok &= streamThroughSleep(ports, {115200}, 4, 4);
        ok &= streamThroughSleep(ports, {115200, 921600, 2000000, 3000000}, 4, 4);
        ok &= streamThroughSleep(ports, {9600, 6000000, 115200}, 5, 2);
    } else if (mode == "speeds") {
        ok = verifyMixedSpeeds(ports, 12);
    } else if (mode == "flow") {
        const int fd = openPort(ports[0], 921600, true);
        if (fd < 0) return 1;
        const auto accepted = [fd](double seconds) {
            const uint8_t data[512] = {0x55};
            size_t total = 0;
            for (const auto start = Clock::now(); secondsSince(start) < seconds;) {
                const ssize_t written = write(fd, data, sizeof(data));
                if (written > 0) total += size_t(written);
                else std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return total;
        };
        fcntl(fd, F_SETFL, O_NONBLOCK);
        int modem = 0;
        ioctl(fd, TIOCMGET, &modem);
        accepted(0.5);
        const size_t withFlow = accepted(0.3);
        termios settings{};
        tcgetattr(fd, &settings);
        settings.c_cflag &= ~tcflag_t(CRTSCTS);
        speed_t baud = 921600;
        ok = tcsetattr(fd, TCSANOW, &settings) == 0 && ioctl(fd, IOSSIOSPEED, &baud) == 0;
        accepted(0.5);
        const size_t withoutFlow = accepted(0.3);
        const bool clear = (modem & TIOCM_CTS) != 0;
        printf("CTS %s: %zu bytes in 0.3 s with flow control, %zu without\n", clear ? "on" : "off", withFlow, withoutFlow);
        ok &= withoutFlow > 20000 && (clear ? withFlow > 20000 : withFlow == 0);
        tcflush(fd, TCOFLUSH);
        close(fd);
    } else {
        ok &= measureOpenClose(ports, 20);
        ok &= measureSmallWrite(ports[0], 500);
        for (speed_t baud : {921600, 2000000, 6000000}) {
            char label[64];
            snprintf(label, sizeof(label), "1 port at %lu", (unsigned long)baud);
            ok &= measureTransmit({ports[0]}, {baud}, label, 5, 0.5);
            snprintf(label, sizeof(label), "%zu ports at %lu", ports.size(), (unsigned long)baud);
            ok &= measureTransmit(ports, {baud}, label, 5, 0.5);
        }
        ok &= measureTransmit(ports, {115200}, "all ports at 115200", 1, 4);
        ok &= measureTransmit({ports[0], ports[2], ports[4], ports[6]}, {6000000}, "4 ports at 6000000", 5, 0.5);
    }
    if (csv != nullptr) fclose(csv);
    return ok ? 0 : 1;
}
