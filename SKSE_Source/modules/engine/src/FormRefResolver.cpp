#include "morwha/engine/FormRefResolver.h"

namespace MORWHA::Engine {

    State::PluginFormRef MakePluginFormRef(const RE::TESForm* form) {
        if (!form || form->IsDynamicForm()) {
            return {};
        }

        const auto partsOpt = State::DecomposeStaticFormId(form->GetFormID());
        if (!partsOpt) {
            return {};
        }

        // Resolve the owning master from the FormID's compile index rather than form->GetFile(0):
        // on Skyrim.esm placed ACHR references overridden by an ESP (e.g. 3DNPC.esp), GetFile(0)
        // can return the overriding ESP instead of Skyrim.esm, breaking TESDataHandler::LookupForm.
        const RE::TESFile* file = nullptr;
        if (auto* dataHandler = RE::TESDataHandler::GetSingleton()) {
            file = partsOpt->isLight
                       ? dataHandler->LookupLoadedLightModByIndex(partsOpt->pluginIndex)
                       : dataHandler->LookupLoadedModByIndex(static_cast<std::uint8_t>(partsOpt->pluginIndex));
        }
        if (!file) {
            if (const auto* fallback = form->GetFile(0)) {
                const bool indexMatches =
                    partsOpt->isLight
                        ? (fallback->IsLight() && fallback->GetSmallFileCompileIndex() == partsOpt->pluginIndex)
                        : (!fallback->IsLight() && fallback->GetCompileIndex() == static_cast<std::uint8_t>(partsOpt->pluginIndex));
                if (indexMatches) {
                    file = fallback;
                }
            }
        }
        if (!file) {
            return {};
        }

        return State::PluginFormRef{
            .plugin = std::string(file->GetFilename()),
            .localId = partsOpt->localId
        };
    }

    RE::TESForm* ResolvePluginForm(const State::PluginFormRef& ref) {
        if (ref.IsEmpty() || ref.plugin.empty() || ref.localId == 0) {
            return nullptr;
        }
        auto* dataHandler = RE::TESDataHandler::GetSingleton();
        if (!dataHandler) {
            return nullptr;
        }
        const auto* file = dataHandler->LookupModByName(ref.plugin);
        if (!file || file->compileIndex == 0xFF) {
            return nullptr;
        }
        const RE::FormID lookupId =
            file->IsLight() ? (ref.localId & 0x00000FFFu) : (ref.localId & 0x00FFFFFFu);
        return dataHandler->LookupForm(lookupId, ref.plugin);
    }

}  // namespace MORWHA::Engine
