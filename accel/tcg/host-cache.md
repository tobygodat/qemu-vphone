# Share translated AArch64 code across QEMU processes

`TCG_A64_CACHE` is an experimental Linux x86-64 TCG option. One run saves
relocated host instructions. Later processes map the same file and validate
each translation block (TB) on demand. The default is off. There is no
change to the guest, the machine image, or the snapshot format.

**Treat the file as an executable and as private guest data.** Use a private
directory and only files you produced and trust. Never modify or truncate a
file in use. A checksum detects corruption, not a malicious producer or a
concurrent writer. Do not distribute the file.

## Record once and reuse the same file

1. Choose a new absolute path in a directory you own with mode `0700`.
2. Run your AArch64 workload with `TCG_A64_CACHE=record:/absolute/path`.
   Let QEMU exit normally. The recorder creates a `0600` temporary file,
   syncs its contents, and links it into place without replacing an existing file.
3. On Linux with executable tmpfs and huge pages, stage a persistent master
   once per host boot. Use the **same staged inode** for all workers:

   ```sh
   stage=$(mktemp -d /dev/shm/tcg.XXXXXXXX)
   install -m 600 /absolute/path "$stage/code"
   export TCG_A64_CACHE="read:$stage/code"
   ```

4. Launch fresh processes with the same QEMU binary, CPU configuration,
   and workload. Check the `hits` and `generated` totals at exit.
5. To disable replay, run `unset TCG_A64_CACHE`. Remove the staged copy
   after the workers exit.

You can also record directly on executable tmpfs for reuse across process
restarts. A tmpfs file does not survive a host reboot. No staging is needed
on a filesystem that supports executable file-backed huge pages.

`stats` measures ordinary generation without recording. `generation_ns`
sums monotonic intervals from TB generation entry through unwind encoding,
including page lookup and lock waits. It excludes cache hits and publication.
Intervals on multiple vCPUs can overlap. `mismatch` counts rejected candidate
byte comparisons, not guest exceptions.

## What can be reused

- The key covers the SHA-256 of the running ELF, x86 TCG feature bits, page
  size, CPU types and ISA registers, vector lengths, pointer authentication
  options, structure sizes, and code-generation switches. CPU-state offsets
  stay valid only within the same build. The loader rejects split W/X.
- QEMU maps the file privately, verifies its digest and layout, and makes
  only code pages executable. The file must be a regular file owned by the
  effective user without group or other permissions. A symlink at the final
  path component is not accepted.
- For mappings of at least 2 MiB, Linux must successfully collapse the
  complete 2 MiB ranges into huge pages (`MADV_COLLAPSE`, Linux 6.1 or newer).
  If that fails, QEMU warns and uses ordinary TCG. This avoids a measured
  repeat slowdown on 4 KiB executable file mappings.
- The index uses the RAM offset, CPU flags, `cs_base`, and compile flags.
  While holding the normal page lock, QEMU compares every aligned instruction
  with the words the translator decoded. A miss, a changed word, a CPU list
  change, or exhaustion of 16 probes takes the normal translation path.
- Only single-page, contiguous, PC-relative A64 TBs qualify. Unsupported
  cases include system and exception encodings, embedded non-null TCG pointer
  constants, unrecognized literal pools, and instrumented compile flags.
  The recorder stops adding entries before either the file or the signed
  32-bit displacement range overflows. This is a bounded cache, not a dump
  of an arbitrarily large TCG arena.

## Why code pages stay shared

The recorder captures fixups before QEMU patches live jumps. It strips the
literal pool and stores helper offsets from the ELF base or tokens for
generated epilogues. Each reader binds a nearby private table at its own
addresses, then makes that table read-only. Load and store return addresses
remain relative to their own TB. Unwind rows live outside the instruction
stream and resolve through the normal host-PC lookup.

Each process owns its TB structures and link flags. A saved direct jump
becomes usable only when QEMU links that exit to exactly the predicted
host target. Otherwise the exit follows the current private target slot.
Invalidation resets links through the normal TB lists. The same cached TB
cannot be claimed again until a full flush clears the private state.
Neither linking nor invalidation writes executable pages.

Misha Nasledov's [qemu-vphone#15](https://github.com/YahiaAngelo/qemu-vphone/pull/15)
records a block list and retranslates it in parallel at resume.
[vphone-linux#108](https://github.com/YahiaAngelo/vphone-linux/pull/108)
connects that list to each save.
[reims-vgpu#7](https://github.com/YahiaAngelo/reims-vgpu/pull/7) addresses
a GPU lifetime race exposed by faster resume. That approach still pays for
translation and code memory per process. This prototype tests sharing the
host instructions instead. It does not import those patches or measure
their guest workload.

## Reproduce the generic guest tests

Use GCC, Python 3, Meson, Ninja, the normal QEMU build dependencies,
GNU AArch64 binutils, Clang, and LLD. From the repository root:

```sh
git submodule update --init --depth 1 util/mlib
mkdir build-cache
(
  cd build-cache
  ../configure --target-list=aarch64-softmmu --without-default-devices \
    --with-devices-aarch64=virt-cache-test --disable-werror \
    --disable-qom-cast-debug --disable-debug-info --disable-gtk --disable-sdl \
    --disable-kvm --disable-tools --disable-guest-agent \
    --extra-cflags='-O3 -march=native'
  ninja -j4 qemu-system-aarch64
)
export QEMU="$PWD/build-cache/qemu-system-aarch64" TMPDIR=/dev/shm
tests=tests/tcg/vphone-cache
python3 -B "$tests/check.py"
python3 -B "$tests/edges.py"
sh "$tests/compare.sh"
python3 -B tests/tcg/vphone-mix/run.py guard
python3 -B "$tests/bench.py" --blocks 65536 --passes 64 --runs 9
python3 -B "$tests/bench.py" --blocks 32768 --passes 128 --runs 7
python3 -B "$tests/bench.py" --blocks 32768 --passes 128 --runs 21
python3 -B "$tests/mixed.py" 9
```

For an unpatched control, build `5e207771` in a separate checkout with
the same settings. Copy `configs/devices/aarch64-softmmu/virt-cache-test.mak`
there first. Set `BASELINE` to that binary's absolute path.
Choose one allowed logical CPU and run:

```sh
taskset -c 2 python3 -B "$tests/control.py"
```

The tests check randomized arithmetic, stale bytes and binaries, CPU changes,
corruption, permissions, concurrent vCPUs, self-patching code, 64 exact
fault PCs, full TB flushes, and shared executable pages. The existing ZVA,
indirect-branch, and return-stack suites compare guest results in all modes.
No guest OS, firmware, or graphics device is required.

## Measurements on generic guests

**Fresh processes reached the end of the first 65,536-block sweep 2.07×
faster with replay.** This measures a translation-heavy synthetic workload,
not a phone launch. Repeated execution showed no consistent change on
huge pages. The runs do not establish a universal no-regression guarantee.

The host was an Ubuntu 24.04 VM with Linux 6.1.158+, AMD EPYC, four logical
CPUs on two cores, and 15 GiB RAM. The build used GCC 13.3, Meson 1.8.5,
and the options above. Both sides used the same executable on top of
`5e207771`, including the range-invalidation change. The cache was on
executable tmpfs. Host load averages at the start and end were 0.19 and 1.03.

`bench.py` alternates process order and checks each guest checksum against
Python. The guest executes dependent arithmetic, RAM stores and loads, and
branches on `virt`, `-cpu max`, one vCPU, and 128 MiB guest RAM.
Launch time spans process creation through the second serial marker.
The first sweep excludes startup. Neither includes the one-time recorder.
The table shows medians [minimum, maximum] across nine runs per mode.

| 65,536 blocks | Off | Replay |
| --- | ---: | ---: |
| Launch through first sweep, ms | 256.27 [250.98, 292.23] | 123.53 [100.13, 141.74] |
| First sweep, ms | 237.17 [233.42, 274.11] | 51.78 [41.75, 67.31] |
| Generation intervals, ms | 204.24 [201.15, 228.85] | 0.46 [0.41, 0.55] |
| TBs generated | 65,946 | 13 |
| TBs reused | 0 | 65,933 |
| Next 64 sweeps, ms | 130.23 [64.56, 231.26] | 96.87 [67.73, 214.45] |
| Whole process, ms | 405.62 [319.84, 491.25] | 229.05 [183.02, 346.27] |

All nine launches improved. The off-side generation interval comes from
separate `stats` runs, not the timed off runs. Replay still has to verify
the executable and file, build an index, check bytes, register TBs, and
execute the guest. Recording a fresh 28,624,236-byte file took 696.95 ms
[653.78, 1097.36] for the whole process. One-off runs can cost more.

`bench.py` then held four live processes after one sweep and sampled
`/proc/PID/smaps` nine times per mode, with fresh workers for each group.
Private clean plus dirty memory per process fell from **73.07 MiB
[67.96, 74.37] to 49.96 MiB [48.94, 54.09]** across 36 samples per mode.
Each reader mapped the same 20.03 MiB of resident executable pages, with
20 MiB in huge pages and no private dirty code. This excludes shared
pages from private totals. The cache file, including metadata, still
consumes host memory.

### Steady-state checks

- On 65,536 blocks, replay won only four of nine paired repeat timings.
  The median paired change was +2.57 ms [−81.87, +84.53]. The medians
  of the two columns alone overstate the benefit.
- On 32,768 blocks, 128 repeats initially took 40.66 ms [37.33, 45.13]
  off versus 52.31 ms [39.44, 55.78] on replay in seven pairs. A longer
  21-pair check measured 37.91 ms [37.23, 60.55] versus 38.32 ms
  [36.39, 45.61]. Replay won 10 of 21 repeat timings and all 21 launches.
- `mixed.py` compared nine pairs on two vCPUs, including branches,
  pointer authentication, atomics, ASIDs, and range invalidation. Guest
  phases took 852.03 ms [826.46, 1117.09] versus 841.28 ms [800.68, 920.45].
  Only 53 TBs hit the cache. These times exclude process startup.

`control.py` used one logical CPU, another seed, and every order of the
three binaries or modes twice. Each cell is a median [minimum, maximum]
in milliseconds across 12 runs. The disabled mode tracked the unpatched
build within the observed spread.

| Work | Unpatched | Off | Replay |
| --- | ---: | ---: | ---: |
| 32K launch | 136.66 [132.56, 227.22] | 137.89 [135.20, 169.20] | 65.98 [62.90, 74.34] |
| 32K × 512 repeats | 158.87 [146.92, 253.67] | 157.66 [151.25, 208.21] | 156.36 [148.34, 188.49] |
| 64K launch | 256.84 [249.17, 328.80] | 256.37 [250.42, 287.51] | 95.98 [90.81, 112.71] |
| 64K × 256 repeats | 589.24 [355.37, 773.21] | 582.35 [312.04, 752.79] | 435.38 [194.62, 706.62] |

An earlier version permitted large 4 KiB mappings on ext4. The pinned
32K repeat test slowed from 159.09 ms [148.32, 185.11] to 182.78 ms
[169.65, 214.49] in 12 runs per side. Replay lost 11 pairs.
The current loader rejects those large mappings. `edges.py` exercises
the persistent master, fallback, and shared staged copy on this host.
