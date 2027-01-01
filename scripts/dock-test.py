#!/usr/bin/env python3
"""Dock and undock for real, as the client and as the host, and check the session survives it.

Needs a running two-instance session in a location with a station (e.g. `goto S01L04` on the host).
It calls the station's own PlayerConfirmDocking and Undock, i.e. what the dock prompt and the station menu's
undock button lead to. (TriggerUndockAnimation alone skips giving the controls back.) Ordinary stations dock
IN PLACE: no level change, nobody disconnects.

`--jump <LocationID>` ends by docking the client and jumping the host there: the client has to follow and arrive
undocked.

Usage: dock-test.py [cycles=2] [--jump <LocationID>]        exit 0 = pass, 1 = fail, 2 = could not test (no station here)
"""
import math, os, re, socket, struct, sys, time

class Console:
    """One open connection: a process per command is too slow to follow a fight."""
    def __init__(self, port):
        self.s = socket.create_connection(('127.0.0.1', port), timeout=40); self.read()
    def read(self):
        b = b''
        while b'<<END>>\n' not in b:
            chunk = self.s.recv(65536)
            if not chunk: raise SystemExit('!! the game closed the console (crash?)')
            b += chunk
        return b.decode('utf-8', 'replace').split('<<END>>\n', 1)[0]
    def __call__(self, cmd):
        self.s.sendall((cmd + '\n').encode()); return self.read()


PORT = {0: 27100, 1: 27101}
con = {p: Console(port) for p, port in PORT.items()}
results = []


def check(ok, what):
    results.append(ok)
    print(('PASS  ' if ok else 'FAIL  ') + what, flush=True)


def addr(c, cls, name=''):
    m = re.search(rf'^([0-9A-F]{{16}})\s.*{re.escape(name)}\s+loc=', c(f'actors {cls} 200'), re.M)
    return m and m.group(1)


def me(pid, on):
    """(pawn name, position) of player pid as machine `on` sees it."""
    m = re.search(rf'\[{pid}\].*?pawn=(\S+) loc=\(([-\d.]+), ([-\d.]+), ([-\d.]+)\)', con[on]('players'))
    return (m.group(1), tuple(map(float, m.groups()[1:]))) if m else (None, None)


def prop(c, a, name):
    m = re.search(rf'\s{name}\s+\w+\s+= (.*)', c(f'props 0x{a} {name}')) if a else None
    return m.group(1).strip() if m else None


def docked(pid, anim=0):
    return 'return true' in con[pid](f'call GameplayLib IsPlayerDockedToAnyStation {anim}')


def frame(pid):
    return int(re.search(r'frame=(\d+)', con[pid]('status')).group(1))


def wait(cond, secs):
    end = time.time() + secs
    while time.time() < end:
        if cond(): return True
        time.sleep(0.5)
    return False


def controller(pid, on):
    m = re.search(rf'\[{pid}\].*?pc=(\S+)', con[on]('players'))
    return m and addr(con[on], 'PlayerController', m.group(1))


def world_time(pid):
    # a paused world stops its actors' clocks while frames go on
    a = addr(con[pid], 'ESPawn', me(pid, pid)[0] or '?')
    return prop(con[pid], a, 'PawnDeltaSeconds')


def connected():
    return 'count=2' in con[0]('players') and 'netmode=Client' in con[1]('travelinfo')


def gap(pid):
    a, b = me(pid, 0)[1], me(pid, pid)[1]
    return math.dist(a, b) if a and b else float('inf')


def apart(pid):
    return gap(1) if pid else math.dist(me(0, 0)[1], other_view())


def guns(pid):
    a = addr(con[0], 'ESPawn', me(pid, 0)[0] or '?')
    w = re.search(r'\sPrimaryWeapons\s+ObjectProperty.*?([0-9A-F]{16})\s*$', con[0](f'props 0x{a}'), re.M) if a else None
    con[pid]('fire primary on'); time.sleep(0.7)
    hot = bool(w) and prop(con[0], w.group(1), 'bFireActivated') == 'true'
    con[pid]('fire primary off')
    return hot


def dock(pid):
    con[pid](f"call 0x{addr(con[pid], 'DockableStation')} PlayerConfirmDocking null null")


def undock(pid):
    con[pid](f"call 0x{addr(con[pid], 'DockableStation')} Undock")


def after(pid, who):
    check(wait(lambda: not docked(pid, 1), 30), f'{who}: undocks')
    time.sleep(3)
    blocked = [prop(con[m], controller(pid, m), 'bIsMovementBlocked') for m in {pid, 0}]
    check(all(b == 'false' for b in blocked), f'{who}: has the controls back (blocked: {blocked})')
    check(guns(pid), f'{who}: guns fire on the host')
    check(connected(), f'{who}: still in the session')
    wait(lambda: apart(pid) < 2000, 10); g = apart(pid)
    check(g < 2000, f'{who}: both machines agree where the ship is again (gap {g:.0f})')


def jump_while_docked(loc):
    who = 'client, host jumps away'
    dock(1); wait(lambda: docked(1), 40); time.sleep(2)
    con[0](f'goto {loc}'); time.sleep(8)
    here = lambda: f'world={loc} netmode=Client' in con[1]('travelinfo') and me(1, 0)[0]
    check(wait(here, 110), f'{who}: follows to {loc}')
    time.sleep(14)                      # the loadout restart swaps the ship once more
    after(1, who)


def main():
    args = sys.argv[1:]
    jump = args.pop(args.index('--jump') + 1) if '--jump' in args[:-1] else None
    cycles = next((int(a) for a in args if a.isdigit()), 2)
    if not connected(): print('no two-player session'); return 2
    if not all(addr(con[p], 'DockableStation') for p in con): print('no station here'); return 2
    if any(docked(p, 1) for p in con): print('someone is docked already'); return 2
    for n in range(cycles):
        for pid, who in ((1, 'client'), (0, 'host')):
            t0 = time.time()
            who = f'{who} #{n + 1}'; other = 1 - pid
            dock(pid)
            check(wait(lambda: docked(pid), 40), f'{who}: docks (after {time.time() - t0:.0f}s)')
            time.sleep(2)
            check(connected(), f'{who}: nobody was disconnected')
            f0 = frame(other); moving = set()
            for _ in range(4): time.sleep(0.5); moving.add(world_time(other))
            check(frame(other) - f0 > 10 and len(moving) > 1, f'{who}: the other game keeps running')
            check(not docked(other, 1), f'{who}: the other player was not docked along')
            wait(lambda: apart(pid) < 2000, 10); g = apart(pid)
            check(g < 2000, f'{who}: both machines have the ship at the station (gap {g:.0f})')
            undock(pid); after(pid, who)
    dock(0); dock(1)
    check(wait(lambda: docked(0) and docked(1), 30), 'both: docked at the same time')
    time.sleep(2); check(connected(), 'both: still connected while docked')
    undock(1); undock(0)
    after(1, 'client after both'); after(0, 'host after both')
    if jump: jump_while_docked(jump)
    print(f'{sum(results)}/{len(results)} checks passed')
    return 0 if all(results) else 1


def other_view():
    """The host's ship on the client: the one ship there that is not the client's own."""
    mine = me(1, 1)[0]
    for m in re.finditer(r'\.(BP_Ship_Player_C_\d+)\s+loc=\(([-\d]+), ([-\d]+), ([-\d]+)\)', con[1]('actors ESPawn 200')):
        if m.group(1) != mine: return tuple(map(float, m.groups()[1:]))
    return (float('inf'),) * 3


if __name__ == '__main__':
    sys.exit(main())
