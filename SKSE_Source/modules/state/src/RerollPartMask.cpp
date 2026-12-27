#include "morwha/state/RerollPartMask.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>
#include <vector>

namespace MORWHA::State {

    namespace {

        [[nodiscard]] std::string NormalizePartKey(std::string_view raw) {
            std::string out;
            out.reserve(raw.size());
            for (const char ch : raw) {
                const auto uch = static_cast<unsigned char>(ch);
                if (std::isalnum(uch) != 0) {
                    out.push_back(static_cast<char>(std::tolower(uch)));
                }
            }
            return out;
        }

        [[nodiscard]] bool TryMatchSingleNormalizedKey(
            std::string_view key,
            RerollPartMask& outMask) noexcept {
            if (key.empty()) {
                return false;
            }

            // Face shape clusters & combined face/eyes/brows
            if (key == "eyes" || key == "eye") {
                outMask = ToRerollMask(RerollPartBit::EyePart) |
                          ToRerollMask(RerollPartBit::EyesShape);
                return true;
            }
            if (key == "eyecolor" || key == "eyescolor" || key == "iris" ||
                key == "eyestyle" || key == "eyepart") {
                outMask = ToRerollMask(RerollPartBit::EyePart);
                return true;
            }
            if (key == "eyeshape" || key == "eyesshape") {
                outMask = ToRerollMask(RerollPartBit::EyesShape);
                return true;
            }
            if (key == "nose") {
                outMask = ToRerollMask(RerollPartBit::Nose);
                return true;
            }
            if (key == "brows" || key == "brow" || key == "eyebrows" || key == "eyebrow") {
                outMask = ToRerollMask(RerollPartBit::BrowPart) |
                          ToRerollMask(RerollPartBit::BrowsShape);
                return true;
            }
            if (key == "browshape" || key == "browsshape" || key == "eyebrowshape" ||
                key == "eyebrowsshape") {
                outMask = ToRerollMask(RerollPartBit::BrowsShape);
                return true;
            }
            if (key == "browpart" || key == "browstyle" || key == "browsstyle" ||
                key == "eyebrowstyle") {
                outMask = ToRerollMask(RerollPartBit::BrowPart);
                return true;
            }
            if (key == "mouth" || key == "lipshape" || key == "lipsshape") {
                outMask = ToRerollMask(RerollPartBit::Mouth);
                return true;
            }
            if (key == "cheeks" || key == "cheek" || key == "cheekbones") {
                outMask = ToRerollMask(RerollPartBit::Cheeks);
                return true;
            }
            if (key == "jaw" || key == "jawline") {
                outMask = ToRerollMask(RerollPartBit::Jaw);
                return true;
            }
            if (key == "chin") {
                outMask = ToRerollMask(RerollPartBit::Chin);
                return true;
            }
            if (key == "jawchin") {
                outMask = ToRerollMask(RerollPartBit::Jaw) | ToRerollMask(RerollPartBit::Chin);
                return true;
            }
            if (key == "face" || key == "faceshape" || key == "morphs") {
                outMask = kRerollMaskFaceShape;
                return true;
            }

            // Head parts
            if (key == "hair" || key == "hairstyle") {
                outMask = ToRerollMask(RerollPartBit::Hair);
                return true;
            }
            if (key == "haircolor" || key == "haircolour") {
                outMask = ToRerollMask(RerollPartBit::HairColor);
                return true;
            }
            if (key == "beard" || key == "facialhair") {
                outMask = ToRerollMask(RerollPartBit::Beard);
                return true;
            }
            if (key == "scars" || key == "scar") {
                outMask = ToRerollMask(RerollPartBit::Scars);
                return true;
            }

            // Skin, complexion & makeup
            if (key == "skin" || key == "skincolor" || key == "skincolour" || key == "skintone") {
                outMask = ToRerollMask(RerollPartBit::Skin);
                return true;
            }
            if (key == "complexion" || key == "freckles") {
                outMask = ToRerollMask(RerollPartBit::Complexion);
                return true;
            }
            if (key == "makeup") {
                outMask = kRerollMaskMakeup;
                return true;
            }
            if (key == "lips" || key == "lip" || key == "lipstick" || key == "lipcolor" ||
                key == "lipscolor") {
                outMask = ToRerollMask(RerollPartBit::Lips);
                return true;
            }
            if (key == "eyeliner" || key == "liner") {
                outMask = ToRerollMask(RerollPartBit::Eyeliner);
                return true;
            }
            if (key == "blush" || key == "cheekcolor") {
                outMask = ToRerollMask(RerollPartBit::Blush);
                return true;
            }
            if (key == "eyeshadow" || key == "shadow") {
                outMask = ToRerollMask(RerollPartBit::Eyeshadow);
                return true;
            }

            // Ears, horns & chimera accessories
            if (key == "ears" || key == "ear") {
                outMask = ToRerollMask(RerollPartBit::EarMorph) |
                          ToRerollMask(RerollPartBit::CatEars);
                return true;
            }
            if (key == "pointedears" || key == "elfears" || key == "merears" ||
                key == "earmorph" || key == "earshape") {
                outMask = ToRerollMask(RerollPartBit::EarMorph);
                return true;
            }
            if (key == "catears" || key == "khajiitears" || key == "beastears" ||
                key == "felineears") {
                outMask = ToRerollMask(RerollPartBit::CatEars);
                return true;
            }
            if (key == "horns" || key == "horn") {
                outMask = ToRerollMask(RerollPartBit::Horns);
                return true;
            }
            if (key == "teeth" || key == "fangs") {
                outMask = ToRerollMask(RerollPartBit::Teeth);
                return true;
            }
            if (key == "tail") {
                outMask = ToRerollMask(RerollPartBit::Tail);
                return true;
            }
            if (key == "hybridskin" || key == "fur" || key == "scales") {
                outMask = ToRerollMask(RerollPartBit::HybridSkin);
                return true;
            }
            if (key == "chimera") {
                outMask = kRerollMaskChimera;
                return true;
            }

            // Body & voice
            if (key == "body" || key == "height" || key == "weight") {
                outMask = ToRerollMask(RerollPartBit::Body);
                return true;
            }
            if (key == "voice") {
                outMask = ToRerollMask(RerollPartBit::Voice);
                return true;
            }
            return false;
        }

        void ReplaceTintLayersOfType(
            std::vector<TintLayerSpec>& targetLayers,
            const std::vector<TintLayerSpec>& sourceLayers,
            TintSemanticType semType) {
            std::erase_if(targetLayers, [&](const TintLayerSpec& layer) {
                return layer.semanticType == semType;
            });
            for (const auto& src : sourceLayers) {
                if (src.semanticType == semType) {
                    targetLayers.push_back(src);
                }
            }
        }

    }  // namespace

    bool TryParseRerollPartToken(std::string_view token, RerollPartMask& outMask) noexcept {
        if (token.empty()) {
            return false;
        }
        RerollPartMask combined = 0u;
        std::size_t cursor = 0u;
        bool parsedAny = false;
        while (cursor <= token.size()) {
            const std::size_t sep = token.find_first_of(",+|", cursor);
            const std::size_t end = (sep == std::string_view::npos) ? token.size() : sep;
            const std::string_view piece = token.substr(cursor, end - cursor);
            const std::string norm = NormalizePartKey(piece);
            RerollPartMask pieceMask = 0u;
            if (!TryMatchSingleNormalizedKey(norm, pieceMask)) {
                return false;
            }
            combined |= pieceMask;
            parsedAny = true;
            if (sep == std::string_view::npos) {
                break;
            }
            cursor = sep + 1u;
        }
        if (!parsedAny || combined == 0u) {
            return false;
        }
        outMask = combined;
        return true;
    }

    bool TryParseRerollPartPair(
        std::string_view first,
        std::string_view second,
        RerollPartMask& outMask) noexcept {
        if (first.empty() || second.empty()) {
            return false;
        }
        const std::string combined = NormalizePartKey(first) + NormalizePartKey(second);
        // Only recognize genuine compound phrases, never accidental merges of unrelated words.
        if (combined == "catears" || combined == "khajiitears" || combined == "beastears" ||
            combined == "felineears" || combined == "pointedears" || combined == "elfears" ||
            combined == "merears" || combined == "earshape" || combined == "haircolor" ||
            combined == "haircolour" || combined == "eyecolor" || combined == "eyescolor" ||
            combined == "eyeshape" || combined == "eyesshape" || combined == "eyestyle" ||
            combined == "browshape" || combined == "browsshape" || combined == "eyebrowshape" ||
            combined == "eyebrowsshape" || combined == "browstyle" || combined == "browsstyle" ||
            combined == "eyebrowstyle" || combined == "skincolor" || combined == "skincolour" ||
            combined == "skintone" || combined == "facialhair" || combined == "hybridskin" ||
            combined == "faceshape" || combined == "lipcolor" || combined == "lipscolor" ||
            combined == "lipshape" || combined == "lipsshape" || combined == "eyeshadow" ||
            combined == "eyeliner" || combined == "cheekcolor") {
            return TryMatchSingleNormalizedKey(combined, outMask);
        }
        return false;
    }

    std::string FormatRerollPartMask(RerollPartMask mask) {
        if (mask == 0u) {
            return "all";
        }
        std::vector<std::string_view> labels;
        RerollPartMask rem = mask;

        if ((rem & kRerollMaskFaceShape) == kRerollMaskFaceShape) {
            labels.push_back("face");
            rem &= ~kRerollMaskFaceShape;
        }
        if ((rem & kRerollMaskMakeup) == kRerollMaskMakeup) {
            labels.push_back("makeup");
            rem &= ~kRerollMaskMakeup;
        }
        if ((rem & kRerollMaskChimera) == kRerollMaskChimera) {
            labels.push_back("chimera");
            rem &= ~kRerollMaskChimera;
        }
        constexpr RerollPartMask kBothEyes =
            ToRerollMask(RerollPartBit::EyePart) | ToRerollMask(RerollPartBit::EyesShape);
        if ((rem & kBothEyes) == kBothEyes) {
            labels.push_back("eyes");
            rem &= ~kBothEyes;
        }
        constexpr RerollPartMask kBothBrows =
            ToRerollMask(RerollPartBit::BrowPart) | ToRerollMask(RerollPartBit::BrowsShape);
        if ((rem & kBothBrows) == kBothBrows) {
            labels.push_back("brows");
            rem &= ~kBothBrows;
        }
        constexpr RerollPartMask kBothEars =
            ToRerollMask(RerollPartBit::EarMorph) | ToRerollMask(RerollPartBit::CatEars);
        if ((rem & kBothEars) == kBothEars) {
            labels.push_back("ears");
            rem &= ~kBothEars;
        }

        struct NamedBit {
            RerollPartBit bit;
            std::string_view label;
        };
        constexpr std::array<NamedBit, 27> kSingleBits = {{
            { RerollPartBit::EyesShape, "eye_shape" },
            { RerollPartBit::EyePart, "eye_color" },
            { RerollPartBit::Nose, "nose" },
            { RerollPartBit::BrowsShape, "brow_shape" },
            { RerollPartBit::BrowPart, "brow_style" },
            { RerollPartBit::Mouth, "mouth" },
            { RerollPartBit::Cheeks, "cheeks" },
            { RerollPartBit::Jaw, "jaw" },
            { RerollPartBit::Chin, "chin" },
            { RerollPartBit::Hair, "hair" },
            { RerollPartBit::HairColor, "hair_color" },
            { RerollPartBit::Beard, "beard" },
            { RerollPartBit::Scars, "scars" },
            { RerollPartBit::Skin, "skin" },
            { RerollPartBit::Complexion, "complexion" },
            { RerollPartBit::Lips, "lips" },
            { RerollPartBit::Eyeliner, "eyeliner" },
            { RerollPartBit::Blush, "blush" },
            { RerollPartBit::Eyeshadow, "eyeshadow" },
            { RerollPartBit::EarMorph, "pointed_ears" },
            { RerollPartBit::CatEars, "cat_ears" },
            { RerollPartBit::Horns, "horns" },
            { RerollPartBit::Teeth, "teeth" },
            { RerollPartBit::Tail, "tail" },
            { RerollPartBit::HybridSkin, "hybrid_skin" },
            { RerollPartBit::Body, "body" },
            { RerollPartBit::Voice, "voice" },
        }};

        for (const auto& entry : kSingleBits) {
            if (HasRerollPart(rem, entry.bit)) {
                labels.push_back(entry.label);
            }
        }

        std::string out;
        for (std::size_t i = 0; i < labels.size(); ++i) {
            if (i > 0u) {
                out.append(", ");
            }
            out.append(labels[i]);
        }
        return out;
    }

    bool ApplyPureSpecPartTransplant(
        DynamicNpcSpec& target,
        const DynamicNpcSpec& candidate,
        RerollPartMask mask,
        bool isBeastRace) {
        const DynamicNpcSpec before = target;

        if (HasRerollPart(mask, RerollPartBit::Nose)) {
            target.faceMorphs.morphs[0] = candidate.faceMorphs.morphs[0];
            target.faceMorphs.morphs[1] = candidate.faceMorphs.morphs[1];
            target.faceMorphs.parts[static_cast<std::size_t>(Foundation::FacePartSlot::Nose)] =
                candidate.faceMorphs.parts[static_cast<std::size_t>(Foundation::FacePartSlot::Nose)];
        }
        if (HasRerollPart(mask, RerollPartBit::Jaw)) {
            target.faceMorphs.morphs[2] = candidate.faceMorphs.morphs[2];
            target.faceMorphs.morphs[3] = candidate.faceMorphs.morphs[3];
            target.faceMorphs.morphs[4] = candidate.faceMorphs.morphs[4];
        }
        if (HasRerollPart(mask, RerollPartBit::Cheeks)) {
            target.faceMorphs.morphs[5] = candidate.faceMorphs.morphs[5];
            target.faceMorphs.morphs[6] = candidate.faceMorphs.morphs[6];
        }
        if (HasRerollPart(mask, RerollPartBit::EyesShape)) {
            target.faceMorphs.morphs[7] = candidate.faceMorphs.morphs[7];
            target.faceMorphs.morphs[8] = candidate.faceMorphs.morphs[8];
            target.faceMorphs.morphs[17] = candidate.faceMorphs.morphs[17];
            target.faceMorphs.parts[static_cast<std::size_t>(Foundation::FacePartSlot::Eyes)] =
                candidate.faceMorphs.parts[static_cast<std::size_t>(Foundation::FacePartSlot::Eyes)];
        }
        if (HasRerollPart(mask, RerollPartBit::BrowsShape)) {
            target.faceMorphs.morphs[9] = candidate.faceMorphs.morphs[9];
            target.faceMorphs.morphs[10] = candidate.faceMorphs.morphs[10];
            target.faceMorphs.morphs[11] = candidate.faceMorphs.morphs[11];
        }
        if (HasRerollPart(mask, RerollPartBit::Mouth)) {
            target.faceMorphs.morphs[12] = candidate.faceMorphs.morphs[12];
            target.faceMorphs.morphs[13] = candidate.faceMorphs.morphs[13];
            target.faceMorphs.parts[static_cast<std::size_t>(Foundation::FacePartSlot::Mouth)] =
                candidate.faceMorphs.parts[static_cast<std::size_t>(Foundation::FacePartSlot::Mouth)];
            target.lipSculptResidual = candidate.lipSculptResidual;
        }
        if (HasRerollPart(mask, RerollPartBit::Chin)) {
            target.faceMorphs.morphs[14] = candidate.faceMorphs.morphs[14];
            target.faceMorphs.morphs[15] = candidate.faceMorphs.morphs[15];
            target.faceMorphs.morphs[16] = candidate.faceMorphs.morphs[16];
        }

        if (HasRerollPart(mask, RerollPartBit::Skin)) {
            target.skinColor = candidate.skinColor;
            if (isBeastRace) {
                target.tintLayers = candidate.tintLayers;
            } else {
                ReplaceTintLayersOfType(
                    target.tintLayers, candidate.tintLayers, TintSemanticType::SkinTone);
            }
        }
        if (HasRerollPart(mask, RerollPartBit::HairColor)) {
            target.hairColor = candidate.hairColor;
            target.hairColorFormRef = candidate.hairColorFormRef;
            if (target.beastTailKind == BeastTailKind::Khajiit && candidate.tailColor.has_value()) {
                target.tailColor = candidate.tailColor;
            }
        }
        if (HasRerollPart(mask, RerollPartBit::Complexion)) {
            target.faceTextureSetRef = candidate.faceTextureSetRef;
        }
        if (HasRerollPart(mask, RerollPartBit::Lips)) {
            ReplaceTintLayersOfType(
                target.tintLayers, candidate.tintLayers, TintSemanticType::LipColor);
        }
        if (HasRerollPart(mask, RerollPartBit::Eyeliner)) {
            ReplaceTintLayersOfType(
                target.tintLayers, candidate.tintLayers, TintSemanticType::Eyeliner);
        }
        if (HasRerollPart(mask, RerollPartBit::Blush)) {
            ReplaceTintLayersOfType(
                target.tintLayers, candidate.tintLayers, TintSemanticType::CheekColor);
        }
        if (HasRerollPart(mask, RerollPartBit::Eyeshadow)) {
            ReplaceTintLayersOfType(
                target.tintLayers, candidate.tintLayers, TintSemanticType::EyeSocketUpper);
        }

        if (HasRerollPart(mask, RerollPartBit::EarMorph) &&
            !target.secondaryRaceRef.IsEmpty() &&
            candidate.seed.raw() != 0u) {
            target.earMorphSeed = candidate.seed;
        }
        if (HasRerollPart(mask, RerollPartBit::Horns)) {
            target.skinAddonRefs = candidate.skinAddonRefs;
            target.hornColor = candidate.hornColor;
        }
        if (HasRerollPart(mask, RerollPartBit::Teeth)) {
            target.beastTeethKind = candidate.beastTeethKind;
        }
        if (HasRerollPart(mask, RerollPartBit::Tail)) {
            target.beastTailKind = candidate.beastTailKind;
            target.tailColor = candidate.tailColor;
        }
        if (HasRerollPart(mask, RerollPartBit::HybridSkin)) {
            target.hybridSkinId = candidate.hybridSkinId;
        }
        if (HasRerollPart(mask, RerollPartBit::Body)) {
            target.height = candidate.height;
            target.weight = candidate.weight;
        }
        if (HasRerollPart(mask, RerollPartBit::Voice)) {
            target.voiceTypeRef = candidate.voiceTypeRef;
        }

        return !(target == before);
    }

}  // namespace MORWHA::State
