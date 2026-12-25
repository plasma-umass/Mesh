---------------------------- MODULE SpanReclaim ----------------------------
(***************************************************************************)
(* One size class of Mesh: spans, the lists they are on, threads' shuffle  *)
(* vectors, lock-free remote frees, meshing, and reclaim-on-free.          *)
(*                                                                         *)
(* Each action is one atomic access that another thread can observe, in    *)
(* the order of the C++ code named beside it (sequentially consistent).    *)
(* Steps nobody can observe because the class lock is held are merged.     *)
(* Not modelled: weak memory, several size classes, and object contents.   *)
(***************************************************************************)
EXTENDS Integers, FiniteSets, TLC

CONSTANTS Threads,        \* thread IDs: positive integers, as gettid returns
          Spans, Slots,
          MaxAttached,    \* kMaxMiniheapsPerShuffleVector
          MaxMeshes,      \* bound on mesh passes, to keep the model finite
          Reclaim,        \* reclaim-on-free enabled?
          AtomicPostFree, \* postFreeLocked leaves Full with one atomic step?
          Bug             \* a deliberately broken variant, or "none"

VARIABLES fl, pend, cur,       \* MiniHeap: list ID, pending bit, _current
          bits, meshed, group, \* MiniHeap: bitmap, meshed flag, meshed spans
          map,                 \* arena: span -> the span whose MiniHeap backs it
          listed,              \* the actual list each span is linked on
          pendq,               \* spans on the lock-free pending list
          lock, epoch, meshes,
          att, sv,             \* per thread: attached spans, shuffle vector
          live,                \* objects the program holds
          pc, v,               \* per thread: program counter and locals
          err

vars == <<fl, pend, cur, bits, meshed, group, map, listed, pendq, lock, epoch,
          meshes, att, sv, live, pc, v, err>>

NoSpan == 0
N == Cardinality(Slots)
InUse(m) == Cardinality(bits[m])
Below(n) == 10 * n < 8 * N     \* isBelowPartialThreshold
Locals0 == [p |-> <<NoSpan, 0>>, m |-> NoSpan, o |-> NoSpan, ep |-> 0, fl |-> "None",
            att |-> FALSE, rem |-> 0, was |-> FALSE, q |-> {}, ret |-> "idle",
            rel |-> {}, taken |-> {}]

Init ==
  /\ fl = [s \in Spans |-> "None"]
  /\ pend = [s \in Spans |-> FALSE]
  /\ cur = [s \in Spans |-> 0]
  /\ bits = [s \in Spans |-> {}]
  /\ meshed = [s \in Spans |-> FALSE]
  /\ group = [s \in Spans |-> {s}]
  /\ map = [s \in Spans |-> NoSpan]
  /\ listed = [s \in Spans |-> "no"]
  /\ pendq = {}
  /\ lock = 0 /\ epoch = 0 /\ meshes = 0
  /\ att = [t \in Threads |-> {}]
  /\ sv = [t \in Threads |-> {}]
  /\ live = {}
  /\ pc = [t \in Threads |-> "idle"]
  /\ v = [t \in Threads |-> Locals0]
  /\ err = "none"

Goto(t, l) == pc' = [pc EXCEPT ![t] = l]
Set(t, r) == v' = [v EXCEPT ![t] = r]
Attached(m) == cur[m] > 0

heap == <<fl, pend, cur, bits, meshed, group, map, listed, pendq>>
mine == <<att, sv>>
misc == <<epoch, meshes>>

(* Link m on a list.  Linking a span twice corrupts the real list. *)
Link(m, l) ==
  /\ listed' = [listed EXCEPT ![m] = l]
  /\ fl' = [fl EXCEPT ![m] = l]

---------------------------------------------------------------------------
(* The program: allocate from the shuffle vector, refill it, free.         *)

Alloc(t) ==                                     \* ShuffleVector::malloc
  /\ pc[t] = "idle"
  /\ \E e \in sv[t] :
       /\ sv' = [sv EXCEPT ![t] = @ \ {e}]
       /\ live' = live \cup {e}
  /\ UNCHANGED <<heap, att, misc, lock, pc, v, err>>

LocalRefill(t) ==                               \* ShuffleVector::localRefill
  /\ pc[t] \in {"idle"} /\ sv[t] = {}
  /\ \E m \in att[t] :
       /\ bits[m] # Slots
       /\ sv' = [sv EXCEPT ![t] = {<<m, o>> : o \in Slots \ bits[m]}]
       /\ bits' = [bits EXCEPT ![m] = Slots]
  /\ UNCHANGED <<fl, pend, cur, meshed, group, map, listed, pendq, att, misc, lock, live, pc, v, err>>

RefillStart(t) ==                               \* allocSmallMiniheaps
  /\ pc[t] = "idle" /\ sv[t] = {} /\ lock = 0
  /\ \A m \in att[t] : bits[m] = Slots
  /\ lock' = t
  /\ Set(t, [v[t] EXCEPT !.ret = "relnext", !.rel = att[t]])
  /\ Goto(t, "drain")
  /\ UNCHANGED <<heap, mine, misc, live, err>>

ExitStart(t) ==                                 \* thread exit: releaseAll
  /\ pc[t] = "idle" /\ lock = 0 /\ att[t] # {}
  /\ bits' = [m \in Spans |-> bits[m] \ {o \in Slots : <<m, o>> \in sv[t]}]
  /\ sv' = [sv EXCEPT ![t] = {}]
  /\ lock' = t
  /\ Set(t, [v[t] EXCEPT !.ret = "relnext", !.rel = att[t], !.was = TRUE])
  /\ Goto(t, "drain")
  /\ UNCHANGED <<fl, pend, cur, meshed, group, map, listed, pendq, att, misc, live, err>>

RelNext(t) ==                                   \* releaseMiniheapLocked
  /\ pc[t] = "relnext"
  /\ IF v[t].rel = {}
     THEN /\ Goto(t, IF v[t].was THEN "unlock" ELSE "select")
          /\ UNCHANGED <<cur, att, v>>
     ELSE LET m == CHOOSE x \in v[t].rel : TRUE IN
          /\ cur' = [cur EXCEPT ![m] = IF @ > 0 THEN -@ ELSE @]   \* unsetAttached
          /\ att' = [att EXCEPT ![t] = @ \ {m}]
          /\ Set(t, [v[t] EXCEPT !.rel = @ \ {m}, !.m = m])
          /\ Goto(t, "relcount")
  /\ UNCHANGED <<fl, pend, bits, meshed, group, map, listed, pendq, sv, misc, lock, live, err>>

RelCount(t) ==
  /\ pc[t] = "relcount"
  /\ Set(t, [v[t] EXCEPT !.rem = InUse(v[t].m), !.ret = "relnext"])
  /\ Goto(t, "pf")
  /\ UNCHANGED <<heap, mine, misc, lock, live, err>>

Select(t) ==                                    \* selectForReuse, or a new span
  /\ pc[t] = "select"
  /\ LET P == {m \in Spans : listed[m] = "Partial"}
         E == {m \in Spans : listed[m] = "Empty"}
         F == {m \in Spans : map[m] = NoSpan}
         C == IF P # {} THEN P ELSE IF E # {} THEN E ELSE F IN
     IF C = {} THEN Goto(t, "unlock") /\ UNCHANGED <<heap, mine, v>>
     ELSE \E m \in C :
       /\ cur' = [cur EXCEPT ![m] = t]          \* setAttached: _current first
       /\ IF map[m] = NoSpan
          THEN /\ map' = [map EXCEPT ![m] = m]
               /\ fl' = [fl EXCEPT ![m] = "Attached"]
          ELSE UNCHANGED <<map, fl>>
       /\ Set(t, [v[t] EXCEPT !.m = m])
       /\ Goto(t, "attach")
       /\ UNCHANGED <<pend, bits, meshed, group, listed, pendq, mine>>
  /\ UNCHANGED <<misc, lock, live, err>>

Attach(t) ==                                    \* ... then the list and its ID
  /\ pc[t] = "attach"
  /\ LET m == v[t].m IN
     /\ listed' = [listed EXCEPT ![m] = "no"]
     /\ fl' = [fl EXCEPT ![m] = "Attached"]
     /\ att' = [att EXCEPT ![t] = @ \cup {m}]
  /\ Goto(t, "unlock")
  /\ UNCHANGED <<pend, cur, bits, meshed, group, map, pendq, sv, misc, lock, live, v, err>>

Unlock(t) ==
  /\ pc[t] = "unlock"
  /\ lock' = 0 /\ Goto(t, "idle") /\ Set(t, Locals0)
  /\ UNCHANGED <<heap, mine, misc, live, err>>

---------------------------------------------------------------------------
(* drainPendingPartialLocked, then continue at v.ret                       *)

Drain(t) ==
  /\ pc[t] = "drain"
  /\ Set(t, [v[t] EXCEPT !.q = pendq])
  /\ pendq' = {}
  /\ Goto(t, "drnext")
  /\ UNCHANGED <<fl, pend, cur, bits, meshed, group, map, listed, mine, misc, lock, live, err>>

DrainNext(t) ==
  /\ pc[t] = "drnext"
  /\ IF v[t].q = {}
     THEN Goto(t, v[t].ret) /\ UNCHANGED v
     ELSE LET m == CHOOSE x \in v[t].q : TRUE IN
          /\ Set(t, [v[t] EXCEPT !.o = m, !.rem = InUse(m)])
          /\ Goto(t, "dradd")
  /\ UNCHANGED <<heap, mine, misc, lock, live, err>>

DrainAdd(t) ==
  /\ pc[t] = "dradd"
  /\ LET m == v[t].o IN
     IF v[t].rem = N THEN UNCHANGED <<listed, fl, err>>
     ELSE /\ Link(m, IF v[t].rem = 0 THEN "Empty" ELSE "Partial")
          /\ err' = IF listed[m] # "no" \/ Attached(m) \/ meshed[m]
                    THEN "drain linked a span already in use" ELSE err
  /\ Goto(t, "drclear")
  /\ UNCHANGED <<pend, cur, bits, meshed, group, map, pendq, mine, misc, lock, live, v>>

DrainClear(t) ==
  /\ pc[t] = "drclear"
  /\ pend' = [pend EXCEPT ![v[t].o] = FALSE]
  /\ Set(t, [v[t] EXCEPT !.q = @ \ {v[t].o}])
  /\ Goto(t, "drnext")
  /\ UNCHANGED <<fl, cur, bits, meshed, group, map, listed, pendq, mine, misc, lock, live, err>>

---------------------------------------------------------------------------
(* postFreeLocked(v.m, v.rem), then continue at v.ret                      *)

PfTarget(r) == IF r = 0 THEN "Empty" ELSE IF Below(r) THEN "Partial" ELSE "Full"

PostFree(t) ==
  /\ pc[t] = "pf"
  /\ LET m == v[t].m IN
     IF Attached(m) \/ pend[m] \/ fl[m] = PfTarget(v[t].rem)
     THEN Goto(t, v[t].ret) /\ UNCHANGED <<listed, fl, err>>
     ELSE IF AtomicPostFree \/ fl[m] # "Full"
     THEN /\ Goto(t, v[t].ret)
          /\ fl' = [fl EXCEPT ![m] = PfTarget(v[t].rem)]
          /\ listed' = [listed EXCEPT ![m] = IF PfTarget(v[t].rem) = "Full" THEN "no" ELSE PfTarget(v[t].rem)]
          /\ UNCHANGED err
     ELSE Goto(t, "pfadd") /\ UNCHANGED <<listed, fl, err>>
  /\ UNCHANGED <<pend, cur, bits, meshed, group, map, pendq, mine, misc, lock, live, v>>

PostFreeAdd(t) ==                               \* the list insertion, later
  /\ pc[t] = "pfadd"
  /\ Link(v[t].m, PfTarget(v[t].rem))
  /\ err' = IF pend[v[t].m] THEN "postFreeLocked listed a pending span" ELSE err
  /\ Goto(t, v[t].ret)
  /\ UNCHANGED <<pend, cur, bits, meshed, group, map, pendq, mine, misc, lock, live, v>>

---------------------------------------------------------------------------
(* ThreadLocalHeap::free                                                   *)

FreeStart(t) ==
  /\ pc[t] = "idle"
  /\ \E p \in live :
       /\ live' = live \ {p}
       /\ Set(t, [Locals0 EXCEPT !.p = p, !.m = map[p[1]], !.ep = epoch])
  /\ Goto(t, "fowner")
  /\ UNCHANGED <<heap, mine, misc, lock, err>>

FreeOwner(t) ==
  /\ pc[t] = "fowner"
  /\ LET m == v[t].m IN
     Goto(t, IF cur[m] = t /\ group[m] = {m} THEN "local"
             ELSE IF Reclaim /\ cur[m] = -t /\ group[m] = {m} /\ Cardinality(att[t]) < MaxAttached
             THEN "rlock" ELSE "gread")
  /\ UNCHANGED <<heap, mine, misc, lock, live, v, err>>

LocalFree(t) ==                                 \* ShuffleVector::free
  /\ pc[t] = "local"
  /\ LET m == v[t].m  o == v[t].p[2] IN
     /\ IF Cardinality(sv[t]) < N
        THEN sv' = [sv EXCEPT ![t] = @ \cup {<<m, o>>}] /\ UNCHANGED bits
        ELSE bits' = [bits EXCEPT ![m] = @ \ {o}] /\ UNCHANGED sv
     /\ err' = IF m \notin att[t] THEN "local free into a span not attached here" ELSE err
  /\ Goto(t, "idle") /\ Set(t, Locals0)
  /\ UNCHANGED <<fl, pend, cur, meshed, group, map, listed, pendq, att, misc, lock, live>>

(* GlobalHeap::reclaimForFree *)
ReclaimLock(t) ==
  /\ pc[t] = "rlock" /\ lock = 0
  /\ lock' = t
  /\ Set(t, [v[t] EXCEPT !.ret = "rcheck"])
  /\ Goto(t, "drain")
  /\ UNCHANGED <<heap, mine, misc, live, err>>

ReclaimCheck(t) ==
  /\ pc[t] = "rcheck"
  /\ LET m == v[t].m IN
     IF \/ (map[v[t].p[1]] # m \/ meshed[m] \/ group[m] # {m}) /\ Bug # "no-mesh-check"
        \/ cur[m] # -t /\ Bug # "no-owner-check"
        \/ pend[m] /\ Bug # "no-pending-check"
     THEN Goto(t, "rfail")
     ELSE Goto(t, IF fl[m] = "Partial" THEN "rpartial"
                  ELSE IF fl[m] = "Full" THEN "rfull" ELSE "rfail")
  /\ UNCHANGED <<heap, mine, misc, lock, live, v, err>>

ReclaimPartial(t) ==                            \* setAttached: _current, then the list
  /\ pc[t] = "rpartial"
  /\ cur' = [cur EXCEPT ![v[t].m] = t]
  /\ Goto(t, "rattach")
  /\ UNCHANGED <<fl, pend, bits, meshed, group, map, listed, pendq, mine, misc, lock, live, v, err>>

ReclaimFull(t) ==                               \* tryClaimFromFull
  /\ pc[t] = "rfull"
  /\ LET m == v[t].m IN
     IF (fl[m] # "Full" \/ pend[m]) /\ Bug # "plain-claim"
     THEN Goto(t, "rfail") /\ UNCHANGED fl
     ELSE fl' = [fl EXCEPT ![m] = "Attached"] /\ Goto(t, "rcurrent")
  /\ UNCHANGED <<pend, cur, bits, meshed, group, map, listed, pendq, mine, misc, lock, live, v, err>>

ReclaimCurrent(t) ==
  /\ pc[t] = "rcurrent"
  /\ cur' = [cur EXCEPT ![v[t].m] = t]
  /\ Goto(t, "rattach")
  /\ UNCHANGED <<fl, pend, bits, meshed, group, map, listed, pendq, mine, misc, lock, live, v, err>>

ReclaimAttach(t) ==                             \* unlock, then ShuffleVector::adopt
  /\ pc[t] = "rattach"
  /\ LET m == v[t].m IN
     /\ listed' = [listed EXCEPT ![m] = "no"]
     /\ fl' = [fl EXCEPT ![m] = "Attached"]
     /\ att' = [att EXCEPT ![t] = @ \cup {m}]
  /\ lock' = 0 /\ Goto(t, "local")
  /\ UNCHANGED <<pend, cur, bits, meshed, group, map, pendq, sv, misc, live, v, err>>

ReclaimFail(t) ==
  /\ pc[t] = "rfail"
  /\ lock' = 0 /\ Goto(t, "gread")
  /\ UNCHANGED <<heap, mine, misc, live, v, err>>

---------------------------------------------------------------------------
(* GlobalHeap::freeFor                                                     *)

GRead(t) ==  /\ pc[t] = "gread"
             /\ Set(t, [v[t] EXCEPT !.fl = fl[v[t].m]]) /\ Goto(t, "gatt")
             /\ UNCHANGED <<heap, mine, misc, lock, live, err>>
GAtt(t) ==   /\ pc[t] = "gatt"
             /\ Set(t, [v[t] EXCEPT !.att = Attached(v[t].m)]) /\ Goto(t, "gcount")
             /\ UNCHANGED <<heap, mine, misc, lock, live, err>>
GCount(t) == /\ pc[t] = "gcount"
             /\ Set(t, [v[t] EXCEPT !.rem = InUse(v[t].m) - 1]) /\ Goto(t, "gclear")
             /\ UNCHANGED <<heap, mine, misc, lock, live, err>>

GClear(t) ==                                    \* clearIfNotFree
  /\ pc[t] = "gclear"
  /\ LET m == v[t].m  o == v[t].p[2] IN
     /\ Set(t, [v[t] EXCEPT !.was = o \in bits[m]])
     /\ bits' = [bits EXCEPT ![m] = @ \ {o}]
  /\ Goto(t, "gepoch")
  /\ UNCHANGED <<fl, pend, cur, meshed, group, map, listed, pendq, mine, misc, lock, live, err>>

GEpoch(t) ==
  /\ pc[t] = "gepoch"
  /\ IF v[t].ep % 2 = 1 \/ epoch # v[t].ep THEN Goto(t, "slock")
     ELSE IF v[t].att \/ (v[t].rem # 0 /\ v[t].fl # "Full") THEN Goto(t, "done")
     ELSE IF v[t].rem > 0
     THEN Goto(t, IF Below(v[t].rem) THEN "ptry" ELSE "done")
     ELSE Goto(t, "elock")
  /\ UNCHANGED <<heap, mine, misc, lock, live, v, err>>

PendTry(t) ==                                   \* trySetPendingFromFull
  /\ pc[t] = "ptry"
  /\ LET m == v[t].m IN
     IF fl[m] = "Full" /\ ~pend[m]
     THEN pend' = [pend EXCEPT ![m] = TRUE] /\ Goto(t, "ppush")
     ELSE Goto(t, "done") /\ UNCHANGED pend
  /\ UNCHANGED <<fl, cur, bits, meshed, group, map, listed, pendq, mine, misc, lock, live, v, err>>

PendPush(t) ==
  /\ pc[t] = "ppush"
  /\ pendq' = pendq \cup {v[t].m}
  /\ err' = IF v[t].m \in pendq THEN "span pushed on the pending list twice" ELSE err
  /\ Goto(t, "done")
  /\ UNCHANGED <<fl, pend, cur, bits, meshed, group, map, listed, mine, misc, lock, live, v>>

(* the lock paths: slock after a possible mesh, elock for an empty span *)
FreeLock(t) ==
  /\ pc[t] \in {"slock", "elock"} /\ lock = 0
  /\ lock' = t
  /\ Set(t, [v[t] EXCEPT !.ret = IF pc[t] = "slock" THEN "scheck" ELSE "echeck"])
  /\ Goto(t, "drain")
  /\ UNCHANGED <<heap, mine, misc, live, err>>

SlowCheck(t) ==
  /\ pc[t] = "scheck"
  /\ LET om == v[t].m  m == map[v[t].p[1]]  o == v[t].p[2] IN
     IF m = NoSpan THEN Goto(t, "unlock") /\ UNCHANGED <<bits, v, err>>
     ELSE IF m # om /\ (om \notin group[m] \/ v[t].was)
     THEN Goto(t, "unlock") /\ UNCHANGED <<bits, v, err>>
     ELSE /\ bits' = IF m # om THEN [bits EXCEPT ![m] = @ \ {o}] ELSE bits
          /\ err' = IF m # om /\ o \notin bits[m] THEN "retried free of a free slot" ELSE err
          /\ Set(t, [v[t] EXCEPT !.m = m, !.ret = "unlock"])
          /\ Goto(t, "scount")
  /\ UNCHANGED <<fl, pend, cur, meshed, group, map, listed, pendq, mine, misc, lock, live>>

SlowCount(t) ==
  /\ pc[t] = "scount"
  /\ LET m == v[t].m IN
     /\ Set(t, [v[t] EXCEPT !.rem = InUse(m)])
     /\ Goto(t, IF ~Attached(m) /\ (InUse(m) = 0 \/ fl[m] = "Full") THEN "pf" ELSE "unlock")
  /\ UNCHANGED <<heap, mine, misc, lock, live, err>>

EmptyCheck(t) ==
  /\ pc[t] = "echeck"
  /\ LET om == v[t].m  m == map[v[t].p[1]] IN
     IF m = NoSpan THEN Goto(t, "unlock") /\ UNCHANGED v
     ELSE IF om \notin group[m] THEN Goto(t, "unlock") /\ UNCHANGED v
     ELSE /\ Set(t, [v[t] EXCEPT !.m = m, !.rem = InUse(m), !.ret = "unlock"])
          /\ Goto(t, "pf")
  /\ UNCHANGED <<heap, mine, misc, lock, live, err>>

Done(t) == /\ pc[t] = "done" /\ Goto(t, "idle") /\ Set(t, Locals0)
           /\ UNCHANGED <<heap, mine, misc, lock, live, err>>

---------------------------------------------------------------------------
(* A mesh pass (thread 0 of the model is whichever thread runs it), which  *)
(* first returns empty spans to the arena (flushBinLocked).                *)

MeshStart(t) ==
  /\ pc[t] = "idle" /\ lock = 0 /\ meshes < MaxMeshes
  /\ lock' = t /\ meshes' = meshes + 1
  /\ Set(t, [v[t] EXCEPT !.ret = "mflush"])
  /\ Goto(t, "drain")
  /\ UNCHANGED <<heap, mine, epoch, live, err>>

MeshFlush(t) ==
  /\ pc[t] = "mflush"
  /\ LET E == {m \in Spans : listed[m] = "Empty"}
         G == UNION {group[m] : m \in E} IN
     /\ err' = IF \E p \in live : map[p[1]] \in E THEN "freed a span with a live object" ELSE err
     /\ fl' = [s \in Spans |-> IF s \in G THEN "None" ELSE fl[s]]
     /\ pend' = [s \in Spans |-> IF s \in G THEN FALSE ELSE pend[s]]
     /\ cur' = [s \in Spans |-> IF s \in G THEN 0 ELSE cur[s]]
     /\ bits' = [s \in Spans |-> IF s \in G THEN {} ELSE bits[s]]
     /\ meshed' = [s \in Spans |-> IF s \in G THEN FALSE ELSE meshed[s]]
     /\ group' = [s \in Spans |-> IF s \in G THEN {s} ELSE group[s]]
     /\ map' = [s \in Spans |-> IF s \in G THEN NoSpan ELSE map[s]]
     /\ listed' = [s \in Spans |-> IF s \in G THEN "no" ELSE listed[s]]
  /\ Goto(t, "mpick")
  /\ UNCHANGED <<pendq, mine, misc, lock, live, v>>

MeshPick(t) ==                                  \* the epoch becomes odd
  /\ pc[t] = "mpick"
  /\ \/ /\ \E d, s \in Spans :
             /\ d # s /\ listed[d] = "Partial" /\ listed[s] = "Partial"
             /\ ~Attached(d) /\ ~Attached(s) /\ bits[d] \cap bits[s] = {}
             /\ Set(t, [v[t] EXCEPT !.m = d, !.o = s])
        /\ epoch' = epoch + 1 /\ Goto(t, "mtake")
     \/ Goto(t, "unlock") /\ UNCHANGED <<v, epoch>>
  /\ UNCHANGED <<heap, mine, meshes, lock, live, err>>

MeshTake(t) ==                                  \* consume: setMeshed, takeBitmap
  /\ pc[t] = "mtake"
  /\ LET s == v[t].o IN
     /\ Set(t, [v[t] EXCEPT !.taken = bits[s]])
     /\ bits' = [bits EXCEPT ![s] = {}]
     /\ meshed' = [meshed EXCEPT ![s] = TRUE]
  /\ Goto(t, "mcopy")
  /\ UNCHANGED <<fl, pend, cur, group, map, listed, pendq, mine, misc, lock, live, err>>

MeshCopy(t) ==
  /\ pc[t] = "mcopy"
  /\ LET d == v[t].m  s == v[t].o IN
     /\ bits' = [bits EXCEPT ![d] = @ \cup v[t].taken]
     /\ group' = [group EXCEPT ![d] = @ \cup group[s]]
     /\ map' = [x \in Spans |-> IF map[x] = s THEN d ELSE map[x]]
     /\ err' = IF Attached(d) \/ Attached(s) THEN "meshed an attached span" ELSE err
     /\ listed' = [listed EXCEPT ![s] = "no"]
     /\ Set(t, [v[t] EXCEPT !.ret = "mend"])
  /\ Goto(t, "mcount")
  /\ UNCHANGED <<fl, pend, cur, meshed, pendq, mine, misc, lock, live>>

MeshCount(t) ==
  /\ pc[t] = "mcount"
  /\ Set(t, [v[t] EXCEPT !.rem = InUse(v[t].m)]) /\ Goto(t, "pf")
  /\ UNCHANGED <<heap, mine, misc, lock, live, err>>

MeshEnd(t) ==
  /\ pc[t] = "mend"
  /\ epoch' = epoch + 1 /\ Goto(t, "unlock")
  /\ UNCHANGED <<heap, mine, meshes, lock, live, v, err>>

---------------------------------------------------------------------------
Next == \E t \in Threads :
  \/ Alloc(t) \/ LocalRefill(t) \/ RefillStart(t) \/ ExitStart(t)
  \/ RelNext(t) \/ RelCount(t) \/ Select(t) \/ Attach(t) \/ Unlock(t)
  \/ Drain(t) \/ DrainNext(t) \/ DrainAdd(t) \/ DrainClear(t)
  \/ PostFree(t) \/ PostFreeAdd(t)
  \/ FreeStart(t) \/ FreeOwner(t) \/ LocalFree(t)
  \/ ReclaimLock(t) \/ ReclaimCheck(t) \/ ReclaimPartial(t) \/ ReclaimFull(t)
  \/ ReclaimCurrent(t) \/ ReclaimAttach(t) \/ ReclaimFail(t)
  \/ GRead(t) \/ GAtt(t) \/ GCount(t) \/ GClear(t) \/ GEpoch(t)
  \/ PendTry(t) \/ PendPush(t) \/ FreeLock(t) \/ SlowCheck(t) \/ SlowCount(t)
  \/ EmptyCheck(t) \/ Done(t)
  \/ MeshStart(t) \/ MeshFlush(t) \/ MeshPick(t) \/ MeshTake(t) \/ MeshCopy(t)
  \/ MeshCount(t) \/ MeshEnd(t)

Spec == Init /\ [][Next]_vars

---------------------------------------------------------------------------
(* Properties *)

NoError == err = "none"

(* An object is held by the program or in one shuffle vector, never both,  *)
(* and no two addresses in use share physical memory.                      *)
Phys(p) == <<map[p[1]], p[2]>>
Held == live \cup UNION {sv[t] : t \in Threads}
NoAliasing ==
  /\ \A p, q \in Held : p # q => Phys(p) # Phys(q)
  /\ \A t \in Threads : sv[t] \cap live = {}
  /\ \A t, u \in Threads : t # u => sv[t] \cap sv[u] = {}

(* Held objects are marked in use (except while a mesh is moving bits).    *)
Marked == epoch % 2 = 0 => \A p \in Held : map[p[1]] # NoSpan /\ p[2] \in bits[map[p[1]]]

(* A span is attached to one thread, and is then on no list.               *)
AttachedOnce ==
  /\ \A t, u \in Threads : t # u => att[t] \cap att[u] = {}
  /\ \A t \in Threads : \A m \in att[t] :
       cur[m] = t /\ fl[m] = "Attached" /\ listed[m] = "no" /\ ~pend[m]
       /\ m \notin pendq /\ ~meshed[m]
  /\ \A t \in Threads : \A e \in sv[t] : e[1] \in att[t]

(* The lists agree with the spans' own state.                              *)
Lists == \A m \in Spans :
  /\ listed[m] # "no" => fl[m] = listed[m]
  /\ epoch % 2 = 0 => ~(meshed[m] /\ listed[m] # "no")
  /\ m \in pendq => pend[m] /\ fl[m] = "Full"

(* When nothing is in progress, no span is stranded: one with no objects   *)
(* can be found again, because it is attached, listed or pending.          *)
(* This fails, with or without reclaiming, if every object is freed by a   *)
(* free that began before the span was detached.  With 2 slots that takes  *)
(* 3 threads; real spans are detached as Full only with 7 or more objects  *)
(* in use.  So check it with 2 threads.                                    *)
Quiet == \A t \in Threads : pc[t] = "idle"
NoStranded == Quiet => \A m \in Spans :
  (map[m] = m /\ bits[m] = {}) => (Attached(m) \/ listed[m] # "no" \/ m \in pendq)
============================================================================
