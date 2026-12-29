# Linux Ring Buffer Driver and eBPF Profiler

[![CI](https://github.com/akhilkadari/linux-ringbuf-driver/actions/workflows/ci.yml/badge.svg)](https://github.com/akhilkadari/linux-ringbuf-driver/actions/workflows/ci.yml)

A Linux character device driver that streams data between the kernel and user space through
memory-mapped ring buffers, and an eBPF profiler that shows from inside the kernel why that is
faster than `read()` and `write()`.

- **Zero-copy data path.** User space works directly on the kernel's ring pages. No system call
  is needed while data is flowing.
- **2.5x the throughput of `read()`/`write()`** at 4 KiB per transfer, measured on the same
  rings with the same work on both sides.
- **Does not trust user space.** Kernel-owned state is mapped read-only for good, and every
  position user space can write is validated. A test corrupts them continuously.
- **`ringprof`**, a CO-RE eBPF tool: latency histograms per driver operation, plus CPU time and
  sleeps of the threads on both ends.
- **CI loads the module into a real kernel** and runs the full test suite on every push.

## Results

Throughput by the amount of data moved per call:

**Kernel to user**

| Chunk (bytes) | `read()` GB/s | mmap GB/s | Speedup |
|---:|---:|---:|---:|
| 64 | 0.38 | 10.58 | 28.1x |
| 256 | 1.41 | 20.43 | 14.5x |
| 1024 | 4.23 | 22.71 | 5.4x |
| **4096** | **10.10** | **24.99** | **2.5x** |
| 16384 | 15.16 | 26.67 | 1.8x |
| 65536 | 16.51 | 27.01 | 1.6x |
| 262144 | 16.67 | 27.42 | 1.6x |

**User to kernel**

| Chunk (bytes) | `write()` GB/s | mmap GB/s | Speedup |
|---:|---:|---:|---:|
| 64 | 0.32 | 1.69 | 5.3x |
| 256 | 0.99 | 5.63 | 5.7x |
| 1024 | 2.80 | 18.18 | 6.5x |
| **4096** | **8.94** | **23.10** | **2.6x** |
| 16384 | 13.64 | 23.60 | 1.7x |
| 65536 | 18.12 | 23.30 | 1.3x |
| 262144 | 18.31 | 23.58 | 1.3x |

There is no single speedup. Small transfers are dominated by the cost of the system call, which
mmap avoids entirely. Large transfers are dominated by the copy, which costs less than producing
and checking the data does.

*Setup: Ubuntu 24.04, Linux 6.8, arm64 virtual machine with 4 vCPUs on an Apple M3 Pro. 1 MiB
rings, user thread and kernel thread pinned to different CPUs, median of 7 interleaved trials
of 100 ms. Both methods generate and verify every 8-byte word. Numbers vary by a few percent
between runs and will differ on other hardware; reproduce them with `make bench`.*

## How it works

```mermaid
flowchart LR
    subgraph kernel [Kernel]
        E["engine<br/>(kernel thread)"]
    end
    subgraph shared [Shared pages]
        KP["kernel page<br/>rx_head, tx_tail, need_kick<br/><i>read-only to user</i>"]
        RX["RX ring<br/><i>read-only to user</i>"]
        TX["TX ring"]
        UP["user page<br/>rx_tail, tx_head"]
    end
    subgraph user [User space]
        A[application]
    end
    E -->|produce| RX --> A
    A -->|produce| TX --> E
    E --- KP
    A --- UP
    A -.->|"ioctl(KICK), only if the engine sleeps"| E
```

Every open file gets its own pair of rings and a kernel thread that plays the part of the
hardware. It can generate a pattern (`SOURCE`), check one (`SINK`), or echo data (`LOOPBACK`).

| Interface | Purpose |
|---|---|
| `ioctl` | Set up the rings, start and stop the engine, wake it, read statistics |
| `mmap` | Map the control pages and the rings |
| `poll` | Sleep until there is data or space |
| `read`, `write` | The conventional copying path over the same rings |

[docs/DESIGN.md](docs/DESIGN.md) covers the memory ordering, the wakeup protocol, the trust
model and the double mapping. The ABI is in [`ringdev_uapi.h`](driver/ringdev_uapi.h).

## Build and run

Needs a 64-bit Linux kernel with headers and BTF. On Ubuntu 24.04:

```bash
sudo apt install make gcc g++ clang libbpf-dev sparse \
    linux-headers-$(uname -r) linux-tools-$(uname -r)

make          # driver, tests, benchmark and profiler
make load     # insmod
make test
make bench
make profile  # the benchmark, observed by ringprof
make unload
```

Loading an out-of-tree module is best done in a virtual machine. With Secure Boot enabled the
module has to be signed first.

Using the C++ client ([`ringdev.hpp`](lib/ringdev.hpp)):

```cpp
ringdev::Device dev(1 << 20);
dev.start(RINGDEV_MODE_SOURCE);

auto data = dev.rx_peek();                 // a span over the kernel's own pages
if (data.empty()) dev.wait(POLLIN);
process(data);
dev.rx_advance(data.size());               // hand the space back
```

## Profiling with eBPF

`sudo build/ringprof -- COMMAND` profiles the driver while a command runs, and `ringprof -d 10`
watches the whole system for ten seconds. This is an excerpt for
`ringdev_bench --chunk 4096 --trials 3`, which runs both methods for equally long:

```
op           calls   errors    calls/s    avg ns     p50 <     p99 <       MB/s
read        540528        0     358851       239       256       512     1469.9
write       510208        0     338722       270       256       512     1387.4
ioctl           59        0         39     47854      1024   1048576        0.0
poll         20517        0      13621       151       128       256        0.0

read latency (ns)
        128 - 255             514259 |########################################
        256 - 511              24479 |##
        512 - 1023               609 |
       1024 - 2047               638 |
```

The copying path entered the driver over a million times. The mapped path moved more data in the
same time with about 20,000 calls, nearly all of them `poll()` when it had caught up with the
engine.

The probes themselves add to every `read()` and `write()`, so throughput is only quoted from
runs without the profiler.

## Testing

`make test` runs 13 tests against the loaded driver. They cover data integrity across wraparound
on every combination of paths, blocking, non-blocking and interrupted calls, end of stream,
argument validation, mapping permissions, mappings that outlive the file, concurrent users, and
a thread that overwrites the shared positions with random values while the driver uses them.

`make check` runs the kernel's `checkpatch.pl` and the `sparse` static analyser.

| Path | Contents |
|---|---|
| [`driver/`](driver) | Kernel module and its user-space ABI |
| [`lib/`](lib) | C++20 client library |
| [`profiler/`](profiler) | eBPF program and loader |
| [`bench/`](bench), [`tests/`](tests) | Benchmark and tests |

## License

[GPL-2.0](LICENSE), as usual for kernel code. The ABI header has the Linux syscall exception, so
programs that use the driver are not affected.
