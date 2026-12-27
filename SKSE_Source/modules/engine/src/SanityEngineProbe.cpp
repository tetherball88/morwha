#include "morwha/engine/SanityEngineProbe.h"

#include "morwha/core/MorwhaCore.h"
#include "morwha/engine/ChildRaceCatalog.h"
#include "morwha/engine/ChimeraAccessoryCatalog.h"
#include "morwha/engine/ChimeraEngineSupport.h"
#include "morwha/engine/DpfClient.h"
#include "morwha/engine/EngineLogging.h"
#include "morwha/engine/FormRefResolver.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/HybridSkinService.h"
#include "morwha/engine/Mortal3dSyncService.h"
#include "morwha/engine/MortalHeritageKeywordService.h"
#include "morwha/engine/SkeeOverlayClient.h"
#include "morwha/engine/SkseSerializationCallbacks.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/engine/VfsAssetReader.h"
#include "morwha/state/MorwhaIniConfig.h"
#include "morwha/state/SessionEpoch.h"

#include <RE/A/Actor.h>
#include <RE/B/BGSBipedObjectForm.h>
#include <RE/B/BGSHeadPart.h>
#include <RE/B/BGSKeyword.h>
#include <RE/B/BGSOutfit.h>
#include <RE/B/BSDynamicTriShape.h>
#include <RE/B/BSFaceGenNiNode.h>
#include <RE/B/BSGeometry.h>
#include <RE/B/BSLightingShaderMaterialBase.h>
#include <RE/B/BSLightingShaderProperty.h>
#include <RE/B/BSModelDB.h>
#include <RE/B/BSTriShape.h>
#include <RE/B/BSVisit.h>
#include <RE/B/BGSVoiceType.h>
#include <RE/N/NiAVObject.h>
#include <RE/N/NiNode.h>
#include <RE/N/NiSourceTexture.h>
#include <RE/T/TESClass.h>
#include <RE/T/TESDataHandler.h>
#include <RE/T/TESFile.h>
#include <RE/T/TESNPC.h>
#include <RE/T/TESObjectARMA.h>
#include <RE/T/TESObjectARMO.h>
#include <RE/T/TESRace.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <format>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace MORWHA::Engine {

    namespace {

        constexpr std::string_view kSanityDumpsDir = "Data/SKSE/Plugins/MORWHA/dumps";
        using BipedSlot = RE::BGSBipedObjectForm::BipedObjectSlot;

        [[nodiscard]] std::string SafeCString(const char* s) {
            return s ? std::string(s) : std::string{};
        }

        [[nodiscard]] std::string FormatHexFormId(std::uint32_t rawId) {
            return std::format("{:08X}", rawId);
        }

        [[nodiscard]] std::string SanitizeDumpTag(std::string_view rawTag) {
            std::string out;
            out.reserve(std::min<std::size_t>(rawTag.size(), 40u));
            for (const unsigned char ch : rawTag) {
                if (out.size() >= 40u) {
                    break;
                }
                if (std::isalnum(ch) || ch == '_' || ch == '-') {
                    out.push_back(static_cast<char>(std::tolower(ch)));
                } else if (ch == ' ' && !out.empty() && out.back() != '_') {
                    out.push_back('_');
                }
            }
            while (!out.empty() && (out.back() == '_' || out.back() == '-')) {
                out.pop_back();
            }
            return out.empty() ? std::string("console_manual") : out;
        }

        [[nodiscard]] std::string_view FormatChimeraTierName(Core::BeastChimeraTier tier) noexcept {
            switch (tier) {
            case Core::BeastChimeraTier::Disabled:
                return "off";
            case Core::BeastChimeraTier::Tier1DominantMorph:
                return "tier1";
            case Core::BeastChimeraTier::Tier2EquippedParts:
                return "tier2";
            }
            return "tier1";
        }

        [[nodiscard]] std::string_view FormatTopologyName(Foundation::TopologyPool topo) noexcept {
            switch (topo) {
            case Foundation::TopologyPool::Vanilla:
                return "Vanilla";
            case Foundation::TopologyPool::HighPolyHead:
                return "HighPolyHead";
            case Foundation::TopologyPool::CustomFallback:
                return "CustomFallback";
            }
            return "Vanilla";
        }

        [[nodiscard]] std::string_view FormatAgeBracketName(Foundation::AgeBracket age) noexcept {
            switch (age) {
            case Foundation::AgeBracket::Auto:
                return "Auto";
            case Foundation::AgeBracket::YoungAdult:
                return "YoungAdult";
            case Foundation::AgeBracket::Mature:
                return "Mature";
            case Foundation::AgeBracket::MiddleAged:
                return "MiddleAged";
            case Foundation::AgeBracket::Elder:
                return "Elder";
            case Foundation::AgeBracket::Child:
                return "Child";
            }
            return "YoungAdult";
        }

        [[nodiscard]] std::string_view FormatDonorModeName(Foundation::DonorMode mode) noexcept {
            switch (mode) {
            case Foundation::DonorMode::ZeroDonorProcedural:
                return "ZeroDonorProcedural";
            case Foundation::DonorMode::OneDonorRelative:
                return "OneDonorRelative";
            case Foundation::DonorMode::TwoDonorOffspring:
                return "TwoDonorOffspring";
            }
            return "ZeroDonorProcedural";
        }

        [[nodiscard]] bool WriteJsonTextAtomic(
            const std::filesystem::path& dstPath,
            std::string_view jsonText,
            std::string& outError) {
            std::error_code ec;
            if (const auto parent = dstPath.parent_path(); !parent.empty()) {
                std::filesystem::create_directories(parent, ec);
                if (ec) {
                    outError = std::format("Failed creating dump directory: {}", ec.message());
                    return false;
                }
            }
            std::filesystem::path tmpPath = dstPath;
            tmpPath += ".tmp";
            {
                std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
                if (!out.is_open()) {
                    outError = "Failed opening temporary dump file for writing";
                    return false;
                }
                out.write(jsonText.data(), static_cast<std::streamsize>(jsonText.size()));
                out.flush();
                if (!out.good()) {
                    out.close();
                    std::filesystem::remove(tmpPath, ec);
                    outError = "Failed flushing JSON dump bytes";
                    return false;
                }
            }
            std::filesystem::rename(tmpPath, dstPath, ec);
            if (ec) {
                std::filesystem::copy_file(
                    tmpPath, dstPath, std::filesystem::copy_options::overwrite_existing, ec);
                std::error_code rmEc;
                std::filesystem::remove(tmpPath, rmEc);
                if (ec) {
                    outError = std::format("Failed finalizing dump file: {}", ec.message());
                    return false;
                }
            }
            return true;
        }

        [[nodiscard]] bool AreTngKeywordsPresentInLoadOrder() noexcept {
            return RE::TESForm::LookupByEditorID<RE::BGSKeyword>("TNG_Ignored") != nullptr &&
                   RE::TESForm::LookupByEditorID<RE::BGSKeyword>("TNG_Excluded") != nullptr;
        }

        [[nodiscard]] std::uint32_t ProbeHeadPartChargenTriVertexCount(
            const RE::BGSHeadPart* hp) {
            if (!hp) {
                return 0u;
            }
            // morphs[2] = chargen .tri, morphs[1] = default/expression .tri, morphs[0] = race .tri
            for (const std::size_t slotIdx : { 2u, 1u, 0u }) {
                const char* rawTri = hp->morphs[slotIdx].model.c_str();
                if (!rawTri || rawTri[0] == '\0') {
                    continue;
                }
                const std::string vfsPath = BuildMeshVfsPath(rawTri);
                if (vfsPath.empty()) {
                    continue;
                }
                std::vector<std::uint8_t> triBytes;
                if (!ReadVfsFileBytes(vfsPath, triBytes, 16ull * 1024ull * 1024ull) ||
                    triBytes.empty()) {
                    continue;
                }
                if (const auto tri = Core::LoadTriAsset(triBytes)) {
                    const std::uint32_t vc = Core::GetTriAssetVertexCount(tri.get());
                    if (vc > 0u) {
                        return vc;
                    }
                }
            }
            return 0u;
        }

        [[nodiscard]] std::uint32_t ProbeHeadPartNifVertexCount(
            const RE::BGSHeadPart* hp,
            std::vector<std::uint8_t>* outRawNifBytes = nullptr) {
            if (!hp) {
                return 0u;
            }
            const char* rawModel = hp->model.c_str();
            if (!rawModel || rawModel[0] == '\0') {
                return 0u;
            }
            const std::string vfsPath = BuildMeshVfsPath(rawModel);
            if (vfsPath.empty()) {
                return 0u;
            }
            std::vector<std::uint8_t> localBytes;
            std::vector<std::uint8_t>& nifBytes = outRawNifBytes ? *outRawNifBytes : localBytes;
            nifBytes.clear();
            if (!ReadVfsFileBytes(vfsPath, nifBytes, 16ull * 1024ull * 1024ull) ||
                nifBytes.empty()) {
                return 0u;
            }
            Core::ExtractedHeadScene scene{};
            const char* edid = hp->GetFormEditorID();
            if (Core::ParseHeadSceneNif(nifBytes, scene, edid ? edid : "")) {
                if (const auto* hm = scene.HeadMesh(); hm && hm->vertexCount > 0u) {
                    return hm->vertexCount;
                }
                std::uint32_t maxVerts = 0u;
                for (const auto& blk : scene.allMeshes) {
                    maxVerts = (std::max)(maxVerts, blk.vertexCount);
                }
                return maxVerts;
            }
            return 0u;
        }

        [[nodiscard]] bool LooksLikeDiskTexturePath(std::string_view rawTexPath) noexcept {
            if (rawTexPath.size() < 5u) {
                return false;
            }
            // Runtime FaceGen baked tint targets have synthetic in-memory names without .dds or slashes.
            const bool hasSlash =
                (rawTexPath.find('\\') != std::string_view::npos) ||
                (rawTexPath.find('/') != std::string_view::npos);
            if (!hasSlash) {
                return false;
            }
            const std::string_view tail = rawTexPath.substr(rawTexPath.size() - 4u);
            return HeadPartPoolIndexer::EqualsCaseInsensitive(tail, ".dds");
        }

        [[nodiscard]] bool VfsTextureExists(
            std::string_view rawTexPath,
            std::unordered_map<std::string, bool>& ioCache) {
            if (!LooksLikeDiskTexturePath(rawTexPath)) {
                return true;
            }
            const std::string vfsPath = BuildTextureVfsPath(rawTexPath);
            if (vfsPath.empty()) {
                return false;
            }
            std::string key = vfsPath;
            for (char& ch : key) {
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            }
            if (const auto it = ioCache.find(key); it != ioCache.end()) {
                return it->second;
            }
            std::array<std::uint8_t, 16u> hdr{};
            std::size_t bytesRead = 0u;
            std::size_t totalBytes = 0u;
            const bool ok =
                ReadVfsFileHeaderAndTotalSize(vfsPath, hdr, bytesRead, totalBytes) &&
                bytesRead >= 4u && totalBytes >= 128u;
            ioCache.emplace(std::move(key), ok);
            return ok;
        }

        struct ComputedSetupSummary {
            nlohmann::json setupMatrix{};
            std::string detectedChildRegime{};
            std::string consoleSummary{};
        };

        [[nodiscard]] ComputedSetupSummary BuildSetupMatrix(
            const SynthesisSettings& activeSettings) {
            ComputedSetupSummary out{};

            const auto& childCat = ChildRaceCatalog::GetSingleton();
            const auto& hyb = HybridSkinService::GetSingleton();
            const auto& indexer = HeadPartPoolIndexer::GetSingleton();
            const auto& dpf = DpfClient::GetSingleton();

            nlohmann::json childJson = nlohmann::json::parse(
                childCat.DumpDiagnosticSummaryJson(), nullptr, /*allow_exceptions=*/false);
            if (childJson.is_discarded() || !childJson.is_object()) {
                childJson = nlohmann::json::object();
            }

            nlohmann::json hybJson = nlohmann::json::parse(
                hyb.DumpDiagnosticSummaryJson(), nullptr, /*allow_exceptions=*/false);
            if (hybJson.is_discarded() || !hybJson.is_object()) {
                hybJson = nlohmann::json::object();
            }

            std::size_t manCount = 0u;
            std::size_t merCount = 0u;
            std::size_t beastCount = 0u;
            std::size_t dynTriCount = 0u;
            std::size_t tailBoneCount = 0u;
            bool anyHumanDynTri = false;

            if (childJson.contains("entries") && childJson["entries"].is_array()) {
                for (const auto& entry : childJson["entries"]) {
                    const std::string grp = entry.value("macroGroup", "");
                    const bool dynM = entry.value("dynamicChargenTriMale", false);
                    const bool dynF = entry.value("dynamicChargenTriFemale", false);
                    const bool tailM = entry.value("tailBone01Male", false);
                    const bool tailF = entry.value("tailBone01Female", false);

                    if (grp == "Man") {
                        ++manCount;
                        if (dynM || dynF) {
                            anyHumanDynTri = true;
                        }
                    } else if (grp == "Mer") {
                        ++merCount;
                    } else if (grp == "Beast") {
                        ++beastCount;
                    }
                    if (dynM || dynF) {
                        ++dynTriCount;
                    }
                    if (tailM || tailF) {
                        ++tailBoneCount;
                    }
                }
            }

            bool playableChildOverhaul = false;
            RE::TESRace* sampleHumanChildRace = nullptr;
            for (auto* cRace : childCat.GetAllChildRaces()) {
                if (!cRace) {
                    continue;
                }
                if (!cRace->data.flags.all(RE::RACE_DATA::Flag::kChild)) {
                    playableChildOverhaul = true;
                }
                if (!sampleHumanChildRace &&
                    Core::ClassifyMortalMacroGroup(
                        childCat.ClassifyRaceAncestryStem(cRace),
                        cRace->GetFormEditorID() ? cRace->GetFormEditorID() : "") ==
                        Core::MortalMacroGroup::Man) {
                    sampleHumanChildRace = cRace;
                }
            }

            std::size_t childMorphSamplesBase = 0u;
            std::size_t childMorphSamplesHph = 0u;
            if (sampleHumanChildRace && indexer.IsBuilt()) {
                childMorphSamplesBase =
                    indexer
                        .GatherChildNativeMorphPool(
                            sampleHumanChildRace,
                            Foundation::Sex::Female,
                            Foundation::TopologyPool::Vanilla)
                        .size() +
                    indexer
                        .GatherChildNativeMorphPool(
                            sampleHumanChildRace,
                            Foundation::Sex::Male,
                            Foundation::TopologyPool::Vanilla)
                        .size();
                childMorphSamplesHph =
                    indexer
                        .GatherChildNativeMorphPool(
                            sampleHumanChildRace,
                            Foundation::Sex::Female,
                            Foundation::TopologyPool::HighPolyHead)
                        .size() +
                    indexer
                        .GatherChildNativeMorphPool(
                            sampleHumanChildRace,
                            Foundation::Sex::Male,
                            Foundation::TopologyPool::HighPolyHead)
                        .size();
            }

            std::string childUvMale = "van";
            std::string childUvFemale = "van";
            bool childMsnMale = false;
            bool childMsnFemale = false;
            if (hybJson.contains("childBasePaths") && hybJson["childBasePaths"].is_object()) {
                const auto& cbp = hybJson["childBasePaths"];
                if (cbp.contains("Male") && cbp["Male"].is_object()) {
                    childUvMale = cbp["Male"].value("uvFamily", "van");
                    childMsnMale = cbp["Male"].value("faceUsesModelSpaceNormals", false);
                }
                if (cbp.contains("Female") && cbp["Female"].is_object()) {
                    childUvFemale = cbp["Female"].value("uvFamily", "van");
                    childMsnFemale = cbp["Female"].value("faceUsesModelSpaceNormals", false);
                }
            }

            const bool childHph = indexer.IsChildHighPolyHeadAvailable();
            const bool isRscRegime =
                (childUvFemale == "rsc" || childUvMale == "rsc" ||
                 childMsnFemale || childMsnMale);
            if (isRscRegime) {
                out.detectedChildRegime = childHph ? "rs_children_hph" : "rs_children";
            } else if (anyHumanDynTri) {
                out.detectedChildRegime = "tk_or_simple_morphable";
            } else {
                out.detectedChildRegime = "vanilla_static";
            }

            const bool childHybridFurReady =
                hyb.IsChildCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidKhajiitFur,
                    Foundation::Sex::Female,
                    activeSettings.enableGeneratedHybridSkins) &&
                hyb.IsChildCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidKhajiitFur,
                    Foundation::Sex::Male,
                    activeSettings.enableGeneratedHybridSkins);
            const bool childHybridScaleReady =
                hyb.IsChildCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidArgonianLizard,
                    Foundation::Sex::Female,
                    activeSettings.enableGeneratedHybridSkins) &&
                hyb.IsChildCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidArgonianLizard,
                    Foundation::Sex::Male,
                    activeSettings.enableGeneratedHybridSkins);

            std::string bodyUvMale = "van";
            std::string bodyUvFemale = "van";
            if (hybJson.contains("basePaths") && hybJson["basePaths"].is_object() &&
                hybJson["basePaths"].contains("Humanoid") &&
                hybJson["basePaths"]["Humanoid"].is_object()) {
                const auto& hum = hybJson["basePaths"]["Humanoid"];
                if (hum.contains("Male") && hum["Male"].is_object()) {
                    bodyUvMale = hum["Male"].value("uvFamily", "van");
                }
                if (hum.contains("Female") && hum["Female"].is_object()) {
                    bodyUvFemale = hum["Female"].value("uvFamily", "van");
                }
            }

            const bool adultHybridFurReady =
                hyb.IsCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidKhajiitFur,
                    Foundation::Sex::Female,
                    activeSettings.enableGeneratedHybridSkins) &&
                hyb.IsCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidKhajiitFur,
                    Foundation::Sex::Male,
                    activeSettings.enableGeneratedHybridSkins);
            const bool adultHybridScaleReady =
                hyb.IsCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidArgonianLizard,
                    Foundation::Sex::Female,
                    activeSettings.enableGeneratedHybridSkins) &&
                hyb.IsCoatGroupReadyForSettings(
                    Core::HybridCoatGroup::HumanoidArgonianLizard,
                    Foundation::Sex::Male,
                    activeSettings.enableGeneratedHybridSkins);

            const auto chimeraMods = InspectInstalledChimeraMods();
            const auto tierAvail = QueryActiveChimeraTierAvailability(activeSettings);
            const bool tngLoaded = AreTngKeywordsPresentInLoadOrder();

            out.setupMatrix = nlohmann::json{
                { "childSetup",
                  nlohmann::json{
                      { "initialized", childCat.IsInitialized() },
                      { "detectedRegime", out.detectedChildRegime },
                      { "childUvFamilyMale", childUvMale },
                      { "childUvFamilyFemale", childUvFemale },
                      { "faceUsesModelSpaceNormalsMale", childMsnMale },
                      { "faceUsesModelSpaceNormalsFemale", childMsnFemale },
                      { "installedChildRaceCount", childCat.GetInstalledChildRaceCount() },
                      { "manChildRaceCount", manCount },
                      { "merChildRaceCount", merCount },
                      { "beastChildRaceCount", beastCount },
                      { "dynamicChargenTriRaceCount", dynTriCount },
                      { "tailBone01RaceCount", tailBoneCount },
                      { "hasMerChildPack", merCount > 0u },
                      { "hasBeastChildPack", beastCount > 0u },
                      { "childHighPolyHeadIndexed", childHph },
                      { "playableChildOverhaulDetected", playableChildOverhaul },
                      { "childHybridFurReady", childHybridFurReady },
                      { "childHybridScaleReady", childHybridScaleReady },
                      { "humanChildNativeMorphSamplesBase", childMorphSamplesBase },
                      { "humanChildNativeMorphSamplesHph", childMorphSamplesHph },
                      { "childRaces",
                        childJson.contains("entries") ? childJson["entries"] : nlohmann::json::array() }
                  } },
                { "adultSetup",
                  nlohmann::json{
                      { "dpfAvailable", dpf.IsDpfAvailable() },
                      { "faceGenFixesLoaded", dpf.IsFaceGenFixesLoaded() },
                      { "hdtSmpLoaded", dpf.IsSmpLoaded() },
                      { "skeeOverrideAvailable", SkeeOverlayClient::GetSingleton().IsAvailable() },
                      { "highPolyHeadIndexed", indexer.IsHighPolyHeadAvailable() },
                      { "tngKeywordsLoaded", tngLoaded },
                      { "bodyUvFamilyMale", bodyUvMale },
                      { "bodyUvFamilyFemale", bodyUvFemale }
                  } },
                { "chimeraSetup",
                  nlohmann::json{
                      { "configuredTier", static_cast<unsigned>(activeSettings.beastChimeraTier) },
                      { "configuredTierName", FormatChimeraTierName(activeSettings.beastChimeraTier) },
                      { "enableGeneratedHybridSkins", activeSettings.enableGeneratedHybridSkins },
                      { "generatedSkinResolution",
                        State::GeneratedSkinResolutionToString(activeSettings.generatedSkinResolution) },
                      { "allowSupernaturalEyes", activeSettings.allowSupernaturalEyes },
                      { "allowScars", activeSettings.allowScars },
                      { "femaleMakeupIntensity", activeSettings.makeup.intensity },
                      { "discoveredStencilCount", hyb.GetDiscoveredStencilCount() },
                      { "wearableBeastPartsLoaded", chimeraMods.wearableBeastPartsLoaded },
                      { "adultHybridFurReady", adultHybridFurReady },
                      { "adultHybridScaleReady", adultHybridScaleReady },
                      { "tier2HumanoidReady", tierAvail.tier2HumanoidAccessoriesReady },
                      { "tier2KhajiitReady", tierAvail.tier2KhajiitAccessoriesReady },
                      { "tier2ArgonianReady", tierAvail.tier2ArgonianAccessoriesReady },
                      { "tier2KhajiitOnArgonianReady", tierAvail.tier2KhajiitOnArgonianReady },
                      { "tier2ArgonianOnKhajiitReady", tierAvail.tier2ArgonianOnKhajiitReady }
                  } }
            };

            out.consoleSummary = std::format(
                "childRegime={} [uv={}/{}, MSN={}/{}, Man={}, Mer={}, Beast={}, dynTri={}, tail01={}, childHPH={}, childHyb={}/{}], adult=[HPH={}, bodyUv={}/{}, SMP={}, SKEE={}, TNG={}, DPF={}], chimera=[tier={}, stencils={}, tier2Khaj={}, tier2Arg={}, beastCross={}/{}]",
                out.detectedChildRegime,
                childUvFemale,
                childUvMale,
                childMsnFemale ? "yes" : "no",
                childMsnMale ? "yes" : "no",
                manCount,
                merCount,
                beastCount,
                dynTriCount,
                tailBoneCount,
                childHph ? "yes" : "no",
                childHybridFurReady ? "fur" : "off",
                childHybridScaleReady ? "scale" : "off",
                indexer.IsHighPolyHeadAvailable() ? "yes" : "no",
                bodyUvFemale,
                bodyUvMale,
                dpf.IsSmpLoaded() ? "yes" : "no",
                SkeeOverlayClient::GetSingleton().IsAvailable() ? "yes" : "no",
                tngLoaded ? "yes" : "no",
                dpf.IsDpfAvailable() ? "yes" : "no",
                FormatChimeraTierName(activeSettings.beastChimeraTier),
                hyb.GetDiscoveredStencilCount(),
                tierAvail.tier2KhajiitAccessoriesReady ? "yes" : "no",
                tierAvail.tier2ArgonianAccessoriesReady ? "yes" : "no",
                tierAvail.tier2KhajiitOnArgonianReady ? "yes" : "no",
                tierAvail.tier2ArgonianOnKhajiitReady ? "yes" : "no");
            return out;
        }

        [[nodiscard]] bool VerifySharedChildRaceSkinsUntouched() {
            for (const auto* race : ChildRaceCatalog::GetSingleton().GetAllChildRaces()) {
                if (!race || !race->skin) {
                    continue;
                }
                // Shared third-party TESRace::skin must remain a static plugin form and never carry
                // dynamic 0xFF runtime ARMAs injected onto the shared skin record itself.
                if (race->skin->IsDynamicForm()) {
                    return false;
                }
                for (const auto* arma : race->skin->armorAddons) {
                    if (arma && arma->IsDynamicForm()) {
                        return false;
                    }
                }
            }
            return true;
        }

        [[nodiscard]] nlohmann::json SerializeSpecSummary(const State::DynamicNpcSpec& spec) {
            std::size_t nonZeroMorphs = 0u;
            for (const float v : spec.faceMorphs.morphs) {
                if (std::isfinite(v) && std::fabs(v) > 1.0e-4f) {
                    ++nonZeroMorphs;
                }
            }
            return nlohmann::json{
                { "slotKey", spec.slotKey },
                { "displayName", spec.displayName },
                { "committed", spec.committed },
                { "donorMode", FormatDonorModeName(spec.donorMode) },
                { "topology", FormatTopologyName(spec.topology) },
                { "ageBracket", FormatAgeBracketName(spec.ageBracket) },
                { "sex", (spec.sex == Foundation::Sex::Female) ? "Female" : "Male" },
                { "seed", std::format("0x{:016X}", spec.seed.raw()) },
                { "racePlugin", spec.raceRef.plugin },
                { "raceLocalId", std::format("{:06X}", spec.raceRef.localId) },
                { "secondaryRacePlugin", spec.secondaryRaceRef.plugin },
                { "secondaryRaceLocalId",
                  spec.secondaryRaceRef.IsEmpty()
                      ? ""
                      : std::format("{:06X}", spec.secondaryRaceRef.localId) },
                { "chimeraTier", spec.chimeraTier },
                { "hybridSkinId", spec.hybridSkinId },
                { "beastTailKind", static_cast<unsigned>(spec.beastTailKind) },
                { "beastTeethKind", static_cast<unsigned>(spec.beastTeethKind) },
                { "donorASlotKey", spec.donorASlotKey },
                { "donorBSlotKey", spec.donorBSlotKey },
                { "weight", spec.weight },
                { "height", spec.height },
                { "headPartCount", spec.headParts.size() },
                { "tintLayerCount", spec.tintLayers.size() },
                { "faceMorphsNonZeroCount", nonZeroMorphs },
                { "faceParts",
                  { spec.faceMorphs.parts[0],
                    spec.faceMorphs.parts[1],
                    spec.faceMorphs.parts[2],
                    spec.faceMorphs.parts[3] } }
            };
        }

        [[nodiscard]] nlohmann::json ProbeLiveMortalActor(
            const State::SpawnedMortalLink& link,
            const State::DynamicNpcSpec* matchedSpec,
            std::unordered_map<std::string, bool>& ioVfsTexCache) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(link.actorRefId.raw());
            RE::TESNPC* npc = actor ? actor->GetActorBase() : nullptr;

            const bool actorResolved = (actor != nullptr && !actor->IsDeleted());
            const bool npcResolved = (npc != nullptr && !npc->IsDeleted());
            const Foundation::Sex sex =
                (npc && npc->GetSex() == RE::SEXES::kFemale) ? Foundation::Sex::Female
                                                             : Foundation::Sex::Male;
            const auto reSex =
                (sex == Foundation::Sex::Female) ? RE::SEXES::kFemale : RE::SEXES::kMale;
            RE::TESRace* race = npc ? npc->race : nullptr;
            const bool isChildRace = race != nullptr && IsEffectiveChildRace(race);

            std::string baseSourcePlugin{};
            if (npc) {
                const auto pluginRef = MakePluginFormRef(npc);
                if (!pluginRef.plugin.empty()) {
                    baseSourcePlugin = pluginRef.plugin;
                } else if (const auto* baseFile = npc->GetFile(0)) {
                    baseSourcePlugin = SafeCString(baseFile->GetFilename().data());
                }
            }

            std::string raceStem{};
            std::string raceGroupStr = "Man";
            if (race) {
                raceStem = ChildRaceCatalog::GetSingleton().ClassifyRaceAncestryStem(race);
                const auto grp = Core::ClassifyMortalMacroGroup(
                    raceStem, race->GetFormEditorID() ? race->GetFormEditorID() : "");
                if (grp == Core::MortalMacroGroup::Mer) {
                    raceGroupStr = "Mer";
                } else if (grp == Core::MortalMacroGroup::Beast) {
                    raceGroupStr = "Beast";
                }
            }

            // 1. TESNPC & HeadPart Structural Invariants
            bool faceNpcIsNull = false;
            bool isRespawnFlagSet = false;
            bool facePartUnknownIsSentinel = true;
            bool facePartsNonNegativeOrSentinel = true;
            bool allTintIndicesValid = true;
            std::uint16_t maxTintInterp = 0u;
            bool hasScarHeadPart = false;
            bool hasSmpHairHeadPart = false;
            bool headPartTopologyConsistent = true;
            std::string headPartTopologyNote{};
            std::uint32_t faceMeshVertexCount = 0u;
            std::uint32_t faceTriVertexCount = 0u;
            std::size_t headPartCount = 0u;
            bool voiceMatchesSex = true;
            bool hasChildDefaultClass = false;
            bool hasChildDefaultVoice = false;

            nlohmann::json kwList = nlohmann::json::array();
            bool hasTngIgnored = false;
            bool hasTngExcluded = false;
            bool hasForbiddenAdultTng = false;
            bool hasMorwhaHeritageKw = false;

            std::vector<std::uint8_t> faceHeadNifBytes;

            if (npc) {
                faceNpcIsNull = (npc->faceNPC == nullptr);
                isRespawnFlagSet =
                    npc->actorData.actorBaseFlags.all(RE::ACTOR_BASE_DATA::Flag::kRespawn);

                if (npc->faceData) {
                    const std::int32_t unkVal =
                        npc->faceData->parts[RE::TESNPC::FaceData::Parts::kUnknown];
                    facePartUnknownIsSentinel = (unkVal == RE::TESNPC::FaceData::kDefault);
                    for (std::size_t slot = 0u; slot < RE::TESNPC::FaceData::Parts::kTotal; ++slot) {
                        const std::int32_t pv = npc->faceData->parts[slot];
                        if (slot == RE::TESNPC::FaceData::Parts::kUnknown) {
                            continue;
                        }
                        if (pv != RE::TESNPC::FaceData::kDefault && pv < 0) {
                            facePartsNonNegativeOrSentinel = false;
                        }
                    }
                }

                const auto* faceRelated =
                    race ? ResolveRaceFaceRelatedData(race, sex) : nullptr;
                if (npc->tintLayers) {
                    for (const auto* layer : *npc->tintLayers) {
                        if (!layer) {
                            continue;
                        }
                        maxTintInterp = (std::max)(maxTintInterp, layer->interpolationValue);
                        if (layer->interpolationValue > 100u) {
                            allTintIndicesValid = false;
                        }
                        if (!faceRelated || !faceRelated->tintMasks) {
                            allTintIndicesValid = false;
                        } else {
                            bool indexFound = false;
                            for (const auto* asset : *faceRelated->tintMasks) {
                                if (asset && asset->texture.index == layer->tintIndex) {
                                    indexFound = true;
                                    break;
                                }
                            }
                            if (!indexFound) {
                                allTintIndicesValid = false;
                            }
                        }
                    }
                }

                if (const auto* vt = npc->voiceType) {
                    const bool vtFemale =
                        vt->data.flags.all(RE::VOICE_TYPE_DATA::Flag::kFemale);
                    const bool npcFemale = (sex == Foundation::Sex::Female);
                    voiceMatchesSex = (vtFemale == npcFemale);
                    if (const auto* vtFile = vt->GetFile(0);
                        vtFile &&
                        HeadPartPoolIndexer::EqualsCaseInsensitive(
                            vtFile->GetFilename(), "Skyrim.esm")) {
                        const std::uint32_t loc = vt->GetLocalFormID();
                        hasChildDefaultVoice = (loc == 0x013AEAu || loc == 0x013AEBu);
                    }
                }

                if (const auto* cl = npc->npcClass) {
                    if (const auto* clFile = cl->GetFile(0);
                        clFile &&
                        HeadPartPoolIndexer::EqualsCaseInsensitive(
                            clFile->GetFilename(), "Skyrim.esm") &&
                        cl->GetLocalFormID() == 0x013279u) {
                        hasChildDefaultClass = true;
                    }
                }

                for (const auto* kw : npc->GetKeywords()) {
                    if (!kw) {
                        continue;
                    }
                    const std::string edid = SafeCString(kw->GetFormEditorID());
                    kwList.push_back(edid);
                    if (edid == "TNG_Ignored") {
                        hasTngIgnored = true;
                    } else if (edid == "TNG_Excluded") {
                        hasTngExcluded = true;
                    } else if (
                        edid == "TNG_Gentlewoman" ||
                        edid == "TNG_SkinWithPenis" ||
                        edid == "TNG_Processed" ||
                        edid == "TNG_PreProcessed" ||
                        edid == "TNG_Ready") {
                        hasForbiddenAdultTng = true;
                    }
                    if (edid.starts_with("MORWHA_")) {
                        hasMorwhaHeritageKw = true;
                    }
                }

                const RE::BGSHeadPart* facePart = nullptr;
                if (npc->headParts && npc->numHeadParts > 0) {
                    for (std::int8_t i = 0; i < npc->numHeadParts; ++i) {
                        const RE::BGSHeadPart* hp = npc->headParts[i];
                        if (!hp) {
                            continue;
                        }
                        ++headPartCount;
                        if (hp->type.get() == RE::BGSHeadPart::HeadPartType::kFace) {
                            facePart = hp;
                        } else if (hp->type.get() == RE::BGSHeadPart::HeadPartType::kScar) {
                            hasScarHeadPart = true;
                        } else if (
                            hp->type.get() == RE::BGSHeadPart::HeadPartType::kHair &&
                            HeadPartPoolIndexer::IsSmpHairPart(hp)) {
                            hasSmpHairHeadPart = true;
                        }
                    }
                }

                if (facePart) {
                    faceMeshVertexCount = ProbeHeadPartNifVertexCount(facePart, &faceHeadNifBytes);
                    faceTriVertexCount = ProbeHeadPartChargenTriVertexCount(facePart);
                    const auto faceTopo = HeadPartPoolIndexer::ClassifyHeadPart(facePart);
                    const bool isChildHphFace =
                        isChildRace &&
                        ((faceTriVertexCount >= 2000u) || (faceMeshVertexCount >= 2000u));

                    for (std::int8_t i = 0; i < npc->numHeadParts; ++i) {
                        const RE::BGSHeadPart* hp = npc->headParts[i];
                        if (!hp || hp == facePart) {
                            continue;
                        }
                        const auto hpType = hp->type.get();
                        if (!isChildRace) {
                            if (hpType == RE::BGSHeadPart::HeadPartType::kEyebrows ||
                                hpType == RE::BGSHeadPart::HeadPartType::kFacialHair ||
                                hpType == RE::BGSHeadPart::HeadPartType::kScar) {
                                const auto partTopo = HeadPartPoolIndexer::ClassifyHeadPart(hp);
                                if (partTopo != faceTopo) {
                                    headPartTopologyConsistent = false;
                                    headPartTopologyNote = std::format(
                                        "Adult overlay '{}' topo={} != face topo={}",
                                        SafeCString(hp->GetFormEditorID()),
                                        FormatTopologyName(partTopo),
                                        FormatTopologyName(faceTopo));
                                }
                            }
                        } else {
                            // Child headpart isolation: no IncompatibleCustom, no adult .tri on
                            // child accessories, and RS base (<2000v) vs RS HPH (>=2000v) isolation.
                            if (hpType == RE::BGSHeadPart::HeadPartType::kEyes) {
                                const char* eyeChargenTri = hp->morphs[2].model.c_str();
                                if (eyeChargenTri && eyeChargenTri[0] != '\0') {
                                    const std::string lowTri = BuildMeshVfsPath(eyeChargenTri);
                                    // Uncloned adult human/elf eye .tri paths without child cloning:
                                    // check that eye .tri exists in VFS if specified.
                                    std::array<std::uint8_t, 16u> hdr{};
                                    std::size_t rd = 0u;
                                    std::size_t tot = 0u;
                                    if (!ReadVfsFileHeaderAndTotalSize(lowTri, hdr, rd, tot) ||
                                        tot <= 16u) {
                                        headPartTopologyConsistent = false;
                                        headPartTopologyNote = std::format(
                                            "Child eye '{}' references missing VFS .tri '{}'",
                                            SafeCString(hp->GetFormEditorID()),
                                            lowTri);
                                    }
                                }
                            }
                            if (hpType == RE::BGSHeadPart::HeadPartType::kEyebrows) {
                                const std::uint32_t browTriVerts = ProbeHeadPartChargenTriVertexCount(hp);
                                // Only compare when brow carries a full-head-indexed .tri (>=900v).
                                if (browTriVerts >= 900u) {
                                    const bool browIsHph = (browTriVerts >= 2000u);
                                    if (browIsHph != isChildHphFace) {
                                        headPartTopologyConsistent = false;
                                        headPartTopologyNote = std::format(
                                            "Child brow '{}' triVerts={} mismatched child face HPH={}",
                                            SafeCString(hp->GetFormEditorID()),
                                            browTriVerts,
                                            isChildHphFace);
                                    }
                                }
                            }
                        }
                    }
                } else {
                    headPartTopologyConsistent = false;
                    headPartTopologyNote = "Missing kFace BGSHeadPart on hydrated TESNPC";
                }
            }

            // 2. Skin & Child Outfit Invariants
            RE::TESObjectARMO* effSkin =
                npc ? (npc->skin ? npc->skin : (race ? race->skin : nullptr)) : nullptr;
            const bool hasEffectiveSkin = (effSkin != nullptr);
            const bool isRuntimeHybridSkin =
                effSkin != nullptr &&
                HybridSkinService::GetSingleton().IsRuntimeHybridSkinArmor(effSkin);
            bool skinHasTngIgnored = false;
            bool skinHasSlot52Addon = false;
            bool skinHasTailAddon = false;
            std::vector<std::uint8_t> childBodyNifBytes;

            if (effSkin) {
                for (const auto* kw : effSkin->GetKeywords()) {
                    if (kw && SafeCString(kw->GetFormEditorID()) == "TNG_Ignored") {
                        skinHasTngIgnored = true;
                    }
                }
                for (const auto* arma : effSkin->armorAddons) {
                    if (!arma || (race && !IsArmaValidForRaceSafe(arma, race))) {
                        continue;
                    }
                    if (arma->HasPartOf(BipedSlot::kModPelvisSecondary)) {
                        skinHasSlot52Addon = true;
                    }
                    if (arma->HasPartOf(BipedSlot::kTail)) {
                        skinHasTailAddon = true;
                    }
                    if (isChildRace && childBodyNifBytes.empty() &&
                        arma->HasPartOf(BipedSlot::kBody)) {
                        const char* rawBodyModel = arma->bipedModels[reSex].GetModel();
                        if (rawBodyModel && rawBodyModel[0] != '\0') {
                            (void)ReadVfsFileBytes(
                                BuildMeshVfsPath(rawBodyModel),
                                childBodyNifBytes,
                                16ull * 1024ull * 1024ull);
                        }
                    }
                }
            }

            bool wornHasSlot52Armor = false;
            bool wornHasTailArmor = false;
            if (actorResolved) {
                wornHasSlot52Armor =
                    (actor->GetWornArmor(BipedSlot::kModPelvisSecondary) != nullptr);
                wornHasTailArmor = (actor->GetWornArmor(BipedSlot::kTail) != nullptr);
            }

            bool childOutfitFamilyMatches = true;
            std::string childOutfitNote = "n/a";
            if (isChildRace && npc && npc->defaultOutfit) {
                childOutfitNote = "checked";
                for (const auto* item : npc->defaultOutfit->outfitItems) {
                    const auto* armo = item ? item->As<RE::TESObjectARMO>() : nullptr;
                    if (!armo) {
                        continue;
                    }
                    for (const auto* arma : armo->armorAddons) {
                        if (!arma || (race && !IsArmaValidForRaceSafe(arma, race))) {
                            continue;
                        }
                        if (arma->HasPartOf(BipedSlot::kModPelvisSecondary)) {
                            childOutfitFamilyMatches = false;
                            childOutfitNote = "Child defaultOutfit contains Slot 52 ARMA";
                            break;
                        }
                        if (arma->HasPartOf(BipedSlot::kBody) &&
                            (!faceHeadNifBytes.empty() || !childBodyNifBytes.empty())) {
                            const char* rawOutfitModel = arma->bipedModels[reSex].GetModel();
                            if (rawOutfitModel && rawOutfitModel[0] != '\0') {
                                std::vector<std::uint8_t> outfitNifBytes;
                                if (ReadVfsFileBytes(
                                        BuildMeshVfsPath(rawOutfitModel),
                                        outfitNifBytes,
                                        16ull * 1024ull * 1024ull) &&
                                    !outfitNifBytes.empty()) {
                                    if (!Core::IsChildOutfitMeshCompatible(
                                            outfitNifBytes,
                                            faceHeadNifBytes,
                                            childBodyNifBytes)) {
                                        childOutfitFamilyMatches = false;
                                        childOutfitNote = std::format(
                                            "Child outfit mesh '{}' neck-seam incompatible with active child head/body",
                                            rawOutfitModel);
                                    }
                                }
                            }
                        }
                    }
                }
            }

            // 3. Live 3D Scene-Graph & Bound Shader Texture Invariants
            const bool is3DLoaded = actorResolved && actor->Is3DLoaded();
            RE::NiAVObject* root3D = is3DLoaded ? actor->Get3D(false) : nullptr;
            RE::BSFaceGenNiNode* faceNode = is3DLoaded ? actor->GetFaceNodeSkinned() : nullptr;
            const bool hasPendingSync =
                actorResolved &&
                Mortal3dSyncService::GetSingleton().HasPendingActorSync(actor->GetFormID());
            const bool skelHasTail01 =
                root3D != nullptr &&
                root3D->GetObjectByName(RE::BSFixedString("TailBone01")) != nullptr;
            const bool skelHasTail05 =
                root3D != nullptr &&
                root3D->GetObjectByName(RE::BSFixedString("TailBone05")) != nullptr;

            std::size_t geometryCount = 0u;
            std::uint32_t faceDynamicTriVerts = 0u;
            bool allGeomsFiniteBounds = true;
            std::size_t missingDiffuseCount = 0u;
            std::size_t missingNormalCount = 0u;
            std::size_t sharedTintedShaderCount = 0u;

            if (faceNode) {
                RE::BSVisit::TraverseScenegraphGeometries(
                    faceNode,
                    [&](RE::BSGeometry* geom) -> RE::BSVisit::BSVisitControl {
                        if (!geom) {
                            return RE::BSVisit::BSVisitControl::kContinue;
                        }
                        if (auto* dynTri = geom->AsDynamicTriShape()) {
                            const auto vc = dynTri->GetTrishapeRuntimeData().vertexCount;
                            faceDynamicTriVerts =
                                (std::max<std::uint32_t>)(faceDynamicTriVerts, vc);
                        }
                        return RE::BSVisit::BSVisitControl::kContinue;
                    });

                // Verify that any ChimeraMeshTinter-mutated horn or ear-fur subtree cloned its
                // BSLightingShaderProperty away from BSModelDB's cached prototype (and does not
                // alias another tinted BSGeometry's shader property). Do not test GetRefCount()>1,
                // because Skyrim's live shadow/batch render passes hold transient NiPointers.
                const auto visualEntry =
                    npc ? Mortal3dSyncService::GetSingleton().LookupEntry(npc->GetFormID())
                        : std::nullopt;
                if (visualEntry && npc && npc->headParts && npc->numHeadParts > 0) {
                    const auto& accCat = ChimeraAccessoryCatalog::GetSingleton();
                    std::unordered_set<const RE::BSLightingShaderProperty*> protoShaders;
                    auto collectProtoShaders = [&](const RE::BGSHeadPart* part) {
                        if (!part || part->model.empty()) {
                            return;
                        }
                        RE::NiPointer<RE::NiNode> protoNode;
                        RE::BSModelDB::DBTraits::ArgsType modelArgs{};
                        if (RE::BSModelDB::Demand(part->model.c_str(), protoNode, modelArgs) !=
                                RE::BSResource::ErrorCode::kNone ||
                            !protoNode) {
                            return;
                        }
                        RE::BSVisit::TraverseScenegraphGeometries(
                            protoNode.get(),
                            [&](RE::BSGeometry* g) -> RE::BSVisit::BSVisitControl {
                                if (g) {
                                    if (auto* sp = g->GetGeometryRuntimeData().shaderProperty.get()) {
                                        if (auto* lsp =
                                                netimmerse_cast<RE::BSLightingShaderProperty*>(sp)) {
                                            protoShaders.insert(lsp);
                                        }
                                    }
                                }
                                return RE::BSVisit::BSVisitControl::kContinue;
                            });
                    };

                    std::unordered_set<const RE::BSLightingShaderProperty*> seenTintedShaders;
                    std::unordered_set<const RE::BSGeometry*> visitedTintedGeoms;
                    auto countAliasedShaders = [&](RE::NiAVObject* subtree, bool hairTintOnly) {
                        if (!subtree) {
                            return;
                        }
                        RE::BSVisit::TraverseScenegraphGeometries(
                            subtree,
                            [&](RE::BSGeometry* geom) -> RE::BSVisit::BSVisitControl {
                                if (!geom || !visitedTintedGeoms.insert(geom).second) {
                                    return RE::BSVisit::BSVisitControl::kContinue;
                                }
                                auto* sp = geom->GetGeometryRuntimeData().shaderProperty.get();
                                auto* lsp =
                                    sp ? netimmerse_cast<RE::BSLightingShaderProperty*>(sp)
                                       : nullptr;
                                if (!lsp || !lsp->material) {
                                    return RE::BSVisit::BSVisitControl::kContinue;
                                }
                                const auto feat = lsp->material->GetFeature();
                                if (hairTintOnly &&
                                    feat != RE::BSShaderMaterial::Feature::kHairTint) {
                                    return RE::BSVisit::BSVisitControl::kContinue;
                                }
                                if (feat == RE::BSShaderMaterial::Feature::kHairTint ||
                                    feat == RE::BSShaderMaterial::Feature::kFaceGenRGBTint) {
                                    if (protoShaders.contains(lsp) ||
                                        !seenTintedShaders.insert(lsp).second) {
                                        ++sharedTintedShaderCount;
                                    }
                                }
                                return RE::BSVisit::BSVisitControl::kContinue;
                            });
                    };

                    for (std::int8_t i = 0; i < npc->numHeadParts; ++i) {
                        const RE::BGSHeadPart* hp = npc->headParts[i];
                        if (!hp) {
                            continue;
                        }
                        const bool checkHorn =
                            visualEntry->hornColor.has_value() &&
                            (accCat.IsRuntimePromotedHornPart(hp) ||
                             accCat.IsCatalogedHornHeadPart(hp));
                        const bool checkEar =
                            visualEntry->earColor.has_value() &&
                            accCat.IsCatalogedEarHeadPart(hp);
                        if (!checkHorn && !checkEar) {
                            continue;
                        }
                        collectProtoShaders(hp);
                        for (const auto* extra : hp->extraParts) {
                            collectProtoShaders(extra);
                        }
                        const bool hairOnly = checkEar && !checkHorn;
                        if (!hp->formEditorID.empty()) {
                            countAliasedShaders(faceNode->GetObjectByName(hp->formEditorID), hairOnly);
                        }
                        for (const auto* extra : hp->extraParts) {
                            if (extra && !extra->formEditorID.empty()) {
                                countAliasedShaders(
                                    faceNode->GetObjectByName(extra->formEditorID), hairOnly);
                            }
                        }
                    }
                }
            }

            if (root3D) {
                std::unordered_set<const RE::BSGeometry*> visited;
                RE::BSVisit::TraverseScenegraphGeometries(
                    root3D,
                    [&](RE::BSGeometry* geom) -> RE::BSVisit::BSVisitControl {
                        if (!geom || !visited.insert(geom).second) {
                            return RE::BSVisit::BSVisitControl::kContinue;
                        }
                        ++geometryCount;
                        const auto& wb = geom->worldBound;
                        if (!std::isfinite(wb.center.x) ||
                            !std::isfinite(wb.center.y) ||
                            !std::isfinite(wb.center.z) ||
                            !std::isfinite(wb.radius)) {
                            allGeomsFiniteBounds = false;
                        }
                        const auto& gd = geom->GetGeometryRuntimeData();
                        if (auto* sp = gd.shaderProperty.get()) {
                            if (auto* lsp = netimmerse_cast<RE::BSLightingShaderProperty*>(sp)) {
                                if (const auto* mat = lsp->material;
                                    mat &&
                                    mat->GetType() == RE::BSShaderMaterial::Type::kLighting) {
                                    const auto* bm =
                                        static_cast<const RE::BSLightingShaderMaterialBase*>(mat);
                                    if (bm->diffuseTexture && bm->diffuseTexture->name.c_str()) {
                                        if (!VfsTextureExists(
                                                bm->diffuseTexture->name.c_str(),
                                                ioVfsTexCache)) {
                                            ++missingDiffuseCount;
                                        }
                                    }
                                    if (bm->normalTexture && bm->normalTexture->name.c_str()) {
                                        if (!VfsTextureExists(
                                                bm->normalTexture->name.c_str(),
                                                ioVfsTexCache)) {
                                            ++missingNormalCount;
                                        }
                                    }
                                }
                            }
                        }
                        return RE::BSVisit::BSVisitControl::kContinue;
                    });
            }

            // 4. Resolved Heritage
            nlohmann::json heritageJson = nullptr;
            if (matchedSpec) {
                const auto resolved =
                    MortalHeritageKeywordService::GetSingleton().ResolveSpecHeritage(
                        *matchedSpec, race);
                const auto& s = resolved.summary;
                heritageJson = nlohmann::json{
                    { "isMixedHeritage", s.isMixedHeritage },
                    { "chimeraTier", static_cast<unsigned>(s.chimeraTier) },
                    { "primaryRace", s.primaryRace },
                    { "secondaryRace", s.secondaryRace },
                    { "groupPair", s.groupPair },
                    { "racePair", s.racePair },
                    { "lineageLabel", s.lineageLabel },
                    { "loreName", s.loreName },
                    { "keywords", s.keywords }
                };
            }

            return nlohmann::json{
                { "slotKey", link.slotKey },
                { "actorFormId", FormatHexFormId(link.actorRefId.raw()) },
                { "actorResolved", actorResolved },
                { "baseNpcFormId", npc ? FormatHexFormId(npc->GetFormID()) : "00000000" },
                { "baseNpcResolved", npcResolved },
                { "baseSourcePlugin", baseSourcePlugin },
                { "dpfLocalId", std::format("{:06X}", link.dpfLocalId) },
                { "displayName",
                  actorResolved ? SafeCString(actor->GetName())
                                : (npc ? SafeCString(npc->GetName()) : "") },
                { "sex", (sex == Foundation::Sex::Female) ? "Female" : "Male" },
                { "isChildRace", isChildRace },
                { "raceFormId", race ? FormatHexFormId(race->GetFormID()) : "00000000" },
                { "raceEditorId", race ? SafeCString(race->GetFormEditorID()) : "" },
                { "raceCanonicalStem", raceStem },
                { "raceMacroGroup", raceGroupStr },
                { "hasMatchedRegistrySpec", matchedSpec != nullptr },
                { "specCommitted", matchedSpec ? matchedSpec->committed : false },
                { "npcInvariants",
                  nlohmann::json{
                      { "faceNpcIsNull", faceNpcIsNull },
                      { "isRespawnFlagSet", isRespawnFlagSet },
                      { "isDeleted", actor ? actor->IsDeleted() : true },
                      { "isDisabled", actor ? actor->IsDisabled() : true },
                      { "weight", npc ? npc->weight : 0.0f },
                      { "height", npc ? npc->height : 0.0f },
                      { "facePartUnknownIsSentinel", facePartUnknownIsSentinel },
                      { "facePartsNonNegativeOrSentinel", facePartsNonNegativeOrSentinel },
                      { "allTintIndicesValidForRaceSex", allTintIndicesValid },
                      { "maxTintInterpolationValue", maxTintInterp },
                      { "voiceMatchesSex", voiceMatchesSex },
                      { "hasChildDefaultClass", hasChildDefaultClass },
                      { "hasChildDefaultVoice", hasChildDefaultVoice },
                      { "hasScarHeadPart", hasScarHeadPart },
                      { "hasSmpHairHeadPart", hasSmpHairHeadPart },
                      { "headPartTopologyConsistent", headPartTopologyConsistent },
                      { "headPartTopologyNote", headPartTopologyNote },
                      { "faceMeshVertexCount", faceMeshVertexCount },
                      { "faceTriVertexCount", faceTriVertexCount },
                      { "headPartCount", headPartCount },
                      { "keywords", std::move(kwList) },
                      { "hasTngIgnored", hasTngIgnored },
                      { "hasTngExcluded", hasTngExcluded },
                      { "hasForbiddenAdultTngKeyword", hasForbiddenAdultTng },
                      { "hasMorwhaHeritageKeyword", hasMorwhaHeritageKw }
                  } },
                { "skinAndOutfitInvariants",
                  nlohmann::json{
                      { "hasEffectiveSkin", hasEffectiveSkin },
                      { "isRuntimeHybridSkin", isRuntimeHybridSkin },
                      { "skinHasTngIgnored", skinHasTngIgnored },
                      { "skinHasSlot52Addon", skinHasSlot52Addon },
                      { "skinHasTailAddon", skinHasTailAddon },
                      { "wornHasSlot52Armor", wornHasSlot52Armor },
                      { "wornHasTailArmor", wornHasTailArmor },
                      { "childOutfitFamilyMatchesChildUv", childOutfitFamilyMatches },
                      { "childOutfitInspectNote", childOutfitNote }
                  } },
                { "scene3dInvariants",
                  nlohmann::json{
                      { "is3DLoaded", is3DLoaded },
                      { "hasFaceGenNode", faceNode != nullptr },
                      { "hasPending3dSync", hasPendingSync },
                      { "skeletonHasTailBone01", skelHasTail01 },
                      { "skeletonHasTailBone05", skelHasTail05 },
                      { "faceDynamicTriVertexCount", faceDynamicTriVerts },
                      { "allGeometriesFiniteBounds", allGeomsFiniteBounds },
                      { "missingVfsDiffuseCount", missingDiffuseCount },
                      { "missingVfsNormalCount", missingNormalCount },
                      { "sharedUnclonedTintedShaderCount", sharedTintedShaderCount },
                      { "geometryCount", geometryCount }
                  } },
                { "heritage", std::move(heritageJson) }
            };
        }

    }  // namespace

    std::string FormatActiveSetupConsoleSummary(const SynthesisSettings& activeSettings) {
        return BuildSetupMatrix(activeSettings).consoleSummary;
    }

    SanityDumpResult WriteSanityDumpJson(const SanityDumpInput& input) {
        SanityDumpResult res{};
        const std::string cleanTag = SanitizeDumpTag(input.tag);

        const auto nowSys = std::chrono::system_clock::now();
        const auto nowMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(nowSys.time_since_epoch())
                .count() %
            1000;
        const std::time_t nowTt = std::chrono::system_clock::to_time_t(nowSys);
        std::tm localTm{};
        localtime_s(&localTm, &nowTt);
        const std::string tsTag = std::format(
            "{:04d}{:02d}{:02d}_{:02d}{:02d}{:02d}_{:03d}",
            localTm.tm_year + 1900,
            localTm.tm_mon + 1,
            localTm.tm_mday,
            localTm.tm_hour,
            localTm.tm_min,
            localTm.tm_sec,
            static_cast<int>(nowMs));

        auto setup = BuildSetupMatrix(input.activeSettings);
        res.detectedChildRegime = setup.detectedChildRegime;

        const auto activeLinks = Serialization::GetActiveLinksSnapshot();

        std::unordered_map<std::string_view, const State::DynamicNpcSpec*> specByKey;
        specByKey.reserve(input.registrySpecs.size());
        nlohmann::json specsJson = nlohmann::json::array();
        std::size_t uncommittedCount = 0u;
        for (const auto& spec : input.registrySpecs) {
            specByKey.emplace(spec.slotKey, &spec);
            if (!spec.committed) {
                ++uncommittedCount;
            }
            specsJson.push_back(SerializeSpecSummary(spec));
        }

        nlohmann::json linksJson = nlohmann::json::array();
        nlohmann::json actorsProbeJson = nlohmann::json::array();
        std::unordered_map<std::string, bool> vfsTexCache;

        for (const auto& link : activeLinks) {
            linksJson.push_back(nlohmann::json{
                { "slotKey", link.slotKey },
                { "actorRefId", FormatHexFormId(link.actorRefId.raw()) },
                { "dpfLocalId", std::format("{:06X}", link.dpfLocalId) },
                { "donorMode", FormatDonorModeName(link.donorMode) },
                { "seed", std::format("0x{:016X}", link.seed.raw()) },
                { "donorARefId", FormatHexFormId(link.donorARefId.raw()) },
                { "donorBRefId", FormatHexFormId(link.donorBRefId.raw()) }
            });

            const State::DynamicNpcSpec* matchedSpec = nullptr;
            if (const auto it = specByKey.find(link.slotKey); it != specByKey.end()) {
                matchedSpec = it->second;
            }
            actorsProbeJson.push_back(ProbeLiveMortalActor(link, matchedSpec, vfsTexCache));
        }

        res.probedActorCount = actorsProbeJson.size();

        nlohmann::json scenarioCtx = nlohmann::json::object();
        if (!input.scenarioContextJson.empty()) {
            auto parsed = nlohmann::json::parse(
                input.scenarioContextJson, nullptr, /*allow_exceptions=*/false);
            if (!parsed.is_discarded() && parsed.is_object()) {
                scenarioCtx = std::move(parsed);
            }
        }

        const nlohmann::json root{
            { "meta",
              nlohmann::json{
                  { "tag", cleanTag },
                  { "schemaVersion", 1 },
                  { "morwhaVersion", input.morwhaVersion },
                  { "timestampLocal", tsTag },
                  { "coordinatorReady", input.coordinatorReady },
                  { "sessionReady", input.sessionReady },
                  { "sessionEpoch", State::GetSessionEpoch() },
                  { "registeredSpecCount", input.registrySpecs.size() },
                  { "uncommittedSpecCount", uncommittedCount },
                  { "activeLinkCount", activeLinks.size() }
              } },
            { "setupMatrix", std::move(setup.setupMatrix) },
            { "registrySpecs", std::move(specsJson) },
            { "activeLinks", std::move(linksJson) },
            { "engineProbe",
              nlohmann::json{
                  { "pendingSyncAny", Mortal3dSyncService::GetSingleton().HasAnyPendingSync() },
                  { "sharedChildRaceSkinsUntouched", VerifySharedChildRaceSkinsUntouched() },
                  { "actors", std::move(actorsProbeJson) }
              } },
            { "scenarioContext", std::move(scenarioCtx) }
        };

        const std::string filename = std::format("morwha_dump_{}_{}.json", cleanTag, tsTag);
        const std::filesystem::path outPath = std::filesystem::path(kSanityDumpsDir) / filename;

        std::string writeErr;
        if (!WriteJsonTextAtomic(outPath, root.dump(2), writeErr)) {
            res.ok = false;
            res.error = writeErr;
            MORWHA_LOG_ERROR(
                "SanityEngineProbe: Failed writing dump '{}': {}",
                outPath.string(),
                res.error);
            return res;
        }

        res.ok = true;
        res.dumpRelativePath = std::format("{}/{}", kSanityDumpsDir, filename);
        MORWHA_LOG_INFO(
            "SanityEngineProbe: Wrote dump '{}' (tag='{}', regime='{}', actors={}, specs={}, uncommitted={})",
            res.dumpRelativePath,
            cleanTag,
            res.detectedChildRegime,
            res.probedActorCount,
            input.registrySpecs.size(),
            uncommittedCount);
        return res;
    }

}  // namespace MORWHA::Engine
