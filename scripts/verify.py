#!/usr/bin/env python3
"""End-to-end co-op verification against a live host+client session.

Assumes `scripts/coop-session.sh --kill` has already brought both instances up
(host console 27100, client console 27101). Prints PASS/FAIL per check.

Usage: verify.py [--travel]      (--travel also exercises a co-op location jump, ~2 min)
"""
import subprocess, sys, os, re, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOST, CLIENT = '27100', '27101'
results = []
skipped = []      # checks that found nothing to measure this run

def con(port, cmd, t=120):
    try:
        return subprocess.run(['python3', os.path.join(ROOT, 'scripts/console.py'), port, cmd],
                              capture_output=True, text=True, timeout=t).stdout
    except Exception as e:
        return f'<console error: {e}>'

def check(name, ok, detail=''):
    results.append((name, ok, detail))
    print(f'{"PASS" if ok else "FAIL"}  {name}' + (f'   [{detail}]' if detail else ''))
    return ok

def skip(text):
    skipped.append(text)
    print(f'INFO  {text}')

def main():
    do_travel = '--travel' in sys.argv

    hs, cs = con(HOST, 'status'), con(CLIENT, 'status')
    check('host is a listen server', 'netmode=ListenServer' in hs, hs.split('\n')[1][:70] if '\n' in hs else '')
    check('client is a net client', 'netmode=Client' in cs, cs.split('\n')[1][:70] if '\n' in cs else '')
    hw = re.search(r'world=(\S+)', hs); cw = re.search(r'world=(\S+)', cs)
    check('both in the same world', bool(hw and cw and hw.group(1) == cw.group(1)),
          f'{hw.group(1) if hw else "?"} vs {cw.group(1) if cw else "?"}')

    pl = con(HOST, 'players')
    n = re.search(r'count=(\d+)', pl)
    check('host registry has 2 players', bool(n and int(n.group(1)) == 2), pl.strip().split('\n')[0])
    check('client knows its player id', 'localId=1' in con(CLIENT, 'players'))

    coop = con(HOST, 'coop')
    rx = re.search(r'rx=(\d+)', coop)
    check('client ship transforms reaching the host', bool(rx and int(rx.group(1)) > 0), f'rx={rx.group(1) if rx else 0}')
    # The p1 ROW specifically: `coop` prints one per registered pawn, the host's own p0 included, and
    # a bare substring test would pass on any of them.
    p1row = re.search(r'^\s*p1\s.*$', coop, re.M)
    check('client owns its own movement (no rubberbanding)', bool(p1row and 'repMove=0' in p1row.group(0)),
          p1row.group(0).strip() if p1row else 'no p1 row')

    ti = con(HOST, 'travelinfo')
    check('world origin shifting disabled', 'worldOriginShiftingStack=0' in ti and 'bUseWorldOriginShifting=0' in ti)

    # The client streams its ~25 KB ship loadout to the host in ~54 reliable-RPC chunks; on a fresh
    # connect that can take up to a minute to arrive and apply, so poll rather than sample once.
    # Player 1's own row (with more players, another row's applied=1 must not satisfy this).
    applied1 = re.compile(r'player 1: .*applied=1')
    st = con(HOST, 'shipdata stash')
    for _ in range(30):
        if applied1.search(st): break
        time.sleep(3); st = con(HOST, 'shipdata stash')
    check('host holds the client\'s ship loadout', bool(applied1.search(st)), st.strip().split('\n')[0])
    # Applying the loadout replaces the client's pawn; let that settle before anything reads a pawn
    # or one of its components, or the reads land on the actor that is about to be destroyed.
    time.sleep(6)

    # Fire routing. Sampling the host-side weapon's bFireActivated turned out to be a poor probe: it
    # is only true while the weapon is mid-cycle, and it reads off a pawn the loadout swap or a
    # respawn may have just replaced. The robust signal is the host's own counter — combat::fireApplied
    # increments exactly when the host presses the trigger on that player's server-side controller,
    # which is precisely what "the client's fire drives the host" means.
    # combat-test.py is the deeper end-to-end check (it destroys a real enemy).
    def host_applied():
        m = re.search(r'fireApplied=(\d+)', con(HOST, 'combat'))
        return int(m.group(1)) if m else -1
    a0 = host_applied()
    con(CLIENT, 'fire primary on')
    time.sleep(1.5)
    con(CLIENT, 'fire primary off')
    time.sleep(1)
    a1 = host_applied()
    check('client fire drives the host-side weapon', a1 > a0, f'host fireApplied {a0} -> {a1}')

    # --- shared world state ---
    ws_h, ws_c = con(HOST, 'world'), con(CLIENT, 'world')
    check('mission/dialog sync enabled on both sides', 'missions=1' in ws_h and 'missions=1' in ws_c)

    # drive a real mission change on the host and watch the client's own PlayerData record follow
    tasks = con(HOST, 'missions')
    m = re.search(r'^\s+(\S+)\s+state=\d+\s+stage=\d+\s+progress=(\d+)', tasks, re.M)
    # Every branch records the check: with the actor not found this used to record NOTHING, and the
    # summary then counted N/N with the check silently missing.
    if not m:
        check('mission progress reaches the client\'s own PlayerData', False, 'no mission task found to drive')
    else:
        tid = m.group(1)
        acts = con(HOST, 'actors MissionTaskBase 200')     # the first cached task is not necessarily in the first rows
        addr = None
        for line in acts.split('\n'):
            mm = re.match(r'([0-9A-F]{8,16})\s', line)
            # The ID value exactly: a substring test matched S01_M01 against S01_M01_T2.
            if mm and re.search(rf'MissionTaskID\s+\S+\s+=\s+{re.escape(tid)}\s*$',
                                con(HOST, f'props 0x{mm.group(1)} MissionTaskID'), re.M):
                addr = mm.group(1); break
        if not addr:
            check('mission progress reaches the client\'s own PlayerData', False, f'task actor for {tid} not found among the mission actors')
        else:
            want = 3 + (int(m.group(2)) % 5)
            con(HOST, f'call 0x{addr} SetProgress {want}')
            time.sleep(2)
            rec = con(CLIENT, f'missions {tid}')
            # The PlayerData RECORD line, exactly (`missions` prints the client's actor rows first, and
            # progress=3 is a substring of progress=30).
            mission_ok = bool(re.search(rf"PlayerData record '{re.escape(tid)}':.*\bprogress={want}\b", rec))
            check('mission progress reaches the client\'s own PlayerData', mission_ok, f'{tid} -> progress={want}')

    # loot: host drops one, the client should materialise its own copy
    before = con(CLIENT, 'loot')
    spawned = con(HOST, 'loot test coil_gun 12')
    time.sleep(4)
    after = con(CLIENT, 'loot')
    def applied(t):
        mm = re.search(r'applied=(\d+)', t); return int(mm.group(1)) if mm else -1
    check('loot drop mirrored to the client', applied(after) > applied(before), f'{applied(before)} -> {applied(after)}')
    # ...and it must be the SAME item, not a re-roll from the template: ES2 items are procedural, so the
    # seed and rarity the host generated have to arrive intact. Static values, so comparing the two
    # machines' readings is sound here.
    hs_ = re.search(r'item seed=(-?\d+) rarity=(\d+) lvl=(\d+)', spawned)
    if hs_:
        want = f'lvl={hs_.group(3)} rarity={hs_.group(2)} seed={hs_.group(1)} '
        ok = bool(re.search(want, con(CLIENT, 'loot items 400')))
        check("client's loot copy is the host's exact item", ok,
              f'host seed={hs_.group(1)} rarity={hs_.group(2)} lvl={hs_.group(3)}')
    else:
        check("client's loot copy is the host's exact item", False, 'host did not report the spawned item')

    # --- the client's own ship must be fully built locally (weapons + equipment) ---
    cw = con(CLIENT, 'shipdata weapons')
    prim = re.search(r'PrimaryWeapons: (\d+) slot', cw)
    sec = re.search(r'SecondaryWeapons: (\d+) slot', cw)
    empties = cw.count('(empty)')
    check("client's own ship is armed locally",
          bool(prim and int(prim.group(1)) > 0) and bool(sec and int(sec.group(1)) > 0) and empties == 0,
          f"primary={prim.group(1) if prim else '?'} secondary={sec.group(1) if sec else '?'} empty={empties}")
    lo = con(CLIENT, 'shipdata local')
    # The fill now happens at PreInitializeComponents (early enough for the device/consumable
    # components, which build their slots in InitializeComponents, before PostInit). The PostInit
    # hook remains only as a backstop, so either counter being non-zero means the ship arrived in time.
    filled = any(f'{k}=' in lo and f'{k}=0' not in lo for k in ('prePreInit', 'prePostInit'))
    check('client ship data filled before its components initialise', filled,
          [l for l in lo.split('\n') if 'prePreInit' in l][:1])

    # ES2's ingame HUD widget lives under the GameInstance and caches the pawn at construction, so it
    # survives the loadout pawn swap and then reads a destroyed actor — that is what froze weapon
    # swap, the drive charge and the equipment slots on a client. HudRebindTick must keep it current.
    cst = con(CLIENT, 'status')
    live = re.search(r'^pawn=\S+ (\S+) \((\w+)\)', cst, re.M)
    hud_addr = None
    for line in con(CLIENT, 'find WG_Ingame_HUD_C 8').split('\n'):
        if 'BP_GameInstance' in line:
            m = re.match(r'([0-9A-F]{12,16})', line.strip())
            if m: hud_addr = m.group(1); break
    bound = None
    if hud_addr:
        m = re.search(r'PlayerPawn\s+\S+\s+=\s+\S+\s+(\S+)\s+([0-9A-F]{12,16})',
                      con(CLIENT, f'props 0x{hud_addr} PlayerPawn'))
        if m: bound = m.group(2)
    check("client HUD is bound to the pawn it is actually flying",
          bool(live and bound) and bound.lstrip('0').lower() == live.group(2).lstrip('0').lower(),
          f'hud={bound} live={live.group(2) if live else "?"}')

    # Aim + target lock must reach the host, which is what actually fires for a client. The host's copy
    # of the client's weapon component has no player behind it, so without the sync its FocusLocation is
    # NaN and it has no lock at all. Compare by NetGUID — the actor is a different UObject per machine.
    con(CLIENT, 'lock')
    time.sleep(3)
    def aim_of(port):
        out = con(port, 'aiminfo')
        blk = re.search(r'^\s+p1\s.*?\n\s+focus=\((-?[\d.]+), (-?[\d.]+), (-?[\d.]+)\).*?\n\s+lock:(.*)$',
                        out, re.M | re.S)
        if not blk: return None, None
        focus = (blk.group(1), blk.group(2), blk.group(3))
        g = re.search(r'primary=\S*?\(guid (\d+)\)', blk.group(4))
        return focus, (g.group(1) if g else None)
    _, hg = aim_of(HOST)
    _, cg = aim_of(CLIENT)
    # The host's focus legitimately differs from the client's (it retargets onto its own copy of a
    # moving NPC), and comparing the two from separate console calls is the cross-machine sampling the
    # harness rules forbid anyway. So measure on ONE machine: comparing the host's focus with the client's from two console calls is
    # exactly the cross-machine sampling the harness rules forbid. aimApplied counts the host stamping
    # the client's reported aim onto its server-side weapons each tick, which is the path itself.
    def aim_applied():
        m = re.search(r'aimApplied=(\d+)', con(HOST, 'combat'))
        return int(m.group(1)) if m else -1
    r0 = aim_applied()
    time.sleep(2)
    r1 = aim_applied()
    check("client's aim reaches the host", r0 >= 0 and r1 > r0, f'host aimApplied {r0}->{r1}')
    # Assert only when the client actually holds a lock — in the suite's start position there may be no
    # target in range, and there is nothing to propagate then. It still fails if the client has a lock
    # and the host does not, which is the regression worth catching.
    # Only meaningful at a realistic lock range. The `lock` console command force-locks the nearest
    # target whatever the distance, and ES2 on the host then quite correctly drops a lock on something
    # 100 km away — that is the game behaving, not a sync failure.
    def dist_to_lock(guid):
        st = con(CLIENT, 'status')
        m = re.search(r'pawnLoc=\((-?[\d.]+), (-?[\d.]+), (-?[\d.]+)\)', st)
        if not m: return None
        me = tuple(float(m.group(i)) for i in (1, 2, 3))
        row = re.search(rf'guid={guid}\s+\S+\s+pos=\((-?[\d.]+), (-?[\d.]+), (-?[\d.]+)\)',
                        con(CLIENT, 'npcpos 60'))
        if not row: return None
        t = tuple(float(row.group(i)) for i in (1, 2, 3))
        return sum((a - b) ** 2 for a, b in zip(me, t)) ** 0.5
    d = dist_to_lock(cg) if (cg and cg != '0') else None
    if cg and cg != '0' and d is not None and d < 10000:
        check("client's target lock reaches the host", hg == cg,
              f'host guid={hg} client guid={cg} at {d:.0f} u')
    else:
        skip(f'target lock: client guid={cg} host guid={hg}'
              + (f' — target {d:.0f} u away, beyond a realistic lock' if d else ' — nothing in lock range here'))

    # A weapon swap must move UWeaponComponent::EquippedSlotIndex on the client...
    def equipped():
        m = re.search(r'PrimaryWeapons: \d+ slot\(s\), equipped=(\d+)', con(CLIENT, 'shipdata weapons'))
        return m.group(1) if m else None
    # ...and the reticle must follow it. Those are two separate legs: the switch itself always worked on
    # the client, but ES2 only calls the crosshair's SetWeaponCategory on the host, so the client used to
    # keep the previous weapon's reticle. Sampling both catches a regression in either one.
    def reticle():
        out = con(CLIENT, 'reticle')          # one sample: the two values must agree at the same instant
        cur = re.search(r'cur=(cat_\w+)', out)
        want = re.search(r'GetSubCategoryID ok=1 -> (cat_\w+)', out)
        return (cur.group(1) if cur else None), (want.group(1) if want else None)
    # A swap is briefly refused right after a respawn (ES2 blocks the next-weapon action until the
    # ship is ready again), so retry rather than sample once.
    before = after = None
    for _ in range(4):
        before = equipped()
        con(CLIENT, 'input nextprimary')
        time.sleep(3)
        after = equipped()
        if before and after and before != after: break
    check('client weapon swap changes the equipped slot', bool(before and after and before != after),
          f'{before} -> {after}')
    shown, want = reticle()
    check("client's reticle matches the equipped weapon", bool(want and shown == want),
          f'crosshair shows {shown}, equipped weapon is {want}')

    # --- client must not simulate damage, and must see NPCs shooting ---
    cb = con(CLIENT, 'combat')
    check('client-side damage suppressed / NPC fire mirroring on', 'npcFireMirror=1' in cb)

    # Damage feedback. ES2 draws the floating number and the hitmarker from
    # UGameplayLib::DamageDealtByPlayerOrPlayerFriend, which only fires for the LOCAL player -- so on the
    # host it stays silent for a client's routed fire and the client, whose own damage path is blocked,
    # had nothing to draw. The host now forwards each hit and the client draws it with ES2's own API.
    # Every forwarded event must arrive: a gap means the coalescing or the deferred drain is dropping.
    def counter(port, name):
        m = re.search(rf'{name}=(\d+)', con(port, 'combat'))
        return int(m.group(1)) if m else -1
    # The client has to actually be ON something: firing from wherever it happens to sit hits nothing
    # and the check measures no damage rather than a broken path.
    # Prefer a TURRET: it does not move, so the client keeps hitting it. A scout dogfights away and the
    # check ends up measuring "landed no hits" instead of the path being broken (same reason
    # combat-test.py defaults to a turret).
    def pick(pred):
        for line in con(HOST, 'actors ESPawn 80').split('\n'):
            if pred(line) and 'loc=(' in line:
                mm = re.search(r'loc=\((-?\d+), (-?\d+), (-?\d+)\)', line)
                if mm: return tuple(int(mm.group(i)) for i in (1, 2, 3))
        return None
    tgt = pick(lambda l: 'Turret' in l) or pick(lambda l: 'BP_Outlaw' in l)
    sent0, shown0 = counter(HOST, 'dmgSent'), counter(CLIENT, 'dmgShown')
    if tgt:
        con(CLIENT, 'god 1')
        con(CLIENT, f'tp {tgt[0] + 900} {tgt[1]} {tgt[2]}')
        time.sleep(7)
        con(CLIENT, 'aim')
        time.sleep(2)
        con(CLIENT, 'fire primary on')
        for _ in range(4):
            time.sleep(2); con(CLIENT, 'aim')      # re-aim: a drifting ship stops landing hits
        con(CLIENT, 'fire primary off')
        time.sleep(2)
    sent1, shown1 = counter(HOST, 'dmgSent'), counter(CLIENT, 'dmgShown')
    if sent1 > sent0:
        check("client sees damage numbers for its own hits",
              (shown1 - shown0) == (sent1 - sent0),
              f'host forwarded {sent1 - sent0}, client drew {shown1 - shown0}')
    else:
        skip('damage numbers: the client landed no hits this run — not exercised')

    # The destruction explosion is a host-local actor (BP_Explosion_Base_C has RemoteRole ROLE_None), so
    # it never replicates -- the client has to spawn its own or the enemy just blinks out.
    # The client trails the host here by design: the host announces the death, the message crosses, and
    # the client defers one tick off the receive path before running the Blueprint. Sampling once right
    # after a kill reads that latency as a failure, so wait for it to converge instead.
    ds = counter(HOST, 'deathsSent')
    dp = counter(CLIENT, 'deathsPlayed')
    for _ in range(10):
        if ds > 0 and dp >= ds: break
        time.sleep(2)
        ds, dp = counter(HOST, 'deathsSent'), counter(CLIENT, 'deathsPlayed')
    # The host also kills NPCs that were never replicated to the client, so deathsSent > deathsRx is
    # expected and is NOT a fault. The invariant that must hold is on the client alone: every death it
    # was actually told about either played or is accounted for as a lost proxy.
    rx = counter(CLIENT, 'deathsRx')
    lost = counter(CLIENT, 'deathsNoActorAtRx') + counter(CLIENT, 'deathsNoActorAtDrain')
    if rx > 0:
        check('client plays the destruction explosion', dp == rx and lost == 0,
              f'client was told of {rx} deaths and played {dp}, lost {lost}'
              f' (host killed {ds} in total; the rest were never replicated to it)')
    else:
        skip(f'destruction explosion: client was told of no deaths this run (host killed {ds}) — not exercised')

    rs = con(HOST, 'respawn')
    check('co-op death handling armed', 'respawn=1' in rs and 'vetoGameOverPawn=1' in rs, rs.strip().split('\n')[0][:90])
    at = con(HOST, 'attribution')
    check('kill attribution armed', 'attribution=1' in at)

    # Mission rewards: only the host runs mission logic, so a client is paid only if the host mirrors the
    # payout. Grant a real one through the game's own AddNonItemRewards and watch the client's own
    # UPlayerData follow. Deltas, not absolutes -- both players usually start from the same save.
    def wallet(port):
        m = re.search(r'local player: credits=(-?\d+) level=(-?\d+) xp=(-?\d+)', con(port, 'world'))
        return (int(m.group(1)), int(m.group(3))) if m else None
    before_h, before_c = wallet(HOST), wallet(CLIENT)
    if before_h and before_c:
        con(HOST, 'world grant 500 1000 5')
        time.sleep(4)
        after_h, after_c = wallet(HOST), wallet(CLIENT)
        if after_h and after_c:
            dh = (after_h[0] - before_h[0], after_h[1] - before_h[1])
            dc = (after_c[0] - before_c[0], after_c[1] - before_c[1])
            check('mission rewards reach the client', dc == (1000, 500) and dh == (1000, 500),
                  f'host +{dh[0]} credits/+{dh[1]} xp, client +{dc[0]} credits/+{dc[1]} xp')
        else:
            check('mission rewards reach the client', False, 'could not re-read UPlayerData credits/xp after the grant')
    else:
        check('mission rewards reach the client', False, 'could not read UPlayerData credits/xp')

    # XP attribution: a kill the CLIENT earned must pay the client, not the host. Real kills cannot show
    # this in the test save -- ES2 zeroes the award when the killer is 4+ levels above the target (16 vs 1
    # here), these mission NPCs carry XP=0 anyway, and 20% damage share is required -- so drive the game's
    # own award delegate directly with those three gates neutralised. Everything co-op about the path is
    # still real: the acting-player scope, the AddXP redirect, and the client applying it to its own save.
    def xp_of(port):
        m = re.search(r'local player: credits=-?\d+ level=(-?\d+) xp=(-?\d+)', con(port, 'world'))
        return (int(m.group(1)), int(m.group(2))) if m else None
    npc = xpc = cpawn = cpc = None
    # Player pawns are spawned last, so they sit at the END of the actor list: a small cap never
    # reached them in a location with a few NPCs and the check silently degraded to INFO.
    for line in con(HOST, 'actors ESPawn 400').splitlines():
        m = re.match(r'([0-9A-F]{16}) (\S+)', line.strip())
        if not m: continue
        if 'Ship_Player' in m.group(2):
            if 'role=3/2' in line: cpawn = '0x' + m.group(1)
        elif npc is None:
            npc = '0x' + m.group(1)
    for line in con(HOST, 'actors PlayerController 6').splitlines():
        m = re.match(r'([0-9A-F]{16}) ', line.strip())
        if m and 'role=3/2' in line: cpc = '0x' + m.group(1)
    if npc:
        m = re.search(r'0x[0-9A-F]+ XP\s+ObjectProperty.*?([0-9A-F]{16})\s*$', con(HOST, f'props {npc}'), re.M)
        if m: xpc = '0x' + m.group(1)
    lvl = xp_of(HOST)
    if npc and xpc and cpawn and cpc and lvl:
        con(HOST, f'set {xpc} XP 250')
        con(HOST, f'set {xpc} NeededPlayerDamageRatio 0')
        con(HOST, f'set {npc} NPCLevel {lvl[0]}')
        h0, c0 = xp_of(HOST), xp_of(CLIENT)
        con(HOST, f'call {xpc} OwnerHealthDepleted {npc} {cpawn} {cpc}')
        time.sleep(4)
        h1, c1 = xp_of(HOST), xp_of(CLIENT)
        if h0 and c0 and h1 and c1:
            dh, dc = h1[1] - h0[1], c1[1] - c0[1]
            check("a client's kill pays the client, not the host", dc == 250 and dh == 0,
                  f'client +{dc} xp, host +{dh} xp')
        else:
            check("a client's kill pays the client, not the host", False, 'could not read UPlayerData xp')
    else:
        skip('XP attribution: no NPC with an XP component in this location — not exercised'
              + f' (npc={bool(npc)} xpcomp={bool(xpc)} clientPawn={bool(cpawn)} clientPC={bool(cpc)})')

    # Unreplicated level actors (ES2's plant enemies, proximity mines, props) are loaded independently by
    # each machine and never networked, so a client used to keep its own copies of things the host had
    # already destroyed -- invulnerable scenery it could shoot at forever. The host reconciles them on
    # join, so the client must not hold any that the host does not have.
    def unrep_level_actors(port):
        out = set()
        lines = []
        # The cap applies BEFORE the rep=0 filter below, so it has to cover every actor of the class:
        # at 60, ghosts past row 60 were invisible and the two machines' windows covered different actors.
        for cls in ('ESPawn', 'ProximityMineBase', 'ItemContainer', 'MinableBase'):
            lines += con(port, f'actors {cls} 1000').splitlines()
        for line in lines:
            if 'rep=0' not in line: continue
            m = re.search(r'(PersistentLevel\.[A-Za-z0-9_]+)', line)
            # Runtime-spawned actors get UE's _2147xxxxxxx names, which differ per machine and are not
            # level actors at all -- the mod skips them (they have no bNetStartup), so must this.
            if m and not re.search(r'_2147\d{5,}$', m.group(1)): out.add(m.group(1))
        return out
    hset, cset = unrep_level_actors(HOST), unrep_level_actors(CLIENT)
    ghosts = cset - hset
    check('the client holds no level actors the host destroyed', not ghosts,
          f'client {len(cset)}, host {len(hset)}' + (f', ghosts: {sorted(ghosts)[:3]}' if ghosts else ''))

    # A joining client must keep its OWN ship condition. The loadout substitution replaces the ship's
    # items but not its condition, so the joiner used to come up with the HOST's saved hull -- near-zero
    # if the host's ship was wrecked -- and the first thing that ever fixed it was dying, because respawn
    # restores to full. Compare what the client sent with what its pawn actually has on the host.
    m = re.search(r'player (\d+): \d+ chars applied=\d+ hull=(-?[\d.]+)', con(HOST, 'shipdata stash'))
    if m:
        pid, sent_hull = m.group(1), float(m.group(2))
        hm = re.search(rf'p{pid}\s+\S+\s+hp=([\d.]+)', con(HOST, 'combat'))
        if hm and sent_hull >= 0:
            check("a joining client keeps its own ship condition", abs(float(hm.group(1)) - sent_hull) < 0.02,
                  f'client sent hull={sent_hull:.3f}, its ship on the host has {float(hm.group(1)):.3f}')
        else:
            skip('ship condition: host has no hull reading for the joiner — not exercised')
    else:
        skip('ship condition: no stashed loadout to compare — not exercised')

    # A second player's pawn resets the FIRST one's movement stats to the class default -- ES2 treats
    # "the player's ship" as a singleton. Whoever loses the race flies a ship that reverses, strafes and
    # hovers at ~59% speed, which reads as "the other player is permanently cruising". Both players fly
    # the same ship in this save, so their values must agree.
    def ship_speed(port):
        m = re.search(r'0x[0-9A-F]+ ShipMovement\s+ObjectProperty\s+=.*?([0-9A-F]{16})\s*$',
                      con(port, 'props pawn'), re.M)
        if not m: return None
        mm = re.search(r'MaxSpeedBackward.*?BaseValue=(\d+)', con(port, f'props 0x{m.group(1)}'))
        return int(mm.group(1)) if mm else None
    hs, cs = ship_speed(HOST), ship_speed(CLIENT)
    if hs and cs:
        check('a second player does not slow the first ship', hs == cs,
              f'host MaxSpeedBackward={hs}, client={cs}')
    else:
        skip('ship speed: could not read the movement component — not exercised')

    # LAN discovery: the host (an IP listen server) beacons, and every instance lists what it hears --
    # that is what puts "JOIN <host>" rows in a LAN player's main menu instead of a typed address.
    lan_ok = False
    for _ in range(5):
        if re.search(r':7777\s+.*\d/\d\s+in ', con(CLIENT, 'lan')): lan_ok = True; break
        time.sleep(1)
    check('client hears the host\'s LAN beacon', lan_ok, con(CLIENT, 'lan').strip().split('\n')[-1][:70])

    mp = con(HOST, 'maxplayers')
    m = re.search(r'MaxPlayers=(\d+)', mp)
    check('host lets in 4 players and no more', bool(m and int(m.group(1)) == 4), mp.strip())

    if do_travel:
        dest = 'S01L01' if 'S01L01' not in (hw.group(1) if hw else '') else 'S01ML01'
        print(f'--- co-op jump to {dest} (this takes ~90s)')
        con(HOST, f'goto {dest}')
        time.sleep(100)
        hs2, cs2 = con(HOST, 'status'), con(CLIENT, 'status')
        hw2 = re.search(r'world=(\S+)', hs2); cw2 = re.search(r'world=(\S+)', cs2)
        check('host travelled and is hosting again', bool(hw2 and hw2.group(1) == dest) and 'ListenServer' in hs2,
              hw2.group(1) if hw2 else '?')
        check('client followed to the new location', bool(cw2 and cw2.group(1) == dest) and 'netmode=Client' in cs2,
              cw2.group(1) if cw2 else '?')

    print()
    passed = sum(1 for _, ok, _ in results if ok)
    print(f'{passed}/{len(results)} checks passed'
          + (f', {len(skipped)} not exercised (see the INFO lines above)' if skipped else ''))
    return 0 if passed == len(results) else 1

if __name__ == '__main__':
    sys.exit(main())
