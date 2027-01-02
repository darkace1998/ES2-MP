#!/usr/bin/env python3
"""Two players at the same station: each sees only their own ship, and launching together does not hurt either.

Needs a running two-instance session with a station on the map, both players undocked.

Usage: hangar-test.py     (~1.5 min)
Exit 0 = pass, 1 = fail, 2 = could not test.
"""
import importlib.util, os, re, sys, time
spec = importlib.util.spec_from_file_location('dock_test', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'dock-test.py'))
k = importlib.util.module_from_spec(spec); spec.loader.exec_module(k)


def ships(on):
    """(own, other) ship names on machine `on`."""
    mine = k.me(on, on)[0]
    names = re.findall(r'\.(BP_Ship_Player_C_\d+)\s+loc=', k.con[on]('actors ESPawn 200'))
    return mine, next((n for n in names if n != mine), '?')


def hidden(on):
    """What machine `on` leaves out of its own view."""
    return k.con[on](f'props 0x{k.controller(on, on)} HiddenActors')


def health():
    """[(hull, shield) of host and client], as the host has them."""
    return [(float(h), float(sh)) for h, sh in re.findall(r'^\s+p[01] \S+ hp=([\d.]+) shield=([\d.]+)', k.con[0]('combat'), re.M)]


def main():
    if not k.connected() or k.docked(0) or k.docked(1): print('no session, or somebody is docked'); return 2
    k.dock(1)
    if not k.wait(lambda: k.docked(1), 40): print('could not dock'); return 2
    time.sleep(3); alone = k.me(1, 1)[1]
    k.check(ships(0)[1] not in hidden(0), 'flying outside, the host still sees the docked ship')
    k.dock(0)
    if not k.wait(lambda: k.docked(0), 40): print('could not dock'); return 2
    time.sleep(4)
    for on, who in ((0, 'host'), (1, 'client')):
        own, other = ships(on); h = hidden(on)
        k.check(other in h and own not in h, f'{who}: sees their own ship in the hangar and not the other one')
    print(f'      client ship alone {alone}, together {k.me(1, 1)[1]}, host {k.me(0, 0)[1]}')
    start = low = health()
    for p in (0, 1): k.undock(p)
    end = time.time() + 12
    while time.time() < end:        # from inside the hangar until well out of it
        low = [tuple(map(min, a, b)) for a, b in zip(low, health())]
        time.sleep(0.2)
    # From the same spot at the same moment they may brush each other: 0.1-0.3 % shield in about every other run.
    fine = len(start) == 2 and all(l[0] == b[0] and l[1] > b[1] - 0.02 for l, b in zip(low, start))
    k.check(fine, f'launching together costs no hull and next to no shield (before {start}, lowest {low})')
    for p, who in ((0, 'host'), (1, 'client')): k.after(p, who)
    for on, who in ((0, 'host'), (1, 'client')):
        k.check(ships(on)[1] not in hidden(on), f'{who}: sees the other ship again after launching')
    print(f'{sum(k.results)}/{len(k.results)} checks passed')
    return 0 if all(k.results) else 1


if __name__ == '__main__':
    sys.exit(main())
