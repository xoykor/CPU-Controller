/*
 * CPU Switch Control - daemon.c
 *
 * Processo de serviço que aplica a histerese de carga configurada pelo usuário.
 * Ele lê o uso total da CPU e alterna todas as políticas cpufreq entre a
 * frequência de baixa carga e a de alta carga.
 */

#define _POSIX_C_SOURCE 200809L

#include "config.h"
#include "cpu_linux.h"
#include "game_affinity.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define DEFAULT_CONFIG_PATH "/etc/cpu-clock-switch.json"

/*
 * The daemon is intentionally small: it samples total CPU usage, applies the
 * low/high threshold hysteresis, and asks cpu_linux.c to write cpufreq limits.
 * All GUI concerns and all undervolt logic live elsewhere.
 */
static volatile sig_atomic_t running = 1;

/* Handler mínimo de SIGINT/SIGTERM: apenas pede que o laço principal termine de forma limpa. */
static void handle_stop_signal(int signal_number) {
    (void)signal_number;
    running = 0;
}

/* Dorme pelo intervalo configurado e retoma corretamente quando nanosleep é interrompido por sinal. */
static void sleep_ms(uint64_t milliseconds) {
    struct timespec remaining = {
        .tv_sec = (time_t)(milliseconds / 1000U),
        .tv_nsec = (long)((milliseconds % 1000U) * 1000000ULL),
    };

    while (running && nanosleep(&remaining, &remaining) != 0 && errno == EINTR) {
        /* Resume the remaining part of the sleep after an unrelated signal. */
    }
}

static CpuConfig load_runtime_config(const char *path) {
    CpuConfig config;
    char error[256] = {0};

    if (cpu_config_load(path, &config, error, sizeof(error)) != 0) {
        fprintf(stderr,
                "cpu-clock-switch: %s; usando configuração padrão\n",
                error[0] != '\0' ? error : "falha ao ler configuração");
        cpu_config_defaults(&config);
    }

    if (cpu_config_validate(&config, 0, 0, 0, error, sizeof(error)) != 0) {
        fprintf(stderr,
                "cpu-clock-switch: configuração inválida (%s); usando padrões\n",
                error);
        cpu_config_defaults(&config);
    }

    return config;
}

/* Carrega configuração, coleta amostras de uso e mantém a máquina no estado LOW/HIGH usando histerese. */
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);

    if (argc == 2 && strcmp(argv[1], "--restore-power") == 0) {
        char error[256] = {0};
        if (cpu_linux_restore_default_power_limits(error, sizeof(error)) != 0) {
            fprintf(stderr, "cpu-clock-switch: %s\n", error);
            return 1;
        }
        return 0;
    }

    const char *config_path = getenv("CPU_CLOCK_SWITCH_CONFIG");
    if (config_path == NULL || *config_path == '\0') {
        config_path = DEFAULT_CONFIG_PATH;
    }

    CpuConfig config = load_runtime_config(config_path);

    /* Fail early instead of keeping a useless systemd service alive. */
    uint64_t hardware_min = 0;
    uint64_t hardware_max = 0;
    size_t policy_count = 0;
    char error[256] = {0};
    if (cpu_linux_detect_frequency_range(&hardware_min,
                                         &hardware_max,
                                         &policy_count,
                                         error,
                                         sizeof(error)) != 0) {
        fprintf(stderr, "cpu-clock-switch: %s\n", error);
        return 1;
    }

    (void)hardware_min;
    (void)hardware_max;
    fprintf(stdout,
            "cpu-clock-switch: controlando %zu política(s) cpufreq\n",
            policy_count);

    int use_thresholds = strcmp(config.governor, CPU_GOVERNOR_THRESHOLDS) == 0;
    CpuCoreTopology topology = {0};
    int *core_states = NULL;

    if (cpu_linux_detect_core_topology(&topology, error, sizeof(error)) != 0) {
        fprintf(stderr, "cpu-clock-switch: %s\n", error);
        return 1;
    }

    if (use_thresholds) {
        core_states = calloc(topology.group_count, sizeof(int));
        if (core_states == NULL) {
            fprintf(stderr, "cpu-clock-switch: memória insuficiente para estados por núcleo\n");
            cpu_linux_free_core_topology(&topology);
            return 1;
        }

        if (config.per_core_enabled) {
            fprintf(stdout,
                    "cpu-clock-switch: boost por núcleo ativo (%zu núcleo(s) físico(s), %.1f%% / %.1f%%)\n",
                    topology.group_count,
                    config.per_core_low_threshold_pct,
                    config.per_core_high_threshold_pct);
        }
    } else {
        if (cpu_linux_restore_all_frequency_range(error, sizeof(error)) != 0) {
            fprintf(stderr, "cpu-clock-switch: %s\n", error);
        }
        if (cpu_linux_set_all_governor(config.governor, error, sizeof(error)) == 0) {
            fprintf(stdout,
                    "cpu-clock-switch: governor nativo aplicado (%s) com faixa completa de frequência\n",
                    config.governor);
        } else {
            fprintf(stderr, "cpu-clock-switch: %s\n", error);
        }

        if (config.core_cap_enabled) {
            size_t pref_count = 0;
            size_t other_count = 0;
            for (size_t i = 0; i < topology.group_count; ++i) {
                const CpuCoreGroup *grp = &topology.groups[i];
                int is_pref = cpu_config_is_preferred_core(&config, grp->physical_core_id);
                uint64_t cap = is_pref ? config.core_cap_turbo_khz : config.core_cap_other_khz;
                if (cpu_linux_set_group_max_frequency(grp, cap, error, sizeof(error)) == 0) {
                    if (is_pref) {
                        ++pref_count;
                    } else {
                        ++other_count;
                    }
                } else {
                    fprintf(stderr, "cpu-clock-switch: %s\n", error);
                }
            }
            fprintf(stdout,
                    "cpu-clock-switch: teto por núcleo aplicado (%zu núcleo(s) preferencial(is) [%s] @ %llu MHz; %zu outro(s) @ %llu MHz)\n",
                    pref_count,
                    config.core_cap_preferred_cores,
                    (unsigned long long)(config.core_cap_turbo_khz / 1000ULL),
                    other_count,
                    (unsigned long long)(config.core_cap_other_khz / 1000ULL));
        }
    }

    int uncore_modified = 0;
    uint64_t orig_uncore_min_mhz = 0;
    uint64_t orig_uncore_max_mhz = 0;
    if (config.uncore_limit_enabled && cpu_linux_is_intel()) {
        if (cpu_linux_read_uncore_limits(&orig_uncore_min_mhz,
                                         &orig_uncore_max_mhz,
                                         error,
                                         sizeof(error)) == 0) {
            if (cpu_linux_set_uncore_limits(config.uncore_min_mhz,
                                            config.uncore_max_mhz,
                                            error,
                                            sizeof(error)) == 0) {
                uncore_modified = 1;
                fprintf(stdout,
                        "cpu-clock-switch: limite Uncore aplicado (%llu-%llu MHz, original %llu-%llu MHz)\n",
                        (unsigned long long)config.uncore_min_mhz,
                        (unsigned long long)config.uncore_max_mhz,
                        (unsigned long long)orig_uncore_min_mhz,
                        (unsigned long long)orig_uncore_max_mhz);
            } else {
                fprintf(stderr, "cpu-clock-switch: %s\n", error);
            }
        } else {
            fprintf(stderr, "cpu-clock-switch: %s\n", error);
        }
    }

    GameAffinityMonitor game_monitor = {0};
    if (config.game_affinity_enabled) {
        char summary[256] = {0};
        if (game_affinity_init(&game_monitor,
                               &topology,
                               config.game_reserved_cores,
                               summary,
                               sizeof(summary)) == 0) {
            fprintf(stdout, "cpu-clock-switch: afinidade de jogos: %s\n", summary);
        }
    }

    if (config.power_limit_enabled) {
        if (cpu_linux_set_power_limits(config.power_limit_pl1_w,
                                       config.power_limit_pl2_w,
                                       error,
                                       sizeof(error)) == 0) {
            fprintf(stdout,
                    "cpu-clock-switch: limite de potência aplicado (PL1=%llu W, PL2=%llu W)\n",
                    (unsigned long long)config.power_limit_pl1_w,
                    (unsigned long long)config.power_limit_pl2_w);
        } else {
            fprintf(stderr, "cpu-clock-switch: %s\n", error);
        }
    }

    struct sigaction action = {0};
    action.sa_handler = handle_stop_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);

    CpuStatSnapshot previous = {0};
    if (use_thresholds && cpu_linux_read_stat_snapshot(&previous, error, sizeof(error)) != 0) {
        fprintf(stderr, "cpu-clock-switch: %s\n", error);
        free(core_states);
        cpu_linux_free_core_topology(&topology);
        return 1;
    }

    enum {
        STATE_UNKNOWN,
        STATE_LOW,
        STATE_HIGH,
    } state = STATE_UNKNOWN;

    uint64_t power_check_ms = 0;
    uint64_t game_check_ms = 0;
    uint64_t loop_ms = use_thresholds ? config.interval_ms : 1000U;

    while (running) {
        sleep_ms(loop_ms);
        if (!running) {
            break;
        }

        power_check_ms += loop_ms;
        game_check_ms += loop_ms;
        if (game_monitor.active && game_check_ms >= 2000U) {
            game_affinity_tick(&game_monitor, game_check_ms);
            game_check_ms = 0;
        }
        if ((config.power_limit_enabled || uncore_modified) && power_check_ms >= 5000U) {
            power_check_ms = 0;
            if (config.power_limit_enabled) {
                CpuPowerLimits limits;
                if (cpu_linux_read_power_limits(&limits, error, sizeof(error)) == 0 &&
                    limits.available) {
                    uint64_t want_pl1 = config.power_limit_pl1_w * 1000000ULL;
                    uint64_t want_pl2 = config.power_limit_pl2_w * 1000000ULL;
                    uint64_t diff_pl1 = limits.pl1_uw > want_pl1 ? limits.pl1_uw - want_pl1
                                                                 : want_pl1 - limits.pl1_uw;
                    uint64_t diff_pl2 = limits.pl2_uw > want_pl2 ? limits.pl2_uw - want_pl2
                                                                 : want_pl2 - limits.pl2_uw;
                    if (diff_pl1 > 1000000ULL || (limits.has_pl2 && diff_pl2 > 1000000ULL)) {
                        if (cpu_linux_set_power_limits(config.power_limit_pl1_w,
                                                       config.power_limit_pl2_w,
                                                       error,
                                                       sizeof(error)) != 0) {
                            fprintf(stderr, "cpu-clock-switch: %s\n", error);
                        }
                    }
                }
            }
            if (uncore_modified) {
                uint64_t cur_umin = 0;
                uint64_t cur_umax = 0;
                if (cpu_linux_read_uncore_limits(&cur_umin, &cur_umax, error, sizeof(error)) == 0 &&
                    (cur_umin != (config.uncore_min_mhz / 100ULL) * 100ULL ||
                     cur_umax != (config.uncore_max_mhz / 100ULL) * 100ULL)) {
                    (void)cpu_linux_set_uncore_limits(config.uncore_min_mhz,
                                                      config.uncore_max_mhz,
                                                      error,
                                                      sizeof(error));
                }
            }
        }

        if (!use_thresholds) {
            continue;
        }

        CpuStatSnapshot current;
        if (cpu_linux_read_stat_snapshot(&current, error, sizeof(error)) != 0) {
            fprintf(stderr, "cpu-clock-switch: %s\n", error);
            continue;
        }

        double usage = cpu_linux_usage_percent(&previous.aggregate, &current.aggregate);

        if (usage < config.low_threshold_pct) {
            if (!config.per_core_enabled && state != STATE_LOW) {
                if (cpu_linux_set_all_policy_frequency(config.low_frequency_khz,
                                                       config.low_frequency_khz,
                                                       error,
                                                       sizeof(error)) == 0) {
                    state = STATE_LOW;
                } else {
                    fprintf(stderr, "cpu-clock-switch: %s\n", error);
                }
            } else if (config.per_core_enabled) {
                state = STATE_LOW;
            }
        } else if (usage > config.high_threshold_pct) {
            if (!config.per_core_enabled && state != STATE_HIGH) {
                if (cpu_linux_set_all_policy_frequency(config.high_frequency_khz,
                                                       config.low_frequency_khz,
                                                       error,
                                                       sizeof(error)) == 0) {
                    state = STATE_HIGH;
                } else {
                    fprintf(stderr, "cpu-clock-switch: %s\n", error);
                }
            } else if (config.per_core_enabled) {
                state = STATE_HIGH;
            }
        }

        if (config.per_core_enabled) {
            for (size_t i = 0; i < topology.group_count; ++i) {
                int desired = core_states[i];
                if (state == STATE_HIGH) {
                    desired = STATE_HIGH;
                } else {
                    double core_usage = cpu_linux_core_group_usage_percent(&topology.groups[i],
                                                                           &previous,
                                                                           &current);
                    if (core_usage > config.per_core_high_threshold_pct) {
                        desired = STATE_HIGH;
                    } else if (core_usage < config.per_core_low_threshold_pct) {
                        desired = STATE_LOW;
                    } else if (desired == STATE_UNKNOWN && state == STATE_LOW) {
                        desired = STATE_LOW;
                    }
                }

                if (desired != STATE_UNKNOWN && desired != core_states[i]) {
                    uint64_t target = (desired == STATE_HIGH) ? config.high_frequency_khz
                                                              : config.low_frequency_khz;
                    if (cpu_linux_set_group_frequency(&topology.groups[i],
                                                      target,
                                                      config.low_frequency_khz,
                                                      error,
                                                      sizeof(error)) == 0) {
                        core_states[i] = desired;
                    } else {
                        fprintf(stderr, "cpu-clock-switch: %s\n", error);
                    }
                }
            }
        }

        previous = current;
    }

    if (uncore_modified) {
        (void)cpu_linux_set_uncore_limits(orig_uncore_min_mhz,
                                          orig_uncore_max_mhz,
                                          error,
                                          sizeof(error));
    }

    free(core_states);
    cpu_linux_free_core_topology(&topology);
    return 0;
}
