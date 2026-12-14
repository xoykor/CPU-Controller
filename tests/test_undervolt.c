/*
 * Testes da camada de undervolt.
 *
 * O foco é garantir parsing correto, rejeição de valores perigosos e preservação
 * de domínios que o hardware não expõe ao usuário.
 */

#define _POSIX_C_SOURCE 200809L

#include "undervolt.h"

#include <assert.h>
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Helper dos testes: lê o arquivo inteiro para comparar o texto gerado. */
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

int main(void) {
    /*
     * Respeita a locale do ambiente para reproduzir a execução real da GUI.
     * No CI este teste também roda com pt_BR.UTF-8, onde o separador é vírgula.
     */
    assert(setlocale(LC_ALL, "") != NULL);

    /* 1) Valores negativos dentro da faixa são aceitos; overvolt é rejeitado. */
    double offsets[UNDERVOLT_DOMAIN_COUNT] = {-70.0, 0.0, -60.5, 0.0, 0.0};
    char error[256] = {0};
    assert(undervolt_validate(offsets, error, sizeof(error)) == 0);

    offsets[0] = 10.0;
    assert(undervolt_validate(offsets, error, sizeof(error)) != 0);
    offsets[0] = -70.0;

    /* 2) A reescrita deve preservar comentários e opções que não são offsets. */
    char source[] = "/tmp/intel-undervolt-source-XXXXXX";
    int source_fd = mkstemp(source);
    assert(source_fd >= 0);
    FILE *source_file = fdopen(source_fd, "w");
    assert(source_file != NULL);
    fputs("enable no\n"
          "# keep this comment\n"
          "undervolt 0 'CPU' -10\n"
          "undervolt 2 'CPU Cache' -20\n"
          "interval 5000\n",
          source_file);
    fclose(source_file);

    char destination[] = "/tmp/intel-undervolt-dest-XXXXXX";
    int destination_fd = mkstemp(destination);
    assert(destination_fd >= 0);
    close(destination_fd);

    assert(undervolt_write_config_copy(source,
                                       destination,
                                       offsets,
                                       error,
                                       sizeof(error)) == 0);

    char *rewritten = read_file(destination);
    assert(strstr(rewritten, "# keep this comment") != NULL);
    assert(strstr(rewritten, "interval 5000") != NULL);
    assert(strstr(rewritten, "undervolt 0 'CPU' -70.00") != NULL);
    assert(strstr(rewritten, "undervolt 2 'CPU Cache' -60.50") != NULL);
    free(rewritten);

    /* 3) Simula a saída real de uma CPU que expõe apenas CPU, Cache e Uncore. */
    double parsed[UNDERVOLT_DOMAIN_COUNT];
    unsigned char present[UNDERVOLT_DOMAIN_COUNT];
    undervolt_defaults(parsed);
    size_t found = undervolt_parse_read_output_masked(
        "CPU (0): -70.31 mV\nCACHE (2): -60.55 mV\nUncore (3): -25.00 mV\n",
        parsed,
        present);
    assert(found == 3);
    assert(present[0] == 1);
    assert(present[1] == 0);
    assert(present[2] == 1);
    assert(present[3] == 1);
    assert(present[4] == 0);
    assert(parsed[0] < -70.30 && parsed[0] > -70.32);
    assert(parsed[2] < -60.54 && parsed[2] > -60.56);
    assert(parsed[3] < -24.99 && parsed[3] > -25.01);

    /* 4) Domínios ausentes da máscara devem permanecer literalmente inalterados. */
    char masked_source[] = "/tmp/intel-undervolt-masked-source-XXXXXX";
    int masked_source_fd = mkstemp(masked_source);
    assert(masked_source_fd >= 0);
    FILE *masked_source_file = fdopen(masked_source_fd, "w");
    assert(masked_source_file != NULL);
    fputs("undervolt 0 'CPU' -10\n"
          "undervolt 1 'GPU' -5\n"
          "undervolt 2 'CPU Cache' -20\n"
          "undervolt 3 'Uncore' -15\n"
          "undervolt 4 'Analog I/O' -7\n",
          masked_source_file);
    fclose(masked_source_file);

    char masked_destination[] = "/tmp/intel-undervolt-masked-dest-XXXXXX";
    int masked_destination_fd = mkstemp(masked_destination);
    assert(masked_destination_fd >= 0);
    close(masked_destination_fd);

    double masked_offsets[UNDERVOLT_DOMAIN_COUNT] = {-70.0, 0.0, -60.5, -25.0, 0.0};
    unsigned char masked_present[UNDERVOLT_DOMAIN_COUNT] = {1, 0, 1, 1, 0};
    assert(undervolt_write_config_copy_masked(masked_source,
                                              masked_destination,
                                              masked_offsets,
                                              masked_present,
                                              error,
                                              sizeof(error)) == 0);

    char *masked_rewritten = read_file(masked_destination);
    assert(strstr(masked_rewritten, "undervolt 0 'CPU' -70.00") != NULL);
    assert(strstr(masked_rewritten, "undervolt 1 'GPU' -5") != NULL);
    assert(strstr(masked_rewritten, "undervolt 2 'CPU Cache' -60.50") != NULL);
    assert(strstr(masked_rewritten, "undervolt 3 'Uncore' -25.00") != NULL);
    assert(strstr(masked_rewritten, "undervolt 4 'Analog I/O' -7") != NULL);
    free(masked_rewritten);

    unlink(masked_source);
    unlink(masked_destination);

    /* 5) Arquivo sem quebra de linha final e com entrada duplicada deve gerar saída limpa. */
    char nl_source[] = "/tmp/intel-undervolt-nl-source-XXXXXX";
    int nl_source_fd = mkstemp(nl_source);
    assert(nl_source_fd >= 0);
    FILE *nl_source_file = fdopen(nl_source_fd, "w");
    assert(nl_source_file != NULL);
    fputs("undervolt 0 'CPU' -10\nundervolt 0 'CPU' -15\ninterval 5000", nl_source_file);
    fclose(nl_source_file);

    char nl_dest[] = "/tmp/intel-undervolt-nl-dest-XXXXXX";
    int nl_dest_fd = mkstemp(nl_dest);
    assert(nl_dest_fd >= 0);
    close(nl_dest_fd);

    double nl_offsets[UNDERVOLT_DOMAIN_COUNT] = {-50.0, 0.0, -40.0, 0.0, 0.0};
    unsigned char nl_present[UNDERVOLT_DOMAIN_COUNT] = {1, 0, 1, 0, 0};
    assert(undervolt_write_config_copy_masked(nl_source,
                                              nl_dest,
                                              nl_offsets,
                                              nl_present,
                                              error,
                                              sizeof(error)) == 0);
    char *nl_rewritten = read_file(nl_dest);
    assert(strstr(nl_rewritten, "interval 5000\nundervolt 2 'CPU Cache' -40.00\n") != NULL);
    assert(strstr(nl_rewritten, "-15") == NULL);
    free(nl_rewritten);
    unlink(nl_source);
    unlink(nl_dest);

    unlink(source);
    unlink(destination);
    puts("undervolt tests: ok");
    return 0;
}
