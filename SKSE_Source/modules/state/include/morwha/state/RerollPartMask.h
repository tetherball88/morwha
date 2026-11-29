#pragma once

#include "morwha/state/RegistryTypes.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace MORWHA::State {

    enum class RerollPartBit : std::uint32_t {
        None       = 0u,

        // Face shape morph clusters (faceMorphs sliders + presets)
        EyesShape  = 1u << 0,   // morphs 7, 8, 17 + parts[Eyes]
        Nose       = 1u << 1,   // morphs 0, 1 + parts[Nose]
        BrowsShape = 1u << 2,   // morphs 9, 10, 11
        Mouth      = 1u << 3,   // morphs 12, 13 + parts[Mouth]
        Cheeks     = 1u << 4,   // morphs 5, 6
        Jaw        = 1u << 5,   // morphs 2, 3, 4
        Chin       = 1u << 6,   // morphs 14, 15, 16

        // Head parts
        EyePart    = 1u << 7,   // kEyes headpart (iris color / eye style)
        Hair       = 1u << 8,   // kHair headpart
        BrowPart   = 1u << 9,   // kEyebrows headpart
        Beard      = 1u << 10,  // kFacialHair headpart
        Scars      = 1u << 11,  // kScar headpart

        // Colors, complexion & makeup tints
        Skin       = 1u << 12,  // skinColor + SkinTone tint (+ beast markings on beast races)
        HairColor  = 1u << 13,  // hairColor + hairColorFormRef
        Complexion = 1u << 14,  // faceTextureSetRef
        Lips       = 1u << 15,  // LipColor tint layer
        Eyeliner   = 1u << 16,  // Eyeliner tint layer
        Blush      = 1u << 17,  // CheekColor tint layer
        Eyeshadow  = 1u << 18,  // EyeSocketUpper tint layer

        // Mixed-heritage & Chimera accessories
        EarMorph   = 1u << 19,  // Man x Mer pointed-ear cross-race morph seed
        CatEars    = 1u << 20,  // Khajiit cataloged ear headpart(s)
        Horns      = 1u << 21,  // Argonian cataloged horn headpart(s) + skinAddonRefs + hornColor
        Teeth      = 1u << 22,  // beastTeethKind + mouth headpart
        Tail       = 1u << 23,  // beastTailKind + tailColor
        HybridSkin = 1u << 24,  // hybridSkinId

        // Body & voice
        Body       = 1u << 25,  // height + weight
        Voice      = 1u << 26   // voiceTypeRef
    };

    using RerollPartMask = std::uint32_t;

    [[nodiscard]] constexpr RerollPartMask ToRerollMask(RerollPartBit bit) noexcept {
        return static_cast<RerollPartMask>(bit);
    }

    [[nodiscard]] constexpr bool HasRerollPart(RerollPartMask mask, RerollPartBit bit) noexcept {
        return (mask & ToRerollMask(bit)) != 0u;
    }

    inline constexpr RerollPartMask kRerollMaskFaceShape =
        ToRerollMask(RerollPartBit::EyesShape) |
        ToRerollMask(RerollPartBit::Nose) |
        ToRerollMask(RerollPartBit::BrowsShape) |
        ToRerollMask(RerollPartBit::Mouth) |
        ToRerollMask(RerollPartBit::Cheeks) |
        ToRerollMask(RerollPartBit::Jaw) |
        ToRerollMask(RerollPartBit::Chin);

    inline constexpr RerollPartMask kRerollMaskMakeup =
        ToRerollMask(RerollPartBit::Lips) |
        ToRerollMask(RerollPartBit::Eyeliner) |
        ToRerollMask(RerollPartBit::Blush) |
        ToRerollMask(RerollPartBit::Eyeshadow);

    inline constexpr RerollPartMask kRerollMaskChimera =
        ToRerollMask(RerollPartBit::CatEars) |
        ToRerollMask(RerollPartBit::Horns) |
        ToRerollMask(RerollPartBit::Teeth) |
        ToRerollMask(RerollPartBit::Tail) |
        ToRerollMask(RerollPartBit::HybridSkin);

    /// Bits whose faithful synthesis requires donor recombination or beast/chimera pigment inheritance.
    inline constexpr RerollPartMask kRerollMaskDonorDependent =
        kRerollMaskFaceShape |
        ToRerollMask(RerollPartBit::EyePart) |
        ToRerollMask(RerollPartBit::Skin) |
        ToRerollMask(RerollPartBit::HairColor) |
        ToRerollMask(RerollPartBit::Teeth) |
        ToRerollMask(RerollPartBit::Tail) |
        ToRerollMask(RerollPartBit::HybridSkin) |
        ToRerollMask(RerollPartBit::Body);

    [[nodiscard]] constexpr bool RerollMaskRequiresCandidateSynthesis(RerollPartMask mask) noexcept {
        return (mask & kRerollMaskDonorDependent) != 0u;
    }

    [[nodiscard]] constexpr bool RerollMaskHasFaceShape(RerollPartMask mask) noexcept {
        return (mask & kRerollMaskFaceShape) != 0u;
    }

    [[nodiscard]] constexpr bool RerollMaskHasMakeup(RerollPartMask mask) noexcept {
        return (mask & kRerollMaskMakeup) != 0u;
    }

    /// Parses a single part token or comma/plus-delimited list (e.g. "jaw", "cat_ears", "eyes,makeup").
    /// Returns true only if every non-empty sub-token resolves to a known part mask.
    [[nodiscard]] bool TryParseRerollPartToken(
        std::string_view token,
        RerollPartMask& outMask) noexcept;

    /// Parses natural two-word console phrases such as "cat ears", "hair color", "eye shape",
    /// "pointed ears", "skin tone", "facial hair", "hybrid skin", etc.
    [[nodiscard]] bool TryParseRerollPartPair(
        std::string_view first,
        std::string_view second,
        RerollPartMask& outMask) noexcept;

    /// Formats a non-zero RerollPartMask into a concise human-readable comma-separated label list.
    [[nodiscard]] std::string FormatRerollPartMask(RerollPartMask mask);

    /// Pure engine-free transplant of non-BGSHeadPart DynamicNpcSpec fields requested by `mask`
    /// from `candidate` onto `target`. Returns true if any field on `target` changed.
    bool ApplyPureSpecPartTransplant(
        DynamicNpcSpec& target,
        const DynamicNpcSpec& candidate,
        RerollPartMask mask,
        bool isBeastRace = false);

}  // namespace MORWHA::State
