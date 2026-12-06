#include "morwha/bridge_papyrus/PapyrusInterface.h"

#include "morwha/app/SynthesisCoordinator.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/state/SessionEpoch.h"

#include <RE/N/NativeLatentFunction.h>

#include <cctype>
#include <string>
#include <string_view>

namespace MORWHA::Bridge::Papyrus {

    namespace {

        constexpr const char* kScriptClassName = "MORWHA";

        // Local wrapper around RE::BSScript::NativeFunction because CommonLibVR's
        // NativeLatentFunction.h:31 omits `{}` on `GetRawType<latentR>{}()`.
        template <class LatentR, class... Args>
        class LatentNativeFunction final
            : public RE::BSScript::NativeFunction<
                  true,
                  bool(RE::BSScript::Internal::VirtualMachine*, RE::VMStackID, RE::StaticFunctionTag*, Args...),
                  bool,
                  RE::StaticFunctionTag*,
                  Args...> {
        public:
            using Super = RE::BSScript::NativeFunction<
                true,
                bool(RE::BSScript::Internal::VirtualMachine*, RE::VMStackID, RE::StaticFunctionTag*, Args...),
                bool,
                RE::StaticFunctionTag*,
                Args...>;

            LatentNativeFunction(
                std::string_view fnName,
                std::string_view className,
                typename Super::function_type callback)
                : Super(fnName, className, callback) {
                this->_retType = RE::BSScript::GetRawType<LatentR>{}();
                this->_isLatent = true;
            }
        };

        template <class LatentR, class... Args>
        void BindLatentFunction(
            RE::BSScript::IVirtualMachine* vm,
            std::string_view fnName,
            std::string_view className,
            bool (*callback)(
                RE::BSScript::Internal::VirtualMachine*,
                RE::VMStackID,
                RE::StaticFunctionTag*,
                Args...)) {
            vm->BindNativeMethod(
                new LatentNativeFunction<LatentR, Args...>(fnName, className, callback));
        }

        auto MakeLatentActorCallback(RE::VMStackID stackId, State::SessionEpoch epoch) {
            return [stackId, epoch](App::MortalSpawnOutcome outcome) {
                if (!State::IsSessionEpochCurrent(epoch)) {
                    return;
                }
                if (auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
                    vm && vm->IsWaitingOnLatent(stackId)) {
                    vm->ReturnLatentResult<RE::Actor*>(stackId, outcome.actor);
                }
            };
        }

        std::string GetVersion(RE::StaticFunctionTag*) {
            return App::SynthesisCoordinator::GetSingleton().GetVersion();
        }

        bool IsReady(RE::StaticFunctionTag*) {
            return App::SynthesisCoordinator::GetSingleton().IsReady();
        }

        bool SpawnTestMortal(
            RE::BSScript::Internal::VirtualMachine*,
            RE::VMStackID stackId,
            RE::StaticFunctionTag*,
            RE::Actor* anchor,
            RE::TESRace* race,
            std::int32_t sex,
            RE::BSFixedString name) {
            App::MortalSpawnRequest req{};
            req.anchor = anchor;
            req.donorMode = Foundation::DonorMode::ZeroDonorProcedural;
            req.raceOverride = race;
            req.sexInt = (sex == 0) ? 0 : 1;
            req.displayName = name.c_str() ? std::string(name.c_str()) : std::string{};
            req.slotKeyPrefix = "test_mortal";
            const auto epoch = State::GetSessionEpoch();
            return App::SynthesisCoordinator::GetSingleton().SpawnMortalAsync(
                req, MakeLatentActorCallback(stackId, epoch));
        }

        bool SpawnRelativeMortal(
            RE::BSScript::Internal::VirtualMachine*,
            RE::VMStackID stackId,
            RE::StaticFunctionTag*,
            RE::Actor* anchor,
            RE::Actor* donor,
            RE::TESRace* race,
            std::int32_t sex,
            RE::BSFixedString name) {
            App::MortalSpawnRequest req{};
            req.anchor = anchor;
            req.donorMode = Foundation::DonorMode::OneDonorRelative;
            req.donorA = donor;
            req.raceOverride = race;
            req.sexInt = sex;
            req.displayName = name.c_str() ? std::string(name.c_str()) : std::string{};
            req.slotKeyPrefix = "relative_mortal";
            const auto epoch = State::GetSessionEpoch();
            return App::SynthesisCoordinator::GetSingleton().SpawnMortalAsync(
                req, MakeLatentActorCallback(stackId, epoch));
        }

        bool SpawnOffspringMortal(
            RE::BSScript::Internal::VirtualMachine*,
            RE::VMStackID stackId,
            RE::StaticFunctionTag*,
            RE::Actor* anchor,
            RE::Actor* parentA,
            RE::Actor* parentB,
            RE::TESRace* race,
            std::int32_t sex,
            RE::BSFixedString name) {
            App::MortalSpawnRequest req{};
            req.anchor = anchor;
            req.donorMode = Foundation::DonorMode::TwoDonorOffspring;
            req.donorA = parentA;
            req.donorB = parentB;
            req.raceOverride = race;
            req.sexInt = sex;
            req.displayName = name.c_str() ? std::string(name.c_str()) : std::string{};
            req.slotKeyPrefix = "offspring_mortal";
            const auto epoch = State::GetSessionEpoch();
            return App::SynthesisCoordinator::GetSingleton().SpawnMortalAsync(
                req, MakeLatentActorCallback(stackId, epoch));
        }

        bool RerollMortal(
            RE::StaticFunctionTag*,
            RE::Actor* targetActor,
            RE::TESRace* raceOverride,
            bool rerollRaceFromDonors,
            std::int32_t sexOverride,
            RE::BSFixedString nameOverride) {
            App::MortalRerollRequest req{};
            req.raceOverride = raceOverride;
            req.rerollRaceFromDonors = rerollRaceFromDonors;
            req.sexOverride = sexOverride;
            req.nameOverride =
                nameOverride.c_str() ? std::string(nameOverride.c_str()) : std::string{};
            return App::SynthesisCoordinator::GetSingleton().RerollMortal(targetActor, req);
        }

        bool SpawnMortalJson(
            RE::BSScript::Internal::VirtualMachine*,
            RE::VMStackID stackId,
            RE::StaticFunctionTag*,
            RE::Actor* anchor,
            RE::BSFixedString optionsJson) {
            const auto epoch = State::GetSessionEpoch();
            return App::SynthesisCoordinator::GetSingleton().SpawnMortalJsonAsync(
                anchor,
                optionsJson.c_str() ? std::string_view(optionsJson.c_str()) : std::string_view{},
                MakeLatentActorCallback(stackId, epoch));
        }

        bool UpdateMortalJson(
            RE::StaticFunctionTag*,
            RE::Actor* targetActor,
            RE::BSFixedString patchJson) {
            return App::SynthesisCoordinator::GetSingleton().UpdateMortalJson(
                targetActor,
                patchJson.c_str() ? std::string_view(patchJson.c_str()) : std::string_view{});
        }

        bool GrowUpMortal(
            RE::BSScript::Internal::VirtualMachine*,
            RE::VMStackID stackId,
            RE::StaticFunctionTag*,
            RE::Actor* childActor,
            RE::Actor* anchor,
            RE::Actor* parentA,
            RE::Actor* parentB,
            RE::BSFixedString ageBracketStr,
            bool replaceChild) {
            auto eqCi = [](std::string_view a, std::string_view b) noexcept {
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
            };

            Foundation::AgeBracket age = Foundation::AgeBracket::YoungAdult;
            const std::string_view rawAge =
                ageBracketStr.c_str() ? std::string_view(ageBracketStr.c_str()) : std::string_view{};
            if (!rawAge.empty()) {
                if (eqCi(rawAge, "Mature") || eqCi(rawAge, "adult")) {
                    age = Foundation::AgeBracket::Mature;
                } else if (eqCi(rawAge, "MiddleAged") || eqCi(rawAge, "middle_aged") || eqCi(rawAge, "middle")) {
                    age = Foundation::AgeBracket::MiddleAged;
                } else if (eqCi(rawAge, "Elder") || eqCi(rawAge, "old")) {
                    age = Foundation::AgeBracket::Elder;
                } else if (eqCi(rawAge, "Child") || eqCi(rawAge, "kid")) {
                    MORWHA_LOG_ERROR("MORWHA.GrowUpMortal: Target ageBracket cannot be Child");
                    return false;
                }
            }

            App::MortalGrowUpRequest req{};
            req.childForm = childActor;
            req.anchor = anchor;
            req.parentA = parentA;
            req.parentB = parentB;
            req.ageBracket = age;
            req.replaceChild = replaceChild;
            const auto epoch = State::GetSessionEpoch();
            return App::SynthesisCoordinator::GetSingleton().GrowUpMortalAsync(
                req, MakeLatentActorCallback(stackId, epoch));
        }

        bool GrowUpMortalJson(
            RE::BSScript::Internal::VirtualMachine*,
            RE::VMStackID stackId,
            RE::StaticFunctionTag*,
            RE::Actor* childActor,
            RE::Actor* anchor,
            RE::BSFixedString optionsJson) {
            const auto epoch = State::GetSessionEpoch();
            return App::SynthesisCoordinator::GetSingleton().GrowUpMortalJsonAsync(
                childActor,
                anchor,
                optionsJson.c_str() ? std::string_view(optionsJson.c_str()) : std::string_view{},
                MakeLatentActorCallback(stackId, epoch));
        }

        std::string GetMortalHeritageJson(
            RE::StaticFunctionTag*,
            RE::Actor* targetActor) {
            return App::SynthesisCoordinator::GetSingleton().QueryMortalHeritageJson(targetActor);
        }

    }  // namespace

    bool RegisterPapyrusFunctions(RE::BSScript::IVirtualMachine* vm) {
        if (!vm) {
            MORWHA_LOG_ERROR("RegisterPapyrusFunctions: IVirtualMachine is null");
            return false;
        }

        vm->RegisterFunction("GetVersion", kScriptClassName, GetVersion, true);
        vm->RegisterFunction("IsReady", kScriptClassName, IsReady, true);
        BindLatentFunction<RE::Actor*>(vm, "SpawnTestMortal", kScriptClassName, SpawnTestMortal);
        BindLatentFunction<RE::Actor*>(vm, "SpawnRelativeMortal", kScriptClassName, SpawnRelativeMortal);
        BindLatentFunction<RE::Actor*>(vm, "SpawnOffspringMortal", kScriptClassName, SpawnOffspringMortal);
        vm->RegisterFunction("RerollMortal", kScriptClassName, RerollMortal, false);
        BindLatentFunction<RE::Actor*>(vm, "SpawnMortalJson", kScriptClassName, SpawnMortalJson);
        vm->RegisterFunction("UpdateMortalJson", kScriptClassName, UpdateMortalJson, false);
        BindLatentFunction<RE::Actor*>(vm, "GrowUpMortal", kScriptClassName, GrowUpMortal);
        BindLatentFunction<RE::Actor*>(vm, "GrowUpMortalJson", kScriptClassName, GrowUpMortalJson);
        vm->RegisterFunction("GetMortalHeritageJson", kScriptClassName, GetMortalHeritageJson, false);

        MORWHA_LOG_INFO("Registered MORWHA Papyrus native functions (latent async spawn/grow enabled)");
        return true;
    }

}  // namespace MORWHA::Bridge::Papyrus
