#include "morwha/bridge_papyrus/ConsoleKidCommands.h"

#include "ConsoleGrowCommand.h"
#include "ConsoleRacePairSpawner.h"
#include "morwha/app/SynthesisCoordinator.h"
#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/HybridSkinService.h"

#include <array>
#include <cctype>
#include <charconv>
#include <format>
#include <string>
#include <string_view>

namespace MORWHA::Bridge::Papyrus {

    namespace {

        constexpr std::array<std::string_view, 6> kKidHostCandidates = {
            "ToggleWaterRadius",
            "DumpNiUpdates",
            "ToggleCastShadows",
            "TestSeenData",
            "ClearAdaptedLight",
            "DumpTexturePalette",
        };

        void PrintKidConsoleLine(std::string_view message) {
            if (auto* console = RE::ConsoleLog::GetSingleton()) {
                const std::string owned(message);
                console->Print("%s", owned.c_str());
            }
        }

        [[nodiscard]] std::string_view TrimKidView(std::string_view sv) noexcept {
            while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) {
                sv.remove_prefix(1);
            }
            while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) {
                sv.remove_suffix(1);
            }
            return sv;
        }

        [[nodiscard]] std::string_view StripKidQuotes(std::string_view sv) noexcept {
            sv = TrimKidView(sv);
            if (sv.size() >= 2 &&
                ((sv.front() == '"' && sv.back() == '"') ||
                 (sv.front() == '\'' && sv.back() == '\''))) {
                sv = TrimKidView(sv.substr(1, sv.size() - 2));
            }
            return sv;
        }

        [[nodiscard]] bool KidEqualsIgnoreCase(std::string_view a, std::string_view b) noexcept {
            if (a.size() != b.size()) {
                return false;
            }
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(a[i])) !=
                    std::tolower(static_cast<unsigned char>(b[i]))) {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] bool TryParseKidSex(std::string_view token, std::int32_t& outSex) noexcept {
            if (KidEqualsIgnoreCase(token, "female") ||
                KidEqualsIgnoreCase(token, "f") ||
                KidEqualsIgnoreCase(token, "girl") ||
                token == "1") {
                outSex = 1;
                return true;
            }
            if (KidEqualsIgnoreCase(token, "male") ||
                KidEqualsIgnoreCase(token, "m") ||
                KidEqualsIgnoreCase(token, "boy") ||
                token == "0") {
                outSex = 0;
                return true;
            }
            return false;
        }

        [[nodiscard]] RE::Actor* ResolveKidCrosshairOrConsoleActor(RE::TESObjectREFR* consoleRef) {
            if (consoleRef) {
                if (auto* refActor = consoleRef->As<RE::Actor>()) {
                    return refActor;
                }
            }
            if (auto* pick = RE::CrosshairPickData::GetSingleton()) {
                const auto handle = pick->GetActiveTarget();
                if (const auto refPtr = handle.get()) {
                    if (auto* pickActor = refPtr->As<RE::Actor>()) {
                        return pickActor;
                    }
                }
            }
            return nullptr;
        }

        [[nodiscard]] bool TryParseKidActorToken(std::string_view token, RE::Actor*& outActor) {
            outActor = nullptr;
            if (token.empty()) {
                return false;
            }
            if (KidEqualsIgnoreCase(token, "player")) {
                outActor = RE::PlayerCharacter::GetSingleton();
                return outActor != nullptr;
            }
            std::string_view hexStr = token;
            if (hexStr.size() >= 2 && hexStr[0] == '0' && (hexStr[1] == 'x' || hexStr[1] == 'X')) {
                hexStr.remove_prefix(2);
            }
            if (hexStr.empty() || hexStr.size() > 8) {
                return false;
            }
            for (const unsigned char ch : hexStr) {
                if (!std::isxdigit(ch)) {
                    return false;
                }
            }
            std::uint32_t formId = 0;
            const auto [ptr, ec] =
                std::from_chars(hexStr.data(), hexStr.data() + hexStr.size(), formId, 16);
            if (ec != std::errc{} || ptr != hexStr.data() + hexStr.size() || formId == 0) {
                return false;
            }
            if (formId == 0x00000014u) {
                outActor = RE::PlayerCharacter::GetSingleton();
                return outActor != nullptr;
            }
            outActor = RE::TESForm::LookupByID<RE::Actor>(formId);
            return outActor != nullptr;
        }

        [[nodiscard]] bool IsKidGameSessionReady() {
            if (auto* ui = RE::UI::GetSingleton(); ui && ui->IsMenuOpen(RE::MainMenu::MENU_NAME)) {
                return false;
            }
            auto* player = RE::PlayerCharacter::GetSingleton();
            return player != nullptr && player->GetParentCell() != nullptr;
        }

        void PrintKidUsage() {
            PrintKidConsoleLine("MORWHA Young Child ('morwha_kid' / 'mkid') Usage:");
            PrintKidConsoleLine("  mkid [female|male] [Race] [\"Name\"]                  -> Spawn 0-donor young child");
            PrintKidConsoleLine("  mkid rel [actorHex|player] [sex] [Race] [\"Name\"]    -> Spawn 1-donor relative child");
            PrintKidConsoleLine("  mkid child [parentA] [parentB] [sex] [Race] [\"Name\"] -> Spawn 2-donor young child");
            PrintKidConsoleLine("  mkid grow [childHex] [parentA] [parentB] [age] [keep|replace] [Race] [\"Name\"] -> Grow child into adult");
            PrintKidConsoleLine("  mkid <RaceARaceB>                                    -> Spawn 3M + 3F young children (e.g. NordNord, NordAltmer, NordKhajiit)");
            PrintKidConsoleLine("  mkid status                                          -> Show installed child race packs, .tri regime & tail/skin readiness");
            PrintKidConsoleLine("  (Tip: 'mspawn reroll', 'mspawn list', and 'mspawn diag' work on spawned children too!)");
        }

        void PrintKidStatus() {
            const auto& coord = App::SynthesisCoordinator::GetSingleton();
            const auto settings = coord.GetSettings();
            const auto& hyb = Engine::HybridSkinService::GetSingleton();
            const bool furChildReady =
                hyb.IsChildCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidKhajiitFur,
                    Foundation::Sex::Female,
                    settings.enableGeneratedHybridSkins) &&
                hyb.IsChildCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidKhajiitFur,
                    Foundation::Sex::Male,
                    settings.enableGeneratedHybridSkins);
            const bool scaleChildReady =
                hyb.IsChildCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidArgonianLizard,
                    Foundation::Sex::Female,
                    settings.enableGeneratedHybridSkins) &&
                hyb.IsChildCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidArgonianLizard,
                    Foundation::Sex::Male,
                    settings.enableGeneratedHybridSkins);
            PrintKidConsoleLine(std::format(
                "MORWHA Kid Status: {}, childHybridSkins=[khajiitFur={}, argonianScales={}], stencils={}",
                Engine::ChildRaceCatalog::GetSingleton().FormatStatusSummary(),
                furChildReady ? "ready" : "off",
                scaleChildReady ? "ready" : "off",
                hyb.GetDiscoveredStencilCount()));
        }

        bool ExecuteMorwhaKidConsoleCommand(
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
            char rawArg3[0x400]{};
            char rawArg4[0x400]{};
            char rawArg5[0x400]{};
            char rawArg6[0x400]{};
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
                        static_cast<char*>(rawArg2),
                        static_cast<char*>(rawArg3),
                        static_cast<char*>(rawArg4),
                        static_cast<char*>(rawArg5),
                        static_cast<char*>(rawArg6))) {
                    PrintKidConsoleLine("MORWHA Kid: Failed to parse console parameters.");
                    PrintKidUsage();
                    return true;
                }
            }
            rawArg1[sizeof(rawArg1) - 1] = '\0';
            rawArg2[sizeof(rawArg2) - 1] = '\0';
            rawArg3[sizeof(rawArg3) - 1] = '\0';
            rawArg4[sizeof(rawArg4) - 1] = '\0';
            rawArg5[sizeof(rawArg5) - 1] = '\0';
            rawArg6[sizeof(rawArg6) - 1] = '\0';

            const std::string_view arg1 = StripKidQuotes(rawArg1);
            const std::string_view arg2 = StripKidQuotes(rawArg2);
            const std::string_view arg3 = StripKidQuotes(rawArg3);
            const std::string_view arg4 = StripKidQuotes(rawArg4);
            const std::string_view arg5 = StripKidQuotes(rawArg5);
            const std::string_view arg6 = StripKidQuotes(rawArg6);

            if (KidEqualsIgnoreCase(arg1, "help") || arg1 == "?") {
                PrintKidUsage();
                return true;
            }
            if (KidEqualsIgnoreCase(arg1, "status")) {
                PrintKidStatus();
                return true;
            }

            if (!IsKidGameSessionReady()) {
                PrintKidConsoleLine(
                    "MORWHA Kid: Load a save game (or start a new game) before spawning children.");
                return true;
            }

            auto* player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                PrintKidConsoleLine("MORWHA Kid: PlayerCharacter unavailable.");
                return true;
            }

            if (TryExecuteRacePairBatchSpawn(arg1, Foundation::AgeBracket::Child, player)) {
                return true;
            }

            if (KidEqualsIgnoreCase(arg1, "grow") || KidEqualsIgnoreCase(arg1, "growup")) {
                ExecuteGrowUpConsoleSubcommand(
                    a_thisObj, std::array<std::string_view, 5>{ arg2, arg3, arg4, arg5, arg6 });
                return true;
            }

            const bool isRelativeCmd =
                KidEqualsIgnoreCase(arg1, "rel") || KidEqualsIgnoreCase(arg1, "relative");
            const bool isExplicitOffspringCmd =
                KidEqualsIgnoreCase(arg1, "child") || KidEqualsIgnoreCase(arg1, "offspring");

            RE::Actor* directFirstActor = nullptr;
            const bool isShorthandOffspring =
                !isRelativeCmd && !isExplicitOffspringCmd && TryParseKidActorToken(arg1, directFirstActor);

            if (isRelativeCmd || isExplicitOffspringCmd || isShorthandOffspring) {
                const std::array<std::string_view, 6> tokens = isShorthandOffspring
                    ? std::array<std::string_view, 6>{ arg1, arg2, arg3, arg4, arg5, arg6 }
                    : std::array<std::string_view, 6>{ arg2, arg3, arg4, arg5, arg6, {} };
                const std::size_t maxActorArgs = isRelativeCmd ? 1u : 2u;

                std::array<RE::Actor*, 2> parsedActors{};
                std::size_t parsedActorCount = 0u;
                std::int32_t sexInt = -1;
                bool hasSex = false;
                RE::TESRace* raceOverride = nullptr;
                std::string name;

                for (const std::string_view tok : tokens) {
                    if (tok.empty()) {
                        continue;
                    }
                    std::int32_t tmpSex = -1;
                    if (!hasSex && TryParseKidSex(tok, tmpSex)) {
                        sexInt = tmpSex;
                        hasSex = true;
                        continue;
                    }
                    RE::Actor* tmpActor = nullptr;
                    if (parsedActorCount < maxActorArgs && TryParseKidActorToken(tok, tmpActor)) {
                        parsedActors[parsedActorCount++] = tmpActor;
                        continue;
                    }
                    if (!raceOverride) {
                        if (auto* foundRace = FindRaceByToken(tok)) {
                            raceOverride = foundRace;
                            continue;
                        }
                    }
                    if (name.empty()) {
                        name = std::string(tok);
                        continue;
                    }
                    PrintKidConsoleLine(std::format("MORWHA Kid: Unrecognized argument '{}'.", tok));
                    PrintKidUsage();
                    return true;
                }

                RE::Actor* worldTarget = ResolveKidCrosshairOrConsoleActor(a_thisObj);
                if (isRelativeCmd) {
                    RE::Actor* donorA = (parsedActorCount >= 1u)
                        ? parsedActors[0]
                        : (worldTarget ? worldTarget : player);
                    App::MortalSpawnRequest req{};
                    req.anchor = player;
                    req.donorMode = Foundation::DonorMode::OneDonorRelative;
                    req.donorA = donorA;
                    req.raceOverride = raceOverride;
                    req.sexInt = sexInt;
                    req.ageBracket = Foundation::AgeBracket::Child;
                    req.displayName = name.empty() ? "Relative Child" : std::move(name);
                    req.slotKeyPrefix = "child_relative";
                    (void)App::SynthesisCoordinator::GetSingleton().SpawnMortalAsync(req, nullptr);
                    return true;
                }

                RE::Actor* parentA = nullptr;
                RE::Actor* parentB = nullptr;
                if (parsedActorCount >= 2u) {
                    parentA = parsedActors[0];
                    parentB = parsedActors[1];
                } else if (parsedActorCount == 1u) {
                    RE::Actor* tokActor = parsedActors[0];
                    if (worldTarget && !worldTarget->IsPlayerRef() && worldTarget != tokActor) {
                        parentA = worldTarget;
                        parentB = tokActor;
                    } else {
                        parentA = player;
                        parentB = tokActor;
                    }
                } else {
                    parentA = player;
                    parentB = worldTarget;
                }

                if (!parentA || !parentB || parentA == parentB) {
                    PrintKidConsoleLine(
                        "MORWHA Kid: Offspring synthesis needs 2 distinct parents (aim at/click an NPC or pass FormIDs: mkid child <hexA> <hexB>).");
                    return true;
                }

                App::MortalSpawnRequest req{};
                req.anchor = player;
                req.donorMode = Foundation::DonorMode::TwoDonorOffspring;
                req.donorA = parentA;
                req.donorB = parentB;
                req.raceOverride = raceOverride;
                req.sexInt = sexInt;
                req.ageBracket = Foundation::AgeBracket::Child;
                req.displayName = name.empty() ? "Offspring Child" : std::move(name);
                req.slotKeyPrefix = "child_offspring";
                (void)App::SynthesisCoordinator::GetSingleton().SpawnMortalAsync(req, nullptr);
                return true;
            }

            const std::array<std::string_view, 6> spawnTokens{ arg1, arg2, arg3, arg4, arg5, arg6 };
            std::size_t startIdx = 0u;
            if (KidEqualsIgnoreCase(spawnTokens[0], "spawn")) {
                startIdx = 1u;
            }

            std::int32_t sexInt = -1;
            bool hasSex = false;
            RE::TESRace* race = nullptr;
            std::string name;

            for (std::size_t i = startIdx; i < spawnTokens.size(); ++i) {
                const std::string_view tok = spawnTokens[i];
                if (tok.empty()) {
                    continue;
                }
                std::int32_t tmpSex = -1;
                if (!hasSex && TryParseKidSex(tok, tmpSex)) {
                    sexInt = tmpSex;
                    hasSex = true;
                    continue;
                }
                if (!race) {
                    if (auto* foundRace = FindRaceByToken(tok)) {
                        race = foundRace;
                        continue;
                    }
                }
                if (name.empty()) {
                    name = std::string(tok);
                    continue;
                }
                PrintKidConsoleLine(std::format("MORWHA Kid: Unrecognized argument '{}'.", tok));
                PrintKidUsage();
                return true;
            }

            RE::Actor* anchor = a_thisObj ? a_thisObj->As<RE::Actor>() : nullptr;
            if (!anchor) {
                anchor = player;
            }

            App::MortalSpawnRequest req{};
            req.anchor = anchor;
            req.donorMode = Foundation::DonorMode::ZeroDonorProcedural;
            req.raceOverride = race;
            req.sexInt = sexInt;
            req.ageBracket = Foundation::AgeBracket::Child;
            req.displayName = name.empty() ? "Child Mortal" : std::move(name);
            req.slotKeyPrefix = "child_mortal";
            (void)App::SynthesisCoordinator::GetSingleton().SpawnMortalAsync(req, nullptr);
            return true;
        }

    }  // namespace

    bool RegisterKidConsoleCommand(std::string_view excludeClaimedSlot) {
        static bool s_kidRegistered = false;
        if (s_kidRegistered) {
            return true;
        }

        RE::SCRIPT_FUNCTION* cmd = nullptr;
        std::string_view claimedSlot{};
        for (const std::string_view candidate : kKidHostCandidates) {
            if (!excludeClaimedSlot.empty() && candidate == excludeClaimedSlot) {
                continue;
            }
            if (auto* found = RE::SCRIPT_FUNCTION::LocateConsoleCommand(candidate);
                found != nullptr && found->compileFunction != nullptr) {
                cmd = found;
                claimedSlot = candidate;
                break;
            }
        }

        if (!cmd) {
            MORWHA_LOG_ERROR("RegisterKidConsoleCommand: Could not locate a second SCRIPT_FUNCTION slot");
            return false;
        }

        static RE::SCRIPT_PARAMETER s_kidParams[] = {
            { "Action, Pair, or Sex (optional)", RE::SCRIPT_PARAM_TYPE::kChar, true },
            { "Arg 2 (optional)", RE::SCRIPT_PARAM_TYPE::kChar, true },
            { "Arg 3 (optional)", RE::SCRIPT_PARAM_TYPE::kChar, true },
            { "Arg 4 (optional)", RE::SCRIPT_PARAM_TYPE::kChar, true },
            { "Arg 5 (optional)", RE::SCRIPT_PARAM_TYPE::kChar, true },
            { "Arg 6 (optional)", RE::SCRIPT_PARAM_TYPE::kChar, true },
        };

        cmd->functionName = "morwha_kid";
        cmd->shortName = "mkid";
        cmd->helpString = "mkid [rel|child|<RaceARaceB>|female|male|status|help] [Args...]";
        cmd->referenceFunction = false;
        cmd->SetParameters(s_kidParams);
        cmd->executeFunction = &ExecuteMorwhaKidConsoleCommand;
        cmd->conditionFunction = nullptr;
        cmd->editorFilter = false;
        cmd->invalidatesCellList = false;

        s_kidRegistered = true;
        MORWHA_LOG_INFO(
            "Registered console command 'morwha_kid' ('mkid') on slot '{}'",
            claimedSlot);
        return true;
    }

}  // namespace MORWHA::Bridge::Papyrus
