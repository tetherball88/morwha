#include "morwha/bridge_papyrus/SanityConsoleCommand.h"

#include "SanityScenarioRunner.h"
#include "morwha/app/SynthesisCoordinator.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/Mortal3dSyncService.h"
#include "morwha/engine/SanityEngineProbe.h"
#include "morwha/state/SessionEpoch.h"

#include <RE/A/Actor.h>
#include <RE/B/BSInputDeviceManager.h>
#include <RE/C/ConsoleLog.h>
#include <RE/M/MainMenu.h>
#include <RE/P/PlayerCharacter.h>
#include <RE/S/Script.h>
#include <RE/S/SendHUDMessage.h>
#include <RE/U/UI.h>
#include <SKSE/SKSE.h>

#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace MORWHA::Bridge::Papyrus {

    namespace {

        // Disjoint retail-stripped ObScript slots avoiding mspawn ('DumpTexturePalette'),
        // mkid ('ToggleWaterRadius'), MARAS ('ClearAdaptedLight', 'TestSeenData'),
        // OStimNet ('OutputMemContexts'), hdtSMP64 ('ShowRenderPasses'), and CCExtender ('BetaComment').
        constexpr std::array<std::string_view, 8> kSanityHostCandidates = {
            "DumpNiUpdates",
            "ToggleCastShadows",
            "DumpModelMap",
            "OutputAllocations",
            "OutputMemStats",
            "TestCode",
            "TestSeenData",
            "ClearAdaptedLight",
        };

        constexpr std::int64_t kSanityPollIntervalMs = 120;
        constexpr std::uint32_t kMax3dWaitUnpausedTicks = 100u;  // ~12s unpaused ceiling
        constexpr std::uint32_t kRequiredSettledTicks = 2u;

        void PrintSanityConsoleLine(std::string_view message) {
            if (auto* console = RE::ConsoleLog::GetSingleton()) {
                const std::string owned(message);
                console->Print("%s", owned.c_str());
            }
        }

        [[nodiscard]] std::string_view TrimToken(std::string_view sv) noexcept {
            while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
                sv.remove_prefix(1);
            }
            while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
                sv.remove_suffix(1);
            }
            return sv;
        }

        [[nodiscard]] std::string_view StripQuotes(std::string_view sv) noexcept {
            sv = TrimToken(sv);
            if (sv.size() >= 2u &&
                ((sv.front() == '"' && sv.back() == '"') ||
                 (sv.front() == '\'' && sv.back() == '\''))) {
                sv = TrimToken(sv.substr(1u, sv.size() - 2u));
            }
            return sv;
        }

        [[nodiscard]] bool EqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
            return Engine::HeadPartPoolIndexer::EqualsCaseInsensitive(a, b);
        }

        [[nodiscard]] bool IsGameSessionLoaded() {
            if (auto* ui = RE::UI::GetSingleton();
                ui && ui->IsMenuOpen(RE::MainMenu::MENU_NAME)) {
                return false;
            }
            auto* player = RE::PlayerCharacter::GetSingleton();
            return player != nullptr && player->GetParentCell() != nullptr;
        }

        [[nodiscard]] Engine::SanityDumpResult CaptureImmediateDump(
            std::string_view tag,
            std::string_view scenarioContextJson = {}) {
            const auto& coord = App::SynthesisCoordinator::GetSingleton();
            const auto specs = coord.GetRegisteredSpecsSnapshot();

            Engine::SanityDumpInput input{};
            input.tag = std::string(tag);
            input.morwhaVersion = coord.GetVersion();
            input.coordinatorReady = coord.IsReady();
            input.sessionReady = IsGameSessionLoaded();
            input.activeSettings = coord.GetSettings();
            input.registrySpecs = specs;
            input.scenarioContextJson = std::string(scenarioContextJson);
            return Engine::WriteSanityDumpJson(input);
        }

        enum class StagePhase : std::uint8_t {
            kExecuteSetup = 0,
            kWaitFor3dAndSync = 1,
            kCaptureDumpAndAdvance = 2
        };

        class SanityAsyncPipeline final : public RE::BSTEventSink<RE::InputEvent*> {
        public:
            static SanityAsyncPipeline& GetSingleton() noexcept {
                static SanityAsyncPipeline instance;
                return instance;
            }

            void RegisterInputSink() noexcept {
                std::lock_guard lock(mutex_);
                if (sinkRegistered_) {
                    return;
                }
                if (auto* dm = RE::BSInputDeviceManager::GetSingleton()) {
                    dm->AddEventSink(this);
                    sinkRegistered_ = true;
                    MORWHA_LOG_INFO(
                        "SanityConsoleCommand: Registered BSInputDeviceManager unpaused-frame waiter");
                }
            }

            bool EnqueuePipeline(
                std::vector<SanityStageJob> stages,
                std::string completionToast) {
                RegisterInputSink();
                if (stages.empty()) {
                    return false;
                }
                std::lock_guard lock(mutex_);
                if (active_.load(std::memory_order_acquire)) {
                    return false;
                }
                stages_ = std::move(stages);
                stageIndex_ = 0u;
                phase_ = StagePhase::kExecuteSetup;
                currentOutput_ = {};
                waitTicks_ = 0u;
                settledTicks_ = 0u;
                epoch_ = State::GetSessionEpoch();
                completionToast_ = std::move(completionToast);
                active_.store(true, std::memory_order_release);
                return true;
            }

            [[nodiscard]] bool IsRunning() const noexcept {
                return active_.load(std::memory_order_acquire);
            }

            RE::BSEventNotifyControl ProcessEvent(
                RE::InputEvent* const*,
                RE::BSTEventSource<RE::InputEvent*>*) override {
                if (!active_.load(std::memory_order_acquire)) {
                    return RE::BSEventNotifyControl::kContinue;
                }
                const auto nowMs =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
                const auto prevMs = lastPollMs_.load(std::memory_order_relaxed);
                if ((nowMs - prevMs) >= kSanityPollIntervalMs) {
                    lastPollMs_.store(nowMs, std::memory_order_relaxed);
                    ScheduleMainThreadTick();
                }
                return RE::BSEventNotifyControl::kContinue;
            }

        private:
            SanityAsyncPipeline() = default;

            void ResetLocked() noexcept {
                stages_.clear();
                stageIndex_ = 0u;
                phase_ = StagePhase::kExecuteSetup;
                currentOutput_ = {};
                waitTicks_ = 0u;
                settledTicks_ = 0u;
                completionToast_.clear();
                active_.store(false, std::memory_order_release);
            }

            void ScheduleMainThreadTick() noexcept {
                bool expected = false;
                if (!tickQueued_.compare_exchange_strong(
                        expected, true, std::memory_order_acq_rel)) {
                    return;
                }
                const auto* tasks = SKSE::GetTaskInterface();
                if (!tasks) {
                    tickQueued_.store(false, std::memory_order_release);
                    return;
                }
                tasks->AddTask([this]() {
                    tickQueued_.store(false, std::memory_order_release);
                    TickOnMainThread();
                });
            }

            void TickOnMainThread() {
                if (!active_.load(std::memory_order_acquire)) {
                    return;
                }

                if (auto* ui = RE::UI::GetSingleton(); ui && ui->GameIsPaused()) {
                    return;
                }

                std::unique_lock lock(mutex_);
                if (!active_.load(std::memory_order_relaxed)) {
                    return;
                }
                if (!State::IsSessionEpochCurrent(epoch_) || !IsGameSessionLoaded()) {
                    MORWHA_LOG_INFO(
                        "SanityConsoleCommand: Cancelled active sanity pipeline due to session revert/reload");
                    ResetLocked();
                    return;
                }
                if (stageIndex_ >= stages_.size()) {
                    const std::string toast = completionToast_;
                    ResetLocked();
                    lock.unlock();
                    if (!toast.empty()) {
                        RE::SendHUDMessage::ShowHUDMessage(toast.c_str());
                        PrintSanityConsoleLine(toast);
                    }
                    return;
                }

                if (phase_ == StagePhase::kExecuteSetup) {
                    auto fn = stages_[stageIndex_].executeFn;
                    const std::string label = stages_[stageIndex_].stageLabel;
                    lock.unlock();

                    MORWHA_LOG_INFO("SanityConsoleCommand: Executing stage '{}'", label);
                    SanityStageExecutionOutput execOut{};
                    if (fn) {
                        execOut = fn();
                    }

                    lock.lock();
                    if (!active_.load(std::memory_order_relaxed) ||
                        !State::IsSessionEpochCurrent(epoch_)) {
                        ResetLocked();
                        return;
                    }
                    if (!execOut.ok) {
                        const std::string failMsg = std::format(
                            "[MORWHA Sanity] Stage '{}' aborted: {}",
                            label,
                            execOut.errorMessage);
                        MORWHA_LOG_ERROR("{}", failMsg);
                        ResetLocked();
                        lock.unlock();
                        PrintSanityConsoleLine(failMsg);
                        RE::SendHUDMessage::ShowHUDMessage(failMsg.c_str());
                        return;
                    }
                    currentOutput_ = std::move(execOut);
                    waitTicks_ = 0u;
                    settledTicks_ = 0u;
                    phase_ = currentOutput_.expected3dActorIds.empty()
                                 ? StagePhase::kCaptureDumpAndAdvance
                                 : StagePhase::kWaitFor3dAndSync;
                    return;
                }

                if (phase_ == StagePhase::kWaitFor3dAndSync) {
                    const auto actorIds = currentOutput_.expected3dActorIds;
                    const std::string label = stages_[stageIndex_].stageLabel;
                    lock.unlock();

                    bool allReady = !Engine::Mortal3dSyncService::GetSingleton().HasAnyPendingSync();
                    if (allReady) {
                        for (const std::uint32_t aid : actorIds) {
                            auto* actor = RE::TESForm::LookupByID<RE::Actor>(aid);
                            if (!actor || actor->IsDeleted()) {
                                continue;
                            }
                            if (!actor->Is3DLoaded() ||
                                actor->GetFaceNodeSkinned() == nullptr ||
                                Engine::Mortal3dSyncService::GetSingleton().HasPendingActorSync(aid)) {
                                allReady = false;
                                break;
                            }
                        }
                    }

                    lock.lock();
                    if (!active_.load(std::memory_order_relaxed) ||
                        !State::IsSessionEpochCurrent(epoch_)) {
                        ResetLocked();
                        return;
                    }
                    ++waitTicks_;
                    if (allReady) {
                        ++settledTicks_;
                        if (settledTicks_ >= kRequiredSettledTicks) {
                            phase_ = StagePhase::kCaptureDumpAndAdvance;
                        }
                    } else {
                        settledTicks_ = 0u;
                        if (waitTicks_ >= kMax3dWaitUnpausedTicks) {
                            MORWHA_LOG_WARN(
                                "SanityConsoleCommand: Stage '{}' reached 3D wait ceiling ({} ticks); capturing dump as-is",
                                label,
                                waitTicks_);
                            phase_ = StagePhase::kCaptureDumpAndAdvance;
                        }
                    }
                    return;
                }

                if (phase_ == StagePhase::kCaptureDumpAndAdvance) {
                    const std::string dumpTag = stages_[stageIndex_].dumpTag;
                    const std::string cleanupPfx = stages_[stageIndex_].cleanupPrefixAfterDump;
                    const std::string ctxJson = currentOutput_.scenarioContextJson;
                    const std::string label = stages_[stageIndex_].stageLabel;
                    lock.unlock();

                    if (!dumpTag.empty()) {
                        const auto dumpRes = CaptureImmediateDump(dumpTag, ctxJson);
                        if (dumpRes.ok) {
                            PrintSanityConsoleLine(std::format(
                                "[MORWHA Sanity] {} -> wrote '{}' (actors={}, regime={})",
                                label,
                                dumpRes.dumpRelativePath,
                                dumpRes.probedActorCount,
                                dumpRes.detectedChildRegime));
                        } else {
                            PrintSanityConsoleLine(std::format(
                                "[MORWHA Sanity] {} -> dump FAILED: {}",
                                label,
                                dumpRes.error));
                        }
                    }
                    if (!cleanupPfx.empty()) {
                        (void)CleanupSanityTestMortals(cleanupPfx, /*includeCrossSaveScan=*/true);
                    }

                    lock.lock();
                    if (!active_.load(std::memory_order_relaxed) ||
                        !State::IsSessionEpochCurrent(epoch_)) {
                        ResetLocked();
                        return;
                    }
                    ++stageIndex_;
                    currentOutput_ = {};
                    waitTicks_ = 0u;
                    settledTicks_ = 0u;
                    phase_ = StagePhase::kExecuteSetup;

                    if (stageIndex_ >= stages_.size()) {
                        const std::string toast = completionToast_;
                        ResetLocked();
                        lock.unlock();
                        if (!toast.empty()) {
                            RE::SendHUDMessage::ShowHUDMessage(toast.c_str());
                            PrintSanityConsoleLine(toast);
                        }
                    }
                }
            }

            mutable std::mutex mutex_{};
            bool sinkRegistered_{ false };
            std::atomic<bool> active_{ false };
            std::atomic<bool> tickQueued_{ false };
            std::atomic<std::int64_t> lastPollMs_{ 0 };
            State::SessionEpoch epoch_{ 0u };
            std::vector<SanityStageJob> stages_{};
            std::size_t stageIndex_{ 0u };
            StagePhase phase_{ StagePhase::kExecuteSetup };
            SanityStageExecutionOutput currentOutput_{};
            std::uint32_t waitTicks_{ 0u };
            std::uint32_t settledTicks_{ 0u };
            std::string completionToast_{};
        };

        void PrintSanityUsage() {
            PrintSanityConsoleLine("MORWHA Sanity & Multi-Setup Verification ('morwha_sanity' / 'mwsanity'):");
            PrintSanityConsoleLine("  mwsanity env                   -> Print detected setup (RS/TK/Vanilla kids, HPH, Tier-2) & write env_setup dump");
            PrintSanityConsoleLine("  mwsanity dump [tag]            -> Write immediate read-only C++ JSON snapshot");
            PrintSanityConsoleLine("  mwsanity s1 | adults           -> Run S1: Adult synthesis, age brackets, ManxMer & HPH/SMP topology");
            PrintSanityConsoleLine("  mwsanity s2 | chimeras         -> Run S2: Multi-tier Chimeras, .mrst hybrid skins & TailBone01 parity");
            PrintSanityConsoleLine("  mwsanity s3 | kids             -> Run S3: Multi-setup Children (Vanilla/TK/RS/RS-HPH, Kidmer/BeastHHBB/fail-closed, TNG)");
            PrintSanityConsoleLine("  mwsanity s4 | mutations        -> Run S4: MORWHA_PublicAPI C ABI, JSON API, partial reroll & GrowUpMortal");
            PrintSanityConsoleLine("  mwsanity all_pre               -> Run S1->S4 (auto-cleaned) + S5 pre-save trio (close ~ until HUD toast, then Save & Reload)");
            PrintSanityConsoleLine("  mwsanity s5_pre                -> Run S5 pre-save persistence trio only");
            PrintSanityConsoleLine("  mwsanity s5_stage              -> (Optional after saving, before reload) Stage unsaved mortal to test Revert purge");
            PrintSanityConsoleLine("  mwsanity s5_post               -> Run S5 post-load re-hydration, 'MRWH' co-save parity & uncommitted/GC purge checks");
            PrintSanityConsoleLine("  mwsanity clean                 -> Delete active 'sanity_*' test actors & purge unreferenced sanity DPF/registry slots");
        }

        bool ExecuteMorwhaSanityConsoleCommand(
            const RE::SCRIPT_PARAMETER* a_paramInfo,
            RE::SCRIPT_FUNCTION::ScriptData* a_scriptData,
            RE::TESObjectREFR* a_thisObj,
            RE::TESObjectREFR* a_containingObj,
            RE::Script* a_scriptObj,
            RE::ScriptLocals* a_locals,
            double& a_result,
            std::uint32_t& a_opcodeOffsetPtr) {
            a_result = 0.0;

            char rawArg1[0x400]{};
            char rawArg2[0x400]{};
            if (a_paramInfo && a_scriptData) {
                if (!RE::Script::ParseParameters(
                        a_paramInfo,
                        a_scriptData,
                        a_opcodeOffsetPtr,
                        a_thisObj,
                        a_containingObj,
                        a_scriptObj,
                        a_locals,
                        static_cast<char*>(rawArg1),
                        static_cast<char*>(rawArg2))) {
                    PrintSanityConsoleLine("[MORWHA Sanity] Failed to parse console parameters.");
                    PrintSanityUsage();
                    return true;
                }
            }
            rawArg1[sizeof(rawArg1) - 1] = '\0';
            rawArg2[sizeof(rawArg2) - 1] = '\0';

            const std::string_view arg1 = StripQuotes(rawArg1);
            const std::string_view arg2 = StripQuotes(rawArg2);

            if (arg1.empty() || EqualsIgnoreCase(arg1, "help") || arg1 == "?") {
                PrintSanityUsage();
                return true;
            }

            auto& coord = App::SynthesisCoordinator::GetSingleton();
            if (!coord.IsReady()) {
                PrintSanityConsoleLine("[MORWHA Sanity] SynthesisCoordinator is not ready yet.");
                return true;
            }

            if (EqualsIgnoreCase(arg1, "env") || EqualsIgnoreCase(arg1, "status") ||
                EqualsIgnoreCase(arg1, "setup")) {
                const std::string summary =
                    Engine::FormatActiveSetupConsoleSummary(coord.GetSettings());
                PrintSanityConsoleLine(std::format("[MORWHA Setup] {}", summary));
                const auto dumpRes = CaptureImmediateDump("env_setup");
                if (dumpRes.ok) {
                    PrintSanityConsoleLine(
                        std::format("[MORWHA Sanity] Wrote setup dump '{}'", dumpRes.dumpRelativePath));
                } else {
                    PrintSanityConsoleLine(
                        std::format("[MORWHA Sanity] Setup dump failed: {}", dumpRes.error));
                }
                return true;
            }

            if (EqualsIgnoreCase(arg1, "dump")) {
                const std::string_view tag = arg2.empty() ? "console_manual" : arg2;
                const auto dumpRes = CaptureImmediateDump(tag);
                if (dumpRes.ok) {
                    PrintSanityConsoleLine(std::format(
                        "[MORWHA Sanity] Wrote dump '{}' (actors={}, regime={})",
                        dumpRes.dumpRelativePath,
                        dumpRes.probedActorCount,
                        dumpRes.detectedChildRegime));
                } else {
                    PrintSanityConsoleLine(
                        std::format("[MORWHA Sanity] Dump failed: {}", dumpRes.error));
                }
                return true;
            }

            if (!IsGameSessionLoaded()) {
                PrintSanityConsoleLine(
                    "[MORWHA Sanity] Load a save game (or 'coc WhiterunBreezehome') before running live scenario tests.");
                return true;
            }

            if (SanityAsyncPipeline::GetSingleton().IsRunning()) {
                PrintSanityConsoleLine(
                    "[MORWHA Sanity] A sanity scenario pipeline is already running — close console (~) and wait for the HUD toast.");
                return true;
            }

            if (EqualsIgnoreCase(arg1, "clean") || EqualsIgnoreCase(arg1, "cleanup")) {
                const auto [deletedActors, purgedSpecs] =
                    CleanupSanityTestMortals("sanity_", /*includeCrossSaveScan=*/true);
                PrintSanityConsoleLine(std::format(
                    "[MORWHA Sanity] Cleaned {} active 'sanity_*' actor(s) and purged {} unreferenced 'sanity_*' spec(s).",
                    deletedActors,
                    purgedSpecs));
                return true;
            }

            std::vector<SanityStageJob> stages;
            std::string toast;

            if (EqualsIgnoreCase(arg1, "s1") || EqualsIgnoreCase(arg1, "scenario1") ||
                EqualsIgnoreCase(arg1, "adults")) {
                stages = BuildScenario1AdultStages(/*cleanupAfterDump=*/false);
                toast = "[MORWHA Sanity] S1 adults dump complete!";
            } else if (
                EqualsIgnoreCase(arg1, "s2") || EqualsIgnoreCase(arg1, "scenario2") ||
                EqualsIgnoreCase(arg1, "chimeras") || EqualsIgnoreCase(arg1, "chimera")) {
                stages = BuildScenario2ChimeraStages(/*cleanupAfterDump=*/false);
                toast = "[MORWHA Sanity] S2 chimeras dump complete!";
            } else if (
                EqualsIgnoreCase(arg1, "s3") || EqualsIgnoreCase(arg1, "scenario3") ||
                EqualsIgnoreCase(arg1, "kids") || EqualsIgnoreCase(arg1, "children")) {
                stages = BuildScenario3ChildrenStages(/*cleanupAfterDump=*/false);
                toast = "[MORWHA Sanity] S3 children dump complete!";
            } else if (
                EqualsIgnoreCase(arg1, "s4") || EqualsIgnoreCase(arg1, "scenario4") ||
                EqualsIgnoreCase(arg1, "mutations") || EqualsIgnoreCase(arg1, "api")) {
                stages = BuildScenario4MutationStages(/*cleanupAfterDump=*/false);
                toast = "[MORWHA Sanity] S4 mutations dump complete!";
            } else if (
                EqualsIgnoreCase(arg1, "s5_pre") || EqualsIgnoreCase(arg1, "scenario5_pre")) {
                stages = BuildScenario5PreSaveStages();
                toast = "[MORWHA Sanity] S5 pre-save ready - Save & Reload now!";
            } else if (
                EqualsIgnoreCase(arg1, "s5_stage") ||
                EqualsIgnoreCase(arg1, "s5_stage_uncommitted")) {
                stages = BuildScenario5StageUncommittedStages();
                toast = "[MORWHA Sanity] Staged unsaved mortal - Reload your save now!";
            } else if (
                EqualsIgnoreCase(arg1, "s5_post") || EqualsIgnoreCase(arg1, "scenario5_post")) {
                stages = BuildScenario5PostLoadStages();
                toast = "[MORWHA Sanity] S5 post-load & GC dumps complete!";
            } else if (EqualsIgnoreCase(arg1, "all_pre") || EqualsIgnoreCase(arg1, "all")) {
                stages = BuildAllPreSaveStages();
                toast = "[MORWHA Sanity] All pre-save dumps ready - Save & Reload now!";
            } else {
                PrintSanityConsoleLine(
                    std::format("[MORWHA Sanity] Unknown subcommand '{}'.", arg1));
                PrintSanityUsage();
                return true;
            }

            const std::size_t stageCount = stages.size();
            if (SanityAsyncPipeline::GetSingleton().EnqueuePipeline(
                    std::move(stages), std::move(toast))) {
                PrintSanityConsoleLine(std::format(
                    "[MORWHA Sanity] Queued {} stage(s) for '{}' — close console (~) and wait for the HUD notification.",
                    stageCount,
                    arg1));
            } else {
                PrintSanityConsoleLine("[MORWHA Sanity] Failed to enqueue sanity pipeline.");
            }
            return true;
        }

    }  // namespace

    void RegisterSanityInputSink() noexcept {
        SanityAsyncPipeline::GetSingleton().RegisterInputSink();
    }

    bool RegisterSanityConsoleCommand() {
        static bool s_registered = false;
        if (s_registered) {
            return true;
        }

        RE::SCRIPT_FUNCTION* cmd = nullptr;
        std::string_view claimedSlot{};
        for (const std::string_view candidate : kSanityHostCandidates) {
            if (auto* found = RE::SCRIPT_FUNCTION::LocateConsoleCommand(candidate);
                found != nullptr && found->compileFunction != nullptr) {
                cmd = found;
                claimedSlot = candidate;
                break;
            }
        }

        if (!cmd) {
            MORWHA_LOG_ERROR(
                "RegisterSanityConsoleCommand: Could not locate an available SCRIPT_FUNCTION slot");
            return false;
        }

        static RE::SCRIPT_PARAMETER s_sanityParams[] = {
            { "Scenario or Action (optional)", RE::SCRIPT_PARAM_TYPE::kChar, true },
            { "Dump Tag (optional)", RE::SCRIPT_PARAM_TYPE::kChar, true },
        };

        cmd->functionName = "morwha_sanity";
        cmd->shortName = "mwsanity";
        cmd->helpString =
            "mwsanity [env|dump|s1|s2|s3|s4|s5_pre|s5_stage|s5_post|all_pre|clean|help] [tag]";
        cmd->referenceFunction = false;
        cmd->SetParameters(s_sanityParams);
        cmd->executeFunction = &ExecuteMorwhaSanityConsoleCommand;
        cmd->conditionFunction = nullptr;
        cmd->editorFilter = false;
        cmd->invalidatesCellList = false;

        s_registered = true;
        MORWHA_LOG_INFO(
            "Registered console command 'morwha_sanity' ('mwsanity') on slot '{}'",
            claimedSlot);
        return true;
    }

}  // namespace MORWHA::Bridge::Papyrus
