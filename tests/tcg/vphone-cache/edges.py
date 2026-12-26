#!/usr/bin/env python3
"""Check parallel vCPUs, large arenas, binary mismatch, and one-time publish."""
import hashlib
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

from bench import memory
from check import build, expected, number, run


def assemble(tmp, name):
    elf = tmp / f'{name}.elf'
    obj = tmp / f'{name}.o'
    subprocess.run(['aarch64-linux-gnu-as', '-o', obj,
                    Path(__file__).with_name(f'{name}.S')], check=True)
    subprocess.run(['aarch64-linux-gnu-ld', '-Ttext=0x40080000', '-o',
                    elf, obj], check=True)
    return elf


def check(tmp):
    elf = assemble(tmp, 'smp')
    machine = dict(accel='tcg,thread=multi,tb-size=3072', smp=2)
    path = tmp / 'smp.cache'
    record = f'record:{path}'
    read = f'read:{path}'
    run(elf, b'Y', '', **machine)
    run(elf, b'Y', record, **machine)
    before = hashlib.sha256(path.read_bytes()).digest()
    for _ in range(3):
        log = run(elf, b'Y', read, **machine)
        if number(log, 'hits') < 8000:
            raise RuntimeError(log)
    for cpu in ['max,sve-max-vq=2', 'max,pauth-noop=off,pauth-qarma5=on']:
        log = run(elf, b'Y', read, cpu=cpu, **machine)
        if 'cache rejected' not in log or number(log, 'hits'):
            raise RuntimeError((cpu, log))
    log = run(elf, b'Y', record, **machine)
    if 'cannot publish' not in log or hashlib.sha256(path.read_bytes()).digest() != before:
        raise RuntimeError('overwrote an active cache')
    other = tmp / 'different-qemu'
    shutil.copy(os.environ['QEMU'], other)
    with other.open('ab') as f:
        f.write(b'changed build')
    old = os.environ['QEMU']
    try:
        os.environ['QEMU'] = str(other)
        log = run(elf, b'Y', read, **machine)
    finally:
        os.environ['QEMU'] = old
    if 'cache rejected' not in log or number(log, 'hits'):
        raise RuntimeError('stale executable')
    print('parallel execution, relinking, CPU options, no overwrite and stale build: passed')

    elf = assemble(tmp, 'fault')
    run(elf, b'Y', '')
    run(elf, b'Y', f'record:{tmp}/fault')
    log = run(elf, b'Y', f'read:{tmp}/fault')
    if number(log, 'hits') < 128:
        raise RuntimeError(log)
    print('64 synchronous exceptions with the exact fault PC: passed')

    seed = 534
    run(build(tmp, 1024, seed, 3), expected(1024, seed, 3), f'record:{tmp}/small')
    log = run(build(tmp, 8192, seed, 3), expected(8192, seed, 3),
              f'read:{tmp}/small', accel='tcg,tb-size=1')
    if number(log, 'hits') < 4000 or number(log, 'generated') < 4 * 7000:
        raise RuntimeError(log)
    print('repeated replay after full TB flushes: passed')


def stage(tmp):
    n, seed = 16384, 375
    elf, ans = build(tmp, n, seed), expected(n, seed)
    with tempfile.TemporaryDirectory(dir='/tmp') as directory:
        master = Path(directory) / 'master'
        run(elf, ans, f'record:{master}')
        cached = tmp / 'staged'
        shutil.copy(master, cached)
        accepted = []
        for path in [master, cached]:
            mode = f'read:{path}'
            log = run(elf, ans, mode)
            if path == master and 'huge pages unavailable' in log:
                if number(log, 'hits') or number(log, 'generated') < n:
                    raise RuntimeError(log)
                continue
            if number(log, 'hits') < .95 * n:
                raise RuntimeError(log)
            accepted.append((path, mode))
        held = build(tmp, n, seed, hold=1)
        for path, mode in accepted:
            for sample in memory(held, ans, mode, 2, path):
                if sample['huge_RX_MiB'] < 4:
                    raise RuntimeError((path, sample))
    print('persistent master and shared staged copy: passed')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir=os.environ.get('TMPDIR', '/dev/shm')) as directory:
        check(Path(directory))
        stage(Path(directory))
