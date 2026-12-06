#include "ConsoleGrowCommand.h"

#include "ConsoleRacePairSpawner.h"
#include "morwha/app/SynthesisCoordinator.h"
#include "morwha/engine/SkseSerializationCallbacks.h"
#include "morwha/engine/TesNpcHydrator.h"

#include <cctype>
#include <charconv>
#include <format>
#include <optional>
#include <string>

namespace MORWHA::Bridge::Papyrus {

    namespace {

        void PrintGrowLine(std::string_view message) {
            if (auto* console = RE::ConsoleLog::GetSingleton()) {
                const std::string owned(message);
                console->Print("%s", owned.c_str());
            }
        }

        [[nodiscard]] bool EqualsCi(std::string_view a, std::string_view b) noexcept {
            if (a.size() != b.size()) {
                return false;
            }
            for (std::size_t i = 0u; i < a.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(a[i])) !=
                    std::tolower(static_cast<unsigned char>(b[i]))) {
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] RE::Actor* ResolveWorldActor(RE::TESObjectREFR* consoleRef) {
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

        [[nodiscard]] bool TryParseActorOrNpcToken(std::string_view token, RE::TESForm*& outForm) {
            outForm = nullptr;
            if (token.empty()) {
                return false;
            }
            if (EqualsCi(token, "player")) {
                outForm = RE::PlayerCharacter::GetSingleton();
                return outForm != nullptr;
            }
            std::string_view hexStr = token;
            if (hexStr.size() >= 2u && hexStr[0] == '0' && (hexStr[1] == 'x' || hexStr[1] == 'X')) {
                hexStr.remove_prefix(2);
            }
            if (hexStr.empty() || hexStr.size() > 8u) {
                return false;
            }
            for (const unsigned char ch : hexStr) {
                if (!std::isxdigit(ch)) {
                    return false;
                }
            }
            std::uint32_t formId = 0u;
            const auto [ptr, ec] =
                std::from_chars(hexStr.data(), hexStr.data() + hexStr.size(), formId, 16);
            if (ec != std::errc{} || ptr != hexStr.data() + hexStr.size() || formId == 0u) {
                return false;
            }
            if (formId == 0x00000014u) {
                outForm = RE::PlayerCharacter::GetSingleton();
                return outForm != nullptr;
            }
            auto* form = RE::TESForm::LookupByID(formId);
            if (form && !form->IsDeleted() && (form->As<RE::Actor>() || form->As<RE::TESNPC>())) {
                outForm = form;
                return true;
            }
            return false;
        }

        [[nodiscard]] bool TryParseGrowAgeToken(
            std::string_view token,
            Foundation::AgeBracket& outAge,
            bool& outWasChildToken) noexcept {
            outWasChildToken = false;
            if (EqualsCi(token, "young") || EqualsCi(token, "youngadult") || EqualsCi(token, "young_adult")) {
                outAge = Foundation::AgeBracket::YoungAdult;
                return true;
            }
            if (EqualsCi(token, "mature") || EqualsCi(token, "adult")) {
                outAge = Foundation::AgeBracket::Mature;
                return true;
            }
            if (EqualsCi(token, "middle") || EqualsCi(token, "middleaged") || EqualsCi(token, "middle_aged")) {
                outAge = Foundation::AgeBracket::MiddleAged;
                return true;
            }
            if (EqualsCi(token, "elder") || EqualsCi(token, "old")) {
                outAge = Foundation::AgeBracket::Elder;
                return true;
            }
            if (EqualsCi(token, "child") || EqualsCi(token, "kid") ||
                EqualsCi(token, "youngchild") || EqualsCi(token, "young_child")) {
                outAge = Foundation::AgeBracket::Child;
                outWasChildToken = true;
                return true;
            }
            return false;
        }

        [[nodiscard]] bool IsFormYoungChild(RE::TESForm* form) noexcept {
            if (!form) {
                return false;
            }
            if (auto* actor = form->As<RE::Actor>()) {
                return Engine::IsEffectiveChildRace(actor->GetRace());
            }
            if (auto* npc = form->As<RE::TESNPC>()) {
                return Engine::IsEffectiveChildRace(npc->GetRace());
            }
            return false;
        }

    }  // namespace

    void ExecuteGrowUpConsoleSubcommand(
        RE::TESObjectREFR* consoleRef,
        const std::array<std::string_view, 5>& trailingTokens) {
        std::array<RE::TESForm*, 3> parsedForms{};
        std::size_t parsedFormCount = 0u;
        Foundation::AgeBracket targetAge = Foundation::AgeBracket::YoungAdult;
        bool hasAge = false;
        std::optional<bool> replaceOverride;
        RE::TESRace* raceOverride = nullptr;
        std::string nameOverride;

        for (const std::string_view tok : trailingTokens) {
            if (tok.empty()) {
                continue;
            }
            if (EqualsCi(tok, "keep") || EqualsCi(tok, "copy") || EqualsCi(tok, "preview")) {
                replaceOverride = false;
                continue;
            }
            if (EqualsCi(tok, "replace") || EqualsCi(tok, "inplace")) {
                replaceOverride = true;
                continue;
            }
            if (!hasAge) {
                Foundation::AgeBracket parsedAge = Foundation::AgeBracket::YoungAdult;
                bool wasChildAge = false;
                if (TryParseGrowAgeToken(tok, parsedAge, wasChildAge)) {
                    if (wasChildAge) {
                        PrintGrowLine(
                            "MORWHA Grow: Target age must be adult (young, mature, middle, or elder).");
                        return;
                    }
                    targetAge = parsedAge;
                    hasAge = true;
                    continue;
                }
            }
            if (parsedFormCount < parsedForms.size()) {
                RE::TESForm* tmpForm = nullptr;
                if (TryParseActorOrNpcToken(tok, tmpForm)) {
                    parsedForms[parsedFormCount++] = tmpForm;
                    continue;
                }
            }
            if (!raceOverride) {
                if (auto* foundRace = FindRaceByToken(tok)) {
                    raceOverride = foundRace;
                    continue;
                }
            }
            if (nameOverride.empty()) {
                nameOverride = std::string(tok);
                continue;
            }
            PrintGrowLine(std::format("MORWHA Grow: Unrecognized argument '{}'.", tok));
            PrintGrowLine(
                "  Usage: mkid grow [childHex] [parentA] [parentB] [young|mature|middle|elder] [keep|replace] [Race] [\"Name\"]");
            return;
        }

        RE::Actor* worldTarget = ResolveWorldActor(consoleRef);
        RE::TESForm* childForm = nullptr;
        RE::TESForm* parentA = nullptr;
        RE::TESForm* parentB = nullptr;

        if (parsedFormCount == 0u) {
            childForm = worldTarget;
        } else if (parsedFormCount == 1u) {
            if (IsFormYoungChild(parsedForms[0])) {
                childForm = parsedForms[0];
            } else {
                childForm = worldTarget;
                parentA = parsedForms[0];
            }
        } else if (parsedFormCount == 2u) {
            if (IsFormYoungChild(parsedForms[0])) {
                childForm = parsedForms[0];
                parentA = parsedForms[1];
            } else {
                childForm = worldTarget;
                parentA = parsedForms[0];
                parentB = parsedForms[1];
            }
        } else {
            childForm = parsedForms[0];
            parentA = parsedForms[1];
            parentB = parsedForms[2];
        }

        if (!childForm) {
            PrintGrowLine(
                "MORWHA Grow: Target a young child (aim/click in console or pass hex FormID: mkid grow <childHex> [parentA] [parentB]).");
            return;
        }

        auto* childActor = childForm->As<RE::Actor>();
        const bool isLiveMorwhaChild =
            childActor != nullptr &&
            Serialization::FindActiveLinkByActor(Foundation::FormRawId{ childActor->GetFormID() }).has_value();

        // Default: in-place replacement for MORWHA-spawned kids; safe side-by-side preview ('keep')
        // for external vanilla/modded children unless 'replace' is explicitly passed.
        const bool replaceChild = replaceOverride.value_or(isLiveMorwhaChild);

        App::MortalGrowUpRequest req{};
        req.childForm = childForm;
        req.anchor = childActor ? childActor : RE::PlayerCharacter::GetSingleton();
        req.parentA = parentA;
        req.parentB = parentB;
        req.raceOverride = raceOverride;
        req.ageBracket = targetAge;
        req.replaceChild = replaceChild;
        req.displayName = std::move(nameOverride);
        req.slotKeyPrefix = "grown_mortal";

        (void)App::SynthesisCoordinator::GetSingleton().GrowUpMortalAsync(req, nullptr);
    }

}  // namespace MORWHA::Bridge::Papyrus
