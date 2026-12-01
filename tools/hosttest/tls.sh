#!/bin/sh
# Run the kernel's TLS client against a live server from the host.
set -e
cd "$(dirname "$0")/../.."
mkdir -p build
CC=${CC:-cc}
$CC -O2 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -DRV_TLS_HOST \
    -Ikernel -o build/tls_test \
    tools/tls_test.c kernel/tls.c kernel/sha256.c kernel/aes.c kernel/x25519.c
exec ./build/tls_test "$@"
