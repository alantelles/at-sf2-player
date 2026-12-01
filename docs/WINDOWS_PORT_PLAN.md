# Desejo Futuro — Suporte a Windows (VST3)

Este documento registra o planejamento para adicionar suporte de compilação e distribuição do **AT SF2 Player** no **Windows (x86_64 VST3)**.

---

## 1. Estado Atual da Arquitetura

O núcleo do plugin já é **100% portável** para Windows (C++17 padrão + SDK VST3):
- Motor de áudio e TinySoundFont (`src/synth_engine.h`, `src/synth_engine.cpp`, `third_party/tsf.h`)
- Processor e roteamento multi-part / multi-out (`src/processor.h`, `src/processor.cpp`)
- Controller, parâmetros e MIDI mapping (`src/controller.h`, `src/controller.cpp`, `src/plugin_ids.h`, `src/velocity_curve.h`)
- Interfaces do SDK VST3 (`third_party/pluginterfaces/`)

As únicas partes acopladas ao Linux hoje são:
1. **Interface gráfica (`src/view_x11.h`, `src/view_x11.cpp`)**: usa X11 (`kPlatformTypeX11EmbedWindowID`), Cairo/PangoCairo e diálogos via `zenity`/`kdialog` (`fork`/`execvp`).
2. **Entrypoints da biblioteca (`src/factory.cpp`)**: no Windows, além de `GetPluginFactory`, o host VST3 espera `InitDll` e `ExitDll`.
3. **Sistema de build e empacotamento (`Makefile`, `.github/workflows/`)**: hoje gera apenas o bundle `Contents/x86_64-linux/ATSF2Player.so`.

---

## 2. Plano de Implementação

### Etapa 1 — Abstrair lógica/estado compartilhado da UI (opcional, recomendado)
- Extrair para um helper comum (ex.: `src/view_common.h`) a lógica independente de plataforma que hoje está em `view_x11.cpp`:
  - Formatação de valores, bancos/patches, filtragem de busca
  - Geometria dos controles (`Rect`), specs dos sliders e mapeamento de coordenadas
  - Serialização/leitura de presets de parte (`.sf2part`)

### Etapa 2 — Implementar `ViewWin32` (`src/view_win32.h`, `src/view_win32.cpp`)
- **Abordagem recomendada (100% nativa, zero DLLs externas)**:
  - Implementar `IPlugView` suportando `kPlatformTypeHWND` com janela filha Win32 (`CreateWindowExW`, `WndProc`, `SetTimer` para redraw/polling).
  - Renderização com **Direct2D + DirectWrite** (nativos do Windows, com anti-aliasing e tipografia equivalentes ao Cairo/Pango).
  - Diálogos de arquivo `.sf2` e `.sf2part` via **`GetOpenFileNameW` / `GetSaveFileNameW`** (`comdlg32.lib`).
- **Alternativa (reaproveitar Cairo/Pango)**:
  - Compilar com MSYS2 / MinGW-w64 usando `cairo_win32_surface_create(hdc)` dentro de um `HWND` Win32.

### Etapa 3 — Entrypoints Windows em `src/factory.cpp`
- Exportar `InitDll()` e `ExitDll()` sob `#ifdef _WIN32` (além de `GetPluginFactory()`), mantendo `ModuleEntry`/`ModuleExit` no Linux.

### Etapa 4 — Build e Empacotamento (`.vst3`)
- Configurar build Windows via **CMake** (MSVC ou MinGW-w64) ou **GitHub Actions** (`windows-latest`).
- Gerar a estrutura padrão de bundle VST3 no Windows:
  ```text
  ATSF2Player.vst3/
    Contents/
      Resources/
        README.md
        LICENSE
        VERSION
      x86_64-win/
        ATSF2Player.vst3   (DLL compilada, renomeada para .vst3)
  ```
- Instalação no Windows: copiar a pasta `ATSF2Player.vst3` para `C:\Program Files\Common Files\VST3\`.

### Etapa 5 — Validação
- Compilar e rodar `tests/test_host.cpp` adaptado para carregar a DLL no Windows (`LoadLibraryA` / `GetProcAddress`).
- Validar carregamento, áudio, multi-part, multi-out e UI no Reaper (Windows).
