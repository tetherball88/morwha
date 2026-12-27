#pragma once

#include "morwha/core/MorwhaCore.h"
#include "morwha/foundation/DomainTypes.h"
#include "morwha/foundation/StrongIds.h"
#include "morwha/state/RegistryTypes.h"

#include "RE/B/BGSHeadPart.h"
#include "RE/C/Color.h"
#include "RE/T/TESForm.h"
#include "RE/T/TESRace.h"

#include <optional>
#include <string>
#include <vector>

namespace RE {
    class Actor;
    class TESNPC;
    class TESObjectARMA;
    class TESObjectARMO;
}

namespace MORWHA::Engine {

    [[nodiscard]] constexpr Foundation::RgbColor ToRgbColor(RE::Color c) noexcept {
        return Foundation::RgbColor{ c.red, c.green, c.blue };
    }

    [[nodiscard]] constexpr std::uint32_t ColorDistanceSq(
        Foundation::RgbColor a,
        Foundation::RgbColor b) noexcept {
        const int dr = static_cast<int>(a.r) - static_cast<int>(b.r);
        const int dg = static_cast<int>(a.g) - static_cast<int>(b.g);
        const int db = static_cast<int>(a.b) - static_cast<int>(b.b);
        return static_cast<std::uint32_t>(dr * dr + dg * dg + db * db);
    }

    [[nodiscard]] Foundation::RgbColor CompositeTintOverMidGrey(RE::Color c, float alpha) noexcept;

    [[nodiscard]] Core::RaceGroup ResolveRaceGroup(const RE::TESRace* race);

    [[nodiscard]] bool IsMerRace(const RE::TESRace* race);

    /// Returns true for both standard RACE_DATA::Flag::kChild races and Playable-Child race
    /// overhauls that strip Flag::kChild (via canonical Skyrim.esm child FormIDs or juvenile
    /// stature + MaleChild/FemaleChild default voice).
    [[nodiscard]] bool IsEffectiveChildRace(const RE::TESRace* race) noexcept;

    /// Validates that a cached dynamic runtime FormID still resolves to a live, non-deleted TESForm
    /// of the expected type in TESForm::GetAllForms() (preventing 0xFFxxxxxx UAF across Revert/LoadGame).
    template <typename FormT>
    [[nodiscard]] inline FormT* LookupLiveDynamicForm(RE::FormID formId) noexcept {
        if (formId == 0u) {
            return nullptr;
        }
        auto* form = RE::TESForm::LookupByID<FormT>(formId);
        return (form != nullptr && !form->IsDeleted()) ? form : nullptr;
    }

    /// Cycle-guarded replacement for CommonLibSSE's RE::TESNPC::GetRootFaceNPC(),
    /// avoiding infinite loops on malformed ESPs with cyclic TESNPC::faceNPC template chains.
    [[nodiscard]] RE::TESNPC* ResolveRootFaceNpcSafe(RE::TESNPC* npc) noexcept;
    [[nodiscard]] const RE::TESNPC* ResolveRootFaceNpcSafe(const RE::TESNPC* npc) noexcept;

    /// Cycle-guarded replacement for CommonLibSSE's RE::TESObjectARMA::IsValidRace(),
    /// avoiding infinite loops on malformed ESPs with cyclic TESRace::armorParentRace chains.
    [[nodiscard]] bool IsArmaValidForRaceSafe(
        const RE::TESObjectARMA* arma,
        const RE::TESRace* race) noexcept;

    [[nodiscard]] bool HasPelvisSlotOrTngKeyword(const RE::TESObjectARMO* skin) noexcept;
    [[nodiscard]] bool HasUnwantedHumanoidTailAddon(
        const RE::TESObjectARMO* skin,
        const RE::TESRace* resolvedRace) noexcept;
    [[nodiscard]] bool IsRuntimeSanitizedMortalSkin(const RE::TESObjectARMO* skin) noexcept;
    [[nodiscard]] RE::TESObjectARMO* GetOrCreateSanitizedMortalSkin(
        RE::TESObjectARMO* baseSkin,
        RE::TESRace* resolvedRace);
    bool EnforceLiveChildPelvisSafety(RE::Actor* actor);

    [[nodiscard]] RE::TESRace::FaceRelatedData* ResolveRaceFaceRelatedData(
        RE::TESRace* race,
        Foundation::Sex sex) noexcept;

    /// Unwraps Vampire/Elder/Custom-head-framework races (UBE, COtR, CITRUS, etc.) to a playable
    /// Vanilla/HPH FaceGen TESRace matching their biological Skyrim ancestry (Nord, Imperial, ...).
    /// When allowChildRace is true, indexed mortal kChild races with valid FaceRelatedData pass through.
    [[nodiscard]] RE::TESRace* UnwrapToPlayableSynthesisRace(
        RE::TESRace* candidate,
        Foundation::Sex sex,
        bool allowChildRace = false) noexcept;

    /// Populates exact vanilla Skyrim.esm / HearthFires.esm child archetype, AI, and RPG defaults
    /// (Child class 0x013279, seeded ChildOutfit01..05, Cowardly/Unaggressive/NoCrime, level 4, essential).
    void ApplyVanillaChildDefaultsToSpec(State::DynamicNpcSpec& spec);

    [[nodiscard]] const RE::TESRace::FaceRelatedData::TintAsset* FindRaceTintAsset(
        const RE::TESRace::FaceRelatedData* faceRelated,
        State::TintSemanticType semanticType,
        std::uint16_t explicitIndex) noexcept;

    /// Returns true when RaceMenu (bAllowAllMorphs=1) has unlocked cross-race discrete
    /// FacePart morph preset bitmasks in RAM for both NoseType and EyesType.
    [[nodiscard]] bool IsAllRaceMorphsUnlocked(
        const RE::TESRace::FaceRelatedData* faceRelated) noexcept;

    /// Returns sorted 0-based valid preset indices for FacePartSlot (0=Nose, 2=Eyes, 3=Mouth),
    /// intersecting with native authoritative TESNPC presets to remain immune to RaceMenu's
    /// skee64.dll bAllowAllMorphs=1 wiping FaceRelatedData::availableMorphs to 0xFFFFFFFF.
    [[nodiscard]] std::vector<std::int32_t> ExtractAllowedMorphPresetIndices(
        const RE::TESRace* race,
        Foundation::Sex sex,
        const RE::TESRace::FaceRelatedData* faceRelated,
        std::size_t slot);

    /// Collects sorted unique allowed preset indices for slot, merging optionalSecondRace or shared
    /// chargen .tri presets for Nose/Eyes slots (0/2) when RaceMenu bAllowAllMorphs is active.
    [[nodiscard]] std::vector<std::int32_t> CollectAllowedMorphPresets(
        const RE::TESRace* race,
        Foundation::Sex sex,
        const RE::TESRace::FaceRelatedData* faceRelated,
        std::size_t slot,
        const RE::TESRace* optionalSecondRace = nullptr,
        bool allowSharedTri = false);

    /// Clamps/maps discrete FacePartSlot preset indices [0/2/3] against the target race/sex's
    /// allowed presets (optionally permitting cross-race NoseType/EyesType when unlocked in RAM)
    /// and clears slot 1 (Unknown) to kUnusedFacePartPreset.
    void SanitizeFaceMorphPartsForRace(
        Foundation::FaceMorphVector& faceMorphs,
        const RE::TESRace* race,
        Foundation::Sex sex,
        const RE::TESRace::FaceRelatedData* faceRelated,
        const RE::TESRace* optionalSecondRaceForNoseEyes = nullptr,
        bool allowSharedTriNoseEyes = false) noexcept;

    [[nodiscard]] RE::BGSHeadPart* FindFallbackHeadPart(
        RE::BGSHeadPart::HeadPartType type,
        Foundation::TopologyPool topology,
        RE::TESNPC* baselineNpc,
        RE::TESRace* race,
        const RE::TESRace::FaceRelatedData* faceRelated,
        Foundation::Sex sex,
        bool smpLoaded);

    /// Hydrates a DPF-backed RE::TESNPC* completely in memory from spec without template leaks or Respawn.
    [[nodiscard]] bool HydrateTesNpc(
        RE::TESNPC* targetNpc,
        const State::DynamicNpcSpec& spec,
        bool isMidSession);

    /// Synchronizes live Actor values, combat style, perks, spells, and factions from a hydrated DPF TESNPC.
    void SyncLiveActorFromSpec(
        RE::Actor* actor,
        RE::TESNPC* baseNpc,
        const State::DynamicNpcSpec& spec,
        bool refreshOutfit = false);

    /// Clears transient mid-session 0xFFxxxxxx runtime skin caches on session revert/reload.
    void ClearHydratorRuntimeCachesOnRevert() noexcept;

    /// Detaches any potentially transient 0xFFxxxxxx skin, faceDetails, and headParts pointers from
    /// a DPF.esp TESNPC without dereferencing them (preventing loading-screen UAFs after Revert),
    /// binding static race fallback headparts until PostLoadGame re-hydrates full runtime clones.
    void ScrubDynamicPointersFromHydratedNpc(RE::TESNPC* targetNpc) noexcept;

}  // namespace MORWHA::Engine
