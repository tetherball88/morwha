#pragma once

#include "morwha/engine/DonorPhenotypeExtractor.h"
#include "morwha/foundation/StrongIds.h"
#include "morwha/state/RegistryTypes.h"

#include <RE/T/TESRace.h>

#include <vector>

namespace MORWHA::Engine {

    /// Appends coordinated Argonian/Khajiit scale/pelage TintLayerSpecs (or inherits same-species
    /// parental markings across sex-indexed TintAsset ordinals) when targetRace is Argonian/Khajiit.
    /// Returns false without modifying ioTintLayers for non-Beast races.
    bool TryAppendBeastRacialMarkings(
        std::vector<State::TintLayerSpec>& ioTintLayers,
        const RE::TESRace* targetRace,
        const RE::TESRace::FaceRelatedData* targetFaceRelated,
        const ExtractedEngineDonor* optionalPrimaryDonor,
        const ExtractedEngineDonor* optionalSecondaryDonor,
        Foundation::Seed64 seed);

    /// Remaps non-SkinTone beast racial markings from a juvenile DynamicNpcSpec onto the adult
    /// race's TintAsset table (matching exact tintmask texture paths first, then semantic+ordinal).
    /// Replaces existing beast markings on ioAdultTintLayers only when at least one child marking maps.
    bool TryPinBeastRacialMarkingsFromSpec(
        std::vector<State::TintLayerSpec>& ioAdultTintLayers,
        const std::vector<State::TintLayerSpec>& childTintLayers,
        RE::TESRace* childRace,
        RE::TESRace* adultRace,
        Foundation::Sex sex);

    /// Remaps non-SkinTone beast racial markings from an external child TESNPC's tintLayers onto
    /// the adult race's TintAsset table. Replaces existing beast markings only when at least one maps.
    bool TryPinBeastRacialMarkingsFromNpc(
        std::vector<State::TintLayerSpec>& ioAdultTintLayers,
        const RE::TESNPC* childRootFaceNpc,
        RE::TESRace* childRace,
        RE::TESRace* adultRace,
        Foundation::Sex sex);

}  // namespace MORWHA::Engine
