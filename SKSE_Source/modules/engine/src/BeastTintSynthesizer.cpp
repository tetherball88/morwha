#include "morwha/engine/BeastTintSynthesizer.h"

#include "morwha/core/MorwhaCore.h"
#include "morwha/engine/HeadPartPoolIndexer.h"
#include "morwha/engine/TesNpcHydrator.h"
#include "morwha/state/DynamicNpcRegistry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace MORWHA::Engine {

    namespace {

        constexpr std::uint32_t kPlayerFormId = 0x00000014u;
        constexpr std::size_t kSemanticSlotCount = 16u;

        [[nodiscard]] bool IsBeastMarkingSemantic(std::uint8_t sem) noexcept {
            return sem >= static_cast<std::uint8_t>(State::TintSemanticType::LipColor) &&
                   sem <= static_cast<std::uint8_t>(State::TintSemanticType::Forehead) &&
                   sem != static_cast<std::uint8_t>(State::TintSemanticType::SkinTone) &&
                   sem != static_cast<std::uint8_t>(State::TintSemanticType::Dirt);
        }

        [[nodiscard]] std::vector<Core::BeastTintAssetInput> BuildTargetDescriptors(
            const RE::TESRace::FaceRelatedData* faceRelated) {
            std::vector<Core::BeastTintAssetInput> out;
            if (!faceRelated || !faceRelated->tintMasks) {
                return out;
            }
            out.reserve(faceRelated->tintMasks->size());
            for (const auto* asset : *faceRelated->tintMasks) {
                if (!asset) {
                    continue;
                }
                Core::BeastTintAssetInput desc{};
                desc.semanticType = asset->texture.skinTone.underlying();
                desc.explicitTintIndex = asset->texture.index;
                const std::uint32_t count = asset->presets.colors.size();
                desc.swatches.reserve(count);
                for (std::uint32_t i = 0; i < count; ++i) {
                    const auto* col = asset->presets.colors[i];
                    if (!col) {
                        continue;
                    }
                    const float defVal =
                        (i < asset->presets.defaultValues.size() &&
                         std::isfinite(asset->presets.defaultValues[i]))
                            ? asset->presets.defaultValues[i]
                            : 1.0f;
                    desc.swatches.push_back(Core::BeastSwatchInput{
                        .color = ToRgbColor(col->color),
                        .defaultOpacity = defVal
                    });
                }
                out.push_back(std::move(desc));
            }
            return out;
        }

        [[nodiscard]] std::vector<Core::DonorBeastLayerInput> ExtractDonorMarkings(
            const ExtractedEngineDonor* donor,
            Core::RaceGroup targetGroup) {
            std::vector<Core::DonorBeastLayerInput> out;
            if (!donor || donor->phenotype.raceGroup != targetGroup || !donor->race) {
                return out;
            }
            const auto* donorFaceRelated =
                ResolveRaceFaceRelatedData(donor->race, donor->phenotype.sex);
            if (!donorFaceRelated || !donorFaceRelated->tintMasks) {
                return out;
            }

            struct AssetSlotInfo {
                std::uint8_t semanticType{ 0 };
                std::size_t ordinal{ 0 };
                std::string_view texName{};
            };
            std::unordered_map<std::uint16_t, AssetSlotInfo> byIndex;
            std::unordered_map<const RE::TESTexture*, AssetSlotInfo> byTexturePtr;
            std::array<std::size_t, kSemanticSlotCount> semanticCounters{};

            for (const auto* asset : *donorFaceRelated->tintMasks) {
                if (!asset) {
                    continue;
                }
                const std::uint8_t sem = asset->texture.skinTone.underlying();
                const std::size_t ord =
                    (sem < kSemanticSlotCount) ? (semanticCounters[sem]++) : 0u;
                if (!IsBeastMarkingSemantic(sem)) {
                    continue;
                }
                const std::string_view texName =
                    asset->texture.file.textureName.c_str()
                        ? asset->texture.file.textureName.c_str()
                        : "";
                const AssetSlotInfo info{ sem, ord, texName };
                byIndex.emplace(asset->texture.index, info);
                byTexturePtr.emplace(&asset->texture.file, info);
            }

            if (donor->rootFaceNpc && donor->rootFaceNpc->tintLayers) {
                for (const auto* layer : *donor->rootFaceNpc->tintLayers) {
                    if (!layer || layer->interpolationValue == 0u) {
                        continue;
                    }
                    const auto it = byIndex.find(layer->tintIndex);
                    if (it == byIndex.end()) {
                        continue;
                    }
                    out.push_back(Core::DonorBeastLayerInput{
                        .semanticType = it->second.semanticType,
                        .ordinalInSemanticType = it->second.ordinal,
                        .color = ToRgbColor(layer->tintColor),
                        .interpolationValue =
                            static_cast<std::uint16_t>(std::min<std::uint16_t>(100u, layer->interpolationValue))
                    });
                }
            }

            const bool isPlayer =
                (donor->baseNpc && donor->baseNpc->GetFormID() == kPlayerFormId);
            if (out.empty() && isPlayer) {
                if (auto* player = RE::PlayerCharacter::GetSingleton()) {
                    const RE::BSTArray<RE::TintMask*>* masks = nullptr;
                    if (REL::Module::IsVR()) {
                        if (const auto* vrData = player->GetVRPlayerRuntimeData()) {
                            masks = vrData->overlayTintMasks ? vrData->overlayTintMasks
                                                             : &vrData->tintMasks;
                        }
                    } else {
                        const auto& flatData = player->GetPlayerRuntimeData();
                        masks = flatData.overlayTintMasks ? flatData.overlayTintMasks
                                                          : &flatData.tintMasks;
                    }
                    if (masks) {
                        for (const auto* mask : *masks) {
                            if (!mask || !std::isfinite(mask->alpha) || mask->alpha <= 0.05f) {
                                continue;
                            }
                            const auto* texPtr = mask->texture;
                            const AssetSlotInfo* matched = nullptr;
                            if (texPtr) {
                                if (const auto it = byTexturePtr.find(texPtr);
                                    it != byTexturePtr.end()) {
                                    matched = &it->second;
                                } else if (texPtr->textureName.c_str() != nullptr &&
                                           texPtr->textureName.c_str()[0] != '\0') {
                                    const std::string_view maskTex = texPtr->textureName.c_str();
                                    for (const auto& [ptr, info] : byTexturePtr) {
                                        if (!info.texName.empty() &&
                                            HeadPartPoolIndexer::EqualsCaseInsensitive(
                                                maskTex, info.texName)) {
                                            matched = &info;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (!matched) {
                                continue;
                            }
                            const auto interp = static_cast<std::uint16_t>(
                                std::clamp<long>(std::lround(mask->alpha * 100.0f), 1l, 100l));
                            out.push_back(Core::DonorBeastLayerInput{
                                .semanticType = matched->semanticType,
                                .ordinalInSemanticType = matched->ordinal,
                                .color = ToRgbColor(mask->color),
                                .interpolationValue = interp
                            });
                        }
                    }
                }
            }

            return out;
        }

        struct ChildBeastMarkingEntry {
            std::uint8_t semanticType{ 0 };
            std::size_t ordinalInSemantic{ 0 };
            std::string_view texturePath{};
            Foundation::RgbColor color{};
            std::uint16_t interpolationValue{ 0 };
        };

        [[nodiscard]] bool RemapBeastMarkingsOntoAdult(
            std::vector<State::TintLayerSpec>& ioAdultTintLayers,
            const std::vector<ChildBeastMarkingEntry>& childMarkings,
            RE::TESRace* adultRace,
            Foundation::Sex sex) {
            const auto adultGroup = ResolveRaceGroup(adultRace);
            if ((adultGroup != Core::RaceGroup::Argonian &&
                 adultGroup != Core::RaceGroup::Khajiit) ||
                childMarkings.empty()) {
                return false;
            }
            const auto* adultFaceRelated = ResolveRaceFaceRelatedData(adultRace, sex);
            if (!adultFaceRelated || !adultFaceRelated->tintMasks ||
                adultFaceRelated->tintMasks->empty()) {
                return false;
            }

            struct AdultSlotRef {
                std::uint8_t semanticType{ 0 };
                std::uint16_t index{ State::kUnsetExplicitTintIndex };
                std::string_view texName{};
            };
            std::array<std::vector<AdultSlotRef>, kSemanticSlotCount> adultBySemantic{};
            std::vector<AdultSlotRef> allAdultBeastSlots;
            allAdultBeastSlots.reserve(adultFaceRelated->tintMasks->size());

            for (const auto* asset : *adultFaceRelated->tintMasks) {
                if (!asset) {
                    continue;
                }
                const std::uint8_t sem = asset->texture.skinTone.underlying();
                if (!IsBeastMarkingSemantic(sem) || sem >= kSemanticSlotCount) {
                    continue;
                }
                const std::string_view texName =
                    asset->texture.file.textureName.c_str()
                        ? asset->texture.file.textureName.c_str()
                        : "";
                const AdultSlotRef slot{ sem, asset->texture.index, texName };
                adultBySemantic[sem].push_back(slot);
                allAdultBeastSlots.push_back(slot);
            }
            if (allAdultBeastSlots.empty()) {
                return false;
            }

            std::vector<State::TintLayerSpec> remapped;
            remapped.reserve(childMarkings.size());
            std::unordered_set<std::uint16_t> usedIndices;

            for (const auto& entry : childMarkings) {
                if (entry.interpolationValue == 0u ||
                    !IsBeastMarkingSemantic(entry.semanticType) ||
                    entry.semanticType >= kSemanticSlotCount) {
                    continue;
                }
                const AdultSlotRef* matched = nullptr;
                if (!entry.texturePath.empty()) {
                    for (const auto& cand : allAdultBeastSlots) {
                        if (!cand.texName.empty() &&
                            HeadPartPoolIndexer::EqualsCaseInsensitive(
                                cand.texName, entry.texturePath)) {
                            matched = &cand;
                            break;
                        }
                    }
                }
                if (!matched) {
                    const auto& semSlots = adultBySemantic[entry.semanticType];
                    if (!semSlots.empty()) {
                        const std::size_t idx = (entry.ordinalInSemantic < semSlots.size())
                                                    ? entry.ordinalInSemantic
                                                    : (entry.ordinalInSemantic % semSlots.size());
                        matched = &semSlots[idx];
                    }
                }
                if (!matched || usedIndices.contains(matched->index)) {
                    continue;
                }
                usedIndices.insert(matched->index);
                remapped.push_back(State::TintLayerSpec{
                    .semanticType = static_cast<State::TintSemanticType>(matched->semanticType),
                    .explicitTintIndex = matched->index,
                    .color = entry.color,
                    .interpolationValue = std::min<std::uint16_t>(100u, entry.interpolationValue)
                });
            }

            if (remapped.empty()) {
                return false;
            }

            std::erase_if(ioAdultTintLayers, [](const State::TintLayerSpec& layer) {
                return IsBeastMarkingSemantic(static_cast<std::uint8_t>(layer.semanticType));
            });

            for (auto& layer : remapped) {
                if (ioAdultTintLayers.size() >= State::kMaxTintLayersPerNpc) {
                    break;
                }
                ioAdultTintLayers.push_back(std::move(layer));
            }
            return true;
        }

    }  // namespace

    bool TryAppendBeastRacialMarkings(
        std::vector<State::TintLayerSpec>& ioTintLayers,
        const RE::TESRace* targetRace,
        const RE::TESRace::FaceRelatedData* targetFaceRelated,
        const ExtractedEngineDonor* optionalPrimaryDonor,
        const ExtractedEngineDonor* optionalSecondaryDonor,
        Foundation::Seed64 seed) {
        const auto targetGroup = ResolveRaceGroup(targetRace);
        if (targetGroup != Core::RaceGroup::Argonian &&
            targetGroup != Core::RaceGroup::Khajiit) {
            return false;
        }
        if (!targetFaceRelated || !targetFaceRelated->tintMasks) {
            return true;
        }

        const auto descriptors = BuildTargetDescriptors(targetFaceRelated);
        const auto primaryMarkings = ExtractDonorMarkings(optionalPrimaryDonor, targetGroup);
        const auto secondaryMarkings = ExtractDonorMarkings(optionalSecondaryDonor, targetGroup);

        const auto synthesized = Core::SynthesizeBeastLayers(
            targetGroup, descriptors, primaryMarkings, secondaryMarkings, seed);

        std::unordered_set<std::uint16_t> existingIndices;
        for (const auto& existing : ioTintLayers) {
            if (existing.explicitTintIndex != State::kUnsetExplicitTintIndex) {
                existingIndices.insert(existing.explicitTintIndex);
            }
        }

        for (const auto& m : synthesized) {
            if (ioTintLayers.size() >= State::kMaxTintLayersPerNpc) {
                break;
            }
            if (m.explicitTintIndex != State::kUnsetExplicitTintIndex &&
                existingIndices.contains(m.explicitTintIndex)) {
                continue;
            }
            if (m.explicitTintIndex != State::kUnsetExplicitTintIndex) {
                existingIndices.insert(m.explicitTintIndex);
            }
            ioTintLayers.push_back(State::TintLayerSpec{
                .semanticType = static_cast<State::TintSemanticType>(m.semanticType),
                .explicitTintIndex = m.explicitTintIndex,
                .color = m.color,
                .interpolationValue = m.interpolationValue
            });
        }
        return true;
    }

    bool TryPinBeastRacialMarkingsFromSpec(
        std::vector<State::TintLayerSpec>& ioAdultTintLayers,
        const std::vector<State::TintLayerSpec>& childTintLayers,
        RE::TESRace* childRace,
        RE::TESRace* adultRace,
        Foundation::Sex sex) {
        const auto adultGroup = ResolveRaceGroup(adultRace);
        if ((adultGroup != Core::RaceGroup::Argonian &&
             adultGroup != Core::RaceGroup::Khajiit) ||
            childTintLayers.empty()) {
            return false;
        }

        struct ChildSlotInfo {
            std::uint8_t semanticType{ 0 };
            std::size_t ordinal{ 0 };
            std::string_view texName{};
        };
        std::unordered_map<std::uint16_t, ChildSlotInfo> childByIndex;
        if (const auto* childFaceRelated =
                childRace ? ResolveRaceFaceRelatedData(childRace, sex) : nullptr;
            childFaceRelated && childFaceRelated->tintMasks) {
            std::array<std::size_t, kSemanticSlotCount> semCounters{};
            for (const auto* asset : *childFaceRelated->tintMasks) {
                if (!asset) {
                    continue;
                }
                const std::uint8_t sem = asset->texture.skinTone.underlying();
                const std::size_t ord =
                    (sem < kSemanticSlotCount) ? (semCounters[sem]++) : 0u;
                if (!IsBeastMarkingSemantic(sem)) {
                    continue;
                }
                const std::string_view texName =
                    asset->texture.file.textureName.c_str()
                        ? asset->texture.file.textureName.c_str()
                        : "";
                childByIndex.emplace(asset->texture.index, ChildSlotInfo{ sem, ord, texName });
            }
        }

        std::array<std::size_t, kSemanticSlotCount> fallbackSemCounters{};
        std::vector<ChildBeastMarkingEntry> extracted;
        extracted.reserve(childTintLayers.size());
        for (const auto& layer : childTintLayers) {
            const std::uint8_t rawSem = static_cast<std::uint8_t>(layer.semanticType);
            if (layer.interpolationValue == 0u || !IsBeastMarkingSemantic(rawSem)) {
                continue;
            }
            if (layer.explicitTintIndex != State::kUnsetExplicitTintIndex) {
                if (const auto it = childByIndex.find(layer.explicitTintIndex);
                    it != childByIndex.end()) {
                    extracted.push_back(ChildBeastMarkingEntry{
                        .semanticType = it->second.semanticType,
                        .ordinalInSemantic = it->second.ordinal,
                        .texturePath = it->second.texName,
                        .color = layer.color,
                        .interpolationValue = layer.interpolationValue
                    });
                    continue;
                }
            }
            const std::size_t ord =
                (rawSem < kSemanticSlotCount) ? (fallbackSemCounters[rawSem]++) : 0u;
            extracted.push_back(ChildBeastMarkingEntry{
                .semanticType = rawSem,
                .ordinalInSemantic = ord,
                .texturePath = {},
                .color = layer.color,
                .interpolationValue = layer.interpolationValue
            });
        }

        return RemapBeastMarkingsOntoAdult(ioAdultTintLayers, extracted, adultRace, sex);
    }

    bool TryPinBeastRacialMarkingsFromNpc(
        std::vector<State::TintLayerSpec>& ioAdultTintLayers,
        const RE::TESNPC* childRootFaceNpc,
        RE::TESRace* childRace,
        RE::TESRace* adultRace,
        Foundation::Sex sex) {
        const auto adultGroup = ResolveRaceGroup(adultRace);
        if ((adultGroup != Core::RaceGroup::Argonian &&
             adultGroup != Core::RaceGroup::Khajiit) ||
            !childRootFaceNpc || !childRootFaceNpc->tintLayers ||
            childRootFaceNpc->tintLayers->empty() || !childRace) {
            return false;
        }
        const auto* childFaceRelated = ResolveRaceFaceRelatedData(childRace, sex);
        if (!childFaceRelated || !childFaceRelated->tintMasks) {
            return false;
        }

        struct ChildSlotInfo {
            std::uint8_t semanticType{ 0 };
            std::size_t ordinal{ 0 };
            std::string_view texName{};
        };
        std::unordered_map<std::uint16_t, ChildSlotInfo> childByIndex;
        std::array<std::size_t, kSemanticSlotCount> semCounters{};
        for (const auto* asset : *childFaceRelated->tintMasks) {
            if (!asset) {
                continue;
            }
            const std::uint8_t sem = asset->texture.skinTone.underlying();
            const std::size_t ord =
                (sem < kSemanticSlotCount) ? (semCounters[sem]++) : 0u;
            if (!IsBeastMarkingSemantic(sem)) {
                continue;
            }
            const std::string_view texName =
                asset->texture.file.textureName.c_str()
                    ? asset->texture.file.textureName.c_str()
                    : "";
            childByIndex.emplace(asset->texture.index, ChildSlotInfo{ sem, ord, texName });
        }

        std::vector<ChildBeastMarkingEntry> extracted;
        extracted.reserve(childRootFaceNpc->tintLayers->size());
        for (const auto* layer : *childRootFaceNpc->tintLayers) {
            if (!layer || layer->interpolationValue == 0u) {
                continue;
            }
            const auto it = childByIndex.find(layer->tintIndex);
            if (it == childByIndex.end()) {
                continue;
            }
            extracted.push_back(ChildBeastMarkingEntry{
                .semanticType = it->second.semanticType,
                .ordinalInSemantic = it->second.ordinal,
                .texturePath = it->second.texName,
                .color = ToRgbColor(layer->tintColor),
                .interpolationValue = static_cast<std::uint16_t>(
                    std::min<std::uint16_t>(100u, layer->interpolationValue))
            });
        }

        return RemapBeastMarkingsOntoAdult(ioAdultTintLayers, extracted, adultRace, sex);
    }

}  // namespace MORWHA::Engine
