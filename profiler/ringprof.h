/* SPDX-License-Identifier: GPL-2.0 */
/* Shared between the BPF program and its loader. */
#ifndef RINGPROF_H
#define RINGPROF_H

enum op { PROF_READ, PROF_WRITE, PROF_IOCTL, PROF_POLL, PROF_COUNT };

#define HIST_SLOTS 32 /* slot i counts latencies in [2^i, 2^(i+1)) ns */

struct op_stats {
	unsigned long long calls;
	unsigned long long errors;
	unsigned long long bytes; /* read and write only */
	unsigned long long total_ns;
	unsigned long long hist[HIST_SLOTS];
};

struct thread_stats {
	unsigned long long on_cpu_ns;
	unsigned long long switched_in_at; /* 0 while off CPU */
	unsigned long long voluntary;	   /* went to sleep */
	unsigned long long involuntary;	   /* was preempted */
	char comm[16];
};

#endif
