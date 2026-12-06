#pragma once

#include "morwha/foundation/DomainTypes.h"
#include "morwha/foundation/StrongIds.h"
#include "morwha/state/RegistryTypes.h"

#include <RE/T/TESRace.h>

#include <string>
#include <string_view>
#include <vector>

namespace RE {
    class BGSTextureSet;
    class BGSVoiceType;
    class TESNPC;
}

namespace MORWHA::Engine {

    /// Returns true iff voice is non-null, non-deleted, and its VOICE_TYPE_DATA::Flag::kFemale
    /// bit matches targetSex.
    [[nodiscard]] bool IsVoiceTypeSexCompatible(
        const RE::BGSVoiceType* voice,
        Foundation::Sex targetSex) noexcept;

    /// Selects a sex-verified BGSVoiceType from curated Skyrim.esm age & race pools (seeded).
    [[nodiscard]] RE::BGSVoiceType* ResolveVoiceTypeForAgeAndRace(
        const RE::TESRace* targetRace,
        Foundation::Sex targetSex,
        Foundation::AgeBracket effectiveBracket,
        Foundation::Seed64 seed);

    /// Selects an age-appropriate BGSTextureSet from the target race/sex's faceDetailsTextureSets.
    [[nodiscard]] RE::BGSTextureSet* ResolveComplexionForAgeAndRace(
        RE::TESRace* targetRace,
        const RE::TESRace::FaceRelatedData* faceRelated,
        Foundation::Sex targetSex,
        Foundation::AgeBracket effectiveBracket,
        Foundation::Seed64 seed);

    /// Resolves ageBracket (Auto -> concrete), voiceTypeRef, faceTextureSetRef, age tint layers
    /// (LaughLines, EyeSocketLower, Forehead), and Elder hair silvering onto spec.
    void ApplyAgeProfileToSpec(
        State::DynamicNpcSpec& spec,
        RE::TESRace* targetRace,
        const RE::TESRace::FaceRelatedData* faceRelated,
        Foundation::AgeBracket requestedBracket);

    /// Synchronizes optional runtime age-normal-map compatibility keywords (e.g. RSVyoung / RSVold
    /// when Racial Skin Variance is installed and RSVignore is absent) onto targetNpc so external
    /// SPID/NiOverride head-normal scripts honor spec.ageBracket.
    void SyncNpcAgeCompatibilityKeywords(
        RE::TESNPC* targetNpc,
        const State::DynamicNpcSpec& spec);

    /// Returns true iff rawTexPath is already present in the in-memory complexion cache.
    [[nodiscard]] bool IsComplexionTextureCached(std::string_view rawTexPath);

    /// Thread-safe background warmup: decodes and caches rawTexPath (detail or normal DDS) if absent.
    void WarmComplexionTexture(std::string_view rawTexPath);

    /// Main-thread snapshot: collects any uncached face-detail / face-normal DDS paths used by
    /// ResolveComplexionForAgeAndRace for (targetRace, targetSex). Zero VFS I/O.
    [[nodiscard]] std::vector<std::string> CollectColdComplexionTexturePaths(
        RE::TESRace* targetRace,
        Foundation::Sex targetSex);

}  // namespace MORWHA::Engine
