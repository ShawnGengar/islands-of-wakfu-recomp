# Analisi Tecnica `default.xex` e Asset — *Islands of Wakfu*

> Documento generato automaticamente da `tools/analyze_xex.py` sui binari estratti in `extracted/`.

## 1. Identificazione Eseguibile & Header XEX2

| Proprietà | Valore |
|---|---|
| **Title ID** | `0x584109AA` (`584109AA` — XBLA) |
| **Media ID** | `0x40681201` |
| **Savegame ID** | `0x00000000` |
| **Version / Base Version** | `0.0.0.1` / `0.0.0.1` |
| **Original PE Name** | `default.exe` |
| **Timestamp COFF** | `2011-02-01 08:21:53 UTC` (`0x4D47C2A1`) |
| **Architettura PE** | `0x01F2` (Xbox 360 Xenon PowerPC Big-Endian) |
| **Image Base** | `0x82000000` |
| **Entry Point** | `0x821A1090` |
| **Dimensione Immagine PE (`default.pe`)** | `0x6C0000` (`7,077,888` byte) |
| **Dimensione File XEX (`default.xex`)** | `0x692000` (`6,889,472` byte) |
| **Cifratura / Compressione XEX2** | Retail AES-128 (`enc_type=1`) + Basic Zero-Block (`comp_type=1`, 4 blocchi) |
| **Default Stack Size** | `0x40000` (`256 KB`) |
| **TLS Info (`0x00020104`)** | `slots=64`, `raw_addr=0x00000000`, `data_sz=0x0`, `raw_sz=0x0` |
| **Funzioni in `.pdata`** | `11,241` entry (`8` byte/entry) |
| **Risorse XEX (`0x000002FF`)** | `584109AA` (`0x82690000`, `187,645` B) |

## 2. Sezioni PE (`default.pe` @ `0x82000000`)

| # | Nome | Virtual Address | RVA | Virtual Size | Raw Size | Zero-Fill / BSS | Permessi |
|---|---|---|---|---|---|---|---|
| 0 | `.rdata` | `0x82000400` | `0x000400` | `0x0DE15C` (909,660 B) | `0x0DE200` (909,824 B) | `0x000000` (0 B) | `R--` |
| 1 | `.pdata` | `0x820DE600` | `0x0DE600` | `0x015F48` (89,928 B) | `0x016000` (90,112 B) | `0x000000` (0 B) | `R--` |
| 2 | `.text` | `0x82100000` | `0x100000` | `0x5258FC` (5,396,732 B) | `0x525A00` (5,396,992 B) | `0x000000` (0 B) | `R-X` |
| 3 | `.data` | `0x82630000` | `0x630000` | `0x05B7FC` (374,780 B) | `0x031C00` (203,776 B) | `0x029BFC` (171,004 B) | `RW-` |
| 4 | `.XBMOVIE` | `0x8268B800` | `0x68B800` | `0x00000C` (12 B) | `0x000200` (512 B) | `0x000000` (0 B) | `RW-` |
| 5 | `.idata` | `0x82690000` | `0x690000` | `0x000374` (884 B) | `0x000400` (1,024 B) | `0x000000` (0 B) | `RW-` |
| 6 | `.XBLD` | `0x826A0000` | `0x6A0000` | `0x000160` (352 B) | `0x000200` (512 B) | `0x000000` (0 B) | `R--` |
| 7 | `.reloc` | `0x826A0200` | `0x6A0200` | `0x03379C` (210,844 B) | `0x033800` (210,944 B) | `0x000000` (0 B) | `R--` |

## 3. Librerie Statiche XDK (`0x000200FF`)

| Libreria | Versione | Ruolo |
|---|---|---|
| `XAPILIB` | `2.0.20353.64` | Runtime Win32/Xbox base (CRT, file, thread, input) |
| `D3D9` | `2.0.20353.64` | Direct3D 9 Xbox 360 (LTCG, emette pacchetti PM4 verso GPU Xenos) |
| `D3DX9` | `2.0.20353.64` | Utility matematiche/shader/texture D3DX9 |
| `XGRAPHC` | `2.0.20353.64` | Tiling/untiling texture, compressione DXT, helper grafici |
| `XBOXKRNL` | `2.0.20353.64` | Stub/wrapper librerie kernel statiche |
| `XAUDIO2` | `2.0.20353.64` | Motore audio software + mixer + decoder software xWMA |
| `XAPOBA` | `2.0.20353.64` | Effetti audio XAPO base |
| `XACT3` | `2.0.20353.64` | Motore audio ad alto livello (.xgs/.xsb/.xwb) |
| `X3DAUD` | `2.0.20353.64` | Audio posizionale 3D |
| `LIBCPMT` | `2.0.11886.4` | Libreria standard C++ multithread statica |
| `XMCORE` | `2.0.20353.64` | Vector/Matrix math VMX128 (DirectXMath Xbox 360) |
| `XUIRUN` | `2.0.20353.64` | Runtime UI Xbox (XUI scene/controlli) |
| `XUIRNDR` | `2.0.20353.64` | Renderer GPU per XUI |
| `XUIVIDE` | `2.0.20353.64` | Riproduzione video integrata in XUI (.wmv) |
| `XONLINE` | `2.0.20353.64` | Servizi Xbox Live (achievement, leaderboard, sessioni) |
| `XNET` | `2.0.20353.64` | Stack di rete Xbox Live |
| `XUIHTM` | `2.0.20353.64` | Rendering HTML/testo formattato in XUI |
| `XMP` | `2.0.20353.64` | Xbox Media Player (musica utente) |
| `XAUD` | `2.0.20353.64` | Helper audio legacy/XDK |
| `LINK` | `10.0.11886.68` | Linker MSVC XDK |
| `C2` | `16.0.11886.68` | Backend compiler MSVC PowerPC |
| `C1` | `16.0.11886.68` | Frontend compiler MSVC C/C++ |

## 4. Lista Completa degli Import Kernel & XAM

- **`xbdm.xex`**: **0 import** (eseguibile retail puro, non linka librerie DevKit `xbdm`).
- **`xboxkrnl.exe`**: **148 ordinali unici** (`136` funzioni + `12` variabili globali kernel).
- **`xam.xex`**: **43 ordinali unici** (tutte funzioni).
- **Totale import**: **191 simboli unici**.

### 4.1 `xboxkrnl.exe` (148 ordinali)

| Ordinale (Dec) | Hex | Simbolo | Tipo | IAT Slot VA | Thunk `.text` VA |
|---|---|---|---|---|---|
| 1 | `0x001` | `DbgBreakPoint` | `kFunction` | `0x82000670` | `0x8262586C` |
| 3 | `0x003` | `DbgPrint` | `kFunction` | `0x820005E4` | `0x8262517C` |
| 13 | `0x00D` | `ExCreateThread` | `kFunction` | `0x82000690` | `0x826258EC` |
| 16 | `0x010` | `ExGetXConfigSetting` | `kFunction` | `0x820006C4` | `0x826250AC` |
| 21 | `0x015` | `ExRegisterTitleTerminateNotification` | `kFunction` | `0x820004B0` | `0x826254BC` |
| 25 | `0x019` | `ExTerminateThread` | `kFunction` | `0x82000688` | `0x826258CC` |
| 27 | `0x01B` | `ExThreadObjectType` | `kVariable` | `0x820005A0` | - |
| 33 | `0x021` | `FscSetCacheElementCount` | `kFunction` | `0x820005E8` | `0x8262516C` |
| 40 | `0x028` | `HalReturnToFirmware` | `kFunction` | `0x82000580` | `0x826252CC` |
| 77 | `0x04D` | `KeAcquireSpinLockAtRaisedIrql` | `kFunction` | `0x8200053C` | `0x8262539C` |
| 82 | `0x052` | `KeBugCheck` | `kFunction` | `0x82000524` | `0x826253FC` |
| 83 | `0x053` | `KeBugCheckEx` | `kFunction` | `0x82000578` | `0x826252EC` |
| 89 | `0x059` | `KeDebugMonitorData` | `kVariable` | `0x82000590` | - |
| 90 | `0x05A` | `KeDelayExecutionThread` | `kFunction` | `0x8200068C` | `0x826258DC` |
| 93 | `0x05D` | `KeEnableFpuExceptions` | `kFunction` | `0x8200064C` | `0x826257EC` |
| 95 | `0x05F` | `KeEnterCriticalRegion` | `kFunction` | `0x820004D0` | `0x826254AC` |
| 102 | `0x066` | `KeGetCurrentProcessType` | `kFunction` | `0x820006D4` | `0x8262506C` |
| 107 | `0x06B` | `KeLockL2` | `kFunction` | `0x820004D4` | `0x8262554C` |
| 108 | `0x06C` | `KeUnlockL2` | `kFunction` | `0x820004D8` | `0x8262555C` |
| 111 | `0x06F` | `KeInitializeDpc` | `kFunction` | `0x820004EC` | `0x826255AC` |
| 123 | `0x07B` | `KeInsertQueueDpc` | `kFunction` | `0x820004E8` | `0x8262559C` |
| 125 | `0x07D` | `KeLeaveCriticalRegion` | `kFunction` | `0x82000500` | `0x8262547C` |
| 129 | `0x081` | `KeQueryBasePriorityThread` | `kFunction` | `0x8200059C` | `0x8262528C` |
| 131 | `0x083` | `KeQueryPerformanceFrequency` | `kFunction` | `0x820006A4` | `0x8262511C` |
| 132 | `0x084` | `KeQuerySystemTime` | `kFunction` | `0x820006CC` | `0x8262508C` |
| 137 | `0x089` | `KeReleaseSpinLockFromRaisedIrql` | `kFunction` | `0x82000540` | `0x8262538C` |
| 143 | `0x08F` | `KeResetEvent` | `kFunction` | `0x820004E0` | `0x8262557C` |
| 151 | `0x097` | `KeSetAffinityThread` | `kFunction` | `0x82000594` | `0x826252AC` |
| 153 | `0x099` | `KeSetBasePriorityThread` | `kFunction` | `0x820005A8` | `0x8262526C` |
| 154 | `0x09A` | `KeSetCurrentProcessType` | `kFunction` | `0x820004F0` | `0x826255BC` |
| 157 | `0x09D` | `KeSetEvent` | `kFunction` | `0x820004DC` | `0x8262556C` |
| 173 | `0x0AD` | `KeTimeStampBundle` | `kVariable` | `0x82000658` | - |
| 175 | `0x0AF` | `KeWaitForMultipleObjects` | `kFunction` | `0x82000600` | `0x826256BC` |
| 176 | `0x0B0` | `KeWaitForSingleObject` | `kFunction` | `0x820004E4` | `0x8262558C` |
| 177 | `0x0B1` | `KfAcquireSpinLock` | `kFunction` | `0x82000558` | `0x8262533C` |
| 180 | `0x0B4` | `KfReleaseSpinLock` | `kFunction` | `0x8200055C` | `0x8262532C` |
| 186 | `0x0BA` | `MmAllocatePhysicalMemoryEx` | `kFunction` | `0x820006B0` | `0x826250EC` |
| 189 | `0x0BD` | `MmFreePhysicalMemory` | `kFunction` | `0x820006A8` | `0x8262510C` |
| 190 | `0x0BE` | `MmGetPhysicalAddress` | `kFunction` | `0x8200052C` | `0x826253DC` |
| 194 | `0x0C2` | `MmMapIoSpace` | `kFunction` | `0x820005F4` | `0x8262568C` |
| 196 | `0x0C4` | `MmQueryAddressProtect` | `kFunction` | `0x820006B4` | `0x826250DC` |
| 197 | `0x0C5` | `MmQueryAllocationSize` | `kFunction` | `0x820006AC` | `0x826250FC` |
| 198 | `0x0C6` | `MmQueryStatistics` | `kFunction` | `0x820006BC` | `0x826250CC` |
| 204 | `0x0CC` | `NtAllocateVirtualMemory` | `kFunction` | `0x820005B4` | `0x8262523C` |
| 206 | `0x0CE` | `NtClearEvent` | `kFunction` | `0x8200069C` | `0x8262513C` |
| 207 | `0x0CF` | `NtClose` | `kFunction` | `0x82000698` | `0x8262514C` |
| 209 | `0x0D1` | `NtCreateEvent` | `kFunction` | `0x820006E0` | `0x8262503C` |
| 210 | `0x0D2` | `NtCreateFile` | `kFunction` | `0x820006D8` | `0x8262505C` |
| 213 | `0x0D5` | `NtCreateSemaphore` | `kFunction` | `0x82000660` | `0x8262582C` |
| 218 | `0x0DA` | `NtDuplicateObject` | `kFunction` | `0x820005C0` | `0x8262520C` |
| 219 | `0x0DB` | `NtFlushBuffersFile` | `kFunction` | `0x82000680` | `0x826258AC` |
| 220 | `0x0DC` | `NtFreeVirtualMemory` | `kFunction` | `0x820005B0` | `0x8262524C` |
| 223 | `0x0DF` | `NtOpenFile` | `kFunction` | `0x820006DC` | `0x8262504C` |
| 228 | `0x0E4` | `NtQueryDirectoryFile` | `kFunction` | `0x820005CC` | `0x826251DC` |
| 231 | `0x0E7` | `NtQueryFullAttributesFile` | `kFunction` | `0x820005D8` | `0x826251AC` |
| 232 | `0x0E8` | `NtQueryInformationFile` | `kFunction` | `0x820005D4` | `0x826251BC` |
| 238 | `0x0EE` | `NtQueryVirtualMemory` | `kFunction` | `0x820006C0` | `0x826250BC` |
| 239 | `0x0EF` | `NtQueryVolumeInformationFile` | `kFunction` | `0x820005D0` | `0x826251CC` |
| 240 | `0x0F0` | `NtReadFile` | `kFunction` | `0x820005C4` | `0x826251FC` |
| 241 | `0x0F1` | `NtReadFileScatter` | `kFunction` | `0x820005C8` | `0x826251EC` |
| 243 | `0x0F3` | `NtReleaseSemaphore` | `kFunction` | `0x82000664` | `0x8262583C` |
| 245 | `0x0F5` | `NtResumeThread` | `kFunction` | `0x8200065C` | `0x8262581C` |
| 246 | `0x0F6` | `NtSetEvent` | `kFunction` | `0x820006A0` | `0x8262512C` |
| 247 | `0x0F7` | `NtSetInformationFile` | `kFunction` | `0x82000694` | `0x8262515C` |
| 252 | `0x0FC` | `NtSuspendThread` | `kFunction` | `0x82000598` | `0x8262529C` |
| 253 | `0x0FD` | `NtWaitForSingleObjectEx` | `kFunction` | `0x820006EC` | `0x8262500C` |
| 254 | `0x0FE` | `NtWaitForMultipleObjectsEx` | `kFunction` | `0x82000668` | `0x8262584C` |
| 255 | `0x0FF` | `NtWriteFile` | `kFunction` | `0x820006C8` | `0x8262509C` |
| 259 | `0x103` | `ObCreateSymbolicLink` | `kFunction` | `0x820006FC` | `0x8262553C` |
| 260 | `0x104` | `ObDeleteSymbolicLink` | `kFunction` | `0x820004CC` | `0x8262552C` |
| 261 | `0x105` | `ObDereferenceObject` | `kFunction` | `0x820005AC` | `0x8262525C` |
| 272 | `0x110` | `ObReferenceObjectByHandle` | `kFunction` | `0x820005A4` | `0x8262527C` |
| 281 | `0x119` | `RtlCaptureContext` | `kFunction` | `0x82000654` | `0x8262580C` |
| 283 | `0x11B` | `RtlCompareMemoryUlong` | `kFunction` | `0x82000574` | `0x826252FC` |
| 293 | `0x125` | `RtlEnterCriticalSection` | `kFunction` | `0x820006F4` | `0x82624FEC` |
| 294 | `0x126` | `RtlFillMemoryUlong` | `kFunction` | `0x8200057C` | `0x826252DC` |
| 295 | `0x127` | `RtlFreeAnsiString` | `kFunction` | `0x82000674` | `0x8262587C` |
| 299 | `0x12B` | `RtlImageXexHeaderField` | `kFunction` | `0x82000588` | `0x826252BC` |
| 300 | `0x12C` | `RtlInitAnsiString` | `kFunction` | `0x820006E8` | `0x8262501C` |
| 301 | `0x12D` | `RtlInitUnicodeString` | `kFunction` | `0x8200067C` | `0x8262589C` |
| 302 | `0x12E` | `RtlInitializeCriticalSection` | `kFunction` | `0x820006F0` | `0x82624FFC` |
| 303 | `0x12F` | `RtlInitializeCriticalSectionAndSpinCount` | `kFunction` | `0x82000650` | `0x826257FC` |
| 304 | `0x130` | `RtlLeaveCriticalSection` | `kFunction` | `0x820006F8` | `0x82624FDC` |
| 307 | `0x133` | `RtlMultiByteToUnicodeN` | `kFunction` | `0x82000684` | `0x826258BC` |
| 309 | `0x135` | `RtlNtStatusToDosError` | `kFunction` | `0x820005DC` | `0x8262519C` |
| 310 | `0x136` | `RtlRaiseException` | `kFunction` | `0x82000570` | `0x8262530C` |
| 315 | `0x13B` | `sprintf` | `kFunction` | `0x82000544` | `0x8262537C` |
| 317 | `0x13D` | `_snwprintf` | `kFunction` | `0x82000630` | `0x8262577C` |
| 318 | `0x13E` | `swprintf` | `kFunction` | `0x8200062C` | `0x8262576C` |
| 319 | `0x13F` | `RtlTimeFieldsToTime` | `kFunction` | `0x82000568` | `0x8262531C` |
| 320 | `0x140` | `RtlTimeToTimeFields` | `kFunction` | `0x820006D0` | `0x8262507C` |
| 321 | `0x141` | `RtlTryEnterCriticalSection` | `kFunction` | `0x820005EC` | `0x8262566C` |
| 322 | `0x142` | `RtlUnicodeStringToAnsiString` | `kFunction` | `0x82000678` | `0x8262588C` |
| 323 | `0x143` | `RtlUnicodeToMultiByteN` | `kFunction` | `0x8200066C` | `0x8262585C` |
| 327 | `0x147` | `RtlUnwind` | `kFunction` | `0x82000648` | `0x826257DC` |
| 333 | `0x14D` | `_vsnprintf` | `kFunction` | `0x82000518` | `0x8262542C` |
| 335 | `0x14F` | `_vscwprintf` | `kFunction` | `0x82000628` | `0x8262575C` |
| 337 | `0x151` | `vswprintf` | `kFunction` | `0x82000624` | `0x8262574C` |
| 338 | `0x152` | `KeTlsAlloc` | `kFunction` | `0x82000618` | `0x8262571C` |
| 339 | `0x153` | `KeTlsFree` | `kFunction` | `0x82000614` | `0x8262570C` |
| 340 | `0x154` | `KeTlsGetValue` | `kFunction` | `0x82000620` | `0x8262573C` |
| 341 | `0x155` | `KeTlsSetValue` | `kFunction` | `0x8200061C` | `0x8262572C` |
| 342 | `0x156` | `XboxHardwareInfo` | `kVariable` | `0x8200056C` | - |
| 344 | `0x158` | `XboxKrnlVersion` | `kVariable` | `0x820006B8` | - |
| 358 | `0x166` | `XeCryptBnQwBeSigVerify` | `kFunction` | `0x82000634` | `0x8262578C` |
| 398 | `0x18E` | `XeCryptRotSumSha` | `kFunction` | `0x8200063C` | `0x826257AC` |
| 402 | `0x192` | `XeCryptSha` | `kFunction` | `0x82000640` | `0x826257BC` |
| 403 | `0x193` | `XexExecutableModuleHandle` | `kVariable` | `0x82000584` | - |
| 404 | `0x194` | `XexCheckExecutablePrivilege` | `kFunction` | `0x820006E4` | `0x8262502C` |
| 405 | `0x195` | `XexGetModuleHandle` | `kFunction` | `0x82000644` | `0x826257CC` |
| 406 | `0x196` | `XexGetModuleSection` | `kFunction` | `0x820005B8` | `0x8262522C` |
| 407 | `0x197` | `XexGetProcedureAddress` | `kFunction` | `0x820005BC` | `0x8262521C` |
| 421 | `0x1A5` | `__C_specific_handler` | `kFunction` | `0x820005E0` | `0x8262518C` |
| 430 | `0x1AE` | `ExLoadedCommandLine` | `kVariable` | `0x8200058C` | - |
| 433 | `0x1B1` | `VdCallGraphicsNotificationRoutines` | `kFunction` | `0x8200050C` | `0x8262545C` |
| 436 | `0x1B4` | `VdEnableDisableClockGating` | `kFunction` | `0x8200051C` | `0x8262541C` |
| 438 | `0x1B6` | `VdEnableRingBufferRPtrWriteBack` | `kFunction` | `0x82000534` | `0x826253BC` |
| 441 | `0x1B9` | `VdGetCurrentDisplayGamma` | `kFunction` | `0x82000520` | `0x8262540C` |
| 442 | `0x1BA` | `VdGetCurrentDisplayInformation` | `kFunction` | `0x820004B8` | `0x826254DC` |
| 445 | `0x1BD` | `VdGetSystemCommandBuffer` | `kFunction` | `0x8200054C` | `0x8262536C` |
| 446 | `0x1BE` | `VdGlobalDevice` | `kVariable` | `0x82000564` | - |
| 447 | `0x1BF` | `VdGlobalXamDevice` | `kVariable` | `0x82000560` | - |
| 448 | `0x1C0` | `VdGpuClockInMHz` | `kVariable` | `0x82000508` | - |
| 449 | `0x1C1` | `VdHSIOCalibrationLock` | `kVariable` | `0x820004F4` | - |
| 450 | `0x1C2` | `VdInitializeEngines` | `kFunction` | `0x820004C4` | `0x8262550C` |
| 451 | `0x1C3` | `VdInitializeRingBuffer` | `kFunction` | `0x82000530` | `0x826253CC` |
| 453 | `0x1C5` | `VdInitializeScalerCommandBuffer` | `kFunction` | `0x82000504` | `0x8262546C` |
| 454 | `0x1C6` | `VdIsHSIOTrainingSucceeded` | `kFunction` | `0x820004C8` | `0x8262551C` |
| 455 | `0x1C7` | `VdPersistDisplay` | `kFunction` | `0x82000554` | `0x8262534C` |
| 457 | `0x1C9` | `VdQueryVideoFlags` | `kFunction` | `0x82000510` | `0x8262544C` |
| 458 | `0x1CA` | `VdQueryVideoMode` | `kFunction` | `0x82000514` | `0x8262543C` |
| 467 | `0x1D3` | `VdSetDisplayMode` | `kFunction` | `0x820004BC` | `0x826254EC` |
| 469 | `0x1D5` | `VdSetGraphicsInterruptCallback` | `kFunction` | `0x820004C0` | `0x826254FC` |
| 473 | `0x1D9` | `VdSetSystemCommandBufferGpuIdentifierAddress` | `kFunction` | `0x82000528` | `0x826253EC` |
| 476 | `0x1DC` | `VdShutdownEngines` | `kFunction` | `0x820004B4` | `0x826254CC` |
| 479 | `0x1DF` | `KiApcNormalRoutineNop` | `kFunction` | `0x82000538` | `0x826253AC` |
| 499 | `0x1F3` | `XAudioRegisterRenderDriverClient` | `kFunction` | `0x8200060C` | `0x826256EC` |
| 500 | `0x1F4` | `XAudioUnregisterRenderDriverClient` | `kFunction` | `0x82000608` | `0x826256DC` |
| 501 | `0x1F5` | `XAudioSubmitRenderDriverFrame` | `kFunction` | `0x82000604` | `0x826256CC` |
| 504 | `0x1F8` | `XAudioGetVoiceCategoryVolume` | `kFunction` | `0x820005F0` | `0x8262567C` |
| 511 | `0x1FF` | `XAudioGetSpeakerConfig` | `kFunction` | `0x82000610` | `0x826256FC` |
| 548 | `0x224` | `XMACreateContext` | `kFunction` | `0x820005F8` | `0x8262569C` |
| 550 | `0x226` | `XMAReleaseContext` | `kFunction` | `0x820005FC` | `0x826256AC` |
| 580 | `0x244` | `XeKeysGetKey` | `kFunction` | `0x82000638` | `0x8262579C` |
| 603 | `0x25B` | `VdSwap` | `kFunction` | `0x82000550` | `0x8262535C` |
| 614 | `0x266` | `KeCertMonitorData` | `kVariable` | `0x82000548` | - |
| 617 | `0x269` | `VdRetrainEDRAM` | `kFunction` | `0x820004FC` | `0x8262548C` |
| 618 | `0x26A` | `VdRetrainEDRAMWorker` | `kFunction` | `0x820004F8` | `0x8262549C` |

### 4.2 `xam.xex` (43 ordinali)

| Ordinale (Dec) | Hex | Simbolo | Tipo | IAT Slot VA | Thunk `.text` VA |
|---|---|---|---|---|---|
| 1 | `0x001` | `NetDll_WSAStartup` | `kFunction` | `0x82000488` | `0x8262564C` |
| 400 | `0x190` | `XamInputGetCapabilities` | `kFunction` | `0x82000444` | `0x82624EDC` |
| 401 | `0x191` | `XamInputGetState` | `kFunction` | `0x82000448` | `0x82624EEC` |
| 402 | `0x192` | `XamInputSetState` | `kFunction` | `0x8200044C` | `0x82624EFC` |
| 408 | `0x198` | `XamInputGetKeystrokeEx` | `kFunction` | `0x82000450` | `0x82624F0C` |
| 420 | `0x1A4` | `XamLoaderLaunchTitle` | `kFunction` | `0x82000468` | `0x82624F6C` |
| 425 | `0x1A9` | `XamLoaderTerminateTitle` | `kFunction` | `0x8200047C` | `0x82624FBC` |
| 490 | `0x1EA` | `XamAlloc` | `kFunction` | `0x8200049C` | `0x826255FC` |
| 492 | `0x1EC` | `XamFree` | `kFunction` | `0x820004A4` | `0x826255DC` |
| 500 | `0x1F4` | `XMsgInProcessCall` | `kFunction` | `0x820004A0` | `0x826255EC` |
| 503 | `0x1F7` | `XMsgStartIORequest` | `kFunction` | `0x82000410` | `0x82624E0C` |
| 504 | `0x1F8` | `XMsgCancelIORequest` | `kFunction` | `0x82000428` | `0x82624E6C` |
| 508 | `0x1FC` | `XMsgStartIORequestEx` | `kFunction` | `0x82000484` | `0x8262565C` |
| 522 | `0x20A` | `XamUserGetXUID` | `kFunction` | `0x82000424` | `0x82624E5C` |
| 528 | `0x210` | `XamUserGetSigninState` | `kFunction` | `0x82000414` | `0x82624E1C` |
| 537 | `0x219` | `XamUserReadProfileSettings` | `kFunction` | `0x82000498` | `0x8262560C` |
| 538 | `0x21A` | `XamUserWriteProfileSettings` | `kFunction` | `0x82000494` | `0x8262561C` |
| 551 | `0x227` | `XamUserGetSigninInfo` | `kFunction` | `0x8200040C` | `0x82624DFC` |
| 592 | `0x250` | `XamEnumerate` | `kFunction` | `0x8200042C` | `0x82624E7C` |
| 601 | `0x259` | `XamContentCreateEx` | `kFunction` | `0x82000430` | `0x82624E8C` |
| 602 | `0x25A` | `XamContentClose` | `kFunction` | `0x82000434` | `0x82624E9C` |
| 606 | `0x25E` | `XamContentGetDeviceData` | `kFunction` | `0x82000440` | `0x82624ECC` |
| 613 | `0x265` | `XamContentGetDeviceState` | `kFunction` | `0x8200043C` | `0x82624EBC` |
| 614 | `0x266` | `XamContentGetLicenseMask` | `kFunction` | `0x82000438` | `0x82624EAC` |
| 640 | `0x280` | `XamGetExecutionId` | `kFunction` | `0x82000480` | `0x82624FCC` |
| 642 | `0x282` | `XamGetSystemVersion` | `kFunction` | `0x82000418` | `0x82624E2C` |
| 650 | `0x28A` | `XamNotifyCreateListener` | `kFunction` | `0x8200046C` | `0x82624F7C` |
| 651 | `0x28B` | `XNotifyGetNext` | `kFunction` | `0x82000404` | `0x82624DDC` |
| 652 | `0x28C` | `XNotifyPositionUI` | `kFunction` | `0x82000408` | `0x82624DEC` |
| 700 | `0x2BC` | `XamShowSigninUI` | `kFunction` | `0x82000454` | `0x82624F1C` |
| 709 | `0x2C5` | `XamShowAchievementsUI` | `kFunction` | `0x8200045C` | `0x82624F3C` |
| 711 | `0x2C7` | `XamShowMarketplaceUI` | `kFunction` | `0x82000460` | `0x82624F4C` |
| 715 | `0x2CB` | `XamShowDeviceSelectorUI` | `kFunction` | `0x82000464` | `0x82624F5C` |
| 725 | `0x2D5` | `XamShowGamerCardUIForXUID` | `kFunction` | `0x82000458` | `0x82624F2C` |
| 732 | `0x2DC` | `XamShowMessageBoxUIEx` | `kFunction` | `0x82000470` | `0x82624F8C` |
| 752 | `0x2F0` | `XamWriteGamerTile` | `kFunction` | `0x82000420` | `0x82624E4C` |
| 759 | `0x2F7` | `XamUserCreateStatsEnumerator` | `kFunction` | `0x8200041C` | `0x82624E3C` |
| 790 | `0x316` | `XamSessionCreateHandle` | `kFunction` | `0x8200048C` | `0x8262563C` |
| 791 | `0x317` | `XamSessionRefObjByHandle` | `kFunction` | `0x82000490` | `0x8262562C` |
| 971 | `0x3CB` | `XGetAVPack` | `kFunction` | `0x82000478` | `0x82624FAC` |
| 972 | `0x3CC` | `XGetGameRegion` | `kFunction` | `0x82000400` | `0x82624DCC` |
| 973 | `0x3CD` | `XGetLanguage` | `kFunction` | `0x82000474` | `0x82624F9C` |
| 977 | `0x3D1` | `XGetVideoMode` | `kFunction` | `0x820004A8` | `0x826255CC` |

## 5. Indizi su Engine, Formati Archivi, UI, Shader e Audio

### 5.1 Engine, Memoria & Scripting
- **Engine proprietario Ankama Play (C++ XDK `20353` + LTCG)**: path di build originale rilevato nelle PDB shader `E:\Builds\Build 32995 2011-02-01\SRC\...`.
- **Scripting Lua**: `Lua 5.1`, `Lua 5.1.4 Copyright (C) 1994-2008 Lua.org, PUC-`; `602` file `.lua` in chiaro in `extracted/Media/Scripts/` (`1,005,553` byte).
- **Layout IAT/XDBF in memoria**: la tabella IAT (`type 0`) risiede in `.rdata` (`0x82000400..0x820006FC`), i thunk (`type 1`) in coda a `.text` (`0x82624DCC..0x826258EC`), mentre la risorsa `584109AA` (`XDBF` achievement/stringhe/icone, `187,645` byte) occupa `0x82690000..0x826BDCFD`.
- **Shader Xenos embedded in `default.pe`**: rilevati **78** container microcode shader direttamente in `.rdata` (`11` pixel `0x102A1100` + `67` vertex `0x102A1101`), utilizzati internamente da D3D9 / `XUIRNDR` in aggiunta ai `57` `.xpu` e `17` `.xvu` su disco.

### 5.2 Formati Archivi e Asset su Disco (`4,677` file, `843,001,154` byte)
- I file proprietari di mappe, animazioni e modelli usano intestazioni custom seguite da stream **`zlib` standard (`0x78 0xDA`)**:
  - `.ap3d` (`3DC!`, 494 file, 8.33 MB): modelli/mesh/risorse 3D (`game:\Media\AP3D\%d.ap3d`).
  - `.apm` (`APC\x04`, 143 file, 123.09 MB): pacchetti risorse/animazioni/mappe.
  - `.apb` (`ABC\x10`, 107 file, 7.97 MB): banchi animazione/sprite.
  - `.dat` (`DAT`, 15 file, 65.00 MB), `.sub` (`SUB `, 95 file, 50.14 MB), `.bis` (`BIS\x1b`, 15 file, 0.89 MB): dati mappa, layer e sottomappe.
  - `.png` (2.813 file, 80.02 MB) e `.dds` (149 file, 26.41 MB): texture in formato standard.
- **UI Xbox (`XUI` / `XUIZ`)**: `Media/XUI/IslandsOfWakfu.xzp` (`271,794,584` byte, magic `XUIZ`, v`1`, `588/588` entry) + `42` file di localizzazione `.xus` in 6 lingue (`de-de`, `en-en`, `es-es`, `fr-fr`, `it-it`, `ja-jp`). Contenuto XZP: `.png: 545, .xur: 26, .wmv: 15, .ttf: 1, (no ext): 1`.
- **Shader (`Media/Shaders/`)**: `57` pixel shader `.xpu` + `17` vertex shader `.xvu` accompagnati da **74 shader PDB** (`.xpupdb`/`.xvupdb`) contenenti il **sorgente HLSL originale in chiaro** e la mappa registri!
- **Audio (`XACT3` + `XAudio2`)**: `IOW_MetaLoops.xgs`, `SoundBank.xsb`, `SoundBankFx.xsb` e `16` WaveBank (`.xwb`, `75.85 MB` totali):
  - `WaveBank.xwb` (20 tracce musica, 44.1 kHz stereo, `12.11 MB`): codifica **XMA** (`XMACreateContext` / `XMAReleaseContext` nel kernel).
  - `WaveBankFx.xwb` (1.610 SFX, 44.1 kHz mono, `29.85 MB`) e `1.xwb..14.xwb` (601 clip, 44.1 kHz stereo): codifica **xWMA** (decodifica software PPC via `XAUDIO2` statico → output PCM mixato inviato a `XAudioSubmitRenderDriverFrame`).
- **Video (`Media/Videos/`)**: `6` filmati `.wmv` (`Chapter1..5.wmv` + `End.wmv`, `122.46 MB`), riprodotti tramite `XUIVIDE` (ulteriori `.wmv` di UI/tutorial sono impacchettati dentro `IslandsOfWakfu.xzp`).
