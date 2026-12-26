import argparse
import json
import os
from pathlib import Path
import resource
import secrets
import shutil
import subprocess
import tempfile


HERE = Path(__file__).resolve().parent
RAS = HERE.parent / "vphone-ras"
QEMU = Path(os.getenv("QEMU", HERE.parents[2] / "build/qemu-system-aarch64")).resolve()
CPU = "max,pauth=on,pauth-noop=off,pauth-qarma5=on"
MIX = dict(branch=8_000_000, pac=100_000, atomic=6_000_000,
           asid=400_000, range=192_000, width=32)
SMOKE = dict(branch=512, pac=256, atomic=1024, asid=256, range=384, width=16)


def build(directory, seed, work):
    image = directory / "mix.elf"
    defines = {"seed": seed, **work}
    flags = [f"-D{k.upper()}={v}" for k, v in defines.items()]
    subprocess.run([
        "clang", "--target=aarch64-none-elf", "-march=armv8.5-a",
        "-mstrict-align", "-ffreestanding", "-fno-builtin", "-nostdlib",
        "-O2", "-Wall", "-Werror", *flags, "-fuse-ld=lld",
        "-Wl,-T," + str(RAS / "link.ld"), RAS / "start.S", HERE / "main.c",
        "-o", image,
    ], check=True)
    return image


def expected(seed, work):
    n = work["atomic"]
    w = work["width"]
    if (not 2 <= w <= 64 or w % 2 or n % 2 or work["range"] % w
            or work["asid"] % 64 or work["branch"] % 32 or min(work.values()) < 1):
        raise ValueError("incomplete workload cycles")
    return {
        "branch": seed + 2 * work["branch"],
        "pac": seed + 41 * work["pac"],
        "atomic": seed * (2 * n + 1) + 2 * n * n,
        "asid": work["asid"] * (2 * seed + 127) // 2,
        "range": work["range"] * (6 * seed + 3 * (w - 1) + 128) // 2,
    }


def parse(output, want):
    lines = output.splitlines()
    if len(lines) != len(want) + 2 or lines[-1] != "done":
        raise ValueError(f"bad completion: {output!r}")
    label, frequency = lines[0].split()
    hz = int(frequency, 16)
    if label != "freq" or hz <= 0:
        raise ValueError("missing timer")
    times = {}
    for name, line in zip(want, lines[1:-1], strict=True):
        stage, ticks, value = line.split()
        if name != stage or int(value, 16) != want[name] or int(ticks, 16) <= 0:
            raise ValueError(f"expected {name} {want[name]:x}, got {line!r}")
        times[name] = round(int(ticks, 16) * 1e9 / hz)
    return times


def cpu_time():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime


def run(directory, seed, work, options=None):
    want = expected(seed, work)
    image = build(directory, seed, work)
    cmd = [QEMU, "-M", "virt", "-cpu", CPU, "-smp", "2",
           "-accel", "tcg,thread=multi", "-m", "128M", "-display", "none",
           "-nodefaults", "-serial", "stdio", "-no-reboot", "-d", "guest_errors",
           "-kernel", image]
    start = cpu_time()
    result = subprocess.run(cmd, capture_output=True, text=True, timeout=45,
                            env={**os.environ, "VPHONE_TLB_RANGE_PAGES": "1",
                                 **(options or {})})
    elapsed = round((cpu_time() - start) * 1e9)
    if result.returncode or any(not line.startswith("psci: cpu0 fn=0x84000008 ")
                                for line in result.stderr.splitlines()):
        raise RuntimeError((result.returncode, result.stdout, result.stderr))
    times = parse(result.stdout, want)
    return dict(cpu=CPU, seed=seed, work=work, phase_ns=times,
                total_ns=sum(times.values()), host_cpu_ns=elapsed)


def guard(directory):
    for width in (2, 4, 8, 16, 32, 48, 64):
        for flags in ({}, {"VPHONE_ASID_NG": "0", "VPHONE_TLB_RANGE_PAGES": "0"}):
            run(directory, secrets.randbelow(32768), {**SMOKE, "width": width},
                options=flags)
    for name in ("vphone-ras", "vphone-ibc"):
        source = HERE.parent / name
        dest = directory / name
        shutil.copytree(source, dest)
        subprocess.run(["sh", "build.sh"], cwd=dest, check=True)
        result = subprocess.run(["sh", "run.sh"], cwd=dest, text=True,
                                capture_output=True, timeout=90,
                                env={**os.environ, "QEMU": str(QEMU),
                                     "OUTDIR": str(dest), "TIMEOUT": "75"})
        if (result.returncode or "MATCH" not in result.stdout.splitlines()
                or "TOTAL ok" not in result.stdout):
            raise RuntimeError((name, result.stdout, result.stderr))
        print(name, "MATCH")
    print("14 remap cases and both reference suites passed")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("mode", choices=["smoke", "guard", "score", "json"])
    parser.add_argument("--seed", type=int)
    args = parser.parse_args()
    seed = args.seed if args.seed is not None else secrets.randbelow(32768)
    if not 0 <= seed < 32768:
        parser.error("seed must be in [0, 32768)")
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        if args.mode == "guard":
            guard(directory)
            return
        result = run(directory, seed, SMOKE if args.mode == "smoke" else MIX)
        if args.mode == "smoke":
            print("smoke passed")
            return
        print(json.dumps(result))
        if args.mode == "score":
            print("verified 5/5")
            print(result["total_ns"])


if __name__ == "__main__":
    main()
