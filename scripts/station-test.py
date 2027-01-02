#!/usr/bin/env python3
"""What a joined player does in a station menu has to reach the host: new gear, repairs, launching in another ship.

Needs a running two-instance session in a location with a station. Uses the functions behind the menu's buttons.

Usage: station-test.py [--ship]     --ship: also change ships, client first, then host (reloads the map, ~2 min)
Exit 0 = pass, 1 = fail, 2 = could not test.
"""
import importlib.util, os, re, sys, time
spec = importlib.util.spec_from_file_location('dock_test', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'dock-test.py'))
k = importlib.util.module_from_spec(spec); spec.loader.exec_module(k)
H, C, check, wait = k.con[0], k.con[1], k.check, k.wait


def pawn(on): return k.addr(k.con[on], 'ESPawn', k.me(1, on)[0] or '?')


def guns(on):
    """Primary weapons fitted to the client's ship, as machine `on` has them."""
    text = k.con[on](f'shipdata weapons 0x{pawn(on)}').split('SecondaryWeapons')[0]
    return re.findall(r'\[\d\] (\S+) +level=\d+ rarity=\d+ seed=(\d+)', text)


def ratio(on, layer):
    comp = re.search(rf'= {layer}Component .*?([0-9A-F]{{16}})\s*$', k.con[on](f'props 0x{pawn(on)}'), re.M).group(1)
    return comp, float(re.search(r'HitpointRatio\s+\w+\s+= ([\d.e-]+)', k.con[on](f'props 0x{comp} HitpointRatio')).group(1))


def launchers(on):
    """[(item address, ammo)] of the client's secondary weapons, as machine `on` has them."""
    con = k.con[on]
    inv = re.search(r'Inventory=Inventory \S+ ([0-9A-F]{16})', con(f'props 0x{pawn(on)} ShipData')).group(1)
    found = re.findall(r'Item \S+ ([0-9A-F]{16})', con(f'props 0x{inv} SecondaryWeapons'))
    return [(a, int(re.search(r'\sAmmo\s+\w+\s+= (-?\d+)', con(f'props 0x{a} Ammo')).group(1))) for a in found]


def set_ammo(on, n):
    for a, _ in launchers(on): k.con[on](f'set 0x{a} Ammo {n}')


def visit(action=None):
    k.dock(1)
    if not wait(lambda: k.docked(1), 40): return False
    time.sleep(3)
    if action: action()
    time.sleep(2); k.undock(1)
    done = wait(lambda: not k.docked(1, 1), 30)
    time.sleep(7)
    return done


def swap_guns():
    inv = re.search(r'([0-9A-F]{16})\s*$', C('call InventoryLib GetInventoryOfCurrentShip').strip()).group(1)
    a, b = re.findall(r'([0-9A-F]{16})', C(f'props 0x{inv} PrimaryWeapons').split('PrimaryWeapons', 1)[1])[:2]
    C(f'call 0x{inv} SwapItems 0x{a} 0x{b}'); C('call InventoryLib ReinitShipAfterPotentialChanges')


def flying(who):
    blocked = [k.prop(k.con[m], k.controller(1, m), 'bIsMovementBlocked') for m in (0, 1)]
    check(blocked == ['false', 'false'] and k.guns(1), f'{who}: flies and shoots (blocked: {blocked})')
    wait(lambda: k.gap(1) < 2000, 10)
    check(k.gap(1) < 2000, f'{who}: both machines agree where the ship is (gap {k.gap(1):.0f})')


def host_launches(who):
    k.undock(0)
    check(wait(lambda: not k.docked(0, 1), 30), f'{who}: the host launches')
    time.sleep(7)
    check(not k.menu_shown(0), f'{who}: the station menu is gone')
    blocked = k.prop(H, k.controller(0, 0), 'bIsMovementBlocked')
    check(blocked == 'false' and k.guns(0), f'{who}: the host flies and shoots (blocked: {blocked})')


def main():
    if not k.connected() or not k.addr(C, 'DockableStation'): print('no session, or no station here'); return 2
    H('god 0 1'); C('god 0')
    before = k.me(1, 0)[0]
    fired = []
    check(visit(lambda: fired.append(k.guns(1))), 'just looking: docks and launches')
    check(fired == [False], 'just looking: no shooting inside the station')
    check(not k.menu_shown(1), 'just looking: the menu is gone after launching')
    check(k.me(1, 0)[0] == before, 'just looking: the host keeps the same ship')

    old = guns(0); at = k.me(1, 1)[1]
    visit(swap_guns)
    check(len(old) > 1 and guns(1) == [old[1], old[0]] + old[2:], f'new gear: fitted on the client {[g[0] for g in guns(1)]}')
    check(wait(lambda: guns(0) == guns(1), 10), f'new gear: the host has it too {[g[0] for g in guns(0)]}')
    flying('new gear')
    far = k.math.dist(at, k.me(1, 1)[1])
    check(far < 100000, f'new gear: the ship stays where it launched ({far:.0f} from the last launch)')

    for layer in ('Health', 'Armor'): H(f'call 0x{ratio(0, layer)[0]} SetCurrentHitpointsWithRatio 0.4')
    time.sleep(3)
    check(max(ratio(m, l)[1] for m in (0, 1) for l in ('Health', 'Armor')) < 0.5, 'repair: the ship is damaged first')
    visit(lambda: C('call GameplayLib RepairCurrentPlayerShipCompletely world 0 0'))
    got = [round(ratio(m, l)[1], 2) for m in (0, 1) for l in ('Health', 'Armor')]
    check(min(got) > 0.95, f'repair: it lasts on both machines {got}')
    flying('repair')

    for n, when in ((1, 'nearly empty'), (4, 'refilled in flight')):
        set_ammo(1, n)
        check(wait(lambda: [x[1] for x in launchers(0)] == [x[1] for x in launchers(1)] != [], 12),
              f'missiles {when}: the host has the same count {[x[1] for x in launchers(0)]}')

    k.dock(0); wait(lambda: k.docked(0), 40); time.sleep(3)
    C('disconnect'); time.sleep(8); C('connect 127.0.0.1:7777'); time.sleep(4)
    check(wait(lambda: k.connected() and bool(k.me(1, 0)[0]), 60), 'joining while the host is docked: the client is in')
    time.sleep(15)
    check(k.docked(0), 'joining while the host is docked: the host still is')
    host_launches('joining while the host is docked')

    if '--ship' in sys.argv:
        for pid, who in ((1, 'client changes ship'), (0, 'host changes ship')):
            k.dock(pid); wait(lambda: k.docked(pid), 40); time.sleep(3)
            k.con[pid]('call GameplayLib ReloadLocationAfterShipChange world 1'); time.sleep(12)
            check(wait(lambda: k.connected() and bool(k.me(1, 0)[0]) and k.prop(C, k.addr(C, 'DockableStation'), 'StationID'), 100),
                  f'{who}: everyone is back in the session')
            time.sleep(16)
            flying(who)
            if pid == 0: host_launches(who)
    print(f'{sum(k.results)}/{len(k.results)} checks passed')
    return 0 if all(k.results) else 1


if __name__ == '__main__':
    sys.exit(main())
