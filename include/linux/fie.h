/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2024 Sultan Alsawaf <sultan@kerneltoast.com>.
 */

#ifndef _FIE_H_
#define _FIE_H_

#include <linux/cpumask.h>
#include <linux/topology.h>
#include <linux/types.h>

struct rq;

struct fie_rate_info {
	u64 set_time;
	u64 last_change;
	unsigned int freq;
};

#ifdef CONFIG_SCHED_FIE
unsigned int fie_get_cpu_freq(unsigned int cpu, unsigned int max_age_ms);
void fie_update_rq_clock(struct rq *rq);
void fie_tick_entry(void);
void fie_idle_enter(void);
void fie_idle_exit(void);
void fie_init_cpu_domain(const struct cpumask *cpus, unsigned int max_freq,
			 unsigned int cur_freq);
void fie_cpufreq_pressure(const struct cpumask *cpus, unsigned int capped_freq);
void fie_rate_set(int cpu, unsigned int freq);
#else
static inline unsigned int fie_get_cpu_freq(unsigned int cpu,
					    unsigned int max_age_ms)
{
	return 0;
}
static inline void fie_update_rq_clock(struct rq *rq) { }
static inline void fie_tick_entry(void) { }
static inline void fie_idle_enter(void) { }
static inline void fie_idle_exit(void) { }
static inline void fie_init_cpu_domain(const struct cpumask *cpus,
				       unsigned int max_freq,
				       unsigned int cur_freq) { }
static inline void fie_cpufreq_pressure(const struct cpumask *cpus,
					unsigned int capped_freq)
{
	arch_update_hw_pressure(cpus, capped_freq);
}
static inline void fie_rate_set(int cpu, unsigned int freq) { }
#endif

#endif /* _FIE_H_ */
