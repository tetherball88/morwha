# Engineering Post-Mortem: Per-Actor Visual Reskin Removal & CTD Stability Audit

Permanent architectural post-mortem and runtime stability audit record explaining **why zero-DPF per-`Actor` visual reskinning (`NpcVisualReskinService`, `NpcReskinCoordinator`, `VisualOverhaulDetector`, `'RSKN'`) was excised from M.O.R.W.H.A**, every crash class it introduced or exposed, and the permanent runtime invariants enforced across core M.O.R.W.H.A.

---

## 1. Why Zero-DPF Per-`Actor` Full Reskinning Is Fundamentally Unsound in Skyrim SE / AE / VR

### 1.1 The Engine Bottleneck: Non-Virtual `[actor + 0x40]` (`TESObjectREFR::data.objectReference`)
Skyrim has **no per-`Actor` visual appearance layer**. Every FaceGen, headpart, morph, tint, and skin field (`headParts`, `numHeadParts`, `faceData`, `tintLayers`, `headRelatedData`, `bodyTintColor`, `skin`, `weight`, `faceNPC`) resides on the **base `RE::TESNPC` record**, not on `RE::Actor` / `RE::Character`.

Crucially, `Actor::GetActorBase()` (`TESObjectREFR::GetBaseObject()`) is **not a virtual function** — it is an inlined raw memory load (`mov rax, [actor + 0x40]`) compiled into thousands of call sites across `SkyrimSE.exe` and every SKSE64 plugin. Consequently, any attempt to alter full FaceGen headparts/topologies on an existing non-DPF `Actor` is forced into one of three approaches, **each of which violates a hard engine invariant**:

1. **Reassigning `actor->data.objectReference` (`SetObjectReference`) to a dynamic `DPF.esp` `TESNPC`**:
   - Breaks `GetIsID` conditions across quests, dialogue topics, AI packages, and scripts, and fails `.ess` savegame reference-to-base validation on reload.
2. **Permanently mutating a static `TESNPC` in-place (zero hooks)**:
   - For static NPCs (e.g., `0x00013478` Lydia), Skyrim's FaceGen loader prioritizes pre-baked `Meshes\Actors\Character\FaceGenData\FaceGeom\<plugin>\<formId>.nif` files from BSAs/loose VFS on cell reload over modified in-memory `headParts`, producing the classic Skyrim **dark-face / mismatched-topology bug**.
   - Calling `TESNPC::ChangeHeadPart` sets `ChangeFlags::kFace`, causing Skyrim's save writer to serialize transient `0xFFxxxxxx` runtime FormIDs directly into the player's `.ess` savegame changeforms.
   - Mutates every sibling `Actor` sharing a non-unique template `TESNPC`.
3. **Temporarily swapping `TESNPC` fields inside vtable hooks (what `NpcVisualReskinService` attempted)**:
   - Required hooking **12 global vtables** (`Character::RemoveItem`, `AddWornItem`, `Load3D`, `ResetInventory`, `UnequipItem`, `Update`, `UpdateNoAI`, `OnItemEquipped`, `WornArmorChanged`, `TESNPC::Clone3D`, `BSFaceGenNiNode::FixSkinInstances`, and `QueuedHead::DoWork`) and mutating shared `RE::TESNPC` memory across worker threads (`BSJobs::JobThread`, `IOManager`, `BackgroundCloneThread`).
   - **Irreducible Cross-Plugin Data Race**: Even with internal mutexes inside `MORWHA.dll`, third-party SKSE plugins (`skee64` / RaceMenu, `TheNewGentleman`, `hdtSMP64`, `OBody`, `SkyPatcher`, `PO3 Tweaks`) read `[actor + 0x40]` (`npc->headParts`, `npc->skin`, `npc->tintLayers`) on worker threads **without knowing MORWHA's mutex exists**. Swapping transient `0xFF` pointers in and out of shared static `TESNPC` structs mid-frame creates an unfixable cross-plugin data-race surface across heavily modded load orders.

*(This exact `[actor + 0x40]` + pre-baked `FaceGeom` `.nif` architecture is why tools like **SynthEBD** and **EasyNPC** generate static ESP records and pre-baked `FaceGeom` `.nif` files offline before Skyrim launches rather than swapping `BGSHeadPart`s at runtime.)*

### 1.2 Contrast With Core M.O.R.W.H.A (`DPF.esp` Dedicated `TESNPC` Ownership)
Core M.O.R.W.H.A spawns and `GrowUpMortal` upgrades allocate a **dedicated, persistent `RE::TESNPC` in `DPF.esp`** per mortal (`kUnique`, `faceNPC = nullptr`, `kRespawn` cleared, zero pre-baked BSA `FaceGeom` `.nif` conflicts), hydrated once on Skyrim's main thread with **zero engine vtable hooks**. After hydration, Skyrim's multi-threaded engine and all third-party SKSE plugins read an immutable `TESNPC` naturally.

---

## 2. Production CTDs Hit During `NpcVisualReskinService` Testing

Before the full audit, the vtable-hook reskin implementation caused four distinct production CTD classes during in-game testing:

1. **64-Bit Pointer Truncation in `Character::AddWornItem` & `Character::UnequipItem` Vtable Thunks**:
   - Narrow 32-bit/bool C++ parameter declarations in manual vtable hook signatures truncated 64-bit `RE::ExtraDataList*` pointers in register/stack pass-through slots when chaining to `TheNewGentleman` / vanilla `BipedAnim` handlers.
2. **Hidden x64 `sret` Return-Buffer Clobbering in `Character::RemoveItem` (`0x56`)**:
   - `TESObjectREFR::RemoveItem` returns `RE::ObjectRefHandle` (a non-trivial C++ type in MSVC x64 ABI), passing a hidden return-buffer pointer in `RDX` that **must** be echoed back in `RAX`, shifting all explicit parameters right by one register/stack slot (`[RSP+0x38]` for `a_rotate`). A naive signature corrupted the caller's stack/return pointer.
3. **Skyrim VR `QueuedHead` Base-Class Offset Shift**:
   - `QueuedHead : QueuedFile : IOTask : BSTask` stores `targetRefHandle` and `builtFaceNode` immediately after `IOTask`. Because `sizeof(RE::IOTask)` is `0x38` on SE/AE and `0x40` on VR, hardcoding `+0x38` read garbage on VR.
4. **Transient `0xFFxxxxxx` RAM `RE::TESNPC*` Donor Use-After-Free Across `Revert` / `LoadGame`**:
   - Retaining or dereferencing pooled `0xFFxxxxxx` `RE::TESNPC*` pointers across `BGSSaveLoadManager` save loads caused immediate UAF CTDs because Skyrim destroys mid-session dynamic `0xFFxxxxxx` forms during session revert/load.

---

## 3. Full CTD & Runtime Stability Audit Findings (`63c1e45..HEAD`)

A systematic sweep across all 6 stability categories (ABI/vtables, thread safety/lock ordering, lifetimes/refcounting, null/bounds/cycles, save/revert lifecycle, and Papyrus/C-API boundaries) identified **15 concrete bug classes** (`P0-1`..`P0-4`, `P1-1`..`P1-8`, `P2-1`..`P2-3`):

### 3.1 Bugs Eliminated by Removing the Per-`Actor` Reskin Subsystem

- **`P0-1` — Off-Main-Thread DX11 Shader & `BSRenderPass` Pool Corruption in `Hook_CharacterUpdate` / `UpdateNoAI`**:
  - `Character::Update` runs concurrently on `BSJobs::JobThread` worker threads (verified in CrashLogger stack traces). Calling `ApplyIsolatedActorBodyTint` (`BSLightingShaderProperty::Clone`, `SetMaterial`, `DoClearRenderPasses`, `SetupGeometry`) inline on `BSJobs` workers raced on shared `BSModelDB` prototype shader refcounts, shadow-light lists, and the global non-atomic `BSRenderPass` pool allocator.
- **`P0-4` — Same-Thread `std::recursive_mutex` Re-Entrancy UAF & 3-Deep `(B1 -> B2 -> B1)` Scope Corruption**:
  - Re-entrant `ApplyReskinRecord` on the same thread acquired `std::recursive_mutex` without blocking and executed `RE::free(donor->headParts)` and `RE::free(oldLayer)` while `baseNpc->headParts` and the outer `ScopedNpcReskinBuildGuard` still pointed to the freed buffers.
  - Because `tl_activeScope` was a single scalar struct rather than a per-thread stack, nested cross-base hooks `(Actor1/Base1) -> (Actor2/Base2) -> (Actor3/Base1)` failed to suspend the outer `Base1` guard, leaking `donor1`'s transient `0xFF` pointers into `Base1` and sibling `savedFields_`.
- **`P1-1` — AB-BA Cross-Stripe Deadlock Across 64-Way `baseNpcMutexes_`**:
  - Holding `stripe(Base1)` across high-level engine virtuals (`Character::Update` AI/combat ticks, `RemoveItem` with `a_moveToRef = Actor2`, `OnItemEquipped` firing `TESEquipEvent` listeners) allowed Thread 1 (`stripe(B1) -> stripe(B2)`) and Thread 2 (`stripe(B2) -> stripe(B1)`) to deadlock at the `BSJobs` frame barrier.
- **`P1-2` — Unsynchronized `TESNPC` Torn Reads Racing Against Background Field Swaps**:
  - Main-thread readers (`VisualOverhaulDetector`, `DonorPhenotypeExtractor`, `PopulateReskinWarmupManifest`, `GeneticSpecBuilder`, `LiveActorMeshExtractor`) read `baseNpc->headParts` and `baseNpc->numHeadParts` without locking `baseNpcMutexes_`, risking out-of-bounds heap reads when `vanillaHeadParts` (`count=5`) tore against swapped `donor->numHeadParts` (`count=8`), as well as false-positive overhaul skips on sibling actors.
- **`P1-3` — `Actor::SwitchRace` Silently Skipped Inside `ScopedNpcReskinBuildGuard` & Mid-Hook External `skin` Writes Clobbered**:
  - `Actor::GetRace()` returns `Actor::race ? Actor::race : GetActorBase()->race`. Because `ScopedNpcReskinBuildGuard` overwrote `baseNpc->race = targetRace` before `ScheduleScoped3dRefresh` checked `actorPtr->GetRace() != targetRace`, actors with `Actor::race == nullptr` evaluated `targetRace != targetRace` (`false`), skipped `SwitchRace`, and reverted to the old race on guard exit. Additionally, `RestoreOriginalFields()` unconditionally overwrote all 13 `TESNPC` fields, rolling back mid-hook `TheNewGentleman` (`TNG_Skin_*`) assignments.
- **`P1-4` — Premature `StampFaceNodeBuildId` on Async `DoReset3D` (`hadPending3dReset`)**:
  - Testing `(hadPending3dReset || faceNode != prevFace)` in `Hook_CharacterUpdate` stamped the **old, pre-reskin `BSFaceGenNiNode`** whenever `Character::Update` queued an async `QueuedHead` task (`faceNode == prevFace`), causing `Mortal3dSyncService` to apply new-topology morph deltas onto the stale head mesh.
- **`P1-7` — Non-Latent `ClearNpcReskin` / `MORWHA_ReskinNpc` Deferring `SetScale` & `SwitchRace` via `AddTask`**:
  - Violated the Open Papyrus / SKSE64 non-latent contract where subsequent script calls (`akActor.GetRace()`, `akActor.GetScale()`) execute ~5 µs later before `SKSE::TaskInterface::AddTask` drains.
- **`P2-1` & `P2-2` — `ClearReskinByFormId(uniqueBaseNpcId)` Orphaned World State & Missing Post-Load Scale/Race Reconciliation**:
  - Clearing by unique `TESNPC` FormID erased the map entry without resetting the live world `Actor`'s 3D, race, or `refScale`, and `ReconcileAndQueueOnPostLoad` did not reconcile `SetScale` or `SwitchRace` for actors reskinned while unloaded or saved before `AddTask` drained.

---

### 3.2 Core M.O.R.W.H.A Bugs Uncovered by the Audit & Permanently Fixed

Even with the reskin subsystem removed, the audit uncovered **6 stability hazards in core M.O.R.W.H.A** that have now been permanently fixed:

1. **`P0-2` — Dangling Dynamic `0xFFxxxxxx` `TESForm*` Caches Across `Revert` / `LoadGame` (`TesNpcHydrator`, `ChimeraAccessoryCatalog`, `HybridSkinService`)**:
   - **Cause**: Mid-session `RE::IFormFactory::Create<T>()` clones (`TESObjectARMO`, `TESObjectARMA`, `BGSHeadPart`, `BGSTextureSet`, `BGSListForm`) were cached as unvalidated raw pointers and never cleared on `RevertCallback`. After loading a savegame, Skyrim destroys transient `0xFFxxxxxx` forms, turning cached raw pointers into UAF bombs on subsequent spawns or hydrations.
   - **Fix**: All runtime dynamic form caches across `TesNpcHydrator`, `ChimeraAccessoryCatalog`, and `HybridSkinService` now store/validate forms by `RE::FormID` via `RE::TESForm::LookupByID<T>(id)` && `!IsDeleted()`, lazily recreate invalidated runtime forms on demand, and purge transient caches cleanly in `RevertCallback`.
2. **`P0-3` — Unsynchronized `ChimeraAccessoryCatalog` Runtime Caches & Mid-Session `TESObjectARMA::additionalRaces` `BSTArray` Reallocation**:
   - **Cause**: `ChimeraAccessoryCatalog`'s runtime clone maps/sets lacked mutex protection, and `RegisterLiveTailCapableChildRace` mutated `clonedTailKhajiit_->additionalRaces` via `BSTArray::push_back` mid-session while `BackgroundCloneThread` iterated `additionalRaces` on other actors.
   - **Fix**: Guarded all `ChimeraAccessoryCatalog` runtime caches and `IsRuntime*` queries with a `std::shared_mutex`, pre-populated all indexed child races onto `clonedTailKhajiit_` and `clonedTailArgonian_` once at clone creation time (keeping actual child tail equipping gated on `ChildRaceCatalog::HasTailBone01`), and eliminated mid-session `TESObjectARMA::additionalRaces` mutation.
3. **`P1-5` — In-Place Mutation of Shared `BSModelDB` `NiAlphaProperty` (`SanitizeEyeAlphaProperties`)**:
   - **Cause**: `alphaProp->SetAlphaTesting(false)` mutated `NiAlphaProperty` in-place without checking `alphaProp->GetRefCount() > 1u`, altering cached `BSModelDB` prototypes shared across non-MORWHA actors.
   - **Fix**: `SanitizeEyeAlphaProperties` now clones `NiAlphaProperty` whenever `alphaProp->GetRefCount() > 1u` before clearing alpha-testing and binds the unique clone to the eye geometry.
4. **`P1-6` — Unlocked `BSFaceGenAnimationData` Write & Borrowed `BSTSmartPointer<BipedAnim>&` Reference**:
   - **Cause**: `ApplyActorEarMorphIfNeeded` wrote `anim->unk217 = true` without acquiring `BSFaceGenAnimationData::lock` (`+0x220`), and `ChimeraMeshTinter` borrowed `const auto& biped = actor->GetCurrentBiped()` without pinning `BipedAnim` / `tailNode` refcounts.
   - **Fix**: Acquired `RE::BSSpinLockGuard` on `anim->lock` around `anim->unk217 = true`, and pinned `RE::BSTSmartPointer<RE::BipedAnim>` and `RE::NiPointer<RE::NiAVObject>` by value.
5. **`P1-8` — Mutating C ABI Entry Points Missing Main-Thread & Non-Zero FormID Fail-Closed Guards**:
   - **Cause**: Calling `MORWHA_SpawnMortal` / `MORWHA_UpdateMortal` / `MORWHA_RerollMortal` / `MORWHA_GrowUpMortal` from a background worker thread in an external SKSE plugin would touch `IFormFactory::Create` and `PlaceObjectAtMe` off the main thread; non-zero unresolvable `raceFormId` overrides silently fell back to auto-race.
   - **Fix**: Added strict main-thread verification (`RE::Main::GetSingleton()->threadID == ::GetCurrentThreadId()`) and fail-closed validation on non-zero `raceFormId` / donor FormIDs at the `MORWHA_PublicAPI` boundary.
6. **`P2-3` — Unbounded `TESNPC::GetRootFaceNPC()` Walks on Cyclic Third-Party `TPLT` Chains**:
   - **Cause**: `CommonLibVR`'s `TESNPC::GetRootFaceNPC()` uses an unguarded `while (iter->faceNPC)` loop that hangs infinitely if a broken ESP contains a cyclic template chain.
   - **Fix**: Replaced `GetRootFaceNPC()` calls across MORWHA with cycle-guarded `ResolveRootFaceNpcSafe` (`kMaxTemplateDepth = 32`, matching `IsArmaValidForRaceSafe`).
