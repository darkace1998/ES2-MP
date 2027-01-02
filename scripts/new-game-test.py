#!/usr/bin/env python3
"""A co-op game from the very start: first mission, story film, second mission, second film, and into the third.

Needs a running two-instance session in S01L05 where both started a NEW game and player 1 joined the host.
The host's mission steps are completed by command (SwitchState), not played.

Usage: new-game-test.py     (~8 min; the films are skipped, the joined player's first)
Exit 0 = pass, 1 = fail, 2 = could not test.
"""
import importlib.util, math, os, re, sys, time
spec = importlib.util.spec_from_file_location('dock_test', os.path.join(os.path.dirname(os.path.abspath(__file__)), 'dock-test.py'))
k = importlib.util.module_from_spec(spec); spec.loader.exec_module(k)
ACTIVE, DONE = 4, 6


def world(on):
    try: m = re.search(r'world=(\S+).*netmode=(\S+)', k.con[on]('status'))
    except Exception: m = None          # loading
    return m.groups() if m else ('', '')


def hud(on): return tuple(map(int, re.search(r'hud: sent=(\d+) shown=(\d+)', k.con[on]('world')).groups()))


def finish_step():
    """Complete the innermost active step of the host's main mission; its id, or None."""
    act = {m[0] for m in re.findall(r'^  (\S+)\s+state=(\d+)', k.con[0]('missions'), re.M) if int(m[1]) == ACTIVE}
    leaf = sorted(t for t in act if '_' in t and not any(o.startswith(t + '_') for o in act))
    if not leaf: return None
    for a in re.findall(r'^([0-9A-F]{16}) ', k.con[0]('actors MissionTaskBase 60'), re.M):
        if re.search(rf'\sMissionTaskID\s+\S+\s+= {re.escape(leaf[0])}\s', k.con[0](f'props 0x{a} MissionTaskID') + ' '):
            k.con[0](f'call 0x{a} SwitchState {DONE}')
            return leaf[0]


def skip_film(on):
    m = re.search(r'^([0-9A-F]{16}) Cinematics_C', k.con[on]('actors LevelScriptActor 20'), re.M)
    if m: k.con[on](f'call 0x{m.group(1)} OnMovieFinishedPlaying')


def films():
    """Skip the film both are watching; true once they are back in one session."""
    k.check(k.wait(lambda: world(1) == ('Cinematics', 'Standalone'), 30), 'the joined player watches it too, on their own machine')
    time.sleep(4); skip_film(1); time.sleep(10); skip_film(0)
    return k.wait(lambda: together() and world(0)[0] == 'S01L11', 90)


def looks(on):
    """Each player ship as this machine shows it: its parts, by who flies it (0 = host, 1 = joined player)."""
    out = {}
    for line in k.con[on]('actors ESPawn 200').splitlines():
        m = re.match(r'([0-9A-F]{16}) BP_Ship_Player.*role=(\d)', line)
        if not m: continue
        a, parts = m.group(1), []
        for part in ('Body', 'Wings', 'Rear', 'Extension'):
            c = re.search(rf'^  0x\w+ {part} +ObjectProperty +=.* ([0-9A-F]{{16}})\s*$', k.con[on](f'props 0x{a} {part}'), re.M)
            mesh = c and re.search(r'\sStaticMesh +ObjectProperty +=\s*\S+ (\S+)', k.con[on](f'props 0x{c.group(1)} StaticMesh'))
            parts.append(mesh.group(1).split('.')[-1] if mesh else '?')
        local = k.prop(k.con[on], a, 'PlayerState') == k.prop(k.con[on], k.controller(on, on), 'PlayerState')
        out[on if local else 1 - on] = parts
    return out


def same_looks(): a, b = looks(0), looks(1); return len(a) == 2 and a == b and not any('?' in v for v in a.values())
def devices(on): return sorted(re.findall(r'inv\.dev\[\d\] (\w+)', k.con[on]('shipdata devices')))


def together(): return world(0)[1] == 'ListenServer' and world(1)[1] == 'Client' and world(0)[0] == world(1)[0]


def main():
    if not together() or world(0)[0] != 'S01L05': print('no new-game session in S01L05'); return 2
    k.check(k.wait(lambda: hud(1)[1] > 0, 90), 'the joined player gets the first objective')
    k.check(k.wait(same_looks, 30), 'both ships look the same on both machines')
    first = looks(1).get(1)
    end, steps = time.time() + 150, 0
    while time.time() < end and world(0)[0] == 'S01L05':
        k.con[0](f'story card Step {steps}')         # one is then open when the film starts: that crashed the joined player
        time.sleep(2)
        steps += bool(finish_step()); time.sleep(2)
    k.check(k.wait(lambda: world(0)[0] == 'Cinematics', 20), f'the first mission runs to its film ({steps} steps)')
    k.check(world(0)[1] == 'Standalone', 'nobody can join inside a film')
    if not k.check(films(), 'both are in the next location, in one session'): return 1
    time.sleep(5)
    scene = lambda: k.prop(k.con[0], k.controller(0, 0), 'bIsMovementBlocked') == 'true'
    k.check(k.wait(lambda: not scene(), 110), 'the opening scene ends')
    near = lambda: math.dist(k.me(0, 0)[1], k.me(1, 0)[1])
    k.check(k.wait(lambda: near() < 20000, 15), f'the joined player is where the scene left the host (gap {near():.0f})')
    k.check(k.wait(lambda: hud(1)[1] > 0, 20), 'and has the objective there')
    said = lambda: int(re.search(r'applied: tasks=\d+ dialog=(\d+)', k.con[1]('world')).group(1))
    before = said(); finish_step(); time.sleep(2); finish_step()
    k.check(k.wait(lambda: said() > before, 20), 'the talk goes on for both')
    idle = lambda: 'return false' in k.con[1]('call DialogManager IsAnyDialogRunningOrEnqueued')
    k.check(k.wait(idle, 60), "and does not get stuck on the joined player's machine")
    k.check(k.wait(same_looks, 30), 'both ships still look the same on both machines')
    k.check(looks(1).get(1) not in (None, first), "the joined player flies the story's new ship too")
    end = time.time() + 60
    while time.time() < end and world(0)[0] == 'S01L11': finish_step(); time.sleep(3)
    k.check(films(), 'the second film plays for both, and both come back')
    time.sleep(3); finish_step(); time.sleep(4)
    k.con[0]('goto S01L01')
    k.check(k.wait(lambda: together() and world(0)[0] == 'S01L01', 90), 'both jump to where the third mission plays')
    k.check(k.wait(lambda: near() < 20000, 30), f'side by side (gap {near():.0f})')
    time.sleep(10)
    k.check(near() < 20000, f'and they stay so once the joined player has their own ship (gap {near():.0f})')
    end = time.time() + 60
    while time.time() < end and 'NULL' in devices(0): finish_step(); time.sleep(4)
    k.check('NULL' not in devices(0), f'the mission gives the host devices {devices(0)}')
    k.check(k.wait(lambda: devices(1) == devices(0), 15), f'and the joined player the same {devices(1)}')
    shown = lambda on: len(re.findall(r'WG_Tutorial_Prompt_C_\d+$', k.con[on]('find WG_Tutorial_Prompt_C_ 40'), re.M))
    k.check(k.wait(lambda: shown(1) == 1, 15), f'the hint page shows on both screens, once ({shown(0)}, {shown(1)})')
    print(f'{sum(k.results)}/{len(k.results)} checks passed')
    return 0 if all(k.results) else 1


if __name__ == '__main__':
    sys.exit(main())
