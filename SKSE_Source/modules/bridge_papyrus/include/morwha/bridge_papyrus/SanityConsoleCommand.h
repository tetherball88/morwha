#pragma once

namespace MORWHA::Bridge::Papyrus {

    /// Registers the frame-input poller used by morwha_sanity to wait for 3D FaceGen and
    /// Mortal3dSyncService completion once the console (~) closes.
    void RegisterSanityInputSink() noexcept;

    /// Registers the 'morwha_sanity' ('mwsanity') in-game verification console command on an
    /// unused retail-stripped ObScript slot disjoint from mspawn, mkid, and M.A.R.A.S commands.
    bool RegisterSanityConsoleCommand();

}  // namespace MORWHA::Bridge::Papyrus
