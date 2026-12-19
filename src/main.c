/*
 * CPU Switch Control - main.c
 *
 * Interface gráfica GTK4 do projeto. Este arquivo coordena os módulos de CPU,
 * configuração, comandos privilegiados e undervolt, mas evita implementar aqui
 * os detalhes de baixo nível de cada um deles.
 *
 * Organização:
 *   1. estado e helpers de interface;
 *   2. configuração de frequência;
 *   3. métricas e status do serviço;
 *   4. controle de tensão/undervolt;
 *   5. construção das páginas GTK;
 *   6. ciclo de vida da aplicação.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "command.h"
#include "config.h"
#include "cpu_linux.h"
#include "undervolt.h"

#include <gtk/gtk.h>
#include <glib/gstdio.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CONFIG_PATH "/etc/cpu-clock-switch.json"
#define SERVICE_NAME "cpu-clock-switch.service"
#define UNDERVOLT_CONFIG_PATH "/etc/intel-undervolt.conf"
#define UNDERVOLT_SERVICE_NAME "intel-undervolt.service"

/*
 * Widgets and runtime state live together so callbacks only need one pointer.
 * The GTK widgets themselves are owned by the window hierarchy; this structure
 * merely keeps convenient non-owning references to controls we update later.
 */
typedef struct {
    GtkWidget *window;

    /* Banner de status da nova interface. */
    GtkWidget *status_box;
    GtkWidget *status_badge;
    GtkWidget *status_title_label;
    GtkWidget *status_label;

    /* Frequency page */
    GtkWidget *service_card;
    GtkWidget *service_badge;
    GtkWidget *service_label;
    GtkWidget *usage_label;
    GtkWidget *frequency_label;
    GtkWidget *power_metric_label;
    GtkWidget *range_label;
    GtkWidget *policy_label;
    GtkWidget *low_threshold_spin;
    GtkWidget *high_threshold_spin;
    GtkWidget *low_frequency_spin;
    GtkWidget *high_frequency_spin;
    GtkWidget *interval_spin;
    GtkWidget *governor_dropdown;
    GtkWidget *governor_help_label;
    GtkWidget *thresholds_panel;
    GtkWidget *per_core_enable_check;
    GtkWidget *per_core_low_threshold_spin;
    GtkWidget *per_core_high_threshold_spin;
    GtkWidget *game_affinity_enable_check;
    GtkWidget *game_reserved_cores_spin;
    GtkWidget *core_cap_enable_check;
    GtkWidget *core_cap_preferred_entry;
    GtkWidget *core_cap_turbo_spin;
    GtkWidget *core_cap_other_spin;
    GtkWidget *uncore_limit_enable_check;
    GtkWidget *uncore_min_spin;
    GtkWidget *uncore_max_spin;
    GtkWidget *frequency_controls;
    char available_governors[CPU_MAX_GOVERNORS][32];
    size_t available_governor_count;

    /* Power limit page */
    GtkWidget *power_backend_label;
    GtkWidget *power_controls;
    GtkWidget *power_enable_check;
    GtkWidget *power_sync_pl2_check;
    GtkWidget *power_pl1_spin;
    GtkWidget *power_pl2_spin;
    CpuPowerLimits power_limits;

    /* Undervolt page */
    GtkWidget *undervolt_backend_label;
    GtkWidget *undervolt_controls;
    GtkWidget *undervolt_spins[UNDERVOLT_DOMAIN_COUNT];
    GtkWidget *undervolt_domain_labels[UNDERVOLT_DOMAIN_COUNT];
    GtkWidget *undervolt_domain_units[UNDERVOLT_DOMAIN_COUNT];
    GtkWidget *undervolt_boot_check;
    unsigned char undervolt_present[UNDERVOLT_DOMAIN_COUNT];
    gboolean undervolt_domains_detected;

    CpuConfig config;
    uint64_t min_khz;
    uint64_t max_khz;
    size_t policy_count;
    gboolean have_frequency_range;

    CpuTimes previous_times;
    gboolean have_previous_times;

    char *undervolt_program;
    GtkCssProvider *css_provider;
    gulong dark_theme_signal_id;
    guint metrics_timer;
    guint service_timer;
} AppState;

/* ------------------------------------------------------------------------- */
/* Small UI helpers                                                           */
/* ------------------------------------------------------------------------- */

/* Cria um GtkSpinButton já configurado com faixa, passo, casas decimais e expansão horizontal. */
static GtkWidget *new_spin(double minimum,
                           double maximum,
                           double step,
                           unsigned int digits) {
    GtkWidget *spin = gtk_spin_button_new_with_range(minimum, maximum, step);
    gtk_spin_button_set_digits(GTK_SPIN_BUTTON(spin), digits);
    gtk_widget_set_hexpand(spin, TRUE);
    return spin;
}

/* Atualiza a mensagem global de status e troca a classe CSS conforme sucesso ou erro. */
static void set_status(AppState *state, const char *message, gboolean is_error) {
    gboolean visible = message != NULL && *message != '\0';
    gtk_widget_set_visible(state->status_box, visible);
    if (!visible) {
        return;
    }

    gtk_label_set_text(GTK_LABEL(state->status_badge), is_error ? "!" : "✓");
    gtk_widget_remove_css_class(state->status_badge, "badge-red");
    gtk_widget_remove_css_class(state->status_badge, "badge-green");
    gtk_widget_add_css_class(state->status_badge, is_error ? "badge-red" : "badge-green");

    gtk_label_set_text(GTK_LABEL(state->status_title_label),
                       is_error ? "Falha ao aplicar a ação" : "Operação concluída");
    gtk_label_set_text(GTK_LABEL(state->status_label), message);

    gtk_widget_remove_css_class(state->status_box, "status-error");
    gtk_widget_remove_css_class(state->status_box, "status-ok");
    gtk_widget_add_css_class(state->status_box, is_error ? "status-error" : "status-ok");
}

/* Converte kHz do kernel para uma string curta em MHz ou GHz apropriada para a interface. */
static char *format_frequency(uint64_t khz) {
    if (khz >= 1000000U) {
        return g_strdup_printf("%.2f GHz", (double)khz / 1000000.0);
    }
    return g_strdup_printf("%.0f MHz", (double)khz / 1000.0);
}

/* Escolhe a melhor mensagem de erro produzida por um comando externo para exibir ao usuário. */
static const char *command_failure_detail(const CommandResult *result) {
    if (result != NULL && result->stderr_text != NULL) {
        char *trimmed = g_strstrip(result->stderr_text);
        if (*trimmed != '\0') {
            return trimmed;
        }
    }
    return "O comando falhou ou a autorização foi cancelada.";
}

/* ------------------------------------------------------------------------- */
/* Frequency configuration                                                    */
/* ------------------------------------------------------------------------- */

/* Ajusta configuração antiga aos limites reais da CPU atual antes de preencher os controles. */
static void normalize_config_to_hardware(AppState *state) {
    if (!state->have_frequency_range) {
        return;
    }

    /*
     * Old configuration files can contain frequencies from another CPU.
     * Clamp them before presenting values in the GUI instead of silently
     * writing an invalid frequency later.
     */
    if (state->config.low_frequency_khz < state->min_khz ||
        state->config.low_frequency_khz > state->max_khz) {
        state->config.low_frequency_khz = state->min_khz;
    }
    if (state->config.high_frequency_khz < state->min_khz ||
        state->config.high_frequency_khz > state->max_khz) {
        state->config.high_frequency_khz = state->max_khz;
    }
    if (state->config.low_frequency_khz > state->config.high_frequency_khz) {
        state->config.low_frequency_khz = state->min_khz;
        state->config.high_frequency_khz = state->max_khz;
    }
}

static void update_governor_panel_state(AppState *state) {
    if (state->governor_dropdown == NULL) {
        return;
    }

    guint selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(state->governor_dropdown));
    gboolean use_thresholds = (selected == 0);
    gtk_widget_set_visible(state->thresholds_panel, use_thresholds);

    if (use_thresholds) {
        gtk_label_set_text(
            GTK_LABEL(state->governor_help_label),
            "Modo Limiares: o daemon alterna os clocks conforme os limiares abaixo.");
    } else if (selected <= state->available_governor_count) {
        const char *gov = state->available_governors[selected - 1];
        char *text = NULL;
        if (strcmp(gov, "schedutil") == 0) {
            text = g_strdup("Governor nativo (schedutil): ajusta o clock por núcleo em ~1 ms usando toda a faixa da CPU.");
        } else if (strcmp(gov, "performance") == 0) {
            text = g_strdup("Governor nativo (performance): mantém a CPU sempre pronta no clock máximo.");
        } else if (strcmp(gov, "powersave") == 0) {
            text = g_strdup("Governor nativo (powersave): prioriza economia mantendo o clock no mínimo.");
        } else {
            text = g_strdup_printf("Governor nativo (%s): o kernel gerencia os clocks em toda a faixa da CPU.", gov);
        }
        gtk_label_set_text(GTK_LABEL(state->governor_help_label), text);
        g_free(text);
    }
}

static void on_governor_selected(GObject *object, GParamSpec *pspec, gpointer user_data) {
    (void)object;
    (void)pspec;
    update_governor_panel_state(user_data);
}

static void populate_governor_dropdown(AppState *state) {
    if (state->governor_dropdown == NULL) {
        return;
    }

    char raw[CPU_MAX_GOVERNORS][32];
    size_t raw_count = 0;
    char error[256] = {0};
    if (cpu_linux_list_governors(raw, &raw_count, error, sizeof(error)) != 0) {
        raw_count = 0;
    }

    state->available_governor_count = 0;
    const char *priority[] = {"schedutil", "performance"};
    for (size_t p = 0; p < sizeof(priority) / sizeof(priority[0]); ++p) {
        for (size_t i = 0; i < raw_count; ++i) {
            if (strcmp(raw[i], priority[p]) == 0 &&
                state->available_governor_count < CPU_MAX_GOVERNORS) {
                snprintf(state->available_governors[state->available_governor_count++],
                         32,
                         "%s",
                         raw[i]);
            }
        }
    }
    for (size_t i = 0; i < raw_count; ++i) {
        int already = 0;
        for (size_t j = 0; j < state->available_governor_count; ++j) {
            if (strcmp(state->available_governors[j], raw[i]) == 0) {
                already = 1;
                break;
            }
        }
        if (!already && state->available_governor_count < CPU_MAX_GOVERNORS) {
            memcpy(state->available_governors[state->available_governor_count++], raw[i], 32);
        }
    }

    GtkStringList *list = gtk_string_list_new(NULL);
    gtk_string_list_append(list, "Limiares (CPU Switch)");
    for (size_t i = 0; i < state->available_governor_count; ++i) {
        gtk_string_list_append(list, state->available_governors[i]);
    }
    gtk_drop_down_set_model(GTK_DROP_DOWN(state->governor_dropdown), G_LIST_MODEL(list));
    g_object_unref(list);
}

/* Atualiza a sensibilidade dos limiares por núcleo conforme a caixa de ativação. */
static void update_per_core_controls_sensitivity(AppState *state) {
    gboolean enabled = state->have_frequency_range &&
                       gtk_check_button_get_active(GTK_CHECK_BUTTON(state->per_core_enable_check));
    gtk_widget_set_sensitive(state->per_core_low_threshold_spin, enabled);
    gtk_widget_set_sensitive(state->per_core_high_threshold_spin, enabled);
}

static void on_per_core_enable_toggled(GtkCheckButton *button, gpointer user_data) {
    (void)button;
    update_per_core_controls_sensitivity(user_data);
}

static void update_game_affinity_sensitivity(AppState *state) {
    gboolean enabled =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->game_affinity_enable_check));
    gtk_widget_set_sensitive(state->game_reserved_cores_spin, enabled);
}

static void on_game_affinity_toggled(GtkCheckButton *button, gpointer user_data) {
    (void)button;
    update_game_affinity_sensitivity(user_data);
}

static void update_core_cap_sensitivity(AppState *state) {
    gboolean enabled =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->core_cap_enable_check));
    gtk_widget_set_sensitive(state->core_cap_preferred_entry, enabled);
    gtk_widget_set_sensitive(state->core_cap_turbo_spin, enabled && state->have_frequency_range);
    gtk_widget_set_sensitive(state->core_cap_other_spin, enabled && state->have_frequency_range);
}

static void on_core_cap_toggled(GtkCheckButton *button, gpointer user_data) {
    (void)button;
    update_core_cap_sensitivity(user_data);
}

static void update_uncore_limit_sensitivity(AppState *state) {
    gboolean enabled =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->uncore_limit_enable_check));
    gtk_widget_set_sensitive(state->uncore_min_spin, enabled);
    gtk_widget_set_sensitive(state->uncore_max_spin, enabled);
}

static void on_uncore_limit_toggled(GtkCheckButton *button, gpointer user_data) {
    (void)button;
    update_uncore_limit_sensitivity(user_data);
}

/* Copia a configuração em memória para os campos visíveis da página de frequência. */
static void frequency_config_to_widgets(AppState *state) {
    if (state->governor_dropdown != NULL) {
        guint target_index = 0;
        if (strcmp(state->config.governor, CPU_GOVERNOR_THRESHOLDS) != 0) {
            for (size_t i = 0; i < state->available_governor_count; ++i) {
                if (strcmp(state->available_governors[i], state->config.governor) == 0) {
                    target_index = (guint)(i + 1);
                    break;
                }
            }
        }
        gtk_drop_down_set_selected(GTK_DROP_DOWN(state->governor_dropdown), target_index);
        update_governor_panel_state(state);
    }

    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->low_threshold_spin),
                              state->config.low_threshold_pct);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->high_threshold_spin),
                              state->config.high_threshold_pct);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->interval_spin),
                              (double)state->config.interval_ms);
    gtk_check_button_set_active(GTK_CHECK_BUTTON(state->per_core_enable_check),
                                state->config.per_core_enabled != 0);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->per_core_low_threshold_spin),
                              state->config.per_core_low_threshold_pct);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->per_core_high_threshold_spin),
                              state->config.per_core_high_threshold_pct);
    gtk_check_button_set_active(GTK_CHECK_BUTTON(state->game_affinity_enable_check),
                                state->config.game_affinity_enabled != 0);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->game_reserved_cores_spin),
                              (double)(state->config.game_reserved_cores >= 1
                                           ? state->config.game_reserved_cores
                                           : 2));
    update_game_affinity_sensitivity(state);
    gtk_check_button_set_active(GTK_CHECK_BUTTON(state->core_cap_enable_check),
                                state->config.core_cap_enabled != 0);
    gtk_editable_set_text(GTK_EDITABLE(state->core_cap_preferred_entry),
                          state->config.core_cap_preferred_cores);
    gtk_check_button_set_active(GTK_CHECK_BUTTON(state->uncore_limit_enable_check),
                                state->config.uncore_limit_enabled != 0);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->uncore_min_spin),
                              (double)(state->config.uncore_min_mhz >= CPU_UNCORE_MIN_MHZ
                                           ? state->config.uncore_min_mhz
                                           : 1200));
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->uncore_max_spin),
                              (double)(state->config.uncore_max_mhz >= CPU_UNCORE_MIN_MHZ
                                           ? state->config.uncore_max_mhz
                                           : 2000));
    update_uncore_limit_sensitivity(state);

    if (!state->have_frequency_range) {
        gtk_widget_set_sensitive(state->frequency_controls, FALSE);
        update_per_core_controls_sensitivity(state);
        update_core_cap_sensitivity(state);
        gtk_label_set_text(GTK_LABEL(state->range_label), "Indisponível");
        gtk_label_set_text(GTK_LABEL(state->policy_label), "0");
        return;
    }

    double min_mhz = (double)state->min_khz / 1000.0;
    double max_mhz = (double)state->max_khz / 1000.0;
    gtk_spin_button_set_range(GTK_SPIN_BUTTON(state->low_frequency_spin), min_mhz, max_mhz);
    gtk_spin_button_set_range(GTK_SPIN_BUTTON(state->high_frequency_spin), min_mhz, max_mhz);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->low_frequency_spin),
                              (double)state->config.low_frequency_khz / 1000.0);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->high_frequency_spin),
                              (double)state->config.high_frequency_khz / 1000.0);
    gtk_spin_button_set_range(GTK_SPIN_BUTTON(state->core_cap_turbo_spin), min_mhz, max_mhz);
    gtk_spin_button_set_range(GTK_SPIN_BUTTON(state->core_cap_other_spin), min_mhz, max_mhz);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->core_cap_turbo_spin),
                              (double)state->config.core_cap_turbo_khz / 1000.0);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->core_cap_other_spin),
                              (double)state->config.core_cap_other_khz / 1000.0);
    gtk_widget_set_sensitive(state->frequency_controls, TRUE);
    update_per_core_controls_sensitivity(state);
    update_core_cap_sensitivity(state);

    char *minimum = format_frequency(state->min_khz);
    char *maximum = format_frequency(state->max_khz);
    char *range_text = g_strdup_printf("%s — %s", minimum, maximum);
    char *policy_text = g_strdup_printf("%zu", state->policy_count);
    gtk_label_set_text(GTK_LABEL(state->range_label), range_text);
    gtk_label_set_text(GTK_LABEL(state->policy_label), policy_text);
    g_free(policy_text);
    g_free(range_text);
    g_free(maximum);
    g_free(minimum);
}

/* Lê os campos da GUI e converte MHz/%/ms para a estrutura usada pelo daemon. */
static void frequency_widgets_to_config(AppState *state) {
    if (state->governor_dropdown != NULL) {
        guint selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(state->governor_dropdown));
        if (selected == 0 || selected > state->available_governor_count) {
            snprintf(state->config.governor,
                     sizeof(state->config.governor),
                     "%s",
                     CPU_GOVERNOR_THRESHOLDS);
        } else {
            snprintf(state->config.governor,
                     sizeof(state->config.governor),
                     "%s",
                     state->available_governors[selected - 1]);
        }
    }

    state->config.low_threshold_pct =
        gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->low_threshold_spin));
    state->config.high_threshold_pct =
        gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->high_threshold_spin));
    state->config.low_frequency_khz =
        (uint64_t)(gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->low_frequency_spin)) *
                       1000.0 +
                   0.5);
    state->config.high_frequency_khz =
        (uint64_t)(gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->high_frequency_spin)) *
                       1000.0 +
                   0.5);
    state->config.interval_ms =
        (uint64_t)(gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->interval_spin)) + 0.5);
    state->config.per_core_enabled =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->per_core_enable_check)) ? 1 : 0;
    state->config.per_core_low_threshold_pct =
        gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->per_core_low_threshold_spin));
    state->config.per_core_high_threshold_pct =
        gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->per_core_high_threshold_spin));
    state->config.game_affinity_enabled =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->game_affinity_enable_check)) ? 1 : 0;
    state->config.game_reserved_cores =
        (uint64_t)(gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->game_reserved_cores_spin)) + 0.5);
    state->config.core_cap_enabled =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->core_cap_enable_check)) ? 1 : 0;
    snprintf(state->config.core_cap_preferred_cores,
             sizeof(state->config.core_cap_preferred_cores),
             "%s",
             gtk_editable_get_text(GTK_EDITABLE(state->core_cap_preferred_entry)));
    state->config.core_cap_turbo_khz =
        (uint64_t)(gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->core_cap_turbo_spin)) *
                       1000.0 +
                   0.5);
    state->config.core_cap_other_khz =
        (uint64_t)(gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->core_cap_other_spin)) *
                       1000.0 +
                   0.5);
    state->config.uncore_limit_enabled =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->uncore_limit_enable_check)) ? 1 : 0;
    state->config.uncore_min_mhz =
        (uint64_t)(gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->uncore_min_spin)) + 0.5);
    state->config.uncore_max_mhz =
        (uint64_t)(gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->uncore_max_spin)) + 0.5);
}

/* Redetecta políticas cpufreq e atualiza faixa, quantidade de políticas e sensibilidade dos controles. */
static void refresh_hardware_detection(AppState *state, gboolean report_success) {
    populate_governor_dropdown(state);
    char error[256] = {0};
    state->have_frequency_range =
        cpu_linux_detect_frequency_range(&state->min_khz,
                                         &state->max_khz,
                                         &state->policy_count,
                                         error,
                                         sizeof(error)) == 0;

    if (state->have_frequency_range) {
        normalize_config_to_hardware(state);
        frequency_config_to_widgets(state);
        if (report_success) {
            set_status(state, "Limites do processador atualizados.", FALSE);
        }
    } else {
        state->policy_count = 0;
        frequency_config_to_widgets(state);
        set_status(state, error, TRUE);
    }
}

/*
 * Saving is a two-step operation:
 *   1. create the new JSON as the unprivileged desktop user;
 *   2. use pkexec only for the final install into /etc.
 *
 * This keeps the GUI itself unprivileged and makes the privileged action small
 * and easy to audit.
 */
/*
 * Verifica se o systemd conhece a unit do daemon.
 *
 * "is-active" sozinho não distingue bem uma unit ausente de uma unit apenas
 * parada. "systemctl cat" falha somente quando a definição da unit não existe.
 */
static gboolean frequency_service_is_installed(void) {
    char *argv[] = {
        (char *)"systemctl",
        (char *)"cat",
        (char *)SERVICE_NAME,
        NULL,
    };

    CommandResult result;
    gboolean installed = command_run(argv, &result);
    command_result_clear(&result);
    return installed;
}

/*
 * Quando a GUI está rodando de um AppImage, CPU_SWITCH_APPDIR aponta para o
 * AppDir montado. O script de setup copia os componentes para um staging normal
 * em /tmp antes de chamar pkexec, evitando a limitação de acesso ao mount FUSE.
 */
static gboolean ensure_frequency_service(AppState *state, char **detail) {
    if (detail != NULL) {
        *detail = NULL;
    }

    if (frequency_service_is_installed()) {
        return TRUE;
    }

    const char *appdir = g_getenv("CPU_SWITCH_APPDIR");
    if (appdir == NULL || *appdir == '\0') {
        if (detail != NULL) {
            *detail = g_strdup(
                "O serviço cpu-clock-switch não está instalado. "
                "Reinstale o programa ou use o AppImage atualizado.");
        }
        return FALSE;
    }

    char *setup_script = g_build_filename(appdir,
                                          "usr",
                                          "lib",
                                          "cpu-switch-control",
                                          "ensure-system-components.sh",
                                          NULL);

    if (!g_file_test(setup_script, G_FILE_TEST_IS_EXECUTABLE)) {
        if (detail != NULL) {
            *detail = g_strdup(
                "O AppImage não contém o instalador do serviço. "
                "Use uma versão mais recente do CPU Switch Control.");
        }
        g_free(setup_script);
        return FALSE;
    }

    char *argv[] = {setup_script, NULL};
    CommandResult result;
    gboolean ok = command_run(argv, &result);

    if (!ok && detail != NULL) {
        *detail = g_strdup(command_failure_detail(&result));
    }
    command_result_clear(&result);
    g_free(setup_script);

    if (!ok) {
        return FALSE;
    }

    if (!frequency_service_is_installed()) {
        if (detail != NULL) {
            *detail = g_strdup(
                "A instalação terminou, mas o systemd ainda não encontrou "
                "cpu-clock-switch.service.");
        }
        return FALSE;
    }

    /*
     * Atualiza imediatamente o rótulo da GUI. O timer também faria isso depois,
     * mas a resposta instantânea deixa claro que o reparo funcionou.
     */
    char *service_state = command_systemctl_state("is-active", SERVICE_NAME);
    gboolean is_active = g_strcmp0(service_state, "active") == 0;
    gtk_label_set_text(GTK_LABEL(state->service_label),
                       is_active ? "Ativo" : service_state);
    gtk_widget_remove_css_class(state->service_badge, "badge-green");
    gtk_widget_remove_css_class(state->service_badge, "badge-red");
    gtk_widget_add_css_class(state->service_badge, is_active ? "badge-green" : "badge-red");
    g_free(service_state);

    return TRUE;
}

static void power_widgets_to_config(AppState *state);

/* Valida, grava em arquivo temporário e instala a configuração em /etc usando privilégio apenas no passo final. */
static gboolean save_frequency_config(AppState *state, gboolean restart_service) {
    if (!state->have_frequency_range) {
        set_status(state, "Não há uma faixa cpufreq válida para salvar.", TRUE);
        return FALSE;
    }

    frequency_widgets_to_config(state);
    power_widgets_to_config(state);

    char error[256] = {0};
    if (cpu_config_validate(&state->config,
                            state->min_khz,
                            state->max_khz,
                            1,
                            error,
                            sizeof(error)) != 0) {
        set_status(state, error, TRUE);
        return FALSE;
    }

    char *temporary_path = NULL;
    GError *temporary_error = NULL;
    int fd = g_file_open_tmp("cpu-clock-switch-XXXXXX", &temporary_path, &temporary_error);
    if (fd < 0) {
        set_status(state,
                   temporary_error != NULL ? temporary_error->message
                                           : "Não foi possível criar arquivo temporário.",
                   TRUE);
        g_clear_error(&temporary_error);
        return FALSE;
    }
    close(fd);

    if (cpu_config_write(temporary_path, &state->config, error, sizeof(error)) != 0) {
        set_status(state, error, TRUE);
        g_unlink(temporary_path);
        g_free(temporary_path);
        return FALSE;
    }

    char *detail = NULL;
    if (restart_service) {
        if (!ensure_frequency_service(state, &detail)) {
            set_status(state,
                       detail != NULL ? detail
                                      : "Não foi possível instalar o serviço de frequência.",
                       TRUE);
            g_free(detail);
            g_unlink(temporary_path);
            g_free(temporary_path);
            return FALSE;
        }
        g_free(detail);
        detail = NULL;

        char *apply_argv[] = {
            (char *)"sh",
            (char *)"-c",
            (char *)"install -m 0644 \"$1\" \"$2\" && systemctl restart \"$3\"",
            (char *)"_",
            temporary_path,
            (char *)CONFIG_PATH,
            (char *)SERVICE_NAME,
            NULL,
        };
        gboolean ok = command_run_pkexec(apply_argv, &detail);
        g_unlink(temporary_path);
        g_free(temporary_path);

        if (!ok) {
            set_status(state, detail, TRUE);
            g_free(detail);
            return FALSE;
        }
        g_free(detail);
        set_status(state, "Configuração salva e serviço reiniciado.", FALSE);
        return TRUE;
    }

    char *install_argv[] = {
        (char *)"install",
        (char *)"-m",
        (char *)"0644",
        temporary_path,
        (char *)CONFIG_PATH,
        NULL,
    };
    gboolean installed = command_run_pkexec(install_argv, &detail);
    g_unlink(temporary_path);
    g_free(temporary_path);

    if (!installed) {
        set_status(state, detail, TRUE);
        g_free(detail);
        return FALSE;
    }
    g_free(detail);
    set_status(state, "Configuração salva. Reinicie o serviço para aplicá-la.", FALSE);
    return TRUE;
}

/* Callback do botão Salvar: persiste a configuração sem reiniciar o serviço. */
static void on_frequency_save(GtkButton *button, gpointer user_data) {
    (void)button;
    save_frequency_config(user_data, FALSE);
}

/* Callback que salva e reinicia o daemon para aplicar imediatamente os novos limites. */
static void on_frequency_save_restart(GtkButton *button, gpointer user_data) {
    (void)button;
    save_frequency_config(user_data, TRUE);
}

/* Restaura valores padrão apenas na interface; o usuário ainda decide quando salvar. */
static void on_frequency_defaults(GtkButton *button, gpointer user_data) {
    (void)button;
    AppState *state = user_data;

    int power_enabled = state->config.power_limit_enabled;
    uint64_t pl1 = state->config.power_limit_pl1_w;
    uint64_t pl2 = state->config.power_limit_pl2_w;
    cpu_config_defaults(&state->config);
    state->config.power_limit_enabled = power_enabled;
    state->config.power_limit_pl1_w = pl1;
    state->config.power_limit_pl2_w = pl2;
    if (state->have_frequency_range) {
        state->config.low_frequency_khz = state->min_khz;
        state->config.high_frequency_khz = state->max_khz;
    }
    frequency_config_to_widgets(state);
    set_status(state, "Padrões restaurados na tela; clique em salvar para aplicá-los.", FALSE);
}

/* Callback que força nova leitura dos limites fornecidos pelo kernel. */
static void on_hardware_refresh(GtkButton *button, gpointer user_data) {
    (void)button;
    refresh_hardware_detection(user_data, TRUE);
}

/* ------------------------------------------------------------------------- */
/* Runtime metrics and service status                                         */
/* ------------------------------------------------------------------------- */

/* Atualiza periodicamente uso total e frequência atual mostrados no topo da janela. */
static gboolean refresh_metrics(gpointer user_data) {
    AppState *state = user_data;

    CpuTimes current;
    char error[256] = {0};
    if (cpu_linux_read_times(&current, error, sizeof(error)) == 0) {
        if (state->have_previous_times) {
            double usage = cpu_linux_usage_percent(&state->previous_times, &current);
            char *usage_text = g_strdup_printf("%.1f%%", usage);
            gtk_label_set_text(GTK_LABEL(state->usage_label), usage_text);
            g_free(usage_text);
        }
        state->previous_times = current;
        state->have_previous_times = TRUE;
    }

    uint64_t frequency_khz = 0;
    if (cpu_linux_read_current_frequency(&frequency_khz, error, sizeof(error)) == 0) {
        char *frequency = format_frequency(frequency_khz);
        gtk_label_set_text(GTK_LABEL(state->frequency_label), frequency);
        g_free(frequency);
    } else {
        gtk_label_set_text(GTK_LABEL(state->frequency_label), "Indisponível");
    }

    CpuPowerLimits limits;
    if (cpu_linux_read_power_limits(&limits, error, sizeof(error)) == 0 && limits.available) {
        uint64_t pl1_w = limits.pl1_uw / 1000000ULL;
        char *power_text = limits.has_pl2
                               ? g_strdup_printf("%llu / %llu W",
                                                 (unsigned long long)pl1_w,
                                                 (unsigned long long)(limits.pl2_uw / 1000000ULL))
                               : g_strdup_printf("%llu W", (unsigned long long)pl1_w);
        gtk_label_set_text(GTK_LABEL(state->power_metric_label), power_text);
        g_free(power_text);
    } else {
        gtk_label_set_text(GTK_LABEL(state->power_metric_label), "Indisponível");
    }

    return G_SOURCE_CONTINUE;
}

/* Consulta o systemd periodicamente para mostrar o estado real do daemon. */
static gboolean refresh_service_status(gpointer user_data) {
    AppState *state = user_data;

    gtk_widget_remove_css_class(state->service_card, "metric-good");
    gtk_widget_remove_css_class(state->service_card, "metric-critical");
    gtk_widget_remove_css_class(state->service_badge, "badge-green");
    gtk_widget_remove_css_class(state->service_badge, "badge-red");

    if (!frequency_service_is_installed()) {
        gtk_label_set_text(GTK_LABEL(state->service_label), "Não instalado");
        gtk_widget_add_css_class(state->service_card, "metric-critical");
        gtk_widget_add_css_class(state->service_badge, "badge-red");
        return G_SOURCE_CONTINUE;
    }

    char *service_state = command_systemctl_state("is-active", SERVICE_NAME);
    if (g_strcmp0(service_state, "active") == 0) {
        gtk_label_set_text(GTK_LABEL(state->service_label), "Ativo");
        gtk_widget_add_css_class(state->service_card, "metric-good");
        gtk_widget_add_css_class(state->service_badge, "badge-green");
    } else if (g_strcmp0(service_state, "inactive") == 0) {
        gtk_label_set_text(GTK_LABEL(state->service_label), "Inativo");
        gtk_widget_add_css_class(state->service_card, "metric-critical");
        gtk_widget_add_css_class(state->service_badge, "badge-red");
    } else {
        gtk_label_set_text(GTK_LABEL(state->service_label), service_state);
        gtk_widget_add_css_class(state->service_card, "metric-critical");
        gtk_widget_add_css_class(state->service_badge, "badge-red");
    }

    g_free(service_state);
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------------- */
/* RAPL power limit                                                           */
/* ------------------------------------------------------------------------- */

static void update_power_controls_sensitivity(AppState *state) {
    gboolean available = state->power_limits.available != 0;
    gtk_widget_set_sensitive(state->power_controls, available);
    if (!available) {
        return;
    }

    gboolean enabled =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->power_enable_check));
    gboolean sync_pl2 =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->power_sync_pl2_check));

    gtk_widget_set_sensitive(state->power_sync_pl2_check, enabled);
    gtk_widget_set_sensitive(state->power_pl1_spin, enabled);
    gtk_widget_set_sensitive(state->power_pl2_spin,
                             enabled && !sync_pl2 && state->power_limits.has_pl2);
}

static void power_config_to_widgets(AppState *state) {
    gboolean enabled = state->config.power_limit_enabled != 0;
    gtk_check_button_set_active(GTK_CHECK_BUTTON(state->power_enable_check), enabled);

    uint64_t pl1 = state->config.power_limit_pl1_w;
    uint64_t pl2 = state->config.power_limit_pl2_w;
    if (!enabled && state->power_limits.available) {
        if (pl1 < CPU_POWER_LIMIT_MIN_W) {
            pl1 = state->power_limits.pl1_uw / 1000000ULL;
        }
        if (pl2 < CPU_POWER_LIMIT_MIN_W) {
            pl2 = state->power_limits.has_pl2 ? (state->power_limits.pl2_uw / 1000000ULL) : pl1;
        }
    }
    if (pl1 < CPU_POWER_LIMIT_MIN_W) {
        pl1 = 90;
    }
    if (pl2 < pl1) {
        pl2 = pl1;
    }

    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->power_pl1_spin), (double)pl1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->power_pl2_spin), (double)pl2);
    gtk_check_button_set_active(GTK_CHECK_BUTTON(state->power_sync_pl2_check),
                                !enabled || pl1 == pl2);
    update_power_controls_sensitivity(state);
}

static void power_widgets_to_config(AppState *state) {
    state->config.power_limit_enabled =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->power_enable_check)) ? 1 : 0;
    uint64_t pl1 =
        (uint64_t)(gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->power_pl1_spin)) + 0.5);
    uint64_t pl2 =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->power_sync_pl2_check))
            ? pl1
            : (uint64_t)(gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->power_pl2_spin)) + 0.5);
    state->config.power_limit_pl1_w = pl1;
    state->config.power_limit_pl2_w = pl2;
}

static void refresh_power_backend(AppState *state, gboolean report_status) {
    char error[256] = {0};
    if (cpu_linux_read_power_limits(&state->power_limits, error, sizeof(error)) == 0 &&
        state->power_limits.available) {
        uint64_t pl1_w = state->power_limits.pl1_uw / 1000000ULL;
        uint64_t pl2_w = state->power_limits.pl2_uw / 1000000ULL;
        uint64_t max_w = state->power_limits.pl1_max_uw / 1000000ULL;

        char *label_text = state->power_limits.has_pl2
                               ? g_strdup_printf(
                                     "Linux RAPL (%zu pacote): PL1 atual %llu W | PL2 atual %llu W | TDP máx. %llu W",
                                     state->power_limits.domain_count,
                                     (unsigned long long)pl1_w,
                                     (unsigned long long)pl2_w,
                                     (unsigned long long)max_w)
                               : g_strdup_printf(
                                     "Linux RAPL (%zu pacote): PL1 atual %llu W | TDP máx. %llu W",
                                     state->power_limits.domain_count,
                                     (unsigned long long)pl1_w,
                                     (unsigned long long)max_w);
        gtk_label_set_text(GTK_LABEL(state->power_backend_label), label_text);
        g_free(label_text);

        if (report_status) {
            set_status(state, "Leitura atual de potência (RAPL) atualizada.", FALSE);
        }
    } else {
        gtk_label_set_text(GTK_LABEL(state->power_backend_label),
                           error[0] != '\0' ? error : "Interface RAPL indisponível.");
        if (report_status) {
            set_status(state,
                       error[0] != '\0' ? error : "Interface RAPL indisponível.",
                       TRUE);
        }
    }

    power_config_to_widgets(state);
}

static void on_power_enable_toggled(GtkCheckButton *button, gpointer user_data) {
    (void)button;
    update_power_controls_sensitivity(user_data);
}

static void on_power_sync_toggled(GtkCheckButton *button, gpointer user_data) {
    (void)button;
    AppState *state = user_data;
    if (gtk_check_button_get_active(GTK_CHECK_BUTTON(state->power_sync_pl2_check))) {
        double pl1 = gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->power_pl1_spin));
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->power_pl2_spin), pl1);
    }
    update_power_controls_sensitivity(state);
}

static void on_power_pl1_changed(GtkSpinButton *spin, gpointer user_data) {
    (void)spin;
    AppState *state = user_data;
    if (gtk_check_button_get_active(GTK_CHECK_BUTTON(state->power_sync_pl2_check))) {
        double pl1 = gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->power_pl1_spin));
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->power_pl2_spin), pl1);
    }
}

static void on_power_read(GtkButton *button, gpointer user_data) {
    (void)button;
    refresh_power_backend(user_data, TRUE);
}

static gboolean save_power_config(AppState *state, gboolean restore_cpu_default) {
    if (!state->power_limits.available) {
        set_status(state, "Controle de potência RAPL indisponível neste hardware.", TRUE);
        return FALSE;
    }

    frequency_widgets_to_config(state);
    if (restore_cpu_default) {
        gtk_check_button_set_active(GTK_CHECK_BUTTON(state->power_enable_check), FALSE);
    }
    power_widgets_to_config(state);

    char error[256] = {0};
    if (cpu_config_validate(&state->config,
                            state->min_khz,
                            state->max_khz,
                            state->have_frequency_range ? 1 : 0,
                            error,
                            sizeof(error)) != 0) {
        set_status(state, error, TRUE);
        return FALSE;
    }

    char *temporary_path = NULL;
    GError *temporary_error = NULL;
    int fd = g_file_open_tmp("cpu-clock-switch-XXXXXX", &temporary_path, &temporary_error);
    if (fd < 0) {
        set_status(state,
                   temporary_error != NULL ? temporary_error->message
                                           : "Não foi possível criar arquivo temporário.",
                   TRUE);
        g_clear_error(&temporary_error);
        return FALSE;
    }
    close(fd);

    if (cpu_config_write(temporary_path, &state->config, error, sizeof(error)) != 0) {
        set_status(state, error, TRUE);
        g_unlink(temporary_path);
        g_free(temporary_path);
        return FALSE;
    }

    char *detail = NULL;
    if (!ensure_frequency_service(state, &detail)) {
        set_status(state,
                   detail != NULL ? detail
                                  : "Não foi possível instalar o serviço de frequência.",
                   TRUE);
        g_free(detail);
        g_unlink(temporary_path);
        g_free(temporary_path);
        return FALSE;
    }
    g_free(detail);
    detail = NULL;

    const char *script =
        restore_cpu_default
            ? "install -m 0644 \"$1\" \"$2\" && systemctl restart \"$3\" && /usr/local/bin/cpu-clock-switch-daemon --restore-power"
            : "install -m 0644 \"$1\" \"$2\" && systemctl restart \"$3\"";

    char *argv[] = {
        (char *)"sh",
        (char *)"-c",
        (char *)script,
        (char *)"_",
        temporary_path,
        (char *)CONFIG_PATH,
        (char *)SERVICE_NAME,
        NULL,
    };
    gboolean ok = command_run_pkexec(argv, &detail);
    g_unlink(temporary_path);
    g_free(temporary_path);

    if (!ok) {
        set_status(state, detail, TRUE);
        g_free(detail);
        return FALSE;
    }
    g_free(detail);

    refresh_power_backend(state, FALSE);
    refresh_metrics(state);

    if (restore_cpu_default) {
        set_status(state, "Limite de potência desativado e padrão da CPU restaurado.", FALSE);
    } else if (state->config.power_limit_enabled) {
        char *msg = g_strdup_printf(
            "Limite de potência aplicado (PL1=%llu W, PL2=%llu W) e salvo para o boot.",
            (unsigned long long)state->config.power_limit_pl1_w,
            (unsigned long long)state->config.power_limit_pl2_w);
        set_status(state, msg, FALSE);
        g_free(msg);
    } else {
        set_status(state, "Limite de potência automático desativado.", FALSE);
    }
    return TRUE;
}

static void on_power_save_apply(GtkButton *button, gpointer user_data) {
    (void)button;
    save_power_config(user_data, FALSE);
}

static void on_power_restore_defaults(GtkButton *button, gpointer user_data) {
    (void)button;
    save_power_config(user_data, TRUE);
}

/* ------------------------------------------------------------------------- */
/* Intel undervolt backend                                                    */
/* ------------------------------------------------------------------------- */

/* Copia offsets em mV para os controles correspondentes aos índices do backend. */
static void undervolt_values_to_widgets(
    AppState *state,
    const double offsets[UNDERVOLT_DOMAIN_COUNT]) {
    for (size_t index = 0; index < UNDERVOLT_DOMAIN_COUNT; ++index) {
        gtk_spin_button_set_value(GTK_SPIN_BUTTON(state->undervolt_spins[index]), offsets[index]);
    }
}

/* Coleta os offsets atuais da interface antes de validar e aplicar. */
static void undervolt_widgets_to_values(
    AppState *state,
    double offsets[UNDERVOLT_DOMAIN_COUNT]) {
    for (size_t index = 0; index < UNDERVOLT_DOMAIN_COUNT; ++index) {
        offsets[index] =
            gtk_spin_button_get_value(GTK_SPIN_BUTTON(state->undervolt_spins[index]));
    }
}

/* Mostra somente domínios retornados pelo hardware após a detecção; antes dela mantém todos visíveis. */
static void update_undervolt_domain_visibility(AppState *state) {
    for (size_t index = 0; index < UNDERVOLT_DOMAIN_COUNT; ++index) {
        gboolean visible =
            !state->undervolt_domains_detected || state->undervolt_present[index] != 0;
        gtk_widget_set_visible(state->undervolt_domain_labels[index], visible);
        gtk_widget_set_visible(state->undervolt_spins[index], visible);
        gtk_widget_set_visible(state->undervolt_domain_units[index], visible);
    }
}

/* Redetecta intel-undervolt, recarrega a configuração existente e atualiza disponibilidade dos controles. */
static void refresh_undervolt_backend(AppState *state) {
    state->undervolt_domains_detected = FALSE;
    memset(state->undervolt_present, 0, sizeof(state->undervolt_present));
    update_undervolt_domain_visibility(state);

    g_clear_pointer(&state->undervolt_program, g_free);
    state->undervolt_program = g_find_program_in_path("intel-undervolt");

    if (!cpu_linux_is_intel()) {
        gtk_label_set_text(GTK_LABEL(state->undervolt_backend_label),
                           "Indisponível: o processador detectado não é Intel.");
        gtk_widget_set_sensitive(state->undervolt_controls, FALSE);
        return;
    }

    if (state->undervolt_program == NULL) {
        gtk_label_set_text(GTK_LABEL(state->undervolt_backend_label),
                           "Indisponível: intel-undervolt não está instalado.");
        gtk_widget_set_sensitive(state->undervolt_controls, FALSE);
        return;
    }

    char *backend_text =
        g_strdup_printf("Backend: %s", state->undervolt_program);
    gtk_label_set_text(GTK_LABEL(state->undervolt_backend_label), backend_text);
    g_free(backend_text);
    gtk_widget_set_sensitive(state->undervolt_controls, TRUE);

    double offsets[UNDERVOLT_DOMAIN_COUNT];
    char error[256] = {0};
    if (undervolt_load_config(UNDERVOLT_CONFIG_PATH,
                              offsets,
                              error,
                              sizeof(error)) == 0) {
        undervolt_values_to_widgets(state, offsets);
    } else {
        set_status(state, error, TRUE);
    }

    gtk_check_button_set_active(GTK_CHECK_BUTTON(state->undervolt_boot_check),
                                command_systemctl_is_enabled(UNDERVOLT_SERVICE_NAME));
}

/* Executa a leitura privilegiada do backend, atualiza valores e registra quais domínios existem na CPU. */
static void on_undervolt_read(GtkButton *button, gpointer user_data) {
    (void)button;
    AppState *state = user_data;

    if (state->undervolt_program == NULL) {
        set_status(state, "intel-undervolt não está disponível.", TRUE);
        return;
    }

    /*
     * Reading the voltage mailbox requires the same privileged MSR access as
     * applying an offset, so this one diagnostic command is also run by
     * pkexec. The graphical process itself remains unprivileged.
     */
    char *argv[] = {
        (char *)"pkexec",
        state->undervolt_program,
        (char *)"read",
        NULL,
    };
    CommandResult result;
    if (!command_run(argv, &result)) {
        set_status(state, command_failure_detail(&result), TRUE);
        command_result_clear(&result);
        return;
    }

    double offsets[UNDERVOLT_DOMAIN_COUNT];
    unsigned char present[UNDERVOLT_DOMAIN_COUNT];
    undervolt_defaults(offsets);
    size_t found =
        undervolt_parse_read_output_masked(result.stdout_text, offsets, present);
    if (found == 0) {
        set_status(state,
                   "O backend respondeu, mas nenhum domínio de tensão pôde ser interpretado.",
                   TRUE);
    } else {
        memcpy(state->undervolt_present, present, sizeof(state->undervolt_present));
        state->undervolt_domains_detected = TRUE;
        update_undervolt_domain_visibility(state);
        undervolt_values_to_widgets(state, offsets);

        char *message = g_strdup_printf(
            "Hardware detectado: %zu domínio(s) de tensão suportado(s). "
            "Domínios ausentes foram ocultados e não serão alterados.",
            found);
        set_status(state, message, FALSE);
        g_free(message);
    }

    command_result_clear(&result);
}

/* Preserva a configuração existente, altera somente domínios detectados, aplica os offsets e sincroniza a opção de boot. */
static gboolean write_and_apply_undervolt(AppState *state) {
    double offsets[UNDERVOLT_DOMAIN_COUNT];
    undervolt_widgets_to_values(state, offsets);

    char error[256] = {0};
    if (undervolt_validate(offsets, error, sizeof(error)) != 0) {
        set_status(state, error, TRUE);
        return FALSE;
    }

    char *temporary_path = NULL;
    GError *temporary_error = NULL;
    int fd = g_file_open_tmp("intel-undervolt-XXXXXX", &temporary_path, &temporary_error);
    if (fd < 0) {
        set_status(state,
                   temporary_error != NULL ? temporary_error->message
                                           : "Não foi possível criar arquivo temporário.",
                   TRUE);
        g_clear_error(&temporary_error);
        return FALSE;
    }
    close(fd);

    /* Preserve every non-voltage setting already present in the backend file. */
    const unsigned char *present =
        state->undervolt_domains_detected ? state->undervolt_present : NULL;
    if (undervolt_write_config_copy_masked(UNDERVOLT_CONFIG_PATH,
                                           temporary_path,
                                           offsets,
                                           present,
                                           error,
                                           sizeof(error)) != 0) {
        set_status(state, error, TRUE);
        g_unlink(temporary_path);
        g_free(temporary_path);
        return FALSE;
    }

    gboolean at_boot =
        gtk_check_button_get_active(GTK_CHECK_BUTTON(state->undervolt_boot_check));
    const char *script =
        at_boot
            ? "install -m 0644 \"$1\" \"$2\" && \"$3\" apply && systemctl enable --now \"$4\""
            : "install -m 0644 \"$1\" \"$2\" && \"$3\" apply && systemctl disable \"$4\"";

    char *apply_argv[] = {
        (char *)"sh",
        (char *)"-c",
        (char *)script,
        (char *)"_",
        temporary_path,
        (char *)UNDERVOLT_CONFIG_PATH,
        state->undervolt_program,
        (char *)UNDERVOLT_SERVICE_NAME,
        NULL,
    };
    char *detail = NULL;
    gboolean ok = command_run_pkexec(apply_argv, &detail);
    g_unlink(temporary_path);
    g_free(temporary_path);

    if (!ok) {
        set_status(state, detail, TRUE);
        g_free(detail);
        return FALSE;
    }
    g_free(detail);

    set_status(state,
               at_boot ? "Undervolt aplicado e configurado para o boot."
                       : "Undervolt aplicado; reaplicação automática no boot desativada.",
               FALSE);
    return TRUE;
}

/* Callback do botão Salvar e aplicar; delega todo o fluxo validado à função central. */
static void on_undervolt_apply(GtkButton *button, gpointer user_data) {
    (void)button;
    AppState *state = user_data;

    if (state->undervolt_program == NULL) {
        set_status(state, "intel-undervolt não está disponível.", TRUE);
        return;
    }
    write_and_apply_undervolt(state);
}

/* Coloca os campos visíveis em 0 mV sem aplicar automaticamente, evitando mudanças acidentais. */
static void on_undervolt_zero(GtkButton *button, gpointer user_data) {
    (void)button;
    AppState *state = user_data;
    double offsets[UNDERVOLT_DOMAIN_COUNT];
    undervolt_defaults(offsets);
    undervolt_values_to_widgets(state, offsets);
    set_status(state, "Offsets colocados em 0 mV na tela; clique em aplicar para efetivar.", FALSE);
}

/* Callback que refaz apenas a detecção do backend de tensão. */
static void on_undervolt_refresh(GtkButton *button, gpointer user_data) {
    (void)button;
    AppState *state = user_data;
    refresh_undervolt_backend(state);
    set_status(state, "Detecção do backend de tensão atualizada.", FALSE);
}

/* ------------------------------------------------------------------------- */
/* Page construction                                                          */
/* ------------------------------------------------------------------------- */

/*
 * Folha de estilo autocontida com suporte automático a tema claro e escuro.
 */
static void apply_theme_css(AppState *state) {
    GtkSettings *settings = gtk_settings_get_default();
    gboolean prefer_dark = FALSE;
    if (settings != NULL) {
        g_object_get(settings, "gtk-application-prefer-dark-theme", &prefer_dark, NULL);
    }

    const char *dark_css =
        ".app-root { background: #0f1522; color: #e6edf7; }"
        ".hero-card, .section-card, .metric-card, .status-banner {"
        "  background: #172033;"
        "  border: 1px solid rgba(148, 163, 184, 0.22);"
        "  border-radius: 16px;"
        "  box-shadow: 0 8px 24px rgba(0, 0, 0, 0.28);"
        "}"
        ".hero-card { padding: 18px 20px; }"
        ".section-card { padding: 18px 20px; }"
        ".metric-card { padding: 14px; min-width: 150px; }"
        ".status-banner { padding: 14px 16px; }"
        ".status-error { background: #331c14; border-color: #c2410c; }"
        ".status-ok { background: #132a1f; border-color: #15803d; }"
        ".hero-title { font-size: 1.9rem; font-weight: 800; color: #f1f5f9; }"
        ".hero-subtitle { font-size: 1.0rem; color: #94a3b8; }"
        ".section-title { font-size: 1.3rem; font-weight: 800; color: #f1f5f9; }"
        ".section-subtitle { font-size: 0.94rem; color: #94a3b8; }"
        ".metric-title { font-size: 0.90rem; color: #94a3b8; }"
        ".metric-value { font-size: 1.45rem; font-weight: 800; color: #f8fafc; }"
        ".field-label { font-size: 0.98rem; font-weight: 600; color: #e2e8f0; }"
        ".field-help { font-size: 0.88rem; color: #94a3b8; }"
        "checkbutton, checkbutton label { color: #e2e8f0; }"
        "spinbutton, spinbutton text, entry, dropdown > button {"
        "  background: #101827;"
        "  color: #f8fafc;"
        "  border-color: rgba(148, 163, 184, 0.30);"
        "}"
        "dropdown popover contents, dropdown popover listview {"
        "  background: #101827;"
        "  color: #f8fafc;"
        "}"
        "dropdown popover listview row:selected {"
        "  background: #1e3a8a;"
        "  color: #ffffff;"
        "}"
        ".unit-chip {"
        "  background: #23304a;"
        "  color: #e2e8f0;"
        "  border-radius: 10px;"
        "  padding: 7px 10px;"
        "  font-weight: 700;"
        "}"
        ".icon-badge {"
        "  min-width: 36px;"
        "  min-height: 36px;"
        "  border-radius: 12px;"
        "  padding: 8px;"
        "  font-weight: 800;"
        "  background: #1e3a5f;"
        "  color: #93c5fd;"
        "}"
        ".badge-green { background: #143324; color: #4ade80; }"
        ".badge-red { background: #3b1818; color: #f87171; }"
        ".badge-purple { background: #2e1f4d; color: #c4b5fd; }"
        ".badge-amber { background: #3a2612; color: #fbbf24; }"
        ".badge-gray { background: #263145; color: #cbd5e1; }"
        ".metric-good { border-color: #22c55e; }"
        ".metric-critical { border-color: #ef4444; background: #24161a; }"
        ".status-error .status-title { font-size: 1.08rem; font-weight: 800; color: #fed7aa; }"
        ".status-error .status-message { font-size: 0.96rem; color: #fdba74; }"
        ".status-ok .status-title { font-size: 1.08rem; font-weight: 800; color: #bbf7d0; }"
        ".status-ok .status-message { font-size: 0.96rem; color: #86efac; }"
        ".modern-switcher button {"
        "  border-radius: 12px;"
        "  padding: 9px 16px;"
        "  color: #cbd5e1;"
        "  background: #172033;"
        "  border: 1px solid rgba(148, 163, 184, 0.22);"
        "}"
        ".modern-switcher button:checked {"
        "  background: #1e3a8a;"
        "  color: #ffffff;"
        "  border-color: #60a5fa;"
        "  font-weight: 800;"
        "}"
        ".action-row button {"
        "  padding: 10px 16px;"
        "  border-radius: 12px;"
        "  color: #f1f5f9;"
        "  background: #23304a;"
        "  border: 1px solid rgba(148, 163, 184, 0.28);"
        "}"
        ".action-row button.suggested-action {"
        "  background: #2563eb;"
        "  border-color: #3b82f6;"
        "  color: #ffffff;"
        "  font-weight: 700;"
        "}"
        ".field-spin { min-width: 155px; }";

    const char *light_css =
        ".app-root { background: #f4f7fb; color: #16213e; }"
        ".hero-card, .section-card, .metric-card, .status-banner {"
        "  background: #ffffff;"
        "  border: 1px solid rgba(35, 55, 85, 0.12);"
        "  border-radius: 16px;"
        "  box-shadow: 0 8px 24px rgba(31, 44, 86, 0.08);"
        "}"
        ".hero-card { padding: 18px 20px; }"
        ".section-card { padding: 18px 20px; }"
        ".metric-card { padding: 14px; min-width: 150px; }"
        ".status-banner { padding: 14px 16px; }"
        ".status-error { background: #fff4e8; border-color: #f4b979; }"
        ".status-ok { background: #edf9f0; border-color: #86efac; }"
        ".hero-title { font-size: 1.9rem; font-weight: 800; color: #1f2d55; }"
        ".hero-subtitle { font-size: 1.0rem; color: #687792; }"
        ".section-title { font-size: 1.3rem; font-weight: 800; color: #24365d; }"
        ".section-subtitle { font-size: 0.94rem; color: #64748b; }"
        ".metric-title { font-size: 0.90rem; color: #657391; }"
        ".metric-value { font-size: 1.45rem; font-weight: 800; color: #16213e; }"
        ".field-label { font-size: 0.98rem; font-weight: 600; color: #2b395c; }"
        ".field-help { font-size: 0.88rem; color: #64748b; }"
        "checkbutton, checkbutton label { color: #2b395c; }"
        ".unit-chip {"
        "  background: #edf2f8;"
        "  color: #344466;"
        "  border-radius: 10px;"
        "  padding: 7px 10px;"
        "  font-weight: 700;"
        "}"
        ".icon-badge {"
        "  min-width: 36px;"
        "  min-height: 36px;"
        "  border-radius: 12px;"
        "  padding: 8px;"
        "  font-weight: 800;"
        "  background: #eaf1ff;"
        "  color: #2563eb;"
        "}"
        ".badge-green { background: #eaf8ef; color: #15803d; }"
        ".badge-red { background: #feeceb; color: #c62828; }"
        ".badge-purple { background: #f1ebff; color: #6d28d9; }"
        ".badge-amber { background: #fef3c7; color: #b45309; }"
        ".badge-gray { background: #edf1f5; color: #475569; }"
        ".metric-good { border-color: #86efac; }"
        ".metric-critical { border-color: #efc1b9; background: #fffafa; }"
        ".status-error .status-title { font-size: 1.08rem; font-weight: 800; color: #8a3c00; }"
        ".status-error .status-message { font-size: 0.96rem; color: #95460d; }"
        ".status-ok .status-title { font-size: 1.08rem; font-weight: 800; color: #14532d; }"
        ".status-ok .status-message { font-size: 0.96rem; color: #166534; }"
        ".modern-switcher button { border-radius: 12px; padding: 9px 16px; color: #334155; }"
        ".modern-switcher button:checked {"
        "  background: #eaf1ff;"
        "  color: #1d4ed8;"
        "  font-weight: 800;"
        "}"
        ".action-row button { padding: 10px 16px; border-radius: 12px; }"
        ".field-spin { min-width: 155px; }";

    const char *css = prefer_dark ? dark_css : light_css;
    if (state->css_provider == NULL) {
        state->css_provider = gtk_css_provider_new();
        gtk_style_context_add_provider_for_display(gdk_display_get_default(),
                                                   GTK_STYLE_PROVIDER(state->css_provider),
                                                   GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }

#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(state->css_provider, css);
#else
    gtk_css_provider_load_from_data(state->css_provider, css, -1);
#endif
}

static void on_prefer_dark_theme_changed(GObject *object,
                                        GParamSpec *pspec,
                                        gpointer user_data) {
    (void)object;
    (void)pspec;
    apply_theme_css(user_data);
}

/* Cria um label com classe visual e alinhamento previsíveis. */
static GtkWidget *styled_label(const char *text, const char *css_class, float xalign) {
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), xalign);
    if (css_class != NULL) {
        gtk_widget_add_css_class(label, css_class);
    }
    return label;
}

/* Badge compacto usado como detalhe visual nos cards. */
static GtkWidget *icon_badge(const char *text, const char *extra_class) {
    GtkWidget *badge = styled_label(text, "icon-badge", 0.5F);
    if (extra_class != NULL) {
        gtk_widget_add_css_class(badge, extra_class);
    }
    return badge;
}

/* Card reutilizável para as métricas principais. */
static GtkWidget *metric_card(const char *icon,
                              const char *badge_class,
                              const char *title,
                              GtkWidget **value_label,
                              GtkWidget **badge_out) {
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(card, "metric-card");
    gtk_widget_set_hexpand(card, TRUE);

    GtkWidget *badge = icon_badge(icon, badge_class);
    gtk_box_append(GTK_BOX(card), badge);

    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_box_append(GTK_BOX(text), styled_label(title, "metric-title", 0.0F));

    GtkWidget *value = styled_label("—", "metric-value", 0.0F);
    gtk_label_set_ellipsize(GTK_LABEL(value), PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(text), value);
    gtk_box_append(GTK_BOX(card), text);

    if (value_label != NULL) {
        *value_label = value;
    }
    if (badge_out != NULL) {
        *badge_out = badge;
    }
    return card;
}

/* Card grande com título e subtítulo para agrupar formulários. */
static GtkWidget *section_card(const char *icon,
                               const char *badge_class,
                               const char *title,
                               const char *subtitle,
                               GtkWidget **content_out) {
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_widget_add_css_class(card, "section-card");

    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_append(GTK_BOX(header), icon_badge(icon, badge_class));

    GtkWidget *titles = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_box_append(GTK_BOX(titles), styled_label(title, "section-title", 0.0F));

    GtkWidget *subtitle_label = styled_label(subtitle, "section-subtitle", 0.0F);
    gtk_label_set_wrap(GTK_LABEL(subtitle_label), TRUE);
    gtk_box_append(GTK_BOX(titles), subtitle_label);
    gtk_box_append(GTK_BOX(header), titles);
    gtk_box_append(GTK_BOX(card), header);

    GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_box_append(GTK_BOX(card), content);
    if (content_out != NULL) {
        *content_out = content;
    }
    return card;
}

/* Linha de formulário com campo, unidade e explicação lateral. */
static GtkWidget *form_spin_row(GtkWidget *grid,
                                int row,
                                const char *label_text,
                                const char *helper_text,
                                const char *unit,
                                double minimum,
                                double maximum,
                                double step,
                                unsigned int digits) {
    GtkWidget *label = styled_label(label_text, "field-label", 0.0F);
    GtkWidget *spin = new_spin(minimum, maximum, step, digits);
    gtk_widget_add_css_class(spin, "field-spin");

    GtkWidget *unit_label = styled_label(unit, "unit-chip", 0.5F);
    GtkWidget *helper = styled_label(helper_text, "field-help", 0.0F);
    gtk_label_set_wrap(GTK_LABEL(helper), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(helper), 38);

    gtk_grid_attach(GTK_GRID(grid), label, 0, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), spin, 1, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), unit_label, 2, row, 1, 1);
    gtk_grid_attach(GTK_GRID(grid), helper, 3, row, 1, 1);
    return spin;
}

/* Cabeçalho principal do aplicativo. */
static GtkWidget *build_hero_header(void) {
    GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_widget_add_css_class(header, "hero-card");

    gtk_box_append(GTK_BOX(header), icon_badge("CPU", NULL));

    GtkWidget *titles = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_widget_set_hexpand(titles, TRUE);
    gtk_box_append(GTK_BOX(titles),
                   styled_label("CPU Switch Control", "hero-title", 0.0F));
    gtk_box_append(GTK_BOX(titles),
                   styled_label("Gerencia troca dinâmica de clock, limite de potência (W) e undervolt Intel.",
                                "hero-subtitle",
                                0.0F));
    gtk_box_append(GTK_BOX(header), titles);
    return header;
}

/* Banner de feedback que substitui o texto solto usado na interface antiga. */
static GtkWidget *build_status_banner(AppState *state) {
    GtkWidget *banner = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(banner, "status-banner");
    gtk_widget_set_visible(banner, FALSE);
    state->status_box = banner;

    state->status_badge = icon_badge("!", "badge-red");
    gtk_box_append(GTK_BOX(banner), state->status_badge);

    GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    state->status_title_label = styled_label("", "status-title", 0.0F);
    state->status_label = styled_label("", "status-message", 0.0F);
    gtk_label_set_wrap(GTK_LABEL(state->status_label), TRUE);
    gtk_box_append(GTK_BOX(text), state->status_title_label);
    gtk_box_append(GTK_BOX(text), state->status_label);
    gtk_box_append(GTK_BOX(banner), text);
    return banner;
}

/* Cards de resumo responsivos; permanecem visíveis ao alternar entre as abas. */
static GtkWidget *build_metric_cards(AppState *state) {
    GtkWidget *flow = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_NONE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(flow), 2);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 3);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 10);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 10);
    gtk_widget_set_hexpand(flow, TRUE);

    state->service_card =
        metric_card("S", "badge-red", "Serviço", &state->service_label, &state->service_badge);
    GtkWidget *usage =
        metric_card("%", "badge-green", "Uso atual da CPU", &state->usage_label, NULL);
    GtkWidget *frequency =
        metric_card("Hz", NULL, "Frequência atual", &state->frequency_label, NULL);
    GtkWidget *power =
        metric_card("W", "badge-amber", "Limite de potência", &state->power_metric_label, NULL);
    GtkWidget *range =
        metric_card("↔", "badge-purple", "Faixa comum", &state->range_label, NULL);
    GtkWidget *policies =
        metric_card("#", "badge-gray", "Políticas", &state->policy_label, NULL);

    gtk_flow_box_insert(GTK_FLOW_BOX(flow), state->service_card, -1);
    gtk_flow_box_insert(GTK_FLOW_BOX(flow), usage, -1);
    gtk_flow_box_insert(GTK_FLOW_BOX(flow), frequency, -1);
    gtk_flow_box_insert(GTK_FLOW_BOX(flow), power, -1);
    gtk_flow_box_insert(GTK_FLOW_BOX(flow), range, -1);
    gtk_flow_box_insert(GTK_FLOW_BOX(flow), policies, -1);
    return flow;
}

/* Monta todos os widgets da aba Frequência e conecta seus callbacks. */
static GtkWidget *build_frequency_page(AppState *state) {
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(page, 4);

    GtkWidget *content = NULL;
    GtkWidget *card =
        section_card("⚙",
                     NULL,
                     "Governor e frequências",
                     "Selecione o governor do processador ou use o modo Limiares para controlar os clocks.",
                     &content);

    GtkWidget *governor_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_append(GTK_BOX(governor_row), styled_label("Governor da CPU", "field-label", 0.0F));
    state->governor_dropdown = gtk_drop_down_new(NULL, NULL);
    gtk_widget_set_hexpand(state->governor_dropdown, TRUE);
    populate_governor_dropdown(state);
    g_signal_connect(state->governor_dropdown,
                     "notify::selected",
                     G_CALLBACK(on_governor_selected),
                     state);
    gtk_box_append(GTK_BOX(governor_row), state->governor_dropdown);
    gtk_box_append(GTK_BOX(content), governor_row);

    state->governor_help_label = styled_label("", "field-help", 0.0F);
    gtk_label_set_wrap(GTK_LABEL(state->governor_help_label), TRUE);
    gtk_box_append(GTK_BOX(content), state->governor_help_label);

    state->thresholds_panel = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_box_append(GTK_BOX(state->thresholds_panel),
                   gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

    state->frequency_controls = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(state->frequency_controls), 12);
    gtk_grid_set_column_spacing(GTK_GRID(state->frequency_controls), 14);

    state->low_threshold_spin =
        form_spin_row(state->frequency_controls,
                      0,
                      "Baixa carga abaixo de",
                      "Abaixo deste valor é usado o clock de baixa carga.",
                      "%",
                      0.0,
                      99.0,
                      1.0,
                      0);
    state->low_frequency_spin =
        form_spin_row(state->frequency_controls,
                      1,
                      "Clock de baixa carga",
                      "Frequência aplicada enquanto a CPU permanece em baixa carga.",
                      "MHz",
                      100.0,
                      10000.0,
                      100.0,
                      0);
    state->high_threshold_spin =
        form_spin_row(state->frequency_controls,
                      2,
                      "Alta carga acima de",
                      "Acima deste valor é usado o clock de alta carga.",
                      "%",
                      1.0,
                      100.0,
                      1.0,
                      0);
    state->high_frequency_spin =
        form_spin_row(state->frequency_controls,
                      3,
                      "Clock de alta carga",
                      "Frequência aplicada enquanto a CPU permanece em alta carga.",
                      "MHz",
                      100.0,
                      10000.0,
                      100.0,
                      0);
    state->interval_spin =
        form_spin_row(state->frequency_controls,
                      4,
                      "Intervalo de leitura",
                      "Intervalo entre duas amostras consecutivas do uso da CPU.",
                      "ms",
                      100.0,
                      5000.0,
                      100.0,
                      0);

    gtk_box_append(GTK_BOX(state->thresholds_panel), state->frequency_controls);

    gtk_box_append(GTK_BOX(state->thresholds_panel),
                   gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

    state->per_core_enable_check =
        gtk_check_button_new_with_label("Ativar boost por núcleo físico");
    g_signal_connect(state->per_core_enable_check,
                     "toggled",
                     G_CALLBACK(on_per_core_enable_toggled),
                     state);
    gtk_box_append(GTK_BOX(state->thresholds_panel), state->per_core_enable_check);

    GtkWidget *per_core_help = styled_label(
        "Enquanto o uso global ficar abaixo do limite superior, núcleos físicos individuais "
        "podem subir para o clock alto conforme a própria carga.",
        "field-help",
        0.0F);
    gtk_label_set_wrap(GTK_LABEL(per_core_help), TRUE);
    gtk_box_append(GTK_BOX(state->thresholds_panel), per_core_help);

    GtkWidget *per_core_grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(per_core_grid), 12);
    gtk_grid_set_column_spacing(GTK_GRID(per_core_grid), 14);
    state->per_core_low_threshold_spin =
        form_spin_row(per_core_grid,
                      0,
                      "Baixa carga do núcleo abaixo de",
                      "Abaixo deste uso individual o núcleo físico volta ao clock baixo.",
                      "%",
                      0.0,
                      99.0,
                      1.0,
                      0);
    state->per_core_high_threshold_spin =
        form_spin_row(per_core_grid,
                      1,
                      "Alta carga do núcleo acima de",
                      "Acima deste uso individual apenas este núcleo físico sobe ao clock alto.",
                      "%",
                      1.0,
                      100.0,
                      1.0,
                      0);
    gtk_box_append(GTK_BOX(state->thresholds_panel), per_core_grid);
    gtk_box_append(GTK_BOX(content), state->thresholds_panel);

    gtk_box_append(GTK_BOX(content), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

    state->game_affinity_enable_check =
        gtk_check_button_new_with_label("Fixar afinidade de jogos automaticamente");
    g_signal_connect(state->game_affinity_enable_check,
                     "toggled",
                     G_CALLBACK(on_game_affinity_toggled),
                     state);
    gtk_box_append(GTK_BOX(content), state->game_affinity_enable_check);

    GtkWidget *game_grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(game_grid), 12);
    gtk_grid_set_column_spacing(GTK_GRID(game_grid), 14);
    state->game_reserved_cores_spin =
        form_spin_row(game_grid,
                      0,
                      "Núcleos físicos reservados para o sistema",
                      "Reserva os primeiros núcleos físicos (ex.: cpu0–1); jogos recebem os demais (incluindo os últimos/melhores).",
                      "núcleos",
                      1.0,
                      16.0,
                      1.0,
                      0);
    gtk_box_append(GTK_BOX(content), game_grid);

    gtk_box_append(GTK_BOX(content), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

    state->core_cap_enable_check =
        gtk_check_button_new_with_label("Limitar clock por núcleo (núcleos preferenciais)");
    g_signal_connect(state->core_cap_enable_check,
                     "toggled",
                     G_CALLBACK(on_core_cap_toggled),
                     state);
    gtk_box_append(GTK_BOX(content), state->core_cap_enable_check);

    GtkWidget *core_cap_grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(core_cap_grid), 12);
    gtk_grid_set_column_spacing(GTK_GRID(core_cap_grid), 14);
    GtkWidget *pref_label = styled_label("Núcleos preferenciais (core_id)", "field-label", 0.0F);
    state->core_cap_preferred_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(state->core_cap_preferred_entry), "12,13");
    GtkWidget *pref_help = styled_label(
        "IDs físicos separados por vírgula (ex.: 12,13). Aplicado com governor nativo (schedutil, ondemand, etc.).",
        "field-help",
        0.0F);
    gtk_label_set_wrap(GTK_LABEL(pref_help), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(pref_help), 38);
    gtk_grid_attach(GTK_GRID(core_cap_grid), pref_label, 0, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(core_cap_grid), state->core_cap_preferred_entry, 1, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(core_cap_grid), styled_label("ID", "unit-chip", 0.5F), 2, 0, 1, 1);
    gtk_grid_attach(GTK_GRID(core_cap_grid), pref_help, 3, 0, 1, 1);

    state->core_cap_turbo_spin =
        form_spin_row(core_cap_grid,
                      1,
                      "Teto dos preferenciais",
                      "Frequência máxima permitida nos núcleos preferenciais.",
                      "MHz",
                      100.0,
                      10000.0,
                      100.0,
                      0);
    state->core_cap_other_spin =
        form_spin_row(core_cap_grid,
                      2,
                      "Teto dos demais núcleos",
                      "Frequência máxima permitida nos demais núcleos físicos.",
                      "MHz",
                      100.0,
                      10000.0,
                      100.0,
                      0);
    gtk_box_append(GTK_BOX(content), core_cap_grid);

    gtk_box_append(GTK_BOX(content), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));

    state->uncore_limit_enable_check =
        gtk_check_button_new_with_label("Limitar clock de Uncore/Cache (Intel MSR 0x620)");
    g_signal_connect(state->uncore_limit_enable_check,
                     "toggled",
                     G_CALLBACK(on_uncore_limit_toggled),
                     state);
    gtk_box_append(GTK_BOX(content), state->uncore_limit_enable_check);

    GtkWidget *uncore_grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(uncore_grid), 12);
    gtk_grid_set_column_spacing(GTK_GRID(uncore_grid), 14);
    state->uncore_min_spin =
        form_spin_row(uncore_grid,
                      0,
                      "Uncore mínimo",
                      "Multiplicador mínimo (passos de 100 MHz).",
                      "MHz",
                      800.0,
                      6000.0,
                      100.0,
                      0);
    state->uncore_max_spin =
        form_spin_row(uncore_grid,
                      1,
                      "Uncore máximo",
                      "Teto de L3/Ring/Uncore (ex.: 1800–2000 MHz no sweet spot).",
                      "MHz",
                      800.0,
                      6000.0,
                      100.0,
                      0);
    gtk_box_append(GTK_BOX(content), uncore_grid);

    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 9);
    gtk_widget_add_css_class(actions, "action-row");
    GtkWidget *save = gtk_button_new_with_label("Salvar");
    GtkWidget *save_restart = gtk_button_new_with_label("Salvar e reiniciar serviço");
    GtkWidget *defaults = gtk_button_new_with_label("Restaurar padrões");
    GtkWidget *refresh = gtk_button_new_with_label("Redetectar CPU");
    gtk_widget_add_css_class(save, "suggested-action");

    g_signal_connect(save, "clicked", G_CALLBACK(on_frequency_save), state);
    g_signal_connect(save_restart, "clicked", G_CALLBACK(on_frequency_save_restart), state);
    g_signal_connect(defaults, "clicked", G_CALLBACK(on_frequency_defaults), state);
    g_signal_connect(refresh, "clicked", G_CALLBACK(on_hardware_refresh), state);

    gtk_box_append(GTK_BOX(actions), save);
    gtk_box_append(GTK_BOX(actions), save_restart);
    gtk_box_append(GTK_BOX(actions), defaults);

    GtkWidget *spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer, TRUE);
    gtk_box_append(GTK_BOX(actions), spacer);
    gtk_box_append(GTK_BOX(actions), refresh);

    gtk_box_append(GTK_BOX(content), actions);
    gtk_box_append(GTK_BOX(page), card);
    return page;
}

/* Monta a aba Potência para configurar o teto em Watts via Linux RAPL (PL1/PL2). */
static GtkWidget *build_power_page(AppState *state) {
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(page, 4);

    GtkWidget *content = NULL;
    GtkWidget *card =
        section_card("W",
                     "badge-amber",
                     "Limite máximo de potência (RAPL)",
                     "Define um teto em Watts (PL1/PL2) no hardware. O daemon aplica na inicialização e reaplica após suspensão.",
                     &content);

    state->power_backend_label =
        styled_label("Linux RAPL: detectando...", "field-help", 0.0F);
    gtk_label_set_wrap(GTK_LABEL(state->power_backend_label), TRUE);
    gtk_box_append(GTK_BOX(content), state->power_backend_label);

    state->power_controls = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);

    state->power_enable_check =
        gtk_check_button_new_with_label("Ativar limite máximo de potência (PL1 / PL2)");
    g_signal_connect(state->power_enable_check,
                     "toggled",
                     G_CALLBACK(on_power_enable_toggled),
                     state);
    gtk_box_append(GTK_BOX(state->power_controls), state->power_enable_check);

    state->power_sync_pl2_check =
        gtk_check_button_new_with_label("Travar pico curto (PL2) igual ao teto contínuo (PL1)");
    g_signal_connect(state->power_sync_pl2_check,
                     "toggled",
                     G_CALLBACK(on_power_sync_toggled),
                     state);
    gtk_box_append(GTK_BOX(state->power_controls), state->power_sync_pl2_check);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 12);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 14);

    state->power_pl1_spin =
        form_spin_row(grid,
                      0,
                      "Potência contínua (PL1)",
                      "Teto sustentado (long_term). Abaixo dele o clock não é limitado.",
                      "W",
                      (double)CPU_POWER_LIMIT_MIN_W,
                      (double)CPU_POWER_LIMIT_MAX_W,
                      5.0,
                      0);
    g_signal_connect(state->power_pl1_spin,
                     "value-changed",
                     G_CALLBACK(on_power_pl1_changed),
                     state);

    state->power_pl2_spin =
        form_spin_row(grid,
                      1,
                      "Potência de pico (PL2)",
                      "Teto para rajadas curtas (short_term). Igual ao PL1 nunca ultrapassa o limite.",
                      "W",
                      (double)CPU_POWER_LIMIT_MIN_W,
                      (double)CPU_POWER_LIMIT_MAX_W,
                      5.0,
                      0);
    gtk_box_append(GTK_BOX(state->power_controls), grid);

    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 9);
    gtk_widget_add_css_class(actions, "action-row");
    GtkWidget *apply = gtk_button_new_with_label("Salvar e aplicar");
    GtkWidget *restore = gtk_button_new_with_label("Restaurar padrão da CPU");
    GtkWidget *read = gtk_button_new_with_label("Ler hardware");
    gtk_widget_add_css_class(apply, "suggested-action");

    g_signal_connect(apply, "clicked", G_CALLBACK(on_power_save_apply), state);
    g_signal_connect(restore, "clicked", G_CALLBACK(on_power_restore_defaults), state);
    g_signal_connect(read, "clicked", G_CALLBACK(on_power_read), state);

    gtk_box_append(GTK_BOX(actions), apply);
    gtk_box_append(GTK_BOX(actions), restore);
    GtkWidget *spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer, TRUE);
    gtk_box_append(GTK_BOX(actions), spacer);
    gtk_box_append(GTK_BOX(actions), read);
    gtk_box_append(GTK_BOX(state->power_controls), actions);

    gtk_box_append(GTK_BOX(content), state->power_controls);
    gtk_box_append(GTK_BOX(page), card);
    return page;
}

/* Monta a aba Tensão mantendo a detecção dinâmica de domínios do backend. */
static GtkWidget *build_undervolt_page(AppState *state) {
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(page, 4);

    GtkWidget *content = NULL;
    GtkWidget *card =
        section_card("V",
                     "badge-purple",
                     "Controle de tensão",
                     "Use offsets negativos pequenos e teste estabilidade. Após a leitura, somente domínios realmente expostos pelo hardware permanecem visíveis.",
                     &content);

    state->undervolt_backend_label =
        styled_label("Backend: detectando...", "field-help", 0.0F);
    gtk_label_set_wrap(GTK_LABEL(state->undervolt_backend_label), TRUE);
    gtk_box_append(GTK_BOX(content), state->undervolt_backend_label);

    state->undervolt_controls = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 12);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 14);

    for (size_t index = 0; index < UNDERVOLT_DOMAIN_COUNT; ++index) {
        state->undervolt_domain_labels[index] =
            styled_label(UNDERVOLT_DOMAIN_NAMES[index], "field-label", 0.0F);
        state->undervolt_spins[index] =
            new_spin(UNDERVOLT_MIN_MV, UNDERVOLT_MAX_MV, 1.0, 2);
        gtk_widget_add_css_class(state->undervolt_spins[index], "field-spin");
        state->undervolt_domain_units[index] =
            styled_label("mV", "unit-chip", 0.5F);

        gtk_grid_attach(GTK_GRID(grid),
                        state->undervolt_domain_labels[index],
                        0,
                        (int)index,
                        1,
                        1);
        gtk_grid_attach(GTK_GRID(grid),
                        state->undervolt_spins[index],
                        1,
                        (int)index,
                        1,
                        1);
        gtk_grid_attach(GTK_GRID(grid),
                        state->undervolt_domain_units[index],
                        2,
                        (int)index,
                        1,
                        1);
    }
    gtk_box_append(GTK_BOX(state->undervolt_controls), grid);

    state->undervolt_boot_check =
        gtk_check_button_new_with_label("Reaplicar automaticamente no boot");
    gtk_box_append(GTK_BOX(state->undervolt_controls), state->undervolt_boot_check);

    GtkWidget *actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 9);
    gtk_widget_add_css_class(actions, "action-row");
    GtkWidget *read = gtk_button_new_with_label("Ler hardware");
    GtkWidget *apply = gtk_button_new_with_label("Salvar e aplicar");
    GtkWidget *zero = gtk_button_new_with_label("Colocar tudo em 0 mV");
    GtkWidget *refresh = gtk_button_new_with_label("Redetectar backend");
    gtk_widget_add_css_class(apply, "suggested-action");

    g_signal_connect(read, "clicked", G_CALLBACK(on_undervolt_read), state);
    g_signal_connect(apply, "clicked", G_CALLBACK(on_undervolt_apply), state);
    g_signal_connect(zero, "clicked", G_CALLBACK(on_undervolt_zero), state);
    g_signal_connect(refresh, "clicked", G_CALLBACK(on_undervolt_refresh), state);

    gtk_box_append(GTK_BOX(actions), read);
    gtk_box_append(GTK_BOX(actions), apply);
    gtk_box_append(GTK_BOX(actions), zero);
    gtk_box_append(GTK_BOX(actions), refresh);
    gtk_box_append(GTK_BOX(state->undervolt_controls), actions);

    GtkWidget *note =
        styled_label("A GUI nunca envia offset positivo. Alterações em /etc são feitas por pkexec; o aplicativo continua executando como usuário comum.",
                     "field-help",
                     0.0F);
    gtk_label_set_wrap(GTK_LABEL(note), TRUE);
    gtk_box_append(GTK_BOX(state->undervolt_controls), note);

    gtk_box_append(GTK_BOX(content), state->undervolt_controls);
    gtk_box_append(GTK_BOX(page), card);
    return page;
}

/* ------------------------------------------------------------------------- */
/* Application lifecycle                                                      */
/* ------------------------------------------------------------------------- */

/* Libera timers e memória pertencentes ao estado quando a janela é destruída. */
static void app_state_free(gpointer data) {
    AppState *state = data;
    if (state == NULL) {
        return;
    }

    if (state->metrics_timer != 0) {
        g_source_remove(state->metrics_timer);
    }
    if (state->service_timer != 0) {
        g_source_remove(state->service_timer);
    }
    if (state->dark_theme_signal_id != 0) {
        GtkSettings *settings = gtk_settings_get_default();
        if (settings != NULL) {
            g_signal_handler_disconnect(settings, state->dark_theme_signal_id);
        }
    }
    if (state->css_provider != NULL) {
        gtk_style_context_remove_provider_for_display(gdk_display_get_default(),
                                                      GTK_STYLE_PROVIDER(state->css_provider));
        g_clear_object(&state->css_provider);
    }
    g_free(state->undervolt_program);
    g_free(state);
}

/* Cria o estado da aplicação, monta a janela, carrega configuração e inicia atualizações periódicas. */
static void activate(GtkApplication *application, gpointer user_data) {
    (void)user_data;

    GtkWindow *existing = gtk_application_get_active_window(application);
    if (existing != NULL) {
        gtk_window_present(existing);
        return;
    }

    AppState *state = g_new0(AppState, 1);

    char config_error[256] = {0};
    if (cpu_config_load(CONFIG_PATH,
                        &state->config,
                        config_error,
                        sizeof(config_error)) != 0) {
        cpu_config_defaults(&state->config);
    }

    apply_theme_css(state);
    GtkSettings *settings = gtk_settings_get_default();
    if (settings != NULL) {
        state->dark_theme_signal_id =
            g_signal_connect(settings,
                             "notify::gtk-application-prefer-dark-theme",
                             G_CALLBACK(on_prefer_dark_theme_changed),
                             state);
    }

    state->window = gtk_application_window_new(application);
    gtk_window_set_title(GTK_WINDOW(state->window), "CPU Switch Control");
    gtk_window_set_default_size(GTK_WINDOW(state->window), 980, 760);
    g_object_set_data_full(G_OBJECT(state->window), "cpu-switch-state", state, app_state_free);

    GtkWidget *scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller),
                                   GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    gtk_window_set_child(GTK_WINDOW(state->window), scroller);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_widget_add_css_class(root, "app-root");
    gtk_widget_set_margin_top(root, 18);
    gtk_widget_set_margin_bottom(root, 18);
    gtk_widget_set_margin_start(root, 18);
    gtk_widget_set_margin_end(root, 18);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), root);

    gtk_box_append(GTK_BOX(root), build_hero_header());
    gtk_box_append(GTK_BOX(root), build_status_banner(state));

    GtkWidget *stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(stack), 160);

    GtkWidget *frequency_page = build_frequency_page(state);
    GtkWidget *power_page = build_power_page(state);
    GtkWidget *undervolt_page = build_undervolt_page(state);
    gtk_stack_add_titled(GTK_STACK(stack), frequency_page, "frequency", "Frequência");
    gtk_stack_add_titled(GTK_STACK(stack), power_page, "power", "Potência");
    gtk_stack_add_titled(GTK_STACK(stack), undervolt_page, "voltage", "Tensão");

    GtkWidget *switcher = gtk_stack_switcher_new();
    gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(switcher), GTK_STACK(stack));
    gtk_widget_set_halign(switcher, GTK_ALIGN_START);
    gtk_widget_add_css_class(switcher, "modern-switcher");
    gtk_box_append(GTK_BOX(root), switcher);

    gtk_box_append(GTK_BOX(root), build_metric_cards(state));

    gtk_widget_set_vexpand(stack, TRUE);
    gtk_box_append(GTK_BOX(root), stack);

    refresh_hardware_detection(state, FALSE);
    refresh_power_backend(state, FALSE);
    refresh_undervolt_backend(state);

    if (config_error[0] != '\0') {
        set_status(state, config_error, TRUE);
    } else {
        set_status(state, NULL, FALSE);
    }

    refresh_metrics(state);
    refresh_service_status(state);
    state->metrics_timer = g_timeout_add(500, refresh_metrics, state);
    state->service_timer = g_timeout_add_seconds(2, refresh_service_status, state);

    gtk_window_present(GTK_WINDOW(state->window));
}

/* Inicializa GtkApplication e entrega o ciclo de eventos ao GTK. */
int main(int argc, char **argv) {
    GtkApplication *application =
        gtk_application_new("io.github.xoykor.cpu-switch-control", (GApplicationFlags)0);
    g_signal_connect(application, "activate", G_CALLBACK(activate), NULL);

    int status = g_application_run(G_APPLICATION(application), argc, argv);
    g_object_unref(application);
    return status;
}
