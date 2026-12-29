// SPDX-License-Identifier: GPL-2.0
/*
 * Measures the driver from inside the kernel: latency of every file operation, and
 * how long the threads on both ends of the rings run and how often they sleep.
 * Aggregation happens here, so user space only reads the final maps.
 */
#include "vmlinux.h"

#include <bpf/bpf_core_read.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

#include "ringprof.h"

struct call {
	u64 start;
	u32 op;
};

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 10240);
	__type(key, u32); /* thread id: a thread is in one operation at a time */
	__type(value, struct call);
} calls SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY); /* no atomics on the hot path */
	__uint(max_entries, PROF_COUNT);
	__type(key, u32);
	__type(value, struct op_stats);
} ops SEC(".maps");

struct {
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 1024);
	__type(key, u32);
	__type(value, struct thread_stats);
} threads SEC(".maps");

static __always_inline u32 log2_u64(u64 v)
{
	u32 r = 0;

	if (v >> 32) { v >>= 32; r += 32; }
	if (v >> 16) { v >>= 16; r += 16; }
	if (v >> 8) { v >>= 8; r += 8; }
	if (v >> 4) { v >>= 4; r += 4; }
	if (v >> 2) { v >>= 2; r += 2; }
	return r + (v >> 1);
}

static __always_inline int enter(u32 op)
{
	u32 tid = (u32)bpf_get_current_pid_tgid();
	struct call call = { .op = op };

	if (!bpf_map_lookup_elem(&threads, &tid)) {
		struct thread_stats t = { .switched_in_at = bpf_ktime_get_ns() };

		bpf_get_current_comm(t.comm, sizeof(t.comm));
		bpf_map_update_elem(&threads, &tid, &t, BPF_NOEXIST);
	}
	call.start = bpf_ktime_get_ns();
	bpf_map_update_elem(&calls, &tid, &call, BPF_ANY);
	return 0;
}

static __always_inline int leave(long ret)
{
	u64 now = bpf_ktime_get_ns();
	u32 tid = (u32)bpf_get_current_pid_tgid();
	struct call *call = bpf_map_lookup_elem(&calls, &tid);
	struct op_stats *s;
	u32 op, slot;
	u64 ns;

	if (!call)
		return 0; /* entered before the profiler was attached */
	op = call->op;
	ns = now - call->start;
	bpf_map_delete_elem(&calls, &tid);

	s = bpf_map_lookup_elem(&ops, &op);
	if (!s)
		return 0;
	s->calls++;
	s->total_ns += ns;
	if (op != PROF_POLL && ret < 0)
		s->errors++;
	else if (op == PROF_READ || op == PROF_WRITE)
		s->bytes += ret;
	slot = log2_u64(ns);
	if (slot >= HIST_SLOTS)
		slot = HIST_SLOTS - 1;
	s->hist[slot]++;
	return 0;
}

#define TRACE_OP(fn, op)                                                  \
	SEC("kprobe/" #fn) int BPF_KPROBE(fn##_enter) { return enter(op); } \
	SEC("kretprobe/" #fn) int BPF_KRETPROBE(fn##_exit, long ret) { return leave(ret); }

TRACE_OP(ringdev_read, PROF_READ)
TRACE_OP(ringdev_write, PROF_WRITE)
TRACE_OP(ringdev_ioctl, PROF_IOCTL)
TRACE_OP(ringdev_poll, PROF_POLL)

/* Engines are kernel threads named "ringdev/<pid>". */
static __always_inline bool is_engine(const char *comm)
{
	const char prefix[] = "ringdev/";
	int i;

	for (i = 0; i < 8; i++)
		if (comm[i] != prefix[i])
			return false;
	return true;
}

SEC("tp_btf/sched_switch")
int BPF_PROG(on_switch, bool preempt, struct task_struct *prev, struct task_struct *next)
{
	u64 now = bpf_ktime_get_ns();
	u32 prev_tid = prev->pid, next_tid = next->pid;
	struct thread_stats *t;

	t = bpf_map_lookup_elem(&threads, &prev_tid);
	if (t && t->switched_in_at) {
		t->on_cpu_ns += now - t->switched_in_at;
		t->switched_in_at = 0;
		/* A thread that is still runnable was preempted. */
		if (preempt || BPF_CORE_READ(prev, __state) == 0)
			t->involuntary++;
		else
			t->voluntary++;
	}

	t = bpf_map_lookup_elem(&threads, &next_tid);
	if (t) {
		t->switched_in_at = now;
	} else {
		struct thread_stats fresh = { .switched_in_at = now };

		BPF_CORE_READ_STR_INTO(&fresh.comm, next, comm);
		if (is_engine(fresh.comm))
			bpf_map_update_elem(&threads, &next_tid, &fresh, BPF_NOEXIST);
	}
	return 0;
}

char LICENSE[] SEC("license") = "GPL";
