/*
 * CPU Switch Control - game_affinity.h
 *
 * Detecção automática de jogos ativos (via DRM fdinfo / caminhos Steam-Wine-Proton)
 * e fixação dinâmica da afinidade de CPU reservando núcleos físicos para o sistema.
 */

#ifndef CPU_SWITCH_GAME_AFFINITY_H
#define CPU_SWITCH_GAME_AFFINITY_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "cpu_linux.h"

#include <sched.h>
#include <stddef.h>
#include <stdint.h>

#define GAME_AFFINITY_MAX_TRACKED 128U

typedef struct {
    int pid;
    uint64_t last_gfx_ns;
    uint64_t last_cpu_ticks;
    int pinned;
    int externally_pinned;
    int seen_this_tick;
} GameTrackedProcess;

typedef struct {
    cpu_set_t full_mask;
    cpu_set_t game_mask;
    size_t game_core_count;
    size_t reserved_core_count;
    int active;
    GameTrackedProcess tracked[GAME_AFFINITY_MAX_TRACKED];
    size_t tracked_count;
} GameAffinityMonitor;

/*
 * Inicializa as máscaras de afinidade a partir da topologia detectada.
 * Retorna 0 se pronto (ou desativado com aviso em summary quando não há núcleos suficientes).
 */
int game_affinity_init(GameAffinityMonitor *monitor,
                       const CpuCoreTopology *topology,
                       uint64_t reserved_cores,
                       char *summary,
                       size_t summary_size);

/* Executa um ciclo de detecção e aplicação de afinidade para processos de jogos. */
void game_affinity_tick(GameAffinityMonitor *monitor, uint64_t elapsed_ms);

#endif
