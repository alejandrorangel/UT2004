"""Runs the game's -benchmark mode several times and prints each scenario's median frame time.

    python3 Tools/benchmark.py                              # the default scenarios, 3 runs each
    python3 Tools/benchmark.py -n 5 flyby-antalus           # one scenario, 5 runs
    python3 Tools/benchmark.py --vary RenderThread=True,False botmatch-deck17
    python3 Tools/benchmark.py --set Engine.GameEngine.CacheSizeMegs=128 --vsync

-benchmark plays the game at a fixed 1/30 s per frame, so a run is always the same number of frames, drawn
as fast as the machine can. Runs still differ, as something in the game reads real time, and bot matches
differ the most. The median frame time leaves out the hitches of loading and shader builds that swing
the average fps.

Flybys follow the AttractCamera points some maps have, with nobody playing, and mostly measure the GPU and
the renderer. The botmatch is CPU bound, by the game, its physics and the draw calls.

Settings given with --set and --vary are written to the ini for the runs and the ini is put back after,
-benchmark keeps the game from saving it. A key without a section is the render device's. Vsync is
turned off for the runs unless --vsync is given, with it the frame rate is the display's.
"""
import argparse
import csv
import glob
import os
import re
import statistics
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

SCENARIOS = {
    'flyby-antalus':   ('DM-Antalus?SpectatorOnly=1?AttractCam=1?QuickStart=1', 77),
    'flyby-asbestos':  ('DM-Asbestos?SpectatorOnly=1?AttractCam=1?QuickStart=1', 77),
    'flyby-anubis':    ('BR-Anubis?SpectatorOnly=1?AttractCam=1?QuickStart=1', 77),
    'botmatch-deck17': ('DM-Deck17?NumBots=16?QuickStart=1', 60),
    'botmatch-anubis': ('BR-Anubis?NumBots=12?QuickStart=1', 77),
}
DEFAULT = ['flyby-antalus', 'flyby-asbestos', 'botmatch-deck17']


def find_binary():
    found = sorted(glob.glob(os.path.join(ROOT, 'build', '*', 'System', 'ut2004-bin')), key=os.path.getmtime)
    return found[-1] if found else None


def read_ini(path):
    with open(path, encoding='utf-8', errors='surrogateescape') as f:
        return f.read()


def set_key(text, section, key, value):
    """Sets Key=Value in [Section], adding the section or the key when missing."""
    lines = text.split('\n')
    start = None
    for i, line in enumerate(lines):
        if line.strip().lower() == '[%s]' % section.lower():
            start = i
            break
    if start is None:
        if lines and lines[-1] != '':
            lines.append('')
        lines += ['[%s]' % section, '%s=%s' % (key, value), '']
        return '\n'.join(lines)
    end = start + 1
    while end < len(lines) and not lines[end].startswith('['):
        end += 1
    for i in range(start + 1, end):
        if lines[i].split('=', 1)[0].strip().lower() == key.lower():
            lines[i] = '%s=%s' % (key, value)
            return '\n'.join(lines)
    # After the section's last setting, before the blank lines that end it.
    at = end
    while at > start + 1 and lines[at - 1].strip() == '':
        at -= 1
    lines.insert(at, '%s=%s' % (key, value))
    return '\n'.join(lines)


def render_device(text):
    match = re.search(r'^\[Engine\.Engine\][^\[]*?^RenderDevice=(\S+)', text, re.M | re.S | re.I)
    return match.group(1) if match else None


def split_setting(setting, device):
    name, _, value = setting.partition('=')
    if not _:
        sys.exit('A setting is Key=Value or Section.Key=Value: %s' % setting)
    if '.' in name:
        section, key = name.rsplit('.', 1)
    elif device:
        section, key = device, name
    else:
        sys.exit('The ini names no render device, give the section: %s' % setting)
    return section, key, value


def frame_times(path):
    """The frame times in ms of a run's CSV, the first column after the header row."""
    times = []
    with open(path, newline='', encoding='utf-8', errors='replace') as f:
        rows = csv.reader(f)
        for row in rows:
            if row and row[0].startswith('Frame Frame'):
                break
        for row in rows:
            try:
                times.append(float(row[0]))
            except (ValueError, IndexError):
                pass
    return times


def percentile(values, fraction):
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(len(ordered) * fraction))]


def run(binary, url, seconds, ini, user_ini, csvs, timeout):
    before = set(glob.glob(os.path.join(csvs, '*.csv')))
    command = [binary, url, '-INI=' + ini, '-USERINI=' + user_ini, '-BENCHMARK', '-SECONDS=%d' % seconds]
    started = time.time()
    try:
        subprocess.run(command, cwd=os.path.dirname(binary), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=timeout)
    except subprocess.TimeoutExpired:
        print('  timed out after %d s' % timeout)
        return None
    new = sorted(set(glob.glob(os.path.join(csvs, '*.csv'))) - before, key=os.path.getmtime)
    if not new:
        print('  the run wrote no CSV, see the game log')
        return None
    times = frame_times(new[-1])
    if not times:
        return None
    return {'median': statistics.median(times), 'p90': percentile(times, 0.9), 'p99': percentile(times, 0.99),
            'fps': len(times) / (sum(times) / 1000.0), 'frames': len(times), 'wall': time.time() - started}


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0], epilog='Scenarios: ' + ', '.join(SCENARIOS),
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('scenarios', nargs='*', help='default: ' + ' '.join(DEFAULT))
    parser.add_argument('-n', '--runs', type=int, default=3, help='runs of each scenario and value, 3 by default')
    parser.add_argument('--bin', help='the game, the newest build/*/System/ut2004-bin by default')
    parser.add_argument('--ini', default='Dev.ini', help='Dev.ini by default')
    parser.add_argument('--user-ini', default='DevUser.ini', help='DevUser.ini by default')
    parser.add_argument('--home', default=os.path.expanduser('~/.ut2004'), help='the user directory with System and Benchmark, ~/.ut2004 by default')
    parser.add_argument('--set', action='append', default=[], metavar='[SECTION.]KEY=VALUE', help='an ini setting for every run')
    parser.add_argument('--vary', metavar='[SECTION.]KEY=A,B,...', help='a setting whose values take turns, run by run, to compare them')
    parser.add_argument('--vsync', action='store_true', help='leave vsync as the ini has it')
    parser.add_argument('--timeout', type=int, default=300, help='seconds a run may take, 300 by default')
    args = parser.parse_args()

    binary = os.path.abspath(args.bin) if args.bin else find_binary()
    if not binary or not os.path.exists(binary):
        sys.exit('No game binary, build one or give --bin')
    names = args.scenarios or DEFAULT
    for name in names:
        if name not in SCENARIOS:
            sys.exit('Unknown scenario %s, there are: %s' % (name, ', '.join(SCENARIOS)))
    ini_path = os.path.join(args.home, 'System', args.ini)
    if not os.path.exists(ini_path):
        sys.exit('No %s, run the game once with -INI=%s' % (ini_path, args.ini))
    csvs = os.path.join(args.home, 'Benchmark', 'CSVs')
    os.makedirs(csvs, exist_ok=True)

    original = read_ini(ini_path)
    device = render_device(original)
    fixed = [split_setting(s, device) for s in args.set]
    if not args.vsync and device:
        fixed.insert(0, (device, 'UseVSync', 'False'))
    variants = [None]
    if args.vary:
        section, key, values = split_setting(args.vary, device)
        variants = [(section, key, v) for v in values.split(',')]

    print('%s, %s, render device %s' % (binary, args.ini, device or 'unknown'))
    for section, key, value in fixed:
        print('  [%s] %s=%s' % (section, key, value))
    results = {}
    try:
        for name in names:
            url, seconds = SCENARIOS[name]
            print('\n%s: %s' % (name, url))
            # Values take turns run by run, so a drift over time, like the Mac warming up, hits them alike.
            for i in range(args.runs):
                for variant in variants:
                    text = original
                    for section, key, value in fixed + ([variant] if variant else []):
                        text = set_key(text, section, key, value)
                    with open(ini_path, 'w', encoding='utf-8', errors='surrogateescape') as f:
                        f.write(text)
                    label = '%s=%s' % (variant[1], variant[2]) if variant else ''
                    result = run(binary, url, seconds, args.ini, args.user_ini, csvs, args.timeout)
                    if result:
                        results.setdefault((name, label), []).append(result)
                        print('  run %d %-22s median %6.3f ms  p90 %6.3f  p99 %6.3f  avg %6.1f fps  (%d frames, %.0f s)'
                              % (i + 1, label, result['median'], result['p90'], result['p99'], result['fps'], result['frames'], result['wall']))
    except KeyboardInterrupt:
        print('\nStopped')
    finally:
        with open(ini_path, 'w', encoding='utf-8', errors='surrogateescape') as f:
            f.write(original)

    if not results:
        return 1
    # The fps of the median frame, the runs' average fps above counts the hitches in.
    print('\n%-18s %-22s %10s %10s %10s %6s' % ('scenario', 'setting', 'median ms', 'spread', 'median fps', 'runs'))
    for (name, label), runs in results.items():
        medians = [r['median'] for r in runs]
        middle = statistics.median(medians)
        spread = (max(medians) - min(medians)) / middle * 100 if len(medians) > 1 else 0
        print('%-18s %-22s %10.3f %9.1f%% %10.0f %6d' % (name, label or '-', middle, spread, 1000 / middle, len(runs)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
