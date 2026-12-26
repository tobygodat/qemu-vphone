#!/bin/sh
set -eu
: "${QEMU:?set QEMU to qemu-system-aarch64}"
here=$(cd "$(dirname "$0")" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
failed=0
for name in zva ibc ras; do
    cpu=neoverse-v1
    if [ "$name" = ras ]; then cpu=max; fi
    cp -R "$here/../vphone-$name" "$tmp/$name"
    sh "$tmp/$name/build.sh"
    for mode in off record read; do
        option=
        if [ "$mode" != off ]; then option="$mode:$tmp/$name.cache"; fi
        TCG_A64_CACHE="$option" timeout 120 "$QEMU" -M virt -cpu "$cpu" \
            -accel tcg,tb-size=128 -m 256M -nodefaults -display none \
            -serial stdio -no-reboot -kernel "$tmp/$name/${name}test.elf" \
            > "$tmp/$mode.out" 2> "$tmp/$mode.err"
        grep '^TOTAL ok' "$tmp/$mode.out"
        cmp "$tmp/off.out" "$tmp/$mode.out"
    done
    if ! grep -E 'hits=[1-9][0-9]*' "$tmp/read.err"; then
        failed=$((failed + 1))
    fi
done
echo "$failed"
test "$failed" = 0 || test "${SCORE_CACHE:-0}" = 1
