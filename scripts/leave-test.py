#!/usr/bin/env python3
"""Leave a session the way a player does: follow a jump, return to the main menu, then load a save.

A client that had followed the host through a jump crashed on the way to the main menu. Needs a running two-instance
session; it ENDS that session for the client. Exit 0 = pass, 1 = fail.

Usage: leave-test.py [LocationID to jump to = S01L04] [save = the pinned test save]
"""
import re, socket, sys, time

def once(port, cmd):
    try:
        with socket.create_connection(('127.0.0.1', port), timeout=20) as s:
            b = b''; greeted = False
            while True:
                chunk = s.recv(65536)
                if not chunk: return ''
                b += chunk
                if b.endswith(b'<<END>>\n'):
                    if greeted: return b.decode('utf-8', 'replace')
                    greeted = True; b = b''; s.sendall((cmd + '\n').encode())
    except OSError:
        return ''

H, C = (lambda c: once(27100, c)), (lambda c: once(27101, c))
results = []

def until(cond, secs):
    end = time.time() + secs
    while time.time() < end:
        if cond(): return True
        time.sleep(1)
    return False

def check(ok, what):
    results.append(bool(ok)); print(('PASS  ' if ok else 'FAIL  ') + what, flush=True)
    return ok

loc = sys.argv[1] if len(sys.argv) > 1 else 'S01L04'
save = sys.argv[2] if len(sys.argv) > 2 else 'ES2__AUTO_2026.08.20-12.44.41'
if 'netmode=Client' not in C('travelinfo'): sys.exit('no client in a session')
H(f'goto {loc}'); time.sleep(8)
check(until(lambda: f'world={loc} netmode=Client' in C('travelinfo'), 110), f'the client follows the host to {loc}')
time.sleep(13)
C('call pc ReturnToMainMenu'); time.sleep(4)
if check(until(lambda: re.search(r'world=\S*(MainMenu|EntryMap)', C('travelinfo')), 60), 'the client returns to the main menu'):
    time.sleep(10)
    check(C('ping'), 'and its game is still running')
    C(f'call UserFunctionsLib LoadGame world {save} 0'); time.sleep(5)
    check(until(lambda: re.search(r'world=S\w+ netmode=Standalone', C('travelinfo')), 90), 'it can load a save from there')
check('netmode=ListenServer' in H('travelinfo'), 'the host plays on')
print(f'{sum(results)}/{len(results)} checks passed'); sys.exit(0 if all(results) else 1)
