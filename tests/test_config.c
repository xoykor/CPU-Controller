/*
 * Testes da configuração de frequência.
 *
 * Estes testes verificam valores padrão, validação e o ciclo completo de
 * gravação + leitura do pequeno arquivo JSON usado pelo daemon.
 */

#define _POSIX_C_SOURCE 200809L

#include "config.h"

#include <assert.h>
#include <locale.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* Helper pequeno para conferir o texto JSON realmente gravado no disco. */
static char *read_file(const char *path) {
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    assert(fseek(file, 0, SEEK_END) == 0);
    long length = ftell(file);
    assert(length >= 0);
    rewind(file);

    char *contents = calloc((size_t)length + 1U, 1U);
    assert(contents != NULL);
    assert(fread(contents, 1U, (size_t)length, file) == (size_t)length);
    fclose(file);
    return contents;
}

/* Basic round-trip tests keep the hand-written tiny JSON parser honest. */
int main(void) {
    /*
     * Usa a locale real do processo. O CI executa também em pt_BR.UTF-8 para
     * garantir que o arquivo continue usando ponto decimal.
     */
    assert(setlocale(LC_ALL, "") != NULL);
    /* 1) Os padrões são o contrato usado quando ainda não existe configuração. */
    CpuConfig config;
    cpu_config_defaults(&config);

    assert(strcmp(config.governor, CPU_GOVERNOR_THRESHOLDS) == 0);
    assert(config.low_threshold_pct == 6.0);
    assert(config.high_threshold_pct == 10.0);
    assert(config.low_frequency_khz == 1200000);
    assert(config.high_frequency_khz == 3500000);
    assert(config.interval_ms == 500);
    assert(config.power_limit_enabled == 0);
    assert(config.power_limit_pl1_w == 0);
    assert(config.power_limit_pl2_w == 0);
    assert(config.per_core_enabled == 0);
    assert(config.per_core_low_threshold_pct == 30.0);
    assert(config.per_core_high_threshold_pct == 45.0);
    assert(config.game_affinity_enabled == 0);
    assert(config.game_reserved_cores == 2);

    /* 2) Uma configuração padrão deve passar pela mesma validação da GUI. */
    char error[256] = {0};
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) == 0);

    /* 3) A histerese inválida (limite baixo >= alto) precisa ser rejeitada. */
    config.low_threshold_pct = 20.0;
    config.high_threshold_pct = 10.0;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);

    char path[] = "/tmp/cpu-switch-config-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);

    cpu_config_defaults(&config);
    config.low_threshold_pct = 6.5;
    config.high_threshold_pct = 10.5;
    config.low_frequency_khz = 900000;
    config.high_frequency_khz = 3900000;
    assert(cpu_config_write(path, &config, error, sizeof(error)) == 0);

    /* JSON é formato de máquina: ponto é obrigatório mesmo com GUI em pt_BR. */
    char *written_json = read_file(path);
    assert(strstr(written_json, "\"low_threshold_pct\": 6.5") != NULL);
    assert(strstr(written_json, "\"high_threshold_pct\": 10.5") != NULL);
    assert(strstr(written_json, "6,5") == NULL);
    assert(strstr(written_json, "10,5") == NULL);
    free(written_json);

    CpuConfig loaded;
    assert(cpu_config_load(path, &loaded, error, sizeof(error)) == 0);
    assert(loaded.low_threshold_pct == 6.5);
    assert(loaded.high_threshold_pct == 10.5);
    assert(loaded.low_frequency_khz == 900000);
    assert(loaded.high_frequency_khz == 3900000);
    assert(loaded.power_limit_enabled == 0);

    /* 4) Limite de potência (PL1/PL2) com round-trip JSON e validações. */
    cpu_config_defaults(&config);
    config.power_limit_enabled = 1;
    config.power_limit_pl1_w = 90;
    config.power_limit_pl2_w = 90;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) == 0);
    assert(cpu_config_write(path, &config, error, sizeof(error)) == 0);
    assert(cpu_config_load(path, &loaded, error, sizeof(error)) == 0);
    assert(loaded.power_limit_enabled == 1);
    assert(loaded.power_limit_pl1_w == 90);
    assert(loaded.power_limit_pl2_w == 90);

    config.power_limit_pl2_w = 110;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) == 0);
    config.power_limit_pl1_w = 10;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);
    config.power_limit_pl1_w = 90;
    config.power_limit_pl2_w = 80;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);

    config.power_limit_enabled = 0;
    config.low_threshold_pct = NAN;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);

    /* 5) Compatibilidade retroativa: JSON antigo sem chaves de potência carrega sem erro. */
    FILE *legacy = fopen(path, "wb");
    assert(legacy != NULL);
    fputs("{\n  \"low_threshold_pct\": 15.0,\n  \"high_threshold_pct\": 20.0,\n"
          "  \"low_frequency_khz\": 1200000,\n  \"high_frequency_khz\": 3500000,\n"
          "  \"interval_ms\": 500\n}\n",
          legacy);
    fclose(legacy);
    assert(cpu_config_load(path, &loaded, error, sizeof(error)) == 0);
    assert(loaded.low_threshold_pct == 15.0);
    assert(loaded.power_limit_enabled == 0);
    assert(loaded.per_core_enabled == 0);
    assert(loaded.per_core_low_threshold_pct == 30.0);
    assert(loaded.per_core_high_threshold_pct == 45.0);
    assert(strcmp(loaded.governor, CPU_GOVERNOR_THRESHOLDS) == 0);

    /* 7) Seletor de governor nativo: round-trip JSON e validação. */
    cpu_config_defaults(&config);
    snprintf(config.governor, sizeof(config.governor), "schedutil");
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) == 0);
    assert(cpu_config_write(path, &config, error, sizeof(error)) == 0);
    assert(cpu_config_load(path, &loaded, error, sizeof(error)) == 0);
    assert(strcmp(loaded.governor, "schedutil") == 0);

    snprintf(config.governor, sizeof(config.governor), "../bad");
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);
    config.governor[0] = '\0';
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);

    /* 8) Afinidade automática de jogos: round-trip JSON e validação. */
    cpu_config_defaults(&config);
    config.game_affinity_enabled = 1;
    config.game_reserved_cores = 2;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) == 0);
    assert(cpu_config_write(path, &config, error, sizeof(error)) == 0);
    assert(cpu_config_load(path, &loaded, error, sizeof(error)) == 0);
    assert(loaded.game_affinity_enabled == 1);
    assert(loaded.game_reserved_cores == 2);

    config.game_reserved_cores = 0;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);

    /* 6) Boost por núcleo físico: round-trip JSON e validações. */
    cpu_config_defaults(&config);
    config.per_core_enabled = 1;
    config.per_core_low_threshold_pct = 25.5;
    config.per_core_high_threshold_pct = 55.5;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) == 0);
    assert(cpu_config_write(path, &config, error, sizeof(error)) == 0);
    assert(cpu_config_load(path, &loaded, error, sizeof(error)) == 0);
    assert(loaded.per_core_enabled == 1);
    assert(loaded.per_core_low_threshold_pct == 25.5);
    assert(loaded.per_core_high_threshold_pct == 55.5);

    config.per_core_low_threshold_pct = 60.0;
    config.per_core_high_threshold_pct = 50.0;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);
    config.per_core_low_threshold_pct = NAN;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);

    /* 9) Teto por núcleo preferencial e Uncore (MSR 0x620). */
    cpu_config_defaults(&config);
    assert(config.core_cap_enabled == 0);
    assert(config.uncore_limit_enabled == 0);
    config.core_cap_enabled = 1;
    snprintf(config.core_cap_preferred_cores, sizeof(config.core_cap_preferred_cores), "12,13");
    config.core_cap_turbo_khz = 3500000;
    config.core_cap_other_khz = 3000000;
    config.uncore_limit_enabled = 1;
    config.uncore_min_mhz = 1200;
    config.uncore_max_mhz = 2000;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) == 0);
    assert(cpu_config_is_preferred_core(&config, 12) == 1);
    assert(cpu_config_is_preferred_core(&config, 13) == 1);
    assert(cpu_config_is_preferred_core(&config, 0) == 0);
    assert(cpu_config_write(path, &config, error, sizeof(error)) == 0);
    assert(cpu_config_load(path, &loaded, error, sizeof(error)) == 0);
    assert(loaded.core_cap_enabled == 1);
    assert(strcmp(loaded.core_cap_preferred_cores, "12,13") == 0);
    assert(loaded.core_cap_turbo_khz == 3500000);
    assert(loaded.core_cap_other_khz == 3000000);
    assert(loaded.uncore_limit_enabled == 1);
    assert(loaded.uncore_min_mhz == 1200);
    assert(loaded.uncore_max_mhz == 2000);

    config.core_cap_other_khz = 3600000;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);
    config.core_cap_other_khz = 3000000;
    snprintf(config.core_cap_preferred_cores, sizeof(config.core_cap_preferred_cores), "abc");
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);
    snprintf(config.core_cap_preferred_cores, sizeof(config.core_cap_preferred_cores), "12,13");
    config.uncore_min_mhz = 2400;
    assert(cpu_config_validate(&config, 800000, 4000000, 1, error, sizeof(error)) != 0);

    unlink(path);
    puts("config tests: ok");
    return 0;
}
