#!/usr/bin/env python3
"""Alternate cold and replay processes; compare private memory in live groups."""
import argparse
import contextlib
import os
import re
import select
import statistics
import subprocess
import tempfile
import time
from pathlib import Path

from check import build, command, expected, number, run


def report(name, values):
    print(f'{name}: median {statistics.median(values):.2f} '
          f'[{min(values):.2f}, {max(values):.2f}] n={len(values)}')


def start(stack, elf, mode):
    p = stack.enter_context(subprocess.Popen(
        command(elf), bufsize=0, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        env={**os.environ, 'TCG_A64_CACHE': mode}))
    stack.callback(p.kill)
    return p


def read(p, count):
    data = b''
    while len(data) < count:
        if not select.select([p.stdout], [], [], 60)[0]:
            raise RuntimeError('guest timed out')
        part = p.stdout.read(count - len(data))
        if not part:
            raise RuntimeError(p.stderr.read().decode())
        data += part
    return data


def measure(elf, answer, mode):
    with contextlib.ExitStack() as stack:
        t0 = time.monotonic_ns()
        p = start(stack, elf, mode)
        data = read(p, 1)
        t1 = time.monotonic_ns()
        data += read(p, 1)
        t2 = time.monotonic_ns()
        data += read(p, 1)
        t3 = time.monotonic_ns()
        data += read(p, len(answer) - 3)
        extra, err = p.communicate(timeout=30)
        if p.returncode or data + extra != answer:
            raise RuntimeError((data, extra, err))
        return dict(process_ms=(time.monotonic_ns() - t0) / 1e6,
                    launch_ms=(t2 - t0) / 1e6, first_ms=(t2 - t1) / 1e6,
                    repeat_ms=(t3 - t2) / 1e6,
                    generation_ms=number(err.decode(), 'generation_ns') / 1e6,
                    generated=number(err.decode(), 'generated'),
                    hits=number(err.decode(), 'hits'))


def memory(elf, answer, mode, count, path):
    with contextlib.ExitStack() as stack:
        procs = [start(stack, elf, mode) for _ in range(count)]
        for p in procs:
            if read(p, len(answer)) != answer:
                raise RuntimeError('wrong result')
        for p in procs:
            maps = Path(f'/proc/{p.pid}/smaps').read_text()
            private = sum(map(int, re.findall(r'^Private_(?:Dirty|Clean):\s+(\d+)',
                                              maps, re.M)))
            rx = 0
            huge = 0
            for area in re.split(r'(?=^[0-9a-f]+-[0-9a-f]+ )', maps, flags=re.M):
                if ' r-xp ' in area and str(path) in area:
                    if int(re.search(r'^Private_Dirty:\s+(\d+)', area, re.M)[1]):
                        raise RuntimeError('executable page went private')
                    rx += sum(map(int, re.findall(
                        r'^Shared_(?:Dirty|Clean):\s+(\d+)', area, re.M)))
                    huge += sum(map(int, re.findall(
                        r'^(?:Shmem|File)PmdMapped:\s+(\d+)', area, re.M)))
            if mode.startswith('read:') and not rx:
                raise RuntimeError('no shared executable pages')
            yield dict(private_MiB=private / 1024, shared_RX_MiB=rx / 1024,
                       huge_RX_MiB=huge / 1024)


def bench(args, tmp):
    cache = tmp / 'cache'
    modes = ['', f'read:{cache}']
    cases = {m: [] for m in modes}
    mem = {m: [] for m in modes}
    seed = 183
    elf = build(tmp, args.blocks, seed, args.passes)
    answer = expected(args.blocks, seed, args.passes)
    record = run(elf, answer, f'record:{cache}')
    print(record.strip(), f'file={cache.stat().st_size} bytes')
    for i in range(args.runs):
        for mode in modes[::(-1)**i]:
            sample = measure(elf, answer, mode)
            if not mode:
                instrumented = measure(elf, answer, 'stats')
                if instrumented['generated'] < args.blocks:
                    raise RuntimeError(instrumented)
                for field in ['generated', 'generation_ms']:
                    sample[field] = instrumented[field]
            if sample['generated'] and not sample['generation_ms']:
                raise RuntimeError(sample)
            if mode.startswith('read:') and sample['hits'] < .95 * args.blocks:
                raise RuntimeError(sample)
            cases[mode].append(sample)
    records = []
    for _ in range(args.runs):
        path = tmp / 'new-cache'
        records.append(measure(elf, answer, f'record:{path}')['process_ms'])
        path.unlink()
    report('record_process_ms', records)
    held = build(tmp, args.blocks, seed, hold=1)
    result = expected(args.blocks, seed)
    for i in range(args.runs):
        for mode in modes[::(-1)**i]:
            mem[mode].extend(memory(held, result, mode, args.phones, cache))
    for mode in modes:
        print(mode or 'off (generation intervals measured separately)')
        for group in [cases[mode], mem[mode]]:
            for field in group[0]:
                report(field, [x[field] for x in group])
    for field in ['launch_ms', 'first_ms', 'repeat_ms']:
        deltas = [b[field] - a[field] for a, b in zip(*cases.values())]
        report(f'read_minus_off_{field}', deltas)
        print(f'read faster: {sum(x < 0 for x in deltas)}/{len(deltas)}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--blocks', type=int, default=65536)
    parser.add_argument('--passes', type=int, default=64)
    parser.add_argument('--runs', type=int, default=7)
    parser.add_argument('--phones', type=int, default=4)
    with tempfile.TemporaryDirectory() as directory:
        bench(parser.parse_args(), Path(directory))
