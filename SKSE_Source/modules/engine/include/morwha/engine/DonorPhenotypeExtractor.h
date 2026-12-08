#pragma once

#include "morwha/core/MorwhaCore.h"
#include "morwha/engine/TriProjectorCache.h"

#include <optional>
#include <string>

namespace RE {
    class Actor;
    class BGSHeadPart;
    class TESNPC;
    class TESRace;
}

namespace MORWHA::Engine {

    struct ExtractedEngineDonor {
        Core::DonorPhenotype phenotype{};
        RE::TESRace* race{ nullptr };
        RE::TESNPC* baseNpc{ nullptr };
        RE::TESNPC* rootFaceNpc{ nullptr };
        RE::BGSHeadPart* eyePart{ nullptr };
        DonorGeometryBundle geometryBundle{};
        bool extractedLive3dHairShader{ false };
        DonorExtractionTier extractionTier{ DonorExtractionTier::Tier1LiveFaceData };
    };

    /// Extracts live 3D / VFS .nif facial geometry, eye sample, FaceData sliders,
    /// weight, height, live skin/hair colors, and eye headpart from an Actor reference.
    [[nodiscard]] std::optional<ExtractedEngineDonor> ExtractDonorPhenotype(RE::Actor* actor);

    /// Extracts static donor traits from a TESNPC base record without a live Actor instance.
    [[nodiscard]] std::optional<ExtractedEngineDonor> ExtractDonorPhenotypeFromBase(RE::TESNPC* npc);

    struct ExtractedJuvenileProfile {
        RE::TESRace* childRace{ nullptr };
        RE::TESNPC* baseNpc{ nullptr };
        RE::TESNPC* rootFaceNpc{ nullptr };
        std::string canonicalStem{};
        std::string displayName{};
        Foundation::Sex sex{ Foundation::Sex::Female };
        Foundation::Seed64 deterministicIdentitySeed{};
        Foundation::RgbColor skinColor{ 180, 150, 135 };
        bool skinColorReliable{ false };
        Foundation::RgbColor hairColor{ 64, 44, 32 };
        bool hairColorReliable{ false };
        RE::BGSHeadPart* eyePart{ nullptr };
        Core::EyeSample irisSignature{};
        float weight{ 50.0f };
        float relativeHeight{ 1.0f };
    };

    /// Extracts observable visual traits (race stem, sex, calibrated skin/hair colors, decoded iris,
    /// weight, height, and stable deterministic seed) from a live young child Actor for adult maturation.
    [[nodiscard]] std::optional<ExtractedJuvenileProfile> ExtractJuvenileProfile(RE::Actor* childActor);

    /// Extracts observable visual traits from a static young child TESNPC base record for adult maturation.
    [[nodiscard]] std::optional<ExtractedJuvenileProfile> ExtractJuvenileProfileFromBase(RE::TESNPC* childNpc);

    /// Measures and caches the forehead/cheek mean sRGB diffuse luminance [0..1] for a humanoid
    /// race/sex (optionally overriding with an NPC's own faceDetails / face headpart diffuse).
    /// Returns 0.0f for non-humanoid races or when the diffuse texture cannot be decoded.
    [[nodiscard]] float ResolveHumanoidHeadDiffuseLuma(
        RE::TESRace* race,
        Foundation::Sex sex,
        RE::TESNPC* optionalNpc = nullptr);

}  // namespace MORWHA::Engine
