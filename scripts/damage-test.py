#!/usr/bin/env python3
"""Does a client's ship take damage, and does the client see it?

Parks the client among enemies with god mode off and follows its shield, armor and hull on both machines until
it dies and is put back in a ship. Every other live test runs with `god 1`, which stops a ship at a sliver of
shield, so none of them notices when players no longer take damage.

Afterwards it pulls the trigger: a respawned ship whose guns no longer work is a failure too.

Usage: damage-test.py [max seconds=120] [--host]      --host: the same for the host's own ship
Exit code: 0 = pass, 1 = fail, 2 = could not measure (no enemies, or they did not shoot enough).
"""
import os, re, socket, struct, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RATIO = int(re.search(r'namespace UHealthComponent \{.*?HitpointRatio = 0x([0-9A-F]+)',
                      open(os.path.join(ROOT, 'sdk/gen/offsets.h')).read(), re.S).group(1), 16)   # from UHitpointComponent
START = 0.3
LAYERS = ('Shield', 'Armor', 'Health')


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


def pawn(con, pid):
    m = re.search(rf'\[{pid}\].*?pawn=(\S+)', con('players'))
    return m.group(1) if m else None


def layers(con, name):
    """Component address per layer, of the ship called name."""
    m = re.search(rf'^([0-9A-F]+)\s.*\.{re.escape(name or "?")}\s', con('actors ESPawn 200'), re.M)
    if not m: return None
    props = con(f'props 0x{m.group(1)}')
    found = [re.search(rf'= {l}Component .*?([0-9A-F]{{16}})\s*$', props, re.M) for l in LAYERS]
    return [f.group(1) for f in found] if all(found) else None


def ratios(con, comps):
    out = []
    for c in comps:
        m = re.search(r'\+0x[0-9A-F]+\s+(-?\d+)', con(f'peek 0x{c} {RATIO:X} 1 d'))
        out.append(struct.unpack('<f', struct.pack('<i', int(m.group(1))))[0] if m else None)
    return out


def main():
    args = [a for a in sys.argv[1:] if a.isdigit()]
    limit = int(args[0]) if args else 120
    host = Console(27100)
    # pid: whose ship; client: the machine that player sits at (for --host, the host itself)
    pid = 0 if '--host' in sys.argv else 1
    client = Console(27101) if pid else host
    host(f'god 1 {1 - pid}'); host(f'god 0 {pid}'); client('god 0')     # the other ship must survive
    first, mine = pawn(host, pid), pawn(client, pid)
    h, c = layers(host, first), layers(client, mine)
    if not h or not c: print('!! cannot read the client ship\'s hitpoint components'); return 2

    # Start worn down, and once the shield has been seen dropping keep it at zero: it regenerates, and a few scouts
    # may never get through it. Everything armor and hull lose below START has to come from enemy fire.
    for comp in h: host(f'call 0x{comp} SetCurrentHitpointsWithRatio {START}')
    time.sleep(1.5)
    worn = ratios(host, h)[1:]       # not the shield: unharmed, it is back up within seconds
    if None in worn or max(worn) > START + 0.05: print('!! could not lower the hitpoints'); return 2

    low_h, low_c, gaps, last = [1.0] * 3, [1.0] * 3, [], None
    lost_h, lost_c, prev = 0.0, 0.0, None      # shield lost between samples while nothing but the enemies touched it
    start, n, died = time.time(), 0, None
    while time.time() - start < limit:
        if pawn(host, pid) != first and layers(host, pawn(host, pid)): died = time.time() - start; break
        if n % 5 == 0:
            foes = re.findall(r'\.BP_(?:Outlaw_Scout|Turret_Outlaw)\w*\s+loc=\((-?\d+), (-?\d+), (-?\d+)\)', host('actors ESPawn 200'))
            if not foes and n == 0: print('!! no enemies in this location'); return 2
            if foes:
                f = foes[n // 5 // 3 % len(foes)]      # move on after three stops: some enemies cannot reach us
                client('tp %d %s %s' % (int(f[0]) + 900, f[1], f[2]))
        n += 1
        rh, rc = ratios(host, h), ratios(client, c)
        if None not in rh: low_h = [min(a, b) for a, b in zip(low_h, rh)]
        if None not in rc: low_c = [min(a, b) for a, b in zip(low_c, rc)]
        if None not in rh + rc: gaps.append(max(abs(a - b) for a, b in zip(rh, rc)))
        if lost_h < 0.1 and None not in rh + rc:
            if prev: lost_h += max(0, prev[0] - rh[0]); lost_c += max(0, prev[1] - rc[0])
            prev = (rh[0], rc[0])
        elif lost_h >= 0.1:
            host(f'call 0x{h[0]} SetCurrentHitpointsWithRatio 0')
        row = '  '.join(f'{l.lower()} {a:.2f}/{b:.2f}' for l, a, b in zip(LAYERS, rh, rc) if None not in (a, b))
        if row != last and n % 4 == 1: print(f'{time.time() - start:5.0f}s  host/client: {row}', flush=True)
        last = row
        time.sleep(0.5)

    back = None
    for _ in range(20):
        now = layers(client, pawn(client, pid)) if died and pawn(client, pid) != mine else None
        if now: back = ratios(client, now); break
        if not died: break
        time.sleep(1)
    shoots = False
    if back:
        time.sleep(2)
        m = re.search(rf'^([0-9A-F]+)\s.*\.{re.escape(pawn(host, pid))}\s', host('actors ESPawn 200'), re.M)
        g = m and re.search(r'\sPrimaryWeapons\s+ObjectProperty.*?([0-9A-F]{16})\s*$', host(f'props 0x{m.group(1)}'), re.M)
        client('fire primary on'); time.sleep(0.7)
        shoots = bool(g) and bool(re.search(r'bFireActivated\s+\w+\s+=\s+true', host(f'props 0x{g.group(1)} bFireActivated')))
        client('fire primary off')
    gap = sorted(gaps)[len(gaps) // 2] if gaps else 1.0
    print('lowest on host  :', [round(x, 2) for x in low_h], '\nlowest on client:', [round(x, 2) for x in low_c])
    print(f'shield lost to enemy fire: host {lost_h:.2f}, client {lost_c:.2f}')
    if lost_h < 0.1: print('==> INCONCLUSIVE: the enemies hardly shot at the ship'); return 2
    ok = True
    for name, good in (('enemy fire takes down shield, armor and hull on the host', max(low_h) < 0.05),
                       ('the player sees all three go down', max(low_c) < 0.1 and lost_c > 0.05),
                       (f'the player\'s bars follow the host (median gap {gap:.3f})', gap < 0.1),
                       ('the ship is destroyed', died is not None),
                       (f'the player is back in a repaired ship {[round(x, 2) for x in back] if back else ""}',
                        bool(back) and None not in back and min(back) > 0.5),
                       ('the guns of that ship work again', shoots)):
        print('PASS ' if good else 'FAIL ', name); ok &= good
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
