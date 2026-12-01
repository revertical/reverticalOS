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
