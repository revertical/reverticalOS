#!/bin/sh
# Run the kernel's TCP client against a userspace peer that acts as the wire.
set -e
cd "$(dirname "$0")/../.."
mkdir -p build
CC=${CC:-cc}
$CC -O1 -std=gnu11 -w -Ikernel -o build/tcpharness \
    tools/hosttest/tcpharness.c kernel/net.c kernel/tls.c kernel/inflate.c \
    kernel/aes.c kernel/x25519.c kernel/sha256.c
exec python3 tools/hosttest/tcpwire.py "$@"
