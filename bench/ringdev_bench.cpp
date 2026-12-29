// Throughput of read()/write() against the mapped rings.
//   ringdev_bench [--markdown] [--ms N] [--trials N] [--ring BYTES] [--chunk BYTES]
//
// Both methods use the same rings, the same engine and the same user-space work:
// every received word is summed and checked, every sent word is generated. The
// only difference is how the data crosses the kernel boundary.
#include <sched.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "ringdev.hpp"

namespace {

using Clock = std::chrono::steady_clock;
using ringdev::Device;

constexpr int kUserCpu = 1, kEngineCpu = 2;

void fill(std::byte* p, std::uint64_t pos, std::size_t n) {
    auto* words = reinterpret_cast<std::uint64_t*>(p);
    for (std::size_t i = 0; i < n / 8; ++i) words[i] = pos / 8 + i;
}

void verify(const std::byte* p, std::uint64_t pos, std::size_t n) {
    const auto* words = reinterpret_cast<const std::uint64_t*>(p);
    const std::uint64_t count = n / 8;
    std::uint64_t sum = 0;
    for (std::size_t i = 0; i < count; ++i) sum += words[i];
    if (sum != count * (pos / 8) + count * (count - 1) / 2) throw std::runtime_error("bad data");
}

// Each of these moves up to `chunk` bytes and returns how many it moved.
std::size_t rx_read(Device& dev, std::vector<std::byte>& buf, std::uint64_t pos) {
    const ssize_t n = ::read(dev.fd(), buf.data(), buf.size());
    ringdev::check(static_cast<int>(n), "read");
    verify(buf.data(), pos, static_cast<std::size_t>(n));
    return static_cast<std::size_t>(n);
}

std::size_t rx_mmap(Device& dev, std::vector<std::byte>& buf, std::uint64_t pos) {
    const auto data = dev.rx_peek();
    if (data.empty()) {
        dev.wait(POLLIN);
        return 0;
    }
    const std::size_t n = std::min(data.size(), buf.size());
    verify(data.data(), pos, n);
    dev.rx_advance(n);
    return n;
}

std::size_t tx_write(Device& dev, std::vector<std::byte>& buf, std::uint64_t pos) {
    fill(buf.data(), pos, buf.size());
    for (std::size_t done = 0; done < buf.size();) {
        const ssize_t n = ::write(dev.fd(), buf.data() + done, buf.size() - done);
        ringdev::check(static_cast<int>(n), "write");
        done += static_cast<std::size_t>(n);
    }
    return buf.size();
}

std::size_t tx_mmap(Device& dev, std::vector<std::byte>& buf, std::uint64_t pos) {
    const auto space = dev.tx_reserve();
    if (space.empty()) {
        dev.wait(POLLOUT);
        return 0;
    }
    const std::size_t n = std::min(space.size(), buf.size());
    fill(space.data(), pos, n);
    dev.tx_commit(n);
    return n;
}

using Transfer = std::size_t (*)(Device&, std::vector<std::byte>&, std::uint64_t);

// GB/s over `duration`, after a warm-up of a quarter of it.
double measure(Transfer transfer, ringdev_mode mode, std::uint32_t ring, std::size_t chunk,
               Clock::duration duration) {
    Device dev(ring);
    std::vector<std::byte> buf(chunk);
    dev.start(mode, kEngineCpu);

    std::uint64_t pos = 0;
    const auto run_for = [&](Clock::duration d) {
        const std::uint64_t from = pos;
        const auto start = Clock::now();
        auto now = start;
        while (now - start < d) {
            // Look at the clock once per 64 KiB, not once per small chunk.
            for (const std::uint64_t stop = pos + 65536; pos < stop;) {
                pos += transfer(dev, buf, pos);
            }
            now = Clock::now();
        }
        return static_cast<double>(pos - from) / 1e9 /
               std::chrono::duration<double>(now - start).count();
    };
    run_for(duration / 4);
    const double result = run_for(duration);
    if (dev.stats().data_errors) throw std::runtime_error("the engine received bad data");
    return result;
}

double median(std::vector<double> v) {
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

}  // namespace

int main(int argc, char** argv) {
    bool markdown = false;
    int ms = 100, trials = 7;
    std::uint32_t ring = 1 << 20;
    std::vector<std::size_t> chunks{64, 256, 1024, 4096, 16384, 65536, 262144};
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool has_value = i + 1 < argc;
        if (arg == "--markdown") markdown = true;
        else if (arg == "--ms" && has_value) ms = std::max(1, std::atoi(argv[++i]));
        else if (arg == "--trials" && has_value) trials = std::max(1, std::atoi(argv[++i]));
        else if (arg == "--ring" && has_value)
            ring = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 0));
        else if (arg == "--chunk" && has_value) {
            chunks = {std::strtoul(argv[++i], nullptr, 0)};
            if (chunks[0] == 0 || chunks[0] % 8 || chunks[0] > ring) {
                std::cerr << "error: the chunk must be a multiple of 8 and fit in the ring\n";
                return 2;
            }
        } else {
            std::cerr << "usage: ringdev_bench [--markdown] [--ms N] [--trials N] [--ring BYTES]\n"
                         "                     [--chunk BYTES]\n";
            return 2;
        }
    }
    try {
        cpu_set_t cpus;
        CPU_ZERO(&cpus);
        CPU_SET(kUserCpu, &cpus);
        ringdev::check(sched_setaffinity(0, sizeof cpus, &cpus), "pin to CPU (needs 3 CPUs)");

        struct Direction {
            const char *name, *copy_name;
            ringdev_mode mode;
            Transfer copy, mapped;
        };
        const Direction directions[] = {
            {"kernel to user", "read()", RINGDEV_MODE_SOURCE, rx_read, rx_mmap},
            {"user to kernel", "write()", RINGDEV_MODE_SINK, tx_write, tx_mmap},
        };
        for (const auto& d : directions) {
            if (markdown)
                std::printf("\n**%s**\n\n| Chunk | %s GB/s | mmap GB/s | Speedup |\n"
                            "|---:|---:|---:|---:|\n", d.name, d.copy_name);
            else
                std::printf("\n%s\n%10s %14s %14s %9s\n", d.name, "chunk", d.copy_name, "mmap",
                            "speedup");
            for (const std::size_t chunk : chunks) {
                // Interleaved, so that slow drift affects both methods equally.
                std::vector<double> copy, mapped;
                for (int t = 0; t < trials; ++t) {
                    const std::chrono::milliseconds duration(ms);
                    copy.push_back(measure(d.copy, d.mode, ring, chunk, duration));
                    mapped.push_back(measure(d.mapped, d.mode, ring, chunk, duration));
                }
                const double c = median(copy), m = median(mapped);
                std::printf(markdown ? "| %zu | %.2f | %.2f | %.1fx |\n"
                                     : "%10zu %9.2f GB/s %9.2f GB/s %8.2fx\n",
                            chunk, c, m, m / c);
                std::fflush(stdout);
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}
