# ES2 Co-op — running findings & log

## State (2026-08-20): 2-player co-op with own ships, shared combat, world state and jumps

### Validation re-run (2026-08-20, fresh build): 23/23
Rebuilt from source and redeployed, then `scripts/coop-session.sh --kill` + `verify.py --travel`:
all 21 checks pass. Session came up clean (host ListenServer, clientConnections=1, 2 PCs each
with a pawn; client netmode=Client in the same world). Co-op jump host->S01L01 with the client
auto-following verified live. Screenshots in `run/shots/coop-live-*.png` show each player flying
its own distinct ship (green Sentinel host / red interceptor client) in the same location.

One harness flake fixed: the `shipdata stash` check sampled once right after connect, before the
client's ~25 KB loadout stream (54 reliable-RPC chunks, up to ~1 min) had arrived — it now polls.
The loadout itself was always correct (client's own ship armed locally, `applied=1`).

Bring up:  `scripts/coop-session.sh --kill`   (add `--steam` to host over Steam P2P)
Check it:  `python3 scripts/verify.py --travel`   → **21/21 checks pass** (19 without `--travel`)

### Working
| Area | What it does |
|---|---|
| Session | host `listen`, client `connect`, HELLO/WELCOME handshake, 4-slot player registry |
| Ship movement | owning client is authoritative (host clears `bReplicateMovement`), host mirrors with dead-reckoning and relays to other clients. No rubberbanding. |
| Per-player loadout | each client streams its own ship (`FShipDataState` → engine text, ~25 KB) and the host substitutes the spawner's single `GetCurrentShip()` call. Proven by rewriting a weapon id in the client's own blob. |
| Client's own ship, locally | a client builds its **own** weapons, devices and consumables through the vanilla component path. ES2 gates all three on `ShipData.Inventory` being non-null and nothing else, so filling ShipData from the client's own `UPlayerData` *before* `PostInitializeComponents` is enough — no authority check is involved anywhere in that chain. |
| Combat | client forwards fire intent; the host presses the trigger on that player's server-side controller, so shots/damage/kills happen in the authoritative simulation. A client never applies damage itself (`ApplyESPointDamage` no-oped in the client role). |
| Enemies you can see shooting | NPC AI runs only on the host and ES2 replicates none of it, so enemies looked inert to a client. The host mirrors weapon trigger *transitions* keyed by `FNetGUIDCache` NetGUID; each side resolves its own copy of the actor and calls the real `StartFire`/`StopFire`. |
| Client authority | measured: a client has 0 AIControllers and 0 authoritative pawns; UE already suppresses this. Spawn census + guard exist as a safety net. |
| Missions | host observes `UMissionLib::UpdateTaskInPlayerData` (dirty-diffed, allocation-free hot path) plus the two writers it cannot see — `UPlayerData::OnMissionCompleted` and `ChangeTrackedMission_Internal`. Client writes its own `FTaskSaveGameData` and refreshes indicators. |
| Dialog | mirrored from the in-game `UDialogManager` singleton only (menu chatter filtered) |
| Loot | instanced: the host announces each drop, every client spawns its own local pickup and collects it into its own `UPlayerData`. Nobody can steal a partner's drop. |
| XP / attribution | every "who is the player?" accessor funnels into `GetPlayerController(world, 0)`, which is always the host. Kills are now scoped to the causing player, that accessor is shimmed for the duration, and `AddXP` is redirected to the earning client. |
| Death | game-over is 100% Blueprint and game-mode-side. The game-over pawn is never possessed (hard veto on `AController::Possess`), the player is respawned in their own ship with hull/shield restored, and `LoadGame`/`ReturnToMainMenu` are blocked while a session is live (host: only while another player is connected; client: `LoadGame` always). |
| Travel | `goto <LocationID>` runs ES2's real `ChangeLocation`; the host re-listens on the far side and clients auto-reconnect. World origin shifting forced off (it desynced all absolute coordinates). |
| Steam P2P | `SteamNetDriver` verified live with `bIsPassthrough=0` (real P2P). The accept gate ES2 leaves shut (`GetNumSessions()<=0`) is forced open while hosting. `steam` self-checks the whole path and prints the join address. |
| Capacity | 4, set by the mod on every map (GameSession default 16); `maxplayers 1-4` lowers it |

### Hard-won gotchas (each cost a crash or a silent failure)
- **A client never empties ES2's widget stacks.** They live in the game instance and are cleared by
  `AESGameModeBase::EndPlay`, which a client does not have; `DestroyAllWidgets` then calls through a dead weak pointer.
  `authority.cpp` drops dead entries first. This is also the "test-method trap" crash described under LAN/Steam below.
- **Ordinary stations dock in place.** `ADockableStation::PlayerConfirmDocking` plays a landing and opens the menu in
  the same map, so nobody leaves the session; launch with `CloseMenu` on its `MenuWidget` (`TriggerUndockAnimation` alone
  leaves `bIsMovementBlocked` set). The `Cinematics` map described as docking further down is `OpenCinematicMap`.
- **An attached actor's `ReplicatedMovement` is stale.** UE replicates `AttachmentReplication` instead, so
  `NpcFollowTick` must leave attached ships alone (it dragged the docked host ship back out).
- **ES2 calls `DisableMovement` on the controller at death and never undoes it** (single-player loads a save).
  `bIsMovementBlocked` makes `InputStartFire*` return early, so a respawned player flew but could not shoot while
  `fireApplied` kept counting. `respawn.cpp` calls `EnableMovement`. A counter of routed presses is not proof of a shot.
- **UE 5.6.1 build 25503461: HUD markers need a game mode.** `UHUDMarkerDefaultWidget::RegisterForAsync`,
  `UnregisterForAsync` and `TickAsyncMaybe` read `AESGameModeBase::HudMarkerOptimization` without a null check,
  which killed every client at its first marker. `authority.cpp` does that work on the game thread when there is
  no game mode (`uiwatch` prints the counters). Only skipping the calls would leave client markers frozen.
- **The same build has no Steam net driver** (`USteamNetDriver`, `FSocketSubsystemSteam` are gone from the PDB), so
  `steamp2p::kHasTransport` is false. The Steam P2P sections below describe the old build.
- **The pinned test save gets rotated away by autosaves**, and so do the player's own: back up `SaveGames` first.
- **Correct for desync, never aim FOR the player.** The first version of the aim fix replaced the
  client's focus point with the host's copy of the target's position. That hits — and turns every shot
  into a guided one: you could fire well beside an enemy and still kill it. The client now also reports
  where IT sees that target, and the host shifts the player's own aim point by the difference. Aiming
  dead-on hits; aiming beside it misses by exactly as much as the player missed by.
- **ES2 replicates no hitpoint state, so enemies look untouched on a client.** The host reports each
  NPC's hull/shield/armour, but only when it changes (a fight is then a handful of messages, not a stream
  per enemy). Applied through `SetCurrentHitpointsWithRatio` like the player values, so the bars move.
- **An NPC dying is invisible on a client** — the host runs the death Blueprint that spawns the
  explosion, the client just has the actor replicated away, so enemies blink out. The host announces the
  death as the hull reaches zero, deliberately BEFORE the actor is destroyed so the client can still
  resolve the NetGUID, and the client calls `Die` on its own copy. `Die` is a BlueprintNativeEvent whose
  Blueprint half carries the FX, and calling it client-side was verified not to hit the null-GameMode
  crash path.

- **NPC proxies are driven from `AActor::ReplicatedMovement`, not left to local physics.** They replicate
  with bRepPhysics, so a client integrates their physics between updates and lurches on every correction.
  Three things did NOT work: raising `NetServerMaxTickRate` from 30 (no effect; bandwidth was never the
  limit at MaxClientRate 100000 and cull distance 1e30); hooking
  `AActor::PostNetReceiveLocationAndRotation` and `PostNetReceivePhysicState` (neither ever fires — UE5
  applies physics replication through its own path); and absorbing outlier steps per tick (strictly worse,
  the body keeps simulating underneath so corrections stack). What works is following the authoritative
  state directly with the same interpolate-and-extrapolate used for remote player pawns.
  `ReplicatedMovement` was verified fresh on the client and tracks the host closely.
- **Measure fidelity, not step size, and never across machines.** Two console round-trips are tens of ms
  apart; at ~10000 uu/s that skew is worth hundreds of units — the size of the effect — so every
  cross-machine position number is noise. Per-frame step size is also misleading: an actor that lags shows
  SMALLER steps without being smoother. The metric that reproduces is deviation of the displayed position
  from that actor's own `ReplicatedMovement`, both read in the SAME tick (`jitter <guid> [sec]`): two
  independent "off" runs agreed at 589/602 uu mean and 1514/1251 uu worst, against 523 uu mean and 960 uu
  worst with following on. The smoothness (jerk) difference stayed inside run-to-run noise — do not claim
  it.
- **Never compare a host reading with a client reading through two console calls.** They are tens of ms
  apart; at ~10000 uu/s that skew is worth hundreds of units, the same size as what is being measured.
  Every cross-machine position number taken that way is noise — measure per-frame on one machine instead.

- **Never aim a networked shot at a world point.** A client's copy of a moving NPC trails the host's by
  the network latency — measured 574-3100 uu at ~10000 uu/s, many ship-lengths. Firing along a ray to
  where the CLIENT saw the ship misses on the host every time, which is exactly why a client could kill a
  stationary turret but never a moving ship. When the host knows which actor the player is on (synced
  auto-aim / lock target) it aims at where IT has that actor; the reported point is only the fallback for
  empty space.
- **A client regenerates its own shield.** `UShieldComponent::TickRegeneration` has no authority check, so
  local regen races the host's authoritative value and the bar visibly saws. Blocked on clients — the host
  is the only thing that should move hitpoints there. Verified tracking: host 0.306/0.355/0.400/0.454,
  client 0.300/0.355/0.393/0.433, monotonic, no oscillation.
- **Mod traffic on the reliable channel starves actor replication.** Streaming aim at 20 Hz plus six NPC
  aims at 10 Hz measurably worsened NPC position error: mean 1016 uu with it on versus 660 uu with it off.
  Aim is now 20 Hz only while the trigger is down, 4 Hz idle, and NPC aim 6 Hz / 4 per tick — mean error
  574 uu. Budget this channel: it also carries loadouts, world state and travel.
- **A force-lock at 185 km is not a sync bug.** The `lock` console command locks the nearest target at any
  distance; ES2 on the host then correctly drops an out-of-range lock. The verify check gates on the
  target being within 10000 uu before asserting.

- **A client's shots had no aim on the host — literally NaN.** The host pulls a client's trigger, but the
  client's server-side `UWeaponComponent` has no player behind it: `SmoothedAutoaim` takes its inputs from
  a controller with no camera or crosshair and writes `FocusLocation` (+0x888) as `(nan, nan, nan)`.
  `AWeaponBase::GetAimDirection` reads exactly that field, so the authoritative shot was aiming at
  nothing. Measured live: client `(203550, -62014, 33505)` vs host `(nan, nan, nan)`. The client now
  streams its own FocusLocation at 20 Hz and the host stamps it onto the server-side components at the
  top of `UWeaponComponent::TickComponent` — the shot is taken earlier in that same tick than the
  `SmoothedAutoaim` call that overwrites the field, so one write per tick is enough.
- **Steam persona names break naive log parsing.** Once the roster carries real names, the `players`
  table has entries like `[DC-Lan Party] DARKACE` — spaces and brackets — so a `(\S+)` name column
  silently matches nothing and the harness reports "no client player registered".

- **`TSubclassOf` really is passed indirectly.** `UWidgetBlueprintLibrary::Create` opens with
  `mov rbp, qword ptr [rdx]` — it dereferences the class argument. Passing the `UClass*` by value makes
  it read the pointer as an address and return null ("CreateWidget failed"). Pass `&theClass`.
- **`UPanelWidget` has no `InsertChildAt`** in this build (only AddChild/RemoveChild/RemoveChildAt), so an
  injected menu entry can only be appended. The main menu's VerticalBox has no spare room either: two
  extra rows pushed the DLC entry off the panel, which is why the multiplayer entry doubles as its own
  status line rather than adding a second row.

- **The HUD caches the pawn; co-op replaces it.** `WG_Ingame_HUD_C` is created under the GameInstance,
  resolves the player pawn and its weapon/device/consumable components once in `Construct`, and ES2 never
  rebinds — single-player never swaps the player pawn. After the loadout placeholder swap (or a respawn)
  a client's HUD reads a destroyed actor, which is what froze weapon swap, the drive charge and the
  equipment slots. Cure is ES2's own `WG_Ingame_HUD_C::ReInit` via `PC -> MyHUD -> IngameHudWidget`;
  `loadout::HudRebindTick` calls it on every pawn change. Do NOT re-run `Construct` — it rebuilds the
  child slot widgets.
- **Never measure across the loadout swap.** The client's ~25 KB blob lands ~95 s after it joins, and
  applying it REPLACES the client's pawn and returns it to the spawn point. Both `combat-test.py` and
  `verify.py` were sampling a weapon component belonging to the retired pawn, reporting "no damage
  attributable" and a dead `bFireActivated` while routing was in fact fine. Both now wait for
  `shipdata stash` to report `applied=1` first.
- **`bFireActivated` is a bad probe.** It is only true while the weapon is mid-cycle and it hangs off a
  pawn that may have just been replaced. Assert on the host's `combat fireApplied` counter instead —
  it increments exactly when the host presses that player's trigger.

- **`ApplyESRadialDamage` was never suppressed on clients, only `ApplyESPointDamage`.** Explosive impacts
  therefore killed the client instantly: `AProjectileBase::OnImpact -> Explode -> ApplyESRadialDamage ->
  AWeaponBase::CheckForItemDamageChangingEffects -> AESGameModeBase::CheckForItemDamageChangingEffects_BP`
  on a null game mode (AV reading 0x10). Both are now blocked together while a client.
- **Component init order.** `AActor::PostActorConstruction` (0x156A448) runs `PreInitializeComponents` ->
  `AActor::InitializeComponents()` -> `PostInitializeComponents`. Anything a *component* reads in its
  `InitializeComponent` must exist before the FIRST of those. Filling `AESPawn::ShipData` at PostInit was
  one step too late for `UDeviceComponent::Init` / `UConsumableComponent::InitializeComponent`, which is
  why a client had weapons (rebuilt explicitly by the mod) but no devices or consumables.
- **The combat authority test must aim first.** Teleporting a ship leaves it pointing wherever it was;
  ES2's auto-aim only covers a narrow cone, so without `aim` the client shoots into space and the test
  reports "no damage attributable" even though routing works. With `aim` it destroys the target.

- **`-nullrhi` hosts crash the moment a weapon fires.** `AWeaponBase::PlayWeaponFireFX` (rva 0x12D55F8)
  calls `UGameplayStatics::SpawnEmitterAttached(MuzzleFlashParticleSystem, RootComponent, ...)` and then
  does `and byte ptr [rax+0x513], -2` on the result **without a null check**. Without an RHI that spawn
  returns null, so the host dies with `EXCEPTION_ACCESS_VIOLATION writing address 0x513` inside
  `ProcessNewShot -> ProcessFiring -> PlayWeaponFireFX`. Nothing to do with co-op — it is ES2's missing
  null check — but it makes `--nullrhi-host` unusable for anything that shoots. Guard the FX call (skip
  when `AActor::RootComponent` @0x1B8 is null) if a headless host is wanted for 3-4P testing.

- MSVC x64 large-struct returns: **member** functions are `(this, sret)`; **static** ones are `(sret)`.
- `FString`/`TSubclassOf` "by value" params are passed **indirectly**; taking one by value in a detour double-frees it.
- Hooking a function the engine re-enters needs a re-entrancy guard (`CreateShipDataFromState` → `GetCurrentShip`), and when only one call site matters, filter on `__builtin_return_address(0)` — the spawner calls `GetCurrentShip` ~850×.
- `AESHUD::Tick` faults on a null local pawn (respawn/death/travel gaps).
- `AGameModeBase::RestartPlayerAtTransform` only spawns when the controller has **no** pawn — unpossess first.
- ES2's jump must go through `UGameplayLib::ChangeLocation`, not `ESOpenLevel`.
- `EnableListenServer` only creates a net driver when the world has none — select the Steam transport *before* the first listen.
- `UMissionLib::UpdateTaskInPlayerData` is called **every frame** from `AMissionTaskBase::Tick`.
- Two modules must never hook the same RVA (MinHook refuses the second).
- `windows.h` `#define`s `GetClassName` → renamed ours to `GetObjectClassName`.
- `PostInitializeComponents` runs **strictly before** `BeginPlay`. Anything a component reads in `InitializeComponent` must already be there — fixing ship data at BeginPlay is one frame too late and leaves an unarmed default ship.
- `FNetworkGUID` is 8 bytes but **not trivially copyable**, so it returns through a hidden pointer like any large struct. Getting this wrong puts an argument in the sret slot and faults inside `FNetGUIDCache::SupportsObject`.
- Mirroring any AI signal needs edge-detection: ES2's AI calls `StartFire`/`StopFire` every tick it wants to be firing (8000+ calls in 35 s), not once per state change.
- A client has no `AESGameModeBase`. Any ES2 path that reaches it — the whole damage/impact chain does — crashes there, so re-enabling local simulation on a client must go with suppressing that path.
- ICF folds identical functions — never hook an RVA shared by >1 symbol (`gen_sdk.py` flags these).
- **Never call back into ES2 gameplay from inside a mod message handler.** Handlers run in the middle of
  `UActorChannel::ReceivedBunch -> ReceivedRPC -> execClientMessage`. Running the NPC death Blueprint
  there (it spawns effects and destroys actors) re-entered `ProcessEvent` and took the client down with
  an access violation in `ProcessEvent`'s own parameter `memcpy`. The exact same call is fine one tick
  later — queue the work and drain it from a tick, as `ClientDeathFxTick` does.
- **`WG_Ingame_HUD_C::ReInit` only rebinds the top-level widget.** Its children (`Crosshair`,
  `PrimariesAndDevices`, `WG_JumpDrive`, …) cache the pawn's components in their own `Construct` and
  ReInit does not cascade. After a pawn swap they still point at the retired pawn, so events fire on a
  component nothing on screen is listening to. `RebindStaleChildWidgets` re-runs `Construct` on exactly
  the children holding a component owned by some other actor.
- **The reticle is one leg further on, and ES2 never drives it on a client.** The shape lives in
  `WG_Crosshair_C::WeaponCategory` and is set by that widget's `SetWeaponCategory`. On a client the
  switch itself works and the HUD's slot highlight follows it — only that one call is missing, so a
  thermo gun fires under a coil gun's reticle. The value is the equipped `FWeaponInfo::WeaponItem`'s
  `UItem::GetSubCategoryID()` (`cat_coil_gun`, `cat_thermo_gun`, …); the mod pushes it at 5 Hz and only
  when it differs. `reticle` on the console reports every stage of that lookup.
- **ES2 draws the floating damage number and the hitmarker from one function**, and it is not on the
  damage path proper: `UGameplayLib::DamageDealtByPlayerOrPlayerFriend` (RVA 0x15572A0, ICF-unique)
  classifies the victim's hitpoint component (`IsA<UShieldComponent>` / `UArmorComponent` /
  `UHealthComponent`) to decide which slot the single float belongs in, then calls
  `AESHUD::ShowHitpointNumbers` and `AESHUD::OnPlayerDealtDamage` (that second one IS the hitmarker).
  It gates all of it on comparing the causer with `UGameplayStatics::GetPlayerPawn(world, 0)` — the
  LOCAL player. That is why a co-op client saw neither: on the host the test fails for the client's
  routed fire, so the host correctly stays silent, and the client's own damage path is blocked. Nobody
  was left to draw it. The host now forwards each hit (`DM`) and the client draws it with ES2's own
  `UPooledHUDTextPanel::AddDamageTextWithActor`. Coalesce before sending — a beam weapon calls this
  every tick and one reliable RPC per call is the flood that used to kill clients.
- **`DamageCauser` is not the shooter.** In `DamageDealtByPlayerOrPlayerFriend(hpComp, amount,
  instigator, causer, victim, hit, bIsCritical, bIsKill)` the causer is whatever physically delivered
  the hit: the pawn for some instant-hit paths, but the WEAPON actor (`BP_Weapon_CoilGun`) or the
  PROJECTILE (`BP_Projectile_Autocannon`) for everything else. Attributing by causer silently drops
  those hits. ES2 itself attributes through the instigator — it reads `AController::Pawn` (+0x2E8) and
  compares that with `GetPlayerPawn(world, 0)` — so do the same, with the causer only as a fallback.
- The last parameter is **`bIsKill`, not a radial-damage flag**: at the call site in
  `UHealthComponent::TakeDamage` it is `UHealthComponent::IsDead()`'s return, stored to `[rsp+0x38]`
  (the 8th argument). It is what `AESHUD::OnPlayerDealtDamage` wants for the kill-confirm marker.
  The same stack frame confirms argument 5 is the victim: it is `[hpComp+0x90]`, the component's owner.
- **Do not sum damage events to save bandwidth.** Coalescing per victim at 10 Hz made the client draw
  3.28 where ES2 would have drawn 1.73 and then 1.55, and the number visibly stopped matching the
  weapon. Keep one message per hit and bound the RATE instead (queue per player, drain a couple per
  flush); merge only when a shooter genuinely outruns the budget, which is what ES2 does for constant
  beams anyway.
- Shield damage and hull damage are separate weapon stats and differ by more than an order of magnitude
  — measured on one coil gun, ~1.7 per shield hit against ~36 per hull hit. A small number on screen is
  usually a shield hit, not a bug.
- **Damage numbers are pooled, not spawned**, which is why diffing live widget classes across a hit
  finds nothing. The pool is `WG_Ingame_HUD_C -> PooledHudText`; `ActiveTexts` (non-empty for about a
  second) is the observable that tells you a number is on screen.
- **`ESPawn::Die` takes three parameters and does nothing useful anyway.** Measured on the host with
  hitpoints already at zero: the actor survived and no explosion appeared. The mod used to call it with
  a null parameter block. `BP_ShipBase_C` is where the real sequence lives: `Explode` runs all of it
  including `DestroyAfterExploding`, which destroys a REPLICATED actor on the client and killed it
  seconds later when the timer fired. **`SpawnExplosion` (no parameters, effect only) is the one to
  call.** Only ever pass a null parameter block to a function with `NumParms == 0`.
- **`BP_Explosion_Base_C` has `RemoteRole = ROLE_None`** — destruction explosions never replicate, so a
  client must spawn its own or enemies simply blink out of existence.
- **Never lift the client damage block wholesale to get the visuals back.** Measured: the client dies
  within five seconds, because mirrored NPC fire impacts locally and ES2's damage chain reaches the
  `AESGameModeBase` a client does not have. Forward the presentation instead of unblocking simulation.
- Console `peek` reads raw memory and `class <0xaddr>` resolves a Blueprint class from an instance —
  both needed because native C++ members (`FWeaponInfo::SpawnedWeapons`) have no UProperty and Blueprint
  classes are not in the native class registry. `peek` VirtualQuery-checks the span first; probing a
  bad address used to fault the game.

### Remaining
- **A real 3–4 player run.** All structures are N-player and capacity is raised, but only two instances fit in this machine's RAM (~3 GB each).
- **Completing a Steam connection.** Everything up to the peer is verified on one machine; a second Steam account that is friends with the host is required.
- **Join latency.** From entering the host's world to the client's loadout being fully transferred is
  now ~16 s (was ~29 s): ~12 s waiting on the HELLO/WELCOME handshake and ~4 s for the 54-chunk blob.
  Neither HELLO nor the loadout export needs a pawn — the export reads this process's UPlayerData —
  and both used to wait for one. The remaining ~12 s is the handshake itself, not the transfer.
- **Aim is synced in both directions now.** A client streams its own FocusLocation to the host (which
  fires for it), and the host streams the FocusLocation of every *currently firing* NPC back to clients,
  keyed by the same NetGUID the trigger mirroring uses. Only firing shooters are sent, at 10 Hz, six per
  tick round-robin, so a busy fight cannot flood the reliable channel. Verified by matched NetGUID:
  identical focus on both machines, bar the ~100 ms of staleness while an NPC is turning.
  `CurrentAutoAimTarget` rides along as a NetGUID and is stamped the same way (verified: guid 35 on both
  machines for the same turret).
- **A NetGUID only resolves backwards reliably on a CLIENT.** `FNetGUIDCache::GetObjectFromNetGUID` is
  the direction a client needs, so its map is populated; a server mostly needs object -> guid and asking
  it the other way returns whatever is there — observed handing back `Default__BP_Outlaw_Scout_C`, a class
  default object, for a guid that genuinely belonged to a turret. Acting on that meant locking onto a CDO.
  Always round-trip the answer (`GetNetGUID(result) == guid`) and fall back to scanning actors on the
  object -> guid direction, which is reliable on both sides.
- **Target lock DOES sync; SetLockedTarget needs nothing special.** It was measured setting the weak
  pointer correctly (index=111307 serial=30088) and ES2's own weapon tick never clears it
  (instrumented across the tick: heldBefore=106, heldAfter=106, clearedByTick=0). Its only precondition
  is a self-lock guard — `if (newTarget == OwnerPrivate) return;` at 0x12A611F. What actually broke it
  was the bad reverse lookup above, plus an "only attempt when the reported guid changes" rate limit that
  then refused to ever retry after that first poisoned attempt. The real guard is `want == GetLock(wc)`,
  which costs one comparison once the lock is in place. SetLockedTarget does restart the missile lock, so
  carry `RemainingMissileLockTime` across the call.
- **XP-on-kill is verified** (2026-08-24): a client's kill pays the client and not the host, checked by `verify.py`. Real kills award nothing in the test save for reasons that are ES2's design, not a bug — see the section below.
- **Mission *item* rewards** given by a mission's script are mirrored (see "What the story hands out"); `UMissionLib::AddNonItemRewards` is mapped (XP + credits + job score — it does *not* grant faction standing) but not yet hooked.
- ~~**Mission records that only one side has.**~~ Done 2026-10-01 — see "Task records the client's save lacks" below.

## Perf note (user tip): prefer `-dx11` (DXVK) over DX12 (vkd3d) on this machine.

## Code audit (2026-08-21): 16 bugs found and fixed, verify.py 25/25

A full read-through of `mod/src`, `scripts/` and `tools/`. Everything below was fixed and re-verified
against a live host+client session. Grouped by what would have bitten first.

**Would hang or corrupt the game**
- `console::Dispatch`/`RunNow` built the "unknown command" reply *while holding* `g_cmdsMutex`, and
  `HelpText()` takes the same non-recursive mutex — one typo (`staus`) deadlocked the TCP thread with
  the lock held, so every later console command hung, and the game thread froze the moment a queued job
  or `menu`'s `console::Dispatch` needed it. Lookup now copies the entry and releases the lock first.
- `hooks.cpp`'s `std::map` was written from the init thread while the console thread (`hooks`) and the
  game thread (`combat damageblock`, via `hooks::Enable`) read it. Added a mutex.
- `call <obj> <Fn> <args...>` walked the UFunction's whole property list, which also contains its LOCAL
  variables (past `ParmsSize`). One extra argument therefore wrote past the parms buffer — heap
  corruption inside the game. Now only `CPF_Parm` properties take arguments, extras are reported.
- `menu`'s `CopySlotSettings` copied `[Size .. end of UVerticalBoxSlot)`, and the class ends with the
  private `SVerticalBox::FSlot* Slot` (+0x58). The snapshots are taken *before* `RemoveChild` frees that
  FSlot, so every re-added menu row got a dangling Slate pointer stamped into it (and our own row
  aliased Continue's). Now copies only the reflected settings and re-applies them through the slot's
  own setters, with a `static_assert` on the layout.

**Wrong behaviour**
- A timed-out console job stayed queued and ran later anyway — after the caller had been told it failed
  and had re-issued it, so `LoadGame`/`listen`/`connect` could run twice. It is withdrawn on timeout.
- The console bound "the first free port in `[base, base+9]`" even when `ES2COOP_CONSOLE_PORT` pinned
  one, while the harness records the *requested* port: with a straggler on 27100 the tests silently
  drove the wrong instance. A pinned port is now exact-or-nothing (and says so in the log).
- `connect steam.<id>` *persisted* the Steam driver mode and opened the P2P accept gate on a machine
  that is a client, not a host — a later `listen` then came up on SteamNetDriver unasked. The address
  now selects the transport for that connection only.
- `ClearRichPresence` takes no key; `SetConnectPresence("")` was wiping *every* rich-presence key the
  game had set. Use `SetRichPresence("connect", "")`.
- `ConnectString()` hardcoded `:7777` while `listen <port>` stored the real one (for Steam the URL port
  *is* the P2P channel, so an invite on another port could never connect). It uses `travel::ListenPort()`.
- An invitee clicking a lobby slot armed hosting too, so the next map ran `connect` **and** `listen`.
  The two arms are now exclusive, and inviting is refused while joining.
- `MT|` was parsed with `%127[^|]` scansets, which *fail on an empty field*: a task with no location
  silently never got its station applied. Split by hand.
- `FName::Make(std::string)` widened bytes instead of decoding UTF-8 (the sibling `FString` ctor decodes),
  so any non-ASCII name became a new garbage entry in the name table.
- `FindClass("/Script/ES2")` passed no class filter to `StaticFindObject`, so a package (or any object
  at that path) came back as a `UClass*` and was then walked as one — and cached.
- `subclasses` and `call <BPClass>` tested "its class is exactly `Class`", which is false for every
  Blueprint class; both now test `IsA(ClassClass())`.
- Actor/component-keyed caches in `combat` and the pawn latches in `loadout` were never cleared on a
  world change. UObject addresses are recycled, so a stale key is a *wrong answer*, not just dead weight
  (a new NPC inheriting `announcedDead` never gets its explosion). Added `OnWorldChanged()` to both,
  called from coop's world-change branch.
- `T|`/`PT|` accepted `nan`/`inf` (`%lf` parses them) and fed them to `SetActorTransform` +
  `SetPhysicsLinearVelocity`; `coop hz 0` divided by zero. Both rejected/clamped now.
- A Steam persona containing `|` or `=` corrupted every later entry of the `ROSTER` message.

**Rejected after investigation** — `IsValidObject` looked wrong: it documents "not garbage" but only
checks that the pointer is in `GUObjectArray`, so a destroyed actor reads as live for up to a GC cycle.
Making it strict broke three checks: `RebindStaleChildWidgets` detects a stale HUD child precisely by
reading a *retired* pawn's component, and `ActorFromNetGuid` could no longer resolve a dying NPC, so
death FX were lost. The semantics are load-bearing. Reverted, documented, and `IsGarbage()` added for
callers that genuinely want "not pending-kill". **Never tighten `IsValidObject` again.**

## NPC jitter, measured properly (2026-08-21)

All numbers from `jitter <guid> [sec]` on the CLIENT, same moving scout (~12000 uu/s), interleaved runs,
~190 samples per 10 s window. Two metrics: *deviation* = distance from that actor's own
`ReplicatedMovement` read in the same tick (lag), *sd/mean* and *jerk* = frame-to-frame step consistency
(smoothness). Run-to-run noise within one condition is large (404 vs 622 u on the same setting), so only
differences bigger than that are worth anything.

| condition | deviation (mean) | sd/mean | worst jerk |
|---|---|---|---|
| simulating, position only (shipped behaviour) | 513 u | 0.67 | 2.9x |
| simulating, position+velocity+rotation | 580 u | 0.68 | 3.4x |
| **kinematic**, position+rotation, rate 12 | 717 u | **0.30** | **1.87x** |
| kinematic, position+rotation, rate 25 | 531 u | 0.54 | 2.59x |
| kinematic, position+rotation, rate 40 | 556 u | 0.53 | 2.32x |

- **Writing the replicated velocity onto the body does NOT help** (the obvious fix, and it is wrong).
  `NpcFollowTick` runs from the `UGameEngine::Tick` detour *before* the world ticks, so physics integrates
  a full frame AFTER our write; handing it the full velocity overshoots the target by ~v*dt (~600 u at the
  20 fps this box manages with two instances). Left in behind `combat npcvel 0/1`, default OFF.
- **Making the proxy kinematic is what works.** `call 0x<rootcomp> SetSimulatePhysics 0` on one NPC more
  than doubled smoothness (sd/mean 0.74 -> 0.30, jerk 3.30x -> 1.87x) — removing the competing integration,
  not correcting it harder, is the win. Cost is lag, which is then purely a tuning parameter: rate 25 gets
  the deviation back to the shipped 513 u while still being smoother (0.54 vs 0.67). Rotation following
  becomes mandatory in that mode (`combat npcrot 0/1`) because nothing else orients a proxy; note rotation
  replicates as `ByteComponents` (~1.4 deg/axis), so it will want smoothing.
- **Chase rate trades lag against smoothness monotonically** (12 -> 25 -> 40: deviation 717/531/556,
  sd/mean 0.30/0.54/0.53). A chase filter cannot win both; fixed-delay interpolation over a snapshot
  buffer is the way to get both, at a constant known latency.
- **Frame rate dominates the perception on this machine, and it is NOT the mod.** Two instances run at
  ~21 fps (host 22.9, client 20.3); with the mod's per-frame NPC work switched off (`combat npchp 0`,
  `npcfollow 0`, `npcaim 0`, `aimsync 0`) the rate was identical (22.9 / 20.4). At 21 fps a ship at
  12000 uu/s moves ~570 u per frame, which is the same size as the effect being measured. Do not tune
  smoothing against a 21 fps reference.
- **"Damage is not registering" was a feedback problem, not a data problem.** Counters over one session:
  client fireSent 56 -> host fireApplied 56; host dmgSent 112 -> client dmgShown 112; deathsRx 6 ->
  deathsPlayed 6, none lost; npcHpApplied 177; client and host FocusLocation agreed to <100 u. Every hit
  is applied and reported. What a client never gets is ES2's own impact presentation: both
  `ApplyESPointDamage` and `ApplyESRadialDamage` are disabled there (they reach the null AESGameModeBase),
  and that path is what produces impact flashes, shield ripples and hit reactions. The mod re-adds only
  the floating numbers, the hitmarker and the death explosion — so shots look like they pass through.
  Mirroring the impact FX the way NPC deaths already are is the fix.

### Kinematic client proxies (2026-08-21) — and a vtable trap worth remembering
`combat npckinematic 0/1` (default ON, client only): each replicated ship proxy this tick drives has its
root body switched to non-simulating, and is then moved purely by our follow code. Measured win on one
scout: step spread sd/mean 0.74 -> 0.30, worst jerk 3.30x -> 1.87x mean. Notes:
- **`UPrimitiveComponent::SetSimulatePhysics` is virtual AND ES2 overrides it**
  (`UMovementRootComponent::SetSimulatePhysics`) — and `UMovementRootComponent` is exactly what every
  ship's `CollisionRoot0` is. Calling the `UPrimitiveComponent` RVA directly silently runs the base
  implementation. It must go through the vtable (`ue::vt::UPrimitiveComponent_SetSimulatePhysics` = 213).
  This was nearly shipped as an RVA call: the live console proof (`call 0x<root> SetSimulatePhysics 0`)
  went through reflection/ProcessEvent, which dispatches virtually — so the experiment worked while the
  implementation would not have. **Check `grep -F '::<Fn>(<args>)' sdk/symbols.tsv | cut -f4 | sort -u`
  for overrides before calling any virtual by RVA.**
- The "is it simulating?" check is a direct flag read (`UPrimitiveComponent::BodyInstance +
  FBodyInstance::bSimulatePhysics_off`), not a call, because it runs per proxy per frame. Re-checking
  every frame also makes the conversion self-healing: anything that re-enables simulation is undone on
  the next tick, whatever the cause.
- Rotation following is forced on in this mode — a kinematic proxy has nothing else to orient it.
- Our own ship is never touched (ROLE_AutonomousProxy is filtered out); it must keep simulating because
  the client is authoritative over its own movement.

### Kinematic proxies: the measurements that shipped it
Same actor, interleaved, two rounds each (`jitter <guid> 10` on the client).

Kinematic vs simulating, on a scout at ~10000 uu/s:

| | deviation (lag) | sd/mean | worst jerk | max step |
|---|---|---|---|---|
| kinematic  | 555 / 594 u | **0.29 / 0.24** | **1.75x / 1.01x** | 729 / 704 u |
| simulating | **354 / 338 u** | 0.68 / 0.69 | 2.92x / 2.62x | 1206 / 1201 u |

2.6x smoother and 40% smaller worst step, at the cost of ~230 u more lag. Both conditions repeated
tightly, unlike the earlier velocity experiment — this is a real effect, not noise.

The lag has a specific cause and is largely recoverable: this tick runs from the `UGameEngine::Tick`
detour, i.e. BEFORE the world ticks and draws, so what we write is displayed one frame later. Predicting
to `now + dt` (`combat lead 0/1`, default on) cancels most of it. On a GB fighter at ~3000 uu/s:

| | deviation (lag) | sd/mean |
|---|---|---|
| lead on  | **87 / 85 u** | 0.31 / 0.32 |
| lead off | 221 / 208 u | 0.19 / 0.30 |

60% less lag for a slight, noisy smoothness cost (extrapolating further amplifies the whole-number
quantization on the replicated velocity). Absolute numbers are not comparable between the two tables —
different NPC, ~3x different speed.

### Kinematic proxies: validation
- `verify.py` 23/23 with kinematic on by default — but three checks degraded to INFO that run (no enemies
  in range), so the combat paths were NOT covered by it. Forced separately: client parked next to an
  outlaw and firing, host dmgSent 45 -> 139, client dmgShown 45 -> 138 (one still in flight at sample
  time), host deathsSent 0 -> 2, client deathsRx 2 -> deathsPlayed 2 with deathsNoActorAtRx=0 and
  deathsNoActorAtDrain=0, npcHpApplied 43 -> 203. Death FX in particular still work: `SpawnExplosion`
  runs fine on a kinematic actor.
- Nothing re-enables simulation: `madeKinematic` stayed at 12 with `tracked=12` across a whole fight,
  i.e. each proxy was converted exactly once (the counter increments on every SetSimulate(false), so a
  fight over the flag would show up as it climbing).
- Ramming a kinematic NPC is safe: teleporting the client onto one left it at +113 uu with velocity 0 —
  depenetrated, not stuck, not launched — console still responsive, and the host agreed on the position
  exactly (client-authoritative movement sync unaffected).
- The toggle restores properly (`combat kinematic 0` -> restored=6, bodies simulating again).

## Why NPC death explosions are inconsistent on a client (2026-08-21)

Three observed behaviours — some explode, some just vanish, some explode *then* tumble out of control
*then* vanish. Two causes, and one plausible hypothesis that measurement killed.

**1. "Just vanishes": the class has no `SpawnExplosion`.** It is a `BP_ShipBase_C` function, and only the
ship branch inherits it. Class chains read live:
- ship   `BP_Ship_Player_C -> BP_ShipBase_C -> BP_PawnBase_C -> ESPawn` — HAS `SpawnExplosion` (parms=0)
- turret `BP_Turret_Homebase_Station_C -> BP_Turret_Stationary_Base_C -> BP_TurretBase_C -> BP_PawnBase_C -> ESPawn` — only `ESPawn::Die` (parms=3)
- anemone `BP_Cave_Anemone_Small_C -> BP_Cave_Anemone_Base_C -> BP_PawnBase_C -> ESPawn` — none

`ClientDeathFxTick` does `if (!fn || NumParms != 0) continue;` — a **silent** skip that increments no
counter, so it is invisible in `combat` output, and it makes verify's `deathsPlayed == deathsRx` check
fail with no indication why. Any non-ship ESPawn therefore dies without an explosion.

**2. "Explode, then out-of-control, then vanish": the FX fires at the START of the death sequence.**
The host announces on hull<=0.001 (`H_HealthDepleted`), deliberately early so the client can still
resolve the NetGUID. But hull-zero is where ES2's death sequence *begins*: the ship then tumbles out of
control and only explodes and is destroyed at the end (host ships were observed sitting at `hp=0.000`
in the actor list). So the client plays the explosion immediately, keeps faithfully following the host's
dying ship as it tumbles — much more visible now that proxies are kinematic and smooth — and the ship
only disappears when the host finally destroys it.

**3. REFUTED: the mirrored `NH` hull=0 does not start a local death.** Suspected the client's own
Blueprint ran its death sequence off `SetCurrentHitpointsWithRatio(0)`. Tested directly on an unattacked
turret (client-only call, no host involvement): the client's copy was still alive 17 s later and the
host's copy was untouched. An earlier apparent positive was contamination from a live fight. The setter
really does not run the depletion path.

**Fix directions.** (a) Stop depending on a ship-only Blueprint function: spawn the explosion actor
ourselves at the dying actor's transform (the host spawns `BP_Explosion_Base_C`, `RemoteRole=ROLE_None`,
which is why it never replicates), which works for every class — and count the skips instead of
`continue`. (b) Trigger on the real explosion rather than on hull-zero: keep the early `ND` so the client
can resolve and CACHE the actor pointer, then fire the FX on a second message sent when the host actually
destroys/explodes the ship (`AESPawn::Destroyed`, or detecting the host's own `SpawnExplosion` call), so
no late guid resolution is needed.

### Death FX: fixed (2026-08-21)
Both causes above are addressed in combat.cpp.

**Timing.** `ND` no longer plays anything; it only records "the host says this actor is dead" in a
`g_dying` set. The FX is played from a new hook on **`AESPawn::Destroyed`** (client), i.e. the frame our
copy actually goes away — which is when the host really destroyed it, after its out-of-control sequence.
Two things fall out of that for free:
- the guid-resolution race disappears: inside `Destroyed` the actor is by definition still valid, so
  "could not resolve in time" is no longer a way to lose an explosion;
- relevancy loss cannot cause a false explosion, because only actors the host announced are in the set.
A `g_dyingDeadline` (8 s) safety net still plays the FX if our copy somehow outlives the announcement,
so an explosion is never silently dropped; `fxTimeout` counts those.

**Class independence.** `SpawnExplosion` is used when the class has it (ships), otherwise the mod now
spawns `BP_Explosion_Base_C` itself at the actor's transform via
`UGameplayStatics::BeginDeferredActorSpawnFromClass` + `FinishSpawningActor` (TSubclassOf by hidden
pointer, FTransform by const&). The class is found by scanning for the class object, since it is
Blueprint-generated and `FindClass`'s short-name path only sees native classes. Verified live: on a
turret `noFn=1 fallbackSpawned=1 failed=0` and a real `BP_Explosion_Base_C_2147420239` instance appeared
in the level; on a ship `played=1 fallbackSpawned=0 noFn=0`, i.e. it still uses the ship's own function.

New counters (`combat`): `fxAtDestroy`, `fxTimeout`, `pendingDying`, `noSpawnExplosionFn`,
`fallbackSpawned`, `fallbackFailed` — the old silent `continue` is gone. `combat fxtest <guid>` plays the
FX on demand so both paths can be exercised without waiting for a kill, and `combat fxfallback 0/1`
disables the spawned-actor path.

**Validated live.** `verify.py` 23/23 on this build (its explosion check degraded to INFO — no enemies in
range that run — so it was forced separately). Client killing outlaws: host deathsSent=2 -> client
deathsRx=2, **fxAtDestroy=2** (both played from the new `Destroyed` hook, i.e. at the real destruction),
fxTimeout=0, deathsNoActorAtRx=0, deathsNoActorAtDrain=0, deathsPlayed=2; damage 210 sent -> 210 shown.
Note the enemy mix matters when reading these: drones ARE ships
(`BP_Outlaw_Drone_C -> BP_DroneBase_C -> BP_Ship_NPC_C -> BP_ShipBase_C`), so they use their own
`SpawnExplosion`; only the turret/anemone branch takes the spawned-actor fallback.

## Steam invites never armed the join (2026-08-22)

From a real two-account attempt (logs in run/TEST): the host sent the invite, the invitee launched, and
nothing happened. The invitee's own command line was the whole story:

```
cmdline: "...\ES2-Win64-Shipping.exe" ES2 steam.76561198076335468:7777
```

**Steam appends the `connect` rich-presence string to the accepting friend's command line VERBATIM.** It
does not add a `+connect` of its own — the key is documented as *the command line*, so the prefix has to
be part of what we publish. We published the bare address while `CheckInviteCommandLine` searched for
`"+connect "`, so the two halves of our own protocol disagreed and the join was never armed, silently.
Fixed at the publish points (`steamp2p::SetConnectPresence` / `OpenInviteOverlay` prefix it themselves,
idempotently, so no caller can get it wrong), and the parser now accepts either form — it tokenises the
command line honouring quotes and takes a `+connect <addr>` pair or a lone token that looks like a
connect address. Unit-tested against the real failing command line plus negatives (a quoted install path
containing `steam.stuff:1` must not match).

Two further defects the same logs exposed:
- **The host advertised Steam but hosted on IpNetDriver** (`netdriverdef GameNetDriver -> IpNetDriver` in
  the host log) — the menu path never selected the transport, and it cannot be selected after the fact
  because `EnableListenServer` only creates a net driver when the world has none. Now a lobby-slot invite
  sets the intent and the menu runs `netdriver steam` immediately before its `listen`, which also opens
  the P2P accept gate. Deliberately tied to the INVITE, not to the MULTIPLAYER toggle: the toggle also
  covers LAN hosting, where joiners arrive by IP and a SteamNetDriver would lock them out.
- **There was no "joining" state.** `LobbyLine()` only had ON/OFF, so an invitee saw "MULTIPLAYER: ON",
  which reads as "I am hosting" — the opposite of what was about to happen. INSTALL.md already promised
  `JOINING A FRIEND`; it exists now.

Also worth remembering from that host log: it armed hosting and sent invites but never loaded a save, so
no listen server was ever created. Arming is not hosting — the map has to come up.

### The lobby overview drew over the settings screen (2026-08-22)
The four lobby slots are parented to the main menu's ROOT canvas and added last, so they hold the highest
Z-order there and painted over whatever sub-page the menu raised — opening Settings left the overview
sitting on top of the graphics options, covering the Display Mode / Resolution / HDR / V-Sync values.
Their visibility was driven by `LobbyVisible()` alone, which knows nothing about which page is showing.

The signal is ES2's own `WG_MainMenu_New_C::IsInRootMenu()` (0 params, bool return), so the fix covers
every sub-page rather than just the reported one. Two more obvious candidates are both wrong here:
- **`SwitcherSubPages->ActiveWidgetIndex`** is already 1 (`WG_Menu_Main_OptionsScreen_C`) while the front
  page is displayed — the sub-pages live in a WidgetSwitcher whose index does not mean "this is on screen".
  Index 0 is a blank Image, 2 `WG_NewGame_C`, 3/4 `WG_LoadOrSaveGame_C`. The root page's buttons are not in
  the switcher at all.
- **The `Visibility` UPROPERTY is the designer value**, not runtime state: switcher, options page, our
  button and `BoxAllButtons` all read `SelfHitTestInvisible(4)` regardless of what is on screen. (Widgets
  we drive ourselves are the exception — `SetVisibility` does update their property.)

`menu` now prints `lobbyVisible/frontPage/(slots shown)/pendingJoin/steamTransport` so this is checkable
without screenshots. Measured across the transition: front page 1/1/1, sub-page open 1/0/0, back 1/1/1.

Note when testing menu navigation from the console: `call <ButtonOptions> OnBtnClicked` and
`call <menu> OnOptionsPressed` set the navigation state (IsInRootMenu flips) without necessarily running
the visual transition, and calling them out of order can leave the menu drawn as neither page. That is an
artefact of driving Blueprint navigation directly, not a mod bug — `InitRootPage` puts it back.

## An invited client no longer has to load a game (2026-08-23)

The join used to wait for a gameplay map, on the reasoning that "a client's own ship is rebuilt from its
UPlayerData, so it has to load a save first". **That premise is wrong.** ES2 has already populated
UPlayerData by the time the title screen is up — it is what the Continue button reads — so a client that
never loaded a save still owns its real ships and mission records. Verified live: connected straight from
EntryMap, the host received a 15-16 KB loadout blob, `applied=1`, and the client flew its own ship.

So an armed invite now fires from the **splash (EntryMap)**, ~6 s after it appears: no keypress, no save,
no menu. Retries every 10 s for ~3 minutes, so it does not matter whether the friend accepts before or
after the host starts its game — measured end to end with `launch.sh client -- +connect <addr>`: attempts
1-3 failed while nothing was listening, the host came up, and attempt 4 connected with the loadout applied.

**Not from the main menu.** A client travel out of `Map_MainMenu` crashes the game
(EXCEPTION_ACCESS_VIOLATION reading 0x0). That is ES2's own behaviour: it reproduces with this module
disabled (`menu on 0`), so it is not the injected widgets or the ProcessEvent hook. An invitee who has
already pressed past the splash is told, in the log, to start or load a game instead.

**A failed `open` briefly looks like success.** While a connection attempt is in flight UE flips the
world's net mode to Client, so `coop::CurrentRole()` reads Client for a moment before bouncing back to
the splash. The first version of the retry loop took that at face value, logged "joined", cleared the
pending join and never retried. Success has to mean *client AND in the host's map*, not just the role.

## Solo docking, and the wall behind it (2026-08-23)

Docking in ES2 is a **level transition** into a `Cinematics` map, not an animation, so a docked client
necessarily leaves the session. Plan B is to let it: each player docks alone, and the client rejoins the
host on the way out. Implemented in `travel.cpp` (`dockedAway`/`dockedMap`, `travelinfo` shows both).

**One dock cycle works end to end.** Client leaves for `Cinematics` (host keeps playing, `clientConnections=0`),
comes back out through ES2's own travel, and rejoins by itself — loadout re-applied (`applied=1`),
transforms flowing, both players `flying=1`.

**The blocker: the host dies on a client's SECOND reconnect.** Reproducible; the fatal is UE's own
object-array integrity check (`LowLevelFatalError … UObjectArray.cpp:612`) one frame after our
`PostLogin` hook returns. It is **not** the mod's feature code and **not** slot reuse:

| variable changed | 1st rejoin | 2nd rejoin |
|---|---|---|
| default | ok | host crash |
| `players prune 0` (fresh slot each join, no reuse) | ok | host crash |
| `respawn/attribution/world/shipdata` all off on the host | ok | host crash |

That leaves core net/coop or ES2 itself, and ES2 is the likelier half: this is a single-player game whose
GameMode never saw a second login/logout, the same family as the main-menu-join crash and `AESHUD::Tick`
faulting on a null pawn. Until it is found, repeated docking is not usable — one round trip is.

Do not test the return leg with `exec open <map>`. It bypasses `UGameplayLib::ChangeLocation`, leaves
player data thinking it is elsewhere, and crashes the client a few seconds later — an earlier note here
blamed the mod's reconnect for that access violation; it was the test method. Use `goto <map>`, which
goes through ES2's own travel, and the round trip is clean.

### Three real bugs docking exposed

**The respawn watchdog fought docking.** `IsFlying` treated *anything that is not a ship* as death, so a
docked player (station maps possess a `DefaultPawn`) was "dead": both players were respawned every 5 s
for as long as they stayed docked, leaking a `DefaultPawn` per cycle, while `H_Possess` vetoed the pawn
the station had just given them. Death is specifically ES2's `BP_Pawn_GameOver_C` — nothing else.
Verified: 35 s in a `DefaultPawn` now yields `respawns=0`.

**The watchdog read a stale pawn.** It used the registry's cached `pl->pawn`, which is null for a moment
while a joining client's pawn is substituted, so every join logged "stopped flying (pawn=null)" and fired
a pointless `RestartPlayer` five seconds in. It was harmless only because `RestartPlayer` refuses to spawn
when the controller already has a pawn. The controller's own `Pawn` field is always current — ask it.

**A departed client kept its slot.** Slots are freed when the old controller stops being *dereferenceable*,
but `IsValidObject` deliberately means exactly that and not "pending-kill", so a disconnected client's
controller held its slot for seconds after it left — long enough that the rejoin was pushed to the next
slot (observed: player 1 came back as player 2), and enough dock cycles would walk off the end of the
4-slot registry. `IsGarbage` is the right test for a departed remote player; `players prune 0/1` toggles it.

Also noted while looking: `coop::OnLogout` was declared, defined and **never called** — nothing hooks
`Logout` (it has since been removed; departures are caught only by `players::Refresh` pruning). `AGameModeBase::Logout` exists in the PDB but `AESGameModeBase`'s vtable dump does not settle
whether ES2 overrides it, so it was left alone rather than hooked on a guess.

## The host was leaking half a million UObjects per join (2026-08-23)

The "host dies on a client's second reconnect" wall turned out not to be a lifetime bug at all. The fatal
reads:

```
LowLevelFatalError [UObjectArray.cpp:612]
Maximum number of UObjects (2162688) exceeded when trying to add 1 object(s)
```

**Every client join made the host build ~500,000 UObjects that were never freed.** Measured on the host:
1,181,281 objects at session start, flat while the client was away (byte-identical histograms), and
1,691,657 the moment it rejoined — +510,058 in the single frame `PostLogin` ran. Two joins cross the
2,162,688 ceiling, which is exactly why one dock round trip worked and the second killed the host. A
healthy instance sits at ~677k.

**Root cause: ES2 builds a full in-game menu for every player controller, local or not.** The stack from
inside the widget hook:

```
UWidgetBlueprintLibrary::execCreate      <- BP "Create Widget", class WG_Menu_Ingame_C
UObject::ProcessEvent (the BP BeginPlay graph)
AActor::BeginPlay / APlayerController::BeginPlay / AESPlayerController::BeginPlay
AActor::DispatchBeginPlay / FinishSpawning
UGameplayStatics::FinishSpawningActor
```

`BP_PlayerController_C`'s BeginPlay graph creates `WG_Menu_Ingame_C` and its map / inventory / perk tabs
with no `IsLocalController` check — in a single-player game there was never a second controller to check
for. A listen server spawns a controller for each joining client, so the host built a second (and third)
complete menu UI it can never display: ~1,700 user widgets, each dragging a tree of `Image` /
`OverlaySlot` / `HorizontalBoxSlot` children. They stay referenced — a forced `obj gc` freed none.

**Fix:** bracket `AGameModeBase::SpawnPlayerControllerCommon` and suppress
`UWidgetBlueprintLibrary::Create` for the duration when the controller is a remote joiner. That funnel is
the right place: both `SpawnPlayerController` overloads reach it and it calls `FinishSpawningActor`
itself, so the whole burst happens inside one call. Blocking the 4 top-level creations is enough — the
children are built during the top widget's own initialisation, so ~500k objects never happen.

Host objects across three dock cycles after the fix: 687,683 → 687,723 → 687,723 → 687,723. Flat, three
rejoins survived, and the host's widget population now matches the client's exactly (327
`WG_Inventory_Slot_C`, 132 `WG_Map_Location_Icon_C`, 53 `WG_HUD_EquipmentSlot_C` on both), i.e. it keeps
exactly one UI — its own.

**`ENetRole` is the signal, not `NetConnection`.** The first attempt bracketed
`AESPlayerController::BeginPlay` and asked whether the controller had a `NetConnection`. It never fired
once: UE assigns the connection *after* `Login` returns, so at BeginPlay time it is null for everybody.
`SpawnPlayerControllerCommon` takes the role directly — `ROLE_SimulatedProxy` (1) is the listen server's
own local player, `ROLE_AutonomousProxy` (2) is a remote joiner (confirmed live: role 1 "keeping its UI",
role 2 "suppressed").

### Tools this needed

`status objects=` reads `FChunkedFixedUObjectArray::NumElements`, the array's **high-water mark**: freed
indices go on a free list and are reused, but the number never shrinks, and forcing a GC does not move
it. It cannot tell a leak from churn. Two new instruments:

- **`objtop [N]`** — walks the object array, counts entries that actually hold an object, and histograms
  them by class. Two samples diffed are what identified the widgets.
- **`uiwatch [on|off|block 0/1|clear|trace N]`** — census of Blueprint-created widgets by owning
  controller, with `trace N` capturing a backtrace for the next N creations. `block` toggles the fix.
- **`tools/dump_stackscan.py`** — UE's crash XML carried a single `ntdll` frame, so `crash.sh` could show
  nothing. This walks the crashing thread's stack in `UEMinidump.dmp` and symbolizes every value pointing
  into the exe or the mod. It is a scan, not an unwind, so stale frames show too — but it is what turned
  "one ntdll frame" into the two stacks above. Note the `MINIDUMP_THREAD` layout: `Teb` sits at +16 and
  the stack descriptor at +24; reading the former as the latter yields an empty range.

## Mission rewards reach the client (2026-08-24)

Only the host runs mission logic, so only the host ever reached `UMissionLib::AddNonItemRewards` — a
client finished a mission alongside the host and was paid nothing. The host now mirrors the payout and
each machine applies it to its **own** `UPlayerData`, which is what keeps the separate saves consistent.

The grant set was taken from the disassembly at `0x5E71518`, not from `docs/research/05`, which is wrong
about it (docs/research/09 caught the faction-standing claim; the int-vs-float below is a further
correction):

| field | offset | what it actually does |
|---|---|---|
| `XP` | +0x00 | **int32**, `cvtdq2ps` → `AddXP`. Reading it as a float hands `AddXP` a denormal and pays nothing. |
| `Credits` | +0x04 | int32 → `ChangeCredits(credits, *MissionType == Job(2) ? JobReward(5) : Undefined(0), true, false)` |
| `OkkarCredits` | +0x08 | read by nothing here |
| `Standing` | +0x0C | int32 → `IncJobScore`, only when `*FactionGroup != 0` |

Faction standing is never touched by this function. ABI: RCX = `const FMissionRewards*` by hidden
pointer, RDX/R8 = pointers to single enum bytes, R9 = `const FName*`.

The client replays the three primitives rather than calling `AddNonItemRewards` itself, so it never
depends on having the mission's task record — the real function looks one up for its decal unlocks
(and null-checks it: `test rax,rax / je`, which is also what makes `world grant` safe to call with a
`None` name).

Verified end to end: `world grant 500 1000 5` on the host moved **both** players by exactly +1000 credits
and +500 XP, with host `sent=1 applied=0` and client `sent=0 applied=1` (no echo). `verify.py` now has a
`mission rewards reach the client` check, so this cannot rot silently — 24/24.

### Mission ITEM rewards: what the design actually hinges on

There is **no native funnel that grants them**. `AddNonItemRewards` deliberately skips items (hence the
name), and the payout is Blueprint-driven at a station's claim UI (`SetMissionRewardsPending` /
`SetMissionRewardsClaimed` operate on the task record and on register-id 0xE level actors). Two facts
decide the design and only a real mission completion can settle which applies:

- `FTaskSaveGameData` carries the whole `FMissionRewards` — `Items` (`TArray<FItemContainerContent>` at
  +0x10) included — at +0xD8, and `world_state` already mirrors that record, so a client may already know
  what it is owed.
- With solo docking each player visits the station in their own session, so each could simply claim their
  own copy locally and no item would ever need to cross the wire.

If a transfer does turn out to be needed, it must carry the *generated item's state*, not the descriptor:
ES2 items are procedural, so two machines generating from the same `FItemContainerContent` produce
different stats. `UItem::CreateItemFromState` (05E98820) plus `UScriptStruct::ExportText` is the same
pattern `loadout.cpp` already uses for ships. Note `UItem::GetItemState`'s ABI is documented **backwards**
in research 05 (flagged crash-grade by 09) — re-read it before use.

`world items 1` enables an off-by-default log of every `UInventoryLib::AddItemToRespectiveInventory`
grant, on whichever machine runs it, so one real mission completion answers the question.

## Join latency: the mod's share is now ~1s of it (2026-08-24)

Measured host-side from `PostLogin` to the joiner flying its own ship, which is the span the mod can
affect. Two samples after the change agree; the phase breakdown is what matters:

| phase | before | after |
|---|---|---|
| `PostLogin` → `WELCOME` (joiner knows its id) | ~6.5 s | **0.31 s** |
| `WELCOME` → stream starts (client's level load) | — | 6.69 s *(not ours)* |
| ship blob on the wire (60 chunks) | 3.9 s | **0.35 s** |
| apply (respawn with own ship) | 0.4 s | 0.41 s |
| **total** | **11.2 s** | **7.76 s** |

**The blob was paced at one chunk per 50 ms.** Worse than it reads: at this machine's ~21 FPS the
accumulator often needed two ticks per chunk, so 60 chunks took 3.9 s at ~15 chunks/s. Sending several
per tick (8, `shipdata rate N`) is far inside UE's reliable window — 256 bunches per channel against a
whole blob of 60 — and the transfer became a rounding error.

**The first HELLO is always dropped.** Instrumenting both edges showed the client sends it the instant it
has a local `PlayerController`, which measured **122 ms _before_ the host finished `PostLogin`** — so it
lands on a host that is not ready, and the id then costs a full retry interval. The host already knows
the id at registration, so it now sends `WELCOME` unprompted from `coop::OnPostLogin`. `HELLO` stays as
the fallback and as what carries the player's name, and `WELCOME` is idempotent on the client, so
arriving twice is harmless. The retry also went 2.0 s → 0.75 s.

**The remaining 6.7 s is ES2 loading the level, and no protocol change can touch it.** Between `WELCOME`
and the stream the client logs *nothing* — no HELLO retries, no export failures, no ticks — because the
engine is streaming the level and `UGameEngine::Tick` is not running, so neither is ours. The join cannot
finish before that anyway: the player is not in the world yet. Proving this was the point of the
`local PlayerController is up` / `HELLO sent (attempt N)` log lines, which are worth keeping.

So the mod's own contribution is now 0.31 + 0.35 + 0.41 ≈ **1.07 s**, down from ~4.3 s. Chasing the total
below ~7 s means making ES2 load faster, which is not this mod's business.


## XP-on-kill, finally observed (2026-08-24)

It was never firing because **every real kill in the test save legitimately awards zero XP** — three
independent gates, none of them a mod bug:

1. **Level delta.** The award scales XP by the player-level-vs-pawn-level delta and *zeroes* it outright
   at a delta of 4 or more (`and dword ptr [rbx+0xa0], 0x0`). The save is player level 16 parked in a
   starter zone full of level-1 enemies.
2. **The NPCs are worth nothing.** `XPComponent::XP` (+0xA0) reads `0` on the mission ships and turrets
   in S01L01, and their `NPCLevelingData` says `XP=0` too.
3. **Damage share.** `NeededPlayerDamageRatio` (+0xA8) is 0.2 — a player must have done 20% of the
   damage, which a parked harness ship never does.

So "the harness cannot reliably make a parked ship land a kill" was only half the story: even a
successful kill would have paid nothing, which is why this sat unverified for so long.

**How it is verified now.** `UXPComponent::OwnerHealthDepleted` is a reflected delegate (3 params:
Owner, DamageCauser, DamageInstigator), so the harness neutralises exactly those three gates — sets the
component's `XP` to 250, its `NeededPlayerDamageRatio` to 0, and the NPC's `NPCLevel` to the player's —
and then drives the game's own award function. Everything co-op about the path stays real: the
acting-player scope, the `AddXP` redirect, and the client applying the award to its own save.

Measured both directions:

| instigator | host XP | client XP | attribution |
|---|---|---|---|
| host's controller | **+250** | — | `XP kept local=1`, 4 identity shims |
| client's controller | **+0** | **+250** | `XP redirected=1 (250.0)` |

`verify.py` now carries `a client's kill pays the client, not the host`, degrading to INFO where the
location has no NPC with an XP component.

## Why a client could not damage plants or mines (2026-08-24)

Reported from a play test. The cause is a whole class of actor the mod had never accounted for.

ES2's plant enemies (`BP_Cave_Anemone_*`), proximity mines (`BP_ProximityMine_Base`) and similar props
are **level actors with `bReplicates=false` and `bNetLoadOnClient=true`**: every machine loads its own
copy out of the map and simulates it privately. Nothing about them is networked — no channel, no
`FNetworkGUID`, no destruction message. Confirmed on the CDOs and live (`rep=0` on every instance).

That produced two failure modes, both of which read to a player as "I can't hurt these":

- **Ghosts.** Anything the host had already destroyed — cleared before the client joined, or never
  spawned because the save says the location is cleared — still existed on the client, forever. Measured
  in S01L01 with a progressed save: **host 0 anemones, client 16**. Shooting one does nothing on either
  machine, because the host has no such actor to shoot. The same desync was visible in loot: the client
  held five `BP_ItemContainer_C` the host did not.
- **No damage feedback.** Where both machines do have the actor, the client's fire is applied on the host
  (a client never damages anything itself), the host's copy dies — and the client's copy never hears,
  staying whole and apparently invulnerable.

Neither could be fixed by the existing NPC mirroring, which is keyed on a guid and bails at
`if (!guid) return`, and which only scans actors it can identify that way.

**Identity is the path name.** Level actors are stably named and both machines load the same map, so
`/Game/Maps/.../S01L01:PersistentLevel.BP_Cave_Anemone_patch2` means the same anemone on both — verified
by resolving a client path on the host. Only `PersistentLevel` actors are reconciled: streamed sublevels
can legitimately differ between machines, and "the host does not have it" would then be the wrong
conclusion (the host and client genuinely differ on the DLC mission sublevel in S01L01).

Three parts, all keyed by that path:

| | what it fixes |
|---|---|
| `NRQ`/`NRD` reconcile on join | the client retires level actors the host does not have — 16 ghosts gone |
| `NHP` health poll (path-keyed twin of `NH`) | the client's copy visibly takes damage instead of only vanishing |
| `NRD` from the `AESPawn::Destroyed` hook | the host's kill actually removes the client's copy |

Verified live: 16 → 0 ghosts on join; destroying a shared actor on the host removed the client's copy;
host health 1 → 0.5 followed on the client (`sent=2 / applied=2`). `verify.py` grew
`the client holds no level actors the host destroyed` and is 26/26.

**The first query is always dropped**, exactly like the first HELLO: the client has a local controller
long before the channel will carry anything. The reconcile therefore waits for the handshake
(`players::LocalId() > 0`), retries every 4 s up to five times, and the host *always* answers — even with
an empty list — so the client knows to stop.

## A joining client inherited the host's hull condition (2026-08-24)

Reported: "the first time the client joins the hitpoints are zero, then if it gets destroyed the client
gets full hitpoints."

Both halves are one bug and one correct behaviour. The loadout substitution replaces a joiner's ship
**items** but not its **condition**: the pawn the host spawns takes its hull/armour from the host's own
`UPlayerData`, so the joiner's bars read whatever the host's saved ship was. The second half is
`respawn::DoRespawn` calling `RestoreHitpoints` — dying was simply the first thing that ever wrote a
sane value.

Established by provenance, using the blob-rewrite the loadout test already has:

| | client's ship hull on the host |
|---|---|
| blob rewritten to `Health=1.000000`, before the fix | **0.01** (the host's saved value) |
| host's LIVE hull set to 0.6, blob still `Health=1.0` | **0.01** — so it is the host's *saved* data, not its pawn |
| same blob, after the fix | **1.000** |

The exported `FShipDataState` does carry the client's own condition — `Health=` (hull ratio) and
`ArmorRatio=` — it was simply never used. The host now parses both when it stashes the blob and applies
them to the pawn it spawns for that player, through `SetCurrentHitpointsWithRatio` so the bars and
delegates follow. `shipdata stash` shows the parsed values, and `verify.py` compares what the client sent
against what its ship actually has on the host (27/27).

**Proving the first-join path needed a distinguishable value.** In this save the client's own condition
(0.010) is identical to what the bug produced (the host's 0.010), so a first join cannot tell the two
apart — the initial "verified" reading was inconclusive, and only the forced re-apply proved anything.
Re-run properly with `shipdata tweak Health=0.010000 Health=1.000000` set on the client *before* it
connects: the joiner then comes up at 1.000 where it used to come up 0.010.

**The joiner can still look wrecked, and be correct.** The condition now transferred is the client's own,
so a save parked at 1% hull produces a 1% hull joiner. `shipdata repairjoin 1` on the host overrides that
and hands every joining player a repaired hull (off by default — it otherwise erases real damage).

**Careful reading the harness save:** its ship is genuinely at 1% hull. Plain single player, no co-op
involved, reads `HitpointRatio = 0.01` with full shields — so "both ships show 0.01" in a test session is
the save, not a bug. That cost a detour before the provenance test separated the two.


### Two console switches were never wired (2026-08-24)

`shipdata rate N` (chunk pacing) and the first cut of `shipdata repairjoin` were both added as
`if (a[1] == "...")` statements while `CmdShipData` dispatches on an if/else-if chain over `sub` — the
edits matched nothing and were silently dropped. The pacing itself was live (8 chunks/tick, which is what
the join-latency measurement recorded); only its tunability was missing, despite being named in a commit
message and in this file. Both are wired into the chain now. Worth remembering: a switch that is declared
but never reachable reads exactly like a working one in the source.

## The rejoining client flew the host's ship (2026-08-24)

Reported: the client spawns damaged, its armour plating vanishes after a scratch, its shield is minimal,
and **"the stats are like the ones of the host"** — then it dies once and everything is correct.

That last clause is the diagnosis. `g_applied` is what stops the host re-substituting a loadout on every
blob, and it is keyed by **player id** — but a rejoin reuses the id. Since docking became a disconnect and
a reconnect (plan B), and since freed slots are now reused promptly, every undock came back into slot 1
with `g_applied[1]` still set from the first join. No substitution respawn was armed, so the client kept
flying the **placeholder the host had built from its own `UPlayerData`**: the host's ship model, the
host's stats, a near-empty shield. Being destroyed was the only way out, because that respawn spawns
through the substitution again.

This was visible in this very file three commits earlier — "a rejoining client into a reused slot never
gets its own ship re-applied" — noted while chasing something else and never fixed. The two changes that
made rejoins routine turned it from a corner case into every dock.

`loadout::OnPlayerJoined(id)` now clears that player's `applied` / `respawn` / `recvBuf` / `condition`
state from `coop::OnPostLogin`, so any login — first, rejoin, or a reconnect after a bounced auto-join —
applies the ship again.

Verified with ship provenance rather than by eye: the client rewrites its blob to `ship_heavy_bomber`
while the host flies `ship_medium_sentinel`. After a full dock round trip the host's copy of the client's
pawn is **`ship_heavy_bomber`** — before the fix a rejoiner came back as the host's Sentinel.

Shields are also brought to full on join now. The blob carries no shield ratio (shields are not saved
condition, they regenerate), so a freshly joined ship came up with a near-empty bar — which is what
"the shield are minimal" was.

### The test save's ship is at 1% hull — measure before blaming the mod (2026-08-24)

`GetCurrentHitpoints` / `GetMaxHitpoints` on the host's own ship read **8.36 / 835.59**. Plain single
player, no co-op loaded at all, reads the same `HitpointRatio = 0.01` with full shields, so this is the
save, not the session. Both machines load copies of it, so both players legitimately spawn at 1% — and
ES2's hull does not regenerate, so it stays there until repaired at a station.

This cost time twice: once when "both ships show 0.01" looked like the condition bug, and again when
"the host and client have no health" looked like a regression. The cheap check is
`call <healthComponent> GetCurrentHitpoints` for an absolute number, or loading the save in a single
instance with no co-op at all.

`shipdata repair [id|all]` (host) sets every player's hull, armour and shield back to full — the host
owns every pawn, so repairing a client's own copy would just be overwritten by the next HP mirror a
tenth of a second later. `shipdata repairjoin 1` does the same automatically for anyone who joins.

### Mines and loot containers are not pawns (2026-08-24)

The first pass at unreplicated level actors scanned `ESPawn`, which covers the plant enemies (cave
anemones are pawns) and nothing else:

```
AProximityMineBase  ->  AActor      (not AESPawn)
AItemContainer      ->  AActor      (not AESPawn)
```

So mines stayed indestructible from a client and every loot container the host had already emptied stayed
standing on the client — the commit that claimed "plants, mines and other level props" only ever
delivered plants. The mechanism was verified on a pawn and assumed to generalise; the class hierarchy
says otherwise.

Now fixed properly:

- the reconcile and the health poll walk `ESPawn`, `ProximityMineBase` and `ItemContainer` (mines carry a
  Health component, so their damage mirrors like an NPC's; containers only need the ghost sweep);
- destruction hangs off **`UWorld::DestroyActor`** instead of `AESPawn::Destroyed`. Every destruction
  funnels through it — `AActor::Destroy` and `K2_DestroyActor` both land there — so one hook covers every
  class. It runs for every projectile and effect too, hence the `bNetStartup` byte check first:
  UE's own "placed in the level, not spawned at runtime" flag, before anything builds a path string.

Measured on the same progressed save: the query went from 17 paths to 34, the client retired 33 ghosts on
join (16 anemones plus the containers), and destroying a shared level actor on the host removed the
client's copy through the new funnel.

**Runtime-spawned actors are not ghosts.** They get UE's `_2147xxxxxxx` names, which differ on every
machine, and each side spawns its own. The mod skips them for free (no `bNetStartup`), but the first
version of the harness check compared name sets and flagged one as a ghost — a failing check that was
right about the difference and wrong about what it meant.

## Ore and crystal mining did not exist for a client (2026-08-24)

Reported: the client cannot mine. It is worse than that — **the client could not see the ore at all**.

`BP_Minable_*` derives from `AMinableBase` (a fourth native base after ESPawn, ProximityMineBase and
ItemContainer) and, like the rest of that family, is `bReplicates=false` / `bNetLoadOnClient=true`. But
unlike them it is **spawned at runtime** by the location generator, and UE does not run gameplay spawns on
a client. Measured across two locations:

| location | host nodes | client nodes |
|---|---|---|
| S01L02 | 4 | **0** |
| S01L03 | 9 | 2 |

Being runtime-spawned they have no stable path either (`BP_Minable_Resource_Aetheum_C_2147447036`), so
the path-keyed reconcile used for plants and containers cannot identify them.

**They take replication fine once asked — the catch is relevancy.** `SetReplicates(true)` alone changed
nothing, because these are static props far from the players (the client's ship measured ~1.1M units from
the nearest node) and UE culls them. `bAlwaysRelevant` plus `SetReplicates` makes the whole set appear,
and from then on UE owns their spawn and destruction: verified 4/4 visible, and destroying one on the host
took it off the client too. They also carry a NetGUID afterwards, so the existing guid-keyed health
mirroring covers them for free. Applied only to runtime-spawned props (`combat share 0/1`); level-placed
ones keep the path treatment, which is cheaper.

### The third drop entry point was never hooked

Mining a node drops by **resource ID**, and `UGameplayLib::SpawnPickupFromItemID` (05E3EDB0) was the one
pickup-spawn function `loot.cpp` did not hook — despite already declaring its typedef and *calling* it on
the client to spawn a mirrored drop. So a mined resource existed only on the host: measured host 3
pickups / client 0, with `loot` reporting `sent=0`. Hooked now, and verified through `loot test
ore_iron_common 1`: host `sent=1`, client `applied=1`, client pickups 0 → 1, each player collecting their
own instanced copy.

**Not verified:** that ES2's actual mining beam routes its drop through that function. It is the only
ID-based spawn entry point and the node drops by `ResourceID`, so it should — but the harness cannot fire
a mining laser, and `OnAutoHarvesting` (the auto-harvest perk callback) produced no drop. One real mining
session settles it: `loot` on both machines shows `sent`/`applied` moving.

A minable has no health component at all — it carries `RemainingYield` (8 on a fresh iron node),
`ResourceID`, a `LootDropComponent` and instanced meshes. `ApplyDamage` does nothing to it, which is why
an early attempt to "destroy" one and watch the drop proved nothing.


### Sharing runtime props: keep it to resource nodes (2026-08-24)

The first cut of `ShareRuntimeProp` shared every runtime-spawned actor in `kUnreplicatedClasses`, which in
one session quietly replicated **nine live proximity mines** and two containers to the client alongside
the four ore nodes. Mines are gameplay actors that detonate, and ES2 counts hostiles for its cruise-mode
gating (`EventCruiseModeBlocked`, `EventCruiseModeEnemiesTooClose` on `AESPlayerController`) — so making a
client suddenly aware of nine of them changes how its flight behaves, which is exactly what a "I can only
fly in cruise now" report sounds like.

Mining needs the ore to exist on the client and nothing else, so sharing is restricted to `MinableBase`.
Widen it again only with a reason and a test. `combat share 0/1` still toggles it, and the log names every
actor it shares — worth reading after any change here, since the class list is the whole blast radius.

Cruise state itself is not inspectable from the console: it lives on `AESPlayerController` as delegates
and private members with no reflected properties, so `props pc` shows nothing. Diagnosing a flight-mode
report means bisecting switches, not reading state.

## "The other player is permanently cruising" — a second pawn steals the ship's stats (2026-08-25)

Reported as the client flying in cruise mode while the game said it was not. The client was fine; the
**host** was slow. ES2 treats "the player's ship" as a singleton, so when a second player pawn
initialises it takes the ship's movement stats and leaves the first pawn at the class default:

```
MaxSpeedBackward / MaxSpeedStrafe / MaxSpeedHover:  7650  ->  4500   (Sentinel)
```

`MaxSpeedForward` is item-driven (`AttributeID=cruise_speed`) and survives, which is why the degraded ship
still flies forward at roughly the right speed while reversing, strafing and hovering are all wrong — and
why the healthy player looks like they are cruising.

Established by measurement, not inference:

- single player, same save, no co-op: **7650** — the ground truth;
- hosting alone, listen server up, no client: **7650**, pawn unchanged;
- the moment a client joins: host **4500**, client 7650, **and the host's pawn was never respawned** —
  its inventory and weapons are intact, so ES2 recomputed the values rather than rebuilding the ship;
- with `shipdata off`: still 4500, so the loadout substitution is not involved;
- after fixing only the host: host 7650 and the **client** went to 4500 — the same theft, mirrored, since
  on the client machine it is the host's remote pawn that initialises second.

It is not something the mod can prevent at the source, so both machines guard their own local pawn: keep
the highest `BaseValue` seen for the current pawn and put it back when it drops. Real buffs and debuffs
go through the `Modifiers` array beside `BaseValue`, so guarding `BaseValue` does not fight them, and a
refit or respawn is a different pawn, which re-baselines. `shipdata stash` shows the baseline and a
restore count; `verify.py` asserts both players report the same speed (30/30).

**Snapshotting at `PostLogin` is too late** — the values are already 4500 by then, so the reset happens
earlier in the join than any hook the mod has. Hence the rolling baseline rather than a before/after pair.

## Loot drops are the host's exact item, not a re-roll (2026-10-01)

ES2 items are procedural: `UItem::Seed`, rarity, affix and attribute rolls are generated per instance, so
announcing a drop as "template + level" (`LOOT`) gave every client a different item from the one the host
saw fall. The host now exports the generated item with `UItem::GetItemState` (member, `(this, sret)`,
constructs into the sret buffer — verified at 0x5E9B958) and `UScriptStruct::ExportText` on
`FItemState` (464 bytes, TArrays + TMaps), and sends it chunked as
`LOOTS|<drop>|<seq>|<total>|<x>|<y>|<z>|<chunk>` (480-char chunks, like the ship blob). The client
imports it into a constructed `FItemState`, rebuilds the item with `UItem::CreateItemFromState` (pure
data: `NewObject<UItem>` + template/affix/attribute lookups, no world or player data, so it is safe on a
client) and spawns it through `SpawnPickupFromItem` on the tick. `LOOT` remains the fallback when the
export fails; `loot state 0` forces it.

Verified: `loot test coil_gun 12` on the host -> client pickup with the same seed/rarity/level
(`loot items` on both sides), checked by `verify.py`.

Note: `coop-session.sh` defaults to the NEWEST autosave, and `verify.py --travel` creates one, so the
default test save drifts and old ones rotate out — pin them with `--save` and keep a copy in
`run/backup/SaveGames/` (S01L02 `ES2__AUTO_2026.08.24-22.40.36`, S01L01 `ES2__AUTO_2026.10.01-21.43.40`).

## The speed guard was defending the wrong number (2026-10-01)

**Correction to the section above on the "permanently cruising" second pawn.** Its premise — 7650 is the
ship's real MaxSpeedBackward and a second pawn resets it to 4500 — is backwards. Vanilla single player,
same saves, no mod session: the ship arrives from a jump at 35000 and settles at **4500** once the arrival
ends (15-20 s in S01L01, ~50 s in S01L02). 4500 is the real value; 7650 was a wrong value the guard then
protected, and `verify.py` compared two wrong numbers that happened to agree.

ES2 derives these three stats in exactly one place,
`UShipMovementComponent::SetStrafeHoverBackwardFromForwardSpeed` (0x18C6B74):
unless `bAllowOnlyForwardBoost`, Backward = Strafe = Hover =
`MaxSpeedForward.AttributeValueFromItem->Value.CurrentValue * StrafeHoverBackwardSpeedFactor`
(cruise_speed 9000 × 0.5 = 4500). The guard (`loadout::LocalShipSpeedTick`, both roles, 1 Hz) now checks
our own ship against that formula and, when it disagrees, runs ES2's own function. It used to keep the
highest value ever seen — which, started from a post-jump save, locked in the 35000 arrival speed for the
whole session (that is the verify failure above: host 35000).

**The arrival boost could leak for good.** Arriving from a jump is cruise mode: the jump drive adds 6 speed
modifiers (`UJumpDriveComponent::CruiseModeModifiers`, cruise_speed 9000 -> 70000) and removes them when
cruise ends. Those modifiers sit on the ship's item attributes, which belong to the process-wide
UPlayerData and outlive the pawn; only the jump drive holds their handles. A client that loads a save and
connects within the arrival window tears its world down mid-cruise, the jump drive dies with the handles,
and the boost stays on the attribute forever (the client above: 59500 for the whole session). Calling
`SetCruiseMode(false)` on such a ship dropped 35000 -> 4500 instantly in a live test, so `APawn::EndPlay`
is hooked: a player ship leaving play while still in cruise ends cruise first
(`shipdata stash` -> `cruiseEndedAtEndPlay`). Verified: the same mid-arrival connect now lands both
players on 4500, and `verify.py` passes on both saves (S01L01 29/29, S01L02 with `--travel` 31/31).

## Joining from inside the game: Steam "Join Game" + LAN rows (2026-10-01)

**Steam, game already running.** Steam does not relaunch a running game, so there is no `+connect` on
the command line; the connect string arrives as `GameRichPresenceJoinRequested_t` (264 bytes, string at
+8), which UE's Steam subsystem receives in `FOnlineAsyncTaskManagerSteam::OnInviteAccepted`
(0x52B4C18, `(this, callback*)`) and ES2 then ignores. `steamp2p` hooks it, records the string (it runs
on the online thread, from `SteamAPI_RunCallbacks`) and `menu` takes it on the game thread into the same
pending-join path the invite launch uses: immediately from a loaded map, deferred from the main menu,
ignored with a log line while already in a session. `steam joinrequest <connect>` injects one for tests —
a real one still needs a second Steam account.

**LAN.** `lan.cpp`: an IP listen server broadcasts `ES2COOP1|nonce|port|players|max|world|name` on UDP
27200 every 2 s (to 255.255.255.255 and to 127.0.0.1, since a same-machine instance does not reliably get
the broadcast); every instance collects them (SO_REUSEADDR, so two local instances share the port), keyed
by nonce, 7 s expiry. With MULTIPLAYER off, menu.cpp's four lobby rows list them as `JOIN <name> (n/4)`
and a pick arms the join. `lan` shows what was heard; `menu slot <i>` simulates a row click. Verified:
client at the main menu showed `JOIN  Host (1/4)` (screenshot), a pick + load joined on attempt 1, and
`verify.py` 31/31 on that session; `verify.py` now also checks the client hears the host's beacon.

**Test-method trap, not a bug:** `exec open Map_MainMenu` followed by a console `LoadGame` crashes ES2 in
`UUiLib::ClearWidgetStacks -> WidgetStacks::DestroyAllWidgets` (null read) — reproduced with the menu
injection off (`menu on 0`), so it is ES2's widget stack state on a main menu reached that way. Players
load through the menu's own LOAD screen and the harness loads from EntryMap; neither hits it.

## Task records the client's save lacks (2026-10-01)

`MT` only updates records the client already has, so a host further into the campaign used to leave the
client's mission log silently behind. Now a missing record is requested (`MREQ|<id>`, once per 30 s per
id); the host exports its `FTaskSaveGameData` with `UScriptStruct::ExportText` and queues it, chunked, on
the same paced per-player queue as the join snapshot (`MREC|<id>|<seq>|<total>|<chunk>`); the client
imports it into a constructed struct on the tick and appends it with ES2's own
`TArray<FTaskSaveGameData>::Insert(const TArray&, int)` (0x5D8C718, `(this, items, index)`, 320-byte
elements), which grows the array and copy-constructs the TArray/TMap members. The `MT` that triggered the
request is parked and re-applied after the insert, because a live update can overtake the queued record.

Verified with mismatched saves (host `ES2__AUTO_2026.08.24-22.40.36`, client the older
`ES2__AUTO_2026.08.20-12.44.41` from `run/backup`): the client lacked 5 records, requested 5, added 5,
0 failed, and `world record <id>` (exported text, size + FNV-1a) is identical on both machines for all
five. `verify.py` 32/32 on that session, 34/34 (`--travel`) on a same-save session.

## Cutscenes play for clients too (2026-10-01)

Observed live with `S01L04_Cutscene_M007_004` (save `ES2__AUTO_2026.10.01-23.17.34`, pinned in
`run/backup`), driven by hand on the host with `call <CutsceneSubSystem> LoadCutscene <name>` and
`call <its CutsceneLevelScriptActor> PlayCutscene`:

- **Loading needs nothing from us.** The host's `LoadCutscene` streams the cutscene level in and UE's
  level-streaming replication brings it — level script actor, sequence, helper proxies — to the client.
- **Playing did not reach the client.** `PlayCutscene` is Blueprint-only (no native body); it calls
  `UCutsceneSubSystem::NotifyPlayCutscene` with the level's *package path* and its 3 helper proxies
  (`BP_CutsceneHelper_ESPawnProxy_C`, part of the cutscene level, so present on both machines). The
  client's copy of the sequence sat `Stopped` while the host's played. Calling `PlayCutscene` on the
  client's own copy plays it there, dialog subtitles included.
- **The end is not a reliable call either.** `GoToEndAndStop` on the host's player (what a finish or skip
  amounts to) did not call `NotifyCutsceneFinished`, and calling the level script's
  `NotifyCutsceneFinished` does not stop a sequence.

So: the host forwards the start from the `NotifyPlayCutscene` hook (`CSP|<package path>`, path form only,
deduped), then watches its own sequence player and sends `CSF|<path>` when it stops playing. The client,
on the tick, finds its copy of that level's script actor (retrying 10 s while the level streams in) and
calls `PlayCutscene`; on `CSF`, a copy still playing is ended with the player's `GoToEndAndStop`, so its
own end-of-sequence events run. `cutscene` shows forwarded / mirrored / ended / failed.

Verified: host start -> client `Playing` (screenshot: letterboxed cutscene on the client); host skip ->
client `Stopped`, HUD back (screenshot); `verify.py` 31/31 on that session. Not yet seen: a cutscene
started by a real mission (its proxies may then include the player's own pawn — those would be the host's
pointers, which the client never receives; the client plays with the level's helper proxies).

## Four fixes from the 2026-12-24 audit (2026-12-25) -- NOT yet run live

Findings 1, 2, 3 and 5 of `docs/audits/2026-12-24-audit.md`. Checked by running the real `travel.cpp`,
`respawn.cpp` and `loadout.cpp` against a fake engine on Linux, where the old code showed all four bugs and
the new code none. The game itself has not run this build.

- **Ship transfer.** Chunks are split up front (`text_chunks.h`), so the announced total is exact. No `SDOK`
  within 10 s means a resend, three at most, then an `ERROR` line in the client's log.
- **Hosting across a jump** no longer needs a connected player. `travel::OnSaveLoad` marks a save load, which
  still ends hosting when the host is alone.
- **"Joined" means `coop::Welcomed()`**, not net mode Client, which also reads true while an `open` is in
  flight. Used by the reconnect loop, the menu join and the "did we leave a session?" test.
- **Respawn** re-possesses the old pawn and tries again when `RestartPlayer` spawns nothing.

To check live: `verify.py --travel`; a host-only session that jumps with `goto` and must still be listening;
a client that is docked while the host jumps; `connect` from a loaded map before the host is up.

## Late-join hitpoints and the version check (2026-12-25) -- NOT yet run live

Findings 4 and 6 of the same audit, checked the same way (real `coop.cpp`, `combat.cpp` and `players.cpp`
against a fake engine).

- **Hitpoints.** The host reports only changes, against one shared "last sent". `combat::ResendNpcHp` forgets
  those values (not the announced deaths) when a client's first transform arrives, the first sign that it is
  past its loading screen. Waiting for the ghost query, as the audit suggested, would miss a client with
  nothing to ask about.
- **Values for an NPC that has not replicated yet** are held on the client (`g_heldHp`) and applied when it
  appears. An entry goes only after a later pass finds the values still there, in case the actor initialises
  its own hitpoints after we wrote. `combat` shows `heldHp / landed / expired`; expired should stay 0.
- **Version.** `scripts/build.sh` stamps `git describe`. The host's goes out as a third `WELCOME` field, the
  client answers `VER|<version>`. Older builds ignore both, and are recognised by their silence.
- **The message on screen is the unproven part.** It goes through `AESHUD::AddLogMessage`, whose parameters
  are not in the SDK. The mod reads them by reflection and calls it only if everything besides the one text is
  a plain value; otherwise it logs `cannot show notices on the HUD: AddLogMessage(...)`. The log line
  `WARNING: ES2-MP version mismatch` is written either way.

To check live: `coop notice hello` in a session, and look for it on the HUD; damage an NPC, connect a client
and compare its bars; `coop` on both sides for the versions.

## Player limit (2026-12-25) -- NOT yet run live

Finding 7. The engine already refuses a surplus joiner at login (`AGameSession::AtCapacity`, "Server full."),
but it counted to 16. `players::EnforceLimit` writes 4 into the live `GameSession` from the host tick, because
every map creates a new one. A client's screen gives no reason for a refusal; only LAN rows show FULL.

To check live with two instances: `maxplayers 1` on the host, then `connect` on the client. It must not get
in, and the host must log no `PostLogin` for it. `maxplayers 4`, connect again, and it must. Then jump:
`maxplayers` must still read 4 on the new map.

## Join snapshot pacing (2026-12-25) -- NOT yet run live

Finding 8. `DrainJoinQueue` sent 8 reliable messages per frame. Now 60 a second per joiner, and only while
that joiner's transforms keep arriving (pause after 0.5 s of silence): during its level load a client
acknowledges nothing, so any fixed rate would pile up there. NPC hitpoints wait for the first transform too.
A live `MT` removes the same task from a waiting snapshot, which would otherwise arrive later with older values.

`world` counts `snapshot=`. A save with 300 records takes about 5 s after the joiner starts flying; the host
logs `queued ... for joiner` and then `queued message(s) sent`.

## The rest of the audit (2026-12-25) -- NOT yet run live

Findings 9 to 15 and the "Low" list. The decisions that need no engine are in `mod/src/rules.h`, tested by
`mod/test/rules_test.cpp`; the rest was checked with the real sources against a fake engine and, for the console
and LAN discovery, real sockets on Linux.

- **Loot** goes through a line per player, paced like the join snapshot (`es2coop::Pacer`, now used by both).
  A line holds 2000 messages; beyond that whole drops are skipped and counted (`loot`: `queueFull`). The host
  logs `[loot] largest item so far: N bytes in M messages`: real sizes have never been measured.
- **Missions.** On its first word about a task the client compares it with its own record. If its own is further
  (finished, or a later stage or progress), that task is left alone until the host has caught up; after that it
  follows the host in both directions, so a mission that fails or restarts in the session does so for everyone.
  While a task is held back the two HUDs can show different objectives. `world` counts it as `kept ours`.
- **World changes** are told apart by address, array index and serial number (`ue::ObjectChanged`). UE hands out
  the serial only when something first takes a weak pointer, so 0 turning into a number is not a new world.
- **Pause.** `PauseCount` lets a pop through in a session only when its push went through before the session. Both
  counts are dropped on a world change, because what ES2 does with its own counter there is not known.
- **Console.** The connection is closed when its first line is an HTTP request line, which covers a page's POST
  and a WebSocket. Any program on the same machine can still use the console.
- **Component lookups** remember, per actor class, the property offsets whose declared class can hold the wanted
  component. An offset that is empty now is still looked at next time.

To check live, besides `verify.py --travel`:
- kill something that drops a lot, and compare `loot items` on both sides; read the largest-item line;
- join a host whose save is behind: `missions` on the client must keep its own state, and `world` must count it;
- open the pause menu, host from it, close it: the game must run, also after going back to single player;
- skip a cutscene on the host while the client is still loading it;
- damage a few enemies with the client: bars, aim and locks still depend on the component lookups;
- `goto` from the client's console still takes both along.

## Station menus for a client (2027-01-02)

Everything a menu does changes only the client's own `UPlayerData`. Three things have to reach the host:

- **Gear.** The ship used to be sent once per session. `RefitTick` exports it again when a station visit or a menu with
  a mouse cursor has been closed for 1 s and sends it if `ShipKey` (`ship_text.h`) differs. Cargo is left out of the
  comparison: the host has no use for it. The host swaps the pawn and keeps its place and condition.
- **Repairs.** `RepairCurrentPlayerShip[Completely]` heals the client's own pawn, which the host's next `HP` message
  overwrites. The client sends `FIX|hull|armor`; the host only ever raises the ratios.
- **Ship change.** `ReloadLocationAfterShipChange` opens the SAME map standalone, which looked like leaving for a
  station interior. Landing alone on the session's own map now arms the reconnect.

- **Ammunition.** Each machine counts a shot down by itself, so only refills in flight diverged: the host's copy stayed at
  0 and fired nothing while the client saw its own missile leave. `AmmoTick` sends the secondaries' `Ammo` once steady
  for 0.5 s, and every 10 s; it is not part of `ShipKey`, or every visit after a fight would swap the ship.

- **The trigger.** ES2 checks `bIsMovementBlocked` inside `InputStartFire*`, and the host's copy of a client's controller
  is never blocked, so the client has to check before it sends the press (`TriggerBlocked`).
- **Launching from a test:** call `CloseMenu` on the station's `MenuWidget`, which is what the Launch button does. The
  station's own `Undock` launches too, but leaves the menu on screen.
- **Everyone docks at the same spot.** The ships do not push each other, but they are drawn inside each other. `HangarTick`
  puts the other ship on the local `APlayerController::HiddenActors`; `bHidden` would replicate and hide it from its owner.
- **Missions can pay without `AddNonItemRewards`**: `S001` calls `ChangeCredits` from its own Blueprint when the trader has
  finished talking. `UGameplayLib::execChangeCredits` catches that (`FFrame::Object` is the script that pays).
- **A client's copies of mission actors pay as well** once their dialogs run to the end, so both routes pay nothing there
  and the host's `MR` message is the only payment.
- **Dialogs in menus run on `UESGameInstance::MenuTimerManager`**, which nothing makes tick on a client (no game mode).
  The mod calls `RegisterMenuTimerManagerTickFunction` once per world.

- **Story films** are the map `Cinematics?Movie=<n>`. The player there is a `DefaultPawn`, not an `AESPawn`: reading its
  ShipData crashed `AmmoTick` in v0.3.5. Nobody hosts or joins there (`IsFilmMap` in `travel.cpp`).
- **`UGameplayStatics::OpenLevel` takes its FString by value**: the callee frees it, so empty ours after the call.
- **Mission steps are actors that only the host spawns.** The client has the records but not the actors the HUD is fed
  from, hence `HUDT`. Tutorial hints: see "What the story hands out".
- **Scenes fly the host's own ship**, with `bIsMovementBlocked` set meanwhile. `KeepTogetherTick` compares before and after.
- **The dialog queue outlives the map**, the sound its first line waits for does not. Cleared when a client changes world.

**Spawning any ship docks the host again.** `SpawnDefaultPawnAtTransform_Implementation` ends with
`ADockableStation::DockPlayer` when `UPlayerData` says docked; 0.5 s later `ImmediateDock` takes the lock on the host's
controls a second time. Skipped while a remote player's ship spawns (`H_DockPlayer`).

**A station can hang on a ship that is not replicated** (`BP_Ship_Tareen_C_1`, S01L01, `bReplicates` off). Each machine
simulates its own copy, and the host's docked ship arriving by replication set the client's copy drifting.
`FindStationCarriers` takes such copies out of the simulation.

Gotchas:
- **Oversized stacks in a save can crash the game, with or without a session.** A save with 4,000 `augment_part` in two
  slots is fine until one more is collected: `UInventory::ChangeItemAmountOfType` splits them into ~1,345 slots, and the
  in-game menu built on the next map load makes ~1,000 UObjects per slot, past the 2,162,688 limit. Reproduced solo.
  Looked like a ship-change bug because a part happened to float near the station.
- Open: twice on 2027-01-02 a map unload crashed in `FMovieSceneEntitySystemGraph::Shutdown` (write to 0x28: a graph
  node whose system is already gone), once solo, once as host. 29 further solo jumps each on v0.3.3 and on this build
  did not reproduce it. The mod does not touch the sequencer; cause unknown.
- `uiwatch on` logs every 1,000th widget made in one frame, so a burst that kills the game can still be read.
- `props` cuts long arrays off after about nine entries; count with the `[N]` or use `shipdata export`.
- Autosaves push the oldest ones out: a pinned test save can vanish from `SaveGames`, and `LoadGame` on a missing file
  is a fatal error.

## What the story hands out (`story.cpp`)

- Op `ST|seq|total|chunk`, reassembled to `SHIP`, `DEV|id`, `TOK|id|value`, `ITEM|list|cat|index|<FItemState>`,
  `HINT|id|delay` or `CARD|param=value...`. Only calls whose calling script is a `MissionTaskBase` count as the mission's.
- A client close to the action runs the mission's script itself and often has the item, or shows the hint, already.
  So items are skipped when one of that kind is held, and hints wait 1.5 s and are dropped when our own copy showed them.
- `UPlayerData::ChangeToStolenOutlawShip` wipes **all ships, cargo and credits**. The client runs it only with at most one
  ship, level 2 or below, and M001 not finished before this session (`world_state::FinishedWithHost`; the completion
  message arrives just ahead of the ship). `ChangeToOkkarShip` and its way back, late in the story, are not mirrored.
- `FindClass("X_C")` finds native classes only. Blueprint classes need the full path.

## How a player's ship looks on a client

- On the host a ship has its ShipData before its construction script runs; on a client it arrives after, so the parts stay
  the Blueprint's stock ones. `loadout::BuildLook` calls `ApplyShipData`, then the ship's own `UpdateShip`. Without the
  second the material instances of the old meshes stay in `OverrideMaterials` and the hull glows.
- The host sends each player's ShipData to the others (`SHIPOF|<PlayerState id>|...`).

## Where a joined player is put

- `KeepTogetherTick` waits for the player's own ship (`loadout::Applied`); the stand-in pawn is replaced a moment later.
- Free space is tested with sphere traces on the visibility channel; the other channels miss the rock in S01L11. Some rock
  built for a scene has no collision at all. During a scene the place is therefore taken from the track the host's ship
  has just flown.

## Open screens at a map change

ES2 keeps open screens in a list that outlives the map and empties it in `ESOpenLevel` and `AESGameModeBase::EndPlay`; a
client goes through neither. The film's player controller pushes a screen in `BeginPlay`, ES2 asks the topmost old one for
its player and crashes (`WidgetStacks::PushWidgetImplementation` -> `GetLocalPlayer`). `authority::CloseWidgets` empties
the list before any `UEngine::Browse` of a client. `new-game-test.py` keeps a hint card open when the film starts.
