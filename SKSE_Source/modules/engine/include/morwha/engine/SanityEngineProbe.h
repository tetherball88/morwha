#pragma once

#include "morwha/engine/SynthesisSettings.h"
#include "morwha/state/RegistryTypes.h"

#include <span>
#include <string>
#include <string_view>

namespace MORWHA::Engine {

    struct SanityDumpInput {
        std::string tag{};
        std::string morwhaVersion{};
        bool coordinatorReady{ false };
        bool sessionReady{ false };
        SynthesisSettings activeSettings{};
        std::span<const State::DynamicNpcSpec> registrySpecs{};
        std::string scenarioContextJson{};  // Optional pre-serialized JSON object for scenario metadata
    };

    struct SanityDumpResult {
        bool ok{ false };
        std::string dumpRelativePath{};
        std::string detectedChildRegime{};
        std::size_t probedActorCount{ 0u };
        std::string error{};
    };

    /// Builds and atomically writes a strictly read-only (CQS) JSON snapshot of MORWHA's active
    /// multi-setup capability matrix, registry specs, 'MRWH' links, and live RE::TESNPC / 3D
    /// BSFaceGenNiNode / VFS invariants to Data/SKSE/Plugins/MORWHA/dumps/morwha_dump_<tag>_<ts>.json.
    [[nodiscard]] SanityDumpResult WriteSanityDumpJson(const SanityDumpInput& input);

    /// Formats a concise one-line active load-order setup summary for the Skyrim console.
    [[nodiscard]] std::string FormatActiveSetupConsoleSummary(const SynthesisSettings& activeSettings);

}  // namespace MORWHA::Engine
