#include "SanityScenarioRunner.h"

#include "MORWHA_PublicAPI.h"
#include "morwha/app/SynthesisCoordinator.h"
#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/Mortal3dSyncService.h"
#include "morwha/engine/SkseSerializationCallbacks.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/state/RerollPartMask.h"

#include <RE/A/Actor.h>
#include <RE/P/PlayerCharacter.h>
#include <RE/T/TESDataHandler.h>
#include <RE/T/TESFile.h>
#include <RE/T/TESNPC.h>
#include <RE/T/TESRace.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MORWHA::Bridge::Papyrus {

    namespace {

        constexpr RE::FormID kPlayerBaseNpcFormId = 0x00000007u;
        constexpr RE::FormID kActorTypeUndeadKeywordFormId = 0x013796u;
        constexpr RE::FormID kActorTypeGhostKeywordFormId = 0x0D205Eu;

        // Canonical Skyrim.esm playable race local FormIDs.
        constexpr std::uint32_t kArgonianRaceLocalId = 0x013740u;
        constexpr std::uint32_t kHighElfRaceLocalId = 0x013743u;
        constexpr std::uint32_t kImperialRaceLocalId = 0x013744u;
        constexpr std::uint32_t kKhajiitRaceLocalId = 0x013745u;
        constexpr std::uint32_t kNordRaceLocalId = 0x013746u;
        constexpr std::uint32_t kOrcRaceLocalId = 0x013747u;
        constexpr std::uint32_t kWoodElfRaceLocalId = 0x013749u;

        [[nodiscard]] RE::TESRace* LookupCanonicalAdultRace(
            std::uint32_t skyrimLocalId,
            Foundation::Sex sex) noexcept {
            auto* dh = RE::TESDataHandler::GetSingleton();
            if (!dh) {
                return nullptr;
            }
            auto* raw = dh->LookupForm<RE::TESRace>(skyrimLocalId, "Skyrim.esm");
            if (!raw) {
                return nullptr;
            }
            if (auto* unwrapped = Engine::UnwrapToPlayableSynthesisRace(raw, sex, false)) {
                return unwrapped;
            }
            return raw;
        }

        [[nodiscard]] bool HasExcludedTestNpcMarker(std::string_view edid) noexcept {
            if (edid.empty()) {
                return false;
            }
            return Engine::HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Test") ||
                   Engine::HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Corpse") ||
                   Engine::HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Dead") ||
                   Engine::HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Dummy") ||
                   Engine::HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Preset") ||
                   Engine::HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "Chargen") ||
                   Engine::HeadPartPoolIndexer::ContainsCaseInsensitive(edid, "MQ101");
        }

        /// Resolves a deterministic lowest-FormID static TESNPC donor for (targetRace, wantSex),
        /// preferring Skyrim.esm unique non-template NPCs without hardcoding any NPC FormID/name.
        [[nodiscard]] RE::TESNPC* FindCanonicalAdultDonorNpc(
            std::uint32_t skyrimRaceLocalId,
            Foundation::Sex wantSex,
            const RE::TESNPC* excludeNpc = nullptr) {
            RE::TESRace* targetRace = LookupCanonicalAdultRace(skyrimRaceLocalId, wantSex);
            auto* dh = RE::TESDataHandler::GetSingleton();
            if (!targetRace || !dh) {
                return nullptr;
            }

            const bool wantFemale = (wantSex == Foundation::Sex::Female);
            RE::TESNPC* bestSkyrimUnique = nullptr;
            RE::TESNPC* bestAnyUnique = nullptr;
            RE::TESNPC* bestRelaxed = nullptr;

            for (auto* npc : dh->GetFormArray<RE::TESNPC>()) {
                if (!npc || npc->IsDeleted() || npc == excludeNpc ||
                    npc->GetFormID() == kPlayerBaseNpcFormId ||
                    npc->IsDynamicForm() ||
                    npc->race != targetRace) {
                    continue;
                }
                const auto* originFile = npc->GetFile(0);
                if (!originFile ||
                    Engine::HeadPartPoolIndexer::EqualsCaseInsensitive(
                        originFile->GetFilename(), "DPF.esp")) {
                    continue;
                }
                if ((npc->GetSex() == RE::SEX::kFemale) != wantFemale) {
                    continue;
                }
                if (npc->HasKeywordID(kActorTypeUndeadKeywordFormId) ||
                    npc->HasKeywordID(kActorTypeGhostKeywordFormId)) {
                    continue;
                }
                if (npc->actorData.actorBaseFlags.any(
                        RE::ACTOR_BASE_DATA::Flag::kUsesTemplate,
                        RE::ACTOR_BASE_DATA::Flag::kSimpleActor,
                        RE::ACTOR_BASE_DATA::Flag::kIsGhost) ||
                    npc->baseTemplateForm != nullptr ||
                    npc->faceNPC != nullptr) {
                    continue;
                }
                if (npc->faceData == nullptr && npc->numHeadParts <= 0) {
                    continue;
                }

                if (!bestRelaxed || npc->GetFormID() < bestRelaxed->GetFormID()) {
                    bestRelaxed = npc;
                }

                if (!npc->IsUnique() || npc->IsPreset()) {
                    continue;
                }
                const char* fullName = npc->GetFullName();
                if (!fullName || fullName[0] == '\0') {
                    continue;
                }
                const std::string_view edid =
                    npc->GetFormEditorID() ? npc->GetFormEditorID() : "";
                if (HasExcludedTestNpcMarker(edid)) {
                    continue;
                }

                const bool fromSkyrimEsm = Engine::HeadPartPoolIndexer::EqualsCaseInsensitive(
                    originFile->GetFilename(), "Skyrim.esm");
                if (fromSkyrimEsm) {
                    if (!bestSkyrimUnique || npc->GetFormID() < bestSkyrimUnique->GetFormID()) {
                        bestSkyrimUnique = npc;
                    }
                } else {
                    if (!bestAnyUnique || npc->GetFormID() < bestAnyUnique->GetFormID()) {
                        bestAnyUnique = npc;
                    }
                }
            }

            if (bestSkyrimUnique) {
                return bestSkyrimUnique;
            }
            return bestAnyUnique ? bestAnyUnique : bestRelaxed;
        }

        /// Resolves a deterministic lowest-FormID external child TESNPC (e.g. Skyrim.esm child)
        /// for testing external-child GrowUpMortal extrapolation without per-NPC hardcoding.
        [[nodiscard]] RE::TESNPC* FindCanonicalExternalChildNpc() {
            auto* dh = RE::TESDataHandler::GetSingleton();
            if (!dh) {
                return nullptr;
            }
            RE::TESNPC* bestSkyrimChild = nullptr;
            RE::TESNPC* bestAnyChild = nullptr;

            for (auto* npc : dh->GetFormArray<RE::TESNPC>()) {
                if (!npc || npc->IsDeleted() || npc->IsDynamicForm() || !npc->race ||
                    !Engine::IsEffectiveChildRace(npc->race)) {
                    continue;
                }
                const auto* originFile = npc->GetFile(0);
                if (!originFile ||
                    Engine::HeadPartPoolIndexer::EqualsCaseInsensitive(
                        originFile->GetFilename(), "DPF.esp")) {
                    continue;
                }
                if (!npc->IsUnique() || npc->IsPreset() ||
                    npc->actorData.actorBaseFlags.any(
                        RE::ACTOR_BASE_DATA::Flag::kUsesTemplate,
                        RE::ACTOR_BASE_DATA::Flag::kSimpleActor,
                        RE::ACTOR_BASE_DATA::Flag::kIsGhost) ||
                    npc->baseTemplateForm != nullptr) {
                    continue;
                }
                const char* fullName = npc->GetFullName();
                if (!fullName || fullName[0] == '\0') {
                    continue;
                }
                const std::string_view edid =
                    npc->GetFormEditorID() ? npc->GetFormEditorID() : "";
                if (HasExcludedTestNpcMarker(edid)) {
                    continue;
                }
                if (Engine::HeadPartPoolIndexer::EqualsCaseInsensitive(
                        originFile->GetFilename(), "Skyrim.esm")) {
                    if (!bestSkyrimChild || npc->GetFormID() < bestSkyrimChild->GetFormID()) {
                        bestSkyrimChild = npc;
                    }
                } else {
                    if (!bestAnyChild || npc->GetFormID() < bestAnyChild->GetFormID()) {
                        bestAnyChild = npc;
                    }
                }
            }
            return bestSkyrimChild ? bestSkyrimChild : bestAnyChild;
        }

        [[nodiscard]] std::optional<State::DynamicNpcSpec> FindSpecByKey(
            std::string_view slotKey) {
            const auto specs =
                App::SynthesisCoordinator::GetSingleton().GetRegisteredSpecsSnapshot();
            for (const auto& s : specs) {
                if (s.slotKey == slotKey) {
                    return s;
                }
            }
            return std::nullopt;
        }

        void RecordExpected3dActor(
            const App::MortalSpawnOutcome& outcome,
            SanityStageExecutionOutput& ioOut) {
            if (outcome.actor && !outcome.actor->IsDeleted()) {
                ioOut.expected3dActorIds.push_back(outcome.actor->GetFormID());
            }
        }

        SanityStageExecutionOutput ExecuteScenario1Adults() {
            SanityStageExecutionOutput out{};
            (void)CleanupSanityTestMortals("sanity_s1_", /*includeCrossSaveScan=*/true);

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                out.ok = false;
                out.errorMessage = "PlayerCharacter unavailable";
                return out;
            }

            auto& coord = App::SynthesisCoordinator::GetSingleton();
            auto* nordRaceF = LookupCanonicalAdultRace(kNordRaceLocalId, Foundation::Sex::Female);
            auto* impRaceM = LookupCanonicalAdultRace(kImperialRaceLocalId, Foundation::Sex::Male);
            auto* nordDonorM = FindCanonicalAdultDonorNpc(kNordRaceLocalId, Foundation::Sex::Male);
            auto* altmerDonorF =
                FindCanonicalAdultDonorNpc(kHighElfRaceLocalId, Foundation::Sex::Female);

            // 1. 0-donor YoungAdult Female Nord
            App::MortalSpawnRequest reqYa{};
            reqYa.anchor = player;
            reqYa.donorMode = Foundation::DonorMode::ZeroDonorProcedural;
            reqYa.raceOverride = nordRaceF;
            reqYa.sexInt = 1;
            reqYa.ageBracket = Foundation::AgeBracket::YoungAdult;
            reqYa.seed = Foundation::Seed64{ 0x51A10001CAFE0001ull };
            reqYa.displayName = "SanityS1YoungAdultF";
            reqYa.slotKeyPrefix = "sanity_s1_proc_ya_f";
            const auto outYa = coord.SpawnMortal(reqYa);
            RecordExpected3dActor(outYa, out);

            // 2. 0-donor Elder Male Imperial
            App::MortalSpawnRequest reqElder{};
            reqElder.anchor = player;
            reqElder.donorMode = Foundation::DonorMode::ZeroDonorProcedural;
            reqElder.raceOverride = impRaceM;
            reqElder.sexInt = 0;
            reqElder.ageBracket = Foundation::AgeBracket::Elder;
            reqElder.seed = Foundation::Seed64{ 0x51A10002CAFE0002ull };
            reqElder.displayName = "SanityS1ElderM";
            reqElder.slotKeyPrefix = "sanity_s1_proc_elder_m";
            const auto outElder = coord.SpawnMortal(reqElder);
            RecordExpected3dActor(outElder, out);

            // 3. 1-donor Live Player Relative
            App::MortalSpawnRequest reqRel{};
            reqRel.anchor = player;
            reqRel.donorMode = Foundation::DonorMode::OneDonorRelative;
            reqRel.donorA = player;
            reqRel.sexInt = 1;
            reqRel.ageBracket = Foundation::AgeBracket::Mature;
            reqRel.seed = Foundation::Seed64{ 0x51A10003CAFE0003ull };
            reqRel.displayName = "SanityS1PlayerRel";
            reqRel.slotKeyPrefix = "sanity_s1_rel_player";
            const auto outRel = coord.SpawnMortal(reqRel);
            RecordExpected3dActor(outRel, out);

            // 4. 2-donor Man x Mer Offspring
            App::MortalSpawnOutcome outManMer{};
            if (nordDonorM && altmerDonorF) {
                App::MortalSpawnRequest reqMm{};
                reqMm.anchor = player;
                reqMm.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                reqMm.donorA = nordDonorM;
                reqMm.donorB = altmerDonorF;
                reqMm.sexInt = 1;
                reqMm.ageBracket = Foundation::AgeBracket::Auto;
                reqMm.seed = Foundation::Seed64{ 0x51A10004CAFE0004ull };
                reqMm.displayName = "SanityS1ManMer";
                reqMm.slotKeyPrefix = "sanity_s1_off_man_mer";
                outManMer = coord.SpawnMortal(reqMm);
                RecordExpected3dActor(outManMer, out);
            }

            nlohmann::json ctx{
                { "scenario", "s1_adults" },
                { "spawns",
                  nlohmann::json{
                      { "procYoungAdultF",
                        { { "ok", outYa.actor != nullptr }, { "slotKey", outYa.slotKey } } },
                      { "procElderM",
                        { { "ok", outElder.actor != nullptr }, { "slotKey", outElder.slotKey } } },
                      { "relPlayer",
                        { { "ok", outRel.actor != nullptr }, { "slotKey", outRel.slotKey } } },
                      { "offManMer",
                        { { "ok", outManMer.actor != nullptr },
                          { "slotKey", outManMer.slotKey },
                          { "donorAId",
                            nordDonorM ? std::format("{:08X}", nordDonorM->GetFormID()) : "" },
                          { "donorBId",
                            altmerDonorF ? std::format("{:08X}", altmerDonorF->GetFormID())
                                         : "" } } }
                  } }
            };
            out.scenarioContextJson = ctx.dump();
            return out;
        }

        SanityStageExecutionOutput ExecuteScenario2Chimeras() {
            SanityStageExecutionOutput out{};
            (void)CleanupSanityTestMortals("sanity_s2_", /*includeCrossSaveScan=*/true);

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                out.ok = false;
                out.errorMessage = "PlayerCharacter unavailable";
                return out;
            }

            auto& coord = App::SynthesisCoordinator::GetSingleton();
            const Engine::SynthesisSettings savedSettings = coord.GetSettings();
            struct RestoreSettingsGuard {
                App::SynthesisCoordinator& c;
                Engine::SynthesisSettings s;
                ~RestoreSettingsGuard() { c.SetSettings(s); }
            } restoreOnExit{ coord, savedSettings };

            auto* nordM = FindCanonicalAdultDonorNpc(kNordRaceLocalId, Foundation::Sex::Male);
            auto* khajF = FindCanonicalAdultDonorNpc(kKhajiitRaceLocalId, Foundation::Sex::Female);
            auto* altmerF = FindCanonicalAdultDonorNpc(kHighElfRaceLocalId, Foundation::Sex::Female);
            auto* argM = FindCanonicalAdultDonorNpc(kArgonianRaceLocalId, Foundation::Sex::Male);
            auto* khajM = FindCanonicalAdultDonorNpc(kKhajiitRaceLocalId, Foundation::Sex::Male);
            auto* argF = FindCanonicalAdultDonorNpc(kArgonianRaceLocalId, Foundation::Sex::Female);

            Engine::SynthesisSettings tier2Settings = savedSettings;
            tier2Settings.beastChimeraTier = Core::BeastChimeraTier::Tier2EquippedParts;
            coord.SetSettings(tier2Settings);

            App::MortalSpawnOutcome outManKhaj{};
            if (nordM && khajF) {
                App::MortalSpawnRequest req{};
                req.anchor = player;
                req.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                req.donorA = nordM;
                req.donorB = khajF;
                req.sexInt = 1;
                req.seed = Foundation::Seed64{ 0x52B20001CAFE0001ull };
                req.displayName = "SanityS2ManKhajiit";
                req.slotKeyPrefix = "sanity_s2_man_khaj";
                outManKhaj = coord.SpawnMortal(req);
                RecordExpected3dActor(outManKhaj, out);
            }

            App::MortalSpawnOutcome outMerArg{};
            if (altmerF && argM) {
                App::MortalSpawnRequest req{};
                req.anchor = player;
                req.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                req.donorA = altmerF;
                req.donorB = argM;
                req.sexInt = 0;
                req.seed = Foundation::Seed64{ 0x52B20002CAFE0002ull };
                req.displayName = "SanityS2MerArgonian";
                req.slotKeyPrefix = "sanity_s2_mer_arg";
                outMerArg = coord.SpawnMortal(req);
                RecordExpected3dActor(outMerArg, out);
            }

            App::MortalSpawnOutcome outBeastCross{};
            if (khajM && argF) {
                App::MortalSpawnRequest req{};
                req.anchor = player;
                req.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                req.donorA = khajM;
                req.donorB = argF;
                req.sexInt = 1;
                req.seed = Foundation::Seed64{ 0x52B20003CAFE0003ull };
                req.displayName = "SanityS2BeastCross";
                req.slotKeyPrefix = "sanity_s2_beast_cross";
                outBeastCross = coord.SpawnMortal(req);
                RecordExpected3dActor(outBeastCross, out);
            }

            // Explicit Tier-1 dominant-parent fallback control
            Engine::SynthesisSettings tier1Settings = savedSettings;
            tier1Settings.beastChimeraTier = Core::BeastChimeraTier::Tier1DominantMorph;
            coord.SetSettings(tier1Settings);

            App::MortalSpawnOutcome outTier1Ctrl{};
            if (nordM && khajF) {
                App::MortalSpawnRequest req{};
                req.anchor = player;
                req.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                req.donorA = nordM;
                req.donorB = khajF;
                req.sexInt = 0;
                req.seed = Foundation::Seed64{ 0x52B20004CAFE0004ull };
                req.displayName = "SanityS2Tier1Ctrl";
                req.slotKeyPrefix = "sanity_s2_tier1_ctrl";
                outTier1Ctrl = coord.SpawnMortal(req);
                RecordExpected3dActor(outTier1Ctrl, out);
            }

            nlohmann::json ctx{
                { "scenario", "s2_chimeras" },
                { "spawns",
                  nlohmann::json{
                      { "manKhajiit",
                        { { "ok", outManKhaj.actor != nullptr },
                          { "slotKey", outManKhaj.slotKey } } },
                      { "merArgonian",
                        { { "ok", outMerArg.actor != nullptr },
                          { "slotKey", outMerArg.slotKey } } },
                      { "beastCross",
                        { { "ok", outBeastCross.actor != nullptr },
                          { "slotKey", outBeastCross.slotKey } } },
                      { "tier1Control",
                        { { "ok", outTier1Ctrl.actor != nullptr },
                          { "slotKey", outTier1Ctrl.slotKey } } }
                  } }
            };
            out.scenarioContextJson = ctx.dump();
            return out;
        }

        SanityStageExecutionOutput ExecuteScenario3Children() {
            SanityStageExecutionOutput out{};
            (void)CleanupSanityTestMortals("sanity_s3_", /*includeCrossSaveScan=*/true);

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                out.ok = false;
                out.errorMessage = "PlayerCharacter unavailable";
                return out;
            }

            auto& coord = App::SynthesisCoordinator::GetSingleton();
            const auto& childCat = Engine::ChildRaceCatalog::GetSingleton();

            bool hasMerChildPack = false;
            bool hasBeastChildPack = false;
            for (const auto* cr : childCat.GetAllChildRaces()) {
                if (!cr) {
                    continue;
                }
                const auto grp = Core::ClassifyMortalMacroGroup(
                    childCat.ClassifyRaceAncestryStem(cr),
                    cr->GetFormEditorID() ? cr->GetFormEditorID() : "");
                if (grp == Core::MortalMacroGroup::Mer) {
                    hasMerChildPack = true;
                } else if (grp == Core::MortalMacroGroup::Beast) {
                    hasBeastChildPack = true;
                }
            }

            auto* nordRaceM = LookupCanonicalAdultRace(kNordRaceLocalId, Foundation::Sex::Male);
            auto* nordM = FindCanonicalAdultDonorNpc(kNordRaceLocalId, Foundation::Sex::Male);
            auto* impF = FindCanonicalAdultDonorNpc(kImperialRaceLocalId, Foundation::Sex::Female);
            auto* altmerF = FindCanonicalAdultDonorNpc(kHighElfRaceLocalId, Foundation::Sex::Female);
            auto* bosmerM = FindCanonicalAdultDonorNpc(kWoodElfRaceLocalId, Foundation::Sex::Male);
            auto* orcM = FindCanonicalAdultDonorNpc(kOrcRaceLocalId, Foundation::Sex::Male);
            auto* orcF = FindCanonicalAdultDonorNpc(kOrcRaceLocalId, Foundation::Sex::Female);
            auto* khajM = FindCanonicalAdultDonorNpc(kKhajiitRaceLocalId, Foundation::Sex::Male);
            auto* khajF = FindCanonicalAdultDonorNpc(kKhajiitRaceLocalId, Foundation::Sex::Female);
            auto* argM = FindCanonicalAdultDonorNpc(kArgonianRaceLocalId, Foundation::Sex::Male);
            auto* argF = FindCanonicalAdultDonorNpc(kArgonianRaceLocalId, Foundation::Sex::Female);

            // 1. Always-valid Human Children (2-donor Female + 0-donor Male)
            App::MortalSpawnOutcome outHumF{};
            if (nordM && impF) {
                App::MortalSpawnRequest req{};
                req.anchor = player;
                req.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                req.donorA = nordM;
                req.donorB = impF;
                req.sexInt = 1;
                req.ageBracket = Foundation::AgeBracket::Child;
                req.seed = Foundation::Seed64{ 0x53C30001CAFE0001ull };
                req.displayName = "SanityS3HumanGirl";
                req.slotKeyPrefix = "sanity_s3_hum_f";
                outHumF = coord.SpawnMortal(req);
                RecordExpected3dActor(outHumF, out);
            }

            App::MortalSpawnRequest reqHumM{};
            reqHumM.anchor = player;
            reqHumM.donorMode = Foundation::DonorMode::ZeroDonorProcedural;
            reqHumM.raceOverride = nordRaceM;
            reqHumM.sexInt = 0;
            reqHumM.ageBracket = Foundation::AgeBracket::Child;
            reqHumM.seed = Foundation::Seed64{ 0x53C30002CAFE0002ull };
            reqHumM.displayName = "SanityS3HumanBoy";
            reqHumM.slotKeyPrefix = "sanity_s3_hum_m";
            const auto outHumM = coord.SpawnMortal(reqHumM);
            RecordExpected3dActor(outHumM, out);

            // 2. Cross-Macro Man x Beast Chimera Children (always valid via Human child fallback or Beast pack)
            App::MortalSpawnOutcome outChimKhaj{};
            if (nordM && khajF) {
                App::MortalSpawnRequest req{};
                req.anchor = player;
                req.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                req.donorA = nordM;
                req.donorB = khajF;
                req.sexInt = 1;
                req.ageBracket = Foundation::AgeBracket::Child;
                req.seed = Foundation::Seed64{ 0x53C30003CAFE0003ull };
                req.displayName = "SanityS3ChimeraKhajKid";
                req.slotKeyPrefix = "sanity_s3_chim_khaj";
                outChimKhaj = coord.SpawnMortal(req);
                RecordExpected3dActor(outChimKhaj, out);
            }

            App::MortalSpawnOutcome outChimArg{};
            if (impF && argM) {
                App::MortalSpawnRequest req{};
                req.anchor = player;
                req.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                req.donorA = impF;
                req.donorB = argM;
                req.sexInt = 0;
                req.ageBracket = Foundation::AgeBracket::Child;
                req.seed = Foundation::Seed64{ 0x53C30004CAFE0004ull };
                req.displayName = "SanityS3ChimeraArgKid";
                req.slotKeyPrefix = "sanity_s3_chim_arg";
                outChimArg = coord.SpawnMortal(req);
                RecordExpected3dActor(outChimArg, out);
            }

            // 3. Setup-Adaptive Pure Non-Human Children (Mer, Orc, Khajiit, Argonian)
            auto runAdaptivePureChild = [&](RE::TESNPC* dA,
                                            RE::TESNPC* dB,
                                            std::int32_t sexInt,
                                            std::uint64_t seedVal,
                                            const char* name,
                                            const char* keyPrefix,
                                            bool expectedPackInstalled) -> nlohmann::json {
                if (!dA || !dB) {
                    return nlohmann::json{
                        { "attempted", false },
                        { "expectedSuccess", false },
                        { "actualSuccess", false },
                        { "leakedSpecOrLink", false }
                    };
                }
                const std::size_t specsBefore = coord.GetRegisteredSpecCount();
                const std::size_t linksBefore = Serialization::GetActiveLinksSnapshot().size();

                App::MortalSpawnRequest req{};
                req.anchor = player;
                req.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                req.donorA = dA;
                req.donorB = dB;
                req.sexInt = sexInt;
                req.ageBracket = Foundation::AgeBracket::Child;
                req.seed = Foundation::Seed64{ seedVal };
                req.displayName = name;
                req.slotKeyPrefix = keyPrefix;
                const auto res = coord.SpawnMortal(req);
                const bool actualOk = (res.actor != nullptr);
                if (actualOk) {
                    RecordExpected3dActor(res, out);
                }

                const std::size_t specsAfter = coord.GetRegisteredSpecCount();
                const std::size_t linksAfter = Serialization::GetActiveLinksSnapshot().size();
                const bool leaked =
                    !actualOk && (specsAfter != specsBefore || linksAfter != linksBefore);

                return nlohmann::json{
                    { "attempted", true },
                    { "expectedSuccess", expectedPackInstalled },
                    { "actualSuccess", actualOk },
                    { "slotKey", res.slotKey },
                    { "actorFormId",
                      res.actor ? std::format("{:08X}", res.actor->GetFormID()) : "00000000" },
                    { "leakedSpecOrLink", leaked }
                };
            };

            nlohmann::json merRes = runAdaptivePureChild(
                altmerF,
                bosmerM,
                1,
                0x53C30005CAFE0005ull,
                "SanityS3PureMerKid",
                "sanity_s3_mer",
                hasMerChildPack);
            nlohmann::json orcRes = runAdaptivePureChild(
                orcM,
                orcF,
                0,
                0x53C30006CAFE0006ull,
                "SanityS3PureOrcKid",
                "sanity_s3_orc",
                hasMerChildPack);
            nlohmann::json khajRes = runAdaptivePureChild(
                khajM,
                khajF,
                1,
                0x53C30007CAFE0007ull,
                "SanityS3PureKhajKid",
                "sanity_s3_khaj",
                hasBeastChildPack);
            nlohmann::json argRes = runAdaptivePureChild(
                argM,
                argF,
                0,
                0x53C30008CAFE0008ull,
                "SanityS3PureArgKid",
                "sanity_s3_arg",
                hasBeastChildPack);

            nlohmann::json ctx{
                { "scenario", "s3_children" },
                { "hasMerChildPack", hasMerChildPack },
                { "hasBeastChildPack", hasBeastChildPack },
                { "coreChildren",
                  nlohmann::json{
                      { "humanGirl",
                        { { "ok", outHumF.actor != nullptr }, { "slotKey", outHumF.slotKey } } },
                      { "humanBoy",
                        { { "ok", outHumM.actor != nullptr }, { "slotKey", outHumM.slotKey } } },
                      { "chimeraKhajiitKid",
                        { { "ok", outChimKhaj.actor != nullptr },
                          { "slotKey", outChimKhaj.slotKey } } },
                      { "chimeraArgonianKid",
                        { { "ok", outChimArg.actor != nullptr },
                          { "slotKey", outChimArg.slotKey } } }
                  } },
                { "adaptiveChildAttempts",
                  nlohmann::json{
                      { "merChild", std::move(merRes) },
                      { "orcChild", std::move(orcRes) },
                      { "khajiitChild", std::move(khajRes) },
                      { "argonianChild", std::move(argRes) }
                  } }
            };
            out.scenarioContextJson = ctx.dump();
            return out;
        }

        SanityStageExecutionOutput ExecuteScenario4Mutations() {
            SanityStageExecutionOutput out{};
            (void)CleanupSanityTestMortals("sanity_s4_", /*includeCrossSaveScan=*/true);

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                out.ok = false;
                out.errorMessage = "PlayerCharacter unavailable";
                return out;
            }

            auto& coord = App::SynthesisCoordinator::GetSingleton();
            auto* nordM = FindCanonicalAdultDonorNpc(kNordRaceLocalId, Foundation::Sex::Male);
            auto* altmerF = FindCanonicalAdultDonorNpc(kHighElfRaceLocalId, Foundation::Sex::Female);

            // 1. Public C ABI (MORWHA_PublicAPI.h v1): Spawn -> Update -> GetMortalHeritage
            const std::uint32_t apiVer = MORWHA_GetApiVersion();
            const bool apiReady = MORWHA_IsReady();
            MORWHA_SpawnParams cSpawn{};
            cSpawn.donorMode =
                (nordM && altmerF) ? MORWHA_DonorMode::TwoDonorOffspring
                                   : MORWHA_DonorMode::ZeroDonorProcedural;
            cSpawn.targetSex = 1;
            cSpawn.ageBracket = MORWHA_AgeBracket::YoungAdult;
            cSpawn.forcePersist = 1u;
            cSpawn.anchorRefFormId = player->GetFormID();
            cSpawn.donorAFormId = nordM ? nordM->GetFormID() : 0u;
            cSpawn.donorBFormId = altmerF ? altmerF->GetFormID() : 0u;
            cSpawn.seed = 0x54D40001CAFE0001ull;
            cSpawn.displayName = "SanityS4CApiInit";
            cSpawn.slotKeyPrefix = "sanity_s4_capi";

            MORWHA_SpawnResult cRes{};
            const bool cSpawnOk = MORWHA_SpawnMortal(&cSpawn, &cRes);
            if (cSpawnOk && cRes.actorFormId != 0u) {
                out.expected3dActorIds.push_back(cRes.actorFormId);
            }

            MORWHA_AiParams cAi{};
            cAi.isProtected = 1;
            cAi.confidence = 3;
            MORWHA_StatsParams cStats{};
            cStats.level = 22u;
            MORWHA_UpdateParams cUpd{};
            cUpd.targetActorFormId = cRes.actorFormId;
            cUpd.displayName = "SanityS4CApiUpdated";
            cUpd.ai = &cAi;
            cUpd.stats = &cStats;
            const bool cUpdateOk = (cRes.actorFormId != 0u) && MORWHA_UpdateMortal(&cUpd);

            MORWHA_HeritageInfo cHeritage{};
            const bool cHeritageOk =
                (cRes.actorFormId != 0u) && MORWHA_GetMortalHeritage(cRes.actorFormId, &cHeritage);
            const auto cUpdatedSpec = FindSpecByKey(cRes.slotKey);

            // 2. JSON API (SpawnMortalJson + UpdateMortalJson + QueryMortalHeritageJson)
            RE::Actor* jsonActor = coord.SpawnMortalJson(
                player,
                R"({"donorMode":"procedural","sex":"male","ageBracket":"Mature","seed":6112510112203964418,"name":"SanityS4JsonInit","slotKeyPrefix":"sanity_s4_json"})");
            bool jsonUpdateOk = false;
            bool jsonHeritageNonEmpty = false;
            std::string jsonSlotKey{};
            if (jsonActor) {
                out.expected3dActorIds.push_back(jsonActor->GetFormID());
                jsonUpdateOk = coord.UpdateMortalJson(
                    jsonActor, R"({"name":"SanityS4JsonUpdated","ai":{"isProtected":true}})");
                jsonHeritageNonEmpty = !coord.QueryMortalHeritageJson(jsonActor).empty();
                if (const auto lk = Serialization::FindActiveLinkByActor(
                        Foundation::FormRawId{ jsonActor->GetFormID() })) {
                    jsonSlotKey = lk->slotKey;
                }
            }

            // 3. Partial Reroll (RerollPartMask: makeup | hair) — unmasked clusters stay invariant
            App::MortalSpawnRequest reqReroll{};
            reqReroll.anchor = player;
            reqReroll.donorMode = Foundation::DonorMode::ZeroDonorProcedural;
            reqReroll.raceOverride = LookupCanonicalAdultRace(kNordRaceLocalId, Foundation::Sex::Female);
            reqReroll.sexInt = 1;
            reqReroll.ageBracket = Foundation::AgeBracket::YoungAdult;
            reqReroll.seed = Foundation::Seed64{ 0x54D40003CAFE0003ull };
            reqReroll.displayName = "SanityS4PartialReroll";
            reqReroll.slotKeyPrefix = "sanity_s4_reroll";
            const auto outReroll = coord.SpawnMortal(reqReroll);
            RecordExpected3dActor(outReroll, out);

            bool partialRerollOk = false;
            bool unmaskedMorphsInvariant = false;
            bool unmaskedBodyRaceSexInvariant = false;
            if (outReroll.actor) {
                const auto beforeSpec = FindSpecByKey(outReroll.slotKey);
                State::RerollPartMask mask = 0u;
                (void)State::TryParseRerollPartToken("makeup,hair", mask);

                App::MortalRerollRequest rr{};
                rr.rerollParts = mask;
                partialRerollOk = coord.RerollMortal(outReroll.actor, rr);
                const auto afterSpec = FindSpecByKey(outReroll.slotKey);

                if (partialRerollOk && beforeSpec && afterSpec) {
                    unmaskedMorphsInvariant =
                        (beforeSpec->faceMorphs == afterSpec->faceMorphs);
                    unmaskedBodyRaceSexInvariant =
                        (beforeSpec->raceRef == afterSpec->raceRef) &&
                        (beforeSpec->sex == afterSpec->sex) &&
                        (std::fabs(beforeSpec->weight - afterSpec->weight) < 1.0e-4f) &&
                        (std::fabs(beforeSpec->height - afterSpec->height) < 1.0e-4f);
                }
            }

            // 4. GrowUpMortal: (a) MORWHA child -> adult (keep mode), (b) External Skyrim.esm child TESNPC -> adult
            App::MortalSpawnRequest reqKid{};
            reqKid.anchor = player;
            reqKid.donorMode =
                (nordM && altmerF) ? Foundation::DonorMode::TwoDonorOffspring
                                   : Foundation::DonorMode::ZeroDonorProcedural;
            reqKid.donorA = nordM;
            reqKid.donorB = altmerF;
            reqKid.sexInt = 1;
            reqKid.ageBracket = Foundation::AgeBracket::Child;
            reqKid.seed = Foundation::Seed64{ 0x54D40004CAFE0004ull };
            reqKid.displayName = "SanityS4MorwhaKidSrc";
            reqKid.slotKeyPrefix = "sanity_s4_kid_src";
            const auto outKidSrc = coord.SpawnMortal(reqKid);
            RecordExpected3dActor(outKidSrc, out);

            App::MortalSpawnOutcome outGrownMorwha{};
            if (outKidSrc.actor) {
                App::MortalGrowUpRequest growReq{};
                growReq.childForm = outKidSrc.actor;
                growReq.anchor = player;
                growReq.ageBracket = Foundation::AgeBracket::YoungAdult;
                growReq.replaceChild = false;
                growReq.displayName = "SanityS4GrownFromMorwhaKid";
                growReq.slotKeyPrefix = "sanity_s4_grown_morwha";
                outGrownMorwha = coord.GrowUpMortal(growReq);
                RecordExpected3dActor(outGrownMorwha, out);
            }

            App::MortalSpawnOutcome outGrownExt{};
            RE::TESNPC* extChildNpc = FindCanonicalExternalChildNpc();
            if (extChildNpc) {
                App::MortalGrowUpRequest growExt{};
                growExt.childForm = extChildNpc;
                growExt.anchor = player;
                growExt.parentA = nordM;
                growExt.parentB = altmerF;
                growExt.ageBracket = Foundation::AgeBracket::YoungAdult;
                growExt.replaceChild = false;
                growExt.seed = Foundation::Seed64{ 0x54D40005CAFE0005ull };
                growExt.displayName = "SanityS4GrownFromExternalKid";
                growExt.slotKeyPrefix = "sanity_s4_grown_ext";
                outGrownExt = coord.GrowUpMortal(growExt);
                RecordExpected3dActor(outGrownExt, out);
            }

            nlohmann::json ctx{
                { "scenario", "s4_mutations" },
                { "cApiChecks",
                  nlohmann::json{
                      { "apiVersion", apiVer },
                      { "isReady", apiReady },
                      { "spawnOk", cSpawnOk },
                      { "slotKey", std::string(cRes.slotKey) },
                      { "updateOk", cUpdateOk },
                      { "updatedNameMatches",
                        cUpdatedSpec.has_value() &&
                            cUpdatedSpec->displayName == "SanityS4CApiUpdated" },
                      { "updatedLevelMatches",
                        cUpdatedSpec.has_value() && cUpdatedSpec->stats.level == 22u },
                      { "updatedProtectedMatches",
                        cUpdatedSpec.has_value() && cUpdatedSpec->ai.isProtected },
                      { "heritageOk", cHeritageOk && cHeritage.isMorwhaMortal == 1u },
                      { "heritageIsMixed", cHeritage.isMixedHeritage == 1u }
                  } },
                { "jsonApiChecks",
                  nlohmann::json{
                      { "spawnOk", jsonActor != nullptr },
                      { "slotKey", jsonSlotKey },
                      { "updateOk", jsonUpdateOk },
                      { "heritageNonEmpty", jsonHeritageNonEmpty }
                  } },
                { "partialRerollChecks",
                  nlohmann::json{
                      { "spawnOk", outReroll.actor != nullptr },
                      { "slotKey", outReroll.slotKey },
                      { "rerollOk", partialRerollOk },
                      { "unmaskedMorphsInvariant", unmaskedMorphsInvariant },
                      { "unmaskedBodyRaceSexInvariant", unmaskedBodyRaceSexInvariant }
                  } },
                { "growUpChecks",
                  nlohmann::json{
                      { "morwhaKidSourceOk", outKidSrc.actor != nullptr },
                      { "morwhaKidSlotKey", outKidSrc.slotKey },
                      { "grownMorwhaOk", outGrownMorwha.actor != nullptr },
                      { "grownMorwhaSlotKey", outGrownMorwha.slotKey },
                      { "externalChildFound", extChildNpc != nullptr },
                      { "grownExternalOk", outGrownExt.actor != nullptr },
                      { "grownExternalSlotKey", outGrownExt.slotKey }
                  } }
            };
            out.scenarioContextJson = ctx.dump();
            return out;
        }

        SanityStageExecutionOutput ExecuteScenario5PreSave() {
            SanityStageExecutionOutput out{};
            (void)CleanupSanityTestMortals("sanity_s5_", /*includeCrossSaveScan=*/true);

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                out.ok = false;
                out.errorMessage = "PlayerCharacter unavailable";
                return out;
            }

            auto& coord = App::SynthesisCoordinator::GetSingleton();
            auto* khajRaceF = LookupCanonicalAdultRace(kKhajiitRaceLocalId, Foundation::Sex::Female);
            auto* nordM = FindCanonicalAdultDonorNpc(kNordRaceLocalId, Foundation::Sex::Male);
            auto* khajF = FindCanonicalAdultDonorNpc(kKhajiitRaceLocalId, Foundation::Sex::Female);

            // 1. Gen-1 Dynamic Donor (Khajiit Female, committed = false pre-save)
            App::MortalSpawnRequest reqGen1{};
            reqGen1.anchor = player;
            reqGen1.donorMode = Foundation::DonorMode::ZeroDonorProcedural;
            reqGen1.raceOverride = khajRaceF;
            reqGen1.sexInt = 1;
            reqGen1.ageBracket = Foundation::AgeBracket::YoungAdult;
            reqGen1.seed = Foundation::Seed64{ 0x55E50001CAFE0001ull };
            reqGen1.displayName = "SanityS5Gen1Donor";
            reqGen1.slotKeyPrefix = "sanity_s5_gen1";
            const auto outGen1 = coord.SpawnMortal(reqGen1);
            RecordExpected3dActor(outGen1, out);

            // 2. Gen-2 Transitive Offspring (Gen-1 Dynamic Actor x Nord Donor -> exercises donorASlotKey + hybrid skin re-hydration)
            App::MortalSpawnOutcome outGen2{};
            if (outGen1.actor) {
                App::MortalSpawnRequest reqGen2{};
                reqGen2.anchor = player;
                reqGen2.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                reqGen2.donorA = outGen1.actor;
                reqGen2.donorB = nordM ? static_cast<RE::TESForm*>(nordM)
                                       : static_cast<RE::TESForm*>(player);
                reqGen2.sexInt = 1;
                reqGen2.ageBracket = Foundation::AgeBracket::YoungAdult;
                reqGen2.seed = Foundation::Seed64{ 0x55E50002CAFE0002ull };
                reqGen2.displayName = "SanityS5Gen2Offspring";
                reqGen2.slotKeyPrefix = "sanity_s5_gen2";
                outGen2 = coord.SpawnMortal(reqGen2);
                RecordExpected3dActor(outGen2, out);
            }

            // 3. Persisted Young Child (Nord x Khajiit -> exercises child DPF + 0xFF child clone re-hydration across reload)
            App::MortalSpawnOutcome outKid{};
            if (nordM && khajF) {
                App::MortalSpawnRequest reqKid{};
                reqKid.anchor = player;
                reqKid.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                reqKid.donorA = nordM;
                reqKid.donorB = khajF;
                reqKid.sexInt = 1;
                reqKid.ageBracket = Foundation::AgeBracket::Child;
                reqKid.seed = Foundation::Seed64{ 0x55E50003CAFE0003ull };
                reqKid.displayName = "SanityS5PersistedKid";
                reqKid.slotKeyPrefix = "sanity_s5_kid";
                outKid = coord.SpawnMortal(reqKid);
                RecordExpected3dActor(outKid, out);
            }

            nlohmann::json ctx{
                { "scenario", "s5_pre_save" },
                { "spawns",
                  nlohmann::json{
                      { "gen1Donor",
                        { { "ok", outGen1.actor != nullptr }, { "slotKey", outGen1.slotKey } } },
                      { "gen2Offspring",
                        { { "ok", outGen2.actor != nullptr }, { "slotKey", outGen2.slotKey } } },
                      { "persistedKid",
                        { { "ok", outKid.actor != nullptr }, { "slotKey", outKid.slotKey } } }
                  } }
            };
            out.scenarioContextJson = ctx.dump();
            return out;
        }

        SanityStageExecutionOutput ExecuteScenario5StageUncommitted() {
            SanityStageExecutionOutput out{};
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                out.ok = false;
                out.errorMessage = "PlayerCharacter unavailable";
                return out;
            }

            App::MortalSpawnRequest req{};
            req.anchor = player;
            req.donorMode = Foundation::DonorMode::ZeroDonorProcedural;
            req.sexInt = 0;
            req.ageBracket = Foundation::AgeBracket::YoungAdult;
            req.seed = Foundation::Seed64{ 0x55E5DEADCAFE9999ull };
            req.displayName = "SanityS5UnsavedDiscard";
            req.slotKeyPrefix = "sanity_s5_uncommitted";
            const auto spawned = App::SynthesisCoordinator::GetSingleton().SpawnMortal(req);
            RecordExpected3dActor(spawned, out);

            nlohmann::json ctx{
                { "scenario", "s5_staged_uncommitted" },
                { "stagedOk", spawned.actor != nullptr },
                { "stagedSlotKey", spawned.slotKey }
            };
            out.scenarioContextJson = ctx.dump();
            return out;
        }

        SanityStageExecutionOutput ExecuteScenario5PostLoad() {
            SanityStageExecutionOutput out{};
            const auto links = Serialization::GetActiveLinksSnapshot();
            const auto specs =
                App::SynthesisCoordinator::GetSingleton().GetRegisteredSpecsSnapshot();

            std::size_t s5ActiveLinkCount = 0u;
            bool leakedStagedUncommittedLink = false;
            bool leakedStagedUncommittedSpec = false;

            for (const auto& lk : links) {
                if (lk.slotKey.starts_with("sanity_s5_uncommitted")) {
                    leakedStagedUncommittedLink = true;
                }
                if (lk.slotKey.starts_with("sanity_s5_")) {
                    ++s5ActiveLinkCount;
                    if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(lk.actorRefId.raw());
                        actor && !actor->IsDeleted()) {
                        (void)Engine::Mortal3dSyncService::GetSingleton().QueueActor3dSync(actor);
                        out.expected3dActorIds.push_back(actor->GetFormID());
                    }
                }
            }
            for (const auto& sp : specs) {
                if (sp.slotKey.starts_with("sanity_s5_uncommitted")) {
                    leakedStagedUncommittedSpec = true;
                }
            }

            nlohmann::json ctx{
                { "scenario", "s5_post_load" },
                { "s5ActiveLinkCount", s5ActiveLinkCount },
                { "leakedStagedUncommittedLink", leakedStagedUncommittedLink },
                { "leakedStagedUncommittedSpec", leakedStagedUncommittedSpec }
            };
            out.scenarioContextJson = ctx.dump();
            return out;
        }

        SanityStageExecutionOutput ExecuteScenario5PostGc() {
            SanityStageExecutionOutput out{};
            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                out.ok = false;
                out.errorMessage = "PlayerCharacter unavailable";
                return out;
            }

            auto& coord = App::SynthesisCoordinator::GetSingleton();

            // Stage an ephemeral uncommitted mortal, unlink its world ref, and exercise
            // PurgeUncommittedSpecs() + RunGarbageCollection() while verifying committed S5 mortals survive.
            App::MortalSpawnRequest req{};
            req.anchor = player;
            req.donorMode = Foundation::DonorMode::ZeroDonorProcedural;
            req.sexInt = 1;
            req.ageBracket = Foundation::AgeBracket::YoungAdult;
            req.seed = Foundation::Seed64{ 0x55E5EF00CAFE7777ull };
            req.displayName = "SanityS5Ephemeral";
            req.slotKeyPrefix = "sanity_s5_ephemeral";
            const auto eph = coord.SpawnMortal(req);
            const bool ephSpawned = (eph.actor != nullptr && !eph.slotKey.empty());
            const bool ephPrePurgeExists = ephSpawned && FindSpecByKey(eph.slotKey).has_value();

            if (eph.actor) {
                const RE::FormID aid = eph.actor->GetFormID();
                Engine::Mortal3dSyncService::GetSingleton().CancelActor3dSync(aid);
                eph.actor->Disable();
                if ((aid & 0xFF000000u) == 0xFF000000u) {
                    eph.actor->SetDelete(true);
                }
                Serialization::UnregisterSpawnedLink(Foundation::FormRawId{ aid });
            }

            const std::size_t purgedUncommitted = coord.PurgeUncommittedSpecs();
            const bool ephPurged = ephSpawned && !FindSpecByKey(eph.slotKey).has_value();
            const auto gcReport = coord.RunGarbageCollection(/*includeCrossSaveScan=*/true);

            nlohmann::json ctx{
                { "scenario", "s5_post_gc" },
                { "ephemeralSpawned", ephSpawned },
                { "ephemeralSlotKey", eph.slotKey },
                { "ephemeralPrePurgeSpecExists", ephPrePurgeExists },
                { "purgedUncommittedCount", purgedUncommitted },
                { "ephemeralPurgedCleanly", ephPurged },
                { "gcReportOk", gcReport.ok },
                { "gcScannedCoSaveCount", gcReport.scannedCoSaveCount },
                { "gcMatchedMorwhaSaveCount", gcReport.matchedMorwhaSaveCount }
            };
            out.scenarioContextJson = ctx.dump();
            return out;
        }

    }  // namespace

    std::pair<std::size_t, std::size_t> CleanupSanityTestMortals(
        std::string_view slotKeyPrefix,
        bool includeCrossSaveScan) {
        if (slotKeyPrefix.empty()) {
            return { 0u, 0u };
        }

        const auto links = Serialization::GetActiveLinksSnapshot();
        std::size_t deletedActors = 0u;
        for (const auto& link : links) {
            if (!link.slotKey.starts_with(slotKeyPrefix)) {
                continue;
            }
            const RE::FormID rawId = link.actorRefId.raw();
            Engine::Mortal3dSyncService::GetSingleton().CancelActor3dSync(rawId);
            if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(rawId);
                actor && !actor->IsDeleted()) {
                actor->Disable();
                if ((rawId & 0xFF000000u) == 0xFF000000u) {
                    actor->SetDelete(true);
                }
                ++deletedActors;
            }
            Serialization::UnregisterSpawnedLink(link.actorRefId);
        }

        const std::size_t purgedSpecs =
            App::SynthesisCoordinator::GetSingleton().PurgePrefixedSpecs(
                slotKeyPrefix, includeCrossSaveScan);
        return { deletedActors, purgedSpecs };
    }

    std::vector<SanityStageJob> BuildScenario1AdultStages(bool cleanupAfterDump) {
        return {
            SanityStageJob{
                .stageLabel = "S1 (Adults & Topology)",
                .dumpTag = "s1_adults",
                .cleanupPrefixAfterDump = cleanupAfterDump ? "sanity_s1_" : "",
                .executeFn = &ExecuteScenario1Adults }
        };
    }

    std::vector<SanityStageJob> BuildScenario2ChimeraStages(bool cleanupAfterDump) {
        return {
            SanityStageJob{
                .stageLabel = "S2 (Chimeras & Hybrid Skins)",
                .dumpTag = "s2_chimeras",
                .cleanupPrefixAfterDump = cleanupAfterDump ? "sanity_s2_" : "",
                .executeFn = &ExecuteScenario2Chimeras }
        };
    }

    std::vector<SanityStageJob> BuildScenario3ChildrenStages(bool cleanupAfterDump) {
        return {
            SanityStageJob{
                .stageLabel = "S3 (Multi-Setup Children)",
                .dumpTag = "s3_children",
                .cleanupPrefixAfterDump = cleanupAfterDump ? "sanity_s3_" : "",
                .executeFn = &ExecuteScenario3Children }
        };
    }

    std::vector<SanityStageJob> BuildScenario4MutationStages(bool cleanupAfterDump) {
        return {
            SanityStageJob{
                .stageLabel = "S4 (C-API, JSON, Reroll & GrowUp)",
                .dumpTag = "s4_mutations",
                .cleanupPrefixAfterDump = cleanupAfterDump ? "sanity_s4_" : "",
                .executeFn = &ExecuteScenario4Mutations }
        };
    }

    std::vector<SanityStageJob> BuildScenario5PreSaveStages() {
        return {
            SanityStageJob{
                .stageLabel = "S5 Pre-Save (2-Gen Lineage & Child Persistence)",
                .dumpTag = "s5_pre_save",
                .cleanupPrefixAfterDump = "",
                .executeFn = &ExecuteScenario5PreSave }
        };
    }

    std::vector<SanityStageJob> BuildScenario5StageUncommittedStages() {
        return {
            SanityStageJob{
                .stageLabel = "S5 Stage Uncommitted Post-Save Mortal",
                .dumpTag = "s5_staged_uncommitted",
                .cleanupPrefixAfterDump = "",
                .executeFn = &ExecuteScenario5StageUncommitted }
        };
    }

    std::vector<SanityStageJob> BuildScenario5PostLoadStages() {
        return {
            SanityStageJob{
                .stageLabel = "S5 Post-Load Hydration & Parity",
                .dumpTag = "s5_post_load",
                .cleanupPrefixAfterDump = "",
                .executeFn = &ExecuteScenario5PostLoad },
            SanityStageJob{
                .stageLabel = "S5 Post-Load Uncommitted Purge & GC",
                .dumpTag = "s5_post_gc",
                .cleanupPrefixAfterDump = "",
                .executeFn = &ExecuteScenario5PostGc }
        };
    }

    std::vector<SanityStageJob> BuildAllPreSaveStages() {
        std::vector<SanityStageJob> all;
        auto append = [&](std::vector<SanityStageJob>&& part) {
            for (auto& st : part) {
                all.push_back(std::move(st));
            }
        };
        append(BuildScenario1AdultStages(/*cleanupAfterDump=*/true));
        append(BuildScenario2ChimeraStages(/*cleanupAfterDump=*/true));
        append(BuildScenario3ChildrenStages(/*cleanupAfterDump=*/true));
        append(BuildScenario4MutationStages(/*cleanupAfterDump=*/true));
        append(BuildScenario5PreSaveStages());
        return all;
    }

}  // namespace MORWHA::Bridge::Papyrus
