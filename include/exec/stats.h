#ifndef AEMU_EXEC_STATS_H
#define AEMU_EXEC_STATS_H

/* Standalone tests can select statistics directly with -DCONFIG_STAT. */
#if __has_include("config-aemu-stat.h")
#include "config-aemu-stat.h"
#endif

#ifdef CONFIG_STAT
#define INTERP_COUNT(cpu, field) (++(cpu)->runtime.counters.field)
#define INSN_COUNT(env, event) (++env_cpu(env)->runtime.insn_counters[STAT_PRIVILEGE(env)][event])
#else
#define INTERP_COUNT(cpu, field) ((void)0)
#define INSN_COUNT(env, event) ((void)0)
#endif

#endif
