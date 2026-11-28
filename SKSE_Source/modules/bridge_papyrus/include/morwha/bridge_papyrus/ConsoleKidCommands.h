#pragma once

#include <string_view>

namespace MORWHA::Bridge::Papyrus {

    /// Registers the dedicated 'morwha_kid' ('mkid') console command on a free SCRIPT_FUNCTION slot.
    bool RegisterKidConsoleCommand(std::string_view excludeClaimedSlot);

}  // namespace MORWHA::Bridge::Papyrus
