# Handoff de Desenvolvimento - MicroSIP 3.22.3 para Testes Massivos SIP

_Gerado em: 22/04/2026_

## 1. Objetivo da Aplicação

Este workspace contém um fork local do MicroSIP 3.22.3 para Windows. O objetivo principal é transformar o MicroSIP em uma ferramenta técnica de testes massivos SIP por número, voltada não para rotinas de call center comercial, mas sim para diagnóstico bruto de discagem e roteamento de mídia.

O usuário trabalha com telecom e precisa:

- Importar uma base CSV;
- Discar sequencialmente dezenas ou centenas de milhares de números;
- Obter o resultado SIP técnico linha a linha (código, classe, cabeçalhos, etc);
- Identificar cenários de mídia de forma inteligente, especialmente as detecções de Caixas Postais e interceptações logo no Early Media (antes mesmo da conexão ser tarifada no 200 OK);
- Encerrar automaticamente ligações inviáveis assim que o cenário de Caixa Postal/Sinal (Beep) for estatisticamente confirmado em tempo-real para economizar recursos e dinheiro.

## 2. Estado Atual do Desenvolvimento

A aplicação evoluiu radicalmente de um processamento em lote via CLI (Command Line Interface - de dezenas de segundos) para um **Whisper Motor Embutido Native C++ (Embedded Whisper)** altamente veloz.

- **Interface Lote (Batch Dialer):** O discador realiza a leitura, discagem em sequencia e a exportação em CSV que documenta latência, classes SIP, cabeçalhos específicos (inclusive _P-Asserted-Identity_), causas e transcrições auditáveis da mídia.
- **Motor Whisper Embutido:** O PJSIP foi adaptado com uma interceptação estrita na porta nativa PJMEDIA (`pjmedia_port`), injetando em um anel de buffer atômico (`CallAudioBuffer`) e permitindo que a IA rode de forma contínua desde as respostas `18x Ringing`. O `whisper_full` age ativamente com `n_threads=4`. A limitação de alucinações (fator `max_tokens`) e supressão inteligente trouxeram as decisões de transcrição para a escala de **milissegundos**.
- **Identificação Instantânea de Beeps:** Um sistema heurístico atua nos portões de áudio para reconhecer características agudas que delimitam um *beep* telefônico, gerando um recado explícito de hangup imediato ignorando tempos de fala;
- **Estabilidade:** Vulnerabilidades críticas em *Race Conditions* dentro do PJSIP foram fixadas (Double-frees no agrupamento PJSIP geravam o temido erro `STATUS_HEAP_CORRUPTION`). O sistema agora faz a devida limpeza de memória de cada chamada por baixo dos panos mantendo a thread segura.
- **Fim de campanha estabilizado:** Foi corrigido o encerramento indevido do aplicativo ao finalizar a lista de discagem. A causa estava na limpeza concorrente entre a thread de análise do Embedded Whisper, os runtimes por chamada (`VmDetectionRuntime`) e a porta custom PJMEDIA usada para captura de áudio.
- `Debug|Win32` e `Release|Win32` compilaram com zero erros em 22/04/2026 e novamente após a correção de fim de campanha em 21/04/2026.

## 3. Histórico Narrativo de Desenvolvimento

1. A ideia iniciou adaptando as propriedades do MicroSIP para permitir `CSV Dialer`. A complexidade evoluiu para coletar não só sucesso/falha, mas detalhar as fases provisórias de SDP e Early Media.
2. Em seguida, implementamos o CLI do Whisper (`whisper-cli.exe` de gravação de arquivos `WAV` com duração fixa de 8s). Contudo, o sistema ainda exibia graves engasgos e falhas de sincronicidade; ligações caixas postais acabavam conectando ativamente aos 200 OK pelo processamento demorar entre 20 a 35 segundos para cruzar a análise de sub-arquivos.
3. Para curar a latência, abolimos a gravação do CLI externo e arquitetamos o **Embedded Whisper (Runtime de Detecção)** usando as bibliotecas do `ggml`/`whisper` atrelado fortemente ao C++. Foram construídas threads assíncronas que decodificam fragmentos de áudio de 1,5 em 1,5 segundos em tempo-real. A latência de tomada de decisão agora reside entre 600 a 1800 milissegundos, com encurtamentos para Beeps identificados por energia de RMS Zero-Crossing (caindo para poucos décimos de segundo).
4. Uma etapa recente resolveu instabilidades duras de memória (`STATUS_HEAP_CORRUPTION`) que fechavam o MicroSIP ao encerrar campanhas. Esse bug envolvia `pjsua_conf_remove_port` junto às coleções do Pool do PJMEDIA acionados simultaneamente pela interface e pelo core PJSIP no encerramento da chamada. A lógica passou a usar barreiras atômicas seguras baseadas em `Critical Sections`.
5. A correção mais recente validada pelo usuário eliminou o fechamento indevido quando a última linha da lista de discagem termina. Foram adicionados controles de vida útil em `VmDetectionRuntime` (`pendingDelete` e `activeUsers`), helpers `AcquireVmRuntime`/`ReleaseVmRuntime`, descarte de resultados atrasados em `OnEmbeddedVmResult` e ownership mais seguro do pool da porta de captura PJMEDIA via `capture_port_on_destroy`.

## 4. Arquitetura PJSIP / Whisper

O `BatchDialer` integra ambos os mecanismos (Network & Audio Inference):

1. **Ciclo de Chamada:** `GetNextPendingRow` insere o telefone na arquitetura PJSIP `MakeCallId`. As transcrições SIP (`on_call_tsx_state`) alimentam o `BatchDialRow` dinamicamente.
2. **Buffer Atômico de Early Media:** O gatilho principal não exige mais `P-Asserted-Identity`. Ao encontrar **qualquer provisão SDP com sinal de voz**, uma porta custom real-time é inserida no conference bridge de áudio. Suas frames caem em `CallAudioBuffer`.
3. **Analítico Assíncrono:** Em um ciclo veloz e invisível, o `VmWorkerLoop` sonda as ativações em buffers de todas as chamadas. Assim que `1500ms` de áudio são capturados, o `RunEmbeddedPartialAsr` descarrega os samples em `whisper_full`. Se ele detecta silêncio, recados curtos, sinais de operadora ou Beep, a variável local assoma sua pontuação (Baseada em Híbridos Semânticos com Regex) até atingir o threshold.
4. **Rescisão Segura:** Alcançado ou superado os 80 pontos para suspeita de secretária eletrônica, o sistema tranca as operações pelo `m_vmRuntimesCs`, tira a porta do cache e expulsa a call via `HangupVoicemailCall`.
5. **Vida útil dos runtimes:** A thread `VmWorkerLoop` não trabalha mais com ponteiros crus coletados previamente sem proteção. Ela coleta ids de chamadas ativas, faz `AcquireVmRuntime` antes da análise e libera com `ReleaseVmRuntime`. Quando a chamada finaliza, `RemoveVmRuntime` marca `pendingDelete`/`byeSent` e só libera a memória quando não há usuários ativos.
6. **Ownership da captura PJMEDIA:** A porta custom `vm_capture` agora carrega o pool em `CapturePortData` e libera esse pool dentro de `capture_port_on_destroy`. Isso evita liberar memória enquanto a remoção assíncrona do conference bridge ainda pode estar propagando callbacks.

## 5. Linguagens, Bibliotecas e Ferramentas

- **Linguagem Principal:** C++ (C++11/14), C, e MFC / ATL para abstrações das janelas Windows.
- **Telecom Stack:** `pjproject 2.15.1` (PJSIP, PJSUA, PJMEDIA, PJNATH, PJLIB).
- **Audio Codec:** `Opus 1.5.2` (com bibliotecas locais prebuilt compiladas em third_party).
- **Core de Inteligência:** Bibliotecas vinculadas do Whisper (`ggml.dll`, `ggml-base.dll`, `ggml-cpu.dll`, `whisper.dll`) consumindo o modelo binário estático `ggml-base-q5_1.bin`.
- **Compilação:** Toolset `v140`, IDE subjacente do MSBuild. Configuração testada de Win32 compilada com Visual Studio 2019 Toolkit.

## 6. Scripts Inerentes para Manutenção / Builds

Abrir PowerShell no caminho-raiz (`MicroSIP-3.22.3-src`):

*Build Completo em Modo Release (Recomendado):*
```powershell
& 'C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\MSBuild\Current\Bin\MSBuild.exe' MicroSIP-3.22.3-src\microsip.vcxproj /p:Configuration=Release /p:Platform=Win32 /m
```

*Build Completo em Modo Debug:*
```powershell
& 'C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\MSBuild\Current\Bin\MSBuild.exe' MicroSIP-3.22.3-src\microsip.vcxproj /p:Configuration=Debug /p:Platform=Win32 /m
```

## 7. Decisões Analíticas / Estratégias

* **Processamento Local (Fim da Nuvem):** Manter o modelo do Whisper rodando no próprio client Windows preserva o orçamento de escala (visto que o processamento em nuvem de 50.000 chamadas explodiria gastos) e suprime latência de subida pela rede.
* **Truncamento de Tokens (max_tokens=32):** Inserimos uma limitação forte para inibir que pequenas estéticas de áudio criem loops infinitos alucinatórios gerados pelas bibliotecas GGML. A saída precoce torna possível a quebra da ligação antes da tarifação `200 OK`.
* **Substituição Segura do CLI:** Acabamos com gravações I/O mecânicas no disco (WAV). Reduz severamente a fadiga do HD SSD e atua nas RAMs de maneira silenciosa e elegante. O CSV reportou ganhos exponenciais e zerou anomalias congelantes (State == "Capturando...").

## 8. Considerações Omitidas por Segurança

* Números de telefone testados no projeto real na pasta não estarão salvos.
* Credenciais, registros de tráfego privados gerados pelas operadoras nacionais SIP não farão parte deste versionamento.
* Logs exodados via `pcapng` do Wireshark não estão anexos ao ecossistema do Github.

## 9. Próximos Passos (Backlog Futuro)

1. **Otimização Métrica Heurística de Beep:** Atualmente a detecção híbrida atua sob frequências RMS. Em caso de falsos positivos com vozes muitos agudas próximas aos picos do sinal PJSIP, criar um filtro de frequências Fourier (FFT) em vez de apenas energia Root Mean Square, ou usar threshold regulável via UI.
2. **Atualização do Dicionário NLP:** Caso existam mensagens novas ("Sua chamada está sendo encaminhada..."), bastará o usuário inserir regras gramaticais adicionais em `BatchDialer.cpp`.
3. **Distribuição Portable:** Se este discador precisar funcionar subitamente em outra empresa, é vital testar se a pasta inteira contendo o `microsip.exe` e os arquivos `.dll` e `.bin` funcionam de forma "Plug-and-Play".
4. Monitorar o consumo de CPU em longo prazo caso o usuário dispare 10.000 ligações e observe lentidões se o PJSIP esticá-las excessivamente em blocos (a thread poll não acusa problemas no momento).
