// SPDX-License-Identifier: GPL-2.0
/*
 * ringprof - profiles the ringdev driver with eBPF.
 *
 *   ringprof [-d SECONDS]            until the time is up or Ctrl-C
 *   ringprof -- COMMAND [ARG...]     while COMMAND runs
 */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>

#include "ringprof.h"
#include "ringprof.skel.h"

static const char *const op_names[PROF_COUNT] = { "read", "write", "ioctl", "poll" };

static unsigned long long now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts); /* same clock as bpf_ktime_get_ns() */
	return ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

/* Upper bound of the histogram slot that contains the given percentile. */
static unsigned long long percentile(const struct op_stats *s, double p)
{
	unsigned long long seen = 0;
	int i;

	for (i = 0; i < HIST_SLOTS; i++) {
		seen += s->hist[i];
		if (seen >= p * s->calls)
			return 2ULL << i;
	}
	return 0;
}

static void print_histogram(const char *name, const struct op_stats *s)
{
	unsigned long long max = 0;
	int i, first = -1, last = 0;

	for (i = 0; i < HIST_SLOTS; i++) {
		if (!s->hist[i])
			continue;
		if (first < 0)
			first = i;
		last = i;
		if (s->hist[i] > max)
			max = s->hist[i];
	}
	printf("\n%s latency (ns)\n", name);
	for (i = first; i <= last; i++) {
		int width = (int)(40.0 * s->hist[i] / max + 0.5);

		printf("%11llu - %-11llu %10llu |%.*s\n", 1ULL << i, (2ULL << i) - 1, s->hist[i],
		       width, "########################################");
	}
}

static int print_report(struct ringprof_bpf *skel, double seconds)
{
	struct op_stats totals[PROF_COUNT] = {};
	struct thread_stats t;
	__u32 key, *prev = NULL;
	int cpus = libbpf_num_possible_cpus(), op, cpu, i;
	struct op_stats *values;
	unsigned long long end = now_ns();

	values = calloc(cpus, sizeof(*values));
	if (!values)
		return -ENOMEM;
	for (op = 0; op < PROF_COUNT; op++) {
		if (bpf_map_lookup_elem(bpf_map__fd(skel->maps.ops), &op, values))
			continue;
		for (cpu = 0; cpu < cpus; cpu++) {
			totals[op].calls += values[cpu].calls;
			totals[op].errors += values[cpu].errors;
			totals[op].bytes += values[cpu].bytes;
			totals[op].total_ns += values[cpu].total_ns;
			for (i = 0; i < HIST_SLOTS; i++)
				totals[op].hist[i] += values[cpu].hist[i];
		}
	}
	free(values);

	printf("\nringprof: %.2f s\n\n%-7s %10s %8s %10s %9s %9s %9s %10s\n", seconds, "op", "calls",
	       "errors", "calls/s", "avg ns", "p50 <", "p99 <", "MB/s");
	for (op = 0; op < PROF_COUNT; op++) {
		const struct op_stats *s = &totals[op];

		if (s->calls)
			printf("%-7s %10llu %8llu %10.0f %9llu %9llu %9llu %10.1f\n", op_names[op],
			       s->calls, s->errors, s->calls / seconds, s->total_ns / s->calls,
			       percentile(s, 0.50), percentile(s, 0.99), s->bytes / 1e6 / seconds);
	}

	printf("\n%-16s %8s %11s %8s %10s\n", "thread", "tid", "on-CPU ms", "sleeps", "preempted");
	while (!bpf_map_get_next_key(bpf_map__fd(skel->maps.threads), prev, &key)) {
		static __u32 last;

		if (!bpf_map_lookup_elem(bpf_map__fd(skel->maps.threads), &key, &t)) {
			if (t.switched_in_at && end > t.switched_in_at)
				t.on_cpu_ns += end - t.switched_in_at; /* still running */
			printf("%-16s %8u %11.1f %8llu %10llu\n", t.comm, key, t.on_cpu_ns / 1e6,
			       t.voluntary, t.involuntary);
		}
		last = key;
		prev = &last;
	}

	for (op = 0; op < PROF_COUNT; op++)
		if (totals[op].calls)
			print_histogram(op_names[op], &totals[op]);
	return 0;
}

static void on_signal(int sig)
{
	(void)sig;
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = on_signal };
	struct ringprof_bpf *skel;
	unsigned long long start;
	unsigned int duration = 0;
	int opt, err, status = 0;

	while ((opt = getopt(argc, argv, "+d:h")) != -1) {
		if (opt == 'd') {
			duration = strtoul(optarg, NULL, 10);
			continue;
		}
		fprintf(stderr, "usage: ringprof [-d SECONDS] | ringprof -- COMMAND [ARG...]\n");
		return 2;
	}

	skel = ringprof_bpf__open_and_load();
	if (!skel) {
		fprintf(stderr, "cannot load the BPF program (needs root and kernel BTF)\n");
		return 1;
	}
	err = ringprof_bpf__attach(skel);
	if (err) {
		fprintf(stderr, "cannot attach: %s (is the ringdev module loaded?)\n", strerror(-err));
		goto out;
	}

	sigaction(SIGINT, &sa, NULL); /* interrupts the wait; the report still prints */
	sigaction(SIGTERM, &sa, NULL);
	start = now_ns();
	if (optind < argc) {
		pid_t pid = fork();

		if (pid == 0) {
			execvp(argv[optind], argv + optind);
			perror(argv[optind]);
			_exit(127);
		}
		if (pid < 0) {
			perror("fork");
			err = 1;
			goto out;
		}
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
			;
	} else {
		fprintf(stderr, "Profiling, press Ctrl-C to stop.\n");
		if (duration)
			sleep(duration);
		else
			pause();
	}
	err = print_report(skel, (now_ns() - start) / 1e9);
	if (!err && status)
		err = 1; /* the command failed */
out:
	ringprof_bpf__destroy(skel);
	return err != 0;
}
