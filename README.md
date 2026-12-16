# CPU Switch Control

Controlador de CPU para Linux escrito em **C17**, com interface **GTK4** e daemon nativo. O projeto centraliza monitoramento, troca dinâmica de frequência e integração opcional com undervolt Intel em uma aplicação pequena, auditável e sem runtime interpretado.

> Foco atual: Linux com `cpufreq`, systemd e CPUs Intel compatíveis com o backend de undervolt utilizado.

## Início rápido

Em Arch Linux/CachyOS:

```sh
sudo pacman -S --needed base-devel gtk4 polkit
make
make test
sudo make install
sudo make enable
```

A interface gráfica roda como usuário comum; operações privilegiadas são elevadas pontualmente por `pkexec`.

## Recursos

- Detecta automaticamente as políticas `cpufreq` e a faixa comum de frequência.
- Exibe uso e frequência atuais.
- Seletor de **governor da CPU** (`Limiares (CPU Switch)` ou governors nativos do kernel como `schedutil` e `performance`).
- Alterna entre clock de baixa e alta carga com histerese configurável.
- **Boost opcional por núcleo físico**: eleva núcleos físicos individuais (agrupando irmãos SMT/Hyper-Threading) quando sua carga própria ultrapassa o limiar configurado, mantendo a regra global acima do limite superior.
- **Afinidade automática de jogos**: detecta jogos ativos (via DRM `fdinfo` / Wine / Proton / Steam) e fixa automaticamente suas threads nos núcleos físicos dedicados, reservando núcleos para o sistema e respeitando `taskset` manual.
- **Limite de potência (PL1 / PL2 em Watts)** via Linux RAPL (`/sys/class/powercap`), aplicado pelo daemon na inicialização e reaplicado após suspensão.
- Mantém compatibilidade com `/etc/cpu-clock-switch.json` das versões anteriores.
- Painel de undervolt Intel com CPU, GPU, CPU Cache, System Agent e Analog I/O.
- Usa `intel-undervolt` como backend quando ele está instalado e o firmware permite.
- A interface nunca permite offset positivo; a faixa exposta é de `-150` a `0 mV`.
- Pode habilitar `intel-undervolt.service` para reaplicar a tensão no boot.
- A GUI roda sem root e usa `pkexec` somente nas operações que realmente precisam de privilégio.

## Organização do código

O projeto foi dividido para que cada arquivo tenha uma responsabilidade clara:

- `src/main.c`: interface GTK4 e callbacks.
- `src/config.c` / `config.h`: leitura, escrita e validação do JSON.
- `src/cpu_linux.c` / `cpu_linux.h`: acesso a `/proc` e `/sys/.../cpufreq`.
- `src/command.c` / `command.h`: execução de comandos, `pkexec` e systemd.
- `src/undervolt.c` / `undervolt.h`: leitura e atualização de `intel-undervolt.conf`.
- `src/daemon.c`: loop de histerese do serviço de frequência.

Os pontos menos óbvios do código têm comentários explicando a intenção, principalmente ordem de escrita do cpufreq, histerese, preservação da configuração de undervolt e fronteiras de privilégio.

## Dependências

### Arch Linux / CachyOS

```sh
sudo pacman -S --needed base-devel gtk4 polkit
```

Para habilitar o painel de tensão Intel:

```sh
sudo pacman -S --needed intel-undervolt
```

A parte de frequência funciona mesmo sem `intel-undervolt`.

## Compilar e testar

```sh
make test
make
```

O build usa C17 com `-Wall -Wextra -Wpedantic`.

## Instalar

```sh
sudo make install
sudo make enable
```

Depois execute:

```sh
cpu-switch-control
```

## Configuração

A frequência usa:

```text
/etc/cpu-clock-switch.json
```

O undervolt usa o arquivo padrão do backend:

```text
/etc/intel-undervolt.conf
```

Ao salvar tensão, a aplicação preserva comentários e configurações não relacionadas e substitui apenas as cinco linhas `undervolt`.

## Histerese

O daemon trabalha em três regiões:

- uso abaixo do limite inferior: aplica o clock de baixa carga;
- uso acima do limite superior: aplica o clock de alta carga;
- uso entre os dois limites: mantém o estado anterior.

Isso evita ficar alternando rapidamente de frequência quando o uso oscila perto de um limite.


## Segurança e limites

- O painel de undervolt não expõe offsets positivos.
- A disponibilidade de undervolt depende do hardware, firmware e do backend `intel-undervolt`.
- Alterações de frequência e tensão podem afetar estabilidade; valide configurações gradualmente.
- A configuração em `/etc/cpu-clock-switch.json` é preservada durante reinstalações quando já existe.

## Licença

GNU General Public License v3.0. Consulte [LICENSE](LICENSE).
