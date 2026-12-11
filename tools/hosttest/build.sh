#!/bin/sh
# Build and run the host-side crypto checks against the kernel sources.
set -e
cd "$(dirname "$0")/../.."
mkdir -p build
CC=${CC:-cc}
$CC -O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
    -Ikernel -o build/crypto_test \
    tools/crypto_test.c kernel/sha256.c kernel/aes.c kernel/x25519.c
./build/crypto_test

# The JavaScript engine is pure C apart from a few kernel calls, so it runs
# against stubs on the host as well.
$CC -O1 -std=gnu11 -Ikernel -o build/js_test \
    tools/hosttest/js_test.c kernel/js.c
./build/js_test
