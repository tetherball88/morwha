#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace MORWHA::Bridge::Papyrus {

    struct SanityStageExecutionOutput {
        bool ok{ true };
        std::string errorMessage{};
        std::vector<std::uint32_t> expected3dActorIds{};
        std::string scenarioContextJson{};
    };

    struct SanityStageJob {
        std::string stageLabel{};
        std::string dumpTag{};  // Empty = execute without emitting a dump
        std::string cleanupPrefixAfterDump{};
        std::function<SanityStageExecutionOutput()> executeFn{};
    };

    /// Disables & deletes any live 0xFF runtime actors whose 'MRWH' link slotKey begins with
    /// slotKeyPrefix, unregisters their active links, and purges unreferenced prefixed registry
    /// specs and DPF.esp slots. Returns {deletedActors, purgedSpecs}.
    std::pair<std::size_t, std::size_t> CleanupSanityTestMortals(
        std::string_view slotKeyPrefix = "sanity_",
        bool includeCrossSaveScan = true);

    /// Builds single-scenario or full-pipeline ('all_pre' / 's5_post') stage sequences.
    [[nodiscard]] std::vector<SanityStageJob> BuildScenario1AdultStages(bool cleanupAfterDump);
    [[nodiscard]] std::vector<SanityStageJob> BuildScenario2ChimeraStages(bool cleanupAfterDump);
    [[nodiscard]] std::vector<SanityStageJob> BuildScenario3ChildrenStages(bool cleanupAfterDump);
    [[nodiscard]] std::vector<SanityStageJob> BuildScenario4MutationStages(bool cleanupAfterDump);
    [[nodiscard]] std::vector<SanityStageJob> BuildScenario5PreSaveStages();
    [[nodiscard]] std::vector<SanityStageJob> BuildScenario5StageUncommittedStages();
    [[nodiscard]] std::vector<SanityStageJob> BuildScenario5PostLoadStages();
    [[nodiscard]] std::vector<SanityStageJob> BuildAllPreSaveStages();

}  // namespace MORWHA::Bridge::Papyrus
