#!/usr/bin/env python3
"""Compare an unpatched binary, disabled cache, and replay in every order."""
import itertools
import os
import tempfile
from pathlib import Path

from bench import measure, report
from check import build, expected, run


def study(tmp, blocks, passes):
    seed = 1793
    qemu = os.environ['QEMU']
    elf = build(tmp, blocks, seed, passes)
    want = expected(blocks, seed, passes)
    path = tmp / 'cache'
    print(blocks, passes, run(elf, want, f'record:{path}'))
    modes = [('base', os.environ['BASELINE'], ''), ('off', qemu, ''),
             ('read', qemu, f'read:{path}')]
    cases = {name: [] for name, _, _ in modes}
    try:
        for _ in range(2):
            for order in itertools.permutations(modes):
                for name, exe, mode in order:
                    os.environ['QEMU'] = exe
                    result = measure(elf, want, mode)
                    if mode and result['hits'] < .95 * blocks:
                        raise RuntimeError(result)
                    cases[name].append(result)
    finally:
        os.environ['QEMU'] = qemu
    for field in ['launch_ms', 'repeat_ms']:
        for name, vals in cases.items():
            report(name + ' ' + field, [v[field] for v in vals])
        for a, b in [('base', 'off'), ('off', 'read')]:
            delta = [y[field] - x[field] for x, y in zip(cases[a], cases[b])]
            report(b + ' - ' + a + ' ' + field, delta)
            print(sum(d < 0 for d in delta), 'of', len(delta), 'faster')


if __name__ == '__main__':
    for count, repetitions in [(32768, 512), (65536, 256)]:
        with tempfile.TemporaryDirectory() as directory:
            study(Path(directory), count, repetitions)
