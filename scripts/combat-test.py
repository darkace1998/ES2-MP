#!/usr/bin/env python3
"""Repeatable host-authority combat test.

Add --ship to shoot a moving enemy rather than a turret.

Teleports ONLY the client next to an enemy, has the client hold the trigger, and measures the
enemy's health on the HOST. The host player is left alone (and made invulnerable) so nothing but
the client's routed fire can explain a change.

Usage: combat-test.py [seconds=15] [--route 0|1]
Exit code: 0 = as expected (damage with route 1, none with the control run route 0), 1 = not, 2 = could not measure.
"""
import subprocess, sys, os, re, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HOST, CLIENT = '27100', '27101'

def con(port, cmd):
    return subprocess.run(['python3', os.path.join(ROOT, 'scripts/console.py'), port, cmd],
                          capture_output=True, text=True, timeout=120).stdout

def players(port=HOST):
    out = con(port, 'players')
    rows = {}
    # The name column is a Steam persona name, which routinely contains spaces and brackets
    # ("[DC-Lan Party] DARKACE"), so it cannot be matched with \S+ — take everything up to the
    # local/remote column instead.
    for m in re.finditer(r'\[(\d+)\]\s+(.*?)\s+(local|remote)\s+pc=(\S+)\s+pawn=(\S+)', out):
        rows[int(m.group(1))] = dict(name=m.group(2), kind=m.group(3), pc=m.group(4), pawn=m.group(5))
    return rows

def actors(port, cls='ESPawn', n=60):
    out = con(port, f'actors {cls} {n}')
    res = []
    for line in out.split('\n'):
        m = re.match(r'([0-9A-F]{8,16})\s+(\S+)\s+(\S+)\s+loc=\((-?\d+), (-?\d+), (-?\d+)\)', line)
        if m:
            res.append(dict(addr=m.group(1), cls=m.group(2), path=m.group(3),
                            loc=(int(m.group(4)), int(m.group(5)), int(m.group(6))),
                            name=m.group(3).split('.')[-1]))
    return res

def hp_map(port=HOST):
    out = con(port, 'hp ESPawn')
    res = {}
    for m in re.finditer(r'(\S+)\s+hp=([\d.]+)\s+shield=([\d.]+)', out):
        res[m.group(1)] = (float(m.group(2)), float(m.group(3)))
    return res

def prop(port, addr, name):
    out = con(port, f'props 0x{addr} {name}')
    m = re.search(rf'{name}\s+\w+\s+=\s+(.*)', out)
    return m.group(1).strip() if m else None

def obj_prop_addr(port, addr, name):
    """Address of an ObjectProperty's value (the trailing 16-hex-digit pointer)."""
    v = prop(port, addr, name)
    if not v: return None
    m = re.search(r'([0-9A-F]{16})\s*$', v)
    return m.group(1) if m else None

def main():
    secs = int(sys.argv[1]) if len(sys.argv) > 1 and sys.argv[1].isdigit() else 15
    route = '1'
    if '--route' in sys.argv: route = sys.argv[sys.argv.index('--route') + 1]

    # The client's ~25 KB loadout arrives well after it joins, and applying it REPLACES the client's
    # pawn (and puts it back at the spawn point). Measuring across that swap silently invalidates the
    # test: the weapon component sampled at the start belongs to the retired pawn, and the ship we
    # teleported next to the target is gone. Wait for the swap before touching anything.
    for _ in range(40):
        if re.search(r'player 1: .*applied=1', con(HOST, 'shipdata stash')): break    # player 1's own row
        time.sleep(5)
    else:
        print('!! client loadout never applied — results would race the pawn swap'); return 1
    time.sleep(5)

    pl = players()
    if 1 not in pl:
        print('no client player registered on the host'); return 1
    cpawn_name = pl[1]['pawn']
    print(f'client pawn (host side): {cpawn_name}')
    if 'Ship_Player' not in cpawn_name:
        print(f'!! client is not flying a ship (pawn={cpawn_name}) — dead or in a menu'); return 1
    if 'Ship_Player' not in pl[0]['pawn']:
        print(f'!! HOST is not flying a ship (pawn={pl[0]["pawn"]}) — restart the session'); return 1

    host_actors = actors(HOST)
    cpawn = next((a for a in host_actors if a['name'] == cpawn_name), None)
    if not cpawn: print('cannot resolve client pawn address'); return 1

    # Nobody may die mid-measurement: an idle host parked near enemies gets killed and voids the run, and
    # a dead client is replaced by a new pawn the later `fire` commands then act on. The client's
    # AUTHORITATIVE ship is its server-side pawn on the host (`god 1 1`); its own copy only mirrors it.
    for port, cmd in ((HOST, 'god 1'), (HOST, 'god 1 1'), (CLIENT, 'god 1')):
        print(f'  {port} {cmd}:', con(port, cmd).strip().split('\n')[0])

    # Prefer an isolated turret: scouts dogfight and damage each other, which contaminates the measurement.
    # Hostile ones only: a G&B turret is friendly, so ES2's lock skips it and the client shoots at something else.
    turrets = [a for a in host_actors if 'Turret' in a['cls'] and 'Outlaw' in a['cls']]
    others = [a for a in host_actors if 'Outlaw' in a['cls'] and 'Turret' not in a['cls']]
    def isolated(t):
        return all(sum((a - b) ** 2 for a, b in zip(t['loc'], o['loc'])) > 400e6 for o in others)   # >20 km away
    # --ship targets a MOVING enemy instead of a turret: a client could always kill a stationary
    # turret, and only moving ships exposed the aim-at-a-stale-world-point bug.
    if '--ship' in sys.argv:
        cands = [a for a in others if 'Turret' not in a['cls']]
    else:
        cands = [t for t in turrets if isolated(t)] or turrets or others
    if not cands: print('no enemies in this location'); return 2
    ship = '--ship' in sys.argv
    con(CLIENT, f'combat route {route}')
    cw_addr = obj_prop_addr(HOST, cpawn['addr'], 'PrimaryWeapons')

    def auto_target():
        """What the client's guns are on, by its HOST-side name (an NPC is named differently on each machine)."""
        m = re.search(r'^  p1 .*?autoAimTarget=(\w+)', con(HOST, 'aiminfo'), re.S | re.M)
        return m.group(1) if m else 'none'

    def approach(name, off):
        """Park the client beside the target and point it there. Teleporting leaves the hull facing anywhere."""
        now = next((a for a in actors(HOST) if a['name'] == name), None)
        if not now: return False
        con(CLIENT, 'tp %d %d %d' % tuple(a + b for a, b in zip(now['loc'], off)))
        time.sleep(0.3 if ship else 1.5)
        con(CLIENT, 'aim'); time.sleep(0.7)
        return auto_target() == name

    # A turret sits on a station, which can be in the way: shots from the wrong side hit the station and the
    # test then blames the routing. ES2 only auto-aims at what the guns can reach, so use that to pick a side.
    D = 1500 if ship else 2500
    sides = [(D, 0, 0), (-D, 0, 0), (0, D, 0), (0, -D, 0), (0, 0, D), (0, 0, -D)]
    tgt = side = None
    for t in cands[:4]:
        side = next((o for o in sides if approach(t['name'], o)), None)
        if side: tgt = t; break
    if not tgt: print('==> INCONCLUSIVE: no target with a clear line of fire'); return 2
    print(f'target: {tgt["name"]}, clear line from {side}')

    def hp_of():
        return hp_map().get(tgt['name'])

    con(HOST, 'combat dmgdebug 1')
    logfile = subprocess.run(['python3', os.path.join(ROOT, 'scripts/logof.py'), HOST],
                             capture_output=True, text=True).stdout.strip()

    def client_dmg():
        """Weapon damage to the target that the host itself credits to the client. Hits whose causer is the ship
        rather than a weapon or projectile are left out: that is damage its shield reflects, with no shot fired."""
        text = open(logfile, encoding='utf-8', errors='replace').read()
        return sum(float(x) for x in re.findall(
            rf'\[dmg\] CLIENT\s+amount=([\d.]+) .*causer=(?!BP_Ship_Player)\S+ victim={re.escape(tgt["name"])}$', text, re.M))

    def hold(secs, fire=False):
        end = time.time() + secs
        while time.time() < end:
            if fire:      # a charge weapon (coil gun) only shoots on release, so pulse instead of holding
                if ship: approach(tgt['name'], side)
                con(CLIENT, 'fire primary on'); con(CLIENT, 'fire secondary on')
                t = time.time()
                while time.time() - t < 1.2:
                    if ship: con(CLIENT, 'aim')        # it keeps moving, and the shot leaves on release
                    else: time.sleep(0.1)
                con(CLIENT, 'fire primary off'); con(CLIENT, 'fire secondary off')
                time.sleep(0.2)
                continue
            if ship and hp_of() and auto_target() != tgt['name']: approach(tgt['name'], side)     # it flies away
            time.sleep(0.5)

    # Phase 1: identical position/conditions, NOBODY fires. Any change here is ambient (NPC crossfire).
    p0, h0 = hp_of(), client_dmg()
    hold(secs)
    p1, h1 = hp_of(), client_dmg()
    amb = (sum(p0) - sum(p1)) if (p0 and p1) else None
    print(f'PHASE 1 (no fire, {secs}s): {p0} -> {p1}   ambient hull+shield loss = {amb}   credited to client = {h1 - h0:.0f}')

    # Phase 2: same target, client holds the trigger.
    con(CLIENT, 'fire primary on'); con(CLIENT, 'fire secondary on')
    time.sleep(1)
    if cw_addr:
        print(f'  host-side bFireActivated during: {prop(HOST, cw_addr, "bFireActivated")}')
    con(CLIENT, 'fire primary off'); con(CLIENT, 'fire secondary off')
    hold(max(0, secs - 1), fire=True)
    con(CLIENT, 'fire primary off'); con(CLIENT, 'fire secondary off')
    p2, h2 = hp_of(), client_dmg()
    con(HOST, 'combat dmgdebug 0')
    fired = (sum(p1) - sum(p2)) if (p1 and p2) else None
    print(f'PHASE 2 (client fires, {secs}s): {p1} -> {p2}   hull+shield loss = {fired}   credited to client = {h2 - h1:.0f}')
    if p1 is None or amb is None:
        print('==> INCONCLUSIVE: the target was gone before the client fired'); return 2
    damaged = (p2 is None or fired > amb + 0.01) and h2 - h1 > h1 - h0
    if p2 is None and damaged:
        print(f'==> TARGET DESTROYED while the client fired (route={route})')
    elif damaged:
        print(f'==> ATTRIBUTABLE DAMAGE: {fired:.3f} vs ambient {amb:.3f} (route={route})')
    else:
        print(f'==> no damage attributable to client fire (route={route})')
    print('client:', con(CLIENT, 'combat').split('\n')[0])
    print('host:  ', con(HOST, 'combat').split('\n')[0])
    ok = damaged == (route == '1')
    print('PASS' if ok else 'FAIL')
    return 0 if ok else 1

if __name__ == '__main__':
    sys.exit(main())
