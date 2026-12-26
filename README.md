# qemu-vphone

QEMU with the machine model and changes that
[vphone-linux](https://github.com/YahiaAngelo/vphone-linux) needs to run vphone-cli's virtual
iPhone (an iOS guest on Apple's PCC `vresearch101` virtual platform) on a Linux x86_64 host.

This is a fork of [ChefKissInc/QEMUAppleSilicon](https://github.com/ChefKissInc/QEMUAppleSilicon),
itself derived from [QEMU](https://www.qemu.org). It is not affiliated with, or endorsed by, either
project, and, as the upstream branding notice requires, it does not use that project's name or
artwork.

## What it adds

On the `vphone` branch:

- `-M vresearch101`: Apple's virtual research platform (the board Virtualization.framework
  presents to an iOS guest), with its SEP coprocessor, GIC, AVP devices, NVRAM and firmware store.
- `-cpu apple-gxf`: an AArch64 CPU with Apple's GXF (guarded execution) extension.
- `usb-touchscreen` (a Virtualization.framework-compatible HID touchscreen), xHCI and hub fixes,
  and vhost-vsock queue sizing for iOS's virtio drivers.
- The `apple-gfx-mmio` paravirtual GPU device, backed by
  [reims-vgpu](https://github.com/steelbrain/reims-vgpu), which links into QEMU as a static library.
- TCG performance work for iOS guests (16 KiB target pages, jump cache and lookup changes, TLB
  tuning), each switchable by an environment variable documented in vphone-linux's
  `docs/PERFORMANCE.md`.

Build and usage instructions are in vphone-linux; this repository is consumed there as a submodule.

The experimental [shared TCG host code cache](accel/tcg/host-cache.md)
is off by default. The linked guide covers trusted local files, Linux host
requirements, and measurements with freestanding AArch64 guests.

On a Linux destination, set `VPHONE_MEMFD_SPARSE_RESTORE=1` to avoid
populating holes when a normal precopy stream restores zero pages into
shared `memory-backend-memfd` RAM. The default is off. QEMU checks the
current contents with `pread` instead of faulting in the shared mapping.
Nonzero pages and short or failed reads use the usual mapped check and
clear. This preserves existing pages and helper mappings. It does not
change the stream or make writable RAM shared between workers.

Use a separate memfd per worker and keep writers quiescent during restore.
The option excludes private mappings, hugetlb, guest-memfd, COLO, postcopy,
multifd, RDMA and mapped RAM migration. Already allocated pages stay
allocated. Reading holes through a mapping later can still allocate them.
The extra syscall per zero record may cost time on populated destinations.
To test on Linux, run
`python3 tests/migration/memfd-restore.py /path/to/qemu-system-aarch64`.

For a panel with a known physical density, set `apple-gfx-mmio`'s optional
`pixels-per-inch` property with an explicit `display-modes` list. The first mode
defines the native panel size, for example
`-global apple-gfx-mmio.pixels-per-inch=326` with `gfx-modes=1488x2266@60`.
This applies in headless and window mode. Guest mode changes keep that panel
size. Zero or an omitted property keeps the existing sizing behavior, including
the 400 × 300 mm default for explicit modes. Conversion uses reims-vgpu's
existing 25.46 divisor for guest compatibility, rather than the physical
25.4 mm per inch.
The window-only `resolution=...@ppi` option keeps its existing behavior.

## License

QEMU as a whole is licensed under the GNU General Public License, version 2. The upstream project
this fork is based on is licensed under the GNU General Public License, version 3, with its own code
under the GNU Affero General Public License, version 3. Parts of QEMU licensed under "version 2 or
later" keep their original license and copyright holders. Individual files carry their own license
headers. See `LICENSE` for the full notices.

## Disclaimer

This software is provided "as is", without warranty of any kind. It is intended for lawful
research and development only: you are responsible for complying with all applicable laws,
licenses and agreements, including Apple's software license agreements. This project does not
include, and you must not use it to distribute, Apple firmware or software.

QEMU is a trademark of Fabrice Bellard. iOS and Apple are trademarks of Apple Inc. Neither is
affiliated with this project.
