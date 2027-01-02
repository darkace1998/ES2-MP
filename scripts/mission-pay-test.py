#!/usr/bin/env python3
"""A mission that pays from its own script has to pay every player, and the talk before it has to run on both machines.

Needs a running two-instance session at S01L04, in a save where S001 waits to be reported to the trader.

Usage: mission-pay-test.py [--host-only]     (~2 min; completes S001)   --host-only: the client keeps flying meanwhile
Exit 0 = pass, 1 = fail, 2 = could not test.
"""
import importlib.util, os, re, sys, time
spec = importlib.util.spec_from_file_location('dock_test', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'dock-test.py'))
k = importlib.util.module_from_spec(spec); spec.loader.exec_module(k)


def credits(on): return int(re.search(r'credits=(\d+)', k.con[on]('world')).group(1))
def xp(on): return int(re.search(r' xp=(\d+)', k.con[on]('world').split('local player')[1]).group(1))
def talking(on): return 'return true' in k.con[on]('call DialogManager IsAnyDialogRunningOrEnqueued')


def main():
    if not k.connected() or 'S001_Task3_Task_ReturnToStation state=4' not in k.con[0]('missions S001'):
        print('no session, or S001 is not waiting to be reported'); return 2
    before = [credits(0), credits(1)]; xp0 = [xp(0), xp(1)]
    who_docks = (0,) if '--host-only' in sys.argv else (1, 0)
    for p in who_docks: k.dock(p)
    if not k.wait(lambda: all(k.docked(p) for p in who_docks), 40): print('could not dock'); return 2
    k.check(k.wait(lambda: all(talking(p) for p in who_docks), 30), 'the trader talks to everyone who docked')
    k.check(k.wait(lambda: credits(0) > before[0], 120), f'the host is paid ({credits(0) - before[0]})')
    time.sleep(8)
    paid = [credits(0) - before[0], credits(1) - before[1]]
    k.check(paid[1] == paid[0] > 0, f'the joined player gets the same, once (host {paid[0]}, client {paid[1]})')
    k.check(k.wait(lambda: not talking(1), 40), 'the talk ends on the joined player\'s machine by itself')
    time.sleep(5)
    got = [xp(0) - xp0[0], xp(1) - xp0[1]]; paid = [credits(0) - before[0], credits(1) - before[1]]
    k.check(got[1] == got[0] > 0, f'both get the same XP (host {got[0]}, client {got[1]})')
    k.check(paid[1] == paid[0], f'and nobody is paid again after the talk (host {paid[0]}, client {paid[1]})')
    for p in who_docks: k.undock(p)
    for p in who_docks: k.after(p, ('host', 'client')[p])
    print(f'{sum(k.results)}/{len(k.results)} checks passed')
    return 0 if all(k.results) else 1


if __name__ == '__main__':
    sys.exit(main())
