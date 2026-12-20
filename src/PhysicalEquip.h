#pragma once

#include "Outfit.h"
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace OS {

    class PhysicalEquip {
    public:
        // Asks for the physical items to match a_outfit. ⚠ THIS DOES NO ENGINE
        // WORK AND POSTS NO SKSE TASK. It records the target and arms the
        // drain that RunPending drives, which is the whole point: doing the
        // sweep here put N forced biped rebuilds on the frame that closed the
        // editor, and the close froze for about a second.
        //
        // If physical equip is disabled in settings, the target is empty and
        // any previously applied items are removed instead.
        //
        // a_forceWhileStaging is for explicit user actions (the Settings
        // checkbox, the "no equipment" tab) that must land even while the
        // editor is staging a preview; everything else stands down while
        // staging, because the preview is built from the live inventory.
        static void SyncPlayer(const Outfit* a_outfit, bool a_forceWhileStaging = false);

        // One step of the drain, called from WorldWatch's 100 ms heartbeat
        // (PollFastState). Executes AT MOST ONE item operation per call, and
        // only once the armed delay has elapsed. Cheap and silent when nothing
        // is armed, which is nearly always.
        static void RunPending();

        // Force clear all items previously added and equipped by this system.
        // ⚠ ALSO DEFERRED, with no delay: unchecking the setting was the other
        // place that removed N items in one frame.
        static void ClearAll(bool a_removeFromInventory = true);

        // Co-save persistence (record 'PEQP')
        static std::vector<std::byte> Encode();
        static bool                   Decode(std::span<const std::byte> a_bytes);
        static void                   OnRevert();

        [[nodiscard]] static std::size_t AppliedCount();

        // True when the ledger has converged: nothing armed, nothing pending.
        // ⚠ THE TRANSMOG READS THIS (OutfitSession::PhysicalEquipStandsDownLocked).
        // The applied outfit is allowed to render as REAL gear only once this
        // says so, so the swap itself stays behind the transmog instead of
        // being watched one piece at a time. Cheap: one uncontended lock and a
        // bool.
        [[nodiscard]] static bool Settled();

    private:
        static void CollectTargetKeys(const Outfit* a_outfit, std::vector<StyleRefKey>& a_outKeys);
    };

}  // namespace OS
