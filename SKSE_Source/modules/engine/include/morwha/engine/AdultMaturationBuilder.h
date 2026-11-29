#pragma once

#include "morwha/core/MorwhaCore.h"
#include "morwha/engine/DonorPhenotypeExtractor.h"
#include "morwha/engine/SynthesisSettings.h"
#include "morwha/foundation/DomainTypes.h"
#include "morwha/foundation/StrongIds.h"
#include "morwha/state/RegistryTypes.h"

#include <optional>
#include <string>

namespace RE {
    class TESRace;
}

namespace MORWHA::Engine {

    /// Synthesizes a matured adult DynamicNpcSpec from an existing MORWHA-tracked young child spec,
    /// preserving the child's genetic seed, skin/hair/eye identity, mixed-heritage/chimera traits,
    /// and parental donors (0, 1, or 2) while transitioning onto an adult FaceGen race and rig.
    [[nodiscard]] std::optional<State::DynamicNpcSpec> BuildGrownUpAdultSpecFromMorwhaChild(
        std::string targetSlotKey,
        std::string displayName,
        const State::DynamicNpcSpec& existingChildSpec,
        const ExtractedEngineDonor* resolvedDonorA,
        const ExtractedEngineDonor* resolvedDonorB,
        RE::TESRace* adultTargetRace,
        Core::InheritedParentSlot forcedRaceParent,
        Foundation::Seed64 seed,
        const SynthesisSettings& settings,
        Foundation::AgeBracket targetAdultAge);

    /// Synthesizes a matured adult DynamicNpcSpec from an external (non-MORWHA) young child profile
    /// (Vanilla, RS Children, TKAA, FMR, Beeing Female, etc.) plus 0, 1, or 2 optional adult parents.
    /// Uses parents for 3D facial geometry when present while pinning the child's observable traits.
    [[nodiscard]] std::optional<State::DynamicNpcSpec> BuildGrownUpAdultSpecFromExternalChild(
        std::string targetSlotKey,
        std::string displayName,
        const ExtractedJuvenileProfile& childProfile,
        const ExtractedEngineDonor* parentA,
        const ExtractedEngineDonor* parentB,
        RE::TESRace* adultTargetRace,
        Core::InheritedParentSlot forcedRaceParent,
        Foundation::Seed64 seed,
        const SynthesisSettings& settings,
        Foundation::AgeBracket targetAdultAge);

}  // namespace MORWHA::Engine
