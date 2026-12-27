#include "TestHarness.h"

#include "morwha/state/RerollPartMask.h"

#include <cmath>
#include <string>

namespace {

    using MORWHA::Foundation::FacePartSlot;
    using MORWHA::Foundation::RgbColor;
    using MORWHA::Foundation::Seed64;
    using MORWHA::State::ApplyPureSpecPartTransplant;
    using MORWHA::State::BeastTailKind;
    using MORWHA::State::DynamicNpcSpec;
    using MORWHA::State::FormatRerollPartMask;
    using MORWHA::State::HasRerollPart;
    using MORWHA::State::kRerollMaskFaceShape;
    using MORWHA::State::kRerollMaskMakeup;
    using MORWHA::State::PluginFormRef;
    using MORWHA::State::RerollMaskRequiresCandidateSynthesis;
    using MORWHA::State::RerollPartBit;
    using MORWHA::State::RerollPartMask;
    using MORWHA::State::TintLayerSpec;
    using MORWHA::State::TintSemanticType;
    using MORWHA::State::ToRerollMask;
    using MORWHA::State::TryParseRerollPartPair;
    using MORWHA::State::TryParseRerollPartToken;

}  // namespace

MORWHA_TEST(RerollPartMask, TokenPhraseParsingAndFormatting) {
    RerollPartMask m = 0u;
    MORWHA_CHECK(TryParseRerollPartToken("makeup", m));
    MORWHA_CHECK_EQ(m, kRerollMaskMakeup);
    MORWHA_CHECK(!RerollMaskRequiresCandidateSynthesis(m));
    MORWHA_CHECK_EQ(FormatRerollPartMask(m), std::string{ "makeup" });

    MORWHA_CHECK(TryParseRerollPartToken("eyes,jaw+lips", m));
    MORWHA_CHECK(HasRerollPart(m, RerollPartBit::EyePart));
    MORWHA_CHECK(HasRerollPart(m, RerollPartBit::EyesShape));
    MORWHA_CHECK(HasRerollPart(m, RerollPartBit::Jaw));
    MORWHA_CHECK(HasRerollPart(m, RerollPartBit::Lips));
    MORWHA_CHECK(!HasRerollPart(m, RerollPartBit::Chin));
    MORWHA_CHECK(RerollMaskRequiresCandidateSynthesis(m));

    MORWHA_CHECK(TryParseRerollPartToken("ears", m));
    MORWHA_CHECK(HasRerollPart(m, RerollPartBit::EarMorph));
    MORWHA_CHECK(HasRerollPart(m, RerollPartBit::CatEars));
    MORWHA_CHECK(!RerollMaskRequiresCandidateSynthesis(m));
    MORWHA_CHECK_EQ(FormatRerollPartMask(m), std::string{ "ears" });

    MORWHA_CHECK(TryParseRerollPartPair("cat", "ears", m));
    MORWHA_CHECK_EQ(m, ToRerollMask(RerollPartBit::CatEars));
    MORWHA_CHECK(TryParseRerollPartPair("pointed", "ears", m));
    MORWHA_CHECK_EQ(m, ToRerollMask(RerollPartBit::EarMorph));
    MORWHA_CHECK(TryParseRerollPartPair("hair", "color", m));
    MORWHA_CHECK_EQ(m, ToRerollMask(RerollPartBit::HairColor));
    MORWHA_CHECK(TryParseRerollPartPair("eye", "shape", m));
    MORWHA_CHECK_EQ(m, ToRerollMask(RerollPartBit::EyesShape));
    MORWHA_CHECK(!TryParseRerollPartPair("jaw", "chin", m));

    // Must never collide with race/sex/age/reroll control keywords or invalid tokens.
    MORWHA_CHECK(!TryParseRerollPartToken("Nord", m));
    MORWHA_CHECK(!TryParseRerollPartToken("female", m));
    MORWHA_CHECK(!TryParseRerollPartToken("elder", m));
    MORWHA_CHECK(!TryParseRerollPartToken("anyrace", m));
    MORWHA_CHECK(!TryParseRerollPartToken("FF000805", m));
    MORWHA_CHECK(!TryParseRerollPartToken("eyes,invalidpart", m));
    MORWHA_CHECK_EQ(FormatRerollPartMask(kRerollMaskFaceShape), std::string{ "face" });
}

MORWHA_TEST(RerollPartMask, PureSpecTransplantSurgicalIsolation) {
    DynamicNpcSpec target{};
    target.seed = Seed64{ 0x1001ull };
    target.secondaryRaceRef = PluginFormRef{ "Skyrim.esm", 0x013743u };
    target.skinColor = RgbColor{ 200, 160, 140 };
    target.hairColor = RgbColor{ 80, 50, 35 };
    target.height = 1.00f;
    target.weight = 40.0f;
    target.voiceTypeRef = PluginFormRef{ "Skyrim.esm", 0x013AE3u };
    target.faceMorphs.morphs.fill(0.10f);
    target.faceMorphs.parts = { 1, 0x7F7FFFFF, 2, 3 };
    target.lipSculptResidual = { 0.12f, 0.15f, 0.08f, -0.05f };
    target.tintLayers = {
        TintLayerSpec{ TintSemanticType::SkinTone, 1u, RgbColor{ 200, 160, 140 }, 100u },
        TintLayerSpec{ TintSemanticType::LipColor, 20u, RgbColor{ 140, 60, 64 }, 30u },
        TintLayerSpec{ TintSemanticType::Eyeliner, 21u, RgbColor{ 28, 22, 22 }, 25u },
        TintLayerSpec{ TintSemanticType::LaughLines, 22u, RgbColor{ 90, 70, 62 }, 12u }
    };

    DynamicNpcSpec cand = target;
    cand.seed = Seed64{ 0x2002ull };
    cand.skinColor = RgbColor{ 130, 95, 75 };
    cand.hairColor = RgbColor{ 220, 190, 120 };
    cand.height = 1.07f;
    cand.weight = 65.0f;
    cand.voiceTypeRef = PluginFormRef{ "Skyrim.esm", 0x013ADBu };
    cand.faceMorphs.morphs.fill(-0.40f);
    cand.faceMorphs.parts = { 9, 0x7F7FFFFF, 8, 7 };
    cand.lipSculptResidual = { 0.42f, 0.36f, 0.25f, 0.14f };
    cand.tintLayers = {
        TintLayerSpec{ TintSemanticType::SkinTone, 1u, RgbColor{ 130, 95, 75 }, 100u },
        TintLayerSpec{ TintSemanticType::LipColor, 20u, RgbColor{ 170, 48, 56 }, 44u },
        TintLayerSpec{ TintSemanticType::Eyeliner, 21u, RgbColor{ 16, 14, 14 }, 40u }
    };

    // Transplant ONLY Jaw + Lips + EarMorph: verify strict isolation of all other fields.
    const RerollPartMask mask =
        ToRerollMask(RerollPartBit::Jaw) |
        ToRerollMask(RerollPartBit::Lips) |
        ToRerollMask(RerollPartBit::EarMorph);
    MORWHA_CHECK(ApplyPureSpecPartTransplant(target, cand, mask, /*isBeastRace=*/false));

    // Jaw morphs [2, 3, 4] changed; Chin [14, 15, 16], Nose [0, 1], Eyes [7, 8, 17] untouched.
    MORWHA_CHECK(std::fabs(target.faceMorphs.morphs[2] - (-0.40f)) < 1e-5f);
    MORWHA_CHECK(std::fabs(target.faceMorphs.morphs[3] - (-0.40f)) < 1e-5f);
    MORWHA_CHECK(std::fabs(target.faceMorphs.morphs[4] - (-0.40f)) < 1e-5f);
    MORWHA_CHECK(std::fabs(target.faceMorphs.morphs[0] - 0.10f) < 1e-5f);
    MORWHA_CHECK(std::fabs(target.faceMorphs.morphs[14] - 0.10f) < 1e-5f);
    MORWHA_CHECK_EQ(target.faceMorphs.parts[static_cast<std::size_t>(FacePartSlot::Nose)], 1);
    MORWHA_CHECK_EQ(target.faceMorphs.parts[static_cast<std::size_t>(FacePartSlot::Eyes)], 2);

    // LipColor updated; SkinTone, Eyeliner, LaughLines preserved.
    bool sawNewLip = false;
    bool sawOldEyeliner = false;
    bool sawOldLaugh = false;
    for (const auto& l : target.tintLayers) {
        if (l.semanticType == TintSemanticType::LipColor) {
            sawNewLip = (l.interpolationValue == 44u && l.color.r == 170u);
        } else if (l.semanticType == TintSemanticType::Eyeliner) {
            sawOldEyeliner = (l.interpolationValue == 25u);
        } else if (l.semanticType == TintSemanticType::LaughLines) {
            sawOldLaugh = (l.interpolationValue == 12u);
        }
    }
    MORWHA_CHECK(sawNewLip);
    MORWHA_CHECK(sawOldEyeliner);
    MORWHA_CHECK(sawOldLaugh);

    // earMorphSeed updated independently while primary spec.seed, skin, hair, body, voice stayed intact.
    MORWHA_CHECK(target.earMorphSeed.has_value());
    MORWHA_CHECK_EQ(target.earMorphSeed->raw(), std::uint64_t{ 0x2002ull });
    MORWHA_CHECK_EQ(target.seed.raw(), std::uint64_t{ 0x1001ull });
    MORWHA_CHECK_EQ(target.skinColor.r, std::uint8_t{ 200u });
    MORWHA_CHECK_EQ(target.hairColor.r, std::uint8_t{ 80u });
    MORWHA_CHECK(std::fabs(target.height - 1.00f) < 1e-5f);
    MORWHA_CHECK_EQ(target.voiceTypeRef.localId, std::uint32_t{ 0x013AE3u });

    // Lipstick makeup reroll (RerollPartBit::Lips) preserves 3D lipSculptResidual;
    // Mouth geometry reroll (RerollPartBit::Mouth) transplants lipSculptResidual + LipType preset.
    MORWHA_CHECK(std::fabs(target.lipSculptResidual[0] - 0.12f) < 1e-5f);
    MORWHA_CHECK_EQ(target.faceMorphs.parts[static_cast<std::size_t>(FacePartSlot::Mouth)], 3);
    MORWHA_CHECK(ApplyPureSpecPartTransplant(
        target, cand, ToRerollMask(RerollPartBit::Mouth), /*isBeastRace=*/false));
    MORWHA_CHECK(std::fabs(target.lipSculptResidual[0] - 0.42f) < 1e-5f);
    MORWHA_CHECK(std::fabs(target.lipSculptResidual[1] - 0.36f) < 1e-5f);
    MORWHA_CHECK_EQ(target.faceMorphs.parts[static_cast<std::size_t>(FacePartSlot::Mouth)], 7);
}
