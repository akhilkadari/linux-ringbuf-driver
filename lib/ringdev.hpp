// C++ client for /dev/ringdev. Header-only.
//
//   ringdev::Device dev(1 << 20);
//   dev.start(RINGDEV_MODE_SOURCE);
//   auto data = dev.rx_peek();      // look at the data in place
//   dev.rx_advance(data.size());    // hand the space back to the kernel
#pragma once

#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <system_error>

#include "ringdev_uapi.h"

namespace ringdev {

inline int check(int result, const char* what) {
    if (result < 0) throw std::system_error(errno, std::generic_category(), what);
    return result;
}

class Fd {
public:
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() { if (fd_ >= 0) ::close(fd_); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    int get() const { return fd_; }

private:
    int fd_;
};

class Mapping {
public:
    Mapping(int fd, std::uint64_t offset, std::size_t length, int prot)
        : addr_(::mmap(nullptr, length, prot, MAP_SHARED, fd, static_cast<off_t>(offset))),
          length_(length) {
        if (addr_ == MAP_FAILED) throw std::system_error(errno, std::generic_category(), "mmap");
    }
    ~Mapping() { ::munmap(addr_, length_); }
    Mapping(const Mapping&) = delete;
    Mapping& operator=(const Mapping&) = delete;
    template <typename T>
    T* as() const { return static_cast<T*>(addr_); }

private:
    void* addr_;
    std::size_t length_;
};

// One open device with its rings mapped. RX and TX may be used from two different
// threads, but each direction only from one thread at a time.
class Device {
public:
    explicit Device(std::uint32_t ring_size, int open_flags = 0)
        : fd_(check(::open("/dev/ringdev", O_RDWR | O_CLOEXEC | open_flags), "open /dev/ringdev")),
          size_(setup(fd_.get(), ring_size)),
          kernel_map_(fd_.get(), RINGDEV_OFF_KERNEL_PAGE, page_size(), PROT_READ),
          user_map_(fd_.get(), RINGDEV_OFF_USER_PAGE, page_size(), PROT_READ | PROT_WRITE),
          rx_map_(fd_.get(), RINGDEV_OFF_RX_DATA, 2 * std::size_t{size_}, PROT_READ),
          tx_map_(fd_.get(), RINGDEV_OFF_TX_DATA, 2 * std::size_t{size_},
                  PROT_READ | PROT_WRITE),
          kernel_(kernel_map_.as<ringdev_kernel_page>()),
          user_(user_map_.as<ringdev_user_page>()) {}

    int fd() const { return fd_.get(); }
    std::uint32_t ring_size() const { return size_; }
    ringdev_user_page* user_page() { return user_; }

    void start(ringdev_mode mode, int cpu = -1) {
        const ringdev_start args{static_cast<std::uint32_t>(mode), cpu};
        check(::ioctl(fd(), RINGDEV_IOC_START, &args), "RINGDEV_IOC_START");
        rx_tail_ = rx_head_seen_ = tx_head_ = tx_tail_seen_ = 0;
    }
    void stop() { check(::ioctl(fd(), RINGDEV_IOC_STOP), "RINGDEV_IOC_STOP"); }
    ringdev_stats stats() const {
        ringdev_stats s{};
        check(::ioctl(fd(), RINGDEV_IOC_STATS, &s), "RINGDEV_IOC_STATS");
        return s;
    }

    // Received data, in place. Empty if there is none. The kernel's position is only
    // re-read when fewer than `want` bytes are known to be available, which keeps its
    // cache line from bouncing between CPUs on every call.
    std::span<const std::byte> rx_peek(std::size_t want = 1) {
        if (rx_head_seen_ - rx_tail_ < want) rx_head_seen_ = load(&kernel_->rx_head);
        return {rx_map_.as<const std::byte>() + (rx_tail_ & (size_ - 1)),
                static_cast<std::size_t>(rx_head_seen_ - rx_tail_)};
    }
    void rx_advance(std::size_t bytes) {
        rx_tail_ += bytes;
        store(&user_->rx_tail, rx_tail_);
        // The engine waits for a quarter of the ring (see ringdev_uapi.h).
        if (engine_sleeps()) {
            const std::uint64_t used = load(&kernel_->rx_head) - rx_tail_;
            if (used <= size_ - size_ / 4) kick();
        }
    }

    // Free space, to be filled in place. Empty if there is none.
    std::span<std::byte> tx_reserve(std::size_t want = 1) {
        if (size_ - (tx_head_ - tx_tail_seen_) < want) tx_tail_seen_ = load(&kernel_->tx_tail);
        return {tx_map_.as<std::byte>() + (tx_head_ & (size_ - 1)),
                static_cast<std::size_t>(size_ - (tx_head_ - tx_tail_seen_))};
    }
    void tx_commit(std::size_t bytes) {
        tx_head_ += bytes;
        store(&user_->tx_head, tx_head_);
        if (engine_sleeps()) kick();
    }

    // Sleeps until poll() reports one of `events` (POLLIN, POLLOUT), an error or a
    // stopped engine. Returns the events, or 0 on timeout.
    short wait(short events, int timeout_ms = -1) const {
        pollfd p{fd(), events, 0};
        const int n = ::poll(&p, 1, timeout_ms);
        if (n < 0 && errno != EINTR) check(n, "poll");
        return n > 0 ? p.revents : short{0};
    }

private:
    static std::size_t page_size() { return static_cast<std::size_t>(::sysconf(_SC_PAGESIZE)); }
    static std::uint32_t setup(int fd, std::uint32_t ring_size) {
        const ringdev_setup args{ring_size, 0};
        check(::ioctl(fd, RINGDEV_IOC_SETUP, &args), "RINGDEV_IOC_SETUP");
        return ring_size;
    }

    using u64 = unsigned long long;  // what __u64 is
    static u64 load(const __u64* p) { return __atomic_load_n(p, __ATOMIC_ACQUIRE); }
    static void store(__u64* p, u64 v) { __atomic_store_n(p, v, __ATOMIC_RELEASE); }

    // Orders the preceding position update before the check. The engine does the
    // reverse (sets the flag, then checks positions), so a wakeup cannot be lost.
    bool engine_sleeps() const {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return __atomic_load_n(&kernel_->need_kick, __ATOMIC_RELAXED) != 0;
    }
    void kick() const { check(::ioctl(fd(), RINGDEV_IOC_KICK), "RINGDEV_IOC_KICK"); }

    Fd fd_;
    std::uint32_t size_;
    Mapping kernel_map_, user_map_, rx_map_, tx_map_;
    const ringdev_kernel_page* kernel_;
    ringdev_user_page* user_;

    // RX and TX state on separate cache lines, for use from two threads.
    alignas(64) std::uint64_t rx_tail_ = 0;
    std::uint64_t rx_head_seen_ = 0;
    alignas(64) std::uint64_t tx_head_ = 0;
    std::uint64_t tx_tail_seen_ = 0;
};

}  // namespace ringdev
