/*
 * CPU Switch Control - config.c
 *
 * Leitura, gravação e validação da configuração do daemon de frequência.
 * O formato JSON é propositalmente pequeno; o parser lê apenas as chaves que o
 * programa conhece, mantendo o código sem dependência de uma biblioteca JSON.
 */

#include "config.h"
#include "numeric_ascii.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------- */
/* Small error-reporting helpers                                              */
/* ------------------------------------------------------------------------- */

/* Copia uma mensagem de erro para o buffer do chamador quando ele foi fornecido. */
static void set_error(char *buffer, size_t size, const char *message) {
    if (buffer != NULL && size > 0) {
        snprintf(buffer, size, "%s", message);
    }
}

/* Formata erros de sistema preservando o contexto da operação e a mensagem de errno. */
static void set_errno_error(char *buffer,
                            size_t size,
                            const char *prefix,
                            const char *path) {
    if (buffer != NULL && size > 0) {
        snprintf(buffer, size, "%s %s: %s", prefix, path, strerror(errno));
    }
}

/* ------------------------------------------------------------------------- */
/* Minimal JSON reader                                                        */
/* ------------------------------------------------------------------------- */

/*
 * The configuration schema contains only five numeric fields. Pulling in a
 * full JSON library would add a dependency for a format this small, so the
 * reader below intentionally looks up only the exact keys this program owns.
 * Unknown JSON keys are ignored, which also gives us forward compatibility.
 */
static char *read_entire_file(const char *path,
                              int *missing,
                              char *error,
                              size_t error_size) {
    *missing = 0;

    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        if (errno == ENOENT) {
            *missing = 1;
            return NULL;
        }
        set_errno_error(error, error_size, "Não foi possível abrir", path);
        return NULL;
    }

    if (fseek(file, 0, SEEK_END) != 0) {
        set_error(error, error_size, "Não foi possível medir o arquivo de configuração.");
        fclose(file);
        return NULL;
    }

    long length = ftell(file);
    if (length < 0 || length > 1024L * 1024L) {
        set_error(error, error_size, "Arquivo de configuração inválido ou grande demais.");
        fclose(file);
        return NULL;
    }
    rewind(file);

    char *contents = calloc((size_t)length + 1U, 1U);
    if (contents == NULL) {
        set_error(error, error_size, "Memória insuficiente para ler a configuração.");
        fclose(file);
        return NULL;
    }

    if (length > 0 && fread(contents, 1U, (size_t)length, file) != (size_t)length) {
        set_error(error, error_size, "Falha ao ler o arquivo de configuração.");
        free(contents);
        fclose(file);
        return NULL;
    }

    fclose(file);
    return contents;
}

/* Return a pointer to the text immediately after the ':' of KEY. */
static const char *find_json_value(const char *json, const char *key) {
    char needle[96];
    snprintf(needle, sizeof(needle), "\"%s\"", key);

    const char *position = strstr(json, needle);
    if (position == NULL) {
        return NULL;
    }

    position = strchr(position + strlen(needle), ':');
    return position == NULL ? NULL : position + 1;
}

/* Localiza uma chave numérica no JSON simples e converte seu valor para double. */
static int parse_double_field(const char *json, const char *key, double *value) {
    const char *position = find_json_value(json, key);
    if (position == NULL) {
        return 0; /* Missing fields deliberately keep their defaults. */
    }

    char *end = NULL;
    errno = 0;
    double parsed = numeric_ascii_strtod(position, &end);
    if (position == end || errno != 0 || !isfinite(parsed)) {
        return -1;
    }

    *value = parsed;
    return 1;
}

/* Lê um booleano do JSON (true/false ou 1/0), usado para flags opcionais. */
static int parse_bool_field(const char *json, const char *key, int *value) {
    const char *position = find_json_value(json, key);
    if (position == NULL) {
        return 0;
    }

    while (isspace((unsigned char)*position)) {
        ++position;
    }

    if (strncmp(position, "true", 4) == 0 &&
        !isalnum((unsigned char)position[4])) {
        *value = 1;
        return 1;
    }
    if (strncmp(position, "false", 5) == 0 &&
        !isalnum((unsigned char)position[5])) {
        *value = 0;
        return 1;
    }
    if ((position[0] == '1' || position[0] == '0') &&
        !isalnum((unsigned char)position[1])) {
        *value = position[0] == '1' ? 1 : 0;
        return 1;
    }
    return -1;
}

/* Lê um inteiro sem sinal do JSON, usado para frequências e intervalos em milissegundos. */
static int parse_u64_field(const char *json, const char *key, uint64_t *value) {
    const char *position = find_json_value(json, key);
    if (position == NULL) {
        return 0;
    }

    while (isspace((unsigned char)*position)) {
        ++position;
    }
    if (*position == '-') {
        return -1;
    }

    char *end = NULL;
    errno = 0;
    unsigned long long parsed = strtoull(position, &end, 10);
    if (position == end || errno != 0) {
        return -1;
    }

    *value = (uint64_t)parsed;
    return 1;
}

/* Lê uma string simples entre aspas do JSON. */
static int parse_string_field(const char *json,
                              const char *key,
                              char *out,
                              size_t out_size) {
    const char *position = find_json_value(json, key);
    if (position == NULL) {
        return 0;
    }

    while (isspace((unsigned char)*position)) {
        ++position;
    }
    if (*position != '"') {
        return -1;
    }
    ++position;

    const char *end = strchr(position, '"');
    if (end == NULL) {
        return -1;
    }

    size_t len = (size_t)(end - position);
    if (len >= out_size) {
        return -1;
    }

    memcpy(out, position, len);
    out[len] = '\0';
    return 1;
}

static int is_valid_governor_name(const char *name) {
    if (name == NULL || name[0] == '\0') {
        return 0;
    }
    size_t len = 0;
    for (const char *p = name; *p != '\0'; ++p) {
        unsigned char c = (unsigned char)*p;
        if (!isalnum(c) && c != '_' && c != '-') {
            return 0;
        }
        if (++len >= CPU_GOVERNOR_MAX_LEN) {
            return 0;
        }
    }
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Public configuration API                                                   */
/* ------------------------------------------------------------------------- */

static int parse_preferred_cores_list(const char *text,
                                      unsigned int *out_ids,
                                      size_t max_ids,
                                      size_t *out_count) {
    if (text == NULL) {
        return -1;
    }
    size_t count = 0;
    const char *p = text;
    while (*p != '\0') {
        while (*p == ' ' || *p == '\t' || *p == ',') {
            ++p;
        }
        if (*p == '\0') {
            break;
        }
        if (!isdigit((unsigned char)*p)) {
            return -1;
        }
        char *end = NULL;
        unsigned long value = strtoul(p, &end, 10);
        if (end == p || value > 255UL) {
            return -1;
        }
        while (*end == ' ' || *end == '\t') {
            ++end;
        }
        if (*end != '\0' && *end != ',') {
            return -1;
        }
        if (out_ids != NULL && count < max_ids) {
            out_ids[count] = (unsigned int)value;
        }
        ++count;
        p = (*end == ',') ? (end + 1) : end;
    }
    if (out_count != NULL) {
        *out_count = count;
    }
    return count > 0 ? 0 : -1;
}

int cpu_config_is_preferred_core(const CpuConfig *config, unsigned int physical_core_id) {
    if (config == NULL || !config->core_cap_enabled) {
        return 0;
    }
    unsigned int ids[64];
    size_t count = 0;
    if (parse_preferred_cores_list(config->core_cap_preferred_cores, ids, 64, &count) != 0) {
        return 0;
    }
    if (count > 64) {
        count = 64;
    }
    for (size_t i = 0; i < count; ++i) {
        if (ids[i] == physical_core_id) {
            return 1;
        }
    }
    return 0;
}

/* Define valores conservadores usados quando ainda não existe arquivo de configuração válido. */
void cpu_config_defaults(CpuConfig *config) {
    if (config == NULL) {
        return;
    }

    snprintf(config->governor, sizeof(config->governor), "%s", CPU_GOVERNOR_THRESHOLDS);
    config->low_threshold_pct = 6.0;
    config->high_threshold_pct = 10.0;
    config->low_frequency_khz = 1200000;
    config->high_frequency_khz = 3500000;
    config->interval_ms = 500;
    config->power_limit_enabled = 0;
    config->power_limit_pl1_w = 0;
    config->power_limit_pl2_w = 0;
    config->per_core_enabled = 0;
    config->per_core_low_threshold_pct = 30.0;
    config->per_core_high_threshold_pct = 45.0;
    config->game_affinity_enabled = 0;
    config->game_reserved_cores = 2;
    config->core_cap_enabled = 0;
    config->core_cap_preferred_cores[0] = '\0';
    config->core_cap_turbo_khz = 3500000;
    config->core_cap_other_khz = 3000000;
    config->uncore_limit_enabled = 0;
    config->uncore_min_mhz = 1200;
    config->uncore_max_mhz = 2000;
}

/* Carrega apenas as chaves conhecidas; campos ausentes continuam com seus valores padrão. */
int cpu_config_load(const char *path,
                    CpuConfig *config,
                    char *error,
                    size_t error_size) {
    if (path == NULL || config == NULL) {
        set_error(error, error_size, "Parâmetros inválidos ao carregar configuração.");
        return -1;
    }

    cpu_config_defaults(config);
    if (error != NULL && error_size > 0) {
        error[0] = '\0';
    }

    int missing = 0;
    char *json = read_entire_file(path, &missing, error, error_size);
    if (json == NULL) {
        return missing ? 0 : -1;
    }

    int invalid = 0;
    invalid |= parse_string_field(json,
                                  "governor",
                                  config->governor,
                                  sizeof(config->governor)) < 0;
    invalid |= parse_double_field(json, "low_threshold_pct", &config->low_threshold_pct) < 0;
    invalid |= parse_double_field(json, "high_threshold_pct", &config->high_threshold_pct) < 0;
    invalid |= parse_u64_field(json, "low_frequency_khz", &config->low_frequency_khz) < 0;
    invalid |= parse_u64_field(json, "high_frequency_khz", &config->high_frequency_khz) < 0;
    invalid |= parse_u64_field(json, "interval_ms", &config->interval_ms) < 0;
    invalid |= parse_bool_field(json, "power_limit_enabled", &config->power_limit_enabled) < 0;
    invalid |= parse_u64_field(json, "power_limit_pl1_w", &config->power_limit_pl1_w) < 0;
    invalid |= parse_u64_field(json, "power_limit_pl2_w", &config->power_limit_pl2_w) < 0;
    invalid |= parse_bool_field(json, "per_core_enabled", &config->per_core_enabled) < 0;
    invalid |= parse_double_field(json,
                                  "per_core_low_threshold_pct",
                                  &config->per_core_low_threshold_pct) < 0;
    invalid |= parse_double_field(json,
                                  "per_core_high_threshold_pct",
                                  &config->per_core_high_threshold_pct) < 0;
    invalid |= parse_bool_field(json,
                                "game_affinity_enabled",
                                &config->game_affinity_enabled) < 0;
    invalid |= parse_u64_field(json,
                               "game_reserved_cores",
                               &config->game_reserved_cores) < 0;
    invalid |= parse_bool_field(json,
                                "core_cap_enabled",
                                &config->core_cap_enabled) < 0;
    invalid |= parse_string_field(json,
                                  "core_cap_preferred_cores",
                                  config->core_cap_preferred_cores,
                                  sizeof(config->core_cap_preferred_cores)) < 0;
    invalid |= parse_u64_field(json,
                               "core_cap_turbo_khz",
                               &config->core_cap_turbo_khz) < 0;
    invalid |= parse_u64_field(json,
                               "core_cap_other_khz",
                               &config->core_cap_other_khz) < 0;
    invalid |= parse_bool_field(json,
                                "uncore_limit_enabled",
                                &config->uncore_limit_enabled) < 0;
    invalid |= parse_u64_field(json,
                               "uncore_min_mhz",
                               &config->uncore_min_mhz) < 0;
    invalid |= parse_u64_field(json,
                               "uncore_max_mhz",
                               &config->uncore_max_mhz) < 0;

    free(json);

    if (invalid) {
        set_error(error, error_size, "Configuração JSON contém um valor inválido.");
        return -1;
    }
    return 0;
}

/* Serializa a configuração em JSON legível para humanos e estável entre versões. */
int cpu_config_write(const char *path,
                     const CpuConfig *config,
                     char *error,
                     size_t error_size) {
    if (path == NULL || config == NULL) {
        set_error(error, error_size, "Parâmetros inválidos ao salvar configuração.");
        return -1;
    }

    FILE *file = fopen(path, "wb");
    if (file == NULL) {
        set_errno_error(error, error_size, "Não foi possível gravar", path);
        return -1;
    }

    /*
     * JSON sempre usa ponto decimal, mesmo quando a interface está em pt_BR.
     * Formatamos os doubles separadamente para não deixar fprintf herdar
     * LC_NUMERIC e produzir JSON inválido como "6,0".
     */
    char low_threshold[64];
    char high_threshold[64];
    char per_core_low_threshold[64];
    char per_core_high_threshold[64];
    if (numeric_ascii_format_double(low_threshold,
                                    sizeof(low_threshold),
                                    1,
                                    config->low_threshold_pct) < 0 ||
        numeric_ascii_format_double(high_threshold,
                                    sizeof(high_threshold),
                                    1,
                                    config->high_threshold_pct) < 0 ||
        numeric_ascii_format_double(per_core_low_threshold,
                                    sizeof(per_core_low_threshold),
                                    1,
                                    config->per_core_low_threshold_pct) < 0 ||
        numeric_ascii_format_double(per_core_high_threshold,
                                    sizeof(per_core_high_threshold),
                                    1,
                                    config->per_core_high_threshold_pct) < 0) {
        fclose(file);
        set_error(error, error_size, "Falha ao formatar valores numéricos da configuração.");
        return -1;
    }

    int written = fprintf(file,
                          "{\n"
                          "  \"governor\": \"%s\",\n"
                          "  \"low_threshold_pct\": %s,\n"
                          "  \"high_threshold_pct\": %s,\n"
                          "  \"low_frequency_khz\": %llu,\n"
                          "  \"high_frequency_khz\": %llu,\n"
                          "  \"interval_ms\": %llu,\n"
                          "  \"power_limit_enabled\": %s,\n"
                          "  \"power_limit_pl1_w\": %llu,\n"
                          "  \"power_limit_pl2_w\": %llu,\n"
                          "  \"per_core_enabled\": %s,\n"
                          "  \"per_core_low_threshold_pct\": %s,\n"
                          "  \"per_core_high_threshold_pct\": %s,\n"
                          "  \"game_affinity_enabled\": %s,\n"
                          "  \"game_reserved_cores\": %llu,\n"
                          "  \"core_cap_enabled\": %s,\n"
                          "  \"core_cap_preferred_cores\": \"%s\",\n"
                          "  \"core_cap_turbo_khz\": %llu,\n"
                          "  \"core_cap_other_khz\": %llu,\n"
                          "  \"uncore_limit_enabled\": %s,\n"
                          "  \"uncore_min_mhz\": %llu,\n"
                          "  \"uncore_max_mhz\": %llu\n"
                          "}\n",
                          config->governor[0] != '\0' ? config->governor : CPU_GOVERNOR_THRESHOLDS,
                          low_threshold,
                          high_threshold,
                          (unsigned long long)config->low_frequency_khz,
                          (unsigned long long)config->high_frequency_khz,
                          (unsigned long long)config->interval_ms,
                          config->power_limit_enabled ? "true" : "false",
                          (unsigned long long)config->power_limit_pl1_w,
                          (unsigned long long)config->power_limit_pl2_w,
                          config->per_core_enabled ? "true" : "false",
                          per_core_low_threshold,
                          per_core_high_threshold,
                          config->game_affinity_enabled ? "true" : "false",
                          (unsigned long long)config->game_reserved_cores,
                          config->core_cap_enabled ? "true" : "false",
                          config->core_cap_preferred_cores,
                          (unsigned long long)config->core_cap_turbo_khz,
                          (unsigned long long)config->core_cap_other_khz,
                          config->uncore_limit_enabled ? "true" : "false",
                          (unsigned long long)config->uncore_min_mhz,
                          (unsigned long long)config->uncore_max_mhz);

    if (written < 0 || fclose(file) != 0) {
        set_error(error, error_size, "Falha ao finalizar o arquivo de configuração.");
        return -1;
    }
    return 0;
}

/* Centraliza todas as regras que precisam valer antes de salvar ou iniciar o daemon. */
int cpu_config_validate(const CpuConfig *config,
                        uint64_t min_khz,
                        uint64_t max_khz,
                        int check_range,
                        char *error,
                        size_t error_size) {
    if (config == NULL) {
        set_error(error, error_size, "Configuração ausente.");
        return -1;
    }

    if (!is_valid_governor_name(config->governor)) {
        set_error(error, error_size, "Nome de governor inválido.");
        return -1;
    }

    if (strcmp(config->governor, CPU_GOVERNOR_THRESHOLDS) == 0) {
        if (!isfinite(config->low_threshold_pct) ||
            config->low_threshold_pct < 0.0 ||
            config->low_threshold_pct >= 100.0) {
            set_error(error, error_size, "O limite inferior deve estar entre 0 e 99%.");
            return -1;
        }
        if (!isfinite(config->high_threshold_pct) ||
            config->high_threshold_pct <= 0.0 ||
            config->high_threshold_pct > 100.0) {
            set_error(error, error_size, "O limite superior deve estar entre 1 e 100%.");
            return -1;
        }
        if (config->low_threshold_pct >= config->high_threshold_pct) {
            set_error(error, error_size, "O limite inferior precisa ser menor que o superior.");
            return -1;
        }
        if (config->low_frequency_khz > config->high_frequency_khz) {
            set_error(error, error_size, "A frequência baixa precisa ser menor ou igual à alta.");
            return -1;
        }
        if (config->interval_ms < 100 || config->interval_ms > 5000) {
            set_error(error, error_size, "O intervalo deve ficar entre 100 e 5000 ms.");
            return -1;
        }

        if (check_range &&
            (config->low_frequency_khz < min_khz ||
             config->low_frequency_khz > max_khz ||
             config->high_frequency_khz < min_khz ||
             config->high_frequency_khz > max_khz)) {
            set_error(error, error_size, "As frequências escolhidas estão fora da faixa detectada.");
            return -1;
        }

        if (config->per_core_enabled) {
            if (!isfinite(config->per_core_low_threshold_pct) ||
                config->per_core_low_threshold_pct < 0.0 ||
                config->per_core_low_threshold_pct >= 100.0) {
                set_error(error,
                          error_size,
                          "O limite inferior por núcleo deve estar entre 0 e 99%.");
                return -1;
            }
            if (!isfinite(config->per_core_high_threshold_pct) ||
                config->per_core_high_threshold_pct <= 0.0 ||
                config->per_core_high_threshold_pct > 100.0) {
                set_error(error,
                          error_size,
                          "O limite superior por núcleo deve estar entre 1 e 100%.");
                return -1;
            }
            if (config->per_core_low_threshold_pct >= config->per_core_high_threshold_pct) {
                set_error(error,
                          error_size,
                          "O limite inferior por núcleo precisa ser menor que o superior.");
                return -1;
            }
        }
    }

    if (config->power_limit_enabled) {
        if (config->power_limit_pl1_w < CPU_POWER_LIMIT_MIN_W ||
            config->power_limit_pl1_w > CPU_POWER_LIMIT_MAX_W) {
            if (error != NULL && error_size > 0) {
                snprintf(error,
                         error_size,
                         "A potência contínua (PL1) deve ficar entre %u e %u W.",
                         CPU_POWER_LIMIT_MIN_W,
                         CPU_POWER_LIMIT_MAX_W);
            }
            return -1;
        }
        if (config->power_limit_pl2_w < CPU_POWER_LIMIT_MIN_W ||
            config->power_limit_pl2_w > CPU_POWER_LIMIT_MAX_W) {
            if (error != NULL && error_size > 0) {
                snprintf(error,
                         error_size,
                         "A potência de pico (PL2) deve ficar entre %u e %u W.",
                         CPU_POWER_LIMIT_MIN_W,
                         CPU_POWER_LIMIT_MAX_W);
            }
            return -1;
        }
        if (config->power_limit_pl2_w < config->power_limit_pl1_w) {
            set_error(error,
                      error_size,
                      "A potência de pico (PL2) precisa ser maior ou igual à contínua (PL1).");
            return -1;
        }
    }

    if (config->game_affinity_enabled) {
        if (config->game_reserved_cores < 1 || config->game_reserved_cores > 16) {
            set_error(error,
                      error_size,
                      "A quantidade de núcleos reservados para o sistema deve ficar entre 1 e 16.");
            return -1;
        }
    }

    if (config->core_cap_enabled) {
        if (parse_preferred_cores_list(config->core_cap_preferred_cores, NULL, 0, NULL) != 0) {
            set_error(error,
                      error_size,
                      "Lista de núcleos preferenciais inválida (use ex.: 12,13).");
            return -1;
        }
        if (config->core_cap_other_khz == 0 || config->core_cap_turbo_khz == 0 ||
            config->core_cap_other_khz > config->core_cap_turbo_khz) {
            set_error(error,
                      error_size,
                      "O teto dos demais núcleos deve ser menor ou igual ao dos preferenciais.");
            return -1;
        }
        if (check_range &&
            (config->core_cap_other_khz < min_khz || config->core_cap_other_khz > max_khz ||
             config->core_cap_turbo_khz < min_khz || config->core_cap_turbo_khz > max_khz)) {
            set_error(error,
                      error_size,
                      "Os tetos por núcleo estão fora da faixa detectada da CPU.");
            return -1;
        }
    }

    if (config->uncore_limit_enabled) {
        if (config->uncore_min_mhz < CPU_UNCORE_MIN_MHZ ||
            config->uncore_max_mhz > CPU_UNCORE_MAX_MHZ ||
            config->uncore_min_mhz > config->uncore_max_mhz) {
            set_error(error,
                      error_size,
                      "Faixa de Uncore inválida (use 800 a 6000 MHz, mínimo <= máximo).");
            return -1;
        }
    }

    return 0;
}
