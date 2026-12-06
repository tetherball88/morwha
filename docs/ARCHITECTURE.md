# M.O.R.W.H.A — System Architecture Overview

High-level architecture of **M.O.R.W.H.A — Mortals On-Demand: Runtime World-Spawning, Heads & Appearance**.

For third-party C++, Papyrus, and JSON/JSLOT integration details, see [MODDER_API_REFERENCE.md](MODDER_API_REFERENCE.md). For in-game console commands, see [CONSOLE_COMMANDS.md](CONSOLE_COMMANDS.md). For chimera mod setup and `MORWHA.ini` configuration, see [CHIMERA_REQUIREMENTS.md](CHIMERA_REQUIREMENTS.md).

---

## 1. Layered Module Architecture

M.O.R.W.H.A is structured as a strict directed acyclic graph (DAG) in `SKSE_Source/`:

1. **`morwha_foundation` (`STATIC`, engine-free)**:
   - Core strong identifiers (`FormRawId`, `Seed64`), value types (`Sex`, `DonorMode`, `TopologyPool`, `AgeBracket`, `FaceMorphVector`, `RgbColor`), and sink-agnostic logging.
2. **`morwha_state` (`STATIC`, engine-free)**:
   - Crash-safe atomic `DynamicNPCRegistry.json` serialization & validation (`DynamicNpcRegistry`), targeted partial-reroll part bitmask & pure spec transplant rules (`RerollPartMask`), JSON spawn/update request parsing (`MortalRequestJson`), cross-save `'MRWH'` `.skse` co-save binary codec & garbage collector (`CoSaveCodec`, `RegistryGarbageCollector`), persistent content-fingerprinted eye-iris disk cache (`EyeIrisCache`), `MORWHA.ini` parser (`MorwhaIniConfig`), declarative `ChimeraAccessories` / `FaceAnchors` `.jslot` manifest loaders, and PKZIP / 24-bit `.bmp` diagnostic archive packaging (`DiagnosticZipWriter`).
3. **`morwha_core` (Dual-Mode Opaque `MORWHA-Core` SDK)**:
   - Opaque black-box synthesis, asset-decoding (`.tri` / `.nif` / `.dds`), `.mrst` hybrid-skin generation, age/voice-pool, and chimera library exposed solely through `morwha/core/MorwhaCore.h` (`MORWHA::Core`). Built from sibling `MORWHA-Core` when present locally or linked from the prebuilt `morwha_core.lib` under `SKSE_Source/external/morwha_core/`.
4. **`morwha_engine` (`OBJECT`, CommonLibVR)**:
   - `DpfClient` (`DPF.esp` persistent `TESNPC` slot management), `SkeeOverlayClient` (RaceMenu `IOverrideInterface` head-node cleanup & inspection), `ChildRaceCatalog` (mortal child race indexing across `kChild` & Playable-Child overhauls, reverse child-to-adult race mapping, runtime `Flag::kChild` + `TNG_Ignored` enforcement, `.tri` regime, and in-place loose VFS `"TailBone01"`–`"TailBone05"` skeleton splicing verified resident via `BSModelDB::Demand` with zero-restart RAM `NiNode` prototype patching), `HeadPartPoolIndexer` (topology-matched `Vanilla` / `High Poly Head` & child headpart indexing plus per-`(race, sex)` child-native `NAM9`/`NAMA` anchor harvesting for `.tri`-detected `VanillaMorphable` child rigs), `AgeProfileResolver` (`AgeBracket` complexion & sex-checked `Skyrim.esm` adult/child voice resolution), `VfsAssetReader` & `BackgroundPrewarmService` (single-stream DDS mip decoding and background prewarming of eye-iris samples, complexions, and `.tri` morph bases), `DonorPhenotypeExtractor` (live `Actor`, static `TESNPC`, and child-safe juvenile phenotype extraction), `HybridSkinService` & `HybridChildSkinSupport` (`.mrst` adult MSN & child tangent/MSN hybrid skin generation & caching), `MortalHeritageKeywordService` (ESP-less runtime `MORWHA_*` heritage & lore `BGSKeyword` registration/attachment), `GeneticSpecBuilder`, `ChimeraSpecBuilder`, & `AdultMaturationBuilder` (young child + optional parents $\rightarrow$ adult visual extrapolation), `TesNpcHydrator` (in-memory `TESNPC` & live `Actor` hydration, including `TNG_Excluded` / `TNG_Ungentified` & `Slot 52` child-safety guards), `MortalSpawner`, `PartialRerollApplier` (targeted in-place headpart, makeup, chimera accessory, ear-morph seed, and clearance-checked face-cluster rerolling), `Mortal3dSyncService` (async 3D shader/tint/juvenile-horn-scale application), `DiagnosticBundleBuilder` (`mspawn diag` self-contained `.zip` debug bundles), and `SkseSerializationCallbacks` (`'MRWH'` co-save hooks).
5. **`morwha_app` (`OBJECT`)**:
   - `SynthesisCoordinator`, `AsyncSpawnCoordinator`, `MortalOverridesApplier`, and `SynthesisRegistryMaintenance` — orchestrating `kDataLoaded` readiness, synchronous & non-blocking async `SpawnMortal` / `UpdateMortal` / `RerollMortal` / `GrowUpMortal`, archetype/AI/RPG overrides, commit-on-save staging, and cross-save garbage collection.
6. **`morwha_bridge_papyrus` & `morwha_bridge_c_api` (`OBJECT`)**:
   - Native `MORWHA.psc` bindings (`PapyrusInterface`), `morwha_spawn` (`mspawn`) and `morwha_kid` (`mkid`) console interfaces (`ConsoleCommands`, `ConsoleKidCommands`, `ConsoleGrowCommand`), and the zero-link `MORWHA_PublicAPI.h` v1 C ABI.

---

## 2. Persistence & Save Lifecycle

1. **Boot Garbage Collection & Slot Hydration (`kDataLoaded`)**:
   - Loads `Data/SKSE/Plugins/MORWHA/MORWHA.ini` (creating defaults if absent), indexes headparts and declarative chimera/anchor catalogs, loads `DynamicNPCRegistry.json` (falling back to `.bak` if interrupted), prunes uncommitted/orphaned `DPF.esp` slots across active `.ess`-paired `.skse` saves (`RegistryGarbageCollector`), and hydrates surviving `RE::TESNPC` records in memory before save loading begins.
2. **Commit-on-Save Staging & Session Revert**:
   - Mid-session spawns write `committed = false` to `DynamicNPCRegistry.json` as a write-ahead record for `DPF_Cache.bin`.
   - Saving the game (`SaveCallback`) writes active `SpawnedMortalLink` entries to the `'MRWH'` co-save and promotes referenced `slotKey`s (plus transitive `donorASlotKey` / `donorBSlotKey` ancestors) to `committed = true`.
   - Reloading or exiting without saving (`OnSessionRevert`) releases uncommitted `DPF.esp` slots via `DPF::ReleaseByOwnerKey` and prunes them from `DynamicNPCRegistry.json`.
3. **Async 3D Sync (`Mortal3dSyncService`)**:
   - Applies per-NPC hair/skin/chimera shader tints and idempotent mixed-heritage pinna ear-morph deltas (`"FOD"` `BSFaceGenBaseMorphExtraData` + `BSDynamicTriShape`) cleanly once `Is3DLoaded()` and `GetFaceNodeSkinned()` finish streaming on unpaused frames, without burning `BGSColorForm` FormID slots or triggering redundant neck-seam resets.
