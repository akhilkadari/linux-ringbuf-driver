# Design

## Rings

A ring is a power-of-two number of bytes with two free-running 64-bit positions. `head` counts
all bytes ever produced, `tail` all bytes ever consumed:

```
used = head - tail        offset of position p = p & (size - 1)
```

Since positions never wrap, a full ring (`used == size`) and an empty one (`used == 0`) are
distinct without wasting a slot. There is one producer and one consumer per ring, so neither
needs a lock or an atomic read-modify-write.

### Double mapping

The pages of each ring are mapped twice in a row, both in the kernel (`vmap`) and in user space:

```
virtual:   | page 0 | page 1 | page 2 | page 3 | page 0 | page 1 | page 2 | page 3 |
                                  ^------ 3 pages of data ------^
```

Data that wraps around the end is still contiguous in virtual memory. Consumers get one span
instead of two, and `read()` needs one `copy_to_user()`. BPF's own ring buffer uses the same
technique.

### Memory ordering

| Producer | Consumer |
|---|---|
| write the data | load `head` (acquire) |
| store `head` (release) | read the data |
| | store `tail` (release) |

The release/acquire pair on `head` ensures that a consumer that sees the new position also sees
the data. The pair on `tail` ensures that the producer does not overwrite bytes that are still
being read. This matters in practice on arm64, which reorders much more than x86 does.

Each position has its own cache line. The client library also remembers the last position it saw
from the kernel and only reloads it when that is not enough, so the line does not move between
CPUs for every small message.

## Sleeping and waking

Moving a position in shared memory does not notify anyone, which is the point. But someone must
wake the other side if it went to sleep.

**The engine sleeps** when it has nothing to do, after polling for `spin_us` microseconds. It
announces this through `need_kick`, and user space calls `ioctl(KICK)` only if that is set. The
two sides do the opposite things in the opposite order:

| Engine | User space |
|---|---|
| set `need_kick` | move a position |
| *full barrier* | *full barrier* |
| check the positions, sleep if there is no work | check `need_kick`, kick if it is set |

Whatever the interleaving, at least one of them sees the other's store, so no wakeup is lost.
Release and acquire would not be enough here, because each side stores and then loads a
*different* variable. `io_uring` and `AF_XDP` have the same protocol.

**User space sleeps** in `poll()`, or in a blocking `read()` or `write()`. The engine checks for
waiters with `wq_has_sleeper()`, which contains the matching barrier.

**Hysteresis.** An engine that finds RX full does not wait for one free byte but for a quarter
of the ring. Otherwise a consumer that is a little slower than the engine would pay for a wakeup
on every chunk.

## Trust model

A mapped page can change at any moment, including between two instructions of the driver.

* **Kernel page and RX data** are mapped read-only, and `VM_MAYWRITE` is cleared so that
  `mprotect()` cannot change that later. The driver can therefore rely on its own positions.
* **The user page** is hostile input. The driver loads each position once, checks
  `head - tail <= size`, and uses only the value it checked. A bad position results in `-EIO`
  and `EPOLLERR`; the engine stops doing work until it is restarted.
* **TX data** may change while it is being read. The driver never uses it as a length, an index
  or a pointer, so the worst outcome is that a process garbles its own data.

The device node is created with mode 0600, and ring memory is charged to the memory cgroup of
the process that allocates it.

## Lifetimes and locking

* `config_lock` serialises `SETUP`, `START` and `STOP`. Setup happens once, and is published
  with a release store, so the fast paths read the ring pointers without a lock.
* `rx_lock` and `tx_lock` serialise concurrent `read()` and `write()` callers. They are never
  held while waiting for data or space. `START` takes both to reset the positions.
* A mapping holds a reference to the file, and each mapped page has its own reference.
* `release()` stops the engine before it frees anything. The module cannot be unloaded while a
  file is open.

## Reading the benchmark

Both methods share the rings, the engine, the waiting strategy and the user-space work. The copy
path does strictly more: a system call and a copy per chunk.

* The copying path receives into one warm buffer, which is the best case for it.
* The engine generates or verifies every word. This caps both methods and so understates the
  difference in raw transfer cost.
* Receiving small chunks through mmap is much faster than sending them. When sending, the engine
  is faster than the user thread and takes each small commit as soon as it appears, so the cache
  line with the position changes hands for every chunk.

## Limitations

* The mmap interface assumes one user thread per direction.
* `read()` and mmap can be used in turn on the same ring, but not at the same time.
* 64-bit kernels only, because positions must be loaded and stored atomically.
* The engine stands in for hardware. A real device would fill the rings by DMA and signal by
  interrupt.
