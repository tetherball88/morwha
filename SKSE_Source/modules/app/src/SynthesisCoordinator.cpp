#include "morwha/app/SynthesisCoordinator.h"

#include "morwha/app/MortalOverridesApplier.h"
#include "morwha/core/MorwhaCore.h"
#include "morwha/engine/AdultMaturationBuilder.h"
#include "morwha/engine/AgeProfileResolver.h"
#include "morwha/engine/BackgroundPrewarmService.h"
#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/ChimeraAccessoryCatalog.h"
#include "morwha/engine/ChimeraEngineSupport.h"
#include "morwha/engine/DonorPhenotypeExtractor.h"
#include "morwha/engine/DpfClient.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/FaceAnchorCatalog.h"
#include "morwha/engine/FormRefResolver.h"
#include "morwha/engine/GeneticSpecBuilder.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/HybridSkinService.h"
#include "morwha/engine/MortalHeritageKeywordService.h"
#include "morwha/engine/Mortal3dSyncService.h"
#include "morwha/engine/MortalSpawner.h"
#include "morwha/engine/PartialRerollApplier.h"
#include "morwha/engine/SkseSerializationCallbacks.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/TriProjectorCache.h"
#include "morwha/engine/VfsAssetReader.h"
#include "morwha/state/DynamicNpcRegistry.h"
#include "morwha/state/MortalRequestJson.h"
#include "morwha/state/MorwhaIniConfig.h"
#include "morwha/state/RerollPartMask.h"
#include "morwha/state/SessionEpoch.h"

#include <RE/C/Console.h>
#include <RE/U/UI.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <format>

namespace MORWHA::App {

    namespace {

        constexpr std::uint32_t kNordRaceFormId = 0x013746u;

        [[nodiscard]] std::uint64_t SplitMix64(std::uint64_t x) noexcept {
            x += 0x9E3779B97F4A7C15ull;
            x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
            x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
            return x ^ (x >> 31);
        }

        [[nodiscard]] RE::TESRace* UnwrapMortalSynthesisRace(
            RE::TESRace* candidate,
            Foundation::Sex sex) noexcept {
            return Engine::UnwrapToPlayableSynthesisRace(candidate, sex);
        }

        [[nodiscard]] RE::TESRace* ResolveTargetRace(RE::TESRace* requested, Foundation::Sex sex) noexcept {
            if (auto* unwrapped = UnwrapMortalSynthesisRace(requested, sex)) {
                return unwrapped;
            }
            if (auto* dataHandler = RE::TESDataHandler::GetSingleton()) {
                if (auto* nord = dataHandler->LookupForm<RE::TESRace>(kNordRaceFormId, "Skyrim.esm")) {
                    return UnwrapMortalSynthesisRace(nord, sex);
                }
            }
            return nullptr;
        }

        [[nodiscard]] Foundation::Sex ResolveTargetSex(
            std::int32_t sexInt,
            Foundation::Seed64 seed,
            bool allowRandom) noexcept {
            if (allowRandom && sexInt < 0) {
                return Core::ChooseRandomSex(seed);
            }
            return (sexInt == 0) ? Foundation::Sex::Male : Foundation::Sex::Female;
        }

        [[nodiscard]] std::string SanitizeSlotKeyPrefix(
            std::string_view rawPrefix,
            std::string_view fallbackPrefix) {
            std::string out;
            out.reserve(std::min<std::size_t>(rawPrefix.size(), 40u));
            for (const char ch : rawPrefix) {
                if (out.size() >= 40u) {
                    break;
                }
                const auto uch = static_cast<unsigned char>(ch);
                if (std::isalnum(uch) || ch == '_' || ch == '-') {
                    out.push_back(ch);
                } else if (ch == ' ') {
                    out.push_back('_');
                }
            }
            while (!out.empty() && (out.back() == '_' || out.back() == '-')) {
                out.pop_back();
            }
            return out.empty() ? std::string(fallbackPrefix) : out;
        }

        [[nodiscard]] bool ValidateSpawnPreconditions(
            std::string_view callerName,
            bool ready,
            bool registryCorrupt,
            RE::Actor* anchor) noexcept {
            if (!ready) {
                MORWHA_LOG_ERROR("{}: MORWHA is not ready yet", callerName);
                return false;
            }
            if (!Engine::DpfClient::GetSingleton().IsDpfAvailable()) {
                MORWHA_LOG_ERROR("{}: DPF RE is unavailable", callerName);
                return false;
            }
            if (registryCorrupt) {
                MORWHA_LOG_ERROR("{}: Aborted because DynamicNPCRegistry.json failed validation on boot", callerName);
                return false;
            }
            if (!anchor) {
                MORWHA_LOG_ERROR("{}: akAnchor is null", callerName);
                return false;
            }
            return true;
        }

        [[nodiscard]] std::optional<Engine::ExtractedEngineDonor> ExtractDonorFromForm(
            RE::TESForm* donorForm) {
            if (!donorForm || donorForm->IsDeleted()) {
                return std::nullopt;
            }
            if (auto* actor = donorForm->As<RE::Actor>()) {
                return Engine::ExtractDonorPhenotype(actor);
            }
            if (auto* baseNpc = donorForm->As<RE::TESNPC>()) {
                return Engine::ExtractDonorPhenotypeFromBase(baseNpc);
            }
            return std::nullopt;
        }

        void PopulateDonorProvenanceFromForm(
            RE::TESForm* donorForm,
            const Engine::ExtractedEngineDonor& extracted,
            State::PluginFormRef& outRef,
            std::string& outSlotKey,
            Foundation::FormRawId& outRefId) {
            outRef = {};
            outSlotKey.clear();
            outRefId = {};
            if (!donorForm) {
                return;
            }

            if (auto* donorActor = donorForm->As<RE::Actor>()) {
                outRefId = Foundation::FormRawId{ donorActor->GetFormID() };
                if (const auto donorLink = Serialization::FindActiveLinkByActor(outRefId)) {
                    outSlotKey = donorLink->slotKey;
                }
                if ((donorActor->GetFormID() & 0xFF000000u) != 0xFF000000u) {
                    outRef = Engine::MakePluginFormRef(donorActor);
                } else if (extracted.baseNpc &&
                           (extracted.baseNpc->GetFormID() & 0xFF000000u) != 0xFF000000u) {
                    outRef = Engine::MakePluginFormRef(extracted.baseNpc);
                }
                return;
            }

            if (auto* baseNpc = donorForm->As<RE::TESNPC>()) {
                outRefId = Foundation::FormRawId{ baseNpc->GetFormID() };
                if ((baseNpc->GetFormID() & 0xFF000000u) != 0xFF000000u) {
                    outRef = Engine::MakePluginFormRef(baseNpc);
                }
            }
        }

        [[nodiscard]] std::optional<Engine::ExtractedEngineDonor> ResolveStoredDonor(
            Foundation::FormRawId linkDonorId,
            const State::PluginFormRef& jsonDonorRef,
            std::string_view jsonSlotKey,
            Foundation::FormRawId& outResolvedRefId) {
            outResolvedRefId = linkDonorId;
            if (!linkDonorId.IsNull()) {
                if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(linkDonorId.raw());
                    actor && !actor->IsDeleted()) {
                    if (auto extracted = Engine::ExtractDonorPhenotype(actor)) {
                        return extracted;
                    }
                }
                if (auto* baseNpc = RE::TESForm::LookupByID<RE::TESNPC>(linkDonorId.raw());
                    baseNpc && !baseNpc->IsDeleted()) {
                    if (auto extracted = Engine::ExtractDonorPhenotypeFromBase(baseNpc)) {
                        return extracted;
                    }
                }
            }

            if (!jsonDonorRef.IsEmpty()) {
                if (auto* form = Engine::ResolvePluginForm(jsonDonorRef)) {
                    if (auto* actor = form->As<RE::Actor>(); actor && !actor->IsDeleted()) {
                        if (auto extracted = Engine::ExtractDonorPhenotype(actor)) {
                            outResolvedRefId = Foundation::FormRawId{ actor->GetFormID() };
                            return extracted;
                        }
                    } else if (auto* baseNpc = form->As<RE::TESNPC>()) {
                        if (auto extracted = Engine::ExtractDonorPhenotypeFromBase(baseNpc)) {
                            return extracted;
                        }
                    }
                }
            }

            if (!jsonSlotKey.empty()) {
                if (const auto donorLink = Serialization::FindActiveLinkBySlotKey(jsonSlotKey);
                    donorLink && !donorLink->actorRefId.IsNull()) {
                    if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(donorLink->actorRefId.raw());
                        actor && !actor->IsDeleted()) {
                        if (auto extracted = Engine::ExtractDonorPhenotype(actor)) {
                            outResolvedRefId = donorLink->actorRefId;
                            return extracted;
                        }
                    }
                }
                if (const auto slot = Engine::DpfClient::GetSingleton().AcquireOrRecoverNpcSlot(jsonSlotKey);
                    slot && slot->npc) {
                    if (auto extracted = Engine::ExtractDonorPhenotypeFromBase(slot->npc)) {
                        return extracted;
                    }
                }
            }

            return std::nullopt;
        }

        void AssignTwoDonorTargetRace(
            RE::TESRace* requestedRace,
            const Engine::ExtractedEngineDonor& donorA,
            const Engine::ExtractedEngineDonor& donorB,
            Foundation::Sex targetSex,
            Foundation::Seed64 seed,
            const Engine::SynthesisSettings& settings,
            RE::TESRace*& outTargetRace,
            Core::InheritedParentSlot& outForcedRaceParent) {
            outForcedRaceParent = Core::ChooseOffspringRaceParent(seed);
            outTargetRace = nullptr;

            auto matchParentFromUnwrapped = [&](RE::TESRace* unwrapped) {
                const Foundation::FormRawId unwrappedId{ unwrapped->GetFormID() };
                if (unwrappedId == donorA.phenotype.raceId &&
                    unwrappedId != donorB.phenotype.raceId) {
                    outForcedRaceParent = Core::InheritedParentSlot::ParentA;
                } else if (unwrappedId == donorB.phenotype.raceId &&
                           unwrappedId != donorA.phenotype.raceId) {
                    outForcedRaceParent = Core::InheritedParentSlot::ParentB;
                } else {
                    const auto overrideGroup = Engine::ResolveRaceGroup(unwrapped);
                    if (overrideGroup == donorA.phenotype.raceGroup &&
                        overrideGroup != donorB.phenotype.raceGroup) {
                        outForcedRaceParent = Core::InheritedParentSlot::ParentA;
                    } else if (overrideGroup == donorB.phenotype.raceGroup &&
                               overrideGroup != donorA.phenotype.raceGroup) {
                        outForcedRaceParent = Core::InheritedParentSlot::ParentB;
                    }
                }
            };

            if (requestedRace) {
                if (auto* unwrapped = UnwrapMortalSynthesisRace(requestedRace, targetSex)) {
                    outTargetRace = unwrapped;
                    matchParentFromUnwrapped(unwrapped);
                    return;
                }
            }

            const auto chimeraPlan = Core::ResolveChimeraPlan(
                donorA.phenotype.raceGroup,
                donorB.phenotype.raceGroup,
                settings.beastChimeraTier,
                Engine::QueryActiveChimeraTierAvailability(settings, targetSex),
                seed);
            if (chimeraPlan.lineage != Core::ChimeraLineageKind::None) {
                outForcedRaceParent = chimeraPlan.chosenRaceParent;
            }

            RE::TESRace* chosenRaw =
                (outForcedRaceParent == Core::InheritedParentSlot::ParentA)
                    ? donorA.race
                    : donorB.race;
            outTargetRace = UnwrapMortalSynthesisRace(chosenRaw, targetSex);
            if (!outTargetRace) {
                outForcedRaceParent =
                    (outForcedRaceParent == Core::InheritedParentSlot::ParentA)
                        ? Core::InheritedParentSlot::ParentB
                        : Core::InheritedParentSlot::ParentA;
                RE::TESRace* altRaw =
                    (outForcedRaceParent == Core::InheritedParentSlot::ParentA)
                        ? donorA.race
                        : donorB.race;
                outTargetRace = UnwrapMortalSynthesisRace(altRaw, targetSex);
            }
            if (!outTargetRace) {
                outTargetRace = ResolveTargetRace(nullptr, targetSex);
            }
        }

        void StripAgeTintLayers(std::vector<State::TintLayerSpec>& tintLayers) {
            std::erase_if(tintLayers, [](const State::TintLayerSpec& l) {
                return l.semanticType == State::TintSemanticType::LaughLines ||
                       l.semanticType == State::TintSemanticType::EyeSocketLower ||
                       l.semanticType == State::TintSemanticType::Forehead;
            });
        }

        void ReportMissingChildRaceAndAbort(
            Core::MissingChildRaceReason reason,
            std::string_view callerLabel) {
            const std::string msg =
                Engine::ChildRaceCatalog::FormatMissingChildPackMessage(reason);
            const std::string effectiveMsg = msg.empty()
                ? "MORWHA Kid: Failed to resolve an installed mortal child race for requested ancestry."
                : msg;
            MORWHA_LOG_WARN("{}: {}", callerLabel, effectiveMsg);
            if (auto* console = RE::ConsoleLog::GetSingleton()) {
                console->Print("%s", effectiveMsg.c_str());
            }
        }

        [[nodiscard]] std::optional<Foundation::RgbColor> ResolveSpecEarHairTint(
            const State::DynamicNpcSpec& spec) noexcept {
            return Core::ResolveChimeraEarHairTint(
                spec.hybridSkinId,
                spec.skinColor,
                spec.beastTailKind == State::BeastTailKind::Khajiit,
                spec.tailColor);
        }

        [[nodiscard]] std::shared_ptr<const std::vector<float>> ResolveSpecEarMorphDeltas(
            const State::DynamicNpcSpec& spec) {
            auto* primaryRace = Engine::ResolvePluginForm<RE::TESRace>(spec.raceRef);
            if (!primaryRace) {
                return nullptr;
            }
            Foundation::TopologyPool activeTopo =
                (spec.topology == Foundation::TopologyPool::HighPolyHead)
                    ? Foundation::TopologyPool::HighPolyHead
                    : Foundation::TopologyPool::Vanilla;
            if (activeTopo == Foundation::TopologyPool::HighPolyHead &&
                Engine::HeadPartPoolIndexer::GetSingleton().SelectPreferredTopology(
                    primaryRace, spec.sex) != Foundation::TopologyPool::HighPolyHead) {
                activeTopo = Foundation::TopologyPool::Vanilla;
            }

            std::vector<float> deltas;
            if (!spec.secondaryRaceRef.IsEmpty()) {
                if (auto* secondaryRace = Engine::ResolvePluginForm<RE::TESRace>(spec.secondaryRaceRef);
                    secondaryRace && primaryRace != secondaryRace) {
                    const Foundation::Seed64 earSeed = spec.earMorphSeed.value_or(spec.seed);
                    deltas = Engine::TriProjectorCache::GetSingleton().ComputeSpecCrossRaceEarDeltas(
                        primaryRace, secondaryRace, spec.sex, activeTopo, earSeed);
                }
            }

            if (spec.ageBracket == Foundation::AgeBracket::Child ||
                Engine::IsEffectiveChildRace(primaryRace)) {
                auto mouthDeltas =
                    Engine::TriProjectorCache::GetSingleton().ComputeSpecJuvenileMouthNeutralizationDeltas(
                        primaryRace, spec.sex, activeTopo);
                if (!mouthDeltas.empty()) {
                    if (deltas.empty()) {
                        deltas = std::move(mouthDeltas);
                    } else if (deltas.size() == mouthDeltas.size()) {
                        for (std::size_t i = 0u; i < deltas.size(); ++i) {
                            deltas[i] += mouthDeltas[i];
                        }
                    }
                }
            } else {
                if (spec.sex == Foundation::Sex::Female) {
                    const float modeScale =
                        (spec.donorMode == Foundation::DonorMode::ZeroDonorProcedural) ? 1.0f : 0.55f;
                    auto quantMorph = [&](std::size_t idx) noexcept -> std::uint64_t {
                        const float v = std::isfinite(spec.faceMorphs.morphs[idx])
                                            ? std::clamp(spec.faceMorphs.morphs[idx], -1.0f, 1.0f)
                                            : 0.0f;
                        const auto q = static_cast<std::int64_t>(std::llround(v * 1000.0f));
                        return static_cast<std::uint64_t>(q & 0xFFFFll);
                    };
                    const std::uint64_t jawChinMix =
                        (quantMorph(2u) << 48u) | (quantMorph(3u) << 32u) |
                        (quantMorph(14u) << 16u) | quantMorph(15u);
                    const Foundation::Seed64 contourSeed{
                        SplitMix64(spec.seed.raw() ^ jawChinMix)
                    };
                    auto contourDeltas =
                        Engine::TriProjectorCache::GetSingleton().ComputeSpecAdultFemaleContourDeltas(
                            primaryRace, spec.sex, activeTopo, contourSeed, modeScale);
                    if (!contourDeltas.empty()) {
                        if (deltas.empty()) {
                            deltas = std::move(contourDeltas);
                        } else if (deltas.size() == contourDeltas.size()) {
                            for (std::size_t i = 0u; i < deltas.size(); ++i) {
                                deltas[i] += contourDeltas[i];
                            }
                        }
                    }
                }
                auto lipDeltas =
                    Engine::TriProjectorCache::GetSingleton().ComputeSpecInheritedLipSculptDeltas(
                        primaryRace, spec.sex, activeTopo, spec.lipSculptResidual);
                if (!lipDeltas.empty()) {
                    if (deltas.empty()) {
                        deltas = std::move(lipDeltas);
                    } else if (deltas.size() == lipDeltas.size()) {
                        for (std::size_t i = 0u; i < deltas.size(); ++i) {
                            deltas[i] += lipDeltas[i];
                        }
                    }
                }
            }

            if (deltas.empty()) {
                return nullptr;
            }
            return std::make_shared<const std::vector<float>>(std::move(deltas));
        }

    }  // namespace

    SynthesisCoordinator& SynthesisCoordinator::GetSingleton() noexcept {
        static SynthesisCoordinator instance;
        return instance;
    }

    void SynthesisCoordinator::OnDataLoaded() noexcept {
        const auto tDataLoadedStart = std::chrono::steady_clock::now();
        auto elapsedMsSince = [](std::chrono::steady_clock::time_point start) noexcept {
            return std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count();
        };

        (void)ReloadSettingsFromIni();
        auto& dpf = Engine::DpfClient::GetSingleton();
        dpf.InitializeAtDataLoaded();
        Engine::Mortal3dSyncService::GetSingleton().RegisterEventSink();

        const auto tHeadPartsStart = std::chrono::steady_clock::now();
        Engine::HeadPartPoolIndexer::GetSingleton().BuildIndex(dpf.IsSmpLoaded());
        const auto headPartsMs = elapsedMsSince(tHeadPartsStart);

        const auto tChildRacesStart = std::chrono::steady_clock::now();
        Engine::ChildRaceCatalog::GetSingleton().InitializeAtDataLoaded();
        const auto childRacesMs = elapsedMsSince(tChildRacesStart);

        const auto tChimeraStart = std::chrono::steady_clock::now();
        Engine::ChimeraAccessoryCatalog::GetSingleton().InitializeAtDataLoaded();
        const auto chimeraMs = elapsedMsSince(tChimeraStart);

        Engine::MortalHeritageKeywordService::GetSingleton().InitializeAtDataLoaded();

        const auto tHybridSkinsStart = std::chrono::steady_clock::now();
        Engine::HybridSkinService::GetSingleton().InitializeAtDataLoaded(GetSettings());
        const auto hybridSkinsMs = elapsedMsSince(tHybridSkinsStart);

        Engine::FaceAnchorCatalog::GetSingleton().LoadCatalog();

        const std::filesystem::path registryPath(State::kDefaultRegistryPath);
        auto loadRes = State::LoadRegistrySafe(registryPath);
        if (!loadRes.ok) {
            registryCorrupt_.store(true, std::memory_order_release);
            MORWHA_LOG_ERROR(
                "SynthesisCoordinator: Failed to load '{}' ({}); writes disabled to protect registry",
                registryPath.string(),
                loadRes.error);
        } else {
            registryCorrupt_.store(false, std::memory_order_release);
            if (loadRes.recoveredFromBackup) {
                MORWHA_LOG_WARN(
                    "SynthesisCoordinator: Recovered {} NPC spec(s) from backup ({}); repairing primary '{}'",
                    loadRes.specs.size(),
                    loadRes.error,
                    registryPath.string());
                std::string repairErr;
                if (!State::SaveRegistryAtomic(registryPath, loadRes.specs, &repairErr)) {
                    MORWHA_LOG_ERROR(
                        "SynthesisCoordinator: Failed to repair primary registry '{}': {}",
                        registryPath.string(),
                        repairErr);
                }
            }
        }

        {
            std::lock_guard lock(registryMutex_);
            specs_ = std::move(loadRes.specs);
            hydratedNpcToSlotKey_.clear();
        }

        const auto tGcStart = std::chrono::steady_clock::now();
        if (!registryCorrupt_.load(std::memory_order_acquire)) {
            (void)RunGarbageCollection(/*includeCrossSaveScan=*/true);
        }
        const auto gcMs = elapsedMsSince(tGcStart);

        std::vector<State::DynamicNpcSpec> specsToHydrate;
        {
            std::lock_guard lock(registryMutex_);
            bool healedMismatchedChildAge = false;
            for (auto& spec : specs_) {
                if (spec.ageBracket != Foundation::AgeBracket::Child) {
                    continue;
                }
                auto* resolvedRace = Engine::ResolvePluginForm<RE::TESRace>(spec.raceRef);
                if (!resolvedRace || Engine::IsEffectiveChildRace(resolvedRace)) {
                    continue;
                }
                MORWHA_LOG_WARN(
                    "SynthesisCoordinator: Self-healing legacy AgeBracket::Child on non-child race {:08X} ('{}') for '{}' -> YoungAdult",
                    resolvedRace->GetFormID(),
                    resolvedRace->GetFormEditorID() ? resolvedRace->GetFormEditorID() : "",
                    spec.slotKey);
                spec.ageBracket = Foundation::AgeBracket::YoungAdult;
                if (Engine::HeadPartPoolIndexer::EqualsCaseInsensitive(
                        spec.voiceTypeRef.plugin, "Skyrim.esm") &&
                    (spec.voiceTypeRef.localId == 0x013AE8u ||
                     spec.voiceTypeRef.localId == 0x013AE9u)) {
                    spec.voiceTypeRef = {};
                }
                if (Engine::HeadPartPoolIndexer::EqualsCaseInsensitive(
                        spec.npcClassRef.plugin, "Skyrim.esm") &&
                    spec.npcClassRef.localId == 0x013279u) {
                    spec.npcClassRef = {};
                }
                if ((Engine::HeadPartPoolIndexer::EqualsCaseInsensitive(
                         spec.defaultOutfitRef.plugin, "Skyrim.esm") &&
                     (spec.defaultOutfitRef.localId == 0x06D92Eu ||
                      spec.defaultOutfitRef.localId == 0x0958ACu ||
                      spec.defaultOutfitRef.localId == 0x0958C1u)) ||
                    (Engine::HeadPartPoolIndexer::EqualsCaseInsensitive(
                         spec.defaultOutfitRef.plugin, "HearthFires.esm") &&
                     (spec.defaultOutfitRef.localId == 0x000C4Cu ||
                      spec.defaultOutfitRef.localId == 0x000C4Du))) {
                    spec.defaultOutfitRef = {};
                }
                healedMismatchedChildAge = true;
            }
            if (healedMismatchedChildAge && !registryCorrupt_.load(std::memory_order_acquire)) {
                std::string healErr;
                if (!State::SaveRegistryAtomic(registryPath, specs_, &healErr)) {
                    MORWHA_LOG_ERROR(
                        "SynthesisCoordinator: Failed saving self-healed registry '{}': {}",
                        registryPath.string(),
                        healErr);
                }
            }
            specsToHydrate = specs_;
        }

        const auto tHydrateStart = std::chrono::steady_clock::now();
        if (dpf.IsDpfAvailable() && !registryCorrupt_.load(std::memory_order_acquire)) {
            const std::size_t hydratedCount =
                HydrateAndRegisterPersistedSpecs(specsToHydrate, "kDataLoaded");
            MORWHA_LOG_INFO(
                "SynthesisCoordinator: Recovered and hydrated {}/{} persisted dynamic NPC(s) at kDataLoaded",
                hydratedCount,
                specsToHydrate.size());
        }

        const auto hydrateMs = elapsedMsSince(tHydrateStart);
        ready_.store(true, std::memory_order_release);
        Engine::BackgroundPrewarmService::GetSingleton().StartAtDataLoaded();
        const auto totalDataLoadedMs = elapsedMsSince(tDataLoadedStart);
        MORWHA_LOG_INFO(
            "SynthesisCoordinator: Ready (version={}, kDataLoaded={} ms [headParts={} ms, childRaces={} ms, chimera={} ms, hybridSkins={} ms, gc={} ms, hydrate={} ms])",
            Engine::GetInstalledModVersion(),
            totalDataLoadedMs,
            headPartsMs,
            childRacesMs,
            chimeraMs,
            hybridSkinsMs,
            gcMs,
            hydrateMs);
    }

    std::size_t SynthesisCoordinator::HydrateAndRegisterPersistedSpecs(
        std::span<const State::DynamicNpcSpec> specsToHydrate,
        std::string_view contextLabel) noexcept {
        auto& dpf = Engine::DpfClient::GetSingleton();
        std::size_t hydratedCount = 0u;
        for (const auto& spec : specsToHydrate) {
            const auto slot = dpf.AcquireOrRecoverNpcSlot(spec.slotKey);
            if (!slot || !slot->npc) {
                MORWHA_LOG_ERROR(
                    "SynthesisCoordinator: Could not recover DPF slot for '{}' ({})",
                    spec.slotKey,
                    contextLabel);
                continue;
            }
            if (!Engine::HydrateTesNpc(slot->npc, spec, /*isMidSession=*/false)) {
                MORWHA_LOG_ERROR(
                    "SynthesisCoordinator: Failed to hydrate TESNPC {:08X} ('{}', {})",
                    slot->npc->GetFormID(),
                    spec.slotKey,
                    contextLabel);
                continue;
            }
            {
                std::lock_guard lock(registryMutex_);
                hydratedNpcToSlotKey_[slot->npc->GetFormID()] = spec.slotKey;
            }
            Engine::Mortal3dSyncService::GetSingleton().RegisterHydratedNpc(
                slot->npc->GetFormID(),
                spec.slotKey,
                spec.hairColor,
                Foundation::RgbColor{
                    slot->npc->bodyTintColor.red,
                    slot->npc->bodyTintColor.green,
                    slot->npc->bodyTintColor.blue
                },
                spec.tailColor,
                spec.hornColor,
                ResolveSpecEarHairTint(spec),
                ResolveSpecEarMorphDeltas(spec));
            ++hydratedCount;
        }
        return hydratedCount;
    }

    void SynthesisCoordinator::OnSessionRevert() noexcept {
        Engine::Mortal3dSyncService::GetSingleton().ClearPendingOnRevert();
        if (!IsReady()) {
            return;
        }
        if (needsPostRevertRehydration_.exchange(true, std::memory_order_acq_rel)) {
            return;
        }
        State::BumpSessionEpoch("SessionRevert");
        std::vector<std::uint32_t> hydratedNpcIds;
        {
            std::lock_guard lock(registryMutex_);
            hydratedNpcIds.reserve(hydratedNpcToSlotKey_.size());
            for (const auto& [npcId, slotKey] : hydratedNpcToSlotKey_) {
                (void)slotKey;
                hydratedNpcIds.push_back(npcId);
            }
        }
        for (const std::uint32_t npcId : hydratedNpcIds) {
            if (auto* npc = RE::TESForm::LookupByID<RE::TESNPC>(npcId)) {
                Engine::ScrubDynamicPointersFromHydratedNpc(npc);
            }
        }
        Engine::ClearHydratorRuntimeCachesOnRevert();
        Engine::ChimeraAccessoryCatalog::GetSingleton().ClearRuntimeFormsOnRevert();
        Engine::HybridSkinService::GetSingleton().ClearRuntimeFormsOnRevert();
        if (!registryCorrupt_.load(std::memory_order_acquire)) {
            (void)PurgeUncommittedSpecs();
        }
    }

    void SynthesisCoordinator::RehydratePersistedSpecsAfterRevert() noexcept {
        if (!IsReady() || !needsPostRevertRehydration_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
        auto& dpf = Engine::DpfClient::GetSingleton();
        if (!dpf.IsDpfAvailable() || registryCorrupt_.load(std::memory_order_acquire)) {
            return;
        }

        std::vector<State::DynamicNpcSpec> specsToHydrate;
        {
            std::lock_guard lock(registryMutex_);
            specsToHydrate = specs_;
            hydratedNpcToSlotKey_.clear();
        }
        if (specsToHydrate.empty()) {
            return;
        }

        const std::size_t hydratedCount =
            HydrateAndRegisterPersistedSpecs(specsToHydrate, "after revert");
        MORWHA_LOG_INFO(
            "SynthesisCoordinator: Re-hydrated {}/{} persisted dynamic NPC(s) after session revert",
            hydratedCount,
            specsToHydrate.size());
    }

    void SynthesisCoordinator::OnNewGame() noexcept {
        OnSessionRevert();
        RehydratePersistedSpecsAfterRevert();
    }

    void SynthesisCoordinator::OnPostLoadGame() noexcept {
        const bool hadRevertScrub =
            needsPostRevertRehydration_.load(std::memory_order_acquire);
        RehydratePersistedSpecsAfterRevert();

        const auto links = Serialization::ReconcileLinksOnPostLoad();
        auto& syncService = Engine::Mortal3dSyncService::GetSingleton();
        std::size_t queuedCount = 0;
        std::size_t deferredOffCellCount = 0;
        for (const auto& link : links) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(link.actorRefId.raw());
            if (actor && !actor->IsDeleted() && !actor->IsDisabled()) {
                (void)Engine::EnforceLiveChildPelvisSafety(actor);
                const bool loaded3d = actor->Is3DLoaded();
                const void* prevFace =
                    (hadRevertScrub && loaded3d)
                        ? static_cast<const void*>(actor->GetFaceNodeSkinned())
                        : nullptr;
                if (hadRevertScrub && loaded3d) {
                    actor->DoReset3D(true);
                }
                if (syncService.QueueActor3dSync(
                        actor,
                        /*reset3dOnFirstLoad=*/hadRevertScrub && !loaded3d,
                        prevFace)) {
                    ++queuedCount;
                } else {
                    ++deferredOffCellCount;
                }
            }
        }
        if (!links.empty()) {
            MORWHA_LOG_INFO(
                "SynthesisCoordinator: PostLoad reconciled {} mortal link(s), queued {} 3D sync(s) ({} off-cell deferred)",
                links.size(),
                queuedCount,
                deferredOffCellCount);
        }
    }

    bool SynthesisCoordinator::IsReady() const noexcept {
        return ready_.load(std::memory_order_acquire);
    }

    std::string SynthesisCoordinator::GetVersion() const {
        return std::string(Engine::GetInstalledModVersion());
    }

    std::size_t SynthesisCoordinator::GetRegisteredSpecCount() const {
        std::lock_guard lock(registryMutex_);
        return specs_.size();
    }

    Engine::SynthesisSettings SynthesisCoordinator::GetSettings() const {
        std::lock_guard lock(settingsMutex_);
        return settings_;
    }

    void SynthesisCoordinator::SetSettings(const Engine::SynthesisSettings& settings) {
        std::lock_guard lock(settingsMutex_);
        settings_ = settings;
    }

    bool SynthesisCoordinator::ReloadSettingsFromIni() {
        const auto iniRes = State::LoadOrCreateMorwhaIni(State::kDefaultMorwhaIniPath);
        if (!iniRes.ok) {
            MORWHA_LOG_ERROR(
                "SynthesisCoordinator: Failed to load/create '{}': {}",
                State::kDefaultMorwhaIniPath,
                iniRes.error);
            return false;
        }

        const Engine::SynthesisSettings parsed = Engine::SynthesisSettingsFromIni(iniRes.settings);
        {
            std::lock_guard lock(settingsMutex_);
            settings_ = parsed;
        }
        Engine::HybridSkinService::GetSingleton().UpdateSettings(parsed);

        MORWHA_LOG_INFO(
            "SynthesisCoordinator: {} '{}' (warnings={}, makeup={:.2f} [lip={:.2f},liner={:.2f},blush={:.2f},shadow={:.2f}], chimeraTier={}, hybridSkins={}({}), khajiit=[eyes={},ears={},teeth={},tails={},hyb={}], argonian=[eyes={},horns={},teeth={},tails={},hyb={}])",
            iniRes.createdDefault ? "Created default INI" : "Loaded INI",
            State::kDefaultMorwhaIniPath,
            iniRes.warningCount,
            parsed.makeup.intensity,
            parsed.makeup.lipOpacityScale,
            parsed.makeup.eyelinerOpacityScale,
            parsed.makeup.blushOpacityScale,
            parsed.makeup.eyeshadowOpacityScale,
            static_cast<unsigned>(parsed.beastChimeraTier),
            parsed.enableGeneratedHybridSkins,
            State::GeneratedSkinResolutionToString(parsed.generatedSkinResolution),
            parsed.khajiitTier2.enableEyes,
            parsed.khajiitTier2.enableHeadFeature,
            parsed.khajiitTier2.enableTeeth,
            parsed.khajiitTier2.enableTails,
            parsed.khajiitTier2.enableHybridSkin,
            parsed.argonianTier2.enableEyes,
            parsed.argonianTier2.enableHeadFeature,
            parsed.argonianTier2.enableTeeth,
            parsed.argonianTier2.enableTails,
            parsed.argonianTier2.enableHybridSkin);
        return true;
    }

    Foundation::Seed64 SynthesisCoordinator::NextSeed() noexcept {
        std::lock_guard lock(registryMutex_);
        const auto nowTicks = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        std::uint64_t rawSeed = SplitMix64(nowTicks ^ (++seedCounter_));
        if (rawSeed == 0) {
            rawSeed = 0x123456789ABCDEFull;
        }
        return Foundation::Seed64{ rawSeed };
    }

    bool SynthesisCoordinator::ReserveSlotKeyAndSeed(
        std::string_view keyPrefix,
        Foundation::Seed64 explicitSeed,
        std::string& outSlotKey,
        Foundation::Seed64& outSeed) {
        {
            std::lock_guard lock(registryMutex_);
            auto keyExists = [&](std::string_view candidate) {
                return std::ranges::any_of(specs_, [&](const auto& existing) {
                    return existing.slotKey == candidate;
                });
            };
            do {
                outSlotKey = std::format("{}_{:04}", keyPrefix, nextSlotIndex_++);
            } while (keyExists(outSlotKey));
        }

        outSeed = explicitSeed.IsNull() ? NextSeed() : explicitSeed;
        return true;
    }

    MortalSpawnOutcome SynthesisCoordinator::PersistHydrateAndSpawn(
        const State::DynamicNpcSpec& spec,
        RE::TESRace* resolvedRace,
        RE::Actor* anchor,
        Foundation::FormRawId donorARefId,
        Foundation::FormRawId donorBRefId) {
        MortalSpawnOutcome outcome{};
        const auto tPersistStart = std::chrono::steady_clock::now();
        State::DynamicNpcSpec stagedSpec = spec;
        stagedSpec.committed = false;

        std::string valErr;
        if (!State::ValidateDynamicNpcSpec(stagedSpec, &valErr)) {
            MORWHA_LOG_ERROR(
                "PersistHydrateAndSpawn: Spec '{}' failed validation: {}",
                stagedSpec.slotKey,
                valErr);
            return outcome;
        }

        const auto tDpfStart = std::chrono::steady_clock::now();
        auto& dpf = Engine::DpfClient::GetSingleton();
        const auto slot = dpf.AcquireOrRecoverNpcSlot(stagedSpec.slotKey);
        const double dpfMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tDpfStart).count();
        if (!slot || !slot->npc) {
            MORWHA_LOG_ERROR("PersistHydrateAndSpawn: Failed to reserve DPF slot for '{}'", stagedSpec.slotKey);
            return outcome;
        }

        const auto tSaveStart = std::chrono::steady_clock::now();
        {
            std::lock_guard lock(registryMutex_);
            const bool duplicate = std::ranges::any_of(specs_, [&](const auto& existing) {
                return existing.slotKey == stagedSpec.slotKey;
            });
            if (duplicate) {
                MORWHA_LOG_ERROR("PersistHydrateAndSpawn: SlotKey collision for '{}'", stagedSpec.slotKey);
                return outcome;
            }

            specs_.push_back(stagedSpec);
            std::string saveErr;
            if (!State::SaveRegistryAtomic(State::kDefaultRegistryPath, specs_, &saveErr)) {
                specs_.pop_back();
                (void)dpf.ReleaseNpcSlot(stagedSpec.slotKey);
                MORWHA_LOG_ERROR(
                    "PersistHydrateAndSpawn: Failed to persist '{}' atomically: {}",
                    stagedSpec.slotKey,
                    saveErr);
                return outcome;
            }
        }
        const double saveJsonMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tSaveStart).count();

        auto rollbackStagedSpec = [&]() {
            {
                std::lock_guard lock(registryMutex_);
                std::erase_if(specs_, [&](const auto& existing) {
                    return existing.slotKey == stagedSpec.slotKey;
                });
                std::string saveErr;
                (void)State::SaveRegistryAtomic(State::kDefaultRegistryPath, specs_, &saveErr);
                (void)dpf.ReleaseNpcSlot(stagedSpec.slotKey);
            }
            Engine::Mortal3dSyncService::GetSingleton().UnregisterHydratedNpcsBySlotKeys(
                { stagedSpec.slotKey });
        };

        const auto tHydrateStart = std::chrono::steady_clock::now();
        if (!Engine::HydrateTesNpc(slot->npc, stagedSpec, /*isMidSession=*/true)) {
            MORWHA_LOG_ERROR(
                "PersistHydrateAndSpawn: Failed to hydrate new TESNPC {:08X} ('{}')",
                slot->npc->GetFormID(),
                stagedSpec.slotKey);
            rollbackStagedSpec();
            return outcome;
        }
        const double hydrateMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tHydrateStart).count();
        {
            std::lock_guard lock(registryMutex_);
            hydratedNpcToSlotKey_[slot->npc->GetFormID()] = stagedSpec.slotKey;
        }

        const auto tEarStart = std::chrono::steady_clock::now();
        auto earDeltas = ResolveSpecEarMorphDeltas(stagedSpec);
        const double earDeltasMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tEarStart).count();

        Engine::Mortal3dSyncService::GetSingleton().RegisterHydratedNpc(
            slot->npc->GetFormID(),
            stagedSpec.slotKey,
            stagedSpec.hairColor,
            Foundation::RgbColor{
                slot->npc->bodyTintColor.red,
                slot->npc->bodyTintColor.green,
                slot->npc->bodyTintColor.blue
            },
            stagedSpec.tailColor,
            stagedSpec.hornColor,
            ResolveSpecEarHairTint(stagedSpec),
            std::move(earDeltas));

        const auto tPlaceStart = std::chrono::steady_clock::now();
        RE::Actor* spawned = Engine::SpawnHydratedMortalAtAnchor(
            slot->npc, *slot, stagedSpec, anchor, stagedSpec.forcePersist, donorARefId, donorBRefId);
        const double placeAtMeMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tPlaceStart).count();
        if (!spawned) {
            rollbackStagedSpec();
            return outcome;
        }

        const auto tSyncLiveStart = std::chrono::steady_clock::now();
        Engine::SyncLiveActorFromSpec(spawned, slot->npc, stagedSpec, /*refreshOutfit=*/false);
        const double syncLiveMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tSyncLiveStart).count();
        const double persistTotalMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tPersistStart).count();
        MORWHA_LOG_DEBUG(
            "SpawnTiming[PersistHydrateAndSpawn]: key='{}' total={:.1f}ms (dpf={:.1f}, saveJson={:.1f}, hydrate={:.1f}, earDeltas={:.1f}, placeAtMe={:.1f}, syncLive={:.1f})",
            stagedSpec.slotKey,
            persistTotalMs,
            dpfMs,
            saveJsonMs,
            hydrateMs,
            earDeltasMs,
            placeAtMeMs,
            syncLiveMs);

        if (auto* console = RE::ConsoleLog::GetSingleton()) {
            console->Print(
                "MORWHA: Spawned '%s' (Actor %08X, Base %08X, key '%s')",
                stagedSpec.displayName.c_str(),
                spawned->GetFormID(),
                slot->npc->GetFormID(),
                stagedSpec.slotKey.c_str());
        }

        outcome.actor = spawned;
        outcome.baseNpc = slot->npc;
        outcome.resolvedRace = resolvedRace;
        outcome.resolvedSex = stagedSpec.sex;
        outcome.resolvedAgeBracket = stagedSpec.ageBracket;
        outcome.slotKey = stagedSpec.slotKey;
        return outcome;
    }

    MortalSpawnOutcome SynthesisCoordinator::SpawnMortal(const MortalSpawnRequest& request) {
        MortalSpawnOutcome empty{};
        RehydratePersistedSpecsAfterRevert();
        if (!ValidateSpawnPreconditions(
                "SpawnMortal",
                IsReady(),
                registryCorrupt_.load(std::memory_order_acquire),
                request.anchor)) {
            return empty;
        }

        const auto tSpawnStart = std::chrono::steady_clock::now();
        const Engine::VfsReadCounters vfsBefore = Engine::SnapshotVfsReadCounters();
        double extractDonorsMs = 0.0;
        double buildSpecMs = 0.0;

        const auto settings = GetSettings();
        const bool wantChild = (request.ageBracket == Foundation::AgeBracket::Child);
        std::optional<State::DynamicNpcSpec> specOpt;
        RE::TESRace* targetRace = nullptr;
        Foundation::FormRawId donorARefId{};
        Foundation::FormRawId donorBRefId{};

        if (request.donorMode == Foundation::DonorMode::ZeroDonorProcedural) {
            const Foundation::Seed64 seed = request.seed.IsNull() ? NextSeed() : request.seed;
            const Foundation::Sex targetSex = ResolveTargetSex(request.sexInt, seed, /*allowRandom=*/true);
            if (wantChild) {
                Core::MissingChildRaceReason missingReason = Core::MissingChildRaceReason::None;
                targetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveSingleChildRace(
                    request.raceOverride ? request.raceOverride : request.anchor->GetRace(),
                    targetSex,
                    seed,
                    &missingReason);
                if (!targetRace) {
                    ReportMissingChildRaceAndAbort(missingReason, "SpawnMortal(ZeroDonor/Child)");
                    return empty;
                }
            } else {
                targetRace = ResolveTargetRace(
                    request.raceOverride ? request.raceOverride : request.anchor->GetRace(), targetSex);
                if (!targetRace) {
                    MORWHA_LOG_ERROR("SpawnMortal(ZeroDonor): Failed to resolve any playable FaceGen race");
                    return empty;
                }
            }

            const std::string prefix = SanitizeSlotKeyPrefix(
                request.slotKeyPrefix, wantChild ? "child_mortal" : "test_mortal");
            std::string slotKey;
            Foundation::Seed64 reservedSeed{};
            (void)ReserveSlotKeyAndSeed(prefix, seed, slotKey, reservedSeed);

            const std::string resolvedName = !request.displayName.empty()
                ? request.displayName
                : (wantChild ? "Child Mortal" : "Test Mortal");
            const auto tBuildStart = std::chrono::steady_clock::now();
            specOpt = Engine::BuildZeroDonorSpec(
                slotKey, resolvedName, targetRace, targetSex, reservedSeed, settings, request.ageBracket);
            buildSpecMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tBuildStart).count();
        } else if (request.donorMode == Foundation::DonorMode::OneDonorRelative) {
            if (!request.donorA) {
                MORWHA_LOG_ERROR("SpawnMortal(OneDonor): donorA is null");
                return empty;
            }
            const auto tDonorStart = std::chrono::steady_clock::now();
            const auto donorOpt = ExtractDonorFromForm(request.donorA);
            extractDonorsMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tDonorStart).count();
            if (!donorOpt) {
                MORWHA_LOG_ERROR(
                    "SpawnMortal(OneDonor): Failed to extract phenotype from donor {:08X}",
                    request.donorA->GetFormID());
                return empty;
            }

            const Foundation::Seed64 seed = request.seed.IsNull() ? NextSeed() : request.seed;
            const Foundation::Sex targetSex = ResolveTargetSex(request.sexInt, seed, /*allowRandom=*/true);
            if (wantChild) {
                Core::MissingChildRaceReason missingReason = Core::MissingChildRaceReason::None;
                targetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveSingleChildRace(
                    request.raceOverride ? request.raceOverride : donorOpt->race,
                    targetSex,
                    seed,
                    &missingReason);
                if (!targetRace) {
                    ReportMissingChildRaceAndAbort(missingReason, "SpawnMortal(OneDonor/Child)");
                    return empty;
                }
            } else {
                targetRace = request.raceOverride
                                 ? UnwrapMortalSynthesisRace(request.raceOverride, targetSex)
                                 : nullptr;
                if (!targetRace) {
                    targetRace = UnwrapMortalSynthesisRace(donorOpt->race, targetSex);
                }
                if (!targetRace) {
                    targetRace = ResolveTargetRace(nullptr, targetSex);
                }
                if (!targetRace) {
                    MORWHA_LOG_ERROR("SpawnMortal(OneDonor): Failed to resolve any playable FaceGen race");
                    return empty;
                }
            }

            const std::string prefix = SanitizeSlotKeyPrefix(
                request.slotKeyPrefix, wantChild ? "child_relative" : "relative_mortal");
            std::string slotKey;
            Foundation::Seed64 reservedSeed{};
            (void)ReserveSlotKeyAndSeed(prefix, seed, slotKey, reservedSeed);

            const std::string resolvedName = !request.displayName.empty()
                ? request.displayName
                : (wantChild ? "Relative Child" : "Relative Mortal");
            const auto tBuildStart = std::chrono::steady_clock::now();
            specOpt = Engine::BuildOneDonorRelativeSpec(
                slotKey,
                resolvedName,
                *donorOpt,
                targetRace,
                targetSex,
                reservedSeed,
                settings,
                request.ageBracket);
            buildSpecMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tBuildStart).count();
            if (specOpt) {
                PopulateDonorProvenanceFromForm(
                    request.donorA, *donorOpt, specOpt->donorARef, specOpt->donorASlotKey, donorARefId);
                MORWHA_LOG_INFO(
                    "SpawnRelativeMortal: '{}' donor={:08X} -> targetRace={:08X}, sex={}, age={}, height={:.3f}, donorH={:.3f}, skin=({},{},{}), hair=({},{},{}), live3dHair={}, donorTier={}",
                    specOpt->slotKey,
                    request.donorA->GetFormID(),
                    targetRace->GetFormID(),
                    static_cast<unsigned>(targetSex),
                    static_cast<unsigned>(specOpt->ageBracket),
                    specOpt->height,
                    donorOpt->phenotype.height,
                    specOpt->skinColor.r,
                    specOpt->skinColor.g,
                    specOpt->skinColor.b,
                    specOpt->hairColor.r,
                    specOpt->hairColor.g,
                    specOpt->hairColor.b,
                    donorOpt->extractedLive3dHairShader,
                    static_cast<unsigned>(donorOpt->extractionTier));
            }
        } else {
            if (!request.donorA || !request.donorB || request.donorA == request.donorB) {
                MORWHA_LOG_ERROR("SpawnMortal(TwoDonor): Requires two distinct non-null parent forms");
                return empty;
            }
            const auto tDonorStart = std::chrono::steady_clock::now();
            const auto donorAOpt = ExtractDonorFromForm(request.donorA);
            const auto donorBOpt = ExtractDonorFromForm(request.donorB);
            extractDonorsMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tDonorStart).count();
            if (!donorAOpt || !donorBOpt) {
                MORWHA_LOG_ERROR(
                    "SpawnMortal(TwoDonor): Failed to extract donor phenotypes (donorA={}, donorB={})",
                    donorAOpt.has_value(),
                    donorBOpt.has_value());
                return empty;
            }

            const Foundation::Seed64 seed = request.seed.IsNull() ? NextSeed() : request.seed;
            const Foundation::Sex targetSex = ResolveTargetSex(request.sexInt, seed, /*allowRandom=*/true);
            Core::InheritedParentSlot forcedRaceParent{};
            if (wantChild) {
                const auto chimeraPlan = Core::ResolveChimeraPlan(
                    donorAOpt->phenotype.raceGroup,
                    donorBOpt->phenotype.raceGroup,
                    settings.beastChimeraTier,
                    Engine::QueryActiveChimeraTierAvailability(settings, targetSex, /*isJuvenileTarget=*/true),
                    seed);
                Core::MissingChildRaceReason missingReason = Core::MissingChildRaceReason::None;
                targetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveTwoDonorChildRace(
                    donorAOpt->race,
                    donorBOpt->race,
                    request.raceOverride,
                    chimeraPlan.effectiveTier,
                    targetSex,
                    seed,
                    forcedRaceParent,
                    &missingReason);
                if (!targetRace) {
                    ReportMissingChildRaceAndAbort(missingReason, "SpawnMortal(TwoDonor/Child)");
                    return empty;
                }
            } else {
                AssignTwoDonorTargetRace(
                    request.raceOverride,
                    *donorAOpt,
                    *donorBOpt,
                    targetSex,
                    seed,
                    settings,
                    targetRace,
                    forcedRaceParent);
                if (!targetRace) {
                    MORWHA_LOG_ERROR("SpawnMortal(TwoDonor): Failed to resolve any playable FaceGen race");
                    return empty;
                }
            }

            const std::string prefix = SanitizeSlotKeyPrefix(
                request.slotKeyPrefix, wantChild ? "child_offspring" : "offspring_mortal");
            std::string slotKey;
            Foundation::Seed64 reservedSeed{};
            (void)ReserveSlotKeyAndSeed(prefix, seed, slotKey, reservedSeed);

            const std::string resolvedName = !request.displayName.empty()
                ? request.displayName
                : (wantChild ? "Offspring Child" : "Offspring Mortal");
            const auto tBuildStart = std::chrono::steady_clock::now();
            specOpt = Engine::BuildTwoDonorOffspringSpec(
                slotKey,
                resolvedName,
                *donorAOpt,
                *donorBOpt,
                targetRace,
                forcedRaceParent,
                targetSex,
                reservedSeed,
                settings,
                request.ageBracket);
            buildSpecMs =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tBuildStart).count();
            if (specOpt) {
                PopulateDonorProvenanceFromForm(
                    request.donorA, *donorAOpt, specOpt->donorARef, specOpt->donorASlotKey, donorARefId);
                PopulateDonorProvenanceFromForm(
                    request.donorB, *donorBOpt, specOpt->donorBRef, specOpt->donorBSlotKey, donorBRefId);
                MORWHA_LOG_INFO(
                    "SpawnOffspringMortal: '{}' parents=({:08X},{:08X}) -> targetRace={:08X}, sex={}, age={}, height={:.3f}, donorH=({:.3f}/{:.3f}), skin=({},{},{}), hair=({},{},{}), live3dHair=({}/{}), donorTiers=({}/{})",
                    specOpt->slotKey,
                    request.donorA->GetFormID(),
                    request.donorB->GetFormID(),
                    targetRace->GetFormID(),
                    static_cast<unsigned>(targetSex),
                    static_cast<unsigned>(specOpt->ageBracket),
                    specOpt->height,
                    donorAOpt->phenotype.height,
                    donorBOpt->phenotype.height,
                    specOpt->skinColor.r,
                    specOpt->skinColor.g,
                    specOpt->skinColor.b,
                    specOpt->hairColor.r,
                    specOpt->hairColor.g,
                    specOpt->hairColor.b,
                    donorAOpt->extractedLive3dHairShader,
                    donorBOpt->extractedLive3dHairShader,
                    static_cast<unsigned>(donorAOpt->extractionTier),
                    static_cast<unsigned>(donorBOpt->extractionTier));
            }
        }

        if (!specOpt) {
            MORWHA_LOG_ERROR("SpawnMortal: Spec synthesis failed");
            return empty;
        }

        specOpt->forcePersist = request.forcePersist;
        ApplyMortalOverridesToSpec(*specOpt, request.archetype, request.ai, request.stats);

        const auto tPersistCallStart = std::chrono::steady_clock::now();
        auto outcome = PersistHydrateAndSpawn(*specOpt, targetRace, request.anchor, donorARefId, donorBRefId);
        const auto tSpawnEnd = std::chrono::steady_clock::now();
        const double persistSpawnMs =
            std::chrono::duration<double, std::milli>(tSpawnEnd - tPersistCallStart).count();
        const double spawnTotalMs =
            std::chrono::duration<double, std::milli>(tSpawnEnd - tSpawnStart).count();
        const Engine::VfsReadCounters vfsAfter = Engine::SnapshotVfsReadCounters();
        MORWHA_LOG_INFO(
            "SpawnTiming[SpawnMortal]: key='{}' mode={} age={} total={:.1f}ms (extractDonors={:.1f}, buildSpec={:.1f}, persistSpawn={:.1f}, vfs=[full={}, hdr={}, slice={}, bsaDrains={}, drainedKB={:.1f}])",
            specOpt->slotKey,
            static_cast<unsigned>(request.donorMode),
            static_cast<unsigned>(specOpt->ageBracket),
            spawnTotalMs,
            extractDonorsMs,
            buildSpecMs,
            persistSpawnMs,
            vfsAfter.fullReads - vfsBefore.fullReads,
            vfsAfter.headerReads - vfsBefore.headerReads,
            vfsAfter.sliceReads - vfsBefore.sliceReads,
            vfsAfter.sliceSeekFallbacks - vfsBefore.sliceSeekFallbacks,
            static_cast<double>(vfsAfter.sliceDrainedBytes - vfsBefore.sliceDrainedBytes) / 1024.0);
        return outcome;
    }

    bool SynthesisCoordinator::UpdateMortal(
        RE::Actor* targetActor,
        const MortalUpdateRequest& request) {
        RehydratePersistedSpecsAfterRevert();
        if (!ValidateSpawnPreconditions(
                "UpdateMortal",
                IsReady(),
                registryCorrupt_.load(std::memory_order_acquire),
                targetActor)) {
            return false;
        }

        const auto linkOpt = Serialization::FindActiveLinkByActor(
            Foundation::FormRawId{ targetActor->GetFormID() });
        if (!linkOpt || linkOpt->slotKey.empty()) {
            MORWHA_LOG_ERROR(
                "UpdateMortal: Actor {:08X} is not an active MORWHA spawned mortal in this save",
                targetActor->GetFormID());
            return false;
        }

        State::DynamicNpcSpec updatedSpec{};
        {
            std::lock_guard lock(registryMutex_);
            const auto it = std::ranges::find_if(specs_, [&](const auto& existing) {
                return existing.slotKey == linkOpt->slotKey;
            });
            if (it == specs_.end()) {
                MORWHA_LOG_ERROR(
                    "UpdateMortal: SlotKey '{}' for actor {:08X} not found in DynamicNPCRegistry",
                    linkOpt->slotKey,
                    targetActor->GetFormID());
                return false;
            }
            updatedSpec = *it;
        }

        const bool nameChanged =
            request.displayName.has_value() &&
            !request.displayName->empty() &&
            *request.displayName != updatedSpec.displayName;
        if (nameChanged) {
            updatedSpec.displayName = *request.displayName;
        }
        if (request.forcePersist) {
            updatedSpec.forcePersist = *request.forcePersist;
        }

        bool visualHeadDirty = false;
        if (updatedSpec.ageBracket == Foundation::AgeBracket::Child) {
            RE::TESRace* curRace = Engine::ResolvePluginForm<RE::TESRace>(updatedSpec.raceRef);
            if (!curRace) {
                curRace = targetActor->GetRace();
            }
            if (curRace && !Engine::IsEffectiveChildRace(curRace)) {
                updatedSpec.ageBracket = Foundation::AgeBracket::YoungAdult;
                if (Engine::HeadPartPoolIndexer::EqualsCaseInsensitive(
                        updatedSpec.voiceTypeRef.plugin, "Skyrim.esm") &&
                    (updatedSpec.voiceTypeRef.localId == 0x013AE8u ||
                     updatedSpec.voiceTypeRef.localId == 0x013AE9u)) {
                    updatedSpec.voiceTypeRef = {};
                }
            }
        }
        if (request.ageBracket.has_value() &&
            *request.ageBracket != Foundation::AgeBracket::Auto) {
            RE::TESRace* resolvedRace = Engine::ResolvePluginForm<RE::TESRace>(updatedSpec.raceRef);
            if (!resolvedRace) {
                resolvedRace = targetActor->GetRace();
            }
            const bool raceIsChild = resolvedRace && Engine::IsEffectiveChildRace(resolvedRace);
            if (*request.ageBracket == Foundation::AgeBracket::Child && !raceIsChild) {
                MORWHA_LOG_ERROR(
                    "UpdateMortal: Rejecting AgeBracket::Child for '{}' (actor {:08X}) on non-child race {:08X} ('{}')",
                    updatedSpec.slotKey,
                    targetActor->GetFormID(),
                    resolvedRace ? resolvedRace->GetFormID() : 0u,
                    (resolvedRace && resolvedRace->GetFormEditorID()) ? resolvedRace->GetFormEditorID() : "");
                return false;
            }
            if (*request.ageBracket != Foundation::AgeBracket::Child && raceIsChild) {
                MORWHA_LOG_ERROR(
                    "UpdateMortal: Rejecting adult AgeBracket {} for '{}' (actor {:08X}) on child race {:08X} ('{}'); use GrowUpMortal instead",
                    static_cast<unsigned>(*request.ageBracket),
                    updatedSpec.slotKey,
                    targetActor->GetFormID(),
                    resolvedRace->GetFormID(),
                    resolvedRace->GetFormEditorID() ? resolvedRace->GetFormEditorID() : "");
                return false;
            }
            const auto* faceRelated =
                resolvedRace ? Engine::ResolveRaceFaceRelatedData(resolvedRace, updatedSpec.sex) : nullptr;
            StripAgeTintLayers(updatedSpec.tintLayers);
            Engine::ApplyAgeProfileToSpec(updatedSpec, resolvedRace, faceRelated, *request.ageBracket);
            visualHeadDirty = true;
        }

        if (request.archetype.faceTextureSet.specified) {
            visualHeadDirty = true;
        }
        ApplyMortalOverridesToSpec(updatedSpec, request.archetype, request.ai, request.stats);

        std::string valErr;
        if (!State::ValidateDynamicNpcSpec(updatedSpec, &valErr)) {
            MORWHA_LOG_ERROR(
                "UpdateMortal: Updated spec '{}' failed validation: {}",
                updatedSpec.slotKey,
                valErr);
            return false;
        }

        const auto slot = Engine::DpfClient::GetSingleton().AcquireOrRecoverNpcSlot(updatedSpec.slotKey);
        if (!slot || !slot->npc) {
            MORWHA_LOG_ERROR("UpdateMortal: Failed to acquire DPF slot for '{}'", updatedSpec.slotKey);
            return false;
        }

        {
            std::lock_guard lock(registryMutex_);
            const auto it = std::ranges::find_if(specs_, [&](const auto& existing) {
                return existing.slotKey == updatedSpec.slotKey;
            });
            if (it == specs_.end()) {
                MORWHA_LOG_ERROR("UpdateMortal: SlotKey '{}' vanished before save", updatedSpec.slotKey);
                return false;
            }
            const State::DynamicNpcSpec previous = *it;
            *it = updatedSpec;
            std::string saveErr;
            if (!State::SaveRegistryAtomic(State::kDefaultRegistryPath, specs_, &saveErr)) {
                *it = previous;
                MORWHA_LOG_ERROR("UpdateMortal: Failed to save '{}' atomically: {}", updatedSpec.slotKey, saveErr);
                return false;
            }
        }

        if (!Engine::HydrateTesNpc(slot->npc, updatedSpec, /*isMidSession=*/true)) {
            MORWHA_LOG_ERROR(
                "UpdateMortal: Failed to re-hydrate TESNPC {:08X} ('{}')",
                slot->npc->GetFormID(),
                updatedSpec.slotKey);
            return false;
        }
        {
            std::lock_guard lock(registryMutex_);
            hydratedNpcToSlotKey_[slot->npc->GetFormID()] = updatedSpec.slotKey;
        }

        Engine::Mortal3dSyncService::GetSingleton().RegisterHydratedNpc(
            slot->npc->GetFormID(),
            updatedSpec.slotKey,
            updatedSpec.hairColor,
            Foundation::RgbColor{
                slot->npc->bodyTintColor.red,
                slot->npc->bodyTintColor.green,
                slot->npc->bodyTintColor.blue
            },
            updatedSpec.tailColor,
            updatedSpec.hornColor,
            ResolveSpecEarHairTint(updatedSpec),
            ResolveSpecEarMorphDeltas(updatedSpec));

        if (nameChanged) {
            targetActor->SetDisplayName(updatedSpec.displayName.c_str(), true);
        }

        Engine::SyncLiveActorFromSpec(targetActor, slot->npc, updatedSpec, request.refreshOutfit);
        if (visualHeadDirty) {
            Engine::RefreshHydratedMortal3D(targetActor, nullptr);
        }

        MORWHA_LOG_INFO(
            "UpdateMortal: Updated '{}' actor={:08X} base={:08X} age={} refreshOutfit={} visualDirty={}",
            updatedSpec.slotKey,
            targetActor->GetFormID(),
            slot->npc->GetFormID(),
            static_cast<unsigned>(updatedSpec.ageBracket),
            request.refreshOutfit,
            visualHeadDirty);
        return true;
    }

    RE::Actor* SynthesisCoordinator::SpawnMortalJson(
        RE::Actor* anchor,
        std::string_view optionsJson) {
        State::JsonSpawnRequest parsed{};
        std::string err;
        if (!State::ParseJsonSpawnRequest(optionsJson, parsed, &err)) {
            MORWHA_LOG_ERROR("SpawnMortalJson: Invalid JSON options: {}", err);
            return nullptr;
        }
        MortalSpawnRequest req{};
        if (!BuildMortalSpawnRequestFromJson(anchor, parsed, req, &err)) {
            MORWHA_LOG_ERROR("SpawnMortalJson: Failed resolving forms: {}", err);
            return nullptr;
        }
        return SpawnMortal(req).actor;
    }

    bool SynthesisCoordinator::UpdateMortalJson(
        RE::Actor* targetActor,
        std::string_view patchJson) {
        State::JsonUpdateRequest parsed{};
        std::string err;
        if (!State::ParseJsonUpdateRequest(patchJson, parsed, &err)) {
            MORWHA_LOG_ERROR("UpdateMortalJson: Invalid JSON patch: {}", err);
            return false;
        }
        MortalUpdateRequest req{};
        if (!BuildMortalUpdateRequestFromJson(parsed, req, &err)) {
            MORWHA_LOG_ERROR("UpdateMortalJson: Failed resolving forms: {}", err);
            return false;
        }
        return UpdateMortal(targetActor, req);
    }

    bool SynthesisCoordinator::RerollMortal(
        RE::Actor* targetActor,
        const MortalRerollRequest& request) {
        RehydratePersistedSpecsAfterRevert();
        if (!ValidateSpawnPreconditions(
                "RerollMortal",
                IsReady(),
                registryCorrupt_.load(std::memory_order_acquire),
                targetActor)) {
            return false;
        }

        const auto linkOpt = Serialization::FindActiveLinkByActor(
            Foundation::FormRawId{ targetActor->GetFormID() });
        if (!linkOpt || linkOpt->slotKey.empty()) {
            MORWHA_LOG_ERROR(
                "RerollMortal: Actor {:08X} is not an active MORWHA spawned mortal in this save",
                targetActor->GetFormID());
            return false;
        }

        State::DynamicNpcSpec existingSpec{};
        {
            std::lock_guard lock(registryMutex_);
            const auto it = std::ranges::find_if(specs_, [&](const auto& existing) {
                return existing.slotKey == linkOpt->slotKey;
            });
            if (it == specs_.end()) {
                MORWHA_LOG_ERROR(
                    "RerollMortal: SlotKey '{}' for actor {:08X} not found in DynamicNPCRegistry",
                    linkOpt->slotKey,
                    targetActor->GetFormID());
                return false;
            }
            existingSpec = *it;
        }

        const bool isPartialReroll = (request.rerollParts != 0u);
        const bool needCandidateSynthesis =
            !isPartialReroll || State::RerollMaskRequiresCandidateSynthesis(request.rerollParts);

        Foundation::Seed64 newSeed = NextSeed();
        if (newSeed == existingSpec.seed) {
            newSeed = NextSeed();
        }

        Foundation::Sex targetSex = existingSpec.sex;
        if (!isPartialReroll) {
            if (request.sexOverride == 0) {
                targetSex = Foundation::Sex::Male;
            } else if (request.sexOverride > 0) {
                targetSex = Foundation::Sex::Female;
            } else if (request.sexOverride <= -2) {
                targetSex = Core::ChooseRandomSex(newSeed);
            }
        }

        RE::TESRace* lockedCurrentRace =
            Engine::ResolvePluginForm<RE::TESRace>(existingSpec.raceRef);
        if (!lockedCurrentRace) {
            lockedCurrentRace = targetActor->GetRace();
        }

        const Foundation::AgeBracket sanitizedExistingAge =
            (existingSpec.ageBracket == Foundation::AgeBracket::Child &&
             lockedCurrentRace != nullptr &&
             !Engine::IsEffectiveChildRace(lockedCurrentRace))
                ? Foundation::AgeBracket::YoungAdult
                : existingSpec.ageBracket;

        const Foundation::AgeBracket targetAgeBracket =
            (!isPartialReroll && request.ageBracketOverride != Foundation::AgeBracket::Auto)
                ? request.ageBracketOverride
                : sanitizedExistingAge;

        const std::string resolvedName =
            !request.nameOverride.empty()
                ? request.nameOverride
                : (!existingSpec.displayName.empty() ? existingSpec.displayName : "Morwha Mortal");

        const bool wantChild = (targetAgeBracket == Foundation::AgeBracket::Child);
        Foundation::FormRawId resolvedDonorAId = linkOpt->donorARefId;
        Foundation::FormRawId resolvedDonorBId = linkOpt->donorBRefId;
        std::optional<State::DynamicNpcSpec> newSpecOpt;
        RE::TESRace* targetRace = lockedCurrentRace;

        if (needCandidateSynthesis) {
            RE::TESRace* effectiveRaceOverride = isPartialReroll ? nullptr : request.raceOverride;
            const bool effectiveRerollRace = !isPartialReroll && request.rerollRaceFromDonors;

            if (existingSpec.donorMode == Foundation::DonorMode::ZeroDonorProcedural) {
                RE::TESRace* requestedRace =
                    effectiveRaceOverride ? effectiveRaceOverride : lockedCurrentRace;
                if (wantChild) {
                    Core::MissingChildRaceReason missingReason = Core::MissingChildRaceReason::None;
                    targetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveSingleChildRace(
                        requestedRace, targetSex, newSeed, &missingReason);
                    if (!targetRace) {
                        ReportMissingChildRaceAndAbort(missingReason, "RerollMortal(ZeroDonor/Child)");
                        return false;
                    }
                } else {
                    if (requestedRace && Engine::IsEffectiveChildRace(requestedRace) && !effectiveRaceOverride) {
                        requestedRace = nullptr;
                    }
                    targetRace = ResolveTargetRace(requestedRace, targetSex);
                    if (!targetRace) {
                        MORWHA_LOG_ERROR("RerollMortal: Failed to resolve playable FaceGen race for '{}'", existingSpec.slotKey);
                        return false;
                    }
                }
                newSpecOpt = Engine::BuildZeroDonorSpec(
                    existingSpec.slotKey,
                    resolvedName,
                    targetRace,
                    targetSex,
                    newSeed,
                    GetSettings(),
                    targetAgeBracket);
            } else if (existingSpec.donorMode == Foundation::DonorMode::OneDonorRelative) {
                const auto donorAOpt = ResolveStoredDonor(
                    linkOpt->donorARefId, existingSpec.donorARef, existingSpec.donorASlotKey, resolvedDonorAId);
                if (!donorAOpt) {
                    MORWHA_LOG_ERROR(
                        "RerollMortal: Stored donorA for '{}' (actor {:08X}) could not be resolved",
                        existingSpec.slotKey,
                        targetActor->GetFormID());
                    return false;
                }
                RE::TESRace* requestedRace = nullptr;
                if (effectiveRaceOverride) {
                    requestedRace = effectiveRaceOverride;
                } else if (!effectiveRerollRace &&
                           lockedCurrentRace &&
                           (Engine::IsEffectiveChildRace(lockedCurrentRace) == wantChild)) {
                    requestedRace = lockedCurrentRace;
                } else {
                    requestedRace = donorAOpt->race;
                }
                if (wantChild) {
                    Core::MissingChildRaceReason missingReason = Core::MissingChildRaceReason::None;
                    targetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveSingleChildRace(
                        requestedRace ? requestedRace : donorAOpt->race, targetSex, newSeed, &missingReason);
                    if (!targetRace) {
                        ReportMissingChildRaceAndAbort(missingReason, "RerollMortal(OneDonor/Child)");
                        return false;
                    }
                } else {
                    targetRace = requestedRace ? UnwrapMortalSynthesisRace(requestedRace, targetSex) : nullptr;
                    if (!targetRace) {
                        targetRace = UnwrapMortalSynthesisRace(donorAOpt->race, targetSex);
                    }
                    if (!targetRace) {
                        targetRace = ResolveTargetRace(nullptr, targetSex);
                    }
                    if (!targetRace) {
                        MORWHA_LOG_ERROR("RerollMortal: Failed to resolve playable race for '{}'", existingSpec.slotKey);
                        return false;
                    }
                }
                newSpecOpt = Engine::BuildOneDonorRelativeSpec(
                    existingSpec.slotKey,
                    resolvedName,
                    *donorAOpt,
                    targetRace,
                    targetSex,
                    newSeed,
                    GetSettings(),
                    targetAgeBracket);
            } else {
                const auto donorAOpt = ResolveStoredDonor(
                    linkOpt->donorARefId, existingSpec.donorARef, existingSpec.donorASlotKey, resolvedDonorAId);
                const auto donorBOpt = ResolveStoredDonor(
                    linkOpt->donorBRefId, existingSpec.donorBRef, existingSpec.donorBSlotKey, resolvedDonorBId);
                if (!donorAOpt || !donorBOpt) {
                    MORWHA_LOG_ERROR(
                        "RerollMortal: Stored parents for '{}' (actor {:08X}, donorA={}, donorB={}) could not be resolved",
                        existingSpec.slotKey,
                        targetActor->GetFormID(),
                        donorAOpt.has_value(),
                        donorBOpt.has_value());
                    return false;
                }
                const auto settings = GetSettings();
                const bool keepLockedRace =
                    !effectiveRerollRace &&
                    lockedCurrentRace &&
                    (Engine::IsEffectiveChildRace(lockedCurrentRace) == wantChild);
                RE::TESRace* requestedRace =
                    effectiveRaceOverride ? effectiveRaceOverride : (keepLockedRace ? lockedCurrentRace : nullptr);
                Core::InheritedParentSlot forcedRaceParent{};
                if (wantChild) {
                    const auto chimeraPlan = Core::ResolveChimeraPlan(
                        donorAOpt->phenotype.raceGroup,
                        donorBOpt->phenotype.raceGroup,
                        settings.beastChimeraTier,
                        Engine::QueryActiveChimeraTierAvailability(settings, targetSex, /*isJuvenileTarget=*/true),
                        newSeed);
                    Core::MissingChildRaceReason missingReason = Core::MissingChildRaceReason::None;
                    targetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveTwoDonorChildRace(
                        donorAOpt->race,
                        donorBOpt->race,
                        requestedRace,
                        chimeraPlan.effectiveTier,
                        targetSex,
                        newSeed,
                        forcedRaceParent,
                        &missingReason);
                    if (!targetRace) {
                        ReportMissingChildRaceAndAbort(missingReason, "RerollMortal(TwoDonor/Child)");
                        return false;
                    }
                } else {
                    AssignTwoDonorTargetRace(
                        requestedRace, *donorAOpt, *donorBOpt, targetSex, newSeed, settings, targetRace, forcedRaceParent);
                    if (!targetRace) {
                        MORWHA_LOG_ERROR("RerollMortal: Failed to resolve playable race for '{}'", existingSpec.slotKey);
                        return false;
                    }
                }
                newSpecOpt = Engine::BuildTwoDonorOffspringSpec(
                    existingSpec.slotKey,
                    resolvedName,
                    *donorAOpt,
                    *donorBOpt,
                    targetRace,
                    forcedRaceParent,
                    targetSex,
                    newSeed,
                    settings,
                    targetAgeBracket);
            }

            if (!newSpecOpt) {
                MORWHA_LOG_ERROR("RerollMortal: Spec synthesis failed for '{}'", existingSpec.slotKey);
                return false;
            }
        }

        std::string partialDetailNote;
        if (isPartialReroll) {
            if (!targetRace) {
                MORWHA_LOG_ERROR("RerollMortal: Could not resolve target race for partial reroll of '{}'", existingSpec.slotKey);
                return false;
            }
            State::DynamicNpcSpec merged = existingSpec;
            merged.displayName = resolvedName;
            const auto partialRes = Engine::ApplyPartialRerollToSpec(
                merged,
                newSpecOpt.has_value() ? &(*newSpecOpt) : nullptr,
                request.rerollParts,
                targetRace,
                GetSettings(),
                newSeed);
            if (!partialRes.ok) {
                MORWHA_LOG_ERROR("RerollMortal: Partial reroll failed for '{}'", existingSpec.slotKey);
                return false;
            }
            if (!partialRes.changed) {
                const std::string partsStr = State::FormatRerollPartMask(request.rerollParts);
                MORWHA_LOG_INFO(
                    "RerollMortal: Partial reroll [{}] on '{}' actor={:08X} produced no change ({})",
                    partsStr,
                    existingSpec.slotKey,
                    targetActor->GetFormID(),
                    partialRes.note);
                if (auto* console = RE::ConsoleLog::GetSingleton()) {
                    console->Print(
                        "MORWHA: No changes applied for '%s' [%s] (%s).",
                        existingSpec.displayName.c_str(),
                        partsStr.c_str(),
                        partialRes.note.c_str());
                }
                return true;
            }
            partialDetailNote = partialRes.note;
            newSpecOpt = std::move(merged);
            ApplyMortalOverridesToSpec(*newSpecOpt, request.archetype, request.ai, request.stats);
        } else {
            newSpecOpt->committed = existingSpec.committed;
            newSpecOpt->donorARef = existingSpec.donorARef;
            newSpecOpt->donorBRef = existingSpec.donorBRef;
            newSpecOpt->donorASlotKey = existingSpec.donorASlotKey;
            newSpecOpt->donorBSlotKey = existingSpec.donorBSlotKey;
            CopyPreservedArchetypeAndStats(existingSpec, *newSpecOpt);
            ApplyMortalOverridesToSpec(*newSpecOpt, request.archetype, request.ai, request.stats);
        }

        std::string valErr;
        if (!State::ValidateDynamicNpcSpec(*newSpecOpt, &valErr)) {
            MORWHA_LOG_ERROR("RerollMortal: Spec '{}' failed validation: {}", existingSpec.slotKey, valErr);
            return false;
        }

        const auto slot = Engine::DpfClient::GetSingleton().AcquireOrRecoverNpcSlot(existingSpec.slotKey);
        if (!slot || !slot->npc) {
            MORWHA_LOG_ERROR("RerollMortal: Failed to acquire DPF slot for '{}'", existingSpec.slotKey);
            return false;
        }

        {
            std::lock_guard lock(registryMutex_);
            const auto it = std::ranges::find_if(specs_, [&](const auto& existing) {
                return existing.slotKey == existingSpec.slotKey;
            });
            if (it == specs_.end()) {
                MORWHA_LOG_ERROR("RerollMortal: SlotKey '{}' vanished before save", existingSpec.slotKey);
                return false;
            }
            const State::DynamicNpcSpec previous = *it;
            *it = *newSpecOpt;
            std::string saveErr;
            if (!State::SaveRegistryAtomic(State::kDefaultRegistryPath, specs_, &saveErr)) {
                *it = previous;
                MORWHA_LOG_ERROR("RerollMortal: Failed to save '{}' atomically: {}", existingSpec.slotKey, saveErr);
                return false;
            }
        }

        const bool raceOrSexChanged =
            (targetActor->GetRace() != targetRace) || (existingSpec.sex != targetSex);
        if (raceOrSexChanged) {
            slot->npc->skin = nullptr;
            slot->npc->farSkin = nullptr;
            if (const auto numKws = slot->npc->GetNumKeywords(); numKws > 0u) {
                std::vector<RE::BGSKeyword*> existingKws(
                    slot->npc->keywords, slot->npc->keywords + numKws);
                (void)slot->npc->RemoveKeywords(existingKws);
            }
        }

        if (!Engine::HydrateTesNpc(slot->npc, *newSpecOpt, /*isMidSession=*/true)) {
            MORWHA_LOG_ERROR(
                "RerollMortal: Failed to re-hydrate TESNPC {:08X} ('{}')",
                slot->npc->GetFormID(),
                existingSpec.slotKey);
            return false;
        }
        {
            std::lock_guard lock(registryMutex_);
            hydratedNpcToSlotKey_[slot->npc->GetFormID()] = newSpecOpt->slotKey;
        }

        Engine::Mortal3dSyncService::GetSingleton().RegisterHydratedNpc(
            slot->npc->GetFormID(),
            newSpecOpt->slotKey,
            newSpecOpt->hairColor,
            Foundation::RgbColor{
                slot->npc->bodyTintColor.red,
                slot->npc->bodyTintColor.green,
                slot->npc->bodyTintColor.blue
            },
            newSpecOpt->tailColor,
            newSpecOpt->hornColor,
            ResolveSpecEarHairTint(*newSpecOpt),
            ResolveSpecEarMorphDeltas(*newSpecOpt));

        RE::Actor* activeActor = targetActor;
        bool replacedActorRef = false;
        if (raceOrSexChanged) {
            const RE::NiPoint3 savedAngle = targetActor->GetAngle();
            const bool wasConsoleSelected = (RE::Console::GetSelectedRef().get() == targetActor);
            Serialization::UnregisterSpawnedLink(linkOpt->actorRefId);

            if (RE::Actor* replacement = Engine::SpawnHydratedMortalAtAnchor(
                    slot->npc,
                    *slot,
                    *newSpecOpt,
                    targetActor,
                    newSpecOpt->forcePersist,
                    resolvedDonorAId,
                    resolvedDonorBId)) {
                replacement->SetAngle(savedAngle);
                Engine::SyncLiveActorFromSpec(
                    replacement, slot->npc, *newSpecOpt, /*refreshOutfit=*/false);
                if (wasConsoleSelected) {
                    if (auto* ui = RE::UI::GetSingleton()) {
                        if (auto consoleMenu = ui->GetMenu<RE::Console>()) {
                            consoleMenu->SetSelectedRef(replacement);
                        }
                    }
                }
                targetActor->Disable();
                targetActor->SetDelete(true);
                activeActor = replacement;
                replacedActorRef = true;
            }
        }

        if (!replacedActorRef) {
            Serialization::RegisterSpawnedLink(State::SpawnedMortalLink{
                .actorRefId = linkOpt->actorRefId,
                .dpfLocalId = slot->localId,
                .slotKey = newSpecOpt->slotKey,
                .donorMode = newSpecOpt->donorMode,
                .seed = newSpecOpt->seed,
                .donorARefId = resolvedDonorAId,
                .donorBRefId = resolvedDonorBId
            });

            if (!request.nameOverride.empty()) {
                targetActor->SetDisplayName(newSpecOpt->displayName.c_str(), true);
            }

            Engine::SyncLiveActorFromSpec(targetActor, slot->npc, *newSpecOpt, /*refreshOutfit=*/false);

            RE::TESRace* raceToSwitch =
                (targetActor->GetRace() != targetRace) ? targetRace : nullptr;
            Engine::RefreshHydratedMortal3D(targetActor, raceToSwitch);
        }

        const std::string rerolledPartsLabel = State::FormatRerollPartMask(request.rerollParts);
        MORWHA_LOG_INFO(
            "RerollMortal: Rerolled '{}' [{}] actor={:08X} base={:08X} newSeed=0x{:016X} donors=({:08X},{:08X}) race={:08X} sex={} age={} replacedRef={}",
            newSpecOpt->slotKey,
            rerolledPartsLabel,
            activeActor->GetFormID(),
            slot->npc->GetFormID(),
            newSpecOpt->seed.raw(),
            resolvedDonorAId.raw(),
            resolvedDonorBId.raw(),
            targetRace->GetFormID(),
            static_cast<unsigned>(targetSex),
            static_cast<unsigned>(newSpecOpt->ageBracket),
            replacedActorRef);

        if (auto* console = RE::ConsoleLog::GetSingleton()) {
            if (isPartialReroll) {
                if (!partialDetailNote.empty()) {
                    console->Print(
                        "MORWHA: Rerolled [%s] on '%s' (Actor %08X, %s)",
                        rerolledPartsLabel.c_str(),
                        newSpecOpt->displayName.c_str(),
                        activeActor->GetFormID(),
                        partialDetailNote.c_str());
                } else {
                    console->Print(
                        "MORWHA: Rerolled [%s] on '%s' (Actor %08X, key '%s')",
                        rerolledPartsLabel.c_str(),
                        newSpecOpt->displayName.c_str(),
                        activeActor->GetFormID(),
                        newSpecOpt->slotKey.c_str());
                }
            } else {
                console->Print(
                    "MORWHA: Rerolled '%s' (Actor %08X, key '%s', donors %08X/%08X, newSeed 0x%016llX)",
                    newSpecOpt->displayName.c_str(),
                    activeActor->GetFormID(),
                    newSpecOpt->slotKey.c_str(),
                    resolvedDonorAId.raw(),
                    resolvedDonorBId.raw(),
                    static_cast<unsigned long long>(newSpecOpt->seed.raw()));
            }
        }

        return true;
    }

    MortalSpawnOutcome SynthesisCoordinator::GrowUpMortal(const MortalGrowUpRequest& request) {
        MortalSpawnOutcome empty{};
        RehydratePersistedSpecsAfterRevert();
        if (!request.childForm || request.childForm->IsDeleted()) {
            MORWHA_LOG_ERROR("GrowUpMortal: childForm is null or deleted");
            return empty;
        }

        RE::Actor* childActor = request.childForm->As<RE::Actor>();
        RE::TESNPC* childBaseNpc = childActor ? childActor->GetActorBase() : request.childForm->As<RE::TESNPC>();
        if (!childBaseNpc) {
            MORWHA_LOG_ERROR(
                "GrowUpMortal: childForm {:08X} must be an Actor or base TESNPC",
                request.childForm->GetFormID());
            return empty;
        }

        RE::Actor* anchor = request.anchor
            ? request.anchor
            : (childActor ? childActor : RE::PlayerCharacter::GetSingleton());
        if (!ValidateSpawnPreconditions(
                "GrowUpMortal",
                IsReady(),
                registryCorrupt_.load(std::memory_order_acquire),
                anchor)) {
            return empty;
        }

        if (request.ageBracket == Foundation::AgeBracket::Child) {
            MORWHA_LOG_ERROR("GrowUpMortal: Target ageBracket cannot be Child");
            if (auto* console = RE::ConsoleLog::GetSingleton()) {
                console->Print("MORWHA: GrowUp target age must be adult (young, mature, middle, or elder).");
            }
            return empty;
        }
        const Foundation::AgeBracket targetAdultAge =
            (request.ageBracket == Foundation::AgeBracket::Auto)
                ? Foundation::AgeBracket::YoungAdult
                : request.ageBracket;

        RE::TESForm* explicitParentA = request.parentA;
        RE::TESForm* explicitParentB = request.parentB;
        if (!explicitParentA && explicitParentB) {
            std::swap(explicitParentA, explicitParentB);
        }
        if (explicitParentA && explicitParentB && explicitParentA == explicitParentB) {
            MORWHA_LOG_ERROR("GrowUpMortal: parentA and parentB cannot be the same form");
            if (auto* console = RE::ConsoleLog::GetSingleton()) {
                console->Print("MORWHA: parentA and parentB must be two distinct actors.");
            }
            return empty;
        }

        auto matchForcedParentSlot = [&](RE::TESRace* adultTargetRace,
                                         const Engine::ExtractedEngineDonor& dA,
                                         const Engine::ExtractedEngineDonor& dB,
                                         Foundation::Seed64 seed) -> Core::InheritedParentSlot {
            const Foundation::FormRawId targetId{ adultTargetRace->GetFormID() };
            if (targetId == dA.phenotype.raceId && targetId != dB.phenotype.raceId) {
                return Core::InheritedParentSlot::ParentA;
            }
            if (targetId == dB.phenotype.raceId && targetId != dA.phenotype.raceId) {
                return Core::InheritedParentSlot::ParentB;
            }
            const auto& catalog = Engine::ChildRaceCatalog::GetSingleton();
            const std::string targetStem = catalog.ClassifyRaceAncestryStem(adultTargetRace);
            const std::string stemA = catalog.ClassifyRaceAncestryStem(dA.race);
            const std::string stemB = catalog.ClassifyRaceAncestryStem(dB.race);
            if (!targetStem.empty()) {
                if (targetStem == stemA && targetStem != stemB) {
                    return Core::InheritedParentSlot::ParentA;
                }
                if (targetStem == stemB && targetStem != stemA) {
                    return Core::InheritedParentSlot::ParentB;
                }
            }
            const auto targetGroup = Engine::ResolveRaceGroup(adultTargetRace);
            if (targetGroup == dA.phenotype.raceGroup && targetGroup != dB.phenotype.raceGroup) {
                return Core::InheritedParentSlot::ParentA;
            }
            if (targetGroup == dB.phenotype.raceGroup && targetGroup != dA.phenotype.raceGroup) {
                return Core::InheritedParentSlot::ParentB;
            }
            return Core::ChooseOffspringRaceParent(seed);
        };

        const auto settings = GetSettings();

        // Check whether childForm is an existing MORWHA-tracked mortal.
        std::optional<State::SpawnedMortalLink> linkOpt;
        std::string trackedSlotKey;
        if (childActor) {
            linkOpt = Serialization::FindActiveLinkByActor(
                Foundation::FormRawId{ childActor->GetFormID() });
            if (linkOpt && !linkOpt->slotKey.empty()) {
                trackedSlotKey = linkOpt->slotKey;
            }
        }
        std::optional<State::DynamicNpcSpec> existingSpecOpt;
        {
            std::lock_guard lock(registryMutex_);
            if (trackedSlotKey.empty()) {
                if (const auto mapIt = hydratedNpcToSlotKey_.find(childBaseNpc->GetFormID());
                    mapIt != hydratedNpcToSlotKey_.end()) {
                    trackedSlotKey = mapIt->second;
                }
            }
            if (!trackedSlotKey.empty()) {
                const auto it = std::ranges::find_if(specs_, [&](const auto& existing) {
                    return existing.slotKey == trackedSlotKey;
                });
                if (it != specs_.end()) {
                    existingSpecOpt = *it;
                }
            }
        }

        // -------------------------------------------------------------------------
        // Path A: Existing MORWHA-spawned child -> deterministic adult maturation
        // -------------------------------------------------------------------------
        if (existingSpecOpt.has_value()) {
            const State::DynamicNpcSpec& existingSpec = *existingSpecOpt;
            RE::TESRace* currentChildRace = Engine::ResolvePluginForm<RE::TESRace>(existingSpec.raceRef);
            if (!currentChildRace) {
                currentChildRace = childActor ? childActor->GetRace() : childBaseNpc->GetRace();
            }
            const bool isChildMortal =
                currentChildRace != nullptr && Engine::IsEffectiveChildRace(currentChildRace);
            if (!isChildMortal) {
                MORWHA_LOG_WARN(
                    "GrowUpMortal: MORWHA mortal '{}' ({:08X}) is already an adult; use UpdateMortal to change adult age",
                    existingSpec.slotKey,
                    request.childForm->GetFormID());
                if (auto* console = RE::ConsoleLog::GetSingleton()) {
                    console->Print(
                        "MORWHA: '%s' is already an adult (use UpdateMortal / mspawn reroll to adjust adult age).",
                        existingSpec.displayName.c_str());
                }
                return empty;
            }

            std::optional<Engine::ExtractedEngineDonor> donorAOpt;
            std::optional<Engine::ExtractedEngineDonor> donorBOpt;
            State::PluginFormRef outDonorARef{};
            State::PluginFormRef outDonorBRef{};
            std::string outDonorASlotKey{};
            std::string outDonorBSlotKey{};
            Foundation::FormRawId resolvedDonorAId{};
            Foundation::FormRawId resolvedDonorBId{};

            if (explicitParentA) {
                donorAOpt = ExtractDonorFromForm(explicitParentA);
                if (donorAOpt) {
                    PopulateDonorProvenanceFromForm(
                        explicitParentA, *donorAOpt, outDonorARef, outDonorASlotKey, resolvedDonorAId);
                } else {
                    MORWHA_LOG_WARN(
                        "GrowUpMortal: Caller-supplied parentA {:08X} could not be extracted for '{}'; falling back to stored provenance",
                        explicitParentA->GetFormID(),
                        existingSpec.slotKey);
                }
            }
            if (explicitParentB) {
                donorBOpt = ExtractDonorFromForm(explicitParentB);
                if (donorBOpt) {
                    PopulateDonorProvenanceFromForm(
                        explicitParentB, *donorBOpt, outDonorBRef, outDonorBSlotKey, resolvedDonorBId);
                } else {
                    MORWHA_LOG_WARN(
                        "GrowUpMortal: Caller-supplied parentB {:08X} could not be extracted for '{}'; falling back to stored provenance",
                        explicitParentB->GetFormID(),
                        existingSpec.slotKey);
                }
            }

            auto tryRecoverStoredParent = [&](Foundation::FormRawId linkDonorId,
                                              const State::PluginFormRef& specRef,
                                              const std::string& specSlotKey) {
                if (donorAOpt && donorBOpt) {
                    return;
                }
                Foundation::FormRawId candId{};
                auto stored = ResolveStoredDonor(linkDonorId, specRef, specSlotKey, candId);
                if (!stored) {
                    return;
                }
                if ((donorAOpt && stored->baseNpc == donorAOpt->baseNpc) ||
                    (donorBOpt && stored->baseNpc == donorBOpt->baseNpc)) {
                    return;
                }
                if (!donorAOpt) {
                    donorAOpt = std::move(stored);
                    outDonorARef = specRef;
                    outDonorASlotKey = specSlotKey;
                    resolvedDonorAId = candId;
                } else if (!donorBOpt) {
                    donorBOpt = std::move(stored);
                    outDonorBRef = specRef;
                    outDonorBSlotKey = specSlotKey;
                    resolvedDonorBId = candId;
                }
            };

            if (existingSpec.donorMode == Foundation::DonorMode::OneDonorRelative ||
                existingSpec.donorMode == Foundation::DonorMode::TwoDonorOffspring) {
                tryRecoverStoredParent(
                    linkOpt ? linkOpt->donorARefId : Foundation::FormRawId{},
                    existingSpec.donorARef,
                    existingSpec.donorASlotKey);
            }
            if (existingSpec.donorMode == Foundation::DonorMode::TwoDonorOffspring) {
                tryRecoverStoredParent(
                    linkOpt ? linkOpt->donorBRefId : Foundation::FormRawId{},
                    existingSpec.donorBRef,
                    existingSpec.donorBSlotKey);
            }
            if (!donorAOpt && donorBOpt) {
                donorAOpt = std::move(donorBOpt);
                donorBOpt.reset();
                outDonorARef = std::move(outDonorBRef);
                outDonorASlotKey = std::move(outDonorBSlotKey);
                resolvedDonorAId = resolvedDonorBId;
                outDonorBRef = {};
                outDonorBSlotKey.clear();
                resolvedDonorBId = {};
            }

            const Foundation::Seed64 effectiveSeed =
                !request.seed.IsNull()
                    ? request.seed
                    : (!existingSpec.seed.IsNull() ? existingSpec.seed : NextSeed());

            RE::TESRace* adultTargetRace = nullptr;
            if (request.raceOverride) {
                adultTargetRace = UnwrapMortalSynthesisRace(request.raceOverride, existingSpec.sex);
            }
            if (!adultTargetRace) {
                adultTargetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveAdultRaceForChildRace(
                    currentChildRace,
                    existingSpec.sex,
                    donorAOpt ? donorAOpt->race : nullptr,
                    donorBOpt ? donorBOpt->race : nullptr,
                    effectiveSeed);
            }
            if (!adultTargetRace) {
                MORWHA_LOG_ERROR(
                    "GrowUpMortal: Failed to resolve playable adult race for child '{}'",
                    existingSpec.slotKey);
                return empty;
            }

            const Core::InheritedParentSlot forcedParent =
                (donorAOpt && donorBOpt)
                    ? matchForcedParentSlot(adultTargetRace, *donorAOpt, *donorBOpt, effectiveSeed)
                    : Core::InheritedParentSlot::ParentA;

            const bool doInPlaceUpgrade =
                request.replaceChild && (childActor != nullptr) && linkOpt.has_value();

            std::string targetSlotKey;
            Foundation::Seed64 reservedSeed = effectiveSeed;
            if (doInPlaceUpgrade) {
                targetSlotKey = existingSpec.slotKey;
            } else {
                const std::string prefix = SanitizeSlotKeyPrefix(
                    request.slotKeyPrefix, "grown_mortal");
                (void)ReserveSlotKeyAndSeed(prefix, effectiveSeed, targetSlotKey, reservedSeed);
            }

            const std::string resolvedName = !request.displayName.empty()
                ? request.displayName
                : (!existingSpec.displayName.empty() ? existingSpec.displayName : "Grown Mortal");

            auto adultSpecOpt = Engine::BuildGrownUpAdultSpecFromMorwhaChild(
                targetSlotKey,
                resolvedName,
                existingSpec,
                donorAOpt ? &(*donorAOpt) : nullptr,
                donorBOpt ? &(*donorBOpt) : nullptr,
                adultTargetRace,
                forcedParent,
                reservedSeed,
                settings,
                targetAdultAge);
            if (!adultSpecOpt) {
                MORWHA_LOG_ERROR(
                    "GrowUpMortal: Adult maturation spec synthesis failed for MORWHA child '{}'",
                    existingSpec.slotKey);
                return empty;
            }

            adultSpecOpt->donorARef = std::move(outDonorARef);
            adultSpecOpt->donorBRef = std::move(outDonorBRef);
            adultSpecOpt->donorASlotKey = std::move(outDonorASlotKey);
            adultSpecOpt->donorBSlotKey = std::move(outDonorBSlotKey);

            // Preserve custom non-child factions/perks/spells/crimeFaction while resetting child class/outfit/AI/stats.
            CopyPreservedArchetypeAndStats(existingSpec, *adultSpecOpt);
            adultSpecOpt->forcePersist = request.forcePersist;
            ApplyMortalOverridesToSpec(*adultSpecOpt, request.archetype, request.ai, request.stats);

            if (!doInPlaceUpgrade) {
                auto outcome = PersistHydrateAndSpawn(
                    *adultSpecOpt, adultTargetRace, anchor, resolvedDonorAId, resolvedDonorBId);
                if (outcome.actor && request.replaceChild && childActor) {
                    outcome.actor->SetAngle(childActor->GetAngle());
                    if (RE::Console::GetSelectedRef().get() == childActor) {
                        if (auto* ui = RE::UI::GetSingleton()) {
                            if (auto consoleMenu = ui->GetMenu<RE::Console>()) {
                                consoleMenu->SetSelectedRef(outcome.actor);
                            }
                        }
                    }
                    childActor->Disable();
                    if ((childActor->GetFormID() & 0xFF000000u) == 0xFF000000u) {
                        childActor->SetDelete(true);
                    }
                }
                return outcome;
            }

            // In-place upgrade of existing MORWHA child slot:
            adultSpecOpt->committed = existingSpec.committed;
            std::string valErr;
            if (!State::ValidateDynamicNpcSpec(*adultSpecOpt, &valErr)) {
                MORWHA_LOG_ERROR(
                    "GrowUpMortal: Adult spec '{}' failed validation: {}",
                    adultSpecOpt->slotKey,
                    valErr);
                return empty;
            }

            const auto slot =
                Engine::DpfClient::GetSingleton().AcquireOrRecoverNpcSlot(existingSpec.slotKey);
            if (!slot || !slot->npc) {
                MORWHA_LOG_ERROR(
                    "GrowUpMortal: Failed to acquire DPF slot for '{}'", existingSpec.slotKey);
                return empty;
            }

            State::DynamicNpcSpec previousSpec{};
            {
                std::lock_guard lock(registryMutex_);
                const auto it = std::ranges::find_if(specs_, [&](const auto& existing) {
                    return existing.slotKey == existingSpec.slotKey;
                });
                if (it == specs_.end()) {
                    MORWHA_LOG_ERROR(
                        "GrowUpMortal: SlotKey '{}' vanished before save", existingSpec.slotKey);
                    return empty;
                }
                previousSpec = *it;
                *it = *adultSpecOpt;
                std::string saveErr;
                if (!State::SaveRegistryAtomic(State::kDefaultRegistryPath, specs_, &saveErr)) {
                    *it = previousSpec;
                    MORWHA_LOG_ERROR(
                        "GrowUpMortal: Failed to save '{}' atomically: {}",
                        existingSpec.slotKey,
                        saveErr);
                    return empty;
                }
            }

            slot->npc->skin = nullptr;
            slot->npc->farSkin = nullptr;
            if (const auto numKws = slot->npc->GetNumKeywords(); numKws > 0u) {
                std::vector<RE::BGSKeyword*> existingKws(
                    slot->npc->keywords, slot->npc->keywords + numKws);
                (void)slot->npc->RemoveKeywords(existingKws);
            }

            if (!Engine::HydrateTesNpc(slot->npc, *adultSpecOpt, /*isMidSession=*/true)) {
                MORWHA_LOG_ERROR(
                    "GrowUpMortal: Failed to re-hydrate TESNPC {:08X} ('{}') as adult",
                    slot->npc->GetFormID(),
                    existingSpec.slotKey);
                return empty;
            }
            {
                std::lock_guard lock(registryMutex_);
                hydratedNpcToSlotKey_[slot->npc->GetFormID()] = adultSpecOpt->slotKey;
            }

            Engine::Mortal3dSyncService::GetSingleton().RegisterHydratedNpc(
                slot->npc->GetFormID(),
                adultSpecOpt->slotKey,
                adultSpecOpt->hairColor,
                Foundation::RgbColor{
                    slot->npc->bodyTintColor.red,
                    slot->npc->bodyTintColor.green,
                    slot->npc->bodyTintColor.blue
                },
                adultSpecOpt->tailColor,
                adultSpecOpt->hornColor,
                ResolveSpecEarHairTint(*adultSpecOpt),
                ResolveSpecEarMorphDeltas(*adultSpecOpt));

            const RE::NiPoint3 savedAngle = childActor->GetAngle();
            const bool spawnAtChildLocation = (anchor == childActor);
            const bool wasConsoleSelected = (RE::Console::GetSelectedRef().get() == childActor);
            const State::SpawnedMortalLink oldLink = *linkOpt;
            Serialization::UnregisterSpawnedLink(oldLink.actorRefId);

            RE::Actor* replacement = Engine::SpawnHydratedMortalAtAnchor(
                slot->npc,
                *slot,
                *adultSpecOpt,
                anchor,
                adultSpecOpt->forcePersist,
                resolvedDonorAId,
                resolvedDonorBId);
            if (!replacement) {
                Serialization::RegisterSpawnedLink(oldLink);
                MORWHA_LOG_ERROR(
                    "GrowUpMortal: Failed to spawn replacement adult for '{}'",
                    adultSpecOpt->slotKey);
                return empty;
            }

            if (spawnAtChildLocation) {
                replacement->SetAngle(savedAngle);
            }
            Engine::SyncLiveActorFromSpec(replacement, slot->npc, *adultSpecOpt, /*refreshOutfit=*/false);
            if (wasConsoleSelected) {
                if (auto* ui = RE::UI::GetSingleton()) {
                    if (auto consoleMenu = ui->GetMenu<RE::Console>()) {
                        consoleMenu->SetSelectedRef(replacement);
                    }
                }
            }
            childActor->Disable();
            childActor->SetDelete(true);

            MORWHA_LOG_INFO(
                "GrowUpMortal(MORWHA/InPlace): Grew '{}' child={:08X} -> adult={:08X} base={:08X} race={:08X} age={} seed=0x{:016X} donors=({:08X},{:08X})",
                adultSpecOpt->slotKey,
                childActor->GetFormID(),
                replacement->GetFormID(),
                slot->npc->GetFormID(),
                adultTargetRace->GetFormID(),
                static_cast<unsigned>(adultSpecOpt->ageBracket),
                adultSpecOpt->seed.raw(),
                resolvedDonorAId.raw(),
                resolvedDonorBId.raw());

            if (auto* console = RE::ConsoleLog::GetSingleton()) {
                console->Print(
                    "MORWHA: Grew up '%s' -> Adult %08X (Base %08X, key '%s', in-place)",
                    adultSpecOpt->displayName.c_str(),
                    replacement->GetFormID(),
                    slot->npc->GetFormID(),
                    adultSpecOpt->slotKey.c_str());
            }

            MortalSpawnOutcome outcome{};
            outcome.actor = replacement;
            outcome.baseNpc = slot->npc;
            outcome.resolvedRace = adultTargetRace;
            outcome.resolvedSex = adultSpecOpt->sex;
            outcome.resolvedAgeBracket = adultSpecOpt->ageBracket;
            outcome.slotKey = adultSpecOpt->slotKey;
            return outcome;
        }

        // -------------------------------------------------------------------------
        // Path B: External (non-MORWHA) child (Vanilla / RSC / TKAA / FMR / BF)
        // -------------------------------------------------------------------------
        const auto childProfileOpt = childActor
            ? Engine::ExtractJuvenileProfile(childActor)
            : Engine::ExtractJuvenileProfileFromBase(childBaseNpc);
        if (!childProfileOpt) {
            MORWHA_LOG_WARN(
                "GrowUpMortal: Target {:08X} is not a young child race",
                request.childForm->GetFormID());
            if (auto* console = RE::ConsoleLog::GetSingleton()) {
                console->Print(
                    "MORWHA: Target %08X is not a young child (GrowUp requires a child race actor or TESNPC).",
                    request.childForm->GetFormID());
            }
            return empty;
        }

        std::optional<Engine::ExtractedEngineDonor> parentAOpt;
        std::optional<Engine::ExtractedEngineDonor> parentBOpt;
        State::PluginFormRef outDonorARef{};
        State::PluginFormRef outDonorBRef{};
        std::string outDonorASlotKey{};
        std::string outDonorBSlotKey{};
        Foundation::FormRawId resolvedDonorAId{};
        Foundation::FormRawId resolvedDonorBId{};

        if (explicitParentA) {
            parentAOpt = ExtractDonorFromForm(explicitParentA);
            if (!parentAOpt) {
                MORWHA_LOG_ERROR(
                    "GrowUpMortal(External): Failed to extract parentA {:08X}",
                    explicitParentA->GetFormID());
                return empty;
            }
            PopulateDonorProvenanceFromForm(
                explicitParentA, *parentAOpt, outDonorARef, outDonorASlotKey, resolvedDonorAId);
        }
        if (explicitParentB) {
            parentBOpt = ExtractDonorFromForm(explicitParentB);
            if (!parentBOpt) {
                MORWHA_LOG_ERROR(
                    "GrowUpMortal(External): Failed to extract parentB {:08X}",
                    explicitParentB->GetFormID());
                return empty;
            }
            PopulateDonorProvenanceFromForm(
                explicitParentB, *parentBOpt, outDonorBRef, outDonorBSlotKey, resolvedDonorBId);
        }

        const Foundation::Seed64 effectiveSeed =
            !request.seed.IsNull() ? request.seed : childProfileOpt->deterministicIdentitySeed;

        RE::TESRace* adultTargetRace = nullptr;
        if (request.raceOverride) {
            adultTargetRace = UnwrapMortalSynthesisRace(request.raceOverride, childProfileOpt->sex);
        }
        if (!adultTargetRace) {
            adultTargetRace = Engine::ChildRaceCatalog::GetSingleton().ResolveAdultRaceForChildRace(
                childProfileOpt->childRace,
                childProfileOpt->sex,
                parentAOpt ? parentAOpt->race : nullptr,
                parentBOpt ? parentBOpt->race : nullptr,
                effectiveSeed);
        }
        if (!adultTargetRace) {
            MORWHA_LOG_ERROR(
                "GrowUpMortal(External): Failed to resolve playable adult race for child {:08X}",
                request.childForm->GetFormID());
            return empty;
        }

        const Core::InheritedParentSlot forcedParent =
            (parentAOpt && parentBOpt)
                ? matchForcedParentSlot(adultTargetRace, *parentAOpt, *parentBOpt, effectiveSeed)
                : Core::InheritedParentSlot::ParentA;

        const std::string prefix = SanitizeSlotKeyPrefix(request.slotKeyPrefix, "grown_mortal");
        std::string slotKey;
        Foundation::Seed64 reservedSeed{};
        (void)ReserveSlotKeyAndSeed(prefix, effectiveSeed, slotKey, reservedSeed);

        const std::string resolvedName = !request.displayName.empty()
            ? request.displayName
            : (!childProfileOpt->displayName.empty() ? childProfileOpt->displayName : "Grown Mortal");

        auto adultSpecOpt = Engine::BuildGrownUpAdultSpecFromExternalChild(
            slotKey,
            resolvedName,
            *childProfileOpt,
            parentAOpt ? &(*parentAOpt) : nullptr,
            parentBOpt ? &(*parentBOpt) : nullptr,
            adultTargetRace,
            forcedParent,
            reservedSeed,
            settings,
            targetAdultAge);
        if (!adultSpecOpt) {
            MORWHA_LOG_ERROR(
                "GrowUpMortal(External): Adult spec synthesis failed for child {:08X}",
                request.childForm->GetFormID());
            return empty;
        }

        adultSpecOpt->donorARef = std::move(outDonorARef);
        adultSpecOpt->donorBRef = std::move(outDonorBRef);
        adultSpecOpt->donorASlotKey = std::move(outDonorASlotKey);
        adultSpecOpt->donorBSlotKey = std::move(outDonorBSlotKey);
        adultSpecOpt->forcePersist = request.forcePersist;
        ApplyMortalOverridesToSpec(*adultSpecOpt, request.archetype, request.ai, request.stats);

        auto outcome = PersistHydrateAndSpawn(
            *adultSpecOpt, adultTargetRace, anchor, resolvedDonorAId, resolvedDonorBId);
        if (!outcome.actor) {
            return empty;
        }

        if (request.replaceChild && childActor) {
            outcome.actor->SetAngle(childActor->GetAngle());
            if (RE::Console::GetSelectedRef().get() == childActor) {
                if (auto* ui = RE::UI::GetSingleton()) {
                    if (auto consoleMenu = ui->GetMenu<RE::Console>()) {
                        consoleMenu->SetSelectedRef(outcome.actor);
                    }
                }
            }
            childActor->Disable();
            // Never call SetDelete(true) on static plugin-placed refs (e.g. vanilla Lucia/Sofie).
            if ((childActor->GetFormID() & 0xFF000000u) == 0xFF000000u) {
                childActor->SetDelete(true);
            }
        }

        MORWHA_LOG_INFO(
            "GrowUpMortal(External): Grew '{}' child={:08X} -> adult={:08X} base={:08X} race={:08X} age={} replace={} donors=({:08X},{:08X})",
            outcome.slotKey,
            request.childForm->GetFormID(),
            outcome.actor->GetFormID(),
            outcome.baseNpc ? outcome.baseNpc->GetFormID() : 0u,
            adultTargetRace->GetFormID(),
            static_cast<unsigned>(outcome.resolvedAgeBracket),
            request.replaceChild,
            resolvedDonorAId.raw(),
            resolvedDonorBId.raw());
        return outcome;
    }

    RE::Actor* SynthesisCoordinator::GrowUpMortalJson(
        RE::Actor* childActor,
        RE::Actor* anchor,
        std::string_view optionsJson) {
        State::JsonGrowUpRequest parsed{};
        std::string err;
        if (!State::ParseJsonGrowUpRequest(optionsJson, parsed, &err)) {
            MORWHA_LOG_ERROR("GrowUpMortalJson: Invalid JSON options: {}", err);
            return nullptr;
        }
        MortalGrowUpRequest req{};
        if (!BuildMortalGrowUpRequestFromJson(childActor, anchor, parsed, req, &err)) {
            MORWHA_LOG_ERROR("GrowUpMortalJson: Failed resolving forms: {}", err);
            return nullptr;
        }
        return GrowUpMortal(req).actor;
    }

    std::optional<Engine::ResolvedEngineHeritage> SynthesisCoordinator::QueryMortalHeritage(
        RE::TESForm* targetActorOrBaseNpc) const {
        if (!IsReady() || !targetActorOrBaseNpc || targetActorOrBaseNpc->IsDeleted()) {
            return std::nullopt;
        }

        std::string slotKey;
        const RE::TESNPC* baseNpc = nullptr;
        const RE::TESRace* liveRace = nullptr;

        if (auto* actor = targetActorOrBaseNpc->As<RE::Actor>()) {
            liveRace = actor->GetRace();
            baseNpc = actor->GetActorBase();
            if (const auto linkOpt = Serialization::FindActiveLinkByActor(
                    Foundation::FormRawId{ actor->GetFormID() })) {
                slotKey = linkOpt->slotKey;
            }
        } else if (auto* npc = targetActorOrBaseNpc->As<RE::TESNPC>()) {
            baseNpc = npc;
            liveRace = npc->race;
        } else {
            return std::nullopt;
        }

        State::DynamicNpcSpec matchedSpec{};
        {
            std::lock_guard lock(registryMutex_);
            if (slotKey.empty() && baseNpc != nullptr) {
                if (const auto mapIt = hydratedNpcToSlotKey_.find(baseNpc->GetFormID());
                    mapIt != hydratedNpcToSlotKey_.end()) {
                    slotKey = mapIt->second;
                }
            }
            if (slotKey.empty()) {
                return std::nullopt;
            }
            const auto it = std::ranges::find_if(specs_, [&](const auto& existing) {
                return existing.slotKey == slotKey;
            });
            if (it == specs_.end()) {
                return std::nullopt;
            }
            matchedSpec = *it;
        }

        return Engine::MortalHeritageKeywordService::GetSingleton().ResolveSpecHeritage(
            matchedSpec, liveRace);
    }

    std::string SynthesisCoordinator::QueryMortalHeritageJson(
        RE::TESForm* targetActorOrBaseNpc) const {
        const auto resolvedOpt = QueryMortalHeritage(targetActorOrBaseNpc);
        if (!resolvedOpt) {
            return {};
        }
        const auto& s = resolvedOpt->summary;
        auto appendEscaped = [](std::string& dst, std::string_view text) {
            dst.push_back('"');
            for (const unsigned char ch : text) {
                if (ch == '"' || ch == '\\') {
                    dst.push_back('\\');
                }
                dst.push_back(static_cast<char>(ch));
            }
            dst.push_back('"');
        };

        std::string json;
        json.reserve(256u);
        json.append("{\"isMixedHeritage\":");
        json.append(s.isMixedHeritage ? "true" : "false");
        json.append(std::format(",\"chimeraTier\":{}", static_cast<unsigned>(s.chimeraTier)));
        json.append(",\"primaryRace\":");
        appendEscaped(json, s.primaryRace);
        json.append(",\"secondaryRace\":");
        appendEscaped(json, s.secondaryRace);
        json.append(",\"groupPair\":");
        appendEscaped(json, s.groupPair);
        json.append(",\"racePair\":");
        appendEscaped(json, s.racePair);
        json.append(",\"lineageLabel\":");
        appendEscaped(json, s.lineageLabel);
        json.append(",\"loreName\":");
        appendEscaped(json, s.loreName);
        json.append(",\"keywords\":[");
        for (std::size_t i = 0u; i < s.keywords.size(); ++i) {
            if (i > 0u) {
                json.push_back(',');
            }
            appendEscaped(json, s.keywords[i]);
        }
        json.append("]}");
        return json;
    }

    Engine::DiagnosticBundleResult SynthesisCoordinator::ExportDiagnosticBundle(
        RE::Actor* targetActor,
        std::string_view targetResolutionSource) const {
        Engine::DiagnosticBundleInput input{};
        input.targetActor = targetActor;
        input.targetResolutionSource = std::string(targetResolutionSource);
        input.coordinatorReady = IsReady();
        input.modVersion = GetVersion();
        input.registeredSpecCount = GetRegisteredSpecCount();
        input.uncommittedSpecCount = GetUncommittedSpecCount();
        input.activeSettings = GetSettings();

        if (targetActor) {
            std::string slotKey;
            if (const auto linkOpt = Serialization::FindActiveLinkByActor(
                    Foundation::FormRawId{ targetActor->GetFormID() })) {
                slotKey = linkOpt->slotKey;
            }
            const RE::TESNPC* baseNpc = targetActor->GetActorBase();
            std::lock_guard lock(registryMutex_);
            if (slotKey.empty() && baseNpc != nullptr) {
                if (const auto mapIt = hydratedNpcToSlotKey_.find(baseNpc->GetFormID());
                    mapIt != hydratedNpcToSlotKey_.end()) {
                    slotKey = mapIt->second;
                }
            }
            if (!slotKey.empty()) {
                const auto it = std::ranges::find_if(specs_, [&](const auto& existing) {
                    return existing.slotKey == slotKey;
                });
                if (it != specs_.end()) {
                    input.matchedSpec = *it;
                }
            }
        }

        return Engine::BuildDiagnosticBundle(input);
    }

}  // namespace MORWHA::App
