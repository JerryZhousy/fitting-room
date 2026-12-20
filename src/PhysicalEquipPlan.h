#pragma once

#include "Outfit.h"  // StyleRefKey

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

// The physical-equipment sync's PURE half: what still has to be removed, added
// or re-equipped to turn `applied` into `target`, and the arming/pacing rules
// that spread that work over time.
//
// ⚠⚠ WHY THIS EXISTS AT ALL. Physical equipment replaced the appearance-only
// override with real items, and the first cut did the whole sweep inside one
// SKSE task: N unequips, N adds, then a second full pass re-equipping every
// target key, each call with applyNow=true so each one forced its own biped
// rebuild. Closing the editor froze the game for about a second.
//
// The fix is not "post the work to a later task", because that does not defer
// anything: OutfitSession.cpp:964-976 and FaceWait.h:7-20 both record, measured,
// that a task added from inside a running drain runs microseconds later in the
// SAME drain. So the work is armed here and drained one item per heartbeat
// slice, and this header is the state machine that decides what that one item
// is. Everything that touches the engine stays in PhysicalEquip.cpp, which is
// what lets this file compile into a test that links no game code.
namespace OS::PhysicalEquipPlan {

    enum class OpKind : std::uint8_t {
        kRemove,  // applied \ target - unequip and take it out of the container
        kAdd,     // target \ applied - put it in the container and equip it
        kEnsure,  // applied ∩ target but not actually worn - re-equip only
    };

    struct Op {
        OpKind      kind{ OpKind::kRemove };
        StyleRefKey key;

        friend bool operator==(const Op&, const Op&) = default;
    };

    struct State {
        // What this system believes is physically in the container and on the
        // body. ⚠ UPDATED BY Commit, NEVER BY Arm - so a save taken mid-drain
        // records the container's real contents, not what we were aiming for.
        std::vector<StyleRefKey> applied;
        // What the active outfit wants. Replaced by every Arm that disagrees.
        std::vector<StyleRefKey> target;
        // applied ∩ target entries that were not actually worn when this arm
        // began. Computed once per arm on the game thread (it needs the engine),
        // because asking per tick would be the same predicate N times over.
        std::vector<StyleRefKey> ensure;

        bool armed{ false };
        // ⚠ SET BY THE FIRST COMPLETED OP. An arm that has not started settles
        // after the LATEST change; an arm already in flight keeps its cadence,
        // because restarting the delay on every hover would starve the queue.
        bool started{ false };
        bool ensureComputed{ false };
        // An explicit user action (unchecking the setting, the "no equipment"
        // tab) must land even while the editor is staging. Everything else
        // stands down while staging, because the preview is built from the
        // live inventory and mutating it underneath fights the baseline.
        bool forceWhileStaging{ false };
        double dueAt{ 0.0 };
    };

    inline void Erase(std::vector<StyleRefKey>& a_keys, const StyleRefKey& a_key) {
        std::erase(a_keys, a_key);
    }

    [[nodiscard]] inline bool Contains(const std::vector<StyleRefKey>& a_keys,
                                       const StyleRefKey&                a_key) {
        return std::ranges::find(a_keys, a_key) != a_keys.end();
    }

    // ⚠ AS A SET, NOT AS A SEQUENCE. The old code compared the two vectors with
    // operator==, so an outfit whose slots were merely visited in a different
    // order looked like a change and armed a full re-sync nobody asked for.
    [[nodiscard]] inline bool SameKeys(const std::vector<StyleRefKey>& a_left,
                                       const std::vector<StyleRefKey>& a_right) {
        if (a_left.size() != a_right.size()) {
            return false;
        }
        for (const auto& key : a_left) {
            if (!Contains(a_right, key)) {
                return false;
            }
        }
        return true;
    }

    // First occurrence wins; order is otherwise preserved so the diff is stable
    // between ticks (an unstable order would make Plan emit a different first
    // op each tick for the same state).
    inline void Dedupe(std::vector<StyleRefKey>& a_keys) {
        std::vector<StyleRefKey> out;
        out.reserve(a_keys.size());
        for (const auto& key : a_keys) {
            if (!Contains(out, key)) {
                out.push_back(key);
            }
        }
        a_keys = std::move(out);
    }

    // ⚠ REMOVES FIRST, THEN ADDS, THEN ENSURES. A two-slot garment and the
    // piece that replaces it can share a biped slot, and equipping the new one
    // before the old one is off makes the engine refuse or silently swap back.
    // The ensure pass runs last so it judges a settled body.
    [[nodiscard]] inline std::vector<Op> Plan(const State& a_state) {
        std::vector<Op> ops;
        ops.reserve(a_state.applied.size() + a_state.target.size() +
                    a_state.ensure.size());

        for (const auto& key : a_state.applied) {
            if (!Contains(a_state.target, key)) {
                ops.push_back(Op{ OpKind::kRemove, key });
            }
        }
        for (const auto& key : a_state.target) {
            if (!Contains(a_state.applied, key)) {
                ops.push_back(Op{ OpKind::kAdd, key });
            }
        }
        for (const auto& key : a_state.ensure) {
            // A key that is no longer wanted, or that we no longer believe we
            // applied, is not this pass's business - the two loops above own it.
            if (!Contains(a_state.target, key) || !Contains(a_state.applied, key)) {
                continue;
            }
            const Op candidate{ OpKind::kEnsure, key };
            if (std::ranges::find(ops, candidate) == ops.end()) {
                ops.push_back(candidate);
            }
        }
        return ops;
    }

    [[nodiscard]] inline bool Complete(const State& a_state) {
        return Plan(a_state).empty();
    }

    [[nodiscard]] inline std::optional<Op> NextOp(const State& a_state) {
        auto ops = Plan(a_state);
        if (ops.empty()) {
            return std::nullopt;
        }
        return ops.front();
    }

    // Arms a sync, or folds the call into the one already in flight.
    //
    // Returns true only when the target (or the force flag) actually changed,
    // so a caller can log the rising edge instead of every hover.
    inline bool Arm(State&                   a_state,
                    std::vector<StyleRefKey> a_target,
                    double                   a_now,
                    double                   a_delaySeconds,
                    bool                     a_forceWhileStaging) {
        Dedupe(a_target);

        if (!a_state.armed) {
            // ⚠ CONVERGED IS FREE, FORCED OR NOT. `force` exists to get past
            // the staging pause in RunPending; it is not a request to rebuild a
            // body that already matches. Arming here would make every close
            // that changed nothing spend a tick proving it.
            if (SameKeys(a_state.applied, a_target)) {
                return false;
            }
            a_state.target            = std::move(a_target);
            a_state.ensure.clear();
            a_state.ensureComputed    = false;
            a_state.forceWhileStaging = a_forceWhileStaging;
            a_state.armed             = true;
            a_state.started           = false;
            a_state.dueAt             = a_now + a_delaySeconds;
            return true;
        }

        if (!SameKeys(a_state.target, a_target)) {
            a_state.target = std::move(a_target);
            // The ensure list was derived from the old target; a stale entry
            // would make the drain re-equip a piece the player just removed.
            a_state.ensure.clear();
            a_state.ensureComputed    = false;
            a_state.forceWhileStaging = a_forceWhileStaging;
            // ⚠ ONLY AN UNSTARTED DRAIN RESTARTS ITS CLOCK. A player dragging a
            // slider fires this on every frame; pushing dueAt out each time
            // would mean the outfit never lands until they let go.
            if (!a_state.started) {
                a_state.dueAt = a_now + a_delaySeconds;
            }
            return true;
        }

        if (a_state.forceWhileStaging != a_forceWhileStaging) {
            a_state.forceWhileStaging = a_forceWhileStaging;
            return true;
        }

        return false;  // coalesced: the in-flight drain already reads this target
    }

    // Pushes the next operation out without losing anything. Used by every
    // guard in RunPending, and it is the reason a paused drain resumes instead
    // of being consumed by a tick that could not run.
    inline void Defer(State& a_state, double a_now, double a_delaySeconds) {
        if (!a_state.armed) {
            return;
        }
        a_state.dueAt = a_now + a_delaySeconds;
    }

    [[nodiscard]] inline bool Due(const State& a_state, double a_now) {
        return a_state.armed && a_now >= a_state.dueAt;
    }

    // One operation succeeded. `applied` moves with it, so the persisted record
    // and the container never disagree.
    inline void Commit(State& a_state, const Op& a_op) {
        switch (a_op.kind) {
            case OpKind::kRemove:
                Erase(a_state.applied, a_op.key);
                Erase(a_state.ensure, a_op.key);
                break;
            case OpKind::kAdd:
                if (!Contains(a_state.applied, a_op.key)) {
                    a_state.applied.push_back(a_op.key);
                }
                break;
            case OpKind::kEnsure:
                Erase(a_state.ensure, a_op.key);
                break;
        }

        if (Complete(a_state)) {
            a_state.armed   = false;
            a_state.started = false;
        }
    }

    // One operation could not run - a removed plugin, or a piece that is no
    // longer in the container. The key is dropped so the drain converges
    // instead of retrying the same failure every hundred milliseconds.
    inline void Skip(State& a_state, const Op& a_op) {
        switch (a_op.kind) {
            case OpKind::kRemove:
                Erase(a_state.applied, a_op.key);
                Erase(a_state.ensure, a_op.key);
                break;
            case OpKind::kAdd:
                // Give up on it for this sync. A later Arm with the same target
                // will try again, which is the retry a player expects from
                // closing and reopening the editor.
                Erase(a_state.target, a_op.key);
                break;
            case OpKind::kEnsure:
                Erase(a_state.ensure, a_op.key);
                Erase(a_state.target, a_op.key);
                Erase(a_state.applied, a_op.key);
                break;
        }

        if (Complete(a_state)) {
            a_state.armed   = false;
            a_state.started = false;
        }
    }

    // Stop the drain but keep the ledger: used when tracking is dropped without
    // touching the inventory.
    inline void Cancel(State& a_state) {
        a_state.target.clear();
        a_state.ensure.clear();
        a_state.armed             = false;
        a_state.started           = false;
        a_state.ensureComputed    = false;
        a_state.forceWhileStaging = false;
        a_state.dueAt             = 0.0;
    }

    // ⚠ CANCELS FIRST, THEN REPLACES. Both callers (a co-save decode and a
    // revert) hand over a ledger that describes a DIFFERENT save, so any drain
    // armed against the old one has to be dead before the new ledger lands -
    // otherwise the next tick removes items the new save owns.
    inline void Reset(State& a_state, std::vector<StyleRefKey> a_applied) {
        a_state = State{};
        a_state.applied = std::move(a_applied);
        Dedupe(a_state.applied);
    }

}  // namespace OS::PhysicalEquipPlan
