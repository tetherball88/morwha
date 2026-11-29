#pragma once

#include <array>
#include <string_view>

namespace RE {
    class TESObjectREFR;
}

namespace MORWHA::Bridge::Papyrus {

    /// Executes `mkid grow` / `mspawn grow` console subcommands with order-flexible tokens:
    /// `[childHex] [parentA] [parentB] [young|mature|middle|elder] [keep|replace] [Race] ["Name"]`.
    void ExecuteGrowUpConsoleSubcommand(
        RE::TESObjectREFR* consoleRef,
        const std::array<std::string_view, 5>& trailingTokens);

}  // namespace MORWHA::Bridge::Papyrus
