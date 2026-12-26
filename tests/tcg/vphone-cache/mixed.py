#!/usr/bin/env python3
"""Compare the five existing vphone-mix phases with and without host replay."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from bench import report
from check import command, number

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'vphone-mix'))
import run as mix


def main(tmp, runs):
    seed = 5291
    image = mix.build(tmp, seed, mix.MIX)
    want = mix.expected(seed, mix.MIX)
    path = tmp / 'cache'
    modes = ['', f'read:{path}']
    results = {m: [] for m in modes}

    def execute(mode):
        result = subprocess.run(command(image, mix.CPU, 'tcg,thread=multi', 2),
                                env={**os.environ, 'VPHONE_TLB_RANGE_PAGES': '1',
                                     'TCG_A64_CACHE': mode}, capture_output=True,
                                check=True, text=True, timeout=60)
        times = mix.parse(result.stdout, want)
        if mode.startswith('read:') and not number(result.stderr, 'hits'):
            raise RuntimeError(result.stderr)
        return {**times, 'total': sum(times.values()),
                'hits': number(result.stderr, 'hits')}

    execute(f'record:{path}')
    for i in range(runs):
        for mode in modes[::(-1)**i]:
            results[mode].append(execute(mode))
    for mode in modes:
        print(mode or 'off')
        for phase in results[mode][0]:
            if phase == 'hits':
                report('hits', [r[phase] for r in results[mode]])
                continue
            report(f'{phase}_ms', [r[phase] / 1e6 for r in results[mode]])
    deltas = [(b['total'] - a['total']) / 1e6 for a, b in zip(*results.values())]
    report('read_minus_off_ms', deltas)
    print(f'read faster: {sum(x < 0 for x in deltas)}/{len(deltas)}')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        main(Path(directory), int(sys.argv[1]) if len(sys.argv) > 1 else 9)
