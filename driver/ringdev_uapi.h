/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * User-space ABI of /dev/ringdev.
 *
 * Every open file has its own pair of byte rings, RX (kernel to user) and TX (user
 * to kernel), and a kernel thread, the "engine", on the other end of them.
 *
 * Positions are free-running byte counts: used = head - tail, and the data for
 * position p is at offset p & (ring_size - 1). A producer writes the data and then
 * store-releases its head; a consumer load-acquires the head, reads the data and
 * then store-releases its tail.
 */
#ifndef RINGDEV_UAPI_H
#define RINGDEV_UAPI_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define RINGDEV_MAX_RING_SIZE (64u << 20)

/* Page written by the kernel, mapped read-only. */
struct ringdev_kernel_page {
	__u64 rx_head;
	__u64 pad0[7]; /* keep each position on its own cache line */
	__u64 tx_tail;
	__u64 pad1[7];
	/*
	 * Set while the engine sleeps. After moving a position and issuing a full
	 * memory barrier, user space must check this and call RINGDEV_IOC_KICK if:
	 *   - it moved tx_head, or
	 *   - it moved rx_tail and at least ring_size / 4 bytes of RX are now free.
	 */
	__u32 need_kick;
};

/* Page written by user space. The kernel validates everything it reads here. */
struct ringdev_user_page {
	__u64 rx_tail;
	__u64 pad0[7];
	__u64 tx_head;
};

/*
 * mmap offsets. The control pages are one page long. The data rings are mapped
 * twice in a row (length 2 * ring_size), so data that wraps is still contiguous.
 */
#define RINGDEV_OFF_KERNEL_PAGE 0x00000000ULL /* read-only */
#define RINGDEV_OFF_USER_PAGE	0x10000000ULL
#define RINGDEV_OFF_RX_DATA	0x20000000ULL /* read-only */
#define RINGDEV_OFF_TX_DATA	0x40000000ULL

struct ringdev_setup {
	__u32 ring_size; /* power of two, page size to RINGDEV_MAX_RING_SIZE */
	__u32 reserved;	 /* must be zero */
};

enum ringdev_mode {
	/* RX carries consecutive __u64 values 0, 1, 2, ... */
	RINGDEV_MODE_SOURCE = 0,
	/* TX is consumed and checked against that same pattern. */
	RINGDEV_MODE_SINK = 1,
	/* Everything sent on TX comes back on RX. */
	RINGDEV_MODE_LOOPBACK = 2,
};

struct ringdev_start {
	__u32 mode;
	__s32 cpu; /* CPU to run the engine on, or -1 for any */
};

struct ringdev_stats {
	__u64 rx_bytes;	     /* produced by the engine since the last start */
	__u64 tx_bytes;	     /* consumed by the engine since the last start */
	__u64 data_errors;   /* SINK: batches that did not match the pattern */
	__u64 engine_sleeps;
	__u64 kicks;	     /* RINGDEV_IOC_KICK calls */
};

#define RINGDEV_IOC_MAGIC 'R'
/* Allocates the rings. Once per open file, before anything else. */
#define RINGDEV_IOC_SETUP _IOW(RINGDEV_IOC_MAGIC, 1, struct ringdev_setup)
/* Empties both rings and starts the engine. */
#define RINGDEV_IOC_START _IOW(RINGDEV_IOC_MAGIC, 2, struct ringdev_start)
/* Stops the engine. RX can still be drained; read() then returns 0. */
#define RINGDEV_IOC_STOP  _IO(RINGDEV_IOC_MAGIC, 3)
#define RINGDEV_IOC_KICK  _IO(RINGDEV_IOC_MAGIC, 4)
#define RINGDEV_IOC_STATS _IOR(RINGDEV_IOC_MAGIC, 5, struct ringdev_stats)

#endif
