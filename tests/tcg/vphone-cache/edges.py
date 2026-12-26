#!/usr/bin/env python3
"""Check parallel vCPUs, large arenas, binary mismatch, and one-time publish."""
import hashlib
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

from check import number, run


def check(tmp):
    elf = tmp / 'smp.elf'
    obj = tmp / 'smp.o'
    subprocess.run(['aarch64-linux-gnu-as', '-o', obj,
                    Path(__file__).with_name('smp.S')], check=True)
    subprocess.run(['aarch64-linux-gnu-ld', '-Ttext=0x40080000', '-o',
                    elf, obj], check=True)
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


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        check(Path(directory))
