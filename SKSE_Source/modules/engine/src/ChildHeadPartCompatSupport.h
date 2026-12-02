#pragma once

#include "morwha/core/MorwhaCore.h"
#include "morwha/foundation/DomainTypes.h"

#include <cstddef>

namespace RE {
    class TESDataHandler;
    class TESRace;
}

namespace MORWHA::Engine {

    /// Classifies an effective child race into its canonical mortal macro group (Man / Mer / Beast / Other).
    [[nodiscard]] Core::MortalMacroGroup ClassifyEffectiveChildMacroGroup(
        const RE::TESRace* race);

    /// Geometry-verified runtime compatibility patcher for unpatched custom child races (e.g., vanilla Kidmer
    /// alongside TK Children / Simple Children / RS Children): when a canonical human child race supplies a valid
    /// kChargenMorph .tri for kFace, kEyes, or kMisc, inspects child-race head parts whose kChargenMorph is blank
    /// or missing and binds the matching .tri in memory ONLY when the target .nif matches the .tri's exact vertex
    /// count and centroid-aligned per-vertex topology.
    [[nodiscard]] std::size_t BindCompatibleChildChargenMorphs(
        RE::TESDataHandler* dataHandler);

}  // namespace MORWHA::Engine
