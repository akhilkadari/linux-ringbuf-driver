// Tests against the loaded driver. Run as root: `make test`.
#include <pthread.h>
#include <signal.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ringdev.hpp"

namespace {

using ringdev::Device;
constexpr std::uint32_t kRing = 64 * 1024;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond))                                                                 \
            throw std::runtime_error(std::string(__FILE__) + ":" +                   \
                                     std::to_string(__LINE__) + ": " #cond);         \
    } while (0)
#define CHECK_ERRNO(call, expected)       \
    do {                                  \
        errno = 0;                        \
        CHECK((call) < 0);                \
        CHECK(errno == (expected));       \
    } while (0)

int map_errno(int fd, std::uint64_t offset, std::size_t length, int prot, int flags = MAP_SHARED) {
    void* p = mmap(nullptr, length, prot, flags, fd, static_cast<off_t>(offset));
    if (p == MAP_FAILED) return errno;
    munmap(p, length);
    return 0;
}

std::byte pattern_byte(std::uint64_t pos) {
    const std::uint64_t word = pos / 8;
    return reinterpret_cast<const std::byte*>(&word)[pos % 8];
}

void setup_is_validated() {
    const ringdev::Fd fd(open("/dev/ringdev", O_RDWR));
    char byte = 0;
    CHECK(fd.get() >= 0);
    CHECK_ERRNO(read(fd.get(), &byte, 1), ENXIO);
    CHECK_ERRNO(write(fd.get(), &byte, 1), ENXIO);
    CHECK_ERRNO(ioctl(fd.get(), RINGDEV_IOC_KICK), ENXIO);
    CHECK(map_errno(fd.get(), RINGDEV_OFF_KERNEL_PAGE, 4096, PROT_READ) == ENXIO);
    for (std::uint32_t size : {0u, 1u, 100u, 3u << 16, RINGDEV_MAX_RING_SIZE * 2}) {
        const ringdev_setup bad{size, 0};
        CHECK_ERRNO(ioctl(fd.get(), RINGDEV_IOC_SETUP, &bad), EINVAL);
    }
    const ringdev_setup reserved{kRing, 1}, good{kRing, 0};
    CHECK_ERRNO(ioctl(fd.get(), RINGDEV_IOC_SETUP, &reserved), EINVAL);
    CHECK_ERRNO(ioctl(fd.get(), RINGDEV_IOC_SETUP, nullptr), EFAULT);
    CHECK(ioctl(fd.get(), RINGDEV_IOC_SETUP, &good) == 0);
    CHECK_ERRNO(ioctl(fd.get(), RINGDEV_IOC_SETUP, &good), EBUSY);
    CHECK_ERRNO(ioctl(fd.get(), _IO(RINGDEV_IOC_MAGIC, 99)), ENOTTY);
}

void start_is_validated() {
    Device dev(kRing);
    for (const ringdev_start bad : {ringdev_start{3, -1}, {0, -2}, {0, 1 << 20}}) {
        CHECK_ERRNO(ioctl(dev.fd(), RINGDEV_IOC_START, &bad), EINVAL);
    }
    dev.start(RINGDEV_MODE_SOURCE);
    const ringdev_start again{0, -1};
    CHECK_ERRNO(ioctl(dev.fd(), RINGDEV_IOC_START, &again), EBUSY);
}

void mappings_are_protected() {
    Device dev(kRing);
    const int fd = dev.fd(), rw = PROT_READ | PROT_WRITE;
    CHECK(map_errno(fd, RINGDEV_OFF_KERNEL_PAGE, 4096, rw) == EPERM);
    CHECK(map_errno(fd, RINGDEV_OFF_RX_DATA, 2 * kRing, rw) == EPERM);
    CHECK(map_errno(fd, RINGDEV_OFF_RX_DATA, kRing, PROT_READ) == EINVAL);
    CHECK(map_errno(fd, RINGDEV_OFF_RX_DATA, 4 * kRing, PROT_READ) == EINVAL);
    CHECK(map_errno(fd, RINGDEV_OFF_TX_DATA, 2 * kRing, rw, MAP_PRIVATE) == EINVAL);
    CHECK(map_errno(fd, 0x5000000, 4096, PROT_READ) == EINVAL);
    // A read-only mapping cannot be upgraded later.
    void* p = mmap(nullptr, 2 * kRing, PROT_READ, MAP_SHARED, fd, RINGDEV_OFF_RX_DATA);
    CHECK(p != MAP_FAILED);
    CHECK_ERRNO(mprotect(p, 2 * kRing, rw), EACCES);
    munmap(p, 2 * kRing);
}

void source_through_read() {
    Device dev(kRing);
    dev.start(RINGDEV_MODE_SOURCE);
    std::mt19937 rng(1);
    std::vector<std::byte> buf(kRing);
    for (std::uint64_t pos = 0; pos < 20 * kRing;) {
        const ssize_t n = read(dev.fd(), buf.data(), 1 + rng() % buf.size());
        CHECK(n > 0);
        for (ssize_t i = 0; i < n; ++i) CHECK(buf[i] == pattern_byte(pos + i));
        pos += n;
    }
}

void source_through_mmap() {
    Device dev(kRing);
    dev.start(RINGDEV_MODE_SOURCE);
    std::mt19937 rng(2);
    for (std::uint64_t pos = 0; pos < 20 * kRing;) {
        const auto data = dev.rx_peek();
        if (data.empty()) {
            CHECK(dev.wait(POLLIN, 5000) & POLLIN);
            continue;
        }
        const std::size_t n = 1 + rng() % data.size();
        for (std::size_t i = 0; i < n; ++i) CHECK(data[i] == pattern_byte(pos + i));
        dev.rx_advance(n);
        pos += n;
    }
}

void await_tx_bytes(Device& dev, std::uint64_t bytes) {
    for (int i = 0; dev.stats().tx_bytes < bytes; ++i) {
        CHECK(i < 5000);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void sink_checks_both_paths() {
    for (const bool use_mmap : {false, true}) {
        for (const bool corrupt : {false, true}) {
            Device dev(kRing);
            dev.start(RINGDEV_MODE_SINK);
            constexpr std::size_t kTotal = 20 * kRing;
            std::vector<std::byte> data(kTotal);
            for (std::size_t i = 0; i < kTotal; ++i) data[i] = pattern_byte(i);
            if (corrupt) data[kTotal / 2] ^= std::byte{1};

            for (std::size_t pos = 0; pos < kTotal;) {
                std::size_t n = std::min<std::size_t>(kTotal - pos, 5001);
                if (use_mmap) {
                    const auto space = dev.tx_reserve();
                    if (space.empty()) {
                        CHECK(dev.wait(POLLOUT, 5000) & POLLOUT);
                        continue;
                    }
                    n = std::min(n, space.size());
                    std::memcpy(space.data(), &data[pos], n);
                    dev.tx_commit(n);
                } else {
                    const ssize_t written = write(dev.fd(), &data[pos], n);
                    CHECK(written > 0);
                    n = static_cast<std::size_t>(written);
                }
                pos += n;
            }
            await_tx_bytes(dev, kTotal);
            CHECK(dev.stats().data_errors == (corrupt ? 1 : 0));
        }
    }
}

// Random bytes go out through one interface and return through the other, with the
// smallest ring so that both sides constantly block and wrap.
void loopback_preserves_data() {
    std::mt19937_64 rng(3);
    std::vector<std::byte> out(3 << 20), in;
    for (auto& b : out) b = static_cast<std::byte>(rng());

    for (const bool tx_mmap : {false, true}) {
        Device dev(static_cast<std::uint32_t>(sysconf(_SC_PAGESIZE)));
        dev.start(RINGDEV_MODE_LOOPBACK);
        in.clear();
        std::thread sender([&] {
            for (std::size_t pos = 0; pos < out.size();) {
                std::size_t n = std::min<std::size_t>(out.size() - pos, 777);
                if (tx_mmap) {
                    const auto space = dev.tx_reserve();
                    if (space.empty()) {
                        dev.wait(POLLOUT, 1000);
                        continue;
                    }
                    n = std::min(n, space.size());
                    std::memcpy(space.data(), &out[pos], n);
                    dev.tx_commit(n);
                    pos += n;
                } else {
                    const ssize_t written = write(dev.fd(), &out[pos], n);
                    if (written <= 0) return;  // the receiver will time out
                    pos += static_cast<std::size_t>(written);
                }
            }
        });
        bool timeout = false;
        while (in.size() < out.size() && !timeout) {
            if (tx_mmap) {
                std::byte buf[1000];
                timeout = !(dev.wait(POLLIN, 5000) & POLLIN);
                const ssize_t n = timeout ? 0 : read(dev.fd(), buf, sizeof buf);
                in.insert(in.end(), buf, buf + std::max<ssize_t>(n, 0));
            } else {
                const auto data = dev.rx_peek();
                if (data.empty()) {
                    timeout = !(dev.wait(POLLIN, 5000) & POLLIN);
                    continue;
                }
                in.insert(in.end(), data.begin(), data.end());
                dev.rx_advance(data.size());
            }
        }
        if (timeout) dev.stop();  // unblocks the sender
        sender.join();
        CHECK(!timeout);
        CHECK(in == out);
    }
}

void nonblocking_and_stop() {
    Device dev(kRing, O_NONBLOCK);
    std::vector<char> buf(kRing);
    CHECK_ERRNO(write(dev.fd(), buf.data(), 8), EPIPE);  // not started
    CHECK(read(dev.fd(), buf.data(), 8) == 0);

    dev.start(RINGDEV_MODE_LOOPBACK);
    CHECK_ERRNO(read(dev.fd(), buf.data(), 8), EAGAIN);
    CHECK(dev.wait(POLLIN, 10) == 0);
    // Nobody reads: RX fills up, then TX, then writes must stop.
    std::size_t total = 0;
    for (int idle = 0; idle < 20;) {
        const ssize_t n = write(dev.fd(), buf.data(), buf.size());
        if (n > 0) {
            total += static_cast<std::size_t>(n);
            idle = 0;
        } else {
            CHECK(errno == EAGAIN);
            ++idle;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    CHECK(total == 2 * kRing);

    // After a stop the received data can be drained, followed by end of file.
    dev.stop();
    CHECK_ERRNO(write(dev.fd(), buf.data(), 8), EPIPE);
    CHECK(read(dev.fd(), buf.data(), buf.size()) == static_cast<ssize_t>(kRing));
    CHECK(read(dev.fd(), buf.data(), buf.size()) == 0);
    CHECK(dev.wait(POLLIN, 0) & POLLHUP);
    dev.start(RINGDEV_MODE_SOURCE);  // and the device can be started again
    CHECK(dev.wait(POLLIN, 5000) & POLLIN);
}

void blocked_read_is_interruptible() {
    Device dev(kRing);
    dev.start(RINGDEV_MODE_LOOPBACK);
    struct sigaction action{};
    action.sa_handler = [](int) {};  // no SA_RESTART
    sigaction(SIGUSR1, &action, nullptr);
    ssize_t result = 0;
    int error = 0;
    std::thread reader([&] {
        char c;
        result = read(dev.fd(), &c, 1);
        error = errno;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    pthread_kill(reader.native_handle(), SIGUSR1);
    reader.join();
    CHECK(result == -1 && error == EINTR);
}

void bad_buffers_fail_cleanly() {
    Device dev(kRing);
    dev.start(RINGDEV_MODE_SOURCE);
    CHECK(dev.wait(POLLIN, 5000) & POLLIN);
    void* bad = mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(bad != MAP_FAILED);
    CHECK_ERRNO(read(dev.fd(), bad, 8), EFAULT);
    CHECK_ERRNO(write(dev.fd(), bad, 8), EFAULT);
    munmap(bad, 4096);
    std::uint64_t word = 1;  // and nothing was lost
    CHECK(read(dev.fd(), &word, 8) == 8 && word == 0);
}

void corrupt_positions_are_rejected() {
    std::mt19937_64 rng(4);
    char buf[4096] = {};
    for (auto mode : {RINGDEV_MODE_SOURCE, RINGDEV_MODE_SINK, RINGDEV_MODE_LOOPBACK}) {
        Device dev(kRing, O_NONBLOCK);
        dev.start(mode);
        __atomic_store_n(&dev.user_page()->rx_tail, ~0ull / 2, __ATOMIC_SEQ_CST);
        __atomic_store_n(&dev.user_page()->tx_head, ~0ull / 2, __ATOMIC_SEQ_CST);
        CHECK_ERRNO(read(dev.fd(), buf, sizeof buf), EIO);
        CHECK_ERRNO(write(dev.fd(), buf, sizeof buf), EIO);
        CHECK(dev.wait(POLLIN, 1000) & POLLERR);

        // Change the positions continuously while the driver uses them.
        std::atomic<bool> done{false};
        std::thread attacker([&] {
            while (!done) {
                const auto shift = rng() % 64;
                __atomic_store_n(&dev.user_page()->rx_tail, rng() >> shift, __ATOMIC_RELAXED);
                __atomic_store_n(&dev.user_page()->tx_head, rng() >> shift, __ATOMIC_RELAXED);
            }
        });
        const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        while (std::chrono::steady_clock::now() < end) {
            (void)!read(dev.fd(), buf, sizeof buf);
            (void)!write(dev.fd(), buf, sizeof buf);
            ioctl(dev.fd(), RINGDEV_IOC_KICK);
        }
        done = true;
        attacker.join();
        dev.stop();
        dev.start(RINGDEV_MODE_SOURCE);  // a restart recovers
        std::uint64_t word = 1;
        CHECK(dev.wait(POLLIN, 5000) & POLLIN);
        CHECK(read(dev.fd(), &word, 8) == 8 && word == 0);
    }
}

void mapping_outlives_the_file() {
    const int fd = open("/dev/ringdev", O_RDWR);
    const ringdev_setup setup{kRing, 0};
    CHECK(ioctl(fd, RINGDEV_IOC_SETUP, &setup) == 0);
    void* p = mmap(nullptr, 2 * kRing, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
                   RINGDEV_OFF_TX_DATA);
    CHECK(p != MAP_FAILED);
    close(fd);
    auto* bytes = static_cast<volatile char*>(p);
    bytes[0] = 42;
    CHECK(bytes[kRing] == 42);  // the second half aliases the first
    munmap(p, 2 * kRing);
}

void concurrent_users() {
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            try {
                for (int i = 0; i < 50; ++i) {
                    Device dev(kRing);
                    dev.start(t % 2 ? RINGDEV_MODE_SOURCE : RINGDEV_MODE_SINK);
                    std::uint64_t word = 0;
                    if (t % 2 ? read(dev.fd(), &word, 8) != 8 : write(dev.fd(), &word, 8) != 8)
                        ++failures;
                }
            } catch (const std::exception&) {
                ++failures;
            }
        });
    }
    for (auto& t : threads) t.join();
    CHECK(failures == 0);
}

}  // namespace

int main() {
    const std::pair<const char*, void (*)()> tests[] = {
#define TEST(name) {#name, name}
        TEST(setup_is_validated),
        TEST(start_is_validated),
        TEST(mappings_are_protected),
        TEST(source_through_read),
        TEST(source_through_mmap),
        TEST(sink_checks_both_paths),
        TEST(loopback_preserves_data),
        TEST(nonblocking_and_stop),
        TEST(blocked_read_is_interruptible),
        TEST(bad_buffers_fail_cleanly),
        TEST(corrupt_positions_are_rejected),
        TEST(mapping_outlives_the_file),
        TEST(concurrent_users),
    };
    int failed = 0;
    for (const auto& [name, test] : tests) {
        alarm(60);  // a lost wakeup must not hang the suite
        try {
            test();
            std::printf("PASS %s\n", name);
        } catch (const std::exception& e) {
            std::printf("FAIL %s: %s\n", name, e.what());
            ++failed;
        }
        std::fflush(stdout);
    }
    std::printf("%zu tests, %d failed\n", std::size(tests), failed);
    return failed != 0;
}
