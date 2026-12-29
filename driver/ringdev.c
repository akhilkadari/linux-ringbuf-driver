// SPDX-License-Identifier: GPL-2.0
/*
 * ringdev - character device that exchanges data with user space through rings.
 *
 * The same rings are reachable through read()/write(), which copy, and through
 * mmap(), which does not. See ringdev_uapi.h for the ABI.
 *
 * Trust model: the kernel page and the RX data are mapped read-only and can never
 * be made writable, so the driver may rely on them. The user page is writable by
 * user space at any time. Each position in it is read exactly once per operation
 * and validated before use; a bad one yields -EIO, never an out-of-bounds access.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/cpumask.h>
#include <linux/fs.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/log2.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#include "ringdev_uapi.h"

#ifndef CONFIG_64BIT
#error "ringdev needs atomic 64-bit loads and stores"
#endif

/* Upper bound on the work between two updates of a ring position. */
#define ENGINE_BATCH ((u64)16 << 10)

static unsigned int spin_us = 50;
module_param(spin_us, uint, 0644);
MODULE_PARM_DESC(spin_us, "How long the engine polls for work before it sleeps");

struct ringdev_ring {
	struct page **pages;
	u8 *data; /* mapped twice in a row, like in user space */
};

struct ringdev_file {
	/* Serialises SETUP, START and STOP. Taken before rx_lock and tx_lock. */
	struct mutex config_lock;
	bool ready; /* set once by SETUP; everything below is valid after that */
	u32 size;

	struct ringdev_kernel_page *kpage;
	struct ringdev_user_page *upage;
	struct ringdev_ring rx, tx;

	/* Serialise read() callers and write() callers respectively. */
	struct mutex rx_lock, tx_lock;

	struct task_struct *engine;
	bool running;
	u32 mode;
	wait_queue_head_t engine_wait; /* engine waits for data or space */
	wait_queue_head_t user_wait;   /* user space waits for data or space */

	u64 data_errors, engine_sleeps; /* written by the engine only */
	atomic64_t kicks;
};

/* ---------------------------------------------------------------- positions */

/* Acquire pairs with the producer's or consumer's release of the same position. */
static u64 pos_load(const __u64 *pos)
{
	return smp_load_acquire(pos); /* data accesses stay after this */
}

static void pos_store(__u64 *pos, u64 value)
{
	smp_store_release(pos, value); /* data accesses stay before this */
}

/* Bytes ready in a ring, or -EIO if user space stored an impossible position. */
static s64 ring_used(const struct ringdev_file *rd, u64 head, u64 tail)
{
	u64 used = head - tail;

	return used <= rd->size ? (s64)used : -EIO;
}

static s64 rx_used(const struct ringdev_file *rd)
{
	return ring_used(rd, pos_load(&rd->kpage->rx_head), pos_load(&rd->upage->rx_tail));
}

static s64 tx_used(const struct ringdev_file *rd)
{
	return ring_used(rd, pos_load(&rd->upage->tx_head), pos_load(&rd->kpage->tx_tail));
}

/* ------------------------------------------------------------------- engine */

/*
 * Is it worth waking the engine? A producer waits for a quarter of the ring rather
 * than for the first free byte, otherwise a full ring would cost a wakeup per read.
 */
static bool engine_ready(const struct ringdev_file *rd)
{
	s64 rx = rx_used(rd), tx = tx_used(rd);
	bool space = rx >= 0 && rx <= rd->size - rd->size / 4;

	switch (rd->mode) {
	case RINGDEV_MODE_SOURCE:
		return space;
	case RINGDEV_MODE_SINK:
		return tx >= (s64)sizeof(u64);
	default:
		return space && tx > 0;
	}
}

static void engine_wake(struct ringdev_file *rd)
{
	/* wq_has_sleeper() orders the caller's position update before the check. */
	if (wq_has_sleeper(&rd->engine_wait) && engine_ready(rd))
		wake_up(&rd->engine_wait);
}

static void user_wake(struct ringdev_file *rd)
{
	if (wq_has_sleeper(&rd->user_wait))
		wake_up_interruptible(&rd->user_wait);
}

/* Moves one batch and returns its size; 0 if there is nothing to do. */
static size_t engine_step(struct ringdev_file *rd)
{
	const u32 mask = rd->size - 1;
	const u64 rx_head = rd->kpage->rx_head; /* only the engine writes these */
	const u64 tx_tail = rd->kpage->tx_tail;
	s64 used;
	u64 n = ENGINE_BATCH;

	if (rd->mode != RINGDEV_MODE_SINK) {
		used = rx_used(rd);
		if (used < 0)
			return 0;
		n = min(n, rd->size - (u64)used);
	}
	if (rd->mode != RINGDEV_MODE_SOURCE) {
		used = tx_used(rd);
		if (used < 0)
			return 0;
		n = min_t(u64, n, used);
	}
	if (rd->mode != RINGDEV_MODE_LOOPBACK)
		n = round_down(n, sizeof(u64));
	if (!n)
		return 0;

	if (rd->mode == RINGDEV_MODE_SOURCE) {
		u64 *dst = (u64 *)(rd->rx.data + (rx_head & mask));
		u64 value = rx_head / sizeof(u64);
		size_t i;

		for (i = 0; i < n / sizeof(u64); i++)
			dst[i] = value + i;
	} else if (rd->mode == RINGDEV_MODE_SINK) {
		const u64 *src = (const u64 *)(rd->tx.data + (tx_tail & mask));
		u64 value = tx_tail / sizeof(u64);
		u64 diff = 0;
		size_t i;

		for (i = 0; i < n / sizeof(u64); i++)
			diff |= src[i] ^ (value + i);
		if (diff)
			WRITE_ONCE(rd->data_errors, rd->data_errors + 1);
	} else {
		memcpy(rd->rx.data + (rx_head & mask), rd->tx.data + (tx_tail & mask), n);
	}

	if (rd->mode != RINGDEV_MODE_SINK)
		pos_store(&rd->kpage->rx_head, rx_head + n);
	if (rd->mode != RINGDEV_MODE_SOURCE)
		pos_store(&rd->kpage->tx_tail, tx_tail + n);
	user_wake(rd);
	return n;
}

/* Polls briefly: a sleep and a wakeup cost more than a short gap in the stream. */
static bool engine_spin(const struct ringdev_file *rd)
{
	const u64 end = ktime_get_ns() + (u64)READ_ONCE(spin_us) * NSEC_PER_USEC;

	do {
		if (engine_ready(rd))
			return true;
		if (need_resched() || kthread_should_stop())
			return false;
		cpu_relax();
	} while (ktime_get_ns() < end);
	return false;
}

static int engine_main(void *arg)
{
	struct ringdev_file *rd = arg;

	while (!kthread_should_stop()) {
		if (engine_step(rd)) {
			cond_resched();
			continue;
		}
		if (engine_spin(rd))
			continue;
		/*
		 * wait_event_idle() has a full barrier between this store and its check
		 * of the positions. It pairs with the barrier user space issues between
		 * moving a position and reading need_kick, so one side sees the other.
		 */
		WRITE_ONCE(rd->kpage->need_kick, 1);
		wait_event_idle(rd->engine_wait, kthread_should_stop() || engine_ready(rd));
		WRITE_ONCE(rd->kpage->need_kick, 0);
		WRITE_ONCE(rd->engine_sleeps, rd->engine_sleeps + 1);
	}
	return 0;
}

static void engine_stop(struct ringdev_file *rd)
{
	lockdep_assert_held(&rd->config_lock);
	if (!rd->engine)
		return;
	kthread_stop(rd->engine);
	rd->engine = NULL;
	smp_store_release(&rd->running, false); /* pairs with ringdev_read() */
	wake_up_interruptible_all(&rd->user_wait);
}

/* -------------------------------------------------------------------- rings */

static void ring_free(struct ringdev_ring *ring, u32 size)
{
	u32 i;

	if (ring->data)
		vunmap(ring->data);
	if (ring->pages) {
		/* Pages still mapped by user space live until that mapping goes. */
		for (i = 0; i < size >> PAGE_SHIFT; i++)
			if (ring->pages[i])
				__free_page(ring->pages[i]);
	}
	kvfree(ring->pages);
	ring->data = NULL;
	ring->pages = NULL;
}

static int ring_alloc(struct ringdev_ring *ring, u32 size)
{
	const u32 count = size >> PAGE_SHIFT;
	u32 i;

	ring->pages = kvcalloc(2 * count, sizeof(*ring->pages), GFP_KERNEL);
	if (!ring->pages)
		return -ENOMEM;
	for (i = 0; i < count; i++) {
		ring->pages[i] = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);
		if (!ring->pages[i])
			goto fail;
		ring->pages[count + i] = ring->pages[i];
	}
	ring->data = vmap(ring->pages, 2 * count, VM_MAP, PAGE_KERNEL);
	if (ring->data)
		return 0;
fail:
	ring_free(ring, size);
	return -ENOMEM;
}

static void ringdev_free(struct ringdev_file *rd)
{
	ring_free(&rd->tx, rd->size);
	ring_free(&rd->rx, rd->size);
	free_page((unsigned long)rd->upage);
	free_page((unsigned long)rd->kpage);
	rd->upage = NULL;
	rd->kpage = NULL;
}

/* -------------------------------------------------------------------- ioctl */

static long ringdev_ioc_setup(struct ringdev_file *rd, const void __user *arg)
{
	struct ringdev_setup setup;
	int err = -ENOMEM;

	if (copy_from_user(&setup, arg, sizeof(setup)))
		return -EFAULT;
	if (setup.reserved || !is_power_of_2(setup.ring_size) || setup.ring_size < PAGE_SIZE ||
	    setup.ring_size > RINGDEV_MAX_RING_SIZE)
		return -EINVAL;
	if (rd->ready)
		return -EBUSY;

	rd->size = setup.ring_size;
	rd->kpage = (void *)get_zeroed_page(GFP_KERNEL_ACCOUNT);
	rd->upage = (void *)get_zeroed_page(GFP_KERNEL_ACCOUNT);
	if (!rd->kpage || !rd->upage)
		goto fail;
	err = ring_alloc(&rd->rx, rd->size);
	if (err)
		goto fail;
	err = ring_alloc(&rd->tx, rd->size);
	if (err)
		goto fail;
	smp_store_release(&rd->ready, true); /* pairs with ringdev_ready() */
	return 0;
fail:
	ringdev_free(rd);
	return err;
}

static bool ringdev_ready(const struct ringdev_file *rd)
{
	return smp_load_acquire(&rd->ready); /* pairs with ringdev_ioc_setup() */
}

static long ringdev_ioc_start(struct ringdev_file *rd, const void __user *arg)
{
	struct ringdev_start start;
	struct task_struct *engine;

	if (copy_from_user(&start, arg, sizeof(start)))
		return -EFAULT;
	if (start.mode > RINGDEV_MODE_LOOPBACK || start.cpu < -1)
		return -EINVAL;
	if (start.cpu >= 0 && (start.cpu >= nr_cpu_ids || !cpu_online(start.cpu)))
		return -EINVAL;
	if (rd->engine)
		return -EBUSY;

	engine = kthread_create(engine_main, rd, "ringdev/%d", task_pid_nr(current));
	if (IS_ERR(engine))
		return PTR_ERR(engine);
	if (start.cpu >= 0)
		set_cpus_allowed_ptr(engine, cpumask_of(start.cpu));

	/* Keep read() and write() out while the positions go back to zero. */
	mutex_lock(&rd->rx_lock);
	mutex_lock(&rd->tx_lock);
	memset(rd->kpage, 0, sizeof(*rd->kpage));
	memset(rd->upage, 0, sizeof(*rd->upage));
	rd->mode = start.mode;
	rd->data_errors = 0;
	rd->engine_sleeps = 0;
	atomic64_set(&rd->kicks, 0);
	rd->engine = engine;
	WRITE_ONCE(rd->running, true);
	mutex_unlock(&rd->tx_lock);
	mutex_unlock(&rd->rx_lock);

	wake_up_process(engine);
	return 0;
}

static long ringdev_ioc_stats(struct ringdev_file *rd, void __user *arg)
{
	const struct ringdev_stats stats = {
		.rx_bytes = READ_ONCE(rd->kpage->rx_head),
		.tx_bytes = READ_ONCE(rd->kpage->tx_tail),
		.data_errors = READ_ONCE(rd->data_errors),
		.engine_sleeps = READ_ONCE(rd->engine_sleeps),
		.kicks = atomic64_read(&rd->kicks),
	};

	return copy_to_user(arg, &stats, sizeof(stats)) ? -EFAULT : 0;
}

static long ringdev_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct ringdev_file *rd = file->private_data;
	void __user *uarg = (void __user *)arg;
	long ret;

	if (cmd != RINGDEV_IOC_SETUP && !ringdev_ready(rd))
		return -ENXIO;

	switch (cmd) {
	case RINGDEV_IOC_KICK: /* hot path: no lock */
		atomic64_inc(&rd->kicks);
		engine_wake(rd);
		return 0;
	case RINGDEV_IOC_STATS:
		return ringdev_ioc_stats(rd, uarg);
	}

	if (mutex_lock_interruptible(&rd->config_lock))
		return -ERESTARTSYS;
	switch (cmd) {
	case RINGDEV_IOC_SETUP:
		ret = ringdev_ioc_setup(rd, uarg);
		break;
	case RINGDEV_IOC_START:
		ret = ringdev_ioc_start(rd, uarg);
		break;
	case RINGDEV_IOC_STOP:
		engine_stop(rd);
		ret = 0;
		break;
	default:
		ret = -ENOTTY;
	}
	mutex_unlock(&rd->config_lock);
	return ret;
}

/* ------------------------------------------------------------- read / write */

static ssize_t ringdev_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct ringdev_file *rd = file->private_data;
	bool running;
	ssize_t ret;
	u64 tail;
	s64 used;

	if (!ringdev_ready(rd))
		return -ENXIO;
	if (!count)
		return 0;

	for (;;) {
		if (mutex_lock_interruptible(&rd->rx_lock))
			return -ERESTARTSYS;
		/* Sampled first, or data produced just before a stop could look like EOF. */
		running = smp_load_acquire(&rd->running);
		tail = READ_ONCE(rd->upage->rx_tail);
		used = ring_used(rd, pos_load(&rd->kpage->rx_head), tail);
		if (used)
			break;
		mutex_unlock(&rd->rx_lock);

		if (!running)
			return 0;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(rd->user_wait,
					     rx_used(rd) || !READ_ONCE(rd->running)))
			return -ERESTARTSYS;
	}

	ret = used;
	if (used > 0) {
		size_t n = min_t(u64, count, used);

		/* The double mapping makes this one copy even when the data wraps. */
		n -= copy_to_user(buf, rd->rx.data + (tail & (rd->size - 1)), n);
		pos_store(&rd->upage->rx_tail, tail + n);
		ret = n ? n : -EFAULT;
	}
	mutex_unlock(&rd->rx_lock);
	if (ret > 0)
		engine_wake(rd);
	return ret;
}

static ssize_t ringdev_write(struct file *file, const char __user *buf, size_t count,
			     loff_t *ppos)
{
	struct ringdev_file *rd = file->private_data;
	ssize_t ret;
	u64 head;
	s64 used;

	if (!ringdev_ready(rd))
		return -ENXIO;
	if (!count)
		return 0;

	for (;;) {
		if (!READ_ONCE(rd->running))
			return -EPIPE;
		if (mutex_lock_interruptible(&rd->tx_lock))
			return -ERESTARTSYS;
		head = READ_ONCE(rd->upage->tx_head);
		used = ring_used(rd, head, pos_load(&rd->kpage->tx_tail));
		if (used < rd->size) /* also when used is an error */
			break;
		mutex_unlock(&rd->tx_lock);

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(rd->user_wait,
					     tx_used(rd) != rd->size || !READ_ONCE(rd->running)))
			return -ERESTARTSYS;
	}

	ret = used;
	if (used >= 0) {
		size_t n = min_t(u64, count, rd->size - (u64)used);

		n -= copy_from_user(rd->tx.data + (head & (rd->size - 1)), buf, n);
		pos_store(&rd->upage->tx_head, head + n);
		ret = n ? n : -EFAULT;
	}
	mutex_unlock(&rd->tx_lock);
	if (ret > 0)
		engine_wake(rd);
	return ret;
}

static __poll_t ringdev_poll(struct file *file, poll_table *wait)
{
	struct ringdev_file *rd = file->private_data;
	__poll_t mask = 0;
	s64 rx, tx;

	if (!ringdev_ready(rd))
		return EPOLLERR;
	poll_wait(file, &rd->user_wait, wait);
	smp_mb(); /* pairs with wq_has_sleeper() in user_wake() */

	if (!READ_ONCE(rd->running))
		mask |= EPOLLHUP;
	rx = rx_used(rd);
	tx = tx_used(rd);
	if (rx < 0 || tx < 0)
		return mask | EPOLLERR;
	if (rx > 0)
		mask |= EPOLLIN | EPOLLRDNORM;
	if (tx < rd->size)
		mask |= EPOLLOUT | EPOLLWRNORM;
	return mask;
}

/* --------------------------------------------------------------------- mmap */

static void vma_forbid_write(struct vm_area_struct *vma)
{
	/* Without VM_MAYWRITE a later mprotect(PROT_WRITE) fails as well. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 3, 0)
	vm_flags_clear(vma, VM_MAYWRITE);
#else
	vma->vm_flags &= ~VM_MAYWRITE;
#endif
}

static int ringdev_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct ringdev_file *rd = file->private_data;
	const unsigned long length = vma->vm_end - vma->vm_start;
	struct page *single, **pages = &single;
	unsigned long i, count = 1;
	bool writable = false;
	int err;

	if (!ringdev_ready(rd))
		return -ENXIO;
	if (!(vma->vm_flags & VM_SHARED))
		return -EINVAL;

	switch ((u64)vma->vm_pgoff << PAGE_SHIFT) {
	case RINGDEV_OFF_KERNEL_PAGE:
		single = virt_to_page(rd->kpage);
		break;
	case RINGDEV_OFF_USER_PAGE:
		single = virt_to_page(rd->upage);
		writable = true;
		break;
	case RINGDEV_OFF_RX_DATA:
		pages = rd->rx.pages;
		count = 2 * (rd->size >> PAGE_SHIFT);
		break;
	case RINGDEV_OFF_TX_DATA:
		pages = rd->tx.pages;
		count = 2 * (rd->size >> PAGE_SHIFT);
		writable = true;
		break;
	default:
		return -EINVAL;
	}
	if (length != count << PAGE_SHIFT)
		return -EINVAL;
	if (!writable) {
		if (vma->vm_flags & VM_WRITE)
			return -EPERM;
		vma_forbid_write(vma);
	}

	/* Each page is reference counted, so mappings may outlive the open file. */
	for (i = 0; i < count; i++) {
		err = vm_insert_page(vma, vma->vm_start + (i << PAGE_SHIFT), pages[i]);
		if (err)
			return err;
	}
	return 0;
}

/* ------------------------------------------------------------ open / module */

static int ringdev_open(struct inode *inode, struct file *file)
{
	struct ringdev_file *rd = kzalloc(sizeof(*rd), GFP_KERNEL_ACCOUNT);

	if (!rd)
		return -ENOMEM;
	mutex_init(&rd->config_lock);
	mutex_init(&rd->rx_lock);
	mutex_init(&rd->tx_lock);
	init_waitqueue_head(&rd->engine_wait);
	init_waitqueue_head(&rd->user_wait);
	file->private_data = rd;
	return stream_open(inode, file);
}

static int ringdev_release(struct inode *inode, struct file *file)
{
	struct ringdev_file *rd = file->private_data;

	mutex_lock(&rd->config_lock);
	engine_stop(rd);
	mutex_unlock(&rd->config_lock);
	ringdev_free(rd);
	kfree(rd);
	return 0;
}

static const struct file_operations ringdev_fops = {
	.owner = THIS_MODULE,
	.open = ringdev_open,
	.release = ringdev_release,
	.read = ringdev_read,
	.write = ringdev_write,
	.poll = ringdev_poll,
	.mmap = ringdev_mmap,
	.unlocked_ioctl = ringdev_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice ringdev_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ringdev",
	.fops = &ringdev_fops,
	.mode = 0600,
};
module_misc_device(ringdev_misc);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Akhil Kadari");
MODULE_DESCRIPTION("Memory-mapped ring buffers between kernel and user space");
