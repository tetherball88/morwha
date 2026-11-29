#pragma once

#include "morwha/engine/SynthesisSettings.h"
#include "morwha/foundation/StrongIds.h"
#include "morwha/state/RegistryTypes.h"
#include "morwha/state/RerollPartMask.h"

#include <string>

namespace RE {
    class TESRace;
}

namespace MORWHA::Engine {

    struct PartialRerollResult {
        bool ok{ false };
        bool changed{ false };
        std::string note{};
    };

    /// Applies targeted partial rerolls specified by `partMask` onto `ioSpec` in-place.
    /// Uses `optionalCandidateSpec` (when supplied) for donor-faithful geometry/pigment/chimera
    /// transplants, and direct race/catalog/makeup synthesis for self-contained parts and
    /// guaranteed visible variety. Enforces orbital/oral clearance whenever face morphs change.
    [[nodiscard]] PartialRerollResult ApplyPartialRerollToSpec(
        State::DynamicNpcSpec& ioSpec,
        const State::DynamicNpcSpec* optionalCandidateSpec,
        State::RerollPartMask partMask,
        RE::TESRace* targetRace,
        const SynthesisSettings& settings,
        Foundation::Seed64 seed);

}  // namespace MORWHA::Engine
