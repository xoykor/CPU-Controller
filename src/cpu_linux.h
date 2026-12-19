/*
 * CPU Switch Control - cpu_linux.h
 *
 * API pequena para consultar métricas da CPU e alterar limites de frequência no
 * Linux. A implementação fica isolada em cpu_linux.c para facilitar testes e
 * futuras adaptações para outros mecanismos do kernel.
 */

#ifndef CPU_SWITCH_CPU_LINUX_H
#define CPU_SWITCH_CPU_LINUX_H

#include <stddef.h>
#include <stdint.h>

/* Snapshot of the aggregate CPU counters exported by /proc/stat. */
typedef struct {
    uint64_t idle;
    uint64_t total;
} CpuTimes;

#define CPU_MAX_CPUS 256U
#define CPU_MAX_GROUP_CPUS 16U

typedef struct {
    unsigned int physical_core_id;
    unsigned int cpu_ids[CPU_MAX_GROUP_CPUS];
    size_t cpu_count;
    char policy_names[CPU_MAX_GROUP_CPUS][32];
    size_t policy_count;
} CpuCoreGroup;

typedef struct {
    CpuCoreGroup *groups;
    size_t group_count;
} CpuCoreTopology;

typedef struct {
    CpuTimes aggregate;
    CpuTimes cpus[CPU_MAX_CPUS];
    unsigned char present[CPU_MAX_CPUS];
    size_t max_cpu_index;
} CpuStatSnapshot;

/* Read the aggregate CPU time counters from /proc/stat. */
int cpu_linux_read_times(CpuTimes *times, char *error, size_t error_size);

/* Read aggregate and per-CPU counters from /proc/stat in a single pass. */
int cpu_linux_read_stat_snapshot(CpuStatSnapshot *snapshot,
                                 char *error,
                                 size_t error_size);

/* Convert two /proc/stat snapshots into a total CPU usage percentage. */
double cpu_linux_usage_percent(const CpuTimes *previous, const CpuTimes *current);

/* Detect physical core groups (SMT siblings + cpufreq policies). */
int cpu_linux_detect_core_topology(CpuCoreTopology *topology,
                                   char *error,
                                   size_t error_size);

void cpu_linux_free_core_topology(CpuCoreTopology *topology);

/* Return the maximum per-thread usage percentage inside a physical core group. */
double cpu_linux_core_group_usage_percent(const CpuCoreGroup *group,
                                          const CpuStatSnapshot *previous,
                                          const CpuStatSnapshot *current);

/* Apply TARGET_KHZ to all cpufreq policies belonging to GROUP. */
int cpu_linux_set_group_frequency(const CpuCoreGroup *group,
                                  uint64_t target_khz,
                                  uint64_t low_frequency_khz,
                                  char *error,
                                  size_t error_size);

/* Cap scaling_max_freq to MAX_KHZ while keeping scaling_min_freq at hardware minimum. */
int cpu_linux_set_group_max_frequency(const CpuCoreGroup *group,
                                      uint64_t max_khz,
                                      char *error,
                                      size_t error_size);

/* Read/write Intel Uncore/Cache ratio limits (MSR 0x620) in MHz (steps of 100 MHz). */
int cpu_linux_read_uncore_limits(uint64_t *min_mhz,
                                 uint64_t *max_mhz,
                                 char *error,
                                 size_t error_size);
int cpu_linux_set_uncore_limits(uint64_t min_mhz,
                                uint64_t max_mhz,
                                char *error,
                                size_t error_size);

/*
 * Detect the frequency interval that is valid for every cpufreq policy.
 * POLICY_COUNT receives the number of usable policies found.
 */
int cpu_linux_detect_frequency_range(uint64_t *min_khz,
                                     uint64_t *max_khz,
                                     size_t *policy_count,
                                     char *error,
                                     size_t error_size);

/* Read the current frequency from the first usable cpufreq policy. */
int cpu_linux_read_current_frequency(uint64_t *frequency_khz,
                                     char *error,
                                     size_t error_size);

/*
 * Apply TARGET_KHZ to every cpufreq policy by setting min/max to the same
 * value. LOW_FREQUENCY_KHZ is used only to choose a write order that avoids
 * EINVAL on kernels that reject crossing min/max limits temporarily.
 */
int cpu_linux_set_all_policy_frequency(uint64_t target_khz,
                                       uint64_t low_frequency_khz,
                                       char *error,
                                       size_t error_size);

/* Return 1 when /proc/cpuinfo reports GenuineIntel, 0 otherwise. */
int cpu_linux_is_intel(void);

#define CPU_MAX_GOVERNORS 16U

/* List available cpufreq governors from the first usable policy. */
int cpu_linux_list_governors(char governors[CPU_MAX_GOVERNORS][32],
                               size_t *count,
                               char *error,
                               size_t error_size);

/* Read the active cpufreq governor from the first usable policy. */
int cpu_linux_read_current_governor(char *governor,
                                    size_t governor_size,
                                    char *error,
                                    size_t error_size);

/* Apply GOVERNOR to scaling_governor across all cpufreq policies. */
int cpu_linux_set_all_governor(const char *governor,
                               char *error,
                               size_t error_size);

/* Restore full hardware [cpuinfo_min_freq, cpuinfo_max_freq] across all policies. */
int cpu_linux_restore_all_frequency_range(char *error, size_t error_size);

/* Snapshot of Linux RAPL package power limits (in microwatts). */
typedef struct {
    int available;
    uint64_t pl1_uw;
    uint64_t pl2_uw;
    uint64_t pl1_max_uw;
    uint64_t pl2_max_uw;
    int has_pl2;
    int enabled;
    size_t domain_count;
} CpuPowerLimits;

/* Read current RAPL package power limits from /sys/class/powercap. */
int cpu_linux_read_power_limits(CpuPowerLimits *limits,
                                char *error,
                                size_t error_size);

/* Apply PL1 and PL2 package power limits (in watts) across all package domains. */
int cpu_linux_set_power_limits(uint64_t pl1_watts,
                               uint64_t pl2_watts,
                               char *error,
                               size_t error_size);

/* Restore hardware default PL1/PL2 package power limits. */
int cpu_linux_restore_default_power_limits(char *error, size_t error_size);

#endif
