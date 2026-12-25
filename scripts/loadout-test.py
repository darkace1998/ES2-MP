#!/usr/bin/env python3
"""Provenance test: does the host really build the client's pawn from the CLIENT's ship data?

Starts a host, starts a client, tells the client to rewrite its outgoing ship blob (coil_gun ->
scatter_gun) and to send it, then compares the equipped weapons of both players' pawns ON THE HOST.
If the client's pawn shows the rewritten weapon and the host's does not, the loadout came from the client.

Exit code: 0 = it did, 1 = it did not, 2 = could not measure (the client carries no such weapon to rewrite).
"""
import subprocess, sys, os, time, re
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
def con(port, cmd, t=120):
    return subprocess.run(['python3', os.path.join(ROOT, 'scripts/console.py'), str(port), cmd],
                          capture_output=True, text=True, timeout=t).stdout

def pawn_weapons():
    """{player id: (pawn name, [weapon template ids])}, as the host has them."""
    pl = con(27100, 'players')
    # The name column is a Steam persona (spaces and brackets are routine), so never \S+ for it.
    pawns = {int(a): b for a, b in re.findall(r'\[(\d+)\]\s+.*?\s+(?:local|remote)\s+pc=\S+\s+pawn=(\S+)', pl)}
    addr = {}
    for line in con(27100, 'actors ESPawn 60').split('\n'):
        mm = re.match(r'([0-9A-F]{8,16})\s+\S+\s+(\S+)', line)
        if mm: addr[mm.group(2).split('.')[-1]] = mm.group(1)
    res = {}
    for pid, pawn in sorted(pawns.items()):
        out = con(27100, f'shipdata weapons 0x{addr[pawn]}') if pawn in addr else ''
        print(f'--- {"HOST  " if pid == 0 else "CLIENT"} player {pid}: {pawn}')
        print(out or '   (pawn address not found)')
        res[pid] = (pawn, re.findall(r'^\s+\[\d+\]\s+(\S+)\s+level=', out, re.M))
    return res

def judge(before, after, frm, to):
    """(exit code, verdict) from two pawn_weapons() readings."""
    if 0 not in before or 1 not in before: return 2, 'need a host and a client, both flying'
    if not any(frm in w for w in before[1][1]): return 2, f"the client's ship carries no {frm} to rewrite: {before[1][1]}"
    if 0 not in after or 1 not in after or not after[1][1]: return 1, "could not read both ships afterwards"
    host, client = after[0][1], after[1][1]
    if any(frm in w for w in client) or not any(to in w for w in client):
        return 1, f"the client's ship on the host does not show the rewrite: {client}"
    if host != before[0][1]: return 1, f"the host's own ship changed: {before[0][1]} -> {host}"
    return 0, "the client's ship on the host was built from the client's data"

def main():
    frm = sys.argv[1] if len(sys.argv) > 1 else 'coil_gun'
    to  = sys.argv[2] if len(sys.argv) > 2 else 'scatter_gun'
    print(con(27100, 'god 1').strip())      # keep the host alive so it does not die mid-test
    print(con(27101, 'god 1').strip())
    print('== before')
    before = pawn_weapons()
    print(f'== client will rewrite {frm} -> {to} in its outgoing ship blob')
    print(con(27101, f'shipdata tweak {frm} {to}').strip())
    print(con(27101, 'shipdata send').strip())
    time.sleep(10)
    # the host applies a client's loadout once per session; force it to re-apply the tweaked blob
    print(con(27100, 'shipdata apply 1').strip())
    time.sleep(8)
    print('== after')
    code, verdict = judge(before, pawn_weapons(), frm, to)
    print(f'{("PASS", "FAIL", "INCONCLUSIVE")[code]}  {verdict}')
    return code

if __name__ == '__main__':
    sys.exit(main())
