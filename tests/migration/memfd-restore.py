#!/usr/bin/env python3
"""Exercise incoming RAM with stopped, diskless AArch64 virt machines on Linux."""

import argparse
from contextlib import contextmanager
import json
import mmap
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time

MIB = 1 << 20
BANKS = (32, 16)
BASE = 0x40000000


@contextmanager
def machine(binary, incoming=False, enable=False, share=True):
    args = [binary, "-machine", "virt", "-cpu", "cortex-a72", "-accel", "tcg",
            "-nodefaults", "-display", "none", "-qmp", "stdio", "-S",
            "-m", str(sum(BANKS))]
    for i, size in enumerate(BANKS):
        mem = f"memory-backend-memfd,id=b{i},size={size}M,share={'on' if share else 'off'}"
        args += ["-object", mem, "-numa", f"node,nodeid={i},memdev=b{i}"]
    if incoming:
        args += ["-incoming", "defer"]
    env = dict(os.environ, VPHONE_MEMFD_SPARSE_RESTORE="1" if enable else "0")
    with subprocess.Popen(args, env=env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, text=True) as proc:
        def qmp(cmd, **kw):
            print(json.dumps({"execute": cmd, "arguments": kw}),
                  file=proc.stdin, flush=True)
            while True:
                msg = json.loads(proc.stdout.readline())
                if "error" in msg:
                    raise RuntimeError(msg["error"])
                if "return" in msg:
                    return msg["return"]

        try:
            if "QMP" not in json.loads(proc.stdout.readline()):
                raise RuntimeError("missing QMP greeting")
            qmp("qmp_capabilities")
            banks = {p.stat().st_size // MIB: p
                     for p in Path(f"/proc/{proc.pid}/fd").iterdir()
                     if str(p.readlink()).startswith("/memfd:memory-backend-memfd")}
            yield qmp, banks
            qmp("quit")
            if proc.wait(timeout=5):
                raise RuntimeError(f"QEMU exited {proc.returncode}")
        finally:
            if proc.poll() is None:
                proc.kill()


def wait(qmp):
    while True:
        status = qmp("query-migrate").get("status")
        if status == "completed":
            return
        if status in ("failed", "cancelled"):
            raise RuntimeError(qmp("query-migrate"))
        time.sleep(0.005)


def timed_out(signum, frame):
    raise TimeoutError("migration test timed out")


def check(binary, tmp, dense, baseline):
    expected = {}
    uri = f"file:{tmp}/state"
    with machine(binary) as (qmp, banks):
        for size in BANKS:
            data = bytearray(size * MIB)
            stride = 4096 if dense else MIB
            data[stride - 1::stride] = bytes([size]) * (len(data) // stride)
            with banks[size].open("r+b") as f:
                f.write(data)
            expected[size] = data
        qmp("migrate-set-parameters", **{"max-bandwidth": 1 << 40})
        qmp("migrate", uri=uri)
        wait(qmp)

    for enable, share in [(False, True), (True, True), (True, False)]:
        with machine(binary, True, enable, share) as (qmp, banks):
            with banks[32].open("r+b") as f, mmap.mmap(f.fileno(), 0) as helper:
                helper[3 * MIB + 91] = 123
                helper[6 * MIB - 1] = 255
                qmp("migrate-incoming", uri=uri)
                wait(qmp)
                addr = BASE
                for size in BANKS:
                    allocated = banks[size].stat().st_blocks * 512
                    if share and not dense and not baseline:
                        sparse = allocated < size * MIB // 2
                        if sparse != enable:
                            raise AssertionError((size, enable, allocated))
                    output = tmp / "actual"
                    qmp("pmemsave", val=addr, size=size * MIB, filename=str(output))
                    if output.read_bytes() != expected[size]:
                        raise AssertionError(f"wrong QEMU bytes in {size} MiB")
                    if share and banks[size].read_bytes() != expected[size]:
                        raise AssertionError(f"wrong helper bytes in {size} MiB")
                    addr += size * MIB
                if share:
                    if helper[3 * MIB + 91] or helper[6 * MIB - 1] != 32:
                        raise AssertionError("preexisting shared alias is stale")
                    helper[9 * MIB + 13] = 42
                    qmp("pmemsave", val=BASE + 9 * MIB + 13, size=1,
                        filename=str(output))
                    if output.read_bytes() != b"*":
                        raise AssertionError("QEMU missed helper write")
                elif helper[3 * MIB + 91] != 123:
                    raise AssertionError("private restore modified its backing")
            print(f"ok dense={dense} enabled={enable} shared={share}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", help="path to qemu-system-aarch64")
    parser.add_argument("--baseline", action="store_true",
                        help="check bytes only on a build without sparse restore")
    args = parser.parse_args()
    signal.signal(signal.SIGALRM, timed_out)
    signal.alarm(90)
    with tempfile.TemporaryDirectory() as d:
        for dense in (False, True):
            check(args.binary, Path(d), dense, args.baseline)
