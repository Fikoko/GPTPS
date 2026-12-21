#!/bin/sh
# Compile the GPTPS C99 core under -ffreestanding -fno-builtin against the stub
# HAL, linking NO -lpthread / -ldl. A clean build + a 0 exit code proves the
# core's only platform dependency is the HAL seam (gptps_hal.h): no threads,
# no dynamic loader, no fork, and (via the demo's static pool) no libc heap.
#
# Usage:  sh freestanding/build.sh [output-binary]
set -eu
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC="${CC:-cc}"
OUT="${1:-./gptps_freestanding_demo}"

# GPTPS_PENDING_CAP=8: a small target's stack-sized event buffer (docs/HAL.md,
# Porting), so the path a port takes when it lowers the cap is the one built here.
# The wait-free intake add-on (addons/gptps_ring.c) is built in as well, on the stub
# HAL's own acquire/release pair (GPTPS_RING_USE_HAL) and with no heap
# (GPTPS_RING_NO_HEAP), so "an interrupt handler can feed the engine" is proven on the
# same no-OS build; GPTPS_DEMO_RING turns the demo's ring part on.
$CC -ffreestanding -fno-builtin -std=c99 -Wall -Wextra -O2 -DGPTPS_PENDING_CAP=8 \
    -DGPTPS_RING_USE_HAL -DGPTPS_RING_NO_HEAP -DGPTPS_DEMO_RING \
    -I "$ROOT/include" -I "$ROOT/src" -I "$ROOT/addons" \
    "$ROOT/src/alloc.c" "$ROOT/src/config.c" "$ROOT/src/config_toml.c" \
    "$ROOT/src/settings.c" "$ROOT/src/engine.c" \
    "$ROOT/freestanding/hal_stub.c" "$ROOT/freestanding/exec_stub.c" \
    "$ROOT/addons/gptps_ring.c" \
    "$ROOT/freestanding/demo_freestanding.c" \
    -o "$OUT"
# NOTE: intentionally no -lpthread, no -ldl.

echo "built $OUT"
