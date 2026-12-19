/*
 * CPU Switch Control - cpu_linux.c
 *
 * Integração direta com interfaces do kernel Linux: /proc/stat para uso de CPU,
 * sysfs/cpufreq para frequências e /proc/cpuinfo para identificação do fabricante.
 * Nenhuma decisão de interface gráfica fica neste módulo.
 */

#define _POSIX_C_SOURCE 200809L

#include "cpu_linux.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CPUFREQ_PATH "/sys/devices/system/cpu/cpufreq"
#define POWERCAP_PATH "/sys/class/powercap"
#define MSR_PATH_CPU0 "/dev/cpu/0/msr"
#define MSR_UNCORE_RATIO_LIMIT 0x620

/* ------------------------------------------------------------------------- */
/* Generic file helpers                                                       */
/* ------------------------------------------------------------------------- */

/* Helper local para devolver mensagens de erro sem depender da interface gráfica. */
static void set_error(char *buffer, size_t size, const char *message) {
    if (buffer != NULL && size > 0) {
        snprintf(buffer, size, "%s", message);
    }
}

/* Lê um único inteiro de um arquivo sysfs, padrão usado por quase todos os atributos cpufreq. */
static int read_u64_file(const char *path, uint64_t *value) {
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        return -1;
    }

    unsigned long long parsed = 0;
    int result = fscanf(file, "%llu", &parsed) == 1 ? 0 : -1;
    fclose(file);

    if (result == 0) {
        *value = (uint64_t)parsed;
    }
    return result;
}

/* Escreve um inteiro em sysfs; o daemon já roda com privilégios suficientes para isso. */
static int write_u64_file(const char *path, uint64_t value) {
    FILE *file = fopen(path, "w");
    if (file == NULL) {
        return -1;
    }

    int result = fprintf(file, "%llu", (unsigned long long)value) >= 0 ? 0 : -1;
    if (fclose(file) != 0) {
        result = -1;
    }
    return result;
}

static int read_first_line_file(const char *path, char *buffer, size_t buffer_size) {
    if (buffer == NULL || buffer_size == 0) {
        return -1;
    }
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        return -1;
    }
    int ok = fgets(buffer, (int)buffer_size, file) != NULL;
    fclose(file);
    if (!ok) {
        return -1;
    }
    size_t len = strlen(buffer);
    while (len > 0 && (buffer[len - 1] == '\n' || buffer[len - 1] == '\r' ||
                       buffer[len - 1] == ' ' || buffer[len - 1] == '\t')) {
        buffer[--len] = '\0';
    }
    return len > 0 ? 0 : -1;
}

static int write_string_file(const char *path, const char *text) {
    FILE *file = fopen(path, "w");
    if (file == NULL) {
        return -1;
    }
    int result = fputs(text, file) >= 0 ? 0 : -1;
    if (fclose(file) != 0) {
        result = -1;
    }
    return result;
}

/* cpufreq directories we care about are named policy0, policy1, ... */
/* Filtra somente diretórios policyN dentro de /sys/devices/system/cpu/cpufreq. */
static int is_policy_name(const char *name) {
    if (strncmp(name, "policy", 6) != 0 || name[6] == '\0') {
        return 0;
    }

    for (const char *cursor = name + 6; *cursor != '\0'; ++cursor) {
        if (*cursor < '0' || *cursor > '9') {
            return 0;
        }
    }
    return 1;
}

/* Monta com segurança o caminho de um atributo pertencente a uma política cpufreq. */
static int build_policy_file_path(char *buffer,
                                  size_t buffer_size,
                                  const char *policy_name,
                                  const char *file_name) {
    int written = snprintf(buffer,
                           buffer_size,
                           "%s/%s/%s",
                           CPUFREQ_PATH,
                           policy_name,
                           file_name);
    return written >= 0 && (size_t)written < buffer_size ? 0 : -1;
}

/* ------------------------------------------------------------------------- */
/* CPU usage                                                                  */
/* ------------------------------------------------------------------------- */

/* Faz o parsing de uma linha cpu ou cpuN de /proc/stat em CpuTimes. */
static int parse_proc_stat_line(const char *line, CpuTimes *times) {
    const char *cursor = line;
    if (strncmp(cursor, "cpu", 3) != 0) {
        return -1;
    }
    cursor += 3;
    while (*cursor >= '0' && *cursor <= '9') {
        ++cursor;
    }
    if (*cursor != ' ' && *cursor != '\t') {
        return -1;
    }

    unsigned long long user = 0;
    unsigned long long nice = 0;
    unsigned long long system = 0;
    unsigned long long idle = 0;
    unsigned long long iowait = 0;
    unsigned long long irq = 0;
    unsigned long long softirq = 0;
    unsigned long long steal = 0;

    int count = sscanf(cursor,
                       " %llu %llu %llu %llu %llu %llu %llu %llu",
                       &user,
                       &nice,
                       &system,
                       &idle,
                       &iowait,
                       &irq,
                       &softirq,
                       &steal);
    if (count < 4) {
        return -1;
    }

    times->idle = idle + (count >= 5 ? iowait : 0);
    times->total = user + nice + system + idle + iowait + irq + softirq + steal;
    return 0;
}

/* Lê a primeira linha de /proc/stat e soma os contadores necessários para calcular uso total. */
int cpu_linux_read_times(CpuTimes *times, char *error, size_t error_size) {
    if (times == NULL) {
        set_error(error, error_size, "Destino inválido para leitura de uso da CPU.");
        return -1;
    }

    FILE *file = fopen("/proc/stat", "r");
    if (file == NULL) {
        if (error != NULL && error_size > 0) {
            snprintf(error, error_size, "Não foi possível abrir /proc/stat: %s", strerror(errno));
        }
        return -1;
    }

    char line[1024];
    if (fgets(line, sizeof(line), file) == NULL) {
        fclose(file);
        set_error(error, error_size, "Não foi possível ler a linha global de /proc/stat.");
        return -1;
    }
    fclose(file);

    if (parse_proc_stat_line(line, times) != 0) {
        set_error(error, error_size, "Formato inesperado em /proc/stat.");
        return -1;
    }
    return 0;
}

/* Lê em uma única passagem os contadores globais e por CPU lógico de /proc/stat. */
int cpu_linux_read_stat_snapshot(CpuStatSnapshot *snapshot,
                                 char *error,
                                 size_t error_size) {
    if (snapshot == NULL) {
        set_error(error, error_size, "Destino inválido para leitura de uso da CPU.");
        return -1;
    }

    memset(snapshot, 0, sizeof(*snapshot));

    FILE *file = fopen("/proc/stat", "r");
    if (file == NULL) {
        if (error != NULL && error_size > 0) {
            snprintf(error, error_size, "Não foi possível abrir /proc/stat: %s", strerror(errno));
        }
        return -1;
    }

    char line[1024];
    int have_aggregate = 0;
    while (fgets(line, sizeof(line), file) != NULL) {
        if (strncmp(line, "cpu ", 4) == 0 || strncmp(line, "cpu\t", 4) == 0) {
            if (parse_proc_stat_line(line, &snapshot->aggregate) != 0) {
                fclose(file);
                set_error(error, error_size, "Formato inesperado na linha global de /proc/stat.");
                return -1;
            }
            have_aggregate = 1;
        } else if (strncmp(line, "cpu", 3) == 0 && line[3] >= '0' && line[3] <= '9') {
            char *end = NULL;
            unsigned long cpu_id = strtoul(line + 3, &end, 10);
            if (end != line + 3 && cpu_id < CPU_MAX_CPUS) {
                CpuTimes times;
                if (parse_proc_stat_line(line, &times) == 0) {
                    snapshot->cpus[cpu_id] = times;
                    snapshot->present[cpu_id] = 1;
                    if ((size_t)cpu_id > snapshot->max_cpu_index) {
                        snapshot->max_cpu_index = (size_t)cpu_id;
                    }
                }
            }
        }
    }
    fclose(file);

    if (!have_aggregate) {
        set_error(error, error_size, "Linha global ausente em /proc/stat.");
        return -1;
    }
    return 0;
}

/* Calcula uso entre duas amostras; nunca tenta derivar porcentagem de uma amostra isolada. */
double cpu_linux_usage_percent(const CpuTimes *previous, const CpuTimes *current) {
    if (previous == NULL || current == NULL || current->total <= previous->total) {
        return 0.0;
    }

    uint64_t total_delta = current->total - previous->total;
    uint64_t idle_delta = current->idle >= previous->idle ? current->idle - previous->idle : 0;
    double usage = 100.0 * (1.0 - (double)idle_delta / (double)total_delta);

    if (usage < 0.0) {
        return 0.0;
    }
    if (usage > 100.0) {
        return 100.0;
    }
    return usage;
}

/* ------------------------------------------------------------------------- */
/* cpufreq discovery                                                          */
/* ------------------------------------------------------------------------- */

/* Descobre a interseção de frequências suportadas por todas as políticas para evitar valores inválidos. */
int cpu_linux_detect_frequency_range(uint64_t *min_khz,
                                     uint64_t *max_khz,
                                     size_t *policy_count,
                                     char *error,
                                     size_t error_size) {
    if (min_khz == NULL || max_khz == NULL) {
        set_error(error, error_size, "Destinos inválidos para a faixa de frequência.");
        return -1;
    }

    DIR *directory = opendir(CPUFREQ_PATH);
    if (directory == NULL) {
        if (error != NULL && error_size > 0) {
            snprintf(error,
                     error_size,
                     "Não foi possível abrir %s: %s",
                     CPUFREQ_PATH,
                     strerror(errno));
        }
        return -1;
    }

    uint64_t common_min = 0;
    uint64_t common_max = UINT64_MAX;
    size_t count = 0;
    struct dirent *entry = NULL;

    while ((entry = readdir(directory)) != NULL) {
        if (!is_policy_name(entry->d_name)) {
            continue;
        }

        char min_path[512];
        char max_path[512];
        if (build_policy_file_path(min_path, sizeof(min_path), entry->d_name, "cpuinfo_min_freq") != 0 ||
            build_policy_file_path(max_path, sizeof(max_path), entry->d_name, "cpuinfo_max_freq") != 0) {
            continue;
        }

        uint64_t policy_min = 0;
        uint64_t policy_max = 0;
        if (read_u64_file(min_path, &policy_min) != 0 ||
            read_u64_file(max_path, &policy_max) != 0 ||
            policy_min > policy_max) {
            continue;
        }

        if (count == 0 || policy_min > common_min) {
            common_min = policy_min;
        }
        if (count == 0 || policy_max < common_max) {
            common_max = policy_max;
        }
        ++count;
    }
    closedir(directory);

    if (count == 0 || common_min > common_max) {
        set_error(error, error_size, "Nenhuma política cpufreq utilizável foi encontrada.");
        return -1;
    }

    *min_khz = common_min;
    *max_khz = common_max;
    if (policy_count != NULL) {
        *policy_count = count;
    }
    return 0;
}

/* Calcula a média da frequência atual entre todas as políticas cpufreq disponíveis. */
int cpu_linux_read_current_frequency(uint64_t *frequency_khz,
                                     char *error,
                                     size_t error_size) {
    if (frequency_khz == NULL) {
        set_error(error, error_size, "Destino inválido para a frequência atual.");
        return -1;
    }

    DIR *directory = opendir(CPUFREQ_PATH);
    if (directory == NULL) {
        set_error(error, error_size, "Não foi possível acessar as políticas cpufreq.");
        return -1;
    }

    uint64_t sum = 0;
    size_t count = 0;
    struct dirent *entry = NULL;
    while ((entry = readdir(directory)) != NULL) {
        if (!is_policy_name(entry->d_name)) {
            continue;
        }

        char path[512];
        uint64_t freq = 0;
        if (build_policy_file_path(path, sizeof(path), entry->d_name, "scaling_cur_freq") == 0 &&
            read_u64_file(path, &freq) == 0) {
            sum += freq;
            ++count;
        } else if (build_policy_file_path(path, sizeof(path), entry->d_name, "cpuinfo_cur_freq") == 0 &&
                   read_u64_file(path, &freq) == 0) {
            sum += freq;
            ++count;
        }
    }
    closedir(directory);

    if (count == 0) {
        set_error(error, error_size, "Não foi possível ler a frequência atual.");
        return -1;
    }

    *frequency_khz = sum / count;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* cpufreq writes                                                             */
/* ------------------------------------------------------------------------- */

/* Fixa min/max da política no mesmo valor, respeitando primeiro a ordem de escrita segura. */
static int set_one_policy_frequency(const char *policy_name,
                                    uint64_t target_khz,
                                    uint64_t low_frequency_khz) {
    char path[512];
    uint64_t hardware_min = 0;
    uint64_t hardware_max = 0;

    if (build_policy_file_path(path, sizeof(path), policy_name, "cpuinfo_min_freq") != 0 ||
        read_u64_file(path, &hardware_min) != 0) {
        return -1;
    }
    if (build_policy_file_path(path, sizeof(path), policy_name, "cpuinfo_max_freq") != 0 ||
        read_u64_file(path, &hardware_max) != 0 ||
        hardware_min > hardware_max) {
        return -1;
    }

    uint64_t frequency = target_khz;
    if (frequency < hardware_min) {
        frequency = hardware_min;
    }
    if (frequency > hardware_max) {
        frequency = hardware_max;
    }

    char min_path[512];
    char max_path[512];
    if (build_policy_file_path(min_path, sizeof(min_path), policy_name, "scaling_min_freq") != 0 ||
        build_policy_file_path(max_path, sizeof(max_path), policy_name, "scaling_max_freq") != 0) {
        return -1;
    }

    /*
     * When collapsing min/max to one value, compare against the current
     * scaling_max_freq so we always move in the safe direction first and
     * never leave min > max transiently (even when lowering high_frequency_khz).
     */
    uint64_t current_max = 0;
    int go_down_first = (read_u64_file(max_path, &current_max) == 0)
                            ? (frequency < current_max)
                            : (target_khz <= low_frequency_khz);

    if (go_down_first) {
        if (write_u64_file(min_path, frequency) != 0) {
            return -1;
        }
        return write_u64_file(max_path, frequency);
    }

    if (write_u64_file(max_path, frequency) != 0) {
        return -1;
    }
    return write_u64_file(min_path, frequency);
}

/* Aplica o mesmo alvo a todas as políticas cpufreq encontradas no sistema. */
int cpu_linux_set_all_policy_frequency(uint64_t target_khz,
                                       uint64_t low_frequency_khz,
                                       char *error,
                                       size_t error_size) {
    DIR *directory = opendir(CPUFREQ_PATH);
    if (directory == NULL) {
        set_error(error, error_size, "Não foi possível acessar as políticas cpufreq.");
        return -1;
    }

    size_t attempted = 0;
    size_t succeeded = 0;
    struct dirent *entry = NULL;
    while ((entry = readdir(directory)) != NULL) {
        if (!is_policy_name(entry->d_name)) {
            continue;
        }
        ++attempted;
        if (set_one_policy_frequency(entry->d_name, target_khz, low_frequency_khz) == 0) {
            ++succeeded;
        }
    }
    closedir(directory);

    if (attempted == 0 || succeeded != attempted) {
        if (error != NULL && error_size > 0) {
            snprintf(error,
                     error_size,
                     "Frequência aplicada em %zu de %zu políticas cpufreq.",
                     succeeded,
                     attempted);
        }
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* cpufreq governors and range restore                                        */
/* ------------------------------------------------------------------------- */

int cpu_linux_list_governors(char governors[CPU_MAX_GOVERNORS][32],
                               size_t *count,
                               char *error,
                               size_t error_size) {
    if (governors == NULL || count == NULL) {
        set_error(error, error_size, "Destino inválido para lista de governors.");
        return -1;
    }

    *count = 0;
    DIR *directory = opendir(CPUFREQ_PATH);
    if (directory == NULL) {
        set_error(error, error_size, "Não foi possível acessar as políticas cpufreq.");
        return -1;
    }

    char line[512] = {0};
    int found = 0;
    struct dirent *entry = NULL;
    while ((entry = readdir(directory)) != NULL) {
        if (!is_policy_name(entry->d_name)) {
            continue;
        }
        char path[512];
        if (build_policy_file_path(path,
                                   sizeof(path),
                                   entry->d_name,
                                   "scaling_available_governors") == 0 &&
            read_first_line_file(path, line, sizeof(line)) == 0) {
            found = 1;
            break;
        }
    }
    closedir(directory);

    if (!found) {
        set_error(error, error_size, "Não foi possível listar os governors disponíveis.");
        return -1;
    }

    char *saveptr = NULL;
    for (char *tok = strtok_r(line, " \t\r\n", &saveptr);
         tok != NULL && *count < CPU_MAX_GOVERNORS;
         tok = strtok_r(NULL, " \t\r\n", &saveptr)) {
        size_t len = strlen(tok);
        if (len == 0 || len >= 32U) {
            continue;
        }
        int dup = 0;
        for (size_t i = 0; i < *count; ++i) {
            if (strcmp(governors[i], tok) == 0) {
                dup = 1;
                break;
            }
        }
        if (!dup) {
            memcpy(governors[*count], tok, len + 1U);
            (*count)++;
        }
    }

    if (*count == 0) {
        set_error(error, error_size, "Nenhum governor cpufreq disponível foi encontrado.");
        return -1;
    }
    return 0;
}

int cpu_linux_read_current_governor(char *governor,
                                    size_t governor_size,
                                    char *error,
                                    size_t error_size) {
    if (governor == NULL || governor_size == 0) {
        set_error(error, error_size, "Destino inválido para governor atual.");
        return -1;
    }

    DIR *directory = opendir(CPUFREQ_PATH);
    if (directory == NULL) {
        set_error(error, error_size, "Não foi possível acessar as políticas cpufreq.");
        return -1;
    }

    int found = 0;
    struct dirent *entry = NULL;
    while ((entry = readdir(directory)) != NULL) {
        if (!is_policy_name(entry->d_name)) {
            continue;
        }
        char path[512];
        if (build_policy_file_path(path, sizeof(path), entry->d_name, "scaling_governor") == 0 &&
            read_first_line_file(path, governor, governor_size) == 0) {
            found = 1;
            break;
        }
    }
    closedir(directory);

    if (!found) {
        set_error(error, error_size, "Não foi possível ler o governor atual.");
        return -1;
    }
    return 0;
}

int cpu_linux_set_all_governor(const char *governor,
                               char *error,
                               size_t error_size) {
    if (governor == NULL || *governor == '\0') {
        set_error(error, error_size, "Governor inválido.");
        return -1;
    }

    DIR *directory = opendir(CPUFREQ_PATH);
    if (directory == NULL) {
        set_error(error, error_size, "Não foi possível acessar as políticas cpufreq.");
        return -1;
    }

    size_t attempted = 0;
    size_t succeeded = 0;
    struct dirent *entry = NULL;
    while ((entry = readdir(directory)) != NULL) {
        if (!is_policy_name(entry->d_name)) {
            continue;
        }
        ++attempted;
        char path[512];
        if (build_policy_file_path(path, sizeof(path), entry->d_name, "scaling_governor") == 0 &&
            write_string_file(path, governor) == 0) {
            ++succeeded;
        }
    }
    closedir(directory);

    if (attempted == 0 || succeeded != attempted) {
        if (error != NULL && error_size > 0) {
            snprintf(error,
                     error_size,
                     "Governor '%s' aplicado em %zu de %zu políticas cpufreq.",
                     governor,
                     succeeded,
                     attempted);
        }
        return -1;
    }
    return 0;
}

int cpu_linux_restore_all_frequency_range(char *error, size_t error_size) {
    DIR *directory = opendir(CPUFREQ_PATH);
    if (directory == NULL) {
        set_error(error, error_size, "Não foi possível acessar as políticas cpufreq.");
        return -1;
    }

    size_t attempted = 0;
    size_t succeeded = 0;
    struct dirent *entry = NULL;
    while ((entry = readdir(directory)) != NULL) {
        if (!is_policy_name(entry->d_name)) {
            continue;
        }
        ++attempted;

        char hw_min_path[512];
        char hw_max_path[512];
        char min_path[512];
        char max_path[512];
        uint64_t hw_min = 0;
        uint64_t hw_max = 0;

        if (build_policy_file_path(hw_min_path, sizeof(hw_min_path), entry->d_name, "cpuinfo_min_freq") == 0 &&
            build_policy_file_path(hw_max_path, sizeof(hw_max_path), entry->d_name, "cpuinfo_max_freq") == 0 &&
            build_policy_file_path(min_path, sizeof(min_path), entry->d_name, "scaling_min_freq") == 0 &&
            build_policy_file_path(max_path, sizeof(max_path), entry->d_name, "scaling_max_freq") == 0 &&
            read_u64_file(hw_min_path, &hw_min) == 0 &&
            read_u64_file(hw_max_path, &hw_max) == 0 &&
            hw_min <= hw_max &&
            write_u64_file(min_path, hw_min) == 0 &&
            write_u64_file(max_path, hw_max) == 0) {
            ++succeeded;
        }
    }
    closedir(directory);

    if (attempted == 0 || succeeded != attempted) {
        if (error != NULL && error_size > 0) {
            snprintf(error,
                     error_size,
                     "Faixa completa restaurada em %zu de %zu políticas cpufreq.",
                     succeeded,
                     attempted);
        }
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Per-core topology and group control                                        */
/* ------------------------------------------------------------------------- */

/* Faz parsing de listas sysfs como "0,10" ou "0-3,8-9" para um array de CPUs. */
static size_t parse_cpu_list_file(const char *path,
                                  unsigned int *out_ids,
                                  size_t max_ids) {
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        return 0;
    }

    char buf[512] = {0};
    if (fgets(buf, sizeof(buf), file) == NULL) {
        fclose(file);
        return 0;
    }
    fclose(file);

    size_t count = 0;
    const char *cursor = buf;
    while (*cursor != '\0' && count < max_ids) {
        while (*cursor == ' ' || *cursor == '\t' || *cursor == ',' || *cursor == '\n' ||
               *cursor == '\r') {
            ++cursor;
        }
        if (*cursor == '\0') {
            break;
        }
        char *end = NULL;
        unsigned long start = strtoul(cursor, &end, 10);
        if (end == cursor) {
            break;
        }
        unsigned long finish = start;
        if (*end == '-') {
            cursor = end + 1;
            finish = strtoul(cursor, &end, 10);
            if (end == cursor || finish < start) {
                break;
            }
        }
        for (unsigned long id = start; id <= finish && count < max_ids; ++id) {
            if (id < CPU_MAX_CPUS) {
                out_ids[count++] = (unsigned int)id;
            }
        }
        cursor = end;
    }
    return count;
}

static void group_add_cpu(CpuCoreGroup *group, unsigned int cpu_id) {
    for (size_t i = 0; i < group->cpu_count; ++i) {
        if (group->cpu_ids[i] == cpu_id) {
            return;
        }
    }
    if (group->cpu_count < CPU_MAX_GROUP_CPUS) {
        group->cpu_ids[group->cpu_count++] = cpu_id;
    }
}

static void group_add_policy(CpuCoreGroup *group, const char *policy_name) {
    if (policy_name == NULL || policy_name[0] == '\0') {
        return;
    }
    for (size_t i = 0; i < group->policy_count; ++i) {
        if (strcmp(group->policy_names[i], policy_name) == 0) {
            return;
        }
    }
    if (group->policy_count < CPU_MAX_GROUP_CPUS) {
        snprintf(group->policy_names[group->policy_count],
                 sizeof(group->policy_names[group->policy_count]),
                 "%s",
                 policy_name);
        group->policy_count++;
    }
}

int cpu_linux_detect_core_topology(CpuCoreTopology *topology,
                                   char *error,
                                   size_t error_size) {
    if (topology == NULL) {
        set_error(error, error_size, "Destino inválido para topologia de núcleos.");
        return -1;
    }

    memset(topology, 0, sizeof(*topology));

    DIR *directory = opendir(CPUFREQ_PATH);
    if (directory == NULL) {
        set_error(error, error_size, "Não foi possível acessar as políticas cpufreq.");
        return -1;
    }

    char cpu_policy[CPU_MAX_CPUS][32];
    unsigned char cpu_has_policy[CPU_MAX_CPUS];
    memset(cpu_policy, 0, sizeof(cpu_policy));
    memset(cpu_has_policy, 0, sizeof(cpu_has_policy));

    struct dirent *entry = NULL;
    while ((entry = readdir(directory)) != NULL) {
        if (!is_policy_name(entry->d_name)) {
            continue;
        }

        char list_path[512];
        unsigned int ids[CPU_MAX_GROUP_CPUS];
        size_t id_count = 0;
        if (build_policy_file_path(list_path, sizeof(list_path), entry->d_name, "related_cpus") == 0) {
            id_count = parse_cpu_list_file(list_path, ids, CPU_MAX_GROUP_CPUS);
        }
        if (id_count == 0 &&
            build_policy_file_path(list_path, sizeof(list_path), entry->d_name, "affected_cpus") == 0) {
            id_count = parse_cpu_list_file(list_path, ids, CPU_MAX_GROUP_CPUS);
        }
        if (id_count == 0) {
            unsigned long fallback_id = strtoul(entry->d_name + 6, NULL, 10);
            if (fallback_id < CPU_MAX_CPUS) {
                ids[0] = (unsigned int)fallback_id;
                id_count = 1;
            }
        }

        for (size_t i = 0; i < id_count; ++i) {
            unsigned int id = ids[i];
            size_t name_len = strlen(entry->d_name);
            if (id < CPU_MAX_CPUS && name_len < sizeof(cpu_policy[id])) {
                memcpy(cpu_policy[id], entry->d_name, name_len + 1U);
                cpu_has_policy[id] = 1;
            }
        }
    }
    closedir(directory);

    CpuCoreGroup *groups = calloc(CPU_MAX_CPUS, sizeof(CpuCoreGroup));
    if (groups == NULL) {
        set_error(error, error_size, "Memória insuficiente para mapear topologia.");
        return -1;
    }

    unsigned char assigned[CPU_MAX_CPUS];
    memset(assigned, 0, sizeof(assigned));
    size_t group_count = 0;

    for (unsigned int cpu_id = 0; cpu_id < CPU_MAX_CPUS; ++cpu_id) {
        if (!cpu_has_policy[cpu_id] || assigned[cpu_id]) {
            continue;
        }

        CpuCoreGroup *group = &groups[group_count];
        group->physical_core_id = cpu_id;
        {
            char core_id_path[512];
            uint64_t parsed_core_id = 0;
            snprintf(core_id_path,
                     sizeof(core_id_path),
                     "/sys/devices/system/cpu/cpu%u/topology/core_id",
                     cpu_id);
            if (read_u64_file(core_id_path, &parsed_core_id) == 0 &&
                parsed_core_id <= 65535ULL) {
                group->physical_core_id = (unsigned int)parsed_core_id;
            }
        }
        group_add_cpu(group, cpu_id);
        assigned[cpu_id] = 1;

        char siblings_path[512];
        snprintf(siblings_path,
                 sizeof(siblings_path),
                 "/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list",
                 cpu_id);
        unsigned int siblings[CPU_MAX_GROUP_CPUS];
        size_t sibling_count = parse_cpu_list_file(siblings_path, siblings, CPU_MAX_GROUP_CPUS);
        for (size_t i = 0; i < sibling_count; ++i) {
            unsigned int sib = siblings[i];
            if (sib < CPU_MAX_CPUS && cpu_has_policy[sib]) {
                group_add_cpu(group, sib);
                assigned[sib] = 1;
            }
        }

        /* Garante que todos os CPUs de uma mesma política fiquem no mesmo grupo. */
        int changed = 1;
        while (changed) {
            changed = 0;
            for (size_t i = 0; i < group->cpu_count; ++i) {
                const char *pol = cpu_policy[group->cpu_ids[i]];
                group_add_policy(group, pol);
                for (unsigned int other = 0; other < CPU_MAX_CPUS; ++other) {
                    if (cpu_has_policy[other] && !assigned[other] &&
                        strcmp(cpu_policy[other], pol) == 0) {
                        group_add_cpu(group, other);
                        assigned[other] = 1;
                        changed = 1;
                    }
                }
            }
        }

        if (group->policy_count > 0) {
            group_count++;
        }
    }

    if (group_count == 0) {
        free(groups);
        set_error(error, error_size, "Nenhum núcleo físico com cpufreq foi encontrado.");
        return -1;
    }

    CpuCoreGroup *shrunk = realloc(groups, group_count * sizeof(CpuCoreGroup));
    topology->groups = shrunk != NULL ? shrunk : groups;
    topology->group_count = group_count;
    return 0;
}

void cpu_linux_free_core_topology(CpuCoreTopology *topology) {
    if (topology == NULL) {
        return;
    }
    free(topology->groups);
    topology->groups = NULL;
    topology->group_count = 0;
}

double cpu_linux_core_group_usage_percent(const CpuCoreGroup *group,
                                          const CpuStatSnapshot *previous,
                                          const CpuStatSnapshot *current) {
    if (group == NULL || previous == NULL || current == NULL) {
        return 0.0;
    }

    double max_usage = 0.0;
    for (size_t i = 0; i < group->cpu_count; ++i) {
        unsigned int id = group->cpu_ids[i];
        if (id >= CPU_MAX_CPUS || !previous->present[id] || !current->present[id]) {
            continue;
        }
        double usage = cpu_linux_usage_percent(&previous->cpus[id], &current->cpus[id]);
        if (usage > max_usage) {
            max_usage = usage;
        }
    }
    return max_usage;
}

int cpu_linux_set_group_frequency(const CpuCoreGroup *group,
                                  uint64_t target_khz,
                                  uint64_t low_frequency_khz,
                                  char *error,
                                  size_t error_size) {
    if (group == NULL || group->policy_count == 0) {
        set_error(error, error_size, "Grupo de núcleos inválido.");
        return -1;
    }

    size_t succeeded = 0;
    for (size_t i = 0; i < group->policy_count; ++i) {
        if (set_one_policy_frequency(group->policy_names[i], target_khz, low_frequency_khz) == 0) {
            ++succeeded;
        }
    }

    if (succeeded != group->policy_count) {
        if (error != NULL && error_size > 0) {
            snprintf(error,
                     error_size,
                     "Frequência aplicada em %zu de %zu políticas do núcleo.",
                     succeeded,
                     group->policy_count);
        }
        return -1;
    }
    return 0;
}

int cpu_linux_set_group_max_frequency(const CpuCoreGroup *group,
                                      uint64_t max_khz,
                                      char *error,
                                      size_t error_size) {
    if (group == NULL || group->policy_count == 0) {
        set_error(error, error_size, "Grupo de núcleos inválido.");
        return -1;
    }

    size_t succeeded = 0;
    for (size_t i = 0; i < group->policy_count; ++i) {
        char hw_min_path[512];
        char min_path[512];
        char max_path[512];
        uint64_t hw_min = 0;
        if (build_policy_file_path(hw_min_path, sizeof(hw_min_path), group->policy_names[i], "cpuinfo_min_freq") == 0 &&
            build_policy_file_path(min_path, sizeof(min_path), group->policy_names[i], "scaling_min_freq") == 0 &&
            build_policy_file_path(max_path, sizeof(max_path), group->policy_names[i], "scaling_max_freq") == 0 &&
            read_u64_file(hw_min_path, &hw_min) == 0 &&
            hw_min <= max_khz &&
            write_u64_file(min_path, hw_min) == 0 &&
            write_u64_file(max_path, max_khz) == 0) {
            ++succeeded;
        }
    }

    if (succeeded != group->policy_count) {
        if (error != NULL && error_size > 0) {
            snprintf(error,
                     error_size,
                     "Teto de frequência aplicado em %zu de %zu políticas do núcleo.",
                     succeeded,
                     group->policy_count);
        }
        return -1;
    }
    return 0;
}

int cpu_linux_read_uncore_limits(uint64_t *min_mhz,
                                 uint64_t *max_mhz,
                                 char *error,
                                 size_t error_size) {
    if (min_mhz == NULL || max_mhz == NULL) {
        set_error(error, error_size, "Parâmetros inválidos ao ler Uncore.");
        return -1;
    }
    int fd = open(MSR_PATH_CPU0, O_RDONLY);
    if (fd < 0) {
        if (error != NULL && error_size > 0) {
            snprintf(error,
                     error_size,
                     "Não foi possível abrir %s (%s).",
                     MSR_PATH_CPU0,
                     strerror(errno));
        }
        return -1;
    }
    uint64_t value = 0;
    ssize_t n = pread(fd, &value, sizeof(value), (off_t)MSR_UNCORE_RATIO_LIMIT);
    int saved_errno = errno;
    close(fd);
    if (n != (ssize_t)sizeof(value)) {
        if (error != NULL && error_size > 0) {
            snprintf(error,
                     error_size,
                     "Falha ao ler MSR 0x620 (%s).",
                     n < 0 ? strerror(saved_errno) : "leitura incompleta");
        }
        return -1;
    }
    *min_mhz = ((value >> 8) & 0x7FU) * 100ULL;
    *max_mhz = (value & 0x7FU) * 100ULL;
    return 0;
}

int cpu_linux_set_uncore_limits(uint64_t min_mhz,
                                uint64_t max_mhz,
                                char *error,
                                size_t error_size) {
    uint64_t min_ratio = min_mhz / 100ULL;
    uint64_t max_ratio = max_mhz / 100ULL;
    if (min_ratio < 8ULL || max_ratio > 63ULL || min_ratio > max_ratio) {
        set_error(error, error_size, "Faixa de Uncore inválida (use 800-6300 MHz, min <= max).");
        return -1;
    }

    int fd = open(MSR_PATH_CPU0, O_RDWR);
    if (fd < 0) {
        if (error != NULL && error_size > 0) {
            snprintf(error,
                     error_size,
                     "Não foi possível abrir %s para escrita (%s).",
                     MSR_PATH_CPU0,
                     strerror(errno));
        }
        return -1;
    }
    uint64_t value = (min_ratio << 8) | max_ratio;
    ssize_t n = pwrite(fd, &value, sizeof(value), (off_t)MSR_UNCORE_RATIO_LIMIT);
    int saved_errno = errno;
    close(fd);
    if (n != (ssize_t)sizeof(value)) {
        if (error != NULL && error_size > 0) {
            snprintf(error,
                     error_size,
                     "Falha ao gravar MSR 0x620 (%s).",
                     n < 0 ? strerror(saved_errno) : "escrita incompleta");
        }
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------------- */
/* CPU vendor                                                                 */
/* ------------------------------------------------------------------------- */

/* Verifica GenuineIntel antes de oferecer controles específicos de intel-undervolt. */
int cpu_linux_is_intel(void) {
    FILE *file = fopen("/proc/cpuinfo", "r");
    if (file == NULL) {
        return 0;
    }

    char line[512];
    int intel = 0;
    while (fgets(line, sizeof(line), file) != NULL) {
        if (strstr(line, "vendor_id") != NULL && strstr(line, "GenuineIntel") != NULL) {
            intel = 1;
            break;
        }
    }
    fclose(file);
    return intel;
}

/* ------------------------------------------------------------------------- */
/* RAPL package power limits                                                  */
/* ------------------------------------------------------------------------- */

static int build_powercap_file_path(char *buffer,
                                    size_t buffer_size,
                                    const char *domain_name,
                                    const char *file_name) {
    int written = snprintf(buffer,
                           buffer_size,
                           "%s/%s/%s",
                           POWERCAP_PATH,
                           domain_name,
                           file_name);
    return written >= 0 && (size_t)written < buffer_size ? 0 : -1;
}

/* Identifica domínios de pacote (package-N) em /sys/class/powercap. */
static int is_package_rapl_domain(const char *domain_name, int *is_mmio) {
    if (strncmp(domain_name, "intel-rapl:", 11) == 0) {
        *is_mmio = 0;
    } else if (strncmp(domain_name, "intel-rapl-mmio:", 16) == 0) {
        *is_mmio = 1;
    } else {
        return 0;
    }

    char name_path[512];
    if (build_powercap_file_path(name_path, sizeof(name_path), domain_name, "name") != 0) {
        return 0;
    }

    FILE *file = fopen(name_path, "r");
    if (file == NULL) {
        return 0;
    }

    char name[64] = {0};
    int ok = fgets(name, sizeof(name), file) != NULL &&
             strncmp(name, "package-", 8) == 0;
    fclose(file);
    if (!ok) {
        return 0;
    }

    char pl1_path[512];
    if (build_powercap_file_path(pl1_path,
                                 sizeof(pl1_path),
                                 domain_name,
                                 "constraint_0_power_limit_uw") != 0) {
        return 0;
    }

    uint64_t dummy = 0;
    return read_u64_file(pl1_path, &dummy) == 0;
}

int cpu_linux_read_power_limits(CpuPowerLimits *limits,
                                char *error,
                                size_t error_size) {
    if (limits == NULL) {
        set_error(error, error_size, "Destino inválido para leitura de potência.");
        return -1;
    }

    memset(limits, 0, sizeof(*limits));

    DIR *directory = opendir(POWERCAP_PATH);
    if (directory == NULL) {
        set_error(error, error_size, "Interface RAPL (/sys/class/powercap) indisponível.");
        return -1;
    }

    int have_primary = 0;
    int primary_is_mmio = 1;
    struct dirent *entry = NULL;

    while ((entry = readdir(directory)) != NULL) {
        int is_mmio = 0;
        if (!is_package_rapl_domain(entry->d_name, &is_mmio)) {
            continue;
        }

        limits->domain_count++;
        if (have_primary && (!primary_is_mmio || is_mmio)) {
            continue;
        }

        char path[512];
        uint64_t pl1_uw = 0;
        if (build_powercap_file_path(path,
                                     sizeof(path),
                                     entry->d_name,
                                     "constraint_0_power_limit_uw") != 0 ||
            read_u64_file(path, &pl1_uw) != 0) {
            continue;
        }

        limits->available = 1;
        limits->pl1_uw = pl1_uw;
        limits->pl1_max_uw = 0;
        limits->pl2_uw = 0;
        limits->pl2_max_uw = 0;
        limits->has_pl2 = 0;
        limits->enabled = 1;

        if (build_powercap_file_path(path,
                                     sizeof(path),
                                     entry->d_name,
                                     "constraint_0_max_power_uw") == 0) {
            (void)read_u64_file(path, &limits->pl1_max_uw);
        }
        if (build_powercap_file_path(path,
                                     sizeof(path),
                                     entry->d_name,
                                     "constraint_1_power_limit_uw") == 0 &&
            read_u64_file(path, &limits->pl2_uw) == 0) {
            limits->has_pl2 = 1;
        }
        if (build_powercap_file_path(path,
                                     sizeof(path),
                                     entry->d_name,
                                     "constraint_1_max_power_uw") == 0) {
            (void)read_u64_file(path, &limits->pl2_max_uw);
        }
        if (build_powercap_file_path(path, sizeof(path), entry->d_name, "enabled") == 0) {
            uint64_t en = 1;
            if (read_u64_file(path, &en) == 0) {
                limits->enabled = en != 0;
            }
        }

        have_primary = 1;
        primary_is_mmio = is_mmio;
    }

    closedir(directory);

    if (!limits->available) {
        set_error(error, error_size, "Nenhum domínio RAPL de pacote encontrado.");
        return -1;
    }
    return 0;
}

int cpu_linux_set_power_limits(uint64_t pl1_watts,
                               uint64_t pl2_watts,
                               char *error,
                               size_t error_size) {
    DIR *directory = opendir(POWERCAP_PATH);
    if (directory == NULL) {
        set_error(error, error_size, "Interface RAPL (/sys/class/powercap) indisponível.");
        return -1;
    }

    uint64_t pl1_uw = pl1_watts * 1000000ULL;
    uint64_t pl2_uw = pl2_watts * 1000000ULL;
    size_t attempted = 0;
    size_t succeeded = 0;
    struct dirent *entry = NULL;

    while ((entry = readdir(directory)) != NULL) {
        int is_mmio = 0;
        if (!is_package_rapl_domain(entry->d_name, &is_mmio)) {
            continue;
        }
        ++attempted;

        char path[512];
        int ok = 1;
        if (build_powercap_file_path(path,
                                     sizeof(path),
                                     entry->d_name,
                                     "constraint_0_power_limit_uw") != 0 ||
            write_u64_file(path, pl1_uw) != 0) {
            ok = 0;
        }

        if (ok &&
            build_powercap_file_path(path,
                                     sizeof(path),
                                     entry->d_name,
                                     "constraint_1_power_limit_uw") == 0) {
            uint64_t dummy = 0;
            if (read_u64_file(path, &dummy) == 0 &&
                write_u64_file(path, pl2_uw) != 0) {
                ok = 0;
            }
        }

        if (ok && build_powercap_file_path(path, sizeof(path), entry->d_name, "enabled") == 0) {
            (void)write_u64_file(path, 1);
        }

        if (ok) {
            ++succeeded;
        }
    }
    closedir(directory);

    if (attempted == 0) {
        set_error(error, error_size, "Nenhum domínio RAPL de pacote encontrado.");
        return -1;
    }
    if (succeeded != attempted) {
        set_error(error,
                  error_size,
                  "Não foi possível aplicar o limite de potência (firmware pode estar travado).");
        return -1;
    }
    return 0;
}

int cpu_linux_restore_default_power_limits(char *error, size_t error_size) {
    DIR *directory = opendir(POWERCAP_PATH);
    if (directory == NULL) {
        set_error(error, error_size, "Interface RAPL (/sys/class/powercap) indisponível.");
        return -1;
    }

    size_t attempted = 0;
    size_t succeeded = 0;
    struct dirent *entry = NULL;

    while ((entry = readdir(directory)) != NULL) {
        int is_mmio = 0;
        if (!is_package_rapl_domain(entry->d_name, &is_mmio)) {
            continue;
        }
        ++attempted;

        char path[512];
        uint64_t pl1_max = 0;
        uint64_t pl2_max = 0;
        if (build_powercap_file_path(path,
                                     sizeof(path),
                                     entry->d_name,
                                     "constraint_0_max_power_uw") == 0) {
            (void)read_u64_file(path, &pl1_max);
        }
        if (build_powercap_file_path(path,
                                     sizeof(path),
                                     entry->d_name,
                                     "constraint_1_max_power_uw") == 0) {
            (void)read_u64_file(path, &pl2_max);
        }

        int ok = 1;
        if (pl1_max > 0) {
            if (build_powercap_file_path(path,
                                         sizeof(path),
                                         entry->d_name,
                                         "constraint_0_power_limit_uw") != 0 ||
                write_u64_file(path, pl1_max) != 0) {
                ok = 0;
            }
        }

        if (ok &&
            pl2_max > 0 &&
            build_powercap_file_path(path,
                                     sizeof(path),
                                     entry->d_name,
                                     "constraint_1_power_limit_uw") == 0) {
            uint64_t dummy = 0;
            if (read_u64_file(path, &dummy) == 0) {
                uint64_t target_pl2 = pl2_max;
                if (pl1_max > 0 && (pl1_max * 125ULL / 100ULL) < pl2_max) {
                    target_pl2 = pl1_max * 125ULL / 100ULL;
                }
                if (write_u64_file(path, target_pl2) != 0) {
                    ok = 0;
                }
            }
        }

        if (ok && build_powercap_file_path(path, sizeof(path), entry->d_name, "enabled") == 0) {
            (void)write_u64_file(path, 1);
        }

        if (ok) {
            ++succeeded;
        }
    }
    closedir(directory);

    if (attempted == 0) {
        set_error(error, error_size, "Nenhum domínio RAPL de pacote encontrado.");
        return -1;
    }
    if (succeeded != attempted) {
        set_error(error, error_size, "Falha ao restaurar o limite padrão de potência da CPU.");
        return -1;
    }
    return 0;
}
