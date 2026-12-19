/*
 * CPU Switch Control - game_affinity.c
 *
 * Monitora processos em /proc para identificar jogos em execução e fixar
 * suas threads nos núcleos físicos dedicados, mantendo núcleos livres para
 * o sistema e respeitando afinidades manuais (ex.: taskset).
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "game_affinity.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int str_contains_ci(const char *haystack, const char *needle) {
    if (haystack == NULL || needle == NULL || *needle == '\0') {
        return 0;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p != '\0'; ++p) {
        size_t i = 0;
        while (i < nlen && p[i] != '\0' &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) {
            return 1;
        }
    }
    return 0;
}

static int str_ends_with_ci(const char *str, const char *suffix) {
    if (str == NULL || suffix == NULL) {
        return 0;
    }
    size_t slen = strlen(str);
    size_t suflen = strlen(suffix);
    if (slen < suflen) {
        return 0;
    }
    const char *tail = str + (slen - suflen);
    for (size_t i = 0; i < suflen; ++i) {
        if (tolower((unsigned char)tail[i]) != tolower((unsigned char)suffix[i])) {
            return 0;
        }
    }
    return 1;
}

static int is_excluded_process_name(const char *comm) {
    static const char *const excluded[] = {
        "kwin_wayland",
        "kwin_x11",
        "xorg",
        "xwayland",
        "plasmashell",
        "sddm",
        "hyprland",
        "sway",
        "gnome-shell",
        "mutter",
        "gamescope",
        "firefox",
        "firefox-bin",
        "isolated web co",
        "web content",
        "rdd process",
        "utility process",
        "chromium",
        "chrome",
        "brave",
        "vivaldi",
        "zen-bin",
        "electron",
        "vesktop",
        "discord",
        "spotify",
        "code",
        "codium",
        "antigravity",
        "steam",
        "steamwebhelper",
        "obs",
        "mpv",
        "vlc",
        "missioncenter",
        "cpu-switch-control",
        "linux-wallpaperengine",
        "wallpaperengine",
        "wineserver",
        "services.exe",
        "winedevice.exe",
        "plugplay.exe",
        "svchost.exe",
        "rpcss.exe",
        "explorer.exe",
        "tabtip.exe",
        "conhost.exe",
        "start.exe",
        "reaper",
        "srt-bwrap",
        "pressure-vessel",
    };

    if (comm == NULL || *comm == '\0') {
        return 1;
    }
    for (size_t i = 0; i < sizeof(excluded) / sizeof(excluded[0]); ++i) {
        if (strcasecmp(comm, excluded[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static void format_cpu_mask_string(const cpu_set_t *mask, char *buf, size_t buf_size) {
    buf[0] = '\0';
    size_t pos = 0;
    int in_range = 0;
    int range_start = 0;

    for (int cpu = 0; cpu <= (int)CPU_MAX_CPUS; ++cpu) {
        int set = (cpu < (int)CPU_MAX_CPUS) ? CPU_ISSET(cpu, mask) : 0;
        if (set && !in_range) {
            in_range = 1;
            range_start = cpu;
        } else if (!set && in_range) {
            int range_end = cpu - 1;
            int written = 0;
            if (range_start == range_end) {
                written = snprintf(buf + pos, buf_size - pos, "%s%d", pos > 0 ? "," : "", range_start);
            } else {
                written = snprintf(buf + pos,
                                   buf_size - pos,
                                   "%s%d-%d",
                                   pos > 0 ? "," : "",
                                   range_start,
                                   range_end);
            }
            if (written > 0 && pos + (size_t)written < buf_size) {
                pos += (size_t)written;
            }
            in_range = 0;
        }
    }
}

int game_affinity_init(GameAffinityMonitor *monitor,
                       const CpuCoreTopology *topology,
                       uint64_t reserved_cores,
                       char *summary,
                       size_t summary_size) {
    if (monitor == NULL || topology == NULL) {
        return -1;
    }

    memset(monitor, 0, sizeof(*monitor));
    CPU_ZERO(&monitor->full_mask);
    CPU_ZERO(&monitor->game_mask);

    if (reserved_cores == 0 || topology->group_count <= (size_t)reserved_cores) {
        if (summary != NULL && summary_size > 0) {
            snprintf(summary,
                     summary_size,
                     "afinidade automática desativada (núcleos insuficientes: %zu físicos, %llu reservados)",
                     topology->group_count,
                     (unsigned long long)reserved_cores);
        }
        return 0;
    }

    monitor->reserved_core_count = (size_t)reserved_cores;
    monitor->game_core_count = topology->group_count - monitor->reserved_core_count;

    for (size_t g = 0; g < topology->group_count; ++g) {
        const CpuCoreGroup *grp = &topology->groups[g];
        for (size_t c = 0; c < grp->cpu_count; ++c) {
            unsigned int cpu_id = grp->cpu_ids[c];
            if (cpu_id < CPU_SETSIZE) {
                CPU_SET((int)cpu_id, &monitor->full_mask);
                if (g >= monitor->reserved_core_count) {
                    CPU_SET((int)cpu_id, &monitor->game_mask);
                }
            }
        }
    }

    monitor->active = 1;
    if (summary != NULL && summary_size > 0) {
        char mask_str[128] = {0};
        format_cpu_mask_string(&monitor->game_mask, mask_str, sizeof(mask_str));
        snprintf(summary,
                 summary_size,
                 "%zu núcleo(s) físico(s) para jogos (CPUs %s); %zu reservado(s) para o sistema",
                 monitor->game_core_count,
                 mask_str,
                 monitor->reserved_core_count);
    }
    return 0;
}

static int read_proc_comm(int pid, char *comm, size_t comm_size) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/comm", pid);
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        return -1;
    }
    int ok = fgets(comm, (int)comm_size, file) != NULL;
    fclose(file);
    if (!ok) {
        return -1;
    }
    size_t len = strlen(comm);
    while (len > 0 && (comm[len - 1] == '\n' || comm[len - 1] == '\r')) {
        comm[--len] = '\0';
    }
    return len > 0 ? 0 : -1;
}

static int read_proc_cmdline(int pid, char *out, size_t out_size) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return -1;
    }
    size_t n = fread(out, 1U, out_size - 1U, file);
    fclose(file);
    if (n == 0) {
        return -1;
    }
    for (size_t i = 0; i < n; ++i) {
        if (out[i] == '\0') {
            out[i] = ' ';
        }
    }
    out[n] = '\0';
    while (n > 0 && out[n - 1] == ' ') {
        out[--n] = '\0';
    }
    return n > 0 ? 0 : -1;
}

static int read_proc_cpu_ticks(int pid, uint64_t *ticks_out) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", pid);
    FILE *file = fopen(path, "r");
    if (file == NULL) {
        return -1;
    }
    char line[1024];
    int ok = fgets(line, sizeof(line), file) != NULL;
    fclose(file);
    if (!ok) {
        return -1;
    }

    const char *rparen = strrchr(line, ')');
    if (rparen == NULL) {
        return -1;
    }
    const char *p = rparen + 1;
    /* Pula campos 3..13 para chegar em utime (14) e stime (15). */
    for (int field = 3; field <= 13; ++field) {
        while (*p == ' ') {
            ++p;
        }
        while (*p != '\0' && *p != ' ') {
            ++p;
        }
        if (*p == '\0') {
            return -1;
        }
    }
    unsigned long long utime = 0;
    unsigned long long stime = 0;
    if (sscanf(p, " %llu %llu", &utime, &stime) != 2) {
        return -1;
    }
    *ticks_out = (uint64_t)(utime + stime);
    return 0;
}

static uint64_t read_proc_drm_gfx_ns(int pid) {
    char fd_dir_path[64];
    snprintf(fd_dir_path, sizeof(fd_dir_path), "/proc/%d/fd", pid);
    DIR *fd_dir = opendir(fd_dir_path);
    if (fd_dir == NULL) {
        return 0;
    }

    uint64_t client_ids[32];
    size_t client_count = 0;
    uint64_t total_ns = 0;

    struct dirent *entry = NULL;
    while ((entry = readdir(fd_dir)) != NULL) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
            continue;
        }

        char link_path[128];
        char target[256];
        snprintf(link_path, sizeof(link_path), "/proc/%d/fd/%s", pid, entry->d_name);
        ssize_t len = readlink(link_path, target, sizeof(target) - 1U);
        if (len <= 0) {
            continue;
        }
        target[len] = '\0';

        if (strncmp(target, "/dev/dri/renderD", 16) != 0 &&
            strncmp(target, "/dev/dri/card", 13) != 0) {
            continue;
        }

        char fdinfo_path[128];
        snprintf(fdinfo_path, sizeof(fdinfo_path), "/proc/%d/fdinfo/%s", pid, entry->d_name);
        FILE *f = fopen(fdinfo_path, "r");
        if (f == NULL) {
            continue;
        }

        uint64_t client_id = 0;
        int have_client_id = 0;
        uint64_t gfx_ns = 0;
        int have_gfx = 0;
        char line[256];
        while (fgets(line, sizeof(line), f) != NULL) {
            unsigned long long val = 0;
            if (sscanf(line, "drm-client-id: %llu", &val) == 1) {
                client_id = (uint64_t)val;
                have_client_id = 1;
            } else if (sscanf(line, "drm-engine-gfx: %llu", &val) == 1) {
                gfx_ns = (uint64_t)val;
                have_gfx = 1;
            }
        }
        fclose(f);

        if (!have_gfx || gfx_ns == 0) {
            continue;
        }

        if (have_client_id) {
            int dup = 0;
            for (size_t i = 0; i < client_count; ++i) {
                if (client_ids[i] == client_id) {
                    dup = 1;
                    break;
                }
            }
            if (dup) {
                continue;
            }
            if (client_count < sizeof(client_ids) / sizeof(client_ids[0])) {
                client_ids[client_count++] = client_id;
            }
        }

        total_ns += gfx_ns;
    }

    closedir(fd_dir);
    return total_ns;
}

static int is_game_cmdline_fallback(const char *cmdline) {
    if (cmdline == NULL || *cmdline == '\0') {
        return 0;
    }
    if (str_contains_ci(cmdline, "steamapps/common/")) {
        if (str_contains_ci(cmdline, "Proton") ||
            str_contains_ci(cmdline, "SteamLinuxRuntime") ||
            str_contains_ci(cmdline, "Steamworks")) {
            return 0;
        }
        return 1;
    }

    /* Extrai o primeiro argumento para checar executável .exe (Wine/Proton). */
    char first_arg[512];
    size_t i = 0;
    while (cmdline[i] != '\0' && cmdline[i] != ' ' && i < sizeof(first_arg) - 1U) {
        first_arg[i] = cmdline[i];
        ++i;
    }
    first_arg[i] = '\0';
    return str_ends_with_ci(first_arg, ".exe");
}

static void apply_affinity_to_threads(int pid,
                                      const cpu_set_t *full_mask,
                                      const cpu_set_t *game_mask,
                                      int only_if_full) {
    char task_dir_path[64];
    snprintf(task_dir_path, sizeof(task_dir_path), "/proc/%d/task", pid);
    DIR *task_dir = opendir(task_dir_path);
    if (task_dir == NULL) {
        return;
    }

    struct dirent *entry = NULL;
    while ((entry = readdir(task_dir)) != NULL) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
            continue;
        }
        int tid = atoi(entry->d_name);
        if (tid <= 0) {
            continue;
        }
        if (only_if_full) {
            cpu_set_t cur;
            CPU_ZERO(&cur);
            if (sched_getaffinity(tid, sizeof(cur), &cur) != 0 ||
                !CPU_EQUAL(&cur, full_mask)) {
                continue;
            }
        }
        (void)sched_setaffinity(tid, sizeof(*game_mask), game_mask);
    }
    closedir(task_dir);
}

static GameTrackedProcess *find_or_add_tracked(GameAffinityMonitor *monitor, int pid) {
    for (size_t i = 0; i < monitor->tracked_count; ++i) {
        if (monitor->tracked[i].pid == pid) {
            return &monitor->tracked[i];
        }
    }
    if (monitor->tracked_count >= GAME_AFFINITY_MAX_TRACKED) {
        return NULL;
    }
    GameTrackedProcess *slot = &monitor->tracked[monitor->tracked_count++];
    memset(slot, 0, sizeof(*slot));
    slot->pid = pid;
    return slot;
}

void game_affinity_tick(GameAffinityMonitor *monitor, uint64_t elapsed_ms) {
    if (monitor == NULL || !monitor->active || elapsed_ms == 0) {
        return;
    }

    for (size_t i = 0; i < monitor->tracked_count; ++i) {
        monitor->tracked[i].seen_this_tick = 0;
    }

    long clk_tck = sysconf(_SC_CLK_TCK);
    if (clk_tck <= 0) {
        clk_tck = 100;
    }

    DIR *proc_dir = opendir("/proc");
    if (proc_dir == NULL) {
        return;
    }

    struct dirent *entry = NULL;
    while ((entry = readdir(proc_dir)) != NULL) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
            continue;
        }
        int pid = atoi(entry->d_name);
        if (pid <= 1) {
            continue;
        }

        char proc_path[64];
        snprintf(proc_path, sizeof(proc_path), "/proc/%d", pid);
        struct stat st;
        if (stat(proc_path, &st) != 0 || st.st_uid == 0) {
            continue;
        }

        char comm[64] = {0};
        if (read_proc_comm(pid, comm, sizeof(comm)) != 0 ||
            is_excluded_process_name(comm)) {
            continue;
        }

        char cmdline[1024] = {0};
        if (read_proc_cmdline(pid, cmdline, sizeof(cmdline)) != 0) {
            continue;
        }

        uint64_t gfx_ns = read_proc_drm_gfx_ns(pid);
        int is_fallback_game = is_game_cmdline_fallback(cmdline);
        if (gfx_ns == 0 && !is_fallback_game) {
            continue;
        }

        GameTrackedProcess *tp = find_or_add_tracked(monitor, pid);
        if (tp == NULL) {
            continue;
        }
        tp->seen_this_tick = 1;

        uint64_t cpu_ticks = 0;
        (void)read_proc_cpu_ticks(pid, &cpu_ticks);

        if (tp->externally_pinned) {
            continue;
        }

        if (tp->pinned) {
            apply_affinity_to_threads(pid, &monitor->full_mask, &monitor->game_mask, 1);
            tp->last_gfx_ns = gfx_ns;
            tp->last_cpu_ticks = cpu_ticks;
            continue;
        }

        int detected_now = 0;
        if (tp->last_gfx_ns > 0 && gfx_ns > tp->last_gfx_ns) {
            uint64_t delta_ns = gfx_ns - tp->last_gfx_ns;
            if (delta_ns >= 80000000ULL) {
                detected_now = 1;
            }
        }
        if (!detected_now && is_fallback_game && tp->last_cpu_ticks > 0 &&
            cpu_ticks > tp->last_cpu_ticks) {
            uint64_t delta_ticks = cpu_ticks - tp->last_cpu_ticks;
            uint64_t threshold_ticks = ((uint64_t)clk_tck * elapsed_ms) / 4000ULL;
            if (threshold_ticks < 1U) {
                threshold_ticks = 1U;
            }
            if (delta_ticks >= threshold_ticks) {
                detected_now = 1;
            }
        }

        tp->last_gfx_ns = gfx_ns;
        tp->last_cpu_ticks = cpu_ticks;

        if (!detected_now) {
            continue;
        }

        cpu_set_t cur;
        CPU_ZERO(&cur);
        if (sched_getaffinity(pid, sizeof(cur), &cur) != 0) {
            continue;
        }
        if (!CPU_EQUAL(&cur, &monitor->full_mask)) {
            tp->externally_pinned = 1;
            fprintf(stdout,
                    "cpu-clock-switch: jogo PID %d (%s) já possui afinidade manual; preservada\n",
                    pid,
                    comm);
            continue;
        }

        apply_affinity_to_threads(pid, &monitor->full_mask, &monitor->game_mask, 0);
        tp->pinned = 1;
        fprintf(stdout,
                "cpu-clock-switch: afinidade de jogo aplicada ao PID %d (%s)\n",
                pid,
                comm);
    }

    closedir(proc_dir);

    /* Remove processos encerrados da tabela. */
    size_t write_idx = 0;
    for (size_t i = 0; i < monitor->tracked_count; ++i) {
        if (monitor->tracked[i].seen_this_tick) {
            if (write_idx != i) {
                monitor->tracked[write_idx] = monitor->tracked[i];
            }
            write_idx++;
        }
    }
    monitor->tracked_count = write_idx;
}
