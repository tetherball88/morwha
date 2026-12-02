#pragma once

#include "morwha/foundation/DomainTypes.h"

#include <optional>

namespace RE {
    class Actor;
    class BSFaceGenNiNode;
    class NiAVObject;
    class TESNPC;
}

namespace MORWHA::Engine {

    /// Applies per-actor runtime shader tints onto loaded Tier-2 Beast Chimera tails (`Slot 40`),
    /// Argonian/Dragon horn headparts, and Khajiit cat-ear fur (`BSFaceGenNiNode` subtrees) with
    /// zero new TESForms.
    void ApplyActorChimeraPartTints(
        RE::Actor* actor,
        RE::NiAVObject* root3D,
        RE::BSFaceGenNiNode* faceNode,
        std::optional<Foundation::RgbColor> tailColor,
        std::optional<Foundation::RgbColor> hornColor,
        std::optional<Foundation::RgbColor> earColor = std::nullopt);

    /// Normalizes runtime kHairTint multipliers on an actor's loaded kHair headpart geometries
    /// (and hairlines) against their decoded diffuse luminance so darkened retextures (e.g.
    /// Vanilla Hair - Salt and Wind) match standard modded hair brightness (e.g. KS Hairdos).
    void ApplyCompensatedActorHairTint(
        const RE::TESNPC* npc,
        RE::BSFaceGenNiNode* faceNode,
        Foundation::RgbColor baseHairColor);

}  // namespace MORWHA::Engine
