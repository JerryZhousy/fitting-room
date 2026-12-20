#include "PhysicalEquipPlan.h"

#include <cstdio>

// The physical-equipment swap, minus the engine.
//
// ⚠ WHY THIS SUITE EXISTS AT ALL. The swap used to happen inline on the frame
// that closed the editor - N forced biped rebuilds, and a one-second freeze -
// and the fix turned it into an armed state machine drained one item per
// heartbeat slice. The state machine is where the bugs live now: a coalescing
// rule that forgets to clear the ensure list re-equips a piece the player just
// took off, and a pacing rule that restarts its clock on every hover never lets
// the outfit land. Neither shows up in a screenshot and neither crashes, so the
// rules are pinned here.

static int g_failures = 0;
#define CHECK(expr)                                                     \
    do {                                                                \
        if (!(expr)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); \
            ++g_failures;                                               \
        }                                                               \
    } while (0)

int main() {
    using OS::StyleRefKey;
    using namespace OS::PhysicalEquipPlan;

    const StyleRefKey kA{ "Skyrim.esm", 0x0000000A };
    const StyleRefKey kB{ "Skyrim.esm", 0x0000000B };
    const StyleRefKey kC{ "Skyrim.esm", 0x0000000C };
    const StyleRefKey kD{ "DLC.esm", 0x0000000D };

    const Op kRemoveA{ OpKind::kRemove, kA };
    const Op kAddC{ OpKind::kAdd, kC };
    const Op kEnsureB{ OpKind::kEnsure, kB };

    // ---- 1. nothing to do -----------------------------------------------
    {
        const State empty{};
        CHECK(Plan(empty).empty());
        CHECK(Complete(empty));
        CHECK(!NextOp(empty).has_value());
    }

    // ---- 2. removes first, then adds, then ensures -----------------------
    // The order is not cosmetic: a replacement piece and the one it displaces
    // can share a biped slot, and equipping the new one first makes the engine
    // refuse or silently swap back.
    {
        State s;
        s.applied = { kA, kB };
        s.target  = { kB, kC };
        s.ensure  = { kB };

        const auto ops = Plan(s);
        CHECK(ops.size() == 3u);
        if (ops.size() == 3u) {
            CHECK(ops[0] == kRemoveA);
            CHECK(ops[1] == kAddC);
            CHECK(ops[2] == kEnsureB);
        }
        CHECK(!Complete(s));
    }

    // ---- 3. an ensure is never invented for something we do not have -----
    // ensure is meant to be applied ∩ target. A stale entry naming a piece that
    // is in the target but not in applied must NOT become a second, gentler way
    // to equip it - that would skip AddObjectToContainer and equip a form the
    // player does not own.
    {
        State s;
        s.applied = { kA };
        s.target  = { kA, kB };
        s.ensure  = { kB };  // stale: kB is not applied

        const auto ops = Plan(s);
        CHECK(ops.size() == 1u);
        if (!ops.empty()) {
            CHECK(ops[0] == (Op{ OpKind::kAdd, kB }));
        }
    }

    // ---- 4. a reordered outfit is not a change ---------------------------
    // The old code compared the two vectors with operator==, so an outfit whose
    // slots were merely visited in a different order armed a full re-sync.
    {
        CHECK(SameKeys({ kA, kB }, { kB, kA }));
        CHECK(!SameKeys({ kA, kB }, { kA }));
        CHECK(SameKeys({}, {}));

        State s;
        s.applied = { kA, kB };
        s.target  = { kB, kA };
        CHECK(!Arm(s, { kB, kA }, 0.0, 1.2, false));
        CHECK(!s.armed);
        CHECK(Plan(s).empty());
    }

    // ---- 5. duplicates in a target are collapsed -------------------------
    {
        State s;
        CHECK(Arm(s, { kA, kA, kB }, 0.0, 1.2, false));
        CHECK(s.target.size() == 2u);
        const auto ops = Plan(s);
        CHECK(ops.size() == 2u);
    }

    // ---- 6. arming coalesces, and only an unstarted drain restarts -------
    {
        State s;
        CHECK(Arm(s, { kA }, 0.0, 1.2, false));
        CHECK(s.armed);
        CHECK(s.dueAt == 1.2);
        CHECK(!s.started);

        // Same target again: the in-flight drain already covers it.
        CHECK(!Arm(s, { kA }, 0.5, 1.2, false));
        CHECK(s.dueAt == 1.2);

        // A different target before anything ran: settle after the LATEST
        // change, not the first.
        CHECK(Arm(s, { kB }, 0.5, 1.2, false));
        CHECK(s.dueAt == 1.7);

        // A different target after the drain started: keep the cadence, or a
        // player dragging a slider would push the swap out forever.
        s.started = true;
        CHECK(Arm(s, { kC }, 2.0, 1.2, false));
        CHECK(s.dueAt == 1.7);
        CHECK(s.target.size() == 1u);
    }

    // ---- 7. deferring keeps everything -----------------------------------
    {
        State s;
        CHECK(Arm(s, { kA }, 0.0, 1.2, false));
        CHECK(Due(s, 1.2));
        CHECK(!Due(s, 1.19));

        Defer(s, 1.0, 2.0);
        CHECK(s.armed);
        CHECK(s.dueAt == 3.0);
        CHECK(s.target.size() == 1u);
        CHECK(!Due(s, 2.9));

        // Nothing armed: a defer is not a way to arm.
        State idle;
        Defer(idle, 0.0, 2.0);
        CHECK(!idle.armed);
    }

    // ---- 8. cancel keeps the ledger, reset replaces it -------------------
    {
        State s;
        s.applied = { kA };
        CHECK(Arm(s, { kB }, 0.0, 1.2, false));

        Cancel(s);
        CHECK(!s.armed);
        CHECK(!s.started);
        CHECK(s.target.empty());
        CHECK(s.ensure.empty());
        CHECK(s.applied.size() == 1u);  // still ours; we just stopped aiming

        CHECK(Arm(s, { kB }, 0.0, 1.2, false));
        Reset(s, { kC });
        CHECK(!s.armed);
        CHECK(s.target.empty());
        CHECK(s.ensure.empty());
        CHECK(s.applied.size() == 1u);
        CHECK(s.applied[0] == kC);
        // ⚠ CANCELLED, NOT CONVERGED. Reset hands over a ledger from a
        // different save; the old drain must be dead even though the new
        // ledger plainly does not match any target.
        CHECK(!Due(s, 1000.0));
    }

    // ---- 9. one operation at a time, and it converges --------------------
    {
        State s;
        s.applied = { kA, kB };
        CHECK(Arm(s, { kB, kC }, 0.0, 1.2, false));  // applied != target
        // What RunPending's engine pass would have produced for this arm: kB
        // is wanted and held, but is not actually on the body.
        s.ensure = { kB };

        std::vector<Op> walked;
        for (int guard = 0; guard < 16; ++guard) {
            const auto op = NextOp(s);
            if (!op) {
                break;
            }
            walked.push_back(*op);
            Commit(s, *op);
        }
        CHECK(walked.size() == 3u);
        if (walked.size() == 3u) {
            CHECK(walked[0] == kRemoveA);
            CHECK(walked[1] == kAddC);
            CHECK(walked[2] == kEnsureB);
        }
        CHECK(Complete(s));
        CHECK(!s.armed);
        CHECK(!NextOp(s).has_value());
        // The ledger ends up describing the target exactly.
        CHECK(SameKeys(s.applied, s.target));
    }

    // ---- 10. committing twice is harmless --------------------------------
    {
        State s;
        s.applied = { kA, kB };
        s.target  = { kB };
        s.ensure  = { kB };

        Commit(s, kRemoveA);
        CHECK(s.applied.size() == 1u);
        Commit(s, kRemoveA);  // the key is already gone
        CHECK(s.applied.size() == 1u);

        Commit(s, kEnsureB);
        Commit(s, kEnsureB);
        CHECK(s.ensure.empty());
        CHECK(s.applied.size() == 1u);

        Commit(s, kAddC);
        Commit(s, kAddC);  // must not duplicate the ledger entry
        CHECK(s.applied.size() == 2u);
    }

    // ---- 11. a failure drops the key instead of wedging the drain --------
    // A removed plugin cannot be resolved at all. Retrying would warn once per
    // heartbeat forever; the key is dropped so the rest of the outfit lands.
    {
        State s;
        s.applied = { kA, kB };
        s.target  = { kB, kC };
        s.ensure  = { kB };

        Skip(s, kRemoveA);
        CHECK(s.applied.size() == 1u);
        CHECK(!Complete(s));

        Skip(s, kAddC);
        CHECK(s.target.size() == 1u);

        Skip(s, kEnsureB);
        CHECK(Complete(s));
        CHECK(!s.armed);
    }

    // ---- 12. re-targeting mid-drain does not redo finished work ----------
    {
        State s;
        s.applied = { kA };
        CHECK(Arm(s, { kA, kB, kC }, 0.0, 1.2, false));

        // kB lands...
        Commit(s, Op{ OpKind::kAdd, kB });
        CHECK(s.applied.size() == 2u);

        // ...and the player then picks a different outfit.
        CHECK(Arm(s, { kA, kC }, 5.0, 1.2, false));
        CHECK(s.target.size() == 2u);

        const auto ops = Plan(s);
        CHECK(ops.size() == 2u);
        if (ops.size() == 2u) {
            CHECK(ops[0] == (Op{ OpKind::kRemove, kB }));
            CHECK(ops[1] == kAddC);  // exactly once
        }
    }

    // ---- 13. an explicit clear, including the empty-handed one -----------
    {
        State s;
        s.applied = { kA };
        CHECK(Arm(s, {}, 10.0, 0.0, true));
        CHECK(s.armed);
        CHECK(s.forceWhileStaging);
        CHECK(s.dueAt == 10.0);  // no delay: an explicit clear starts now

        const auto ops = Plan(s);
        CHECK(ops.size() == 1u);
        if (!ops.empty()) {
            CHECK(ops[0] == kRemoveA);
        }

        Commit(s, kRemoveA);
        CHECK(Complete(s));
        // Nothing left to clear, so a second request is free rather than an
        // armed drain that would burn a tick proving it.
        CHECK(!Arm(s, {}, 20.0, 0.0, true));
    }

    // ---- 14. a forced request does not resurrect a converged outfit ------
    // force exists to get past the staging pause, not to rebuild a body that
    // already matches.
    {
        State s;
        s.applied = { kA, kB };
        CHECK(!Arm(s, { kA, kB }, 0.0, 1.2, true));
        CHECK(!s.armed);
        CHECK(!s.forceWhileStaging);
    }

    // ---- 15. keys are compared by mod, not just by local form id ---------
    {
        CHECK(!SameKeys({ kA }, { kD }));
        State s;
        s.applied = { kA };
        CHECK(Arm(s, { kD }, 0.0, 1.2, false));
        const auto ops = Plan(s);
        CHECK(ops.size() == 2u);
    }

    if (g_failures == 0) {
        std::printf("PhysicalEquipPlanTests: all checks passed\n");
        return 0;
    }
    std::printf("PhysicalEquipPlanTests: %d failure(s)\n", g_failures);
    return 1;
}
