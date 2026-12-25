import Std.Tactic.BVDecide
/-!
# Reclaim-on-free: a span is never attached and pending at once

A thread that frees into a span it used to own may re-attach it
(`GlobalHeap::reclaimForFree`), while other threads' lock-free frees may push
the same span on the pending list (`tryPushPendingPartial`).  If both happened,
the next drain would put a span that is in use on a list, for another thread
to attach.

* **Flag word** (`src/mini_heap.h`): the two compare-and-swap updates, on the
  real 32-bit layout, exclude each other in either order and leave every other
  field alone.  `_current`'s sign encoding identifies the last owner exactly
  when thread IDs are positive.
* **Protocol**: one span, any number of threads, any interleaving, any number
  of steps.  `reachable_safe` proves that an attached span is never pending or
  on a list, that a pending span is on no list, and that no list insertion
  ever finds the span already in use.  `check_then_add_unsafe` shows that
  this fails if `postFreeLocked` only *checks* for the pending bit before it
  lists the span, as it did before.

The protocol assumes sequential consistency, and that the class lock excludes.
Meshing and object contents are not modelled here; see
`theory/tla/SpanReclaim.tla`, which covers them for small configurations.
-/

namespace MeshTheory.Reclaim

/-! ### The flag word -/

abbrev Word := BitVec 32

def freelistMask : Word := 0x3#32 <<< 6
def pendingBit : Word := 1#32 <<< 27
/-- `list::Full` and `list::Attached`, in place. -/
def fullVal : Word := 0#32 <<< 6
def attachedVal : Word := 3#32 <<< 6

def isFull (w : Word) : Bool := w &&& freelistMask == fullVal
def isAttached (w : Word) : Bool := w &&& freelistMask == attachedVal
def isPending (w : Word) : Bool := w &&& pendingBit != 0#32

/-- `Flags::tryClaimFromFull`: the new word, or `none` if it returns false. -/
def claim (w : Word) : Option Word :=
  if w &&& freelistMask != fullVal || w &&& pendingBit != 0#32 then none
  else some ((w &&& ~~~freelistMask) ||| attachedVal)

/-- `Flags::trySetPendingFromFull`. -/
def setPending (w : Word) : Option Word :=
  if w &&& freelistMask != fullVal then none
  else if w &&& pendingBit != 0#32 then none
  else some (w ||| pendingBit)

theorem claim_result (w w' : Word) (h : claim w = some w') :
    isAttached w' = true ∧ isPending w' = false := by
  simp only [claim] at h
  split at h
  · contradiction
  · injection h with h
    subst h
    simp only [isAttached, isPending, freelistMask, pendingBit, fullVal, attachedVal] at *
    bv_decide

/-- A claim changes only the list ID: size class, offset, count and the other
flags are untouched. -/
theorem claim_frame (w w' : Word) (h : claim w = some w') :
    w' &&& ~~~freelistMask = w &&& ~~~freelistMask := by
  simp only [claim] at h
  split at h
  · contradiction
  · injection h with h
    subst h
    simp only [freelistMask, pendingBit, fullVal, attachedVal] at *
    bv_decide

/-- After a claim, a lock-free free cannot make the span pending. -/
theorem no_pending_after_claim (w w' : Word) (h : claim w = some w') : setPending w' = none := by
  have := claim_result w w' h
  have hc : (w' &&& freelistMask != fullVal) = true := by
    simp only [isAttached, isPending, freelistMask, pendingBit, fullVal, attachedVal] at *
    bv_decide
  simp only [setPending, hc, ite_true]

/-- Once the span is pending, it cannot be claimed. -/
theorem no_claim_after_pending (w w' : Word) (h : setPending w = some w') : claim w' = none := by
  simp only [setPending] at h
  split at h
  · contradiction
  · split at h
    · contradiction
    · injection h with h
      subst h
      have hc : ((w ||| pendingBit) &&& freelistMask != fullVal ||
          (w ||| pendingBit) &&& pendingBit != 0#32) = true := by
        simp only [freelistMask, pendingBit, fullVal] at *
        bv_decide
      simp only [claim, hc, ite_true]

/-! ### The owner field -/

/-- `unsetAttached`: negate the owner, unless already detached. -/
def detach (c : Int) : Int := if c > 0 then -c else c

/-- The free path's test, `current() == -me`, holds exactly for the last owner. -/
theorem detach_owner (owner me : Int) (ho : owner > 0) : detach owner = -me ↔ me = owner := by
  simp only [detach, ho, ite_true]; omega

theorem detach_not_attached (c : Int) : ¬ detach c > 0 := by
  simp only [detach]; split <;> omega

/-- With an ID that is not positive, a span its thread has just attached looks
detached, so it could be meshed or listed while in use.  This is why macOS's
`gettid` must clear the top bit when it truncates a 64-bit ID. -/
theorem nonpositive_id_unsafe (me : Int) (h : ¬ me > 0) : ¬ (me > 0) ∧ detach me = me := by
  simp only [detach, h, ite_false]; exact ⟨not_false, trivial⟩

/-! ### The protocol, for one span -/

inductive St | attached | partlyFull | full | empty
  deriving DecidableEq

/-- What the thread that holds the class lock is doing to this span. -/
inductive Crit
  | unlocked                      -- lock free, or its holder is elsewhere
  | idle                          -- lock held
  | draining                      -- took the span off the pending list
  | drained                       -- ... and updated its list; the bit is still set
  | detached                      -- releaseMiniheapLocked: owner cleared, not yet listed
  | checked                       -- postFreeLocked: saw a Full span that is not pending
  | claimed                       -- ... and claimed it, to put it on a list
  | attaching (t : Nat)           -- reclaimed Full: claimed, owner not yet stored
  | relisting (t : Nat)           -- owner stored, still on a list
  deriving DecidableEq

structure S where
  st : St                         -- freelistId
  pending : Bool                  -- the pending flag
  queued : Bool                   -- on the lock-free pending list
  pushers : Nat                   -- threads between setting the flag and pushing
  listed : Bool                   -- linked on the partial or empty list
  owner : Option Nat              -- the thread it is attached to
  crit : Crit
  bad : Bool                      -- a list insertion found the span in use
  deriving DecidableEq

/-- `list.add`: records whether the span was linked, queued or attached. -/
def link (s : S) (to : St) : S :=
  { s with st := to, listed := true, crit := .idle,
           bad := s.bad || s.listed || s.queued || decide (s.owner ≠ none) }

/-- `fixed`: `postFreeLocked` claims a Full span before listing it. -/
inductive Step (fixed : Bool) : S → S → Prop
  -- lock-free, by any thread at any time
  | setPending (s) : s.st = .full → s.pending = false →
      Step fixed s { s with pending := true, pushers := s.pushers + 1 }
  | push (s) : s.pushers > 0 →
      Step fixed s { s with queued := true, pushers := s.pushers - 1 }
  -- the class lock
  | lock (s) : s.crit = .unlocked → Step fixed s { s with crit := .idle }
  | unlock (s) : s.crit = .idle → Step fixed s { s with crit := .unlocked }
  -- drainPendingPartialLocked: list the span, or leave it Full; then clear the bit
  | drainTake (s) : s.crit = .idle → s.queued = true →
      Step fixed s { s with queued := false, crit := .draining }
  | drainList (s) (to) : s.crit = .draining → to = .partlyFull ∨ to = .empty →
      Step fixed s { link s to with crit := .drained }
  | drainSkip (s) : s.crit = .draining → Step fixed s { s with crit := .drained }
  | drainClear (s) : s.crit = .drained → Step fixed s { s with pending := false, crit := .idle }
  -- the owner releases the span; postFreeLocked then lists it, or marks it Full
  | release (s) (t) : s.crit = .idle → s.owner = some t →
      Step fixed s { s with owner := none, crit := .detached }
  | releaseList (s) (to) : s.crit = .detached → to = .partlyFull ∨ to = .empty →
      Step fixed s (link s to)
  | releaseFull (s) : s.crit = .detached → Step fixed s { s with st := .full, crit := .idle }
  -- postFreeLocked on a detached span: between lists, or off one
  | relist (s) (to) : s.crit = .idle → s.listed = true → to = .partlyFull ∨ to = .empty →
      Step fixed s { s with st := to }
  | unlist (s) : s.crit = .idle → s.listed = true →
      Step fixed s { s with st := .full, listed := false }
  -- ... or on to one from Full: check, then (if fixed) claim, then list
  | check (s) : s.crit = .idle → s.st = .full → s.owner = none → s.pending = false →
      Step fixed s { s with crit := .checked }
  | claimOk (s) : fixed = true → s.crit = .checked → s.st = .full → s.pending = false →
      Step fixed s { s with st := .attached, crit := .claimed }
  | claimFail (s) : fixed = true → s.crit = .checked → ¬ (s.st = .full ∧ s.pending = false) →
      Step fixed s { s with crit := .idle }
  | listClaimed (s) (to) : s.crit = .claimed → to = .partlyFull ∨ to = .empty → Step fixed s (link s to)
  | listUnclaimed (s) (to) : fixed = false → s.crit = .checked → to = .partlyFull ∨ to = .empty →
      Step fixed s (link s to)
  -- a thread attaches a listed span: a refill, or a reclaim
  | attachListed (s) (t) : s.crit = .idle → s.listed = true →
      Step fixed s { s with owner := some t, crit := .relisting t }
  | attachUnlink (s) (t) : s.crit = .relisting t →
      Step fixed s { s with st := .attached, listed := false, crit := .idle }
  -- reclaimForFree on a Full span: tryClaimFromFull, then setAttached
  | reclaimClaim (s) (t) : s.crit = .idle → s.owner = none → s.st = .full → s.pending = false →
      Step fixed s { s with st := .attached, crit := .attaching t }
  | reclaimOwn (s) (t) : s.crit = .attaching t →
      Step fixed s { s with owner := some t, crit := .idle }

/-- A new span, attached to the thread that allocated it. -/
def init (t : Nat) : S :=
  { st := .attached, pending := false, queued := false, pushers := 0, listed := false,
    owner := some t, crit := .unlocked, bad := false }

inductive Reachable (fixed : Bool) : S → Prop
  | init (t) : Reachable fixed (init t)
  | step {s s'} : Reachable fixed s → Step fixed s s' → Reachable fixed s'

/-- Critical sections in which nobody owns the span and it is on no list. -/
def Crit.unowned : Crit → Bool
  | .draining | .detached | .checked | .claimed | .attaching _ => true
  | _ => false

/-- The inductive invariant. -/
structure Inv (s : S) : Prop where
  noBad : s.bad = false
  -- the flag is set by one thread, which then pushes once
  tokens : s.pushers + s.queued.toNat ≤ 1
  tokenPending : s.pushers + s.queued.toNat = 1 → s.pending = true
  -- pending means Full, except just before a drain clears the bit
  pendingFull : s.pending = true → s.crit ≠ .drained → s.st = .full
  pendingToken : s.pending = true → s.crit ≠ .draining → s.crit ≠ .drained →
    s.pushers + s.queued.toNat = 1
  drainPending : s.crit = .draining ∨ s.crit = .drained →
    s.pending = true ∧ s.pushers + s.queued.toNat = 0
  -- the list ID matches the list
  fullUnlisted : s.st = .full → s.listed = false ∧ s.owner = none
  listedState : s.listed = true → s.st = .partlyFull ∨ s.st = .empty
  unlistedState : s.listed = false → s.st = .full ∨ s.st = .attached
  listedOwner : s.listed = true → s.owner ≠ none → ∃ t, s.crit = .relisting t
  attachedOwner : s.st = .attached → s.owner = none →
    s.crit = .detached ∨ s.crit = .claimed ∨ ∃ t, s.crit = .attaching t
  -- what each critical section relies on
  unowned : s.crit.unowned = true → s.owner = none ∧ s.listed = false
  drainedOwner : s.crit = .drained → s.owner = none
  detachedState : s.crit = .detached → s.st = .attached
  claimedState : s.crit = .claimed → s.st = .attached
  attachingState : ∀ t, s.crit = .attaching t → s.st = .attached
  relistingState : ∀ t, s.crit = .relisting t → s.listed = true ∧ s.owner = some t

theorem inv_init (t : Nat) : Inv (init t) := by
  constructor <;> simp [init, Crit.unowned]

set_option maxHeartbeats 2000000 in
theorem inv_step {s s' : S} (h : Inv s) (hs : Step true s s') : Inv s' := by
  obtain ⟨h1, h2, h3, h4, h5, h6, h7, h8, h9, h10, h11, h12, h13, h14, h15, h16, h17⟩ := h
  rcases s with ⟨st, pending, queued, pushers, listed, owner, crit, bad⟩
  cases hs <;> simp only [link] at * <;> constructor <;> cases queued <;>
    simp only [Crit.unowned, Bool.toNat_true, Bool.toNat_false] at * <;> grind

/-- **Safety.**  In every reachable state, with any number of threads: -/
theorem reachable_safe {s : S} (h : Reachable true s) :
    -- no insertion ever found the span linked, queued or attached;
    s.bad = false ∧
    -- an attached span is on no list, and not pending;
    (s.owner ≠ none → (∀ t, s.crit ≠ .relisting t) →
      s.listed = false ∧ s.pending = false ∧ s.queued = false) ∧
    -- and a span on the pending list is on no other.
    (s.queued = true → s.listed = false ∧ s.owner = none) := by
  have hi : Inv s := by
    induction h with
    | init t => exact inv_init t
    | step _ hs ih => exact inv_step ih hs
  obtain ⟨h1, h2, h3, h4, h5, h6, h7, h8, h9, h10, h11, h12, h13, h14, h15, h16, h17⟩ := hi
  rcases s with ⟨st, pending, queued, pushers, listed, owner, crit, bad⟩
  simp only at *
  cases queued <;> simp only [Crit.unowned, Bool.toNat_true, Bool.toNat_false] at * <;> grind

/-- Without the claim, a free can make the span pending between
`postFreeLocked`'s check and its list insertion. -/
theorem check_then_add_unsafe : ∃ s, Reachable false s ∧ s.bad = true := by
  have h0 := Reachable.init (fixed := false) 0
  have h1 := h0.step (.lock _ rfl)
  have h2 := h1.step (.release _ 0 rfl rfl)
  have h3 := h2.step (.releaseFull _ rfl)
  have h4 := h3.step (.check _ rfl rfl rfl rfl)
  have h5 := h4.step (.setPending _ rfl rfl)
  have h6 := h5.step (.push _ (by decide))
  exact ⟨_, h6.step (.listUnclaimed _ .partlyFull rfl rfl (Or.inl rfl)), rfl⟩

end MeshTheory.Reclaim
