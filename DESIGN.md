# Piano Architetturale — *Islands of Wakfu* Static Recompilation (`wakfu-recomp`)

## 1. Panoramica & Obiettivi
`wakfu-recomp` è un progetto di **ricompilazione statica AOT su PC Windows x64 (`x86_64`)** del titolo Xbox 360 XBLA ***Islands of Wakfu*** (Title ID `0x584109AA`, Media ID `0x40681201`, XDK `2.0.20353.0`).

L'approccio prevede di:
1. Tradurre staticamente il codice PowerPC Big-Endian di `extracted/default.pe` (`0x82000000..0x826C0000`, `11.241` funzioni in `.pdata`) in C++20 tramite **XenonRecomp**, compilato nativamente con `clang++` x64 (`LLVM-MinGW 23 UCRT`) e `lld`.
2. Tradurre gli shader microcode della GPU ATI Xenos (`57` `.xpu` + `17` `.xvu` su disco + `78` container shader embedded in `.rdata`) in HLSL → SPIR-V tramite **XenosRecomp** + `dxc.exe`, validandoli rispetto ai **74 file `.xpupdb`/`.xvupdb`** che contengono il sorgente HLSL originale.
3. Fornire un runtime nativo Windows x64 modulare (memoria virtuale guest a 4 GB, 148 import `xboxkrnl.exe`, 43 import `xam.xex`, VFS su `extracted/`, ring-buffer PM4 + backend grafico **Vulkan 1.3**, audio WASAPI + decoder XMA2, input XInput).

---

## 2. Dati Tecnici Chiave (da `docs/XEX_ANALYSIS.md`)

| Parametro | Valore Verificato |
|---|---|
| Eseguibile | `default.xex` (`6,889,472` B) → `default.pe` (`7,077,888` B, `0x6C0000`) |
| Image Base / Entry Point | `0x82000000` / `0x821A1090` |
| Sezione `.text` | `0x82100000..0x826258FC` (`5,396,732` B) |
| Funzioni `.pdata` | `11,241` entry (`0x820DE600`, `89,928` B) |
| Import Kernel / XAM / XBDM | `148` `xboxkrnl.exe` (`136` fn + `12` var), `43` `xam.xex`, **`0` `xbdm.xex`** |
| Risorsa XDBF `584109AA` | Mappata a `0x82690000..0x826BDCFD` (`187,645` B) |
| Engine / Scripting | Engine C++ Ankama Play (XDK `20353` LTCG) + **Lua 5.1.4** (`602` `.lua` su disco) |
| UI & Localizzazione | `IslandsOfWakfu.xzp` (`XUIZ`, `271.8` MB, `588` asset tra `.png`, `.xur`, `.wmv`, `.ttf`) + `42` `.xus` |
| Shader Xenos | `57` `.xpu` + `17` `.xvu` (con `74` `.xpupdb`/`.xvupdb` HLSL) + `78` embedded in `.rdata` (`11` PS + `67` VS) |
| Audio & Video | `XACT3` + `XAudio2` (`WaveBank.xwb` in **XMA**, `15` banchi `.xwb` in **xWMA**); `6` `.wmv` in `Media/Videos/` |

---

## 3. Architettura & Scelte Tecnologiche

### 3.1 Ricompilazione CPU (`XenonRecomp` → C++20)
- **Spazio di indirizzamento guest contiguo (4 GB)**: riserva tramite `VirtualAlloc(nullptr, 0x100000000ULL, MEM_RESERVE, PAGE_NOACCESS)` (con commit progressivo/mappatura su pagine Xbox 360: immagine PE a `0x82000000`, stack e heap `0x00000000..0x7FFFFFFF` / `0xA0000000..0xDFFFFFFF`, variabili kernel ed area MMIO/GPU).
- **Endianness & SIMD**: ogni accesso memoria nel codice generato usa load/store big-endian (`__builtin_bswap16/32/64`); le istruzioni vettoriali `VMX128` vengono mappate su intrinseci SSE4.1/AVX2 via `simde` / header PPC di `XenonRecomp`.
- **Dispatch indiretto (`bctr` / chiamate virtuali C++ / Lua)**: tabella piatta `guest_va -> PPCFunc*` popolata a startup dalle `11.241` funzioni + entry point e puntatori dinamici in `.pdata`/`.rdata` (`vtable`), più thunk dedicati per i `179` import funzione (`136` `xboxkrnl` + `43` `xam`).
- **Sharding & Build**: suddivisione dell'output `XenonRecomp` in shard C++ (es. 32–64 file `ppc_recomp_NNN.cpp`) con precompiled header (`ppc_context.h`) per mantenere tempi rapidi di rebuild incrementale e build pulita (`ninja` + `clang++ -O2`).

### 3.2 Backend Grafico Moderno: **Vulkan 1.3** (scelta primaria) + Intercettazione PM4 HLE
- **Perché Vulkan 1.3 rispetto a D3D12**:
  1. **Allineamento diretto con la toolchain host**: è già installato **Vulkan SDK `1.4.363.0`** (`dxc.exe`, `spirv-opt.exe`, `spirv-val.exe`, `vulkan-1.lib`), mentre l'ambiente compila con `llvm-mingw` Clang 23 (dove l'ABI C pura di Vulkan elimina le incompatibilità MinGW/COM note su `ID3D12Device::GetDesc` / D3D12 headers).
  2. **Mappatura fedele di ATI Xenos**: `VK_KHR_dynamic_rendering`, `VK_EXT_extended_dynamic_state3`, `VK_EXT_custom_border_color`, `VK_KHR_synchronization2` e compute shader permettono di replicare senza attrito stati dinamici, formati DXT/swizzled, vertex fetch `vfetch` big-endian ed eDRAM resolve.
  3. **Isolamento RHI**: il command processor PM4 parlerà con un'interfaccia astratta minimale `src/gpu/rhi/` così da non precludere un eventuale backend D3D12 futuro.
- **Perché intercettare al confine Kernel `Vd*` / PM4 Ring Buffer (anziché HLE di D3D9)**:
  - `D3D9`, `XGRAPHC`, `XUIRNDR` e `XUIVIDE` sono compilati **staticamente con LTCG** dentro `default.pe`.
  - L'eseguibile scrive comandi GPU standard **PM4 Xenos** nel ring buffer registrato con `VdInitializeRingBuffer` e li invia tramite `VdGetSystemCommandBuffer` / `VdSwap`, sincronizzandosi con `VdSetGraphicsInterruptCallback`.
  - Intercettare i 22 import `Vd*` + decodificare i pacchetti PM4 cattura in un unico punto **sia il renderer 2D/3D Ankama sia l'intera UI XUI (`271.8 MB`) e i pass di post-processing**, senza dover riconoscere centinaia di funzioni D3D9 inlined.

### 3.3 Pipeline Shader (`XenosRecomp` + Oracolo `.xpupdb`/`.xvupdb` → SPIR-V)
- **Sorgenti microcode**:
  - `57` `.xpu` + `17` `.xvu` caricati da `Media/Shaders/` (o compilati offline in cache SPIR-V).
  - `78` shader Xenos embedded in `.rdata` (`11` pixel `0x102A1100` + `67` vertex `0x102A1101`, tra cui shader interni `XUIRNDR`/blit/clear).
- **Pipeline**:
  1. Estrarre tutti i `152` microcode shader (`74` su disco + `78` embedded) indicizzandoli per hash del bytecode/microcode (`XXH64`/SHA-1).
  2. Tradurre in HLSL SM 6.0 tramite **XenosRecomp** (adattato ai binding `DescriptorSet` / push constants del backend Vulkan).
  3. Compilare HLSL → **SPIR-V** tramite `C:\VulkanSDK\1.4.363.0\Bin\dxc.exe -spirv` e validare con `spirv-val.exe`.
  4. **Verifica 1:1 via PDB**: confrontare semanticamente costanti, sampler, interpolatori e logica dei `74` shader esterni contro il codice HLSL originale estratto dai rispettivi `.xpupdb`/`.xvupdb`.

### 3.4 Sottosistema Kernel (`xboxkrnl.exe` — 148 ordinali) & XAM (`xam.xex` — 43 ordinali)
1. **12 Variabili Globali Kernel (`kVariable`)**: allocate e inizializzate nella memoria guest prima dell'ingresso a `0x821A1090`:
   `XboxHardwareInfo` (retail console flags), `XboxKrnlVersion` (`2.0.20353.0`), `KeTimeStampBundle` (aggiornato ad alta risoluzione per `QueryPerformanceCounter`/`GetTickCount`), `XexExecutableModuleHandle` (punta a `LDR_DATA_TABLE_ENTRY` sintetico con header XEX2 per `RtlImageXexHeaderField`/`XexGetModuleSection`), `ExLoadedCommandLine`, `ExThreadObjectType`, `VdGlobalDevice`, `VdGlobalXamDevice`, `VdGpuClockInMHz` (`500`), `VdHSIOCalibrationLock`, `KeDebugMonitorData`, `KeCertMonitorData`.
2. **Memoria & Threading**:
   - `NtAllocateVirtualMemory` / `NtFreeVirtualMemory` e `MmAllocatePhysicalMemoryEx` / `MmFreePhysicalMemory` / `MmGetPhysicalAddress` (allocatore fisico nello spazio guest per ring buffer GPU, vertex/texture buffers e buffer XMA).
   - `ExCreateThread` / `ExTerminateThread` / `NtResumeThread` / `NtSuspendThread`: thread Win32 nativi ciascuno con proprio `PPCContext` e `KPCR`/TLS (`KeTlsAlloc/Get/Set/Free`, `64` slot dichiarati nell'header XEX2).
   - Sync: `NtCreateEvent`, `NtSetEvent`, `NtClearEvent`, `NtCreateSemaphore`, `NtReleaseSemaphore`, `KeWaitForSingleObject`, `KeWaitForMultipleObjects`, `NtWaitForSingleObjectEx`, `Rtl*CriticalSection`, spinlock (`KfAcquireSpinLock`/`KfReleaseSpinLock`).
3. **VFS & File I/O (`extracted/`)**:
   - `ObCreateSymbolicLink` mappa `game:` e `d:` → `extracted/` (case-insensitive su Windows); `cache:` / `save:` → `userdata/saves/`.
   - `NtCreateFile`, `NtOpenFile`, `NtReadFile`, `NtReadFileScatter`, `NtWriteFile`, `NtQueryInformationFile`, `NtQueryVolumeInformationFile`, `NtQueryDirectoryFile`, `NtQueryFullAttributesFile`, `NtClose`.
4. **XAM (`43` ordinali)**:
   - Licenza & Sistema: `XamContentGetLicenseMask` (ord. `614`, configurabile per full XBLA unlock locale), `XGetLanguage`, `XGetGameRegion`, `XGetVideoMode` (1280×720 HD default), `XGetAVPack`, `XamGetExecutionId`, `XamGetSystemVersion`.
   - Profilo & Salvataggi locali: `XamUserGetSigninState`, `XamUserGetXUID`, `XamUserGetSigninInfo`, `XamUserReadProfileSettings`, `XamUserWriteProfileSettings`, `XamContentCreateEx`/`Close`/`GetDeviceData`/`GetDeviceState`, `XamNotifyCreateListener`/`XNotifyGetNext` (gestione `XN_SYS_SIGNINCHANGED`, ecc.).
   - UI di sistema HLE non bloccanti (`XamShowSigninUI`, `XamShowDeviceSelectorUI`, `XamShowMessageBoxUIEx`, ecc.) per evitare stalli al boot.

### 3.5 Audio (`XAudio2` + `XMA2`) & Input & Video
- **Audio**: `XACT3` e `XAUDIO2` girano nel codice PPC ricompilato: i `15` WaveBank `xWMA` (`WaveBankFx.xwb` + `1..14.xwb`) vengono decodificati via software PPC e inviati già mixati a `XAudioRegisterRenderDriverClient` / `XAudioSubmitRenderDriverFrame` → **WASAPI / SDL3 Audio** (48 kHz float32). I `20` brani musicali XMA in `WaveBank.xwb` richiedono la decodifica hardware `XMACreateContext` / `XMAReleaseContext`, implementata tramite **FFmpeg `libavcodec` (`AV_CODEC_ID_XMA2`)** (o `xma_parse` + decoder dedicato).
- **Input**: `XamInputGetCapabilities`, `XamInputGetState`, `XamInputSetState`, `XamInputGetKeystrokeEx` mappati su XInput nativo (Windows) + tastiera.
- **Video `.wmv`**: `6` file in `Media/Videos/` + `8` `.wmv` in `IslandsOfWakfu.xzp`. In prima battuta supportare stub sicuro / skip su `XUIVIDE` per raggiungere il menu/gameplay, poi decodifica via FFmpeg (`wmv3`/`vc1`) verso texture Vulkan.

---

## 4. Struttura Proposta del Repository

```text
wakfu-recomp/
├── AGENTS.md                   # Regole operative inderogabili (timeout <=25s, log sintetici, build+CTest)
├── CLAUDE.md                   # Replica regole operative per agenti Claude/compatibili
├── DESIGN.md                   # Questo documento architetturale
├── CMakeLists.txt              # Build Ninja + Clang++ x64 + CTest (TIMEOUT 25 su ogni test)
├── CMakePresets.json           # Preset configure/build Windows x64 LLVM-MinGW
├── docs/
│   └── XEX_ANALYSIS.md         # Analisi completa default.xex, sezioni, 191 import e asset
├── tools/
│   ├── extract_stfs.py         # Estrattore container STFS -> extracted/
│   ├── analyze_xex.py          # Decifratura XEX2 -> default.pe + report import/asset
│   ├── run_with_timeout.py     # Wrapper esecuzione test con timeout rigido 25s + taskkill /F /T
│   └── wakfu_recomp.toml       # Configurazione XenonRecomp (sezioni, .pdata, switch, save/restgprlr)
├── third_party/
│   ├── XenonRecomp/            # Submodule/vendor PPC -> C++
│   ├── XenosRecomp/            # Submodule/vendor Shader Xenos -> HLSL
│   ├── simde/                  # VMX128 -> x86_64 SSE/AVX
│   ├── VulkanMemoryAllocator/  # Allocatore memoria GPU
│   └── SDL3/                   # Windowing, input, audio fallback
├── src/
│   ├── recomp/
│   │   ├── ppc_context.h       # Stato registri PPC, memory helpers big-endian
│   │   ├── ppc_func_mapping.cpp
│   │   └── generated/          # Shard C++ generati da XenonRecomp
│   ├── kernel/
│   │   ├── kernel_vars.cpp     # 12 variabili globali xboxkrnl in memoria guest
│   │   ├── memory.cpp          # Guest 4GB address space + MmPhysical + NtVirtual
│   │   ├── threading.cpp       # ExCreateThread, KeTls, eventi, semafori, CS
│   │   ├── vfs.cpp             # Symbolic link (game:\ -> extracted\) + Nt*File
│   │   ├── xboxkrnl_stubs.cpp  # Stub rate-limited (max 3 log/ordinale + riepilogo)
│   │   └── xam.cpp             # XamUser, XamContent, XamNotify, XamInput, XamShow*
│   ├── gpu/
│   │   ├── vd_driver.cpp       # 22 import Vd* + ring buffer + interrupt callback
│   │   ├── pm4_processor.cpp   # Parser pacchetti PM4 Xenos
│   │   ├── edram.cpp           # Gestione render target / depth / resolve
│   │   ├── shader_cache.cpp    # Hash Xenos microcode -> pipeline SPIR-V
│   │   └── rhi/vulkan_backend.cpp
│   ├── audio/
│   │   ├── xaudio_driver.cpp   # XAudioSubmitRenderDriverFrame -> WASAPI/SDL3
│   │   └── xma_decoder.cpp     # XMACreateContext -> FFmpeg XMA2
│   └── app/
│       └── main.cpp            # Entry point, CLI (--headless, --capture-frame, --max-frames)
├── tests/
│   ├── test_timeout_runner.py  # Verifica kill forzato <=25s
│   ├── test_guest_loader.cpp   # Caricamento default.pe, variabili kernel, endianness
│   ├── test_vfs.cpp            # Risoluzione game:\Media\... su extracted/
│   ├── test_boot_headless.cpp  # Avvio entry 0x821A1090 con timeout 25s
│   ├── test_shaders_spirv.py   # Validazione XenosRecomp + dxc + spirv-val vs .xpupdb/.xvupdb
│   └── test_first_frame.py     # Verifica frame non nero catturato entro 25s
├── extracted/                  # [IGNORATO DA GIT] Asset + default.xex + default.pe
└── Islands of Wakfu (World) (XBLA)/  # [IGNORATO DA GIT] Container LIVE originale
```

---

## 5. Piano a Milestone (fino al Primo Boot e Primo Frame Renderizzato)

> Ogni milestone termina obbligatoriamente con **build pulita** (`cmake --build build --clean-first`) + **CTest completo** (`ctest --test-dir build --output-on-failure --timeout 25`).

### Milestone 0 — Setup Regole, Estrazione Container & Analisi `default.xex` *(Completata)*
- Creazione `AGENTS.md`, `CLAUDE.md`, `.gitignore`, `tools/extract_stfs.py`, `tools/analyze_xex.py`.
- Estrazione completa di `4,677` file (`843,001,154` B) in `extracted/`, decifratura `default.pe` (`7,077,888` B) e redazione `docs/XEX_ANALYSIS.md` + `DESIGN.md`.

### Milestone 1 — Toolchain CMake/Ninja, Runner Timeout 25s, Spazio Guest 4 GB & PE Loader
- Creare `tools/run_with_timeout.py` (timeout rigido `<= 25s`, terminazione albero processi con `taskkill /F /T`).
- Configurare `CMakeLists.txt` + `CMakePresets.json` (Clang++ 23 x64, Ninja, CTest con `TIMEOUT 25`).
- Implementare `GuestMemory` (4 GB `VirtualAlloc`), loader di `extracted/default.pe` a `0x82000000`, inizializzazione delle **12 variabili globali kernel** e della tabella thunk import.
- **Criteri di verifica (CTest)**:
  - `test_timeout_runner`: verifica terminazione forzata entro 25s di un processo bloccante.
  - `test_guest_loader`: verifica mapping `.rdata`/`.pdata`/`.text`/`.data`/XDBF `584109AA` e lettura big-endian delle 12 globali kernel.

### Milestone 2 — Integrazione `XenonRecomp` & Compilazione C++ di `default.pe`
- Integrare `XenonRecomp` + `simde` e configurare `tools/wakfu_recomp.toml` (gestione `savegprlr`/`restgprlr`, `11.241` funzioni `.pdata`, rilevamento jump table `switch`).
- Generare gli shard C++ e la tabella di dispatch `0x82100000..0x826258FC`.
- Generare stub tracciati e rate-limited (max 3 log per ordinale + riepilogo finale) per tutti i `179` import funzione (`136` `xboxkrnl` + `43` `xam`).
- **Criteri di verifica (CTest)**: build pulita senza errori e test `test_recomp_smoke` che istanzia il contesto PPC, collega `0x821A1090` e verifica il meccanismo di dispatch/stub entro 25s.

### Milestone 3 — Primo Boot CPU (CRT Init → `main()` → VFS `game:\` & Threading)
- Implementare le primitive runtime indispensabili al boot CRT & engine:
  - TLS (`KeTlsAlloc/Free/Get/Set`, `64` slot), heap & memoria fisica (`NtAllocateVirtualMemory`, `MmAllocatePhysicalMemoryEx`, `MmGetPhysicalAddress`), thread/sync (`ExCreateThread`, `NtCreateEvent`, `NtCreateSemaphore`, `KeWaitFor*`, `Rtl*CriticalSection`), query XEX (`RtlImageXexHeaderField`, `XexGetModuleSection`, `XexCheckExecutablePrivilege`), `KeTimeStampBundle` + `KeQueryPerformanceFrequency`.
  - VFS completo su `extracted/` (`ObCreateSymbolicLink`, `NtCreateFile`, `NtOpenFile`, `NtReadFile`, `NtQueryInformationFile`, `NtQueryDirectoryFile`).
  - Prime API XAM (`XamContentGetLicenseMask`, `XGetLanguage`, `XGetVideoMode`, `XamUserGetSigninState`, `XamNotifyCreateListener`/`XNotifyGetNext`) + stub sicuri `Vd*` headless.
- **Criteri di verifica (CTest)**: `test_vfs` + `test_boot_headless` (l'eseguibile supera `__mainCRTStartup`, monta `game:\`, inizializza Lua 5.1.4 / XUI / XACT3 e raggiunge l'inizializzazione grafica senza crash né deadlock entro 25s).

### Milestone 4 — Pipeline Shader (`XenosRecomp` + Validazione `.xpupdb`/`.xvupdb` → SPIR-V)
- Estrarre i `78` shader embedded da `default.pe` e unirli ai `57` `.xpu` + `17` `.xvu` di `extracted/Media/Shaders/` (`152` shader totali).
- Compilare/adattare `XenosRecomp` per generare HLSL SM 6.0 compatibile Vulkan, quindi compilare in SPIR-V con `dxc.exe -spirv` e verificare con `spirv-val.exe`.
- Confrontare automaticamente input/costanti/sampler generati per i `74` shader esterni contro i file `.xpupdb`/`.xvupdb`.
- **Criteri di verifica (CTest)**: `test_shaders_spirv` compila e valida con `spirv-val` tutti i `152` shader (`0` fallimenti).

### Milestone 5 — Backend Vulkan 1.3, Command Processor PM4 & Primo Frame Renderizzato
- Integrare finestra SDL3 + swapchain Vulkan 1.3 (`volk` / `VMA`).
- Implementare `VdInitializeRingBuffer`, `VdEnableRingBufferRPtrWriteBack`, `VdGetSystemCommandBuffer`, `VdSetGraphicsInterruptCallback` e `VdSwap`.
- Implementare l'interprete **PM4 Xenos** (registri stato raster/blend/depth, shader binding, constant buffer float/bool/loop, vertex/index stream con byte-swap, texture 2D/DXT untiled tramite layout `XGRAPHC`, eDRAM render target resolve → swapchain).
- Aggiungere flag CLI `--capture-frame <path.png> --max-frames N` per test automatici headless/offscreen o windowed.
- **Criteri di verifica (CTest)**: `test_first_frame` avvia `wakfu_recomp.exe` con timeout rigido 25s, attende almeno `N` `VdSwap`, salva il framebuffer e verifica che l'immagine renderizzata non sia vuota/monocromatica (primo logo/schermata di avvio o menu XUI).

### Milestone 6 *(Preview Post-First-Frame)* — Audio `XAudio2`/XMA2, Input Completo, Salvataggi & Cutscene
- Audio: bridge `XAudioSubmitRenderDriverFrame` → WASAPI/SDL3 + decoder XMA2 (`FFmpeg libavcodec`) per `XMACreateContext` (`WaveBank.xwb`).
- Input completo controller XInput + tastiera (`XamInput*`), salvataggi persistenti `XamContentCreateEx` in `userdata/saves/`, riproduzione cutscene `.wmv` (`XUIVIDE` / `FFmpeg`).
