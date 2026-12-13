# ADR-034: Input Providers Are a Second Plug-in Type, Not a Display-Processor Extension

**Status:** Accepted (Phase 1 implemented — #823; role arbitration amended 2026-08-15, see *Amendment 1*; rig-relative pose composition amended 2026-08-15, see *Amendment 2*; presence-ranked hierarchy — all claiming providers stay resident, roles follow presence — amended 2026-08-16, see *Amendment 3*, whose addendum makes the hand-tracking source follow presence too; navigation became a third arbitrated role, composed by the runtime — amended 2026-09-11, see *Amendment 4*). The process that **hosts** input providers is not decided here: today they load in-process, and moving them out is [ADR-035](ADR-035-service-owned-arbitration-single-pipeline-isolated-satellites.md) D4.
**Date:** 2026-08-02

## Context

DisplayXR inherited Monado's complete VR input stack and kept it: the OpenXR
action system (`oxr_api_action.c`, `oxr_input.c`), the full interaction-profile
table (`auxiliary/bindings/bindings.json`), the `xrt_device` input/haptics
vtable, all five reference spaces, and real 6DOF action-space location over
IPC. What the fork removed was one layer down — the 34 headset hardware
drivers and the OpenVR state trackers. The one in-tree input source today is
the qwerty driver, which the sim-display builder deliberately wires up as an
emulated left/right motion-controller pair
(`target_builder_qwerty_input.c`).

This leaves a gap: **an externally-shipped tracking system has no supported
way to surface real motion controllers to the runtime.** The vendor plug-in
interface (`xrt_plugin.h`, ADR-019) covers exactly the display side — probe,
one head device, display info, eye tracking, a pose-source hook — and
nothing else. Concrete demand exists: camera+IMU tracked consumer
controllers (Joy-Con-class hardware tracked by a display's on-board camera),
phone-as-controller systems, and future hand-tracking sources all need to
feed 6DOF pose + buttons + haptics into the action system so unmodified
OpenXR titles can consume them.

Terminology note: throughout this ADR, "motion controller" means a tracked
hand-held input device. It is unrelated to the *workspace controller*
(shell) concept of ADR-014/016/018/024.

### Options considered

1. **Extend the display-processor vtable** (append `create_input_devices` to
   `xrt_plugin_iface` under ADR-020's append-only rule).
2. **A second, independent plug-in type** with its own header, negotiation
   entry point, ABI version, and discovery root.
3. **A wire protocol only** (runtime listens on loopback; external process
   feeds poses) with no plug-in ABI at all.

## Decision

**Input providers are a second plug-in type** — a separate contract in
`xrt/xrt_input_plugin.h` with its own `xrtInputPluginNegotiate` entry point,
its own `XRT_INPUT_PLUGIN_API_VERSION_CURRENT` (starting at 1), and its own
discovery root (`HKLM\Software\DisplayXR\InputProviders` on Windows; JSON
manifests on POSIX). Discovery, ProbeOrder semantics, and ABI gating mirror
the display-processor loader (`docs/specs/runtime/plugin-discovery.md`,
ADR-020) and share its loader plumbing.

A provider exposes **N `xrt_device`s** (left/right motion controllers
first-class; the device self-describes via `device_type` and its claimed
interaction profile, so generic trackers and hand-tracking sources fit later
without vtable changes). Devices are ordinary `xrt_device`s: pose via
`get_tracked_pose` (providers are expected to push timestamped samples into
`m_relation_history` and predict on demand), input via `update_inputs`,
haptics via `set_output`. The provider owns its own threads and transport.

**Role arbitration:** the system builder loads input providers before the
qwerty fallback. If a provider supplies a left/right pair *and its
hardware is actually present*, it claims `xrt_system_roles`; qwerty still
registers (debug value) and takes the hand roles whenever the provider
does not — see *Amendment 1* for the presence gate, which replaced the
original unconditional "provider wins" rule. A registry override
(`HKLM\Software\DisplayXR\Input\ForceQwerty`) forces the fallback for
debugging — a registry gate, not an env var, per project convention. v1
activates a **single provider** (first successful probe in ProbeOrder
wins, exactly like the DP loader); multi-provider composition is
deferred.

**Hand-tracking role arbitration (#825 Tier 2):** the same pass also fills
the static hand-tracking roles
(`xrt_system_devices::static_roles.hand_tracking.{unobstructed,conforming}.{left,right}`),
which gate `XR_EXT_hand_tracking` (system support, tracker creation, and
joint locates all resolve through them). Devices self-describe here too:
`supported.hand_tracking` gates, and the present `XRT_INPUT_HT_*` input
names say which hand and which data source (unobstructed = optical,
conforming = controller-derived) the device serves — one device may claim a
controller role, hand-tracking roles, both (ultraleap, sim_input), or
neither. First claimant wins per role, mirroring the controller rule.
Absence is normal: a provider whose devices carry no hand-tracking inputs
(net_input feeder) leaves the roles empty and `XR_EXT_hand_tracking`
reports unsupported, exactly as before ADR-034.

Option 3 is not rejected — it is demoted to *inside* a provider: the
reference `net_input` provider wraps a documented loopback wire protocol
(derived from Monado's removed `remote` driver), so processes that cannot
ship a DLL still have a path. But the runtime-facing contract is the plug-in
ABI, not the socket.

## Consequences

- **A tracking vendor is not a display vendor.** The two contracts version,
  ship, and get certified independently. A display OEM's plug-in never grows
  input obligations; an input vendor never touches weaving. This is the main
  argument against option 1, which would have coupled the two vendor
  populations to one vtable's evolution and forced every DP vendor to
  understand (and ABI-track) input semantics they don't implement.
- **The runtime core stays driver-free** (ADR-019 discipline extends to
  input): in-tree providers (`sim_input`, `net_input`) build as plug-in
  DLLs like sim-display; restored Monado driver code is vendored into
  providers, never linked into the runtime.
- **The intact Monado input stack becomes load-bearing.** No in-repo app
  exercises the action system today; the first real provider will be its
  first real consumer, and latent bugs surface then — this is accepted and
  is exactly why the sim provider + an actions-mode test app ship in the
  same phase.
- **DisplayXR becomes a two-sided interface**: display vendors on one side,
  input vendors on the other, with the same discovery/ABI story on both.
  The vendor-onboarding narrative extends naturally.
- Costs: a second loader path to maintain (mitigated by sharing plumbing),
  a second ABI to police under ADR-020, and an arbitration policy in the
  builder that must stay predictable as providers multiply.

## Amendment 1 — Role arbitration is presence-gated and dynamic (2026-08-15)

**Status:** Accepted. Supersedes the "provider wins for the process
lifetime" reading of *Role arbitration* above.

### What was wrong

Phase 1 arbitrated **once, at system build**, and asked only "did a
provider create devices". Nothing anywhere asked whether the hardware
behind those devices existed. The consequences were not hypothetical —
both were observed on a dev box after #825 landed:

- The Ultraleap provider creates its devices whether or not a Leap Motion
  is plugged in (`LeapOpenConnection` is asynchronous and succeeds against
  a service with no device). Registered-but-unplugged therefore displaced
  qwerty permanently and the user had **no controllers at all** — the
  regression was worst for hosted and legacy WebXR apps, which have no
  window of their own and depend on the qwerty fallback.
- With Ultraleap disabled, ProbeOrder fell through to `sim_input`, whose
  synthetic motion pattern then drove the hand roles: **phantom
  controllers** sweeping through the scene with nothing behind them.

The deeper problem was that `xrt_input_plugin_iface` had no way to ask
the question. `probe()` answers "should I be loaded", which is a
registration decision made once; there was no liveness signal at all.

### Decision

1. **A liveness slot on the ABI.** `xrt_input_plugin_iface::get_presence`
   returns `xrt_input_provider_presence`
   (`UNKNOWN` / `ABSENT` / `PRESENT`) — a non-blocking read of state the
   provider's own transport thread maintains. Appended at the end of the
   vtable under `struct_size` cover, so this is **additive**: the API
   major stays 1 and providers built before it keep loading. A NULL slot
   (or a `struct_size` that predates it) means "assume present", which is
   exactly the Phase-1 behaviour, so no provider is broken by the change.
   `UNKNOWN` is read as *not yet present* — a provider that can never
   tell should leave the slot NULL rather than return it.

   Presence is deliberately NOT "is a hand currently visible". Hardware
   that is attached but sees nothing reports `PRESENT` and simply
   deactivates its inputs; making an empty tracking volume flip the roles
   would bounce controllers back to qwerty every time the user's hands
   left the frame.

2. **Roles become dynamic; devices do not.** Both candidate pairs — the
   provider's and qwerty's — are created once at system build and both
   stay in `xrt_system_devices::xdevs`, exactly as before. Only the
   *role assignment* moves. `target_input_arbiter.c` installs its own
   `xrt_system_devices::get_roles`, which re-reads presence and points
   `xrt_system_roles::left` / `::right` at whichever pair should own the
   hands, bumping `generation_id` on each flip.

   This answers "re-evaluate per app start" without inventing a
   session-create hook: the OpenXR state tracker already re-reads roles in
   `xrSyncActions`, rebinds actions and queues
   `XrEventDataInteractionProfileChanged` when the generation moves, and
   the IPC layer already forwards `get_roles` to the service. So
   arbitration is re-run per app start **and** mid-session on plug/unplug,
   over IPC too, with no new plumbing and nothing to poll.

   The **static** hand-tracking roles are not arbitrated — they cannot be,
   by the `xrt_system_devices` contract, and there is nothing to arbitrate
   with: qwerty has no hand tracking. An absent optical tracker reports
   inactive joints, which is what `XR_EXT_hand_tracking` expects.

3. **`sim_input` leaves the product path.** It was a #825 debugging aid.
   Its `probe()` now declines unless `DXR_SIM_INPUT` is set in the
   environment, so registration alone can no longer put synthetic
   controllers in front of a user, and `register_dev_plugin.bat input`
   requires the literal `sim` argument instead of defaulting to it. An
   env var rather than the usual registry gate on purpose: this is a
   per-run developer switch, not machine configuration.

4. **Absence is not a fault.** `displayxr-cli selftest` treats "provider
   registered but its hardware is absent" and "every provider declined"
   as passes — qwerty holding the roles is the correct outcome in both.
   Only a provider that could not be *dispatched* (missing entry point,
   ABI-major mismatch) still fails, which the loader now reports
   separately from a clean decline.

### Consequences

- **The fallback is real again.** Alt/Ctrl + mouse controller actuation
  (`qwerty_win32.c`) is restored for every app class that relies on it.
- **Interaction profiles change at runtime.** qwerty is
  `XRT_DEVICE_WMR_CONTROLLER`, most providers are
  `XRT_DEVICE_SIMPLE_CONTROLLER`, so a flip is a genuine profile change.
  That path already existed for dynamic roles; this is its first
  in-tree producer, and apps that ignore
  `XrEventDataInteractionProfileChanged` will notice.
- **Providers own an honest presence answer.** A provider that reports
  `PRESENT` unconditionally is back to the Phase-1 failure mode. This is
  now the main thing to check when onboarding an input vendor.
- Interaction with #941 (the Ultraleap idle-disconnect watchdog): the
  watchdog now only fires while presence is `PRESENT`. With no hardware
  there is no tracking model to stop paying for, and staying connected is
  what lets the provider *see* a device get plugged in — a closed
  connection can never report one, so presence would otherwise pin at
  `ABSENT` forever. Across an idle disconnect presence is frozen, not
  cleared: the runtime closed the connection, the user did not unplug the
  device.

## Amendment 2 — A provider's tracking volume is bolted to the rig, not to the world (2026-08-15)

**Status:** Accepted. Adds a rule the original text left implicit, and one
that **deliberately diverges from HMD VR semantics**.

### The rule

On a 3D display the viewer, the panel and the provider's sensor are **one
physical assembly** — the *rig*. A Leap Motion sits on the same desk as the
display. So:

- **Voluntary rig motion — tracked input MUST follow, translation AND
  rotation.** Mouse-look yaws the camera; if the hands keep pointing the old
  way you cannot point at what you are looking at. WASD walks the camera; if
  the hands stay behind they leave the screen entirely.
- **Eye-tracked head parallax — tracked input MUST NOT follow, above all not
  rotation.** The user's real hand is physically above the sensor on the desk.
  If it swings when they lean or tilt, it destroys the one thing a 3D display
  gets for free — that your hands are where your hands actually are — and it
  fights the Kooima parallax that makes the display work.

In HMD VR, world-fixed hands are the correct answer and this rule would be
wrong. On a 3D display it is inverted, because the display does not travel
with the head. Every provider author inherits this; it is not optional
polish.

### Why the provider does not implement it

A provider's job stays exactly what Phase 1 said it was: report physically
honest poses in **its own tracking volume**. How that volume is anchored to
the world is a navigation question, and navigation is the runtime's business.
Putting rig-awareness in the provider would leak navigation semantics across
the vendor boundary (ADR-019) and make every future provider reimplement it —
differently.

### Decision

Composition happens **once, in the runtime's space graph**, so it applies
uniformly to grip/aim action spaces, `xrLocateSpace`, and the hand-joint base
(`xrt_space_overseer::locate_device`) — in-process and over IPC alike.

1. **The rig source is the head *device* pose**, not the view pose. Eye
   tracking is applied later, at view-pose level, and never reaches the head
   device pose (that is the fly camera qwerty drives). Composing against the
   device pose therefore excludes parallax *for free* — there is no filter to
   get wrong.

2. **The composition is a travelled DELTA, not head-parenting:**

   ```
   world = (rig_now ∘ inverse(rig_initial)) ∘ device_volume
   ```

   Re-expressing the volume relative to the head would double-count the
   standing height — the volume is anchored in stage space (an Ultraleap mount
   offset is y≈1.45) while the head sits at y≈1.6 — and hang the hands off the
   viewer's face. Moving by how far the rig has *travelled* is standard VR
   locomotion semantics (move the player, not the hands) and yields the rule
   exactly.

   *Note (2026-10):* the Ultraleap provider no longer uses a stage mount
   offset. Like `sim_input` (#2191) it now publishes display-plane-relative
   (`RIG_LOCAL`, Amendment 4 §3) poses, placed by a relative mapping in
   display heights by default (input-provider-discovery.md §5), so the
   y≈1.45 figure above is historical — the delta rule itself is unchanged and
   still governs every `OTHER` / `NONE` origin.

3. **Mechanically:** `u_space_overseer` gains a `U_SPACE_TYPE_RIG` node
   parented to the root, whose relation resolves to that delta, plus
   `u_space_overseer_set_rig_source()` /
   `u_space_overseer_set_device_rig_relative()`. The builder re-parents each
   provider device's tracking-origin space onto that node
   (`u_builder_roles_helper::rig_relative`, filled by
   `t_builder_add_input_provider_devices`). `rig_initial` is captured once,
   when composition is armed at build time.

4. **Qwerty is deliberately excluded.** Its controllers already compose
   against the qwerty HMD (`qwerty_device.c`, `follow_hmd`) — in the qwerty
   model the "HMD" *is* the rig. Marking them too would move them twice. Only
   a device whose space sits directly on the root may be marked; the setter
   refuses anything else, and refuses the rig source itself.

### Consequences

- **Provider poses are no longer world-fixed.** A provider author reading only
  Phase 1 would not expect this. It is the price of the volume being physically
  attached to a display that moves.
- **The delta is a pose, not a velocity.** Reported linear/angular velocities
  do not include the rig's own motion. Nothing consumes them for hands today;
  if something does, this is where to fix it.
- **Inert until used.** With no provider device flagged, the rig node is never
  created and the graph is byte-for-byte the old one — qwerty-only boxes and
  every non-provider device are untouched.
- **Recentering the rig carries the hands**, which is correct: a recenter is
  voluntary.
- Covered by `tests/tests_space_overseer_rig.cpp`, which pins both halves of
  the rule — including that an *un*flagged device stays world-fixed, so the
  divergence from HMD semantics stays a deliberate opt-in.

## Amendment 3 — Provider selection is a presence-ranked hierarchy (2026-08-15)

**Status:** Accepted. Supersedes "v1 activates a single provider (first
successful probe in ProbeOrder wins)" in *Role arbitration* above.

### What was wrong

Amendment 1 made the *roles* dynamic but left *provider selection* a
one-shot: the loader stopped at the first successful probe, so exactly one
provider DLL was ever resident. With two modalities registered (say Quest
controllers at ProbeOrder 40 and an Ultraleap at 50), unplugging the Quest
pair dropped the hands straight to qwerty — the Ultraleap was never even
loaded. The DP loader never had this problem: it consults every registered
plug-in and ranks them, which is exactly why "Leia wins if present, else
sim" works for displays.

### Decision

1. **The loader keeps every claiming provider resident.**
   `target_input_plugin_loader.c` collects all providers that load,
   ABI-pass and probe (ProbeOrder ascending), instead of returning the
   first. `target_input_plugin_get_count()/get_iface(i)/get_instance(i)/
   get_priority(i)` expose the ranked list; `get_active()` survives as an
   alias for index 0 (diagnostics).

2. **The builder creates every provider's devices.** All candidate pairs
   live in `xsysd->xdevs` for the process lifetime, exactly as Amendment 1
   established for the single pair. Hand-tracking roles are claimed
   first-claimant-wins across all providers, in priority order.

3. **The arbiter walks a ranked candidate list.** Qwerty is a candidate
   like any other — NULL iface (the keyboard is always present), priority
   `UINT32_MAX` — so the rule collapses to one sentence: *each hand goes
   to the highest-priority candidate that supplies that hand and reports
   PRESENT.* The walk is per-hand, so a one-handed provider leaves the
   other hand to the next rank rather than dragging it down. Presence
   verdicts are cached per candidate (~250 ms), generations bump exactly
   as before, and the IPC path is untouched.

### Consequences

- **Priority = ProbeOrder**, one convention across both plug-in types.
  Vendors already understand it from the DP side.
- **Roles can now move provider→provider**, not just provider↔qwerty. An
  app sees the same `XrEventDataInteractionProfileChanged` machinery
  either way.
- Hardware-validated on the win box: `ultraleap(50) → sim-input(200) →
  qwerty` fell through the ranks on a real USB unplug and climbed back on
  replug, frames unbroken; the two-candidate config (no sim-input)
  falls to qwerty as before.
- Every resident provider's DLL stays loaded even while absent — the cost
  of being able to see its hardware arrive. Providers that dislike this
  should decline in `probe()` (registration is opt-in per box anyway).

### Amendment 3 addendum — hand-tracking roles are dynamic too (2026-08-16)

The static hand-tracking roles stay exactly as Amendment 1 described —
build-time seed, first-claimant-wins across providers, gating
`XR_EXT_hand_tracking` support. What changed: `xrt_system_roles` now also
carries **dynamic** hand-tracking indices (`hand_tracking.{unobstructed,
conforming}.{left,right}`), covered by the same `generation_id` and riding
the existing IPC `get_roles` forwarding unchanged. The arbiter fills them
with the same presence walk, per slot; there is no qwerty floor here (the
keyboard has no joints), so with every carrier absent a slot parks at -1
and the tracker reports inactive joints. The OpenXR hand tracker
re-resolves its data-source devices from the session's cached roles
whenever the generation moves (`oxr_hand_tracker_resolve_sources`), so the
joint source hot-follows provider presence exactly like the controllers.
Hardware-validated: Leap unplug switched live joints to sim-input's
synthetic hands mid-session and back on replug.

## Amendment 4 — Navigation is a role, composed by the runtime (2026-09-11)

**Status:** Accepted. Adds a third arbitrated role alongside the hands, and
answers the question *Amendment 2* raised but deliberately did not settle:
who is allowed to move the rig.

### What was missing

Amendments 1–3 turned the **hands** into a role: ranked, presence-gated,
re-read on every `xrSyncActions`, and moved between claimants without
anyone's cooperation. The **rig** — the virtual camera the runtime's own fly
camera (WASD / mouse-look) drives — was not a role at all. It was a wire: the
display plug-in's `set_pose_source` hook, bound once at system build to the
fly camera and never re-read. So a tracking vendor whose *product* is
navigation (a controller drag, an IR-fused camera pose) had nowhere to plug
in, and the first external consumer to want one — an external navigation-provider consumer — carried a
private runtime fork instead.

That prototype is worth recording, because all three of its moves are traps
the next vendor would walk into independently:

- **Three new vtable slots** (`begin_navigation` / `get_navigation` /
  `end_navigation`) — a session-ownership protocol sitting next to the
  arbiter, with its own begin/end lifecycle, no presence gate and no
  `generation_id`. Two ownership protocols in one process disagree
  eventually, and the one without arbitration is the one that loses
  silently: nothing ranks a second claimant, and nothing hands the rig back
  when hardware is unplugged mid-drag.
- **Rebinding `set_pose_source`** from a runtime-side adapter — a one-shot
  display-plug-in hook repurposed as a live ownership channel. It makes
  every display vendor's contract grow an input obligation it should never
  carry (the argument against option 1 at the top of this ADR, recurring),
  and it still has no answer for "two providers, one rig".
- **The provider pre-cancelling the rig delta.** To keep its hands landing
  in the right place while it drove the camera, the provider composed the
  *inverse* of its own navigation into the controller poses it published.
  This is the *Amendment 2* "applied twice" trap seen from the other end:
  the runtime composes `rig_now ∘ inv(rig_initial)` onto every provider
  device, so a provider that pre-compensates is subtracting a transform the
  runtime is about to add. It looks correct for exactly as long as both
  sides agree about a number neither of them owns, and it fails invisibly —
  as drift, not as an error.

The shape of the fix was already in the tree. Navigation should be the same
kind of thing the hands are.

### Decision

1. **The rig is a role, arbitrated exactly like the hands.** A provider that
   can navigate creates ONE additional device of type
   `XRT_DEVICE_TYPE_NAVIGATION`, carrying `XRT_INPUT_GENERIC_NAVIGATION_POSE`
   and optionally `XRT_INPUT_GENERIC_NAVIGATION_RECENTER`. Its controllers
   stay controllers. `xrt_system_roles::rig` is then the index of the
   navigation device belonging to the highest-priority (lowest ProbeOrder)
   candidate that has one and reports `PRESENT` — the same walk, the same
   ~250 ms presence cache, the same `generation_id`, the same IPC
   forwarding, in `target_input_arbiter.c`.

   **The floor is an absence, not a candidate.** The fly camera supplies no
   navigation device, so `rig == -1` does not mean "no rig": it means *the
   runtime's own fly camera holds it*. That is the state every box without a
   navigating provider is in, and the state an unplug falls back to, with no
   separate teardown path to get wrong.

2. **A runtime-owned composer — not the provider — is the head's pose
   source.** The builder creates one `xrt_device` whose
   `XRT_INPUT_GENERIC_HEAD_POSE` is the rig pose `rig(t)`, and binds *it*
   through the existing `set_pose_source` hook in place of the fly camera.
   The display-plug-in contract is untouched — this is the same one hook it
   always had — and the composer is not in `xrt_system_devices::xdevs` and
   holds no role of its own.

   While the role sits on the floor the composer is a pass-through and the
   head's pose is byte-for-byte what it was before this amendment. While a
   provider holds it:

   - **Alignment.** At an epoch `h` the runtime computes one rigid transform
     `T_world_F = rig(h) ∘ inv(N(h))` — world ← the provider's own
     navigation frame — and thereafter `rig(t) = T_world_F ∘ N(t)`.
     Equivalently `rig(t) = rig(h) ∘ inv(N(h)) ∘ N(t)`: a delta taken in the
     provider's frame and applied in the rig's local coordinates. A
     non-identity `N(h)` (the provider's frame origin is private and
     arbitrary) is absorbed into the alignment, and a provider-local step —
     `N → N ∘ T(0,0,-1)` — moves the rig along its **own** forward, which is
     what a drag has to mean.
   - **Epochs.** Exactly three: the rig **holder** changes; `N` transitions
     invalid → valid; a newer recenter timestamp arrives. Deliberately *not*
     every `generation_id` bump — hand-role churn (an optical tracker
     unplugged, a controller hotplugged) shares that counter, and re-aligning
     on it would swallow whatever navigation step happened in the same poll.
   - **Continuity is an invariant, not a convention.** At a handover, at an
     invalid → valid transition and at any non-recenter re-alignment the
     first composed pose is *exactly* the last one returned, because
     `T_world_F ∘ N = (rig_last ∘ inv(N)) ∘ N`. While `N` is invalid the rig
     holds its last pose rather than snapping. There is one deliberate jump
     in the whole design, and it is the recenter.
   - **Recenter is durable, not a pulse.** `NAVIGATION_RECENTER` is a
     level-with-timestamp boolean: value `true`, timestamp = the moment of
     the most recent reset, never cleared. The composer keeps the last
     consumed timestamp and acts on `timestamp > last_consumed`. This is
     forced by the action system, not chosen for elegance: `xrSyncActions`
     sweeps `update_inputs` over **every** device (and so do the two IPC
     server paths), so a one-update pulse can be consumed by action sync
     before the composer ever polls, and the recenter would simply never
     happen — intermittently, and only on some paths. With a durable level,
     how many `update_inputs` calls land in between is irrelevant, and two
     resets between polls collapse to one (a recenter is idempotent).
   - **The recenter target is `rig_initial`** — the rig pose at system
     build, "home" — after which the runtime re-aligns there. Hands follow,
     which is correct and is exactly what *Amendment 2* says: a recenter is
     voluntary motion.
   - **Exclusivity.** The role holder is the only navigation source.
     WASD / mouse-look act **only** while the fly camera holds the role;
     while a provider holds it the fly camera is not read at all, and it is
     re-seeded at the current rig on handback so it continues from there
     instead of from wherever its own integrator sat while unread.

3. **A rig-local frame that removes the runtime's constants from the
   provider.** A provider that navigates publishes its controllers and joints
   with `tracking_origin->type = XRT_TRACKING_TYPE_RIG_LOCAL`: poses relative
   to the **display plane** — origin at the display centre, +X right, +Y up,
   +Z toward the viewer, metres. The builder anchors such an origin at
   `rig_initial`, so the *Amendment 2* delta collapses to

   ```
   world = rig(t) ∘ inv(rig_initial) ∘ rig_initial ∘ L = rig(t) ∘ L
   ```

   and the provider needs to know neither the standing height nor its own
   mount offset in stage space. A solver that already produces product poses
   `C_W` in its own navigated world publishes `L = inv(P(t)) ∘ C_W` next to
   `N(t) = P(t)`, and the single alignment maps the whole product world at
   once — no provider-side reference frame, no runtime rig knowledge.
   `XRT_TRACKING_TYPE_OTHER` / `_NONE` origins keep today's stage-anchored
   behaviour with their mount offsets intact, so no existing provider
   changes.

4. **The host iface becomes real storage, plus nominal display geometry.**
   Both loader paths used to hand `xrtInputPluginNegotiate` a **stack-local**
   host iface, so a provider that retained the pointer — a reasonable thing
   to do, and what the first navigating provider did — read dead stack the
   moment negotiate returned. There is now one persistent host iface per
   process, shared by every provider in it, and its first real callback is
   `get_display_geometry`: the panel size and the **nominal** viewer
   position, cached from the display plug-in's display info before any
   provider creates devices. Nominal is the whole point — it is geometry for
   a solver (how big the working volume is, where the plane sits), never a
   head pose and never the tracked eyes. Pointer **lifetime** and data
   **readiness** are different questions, so a call made too early gets its
   own result code and leaves the caller's struct untouched, rather than
   being confused with "this runtime has no geometry to give".

### Consequences

- **What a vendor does to navigate:** create one `NAVIGATION` device;
  answer `NAVIGATION_POSE` with the absolute pose of the rig in your own
  frame, un-parallaxed; clear that pose's validity bits to mean "hold the
  rig"; publish a durable recenter timestamp if you have a reset gesture;
  mark your controllers `RIG_LOCAL`. That is the entire surface. There is no
  session to open, no start epoch handed to you, and no initial rig to
  reason about.
- **What a vendor must never do:** compose navigation into the poses it
  publishes (it will be applied twice — the same rule *Amendment 2* states,
  and the rig role is precisely what makes breaking it tempting); report a
  delta, a viewer pose, or an eye-tracked pose as `NAVIGATION_POSE`; or use
  validity as a presence signal and presence as a validity signal.
  **Presence is transport, validity is authority**: a plugged-in provider
  with nothing to say keeps the role and clears validity, while a provider
  that reports `ABSENT` because it momentarily lost optical lock hands the
  rig to the fly camera and takes it back a frame later, which is visible.
- **No gesture policy enters the runtime.** Thresholds, momentum, rest
  detection, arm-stretch mapping, which button starts a drag — all of it
  stays in the provider. The runtime owns alignment, continuity, recenter
  and composition, and nothing else. Symmetrically, nothing vendor-specific
  entered the runtime for this: the first consumer and the second plug in
  through the same four things above.
- **Eye-tracked parallax still never reaches `rig(t)`.** The composer answers
  the head *device* pose; eye tracking lands later, at view-pose level. That
  is what keeps *Amendment 2*'s divergence from HMD semantics free rather
  than filtered.
- **Under a workspace controller, recentering is a leased action.** v1 is
  native / standalone: the composer and the role live once per system, in
  the service when there is one. Arbitrating *which client* may recenter the
  shared rig is [ADR-035](ADR-035-service-owned-arbitration-single-pipeline-isolated-satellites.md)
  D2's "space origin / recenter" lease, and is the follow-up — a background
  app must not be able to move everyone's camera.
- **Alignment state is piecewise-constant, with no history.** A head query
  for a timestamp *before* a recenter, issued after that recenter has
  aligned, composes with the current alignment. Correcting it would mean
  keeping an alignment timeline for the sake of queries nobody makes in
  anger; this is documented instead.

Alternatives rejected along the way, beyond the prototype above:

- **The runtime implements grab-drag itself**, from a grip button plus a
  controller pose. It needs nothing new on the ABI, and it is wrong for the
  same reason the vtable slots were: it makes the runtime the author of a
  gesture policy — where the drag anchors, what happens at arm's length,
  when a hand at rest stops driving — that only the vendor's solver has the
  signals to get right, and it hard-codes one interaction for every future
  input device.
- **A navigation *delta* input** instead of an absolute pose. It removes the
  alignment step, and with it every property that makes handover safe:
  deltas cannot be resampled at a requested timestamp, cannot be dropped
  without accumulating error, and leave the runtime nothing to hold when
  tracking goes invalid.
- **Letting the provider own the head pose directly.** The shortest path,
  and the one that ends this ADR: parallax, the fly-camera fallback and the
  *Amendment 2* composition all live behind that pose.

## Amendment 5 — Hand roles are resolved per client; apps may express a provider preference (2026-10-17)

**Status:** Accepted (David, 2026-10-17; design reviewed by the inputs session). Implementation tracked
in the runtime issue linked from the spec; first test app: `displayxr-demo-mediaplayer`.

### What was wrong

Amendments 1–3 made every claiming provider resident and put every provider's devices in
`xsysd->xdevs`, but kept **one** rank table and **one** resolved `xrt_system_roles`: whichever
provider won a hand held it for the shell and for every app at once. That was a policy of the
arbiter, never a structural fact. The role query was already per client on both paths (an
in-process app owns its own arbiter instance; an IPC client's `system_devices_get_roles` lands in a
handler that has the client's state), and shared memory carries only the *static* hand-tracking
roles — the `XR_EXT_hand_tracking` gate. With several input providers installed (two hand trackers,
a gamepad, a controller feeder) the user could pick one default in the Dashboard and nothing else;
an app could not offer its user a choice, and a user could not pin one app to one provider.

### Decision

1. **Scope.** The controller roles (`left` / `right`) and the dynamic hand-tracking roles are
   resolved **per client** — the IPC connection, or the process for an in-process app. The rig
   (navigation) role and the head stay **runtime-wide**: the rig composer feeds the display
   processor's pose source, which is per display and shared by every app on that screen. The
   *static* hand-tracking roles stay per system; they only say whether `XR_EXT_hand_tracking`
   exists. The gamepad role (the gamepad provider amendment) is per client like the hands.
2. **Overlay, not a second table.** The arbiter keeps its ranked candidate list and presence
   walk; a client contributes at most one **preferred provider id per role family**
   (`CONTROLLERS`, `HAND_TRACKING`, `GAMEPAD`), which hoists that provider to the front of the
   walk **for that family and that client only, and only where the provider claims the
   family**. Every other family keeps the default walk, so pinning an app to a controllers-only
   provider never parks its hand tracking at -1 while an optical tracker is resident. Presence
   still gates everything: an absent pinned provider falls through exactly as an absent ranked
   one does.
3. **Precedence** (top wins): `InputProviders\Policy\Lock` (machine) → the **per-app pin** the
   user set (`HKCU\…\InputProviders\PerApp\<exe-basename>\PreferredPlugin`; POSIX
   `input-preferred-<exe-basename>` in the per-user manifest dir) → the app's **session request**
   → the user default (`input use <id>`, `PreferredPlugin`) → `ProbeOrder`. `DXR_INPUT_PROVIDERS=0`
   and `ForceQwerty` beat every pin, as today. The per-app key is the **executable basename
   resolved by the service from the peer process** (the in-process runtime reads its own), never
   `XrInstanceCreateInfo::applicationName`; it shares the per-title keyspace of #1381 so the
   Dashboard shows one per-app record.
4. **One monotonic generation per client**, seeded from the global generation and bumped whenever
   that client's resolved roles change (global re-rank, presence flip, its own overlay). The state
   tracker refreshes its role cache on strict `<`, so the counter must never go down. Resolved
   per-client roles are cached on the client state and recomputed only when its generation moves;
   `get_roles` stays O(candidates) and never runs on the presence poll thread.
5. **App surface — `XR_DXR_input_providers`.** Enumerate the resident providers (id, display
   name verbatim from the plug-in, families claimable, presence, `isCurrent` per family for this
   client, `isUserDefault`); set a preference per family on a session (`providerId` or empty =
   default) with a `persist` flag that writes the **same per-app record the Dashboard writes**, so
   an in-app selector and the Dashboard never disagree and the pin-vs-request order only matters
   for a non-persisted request; a providers-changed event. Rebinding rides
   `XrEventDataInteractionProfileChanged` unchanged. Apps show the strings; they never hardcode or
   recognise a vendor name. Enumeration ships first (a HUD "hands: <name>" hint), the setter second.
6. **Live holders are diagnostics.** The ADR-051 status snapshot and `input list --json` carry the
   per-client resolved holder per family, so the Dashboard shows who *holds* a role next to the pin.

### Consequences

- No preference set ⇒ bit-identical to Amendment 3: the overlay is empty and the walk is the
  default walk. The CTS lane is unaffected (it suppresses providers per process anyway).
- The handle-app qwerty skip (`oxr_input.c`, `has_external_window`) is a per-session policy above
  roles: pinning a handle app to qwerty still yields no controllers, and the spec says so.
- `xrGetSystemProperties` reads live roles before any session exists, so a later session request
  can change what it would have reported; documented, accepted.
- The shell is untouched: service-side input routing goes by window focus, never by device index.
- The trunk rule this generalises (ADR-054 decision 8): every class keeps all installed components
  resident; selection scope is per class — display processors per screen, conversion providers per
  task and per stream, input providers per role family and per client.

## Amendment 7 — RIG_LOCAL poses are relative to the app's virtual display plane (2026-11-03)

**Status:** Accepted (David, 2026-11-03, at the display; reverses the 2026-10-20 "window is a portal"
rule). A `RIG_LOCAL` pose `L` (§4b.4 of the spec: metres about the *physical* display centre) is now
read relative to the app's **virtual** display plane — its canvas, the window on the panel, mapped
through its `XR_DXR_view_rig` if it chains one (for a camera rig, the convergence plane): `L` is
taken as fractions of the physical display height `H_phys` and applied to the canvas, `p_canvas =
s · L` with `s = canvas height / H_phys`, origin at the **canvas centre**; joint radii and linear
velocities scale by `s` too (on top of a rig's own length scale), orientations do not. **Why:** a
hand that sits on the scene full screen must sit on it in a window, and its size must follow the
window — that is how the reference viewer app behaves, because it parents its hand-tracking rig to
its virtual display rig, and under the portal rule a window in a corner showed no hands at all.
**What changes:** external-window (`_handle` / `_texture`, engine plug-in) sessions, in the
action-space re-base (grip / aim, hand joints without a descriptor) and in spec-4 rig-scoped hand
joints alike, so one provider's hands and controllers keep agreeing. **What does not:** a
full-display canvas (`s = 1`, centred: bit-for-bit as before); sessions with no canvas of their own
(runtime-window `_hosted` / legacy, bridge relay); stage-anchored (`OTHER` / `NONE`) sources
everywhere — they are real-world tracked objects with mount offsets — and the provider contract
itself: providers keep publishing physical display-plane metres and never learn the window.

## Amendment 8 — A stylus is a first-class provider device: its profile, its hand, and a glass-registered frame (2026-11-15)

**Status:** Proposed (epic #2679). Additive: no existing provider, profile or session changes.

### What was missing

A 6-DoF tracked stylus is the natural tool for a 3D display — the panel is a surface you can touch
— but three things stopped a vendor from shipping one as an ordinary input provider:

1. **No profile.** Providers bind a profile that already exists in `bindings.json`, and none
   describes a pen (analog tip force, pen buttons, a tip pose, haptics). The public Khronos vendor
   extension `XR_LOGITECH_mx_ink_stylus_interaction` defines exactly that shape and was only present
   in the vendored headers.
2. **No honest hand for one device.** `XRT_DEVICE_TYPE_ANY_HAND_CONTROLLER` fills the LEFT hand
   first; that is right for an interchangeable pair and wrong for a single pen held by a
   right-handed user. A provider has no way to know the user's handedness.
3. **No physically registered frame.** Amendment 7 reads a `RIG_LOCAL` pose as fractions of the
   display height applied to the app's canvas. That is right for hands — they stay on the scene and
   resize with the window — and wrong for a pen: in a window, a pen tip touching the glass is drawn
   `s` times closer to the canvas centre than the pixel it touches.

### Decision

1. **The profile is wired, generically.** `XR_LOGITECH_mx_ink_stylus_interaction` is advertised
   (`XRT_FEATURE_OPENXR_INTERACTION_LOGITECH_MX_INK`, default ON — unlike the headset-controller
   profiles of #703, a 3D display's provider can serve it) and
   `/interaction_profiles/logitech/mx_ink_stylus_logitech` is in `bindings.json` with every path the
   extension defines on `/user/hand/left|right`, bound to `XRT_DEVICE_MX_INK_STYLUS`, the
   `XRT_INPUT_MX_INK_*` inputs and `XRT_OUTPUT_NAME_MX_INK_HAPTIC`. Any provider device can bind it;
   nothing in the runtime is specific to one vendor's hardware. Like every vendor profile it is
   refused unless the app enables its extension.
2. **A single tool takes the dominant hand.** `XRT_DEVICE_TYPE_DOMINANT_HAND_CONTROLLER` (appended)
   is resolved by the builder **in place** to RIGHT or LEFT before any role is read, from a
   **Handedness** class policy (`InputProviders\Policy\Handedness`, 0 = right, 1 = left, default
   right; the POSIX `handedness` file) read through the input loader like `EmulatedControllers`.
   Nothing downstream — arbiter, IPC, CLI, state tracker — sees the new value. The same answer is a
   host-iface slot, `get_handedness`, carved from `reserved[8]` (ADR-020: size and offsets unchanged,
   **API major stays 1**, no minor exists); its presence is how a provider learns DOMINANT is
   honoured. The other hand keeps its own Amendment 3 walk.
3. **A glass-registered frame.** `XRT_TRACKING_TYPE_RIG_LOCAL_PHYSICAL` (appended) has the
   `RIG_LOCAL` frame, anchoring and rig rule, so the provider contract is unchanged — physical
   display-plane metres. A session that owns its canvas reads it as a **physical point of the
   glass** instead of a canvas fraction: with no `XR_DXR_view_rig`, on the physical display plane
   unscaled (the frame of the raw display-plane eyes such sessions get); with a rig, rebased into the
   canvas like every eye and carried by the rig's **glass** mapping — the canvas scaled by
   `m2v = virtualDisplayHeight / canvas height` about the rig's canvas centre (Kooima Step 4; a
   camera rig's glass on its convergence plane). The pen is **screen-anchored**: it follows rig
   motion in a runtime-window session exactly as the screen does, and never follows eye-tracked
   parallax (Amendment 2 unchanged).
   "The rig" is the one the session's **views** were computed with: a chained `XR_DXR_view_rig`,
   or, for an unchained runtime-window session, the runtime's fly-camera rig (#595), whose default
   CAMERA mode makes the head device pose the camera and puts the glass on the convergence plane in
   front of it. (Corrected 2026-11-15: the first cut registered such a session's pen at the head
   device pose, which is the eye plane in CAMERA mode.)

### Why these shapes

- **A new tracking type rather than a flag on RIG_LOCAL.** The origin type is already the per-device
  frame selector, it already crosses IPC verbatim (`ipc_shared_tracking_origin::type`), and a provider
  sets it once. A flag would have needed a new field on a struct providers allocate.
- **Glass scale, not the eye scale.** A display rig scales eyes by `perspectiveFactor · m2v` but the
  screen by `m2v` alone. A pen's job is the screen: on the glass the frame is exact for every
  `perspectiveFactor`; off the glass it equals the eyes' mapping whenever the factor is 1, and no
  single point can satisfy both eyes otherwise.
- **Hand joints stay canvas-relative.** Amendment 7's reasons still hold for hands; a provider that
  publishes both a pen and hands uses one origin per frame.
- **The profile is the existing Khronos one.** Apps and engines already written against it get a pen
  with no DisplayXR-specific code; a DisplayXR-specific stylus profile would fragment that.

### Consequences

- Engine plug-ins still have to surface OpenXR actions for any provider device to reach an engine
  app (epic #2679 items); native OpenXR apps get the stylus now.
- A provider built against these headers and run on an older runtime finds no stylus profile and no
  DOMINANT resolution there. `XRT_INPUT_PLUGIN_HAS_STYLUS` only says what the provider was
  compiled against; at run time `get_handedness == NULL` (or a `struct_size` that does not cover
  it) is what tells it so.
- Handedness is read at system build; a change applies to the next one.
- Pinned by `tests_view_rig_point` (`[rig_local_physical]`), `tests_input_handedness`,
  `tests_input_host_geometry` and `tests_oxr_view_space` (`[stylus_profile]`: every path binds with
  the extension enabled; the profile is refused without it). Spec: input-provider-discovery.md §4
  item 7, §4b.4a, §4b.6; reference: `docs/reference/xrt_input_plugin_iface.md`.

## Amendment 9 — An app may ask its own view rig to follow navigation (2026-12-06)

**Status:** **Accepted** (David, 2026-12-08: the owner's answers to the open questions are
recorded in *Owner decisions* below). Implemented with #2973 / #2978: `XR_DXR_view_rig` spec 6,
`XrViewRigFollowDXR`. It is numbered 9 because Amendment 8 is the last one (this ADR has no
Amendment 6). The spec text is `XR_DXR_view_rig.md` §5.

### Terms

- **Rig.** The runtime's virtual camera: the pose that the runtime's own fly camera (WASD and
  mouse-look) or a navigating input provider moves through the world. It is the head device's
  pose, `rig(t)`, produced by the **rig composer** (`target_rig_composer.c`, Amendment 4).
- **Navigation pose.** What a provider's `XRT_DEVICE_TYPE_NAVIGATION` device publishes, `N(t)`:
  the absolute rig pose in the provider's own frame (`input-provider-discovery.md` §4b.3). The
  composer turns it into `rig(t)`, and owns alignment, continuity and recenter.
- **View-rig descriptor.** The `XrDisplayRigDXR` or `XrCameraRigDXR` an app chains on
  `XrViewLocateInfo::next` (`XR_DXR_view_rig`). Its `pose` is the app's virtual display plane (a
  display rig) or its camera (a camera rig), in the app's own world.
- **Travelled rig.** `L(t) = inv(rig_initial) ∘ rig(t)`: how far the rig has moved and turned
  since the system was built, in the rig's own starting frame. `rig_initial` is the composer's
  "home", the pose a recenter returns to, so right after a recenter `L` is the identity.

### What was missing

Navigation moves only the sessions whose display plane **is** the head device pose:
runtime-window (`_hosted`, legacy) sessions, and the IPC clients the service treats the same
way. A session that chains a view-rig descriptor has its declared pose **replace** the head pose:
in-process in `oxr_session.c` (the `rig_active` block right after the `world_head` read), and in
the service in `ipc_server_handler.c` (the `rig_display || rig_camera` substitution in
`ipc_try_get_sr_view_poses`, and the `rig_any` substitution in `ipc_try_get_oop_view_poses`).
External-window sessions without a descriptor get display-local eyes and never read the rig.

So the rig cannot move a modern extension app, or a DisplayXR Browser page, which chains a
descriptor on every locate from `XRDisplayLayer.setViewRig`. This was confirmed end to end after
#2971 (the `net_input` NAV message): with a navigation feeder running, a legacy hosted Metal cube
turns, while `cube_hosted_metal_macos`, which chains `XR_DXR_view_rig`, does not.

The motivating use is a **spectator view**: a 3D panel shows a scene from the head pose of a
person wearing video glasses, so the panel's camera follows that person's head, for any app. A
navigating provider can already publish that head pose as `N(t)`. What is missing is a way for
an app, and a web page in particular, to say "move my camera with the rig".

### Decision

1. **Opt-in, per locate.** A new struct, `XrViewRigFollowDXR`, may be chained next to the
   view-rig descriptor. Its flag bit `XR_VIEW_RIG_FOLLOW_NAVIGATION_BIT_DXR` asks the runtime to
   compose the travelled rig onto the declared pose. With the struct absent, or the bit clear,
   behaviour is bit-identical to today. The flag is read on every locate, so it is per client, per
   session and per zone by construction: an app that does not set it is never moved.
2. **Composition order: the travelled rig acts in the descriptor's own frame.**
   `P' = P ∘ S_k(L(t))`. `P` is the declared pose, and `S_k` scales the translation of `L` from
   metres into the app's units by the rig's own length scale `k` (display rig:
   `virtualDisplayHeight / canvas height`; camera rig: `metersToVirtual`). Rotation is not
   scaled. A turn of the rig turns the app's plane or camera about **its own origin**, and a step
   along the rig's forward moves it along **its own** forward. That is how the composer's output
   already moves the display plane of a hosted session, so a hosted app and a following app turn
   alike.
3. **The source is the rig composer, not the head pose and not the space overseer.** The runtime
   reads `rig(t)` and `rig_initial` from the composer, at the locate's display time, through a
   runtime-internal interface (`xrt/xrt_rig_travel.h`, hung off `xrt_system_devices::rig_travel`;
   the composer implements it, `t_rig_composer_get_travel`). If the process has no composer (no
   fly camera and no navigation device), `L` is the identity and the flag does nothing; the
   runtime logs that once per session. A display plug-in without `set_pose_source` no longer
   means "no composer": see decision 8.
4. **Where it is applied.** In-process: in `oxr_session.c`, where the descriptor pose replaces
   the head pose. In service mode: in the service, where the wire pose replaces the head pose
   (both server paths), because the composer and `rig_initial` live there. The wire struct
   `ipc_view_rig_info` gains one appended flags field. The reply `ipc_info_locate_views_rig`
   returns the travelled rig it used, so the client places rig-scoped hand joints (#2189) and
   `RIG_LOCAL` planes (Amendment 7) on the same composed pose as the views. One pure helper,
   `auxiliary/math/m_view_rig_follow.{h,c}` (pinned by `tests_view_rig_follow`), does the
   composition on both sides. One exception to "the service composes": a service-mode window
   split across screens (ADR-047 Amendment 3) is framed by the client, segment by segment, and
   never takes the rig call. For those locates the client fetches the service's `L` with one
   extra message (`session_get_rig_travel`, once per display time, only with the bit set) and
   composes it with each segment's own scale, the window's `m2v`, so the travel meets at the
   seams. The service still decides whether there is anything to follow (its kill switch, its
   composer, a workspace override). Rejected alternative: leaving segmented service-mode windows
   unfollowed in v1. The fix is one small message, while the gap would have been a silent
   per-configuration difference: the same app follows on one screen and stops following when its
   window is dragged across two.
   The travel a view locate used is published for hand joints in the same critical section as
   that locate's canvas and plane, and read with them in one critical section, so joints never
   mix two locates' geometry.
5. **The rig stays runtime-wide.** This amendment does not make the rig per client. There is still
   one composer per process (per `xrt_system_devices`), and the navigation role is still
   arbitrated system-wide (Amendment 4; #2181 keeps rig and head runtime-wide). Only the choice
   *to follow* the rig is per client.
6. **Kill switch: a persisted setting.** `DXR_VIEW_RIG_FOLLOW_NAV`, default on, is a managed
   runtime setting (`auxiliary/util/u_setting.c`'s allow-list): `displayxr-cli perf set
   DXR_VIEW_RIG_FOLLOW_NAV 0` writes it to the per-user settings file (the Dashboard drives the
   same verb), an HKLM machine default works on Windows, and the environment variable of the same
   name still wins, as for every managed name. `0` makes the runtime ignore the bit (one WARN per
   process). It is read once, in the process that applies the flag: the app in-process, the
   service for IPC clients. The default is on because the bit does nothing unless an app sets it.
7. **A workspace override wins.** When a workspace controller imposes a rig with
   `xrSetWorkspaceViewRigDXR`, the client's follow bit is ignored for that locate, because the
   controller owns view geometry. The override itself does not follow (v1).
8. **The composer is created without the `set_pose_source` hook.** The builder now creates the
   rig composer whenever the process has a fly camera (qwerty) or a navigation device, whether or
   not the active display plug-in implements `set_pose_source`, and binds it as the head's pose
   source only when it does. Why, from the code: the composer is self-contained (it reads the
   qwerty HMD, the roles and the navigation device; it needs nothing from the head except a seed
   pose), it is already polled concurrently by several callers (#962 made the fly camera
   integrate by elapsed time, so an extra poll per locate moves nothing faster), and without the
   hook nothing else would read it, so creating it changes no existing path. Without the hook
   hosted apps still do not navigate (nothing changes for them), but an app that asks to follow
   does follow, which is exactly the case the first risk below describes (a display plug-in that
   owns its head pose). One WARN at system build says the composer serves followers only.

### Alternatives rejected

- **A per-client rig pin** (an Amendment-5-style "rig scope" setting per app: follow, or stay on
  the fly camera). It needs two state machines in the shared composer, a per-client choice at
  every consumer of the head pose, and a per-session correction of the overseer's shared
  rig-delta space. It is several times larger, and it does nothing for a page or an
  external-window app, because those never consume the rig. It would only help a legacy hosted
  app that must *not* follow while sharing a service with one that does. Revisit it if that case
  appears.
- **Compose with the world-frame delta, `D(t) ∘ P` with `D = rig(t) ∘ inv(rig_initial)`.** That
  is the delta the space overseer applies to rig-relative devices, which live in the runtime's
  world. A declared pose lives in the app's world. Multiplying on the left turns `P` about the
  runtime's tracking origin instead of about the app's camera, adds metres to app units, and gives
  a different answer for each locate space. `P ∘ L` does not depend on the locate space: a change
  of base multiplies on the left and commutes with it.
- **Compose the provider's raw pose, `P ∘ N(t)`.** `N`'s origin is private to the provider and
  arbitrary. It would lose the composer's alignment, continuity and recenter, and would ignore
  the fly camera and every handover.
- **Read the travelled rig from the space overseer.** The overseer arms its rig source only when
  rig-relative devices exist (`u_builders.c`, gated on `rig_relative_count > 0`). A
  navigation-only provider, such as `net_input` with `NAVIGATION=1` (which publishes no
  controllers), leaves it unarmed. The overseer also reads the head pose, which carries the first
  risk below.
- **Let the web SDK compose the pose in JavaScript.** The browser would first need to read the
  rig, which it cannot do today, and the result would arrive one frame late (`setViewRig` is read
  at pull time). Composing at the locate adds no latency and serves native apps too.
- **A per-screen rig.** ADR-047 keeps one head device per system. A per-screen rig needs a
  per-screen composer and a reliable session-to-screen binding. It is the largest change of all.

### Consequences

- **Apps.** Following is a deliberate, per-locate choice. An app that also moves its own camera
  from the same keys as the fly camera will move twice while the fly camera holds the rig. It
  should not set the bit (owner decision 1: the fly camera counts as navigation).
- **Pages.** The browser passes a new `followNavigation` member of the SDK's view-rig init through
  to the struct. No page changes unless it opts in.
- **Engine plug-ins.** Unity and Unreal need a header re-sync and a user-facing toggle only if they
  expose the feature. Nothing breaks if they do not, because no existing struct changes.
- **Hosted apps are unchanged.** They already follow the rig. A legacy hosted app in the same
  process as a following app still turns; stopping that is the per-client pin rejected above.
- **Recenter** returns every follower to its own declared pose (`L` is the identity), with the one
  deliberate jump the composer already makes. Arbitrating *which client* may recenter the shared
  rig is still ADR-035 D2's lease, as Amendment 4 noted.
- **Doc fix.** `XR_DXR_input_providers.md` §2 said the head pose and the rig are shared by every
  app "on a display". The code shares them per process (one composer per `xrt_system_devices`, so
  every IPC client of one service shares one rig). Corrected in the same change as this amendment.

### Owner decisions (2026-12-08)

David's answers to the open questions below ("go with your recommendations"):

1. **The fly camera counts as navigation.** A follower follows the rig as composed, WASD and
   mouse-look included: one definition, continuous across handovers, the same as hosted apps.
2. **A display rig pivots about the centre of the glass** (the display plane origin), as a hosted
   app turns. No pivot bit.
3. **No rotation-only bit.** Translation is scaled by the rig's own length scale. Input providers
   already limit what they publish (a provider can be set to rotation-only or yaw-only, for
   example a `ROTATION=yaw` setting), so the limit belongs to the provider, not the app.
4. **A workspace override wins**, and does not follow in v1 (decision 7).
5. **No report-back in v1.** The runtime does not tell the app whether it applied the follow.
   Left as future work (`XR_DXR_view_rig.md` §5.12).
6. **The kill switch is a persisted setting** (decision 6), default on.
7. **The composer is created without the hook** (decision 8).

The questions as they were put:

1. **The fly camera.** Should a follower follow the rig *as composed*, WASD and mouse-look
   included (recommended: one definition, continuous across handovers, the same as hosted apps)?
   Or only while a navigating provider holds the role (identity otherwise, which jumps at every
   handover unless the last delta is held)?
2. **The pivot of a display rig.** `P ∘ L` turns a display rig about its glass centre, as a hosted
   app turns. For a spectator view a pivot at the nominal viewer may look more natural. Keep the
   glass (recommended, consistent), or add a pivot bit later?
3. **Translation.** Scale it by the rig's own length scale (recommended), or also offer a
   rotation-only bit? A spectator view may want rotation only, so the panel does not drift with
   the wearer's posture.
4. **Workspace override.** Should `xrSetWorkspaceViewRigDXR` accept the follow struct on its own
   descriptor, so a controller can make a whole workspace follow?
5. **Reporting back.** Should the runtime tell the app whether it applied the follow (for example
   a state struct on `XrViewState::next`), so a page can show "following" and an app can tell an
   old runtime apart from "no navigation present"?
6. **Form of the kill switch.** An environment variable as specified here, or a persisted runtime
   setting? The repo prefers registry or settings gates to environment variables for anything a
   user may need to change.
7. **A composer without the hook.** Should the builder create the composer whenever a navigation
   device exists, even when the active display plug-in lacks `set_pose_source`, so a follower
   still follows on such a display?

### Risks

- **A display plug-in that owns the head pose.** If a video-glasses display plug-in reports the
  glasses' head rotation as its head device's `HEAD_POSE` and ignores the bound pose source, rig
  binding in that process goes dead: hosted apps stop navigating, and every rig-relative
  controller and hand follows head rotation (which breaks Amendment 2). Reading the composer
  directly keeps a follower working in that case, but nothing here repairs the hosted path. And in
  a service whose active display plug-in is the glasses one, the panel's clients share that
  plug-in's head.
- **The rig is shared.** Navigation and recenter move every follower and every hosted app in the
  same process. In a service, that is every client.
- **Double motion** for an app that drives its camera from the same input as the fly camera (owner
  decision 1 includes the fly camera; such an app should not set the bit).
- **A resize rescales travel.** A display rig's `k` uses the canvas height, so resizing a window
  rescales the travelled translation along with the scene. That is right for the portal model,
  but visible.
- **Hands lag the camera** if joints or `RIG_LOCAL` planes are not placed with the same composed
  pose as the views. The reply carries the delta used for this reason, and the tests must pin it.
- **A silent no-op on an older runtime.** Runtimes ignore unknown chained structs, so an app must
  gate on `XR_DXR_view_rig` spec version 6 or later.
- **The kill switch in the wrong process.** For IPC clients only the service's value counts. As a
  persisted setting it reaches the service through the settings file, but an environment
  variable set on a client still does not (the usual service-environment trap).
- **A display plug-in that turns the eyes with head rotation, plus a navigation provider, in one
  process.** A display plug-in that already turns its eyes with the wearer's head rotation (a
  video-glasses display processor does this itself), sitting in the same process as a navigation
  provider that publishes that same head pose as the rig, would see the rotation applied twice:
  once by the display plug-in, once by the follow. The supported set-up is one process per
  display: the glasses' own process for the glasses, a different process (or the service) for
  the 3D panel whose app follows. Having the follow stand down by itself when the process's own
  display plug-in already applies head rotation is future work.
