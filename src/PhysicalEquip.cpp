#include "PCH.h"

#include "PhysicalEquip.h"
#include "PhysicalEquipPlan.h"

#include "CbpcArmorClass.h"    // r55: the shown chest class rides the worn form
#include "OutfitSession.h"     // IsStaging / IsSuspended: the drain stands down
#include "ProfileApply.h"      // InFlight: an apply owns the outfit, not us
#include "SceneGuard.h"        // never swap gear in the middle of a scene
#include "Settings.h"
#include "StyleRef.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <optional>

namespace OS {

    namespace {
        std::mutex               g_equipLock;
        PhysicalEquipPlan::State g_state;

        // ⚠ THE PACING UNIT, AND IT IS THE HEARTBEAT'S OWN SLICE. WorldWatch
        // posts PollFastState every 100 ms (WorldWatch.cpp:1221), so one
        // operation per slice is one operation per frame budget rather than N
        // of them in the frame that closed the editor.
        constexpr double kOpSpacingSeconds = 0.1;
        // How far a guard pushes the drain out. Long enough that a paused drain
        // costs one predicate per heartbeat instead of re-running the guards
        // and the ensure scan twelve times a second, short enough that the
        // outfit lands promptly once the reason for the pause goes away.
        constexpr double kPausedRetrySeconds = 2.0;

        [[nodiscard]] double NowSeconds() {
            using clock = std::chrono::steady_clock;
            return std::chrono::duration<double>(clock::now().time_since_epoch()).count();
        }

        [[nodiscard]] double DelaySeconds() {
            const float configured = Settings::GetSingleton().physicalEquipDelaySeconds;
            const float clamped    = std::clamp(configured,
                                                Settings::kPhysicalEquipDelayMin,
                                                Settings::kPhysicalEquipDelayMax);
            return static_cast<double>(clamped);
        }

        void DeferPending() {
            std::scoped_lock l(g_equipLock);
            PhysicalEquipPlan::Defer(g_state, NowSeconds(), kPausedRetrySeconds);
        }

        // ⚠ THE LIFE STATE, NOT IsDead. The player is essential, so IsDead(true)
        // can answer false while they are face-down in bleedout, and that is
        // exactly the moment the engine must not be asked to rebuild a biped.
        [[nodiscard]] bool PlayerIsDown(RE::PlayerCharacter* a_player) {
            auto* const state = a_player->AsActorState();
            if (!state) {
                return false;
            }
            switch (state->GetLifeState()) {
                case RE::ACTOR_LIFE_STATE::kDying:
                case RE::ACTOR_LIFE_STATE::kDead:
                case RE::ACTOR_LIFE_STATE::kEssentialDown:
                case RE::ACTOR_LIFE_STATE::kBleedout:
                    return true;
                default:
                    return false;
            }
        }

        // Whether the player is actually WEARING a_object right now. This is
        // what makes the ensure pass cost one predicate instead of one forced
        // rebuild: an item the player put back on themselves is already right.
        [[nodiscard]] bool IsWorn(RE::PlayerCharacter* a_player, RE::TESBoundObject* a_object) {
            if (auto* const armo = a_object->As<RE::TESObjectARMO>()) {
                return a_player->GetWornArmor(armo->GetFormID()) != nullptr;
            }
            if (auto* const weap = a_object->As<RE::TESObjectWEAP>()) {
                return a_player->GetEquippedObject(false) == weap ||
                       a_player->GetEquippedObject(true) == weap;
            }
            if (auto* const ammo = a_object->As<RE::TESAmmo>()) {
                return a_player->GetCurrentAmmo() == ammo;
            }
            return false;
        }

        enum class ExecResult {
            kDone,   // the world changed; Commit the op
            kSkip,   // the op cannot be done at all; drop the key
            kDefer,  // not now; try again after the delay
        };

        // One item operation. ⚠ ONE, AND THE CALLER PACES THEM. Every branch
        // here can force a biped rebuild, which is the whole cost this file
        // exists to spread out.
        ExecResult ExecuteOp(RE::PlayerCharacter*             a_player,
                             RE::ActorEquipManager*           a_equipMgr,
                             const PhysicalEquipPlan::Op&     a_op) {
            auto* const bound = StyleRef::ResolveAny(a_op.key);
            if (!bound) {
                // A removed plugin. Dropping the key is what keeps the drain
                // converging; retrying would warn once per heartbeat forever.
                spdlog::warn("PhysicalEquip: cannot resolve '{}:{:08X}'; skipping it "
                             "for this sync.",
                             a_op.key.modName,
                             a_op.key.localFormID);
                return ExecResult::kSkip;
            }

            switch (a_op.kind) {
                case PhysicalEquipPlan::OpKind::kRemove:
                    if (a_player->GetItemCount(bound) > 0) {
                        a_equipMgr->UnequipObject(a_player, bound, nullptr, 1, nullptr,
                                                  false, true, false, true);
                        a_player->RemoveItem(bound, 1, RE::ITEM_REMOVE_REASON::kRemove,
                                             nullptr, nullptr);
                    }
                    return ExecResult::kDone;

                case PhysicalEquipPlan::OpKind::kAdd:
                    // ⚠ NEVER A SECOND COPY. The player may already own the
                    // piece (bought it, or a previous drain added it and the
                    // ledger was reset by a load); adding again would leave a
                    // duplicate in the container that kRemove only takes one of.
                    if (a_player->GetItemCount(bound) == 0) {
                        a_player->AddObjectToContainer(bound, nullptr, 1, nullptr);
                    }
                    a_equipMgr->EquipObject(a_player, bound, nullptr, 1, nullptr,
                                            false, true, false, true);
                    return ExecResult::kDone;

                case PhysicalEquipPlan::OpKind::kEnsure:
                    if (a_player->GetItemCount(bound) == 0) {
                        // Sold, dropped or consumed since the ledger was
                        // written. Not ours to conjure back.
                        return ExecResult::kSkip;
                    }
                    if (!IsWorn(a_player, bound)) {
                        a_equipMgr->EquipObject(a_player, bound, nullptr, 1, nullptr,
                                                false, false, false, true);
                    }
                    return ExecResult::kDone;
            }
            return ExecResult::kSkip;
        }
    }  // namespace

    void PhysicalEquip::CollectTargetKeys(const Outfit* a_outfit, std::vector<StyleRefKey>& a_outKeys) {
        a_outKeys.clear();
        if (!a_outfit) {
            return;
        }

        // 1. Armor slots
        a_outfit->ForEachStyle([&](std::uint32_t /*a_bit*/, const StyleRefKey& a_key) {
            if (!a_key.Empty()) {
                if (std::ranges::find(a_outKeys, a_key) == a_outKeys.end()) {
                    a_outKeys.push_back(a_key);
                }
            }
        });

        // 2. Weapon slots
        for (std::size_t c = 0; c < kWeaponClassCount; ++c) {
            const auto  wc    = static_cast<WeaponClass>(c);
            const auto& entry = a_outfit->WeaponEntryFor(wc);
            if (entry.kind == SlotEntry::Kind::kStyle && !entry.style.Empty()) {
                if (std::ranges::find(a_outKeys, entry.style) == a_outKeys.end()) {
                    a_outKeys.push_back(entry.style);
                }
            }
            for (const auto hand : { WeaponHand::Right, WeaponHand::Left }) {
                const auto& over = a_outfit->WeaponOverrideFor(wc, hand);
                if (over && over->kind == SlotEntry::Kind::kStyle && !over->style.Empty()) {
                    if (std::ranges::find(a_outKeys, over->style) == a_outKeys.end()) {
                        a_outKeys.push_back(over->style);
                    }
                }
            }
        }
    }

    void PhysicalEquip::SyncPlayer(const Outfit* a_outfit, bool a_forceWhileStaging) {
        const bool enabled = Settings::GetSingleton().physicalEquip;

        std::vector<StyleRefKey> targetKeys;
        if (enabled && a_outfit) {
            CollectTargetKeys(a_outfit, targetKeys);
        }

        const double now   = NowSeconds();
        const double delay = DelaySeconds();
        // Turning the feature OFF is itself a forced request: the removal must
        // not wait for a staging preview that may have asked for it.
        const bool force = !enabled || a_forceWhileStaging;

        std::scoped_lock l(g_equipLock);
        if (!enabled && targetKeys.empty() && g_state.applied.empty() && !g_state.armed) {
            return;  // nothing to remove, feature is off
        }
        if (PhysicalEquipPlan::Arm(g_state, std::move(targetKeys), now, delay, force)) {
            spdlog::debug("PhysicalEquip: armed {} item(s), first operation in {:.1f}s "
                          "(force={}).",
                          g_state.target.size(),
                          delay,
                          force);
        }
    }

    void PhysicalEquip::RunPending() {
        {
            std::scoped_lock l(g_equipLock);
            if (!PhysicalEquipPlan::Due(g_state, NowSeconds())) {
                return;  // nothing armed, or the delay has not elapsed yet
            }
        }

        auto* const player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->Get3D(false)) {
            DeferPending();
            return;
        }
        // ⚠ A SCENE OWNS THE BODY. SceneGuard::SetActive posts its own refresh,
        // and that refresh arms this drain with an EMPTY target because
        // EffectiveLocked answers null while a scene runs. Finishing here would
        // strip the player mid-scene; the call site is guarded too, and this is
        // the second line of defence.
        if (SceneGuard::Active()) {
            DeferPending();
            return;
        }
        if (ProfileApply::InFlight()) {
            DeferPending();
            return;
        }
        if (PlayerIsDown(player)) {
            DeferPending();
            return;
        }
        // RaceMenu does a full head rebuild on close and would fight us, the
        // same reason OverlayReconcile::Tick stands down for it.
        if (auto* const ui = RE::UI::GetSingleton();
            ui && ui->IsMenuOpen(RE::RaceSexMenu::MENU_NAME)) {
            DeferPending();
            return;
        }

        auto& session = OutfitSession::GetSingleton();
        if (session.IsSuspended()) {
            DeferPending();
            return;
        }
        // ⚠ PAUSED, NOT FINISHED. The editor builds its preview from the live
        // inventory; mutating it underneath fights the baseline. Reopening and
        // closing the panel resumes the drain where it stopped, and an
        // unchanged target coalesces in Arm, so nothing is redone.
        bool forceWhileStaging = false;
        {
            std::scoped_lock l(g_equipLock);
            forceWhileStaging = g_state.forceWhileStaging;
        }
        if (!forceWhileStaging && session.IsStaging()) {
            DeferPending();
            return;
        }

        // ---- the ensure list, computed once per arm -------------------------
        //
        // ⚠ IT NEEDS THE ENGINE, so it cannot live in the pure header, and it
        // must run once rather than per tick: it is a predicate over the whole
        // applied set. A re-target during the scan is detected below and the
        // next tick starts over.
        bool needEnsure = false;
        {
            std::scoped_lock l(g_equipLock);
            needEnsure = !g_state.ensureComputed;
        }
        if (needEnsure) {
            std::vector<StyleRefKey> applied;
            std::vector<StyleRefKey> target;
            {
                std::scoped_lock l(g_equipLock);
                applied = g_state.applied;
                target  = g_state.target;
            }
            std::vector<StyleRefKey> ensure;
            for (const auto& key : applied) {
                if (!PhysicalEquipPlan::Contains(target, key)) {
                    continue;
                }
                auto* const bound = StyleRef::ResolveAny(key);
                if (bound && !IsWorn(player, bound)) {
                    ensure.push_back(key);
                }
            }
            std::scoped_lock l(g_equipLock);
            if (!PhysicalEquipPlan::SameKeys(target, g_state.target)) {
                return;  // re-targeted while resolving; the next tick replans
            }
            g_state.ensure         = std::move(ensure);
            g_state.ensureComputed = true;
        }

        // ---- one operation ---------------------------------------------------
        std::optional<PhysicalEquipPlan::Op> op;
        {
            std::scoped_lock l(g_equipLock);
            op = PhysicalEquipPlan::NextOp(g_state);
            if (!op) {
                g_state.armed   = false;
                g_state.started = false;
            }
        }
        if (!op) {
            spdlog::info("PhysicalEquip: synchronized outfit ({} items active).",
                         AppliedCount());
            // Idempotent, and it only nudges CBPC when the class actually
            // changed. ⚠ NOT a RequestRefresh: that is another full rebuild,
            // which is the cost this whole path was built to avoid.
            CbpcArmorClass::AssertPlayer();
            return;
        }

        auto* const equipMgr = RE::ActorEquipManager::GetSingleton();
        if (!equipMgr) {
            DeferPending();
            return;
        }

        const auto result = ExecuteOp(player, equipMgr, *op);

        std::scoped_lock l(g_equipLock);
        switch (result) {
            case ExecResult::kDone:
                PhysicalEquipPlan::Commit(g_state, *op);
                g_state.started = true;
                if (!g_state.armed) {
                    spdlog::info("PhysicalEquip: synchronized outfit ({} items active).",
                                 g_state.applied.size());
                } else {
                    // ⚠ THE RHYTHM LIVES HERE, NOT IN THE TASK COUNT. The
                    // heartbeat posts unconditionally, so a hitched main thread
                    // drains several PollFastState tasks in one pass; each of
                    // them sees now < dueAt and returns, which is what keeps
                    // one pass to one operation.
                    g_state.dueAt = NowSeconds() + kOpSpacingSeconds;
                }
                break;

            case ExecResult::kSkip:
                PhysicalEquipPlan::Skip(g_state, *op);
                g_state.started = true;
                if (!g_state.armed) {
                    spdlog::info("PhysicalEquip: synchronized outfit ({} items active).",
                                 g_state.applied.size());
                } else {
                    g_state.dueAt = NowSeconds() + kOpSpacingSeconds;
                }
                break;

            case ExecResult::kDefer:
                PhysicalEquipPlan::Defer(g_state, NowSeconds(), kPausedRetrySeconds);
                break;
        }
    }

    void PhysicalEquip::ClearAll(bool a_removeFromInventory) {
        if (!a_removeFromInventory) {
            // Forgetting the ledger touches no engine state, so it stays
            // immediate. The items stay where they are and become ordinary
            // inventory.
            std::scoped_lock l(g_equipLock);
            PhysicalEquipPlan::Cancel(g_state);
            g_state.applied.clear();
            return;
        }

        // ⚠ DEFERRED TOO, WITH NO DELAY, AND FORCED. Unchecking the setting or
        // picking the "no equipment" tab used to remove N items in one frame -
        // the same freeze, one menu over. Forced because the tab can be used
        // from inside the staging preview.
        std::scoped_lock l(g_equipLock);
        if (PhysicalEquipPlan::Arm(g_state, {}, NowSeconds(), 0.0, true)) {
            spdlog::debug("PhysicalEquip: clearing {} item(s) from the next heartbeat.",
                          g_state.applied.size());
        }
    }

    std::size_t PhysicalEquip::AppliedCount() {
        std::scoped_lock l(g_equipLock);
        return g_state.applied.size();
    }

    bool PhysicalEquip::Settled() {
        // ⚠ NOT A LOCK-FREE MIRROR, ON PURPOSE. `armed` is written from six
        // places (Arm, Commit, Skip, Reset, Cancel, and the no-op branch in
        // RunPending), and a mirror kept beside them is a bool that will one
        // day be missed - the failure being a transmog that never comes back
        // or never stands down, i.e. exactly the two bugs this file exists to
        // prevent. The lock is uncontended here: nothing that holds it ever
        // rebuilds a biped (ExecuteOp runs outside it, deliberately).
        std::scoped_lock l(g_equipLock);
        return !g_state.armed;
    }

    void PhysicalEquip::OnRevert() {
        // ⚠ CANCELS THE DRAIN AS WELL AS THE LEDGER. A queue armed against the
        // save being unloaded must not run against the next one.
        std::scoped_lock l(g_equipLock);
        PhysicalEquipPlan::Reset(g_state, {});
    }

    std::vector<std::byte> PhysicalEquip::Encode() {
        // ⚠ APPLIED, NOT TARGET. A save taken mid-drain must record what is
        // actually in the container; reporting the target would let the next
        // load believe pieces were applied that never were, and its first sync
        // would early-out because applied == target.
        std::vector<StyleRefKey> applied;
        {
            std::scoped_lock l(g_equipLock);
            applied = g_state.applied;
        }

        std::vector<std::byte> out;
        const auto count = static_cast<std::uint32_t>(applied.size());

        auto appendBytes = [&](const void* data, std::size_t len) {
            const auto* ptr = static_cast<const std::byte*>(data);
            out.insert(out.end(), ptr, ptr + len);
        };

        appendBytes(&count, sizeof(count));
        for (const auto& key : applied) {
            appendBytes(&key.localFormID, sizeof(key.localFormID));
            const auto nameLen = static_cast<std::uint16_t>(key.modName.size());
            appendBytes(&nameLen, sizeof(nameLen));
            if (nameLen > 0) {
                appendBytes(key.modName.data(), nameLen);
            }
        }
        return out;
    }

    bool PhysicalEquip::Decode(std::span<const std::byte> a_bytes) {
        if (a_bytes.size() < sizeof(std::uint32_t)) {
            return false;
        }

        std::size_t offset = 0;
        auto readBytes = [&](void* dst, std::size_t len) -> bool {
            if (offset + len > a_bytes.size()) {
                return false;
            }
            std::memcpy(dst, a_bytes.data() + offset, len);
            offset += len;
            return true;
        };

        std::uint32_t count = 0;
        if (!readBytes(&count, sizeof(count))) {
            return false;
        }

        std::vector<StyleRefKey> decoded;
        decoded.reserve(count);

        for (std::uint32_t i = 0; i < count; ++i) {
            StyleRefKey key;
            if (!readBytes(&key.localFormID, sizeof(key.localFormID))) {
                return false;
            }
            std::uint16_t nameLen = 0;
            if (!readBytes(&nameLen, sizeof(nameLen))) {
                return false;
            }
            if (nameLen > 0) {
                if (offset + nameLen > a_bytes.size()) {
                    return false;
                }
                key.modName.assign(reinterpret_cast<const char*>(a_bytes.data() + offset), nameLen);
                offset += nameLen;
            }
            decoded.push_back(std::move(key));
        }

        std::scoped_lock l(g_equipLock);
        PhysicalEquipPlan::Reset(g_state, std::move(decoded));
        spdlog::info("PhysicalEquip: decoded {} persisted items from save.",
                     g_state.applied.size());
        return true;
    }

}  // namespace OS
