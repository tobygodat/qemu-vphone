#!/usr/bin/env python3
"""Run with QEMU=/path/to/qemu-system-aarch64 python3 check.py."""
import os
import re
import secrets
import subprocess
import tempfile
from pathlib import Path


def build(tmp, blocks, seed, passes=0, delta=0, hold=0):
    obj = tmp / 'guest.o'
    elf = tmp / 'guest.elf'
    defs = dict(BLOCKS=blocks, SEED=seed, PASSES=passes, DELTA=delta, HOLD=hold)
    args = [a for k, v in defs.items() for a in ['--defsym', f'{k}={v}']]
    subprocess.run(['aarch64-linux-gnu-as', *args, '-o', obj,
                    Path(__file__).with_name('guest.S')], check=True)
    subprocess.run(['aarch64-linux-gnu-ld', '-Ttext=0x40080000', '-o',
                    elf, obj], check=True)
    return elf


def expected(blocks, seed, passes=0, delta=0):
    mask = (1 << 64) - 1
    x = seed
    for _ in range(passes + 1):
        for i in range(blocks):
            x = (x + ((i * 23 + seed) & 4095)) & mask
            x ^= (x << 9) & mask
            x = ((x >> 7) | (x << 57)) & mask
            x = (x + ((i + delta) & 4095)) & mask
    return ('SWD' + ''.join(chr(97 + int(c, 16)) for c in f'{x:016x}') + '\n').encode()


def command(elf, cpu='max', accel='tcg,tb-size=128', smp=1):
    return [os.environ['QEMU'], '-M', 'virt', '-cpu', cpu, '-accel', accel,
            '-smp', str(smp), '-m', '128M', '-nodefaults', '-display', 'none',
            '-serial', 'stdio', '-no-reboot', '-kernel', elf]


def run(elf, answer, mode, env=None, **options):
    result = subprocess.run(command(elf, **options), capture_output=True,
                            env={**os.environ, 'TCG_A64_CACHE': mode, **(env or {})},
                            check=True, timeout=30)
    if result.stdout != answer:
        raise RuntimeError((result.stdout, answer, result.stderr[-512:]))
    return result.stderr.decode()


def number(log, field):
    m = re.search(rf'\b{field}=(\d+)', log)
    return int(m[1]) if m else 0


def check(tmp):
    n, seed = 2048, secrets.randbelow(4095) + 1
    elf = build(tmp, n, seed, passes=3)
    ans = expected(n, seed, passes=3)
    path = tmp / 'cache'
    load = f'read:{path}'
    results = {}
    run(elf, ans, '')
    cold = run(elf, ans, 'stats')
    results['count'] = number(cold, 'generated') >= n
    rec = run(elf, ans, f'record:{path}')
    results['record'] = (number(rec, 'saved') > n * .95 and path.is_file()
                         and path.stat().st_mode & 0o777 == 0o600)
    original = path.read_bytes() if path.is_file() else b''
    hot = run(elf, ans, load)
    results['replay'] = (number(hot, 'hits') > n * .95 and
                         number(hot, 'generated') < n * .08)
    results['immutable'] = bool(original) and path.read_bytes() == original
    results['helpers'] = number(hot, 'helpers') > 2 and results['replay']
    for case, options in [('cpu', dict(cpu='cortex-a57')),
                          ('flags', dict(env={'VPHONE_FENCE': '0'})),
                          ('smp', dict(smp=2)),
                          ('splitwx', dict(accel='tcg,tb-size=128,split-wx=on',
                                           env={'VPHONE_TB_ARENA': '0'}))]:
        log = run(elf, ans, load, **options)
        results[case] = 'cache rejected' in log and not number(log, 'hits')
    stale = run(build(tmp, n, seed, 3, 1), expected(n, seed, 3, 1), load)
    results['stale'] = number(stale, 'mismatch') > n * .95
    elf = build(tmp, n, seed, passes=3)
    for case, data in [('truncated', original[:128]),
                       ('damaged', original[:-1] + bytes([original[-1] ^ 1])
                        if original else b'x')]:
        path.write_bytes(data)
        log = run(elf, ans, load)
        results[case] = 'cache rejected' in log and not number(log, 'hits')
    path.write_bytes(original)
    path.chmod(0o644)
    log = run(elf, ans, load)
    results['permissions'] = 'cache rejected' in log and not number(log, 'hits')
    if len(results) != 13:
        raise RuntimeError('partial suite')
    print('failed:', ', '.join(k for k, v in results.items() if not v) or 'none')
    print('completed 13/13')
    print(f'{sum(not v for v in results.values())} failed')
    return all(results.values())


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        ok = check(Path(directory))
    raise SystemExit(0 if ok or os.environ.get('SCORE_CACHE') == '1' else 1)
