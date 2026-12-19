/*
 * CPU Switch Control - config.h
 *
 * Estruturas e funções compartilhadas pela GUI, pelos testes e pelo daemon para
 * representar a configuração de frequência de maneira única.
 */

#ifndef CPU_SWITCH_CONFIG_H
#define CPU_SWITCH_CONFIG_H

#include <stddef.h>
#include <stdint.h>

/*
 * Shared configuration used by both the graphical application and the daemon.
 *
 * Keeping this structure small and explicit makes the on-disk JSON format easy
 * to inspect by hand and preserves compatibility with the previous Rust/Python
 * version of CPU Switch Control.
 */
#define CPU_POWER_LIMIT_MIN_W 15U
#define CPU_POWER_LIMIT_MAX_W 500U
#define CPU_GOVERNOR_MAX_LEN 32U
#define CPU_GOVERNOR_THRESHOLDS "thresholds"
#define CPU_PREFERRED_CORES_MAX_LEN 64U
#define CPU_UNCORE_MIN_MHZ 800U
#define CPU_UNCORE_MAX_MHZ 6000U

typedef struct {
    char governor[CPU_GOVERNOR_MAX_LEN];
    double low_threshold_pct;
    double high_threshold_pct;
    uint64_t low_frequency_khz;
    uint64_t high_frequency_khz;
    uint64_t interval_ms;
    int power_limit_enabled;
    uint64_t power_limit_pl1_w;
    uint64_t power_limit_pl2_w;
    int per_core_enabled;
    double per_core_low_threshold_pct;
    double per_core_high_threshold_pct;
    int game_affinity_enabled;
    uint64_t game_reserved_cores;
    int core_cap_enabled;
    char core_cap_preferred_cores[CPU_PREFERRED_CORES_MAX_LEN];
    uint64_t core_cap_turbo_khz;
    uint64_t core_cap_other_khz;
    int uncore_limit_enabled;
    uint64_t uncore_min_mhz;
    uint64_t uncore_max_mhz;
} CpuConfig;

/* Return 1 when PHYSICAL_CORE_ID appears in config->core_cap_preferred_cores. */
int cpu_config_is_preferred_core(const CpuConfig *config, unsigned int physical_core_id);

/* Fill a configuration structure with safe, conservative defaults. */
void cpu_config_defaults(CpuConfig *config);

/*
 * Load the known numeric keys from PATH.
 * Missing keys keep their default values; a missing file is not an error.
 */
int cpu_config_load(const char *path, CpuConfig *config, char *error, size_t error_size);

/* Write the canonical JSON representation used by the project. */
int cpu_config_write(const char *path,
                     const CpuConfig *config,
                     char *error,
                     size_t error_size);

/*
 * Validate logical relationships and, when CHECK_RANGE is non-zero, verify
 * that both selected frequencies fit inside the detected hardware range.
 */
int cpu_config_validate(const CpuConfig *config,
                        uint64_t min_khz,
                        uint64_t max_khz,
                        int check_range,
                        char *error,
                        size_t error_size);

#endif
