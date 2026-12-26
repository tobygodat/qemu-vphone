#!/bin/sh
set -eu
here=$(cd "$(dirname "$0")" && pwd)
fence=$here/../vphone-fence
QEMU=${QEMU:-$here/../../../build/qemu-system-aarch64}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
clang --target=aarch64-none-elf -march=armv8.5-a -mstrict-align \
      -ffreestanding -fno-builtin -nostdlib -O2 -Wall -Werror -fuse-ld=lld \
      "-Wl,-T,$fence/link.ld" "$fence/start.S" "$here/inactive.c" -o "$tmp/guest.elf"
for sync in 0 2; do
    for bank in 0 1; do
        VPHONE_TLB_ASID_BANK=$bank QEMU_TLB_UNSYNCED=$sync \
            timeout 60 "$QEMU" -M virt -cpu max -smp 2 -accel tcg,thread=multi \
            -m 128M -nodefaults -display none -serial stdio -no-reboot \
            -kernel "$tmp/guest.elf" >"$tmp/log"
        printf '4096 inactive remaps and 64 code edits OK\n' | cmp - "$tmp/log"
        printf 'bank=%s sync=%s: 4096 inactive remaps and 64 code edits OK\n' "$bank" "$sync"
    done
done
echo 'all four inactive-ASID checks passed'
