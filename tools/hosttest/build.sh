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

# The .rvpkg reader is pure apart from the extract step, which the host test
# compiles out; the packer is exercised by a round trip.
$CC -O1 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -DRVPKG_NO_INSTALL \
    -Ikernel -o build/rvpkg_test \
    tools/hosttest/rvpkg_test.c kernel/rvpkg.c
./build/rvpkg_test

tmp=$(mktemp -d)
mkdir -p "$tmp/root/System/Apps"
printf 'hello' > "$tmp/root/System/Apps/hello.txt"
python3 tools/rvpkg.py create "$tmp/root" -o "$tmp/demo.rvpkg" \
    --name "Host test" --version 1.0 >/dev/null
python3 tools/rvpkg.py verify "$tmp/demo.rvpkg"
python3 tools/rvpkg.py extract "$tmp/demo.rvpkg" -o "$tmp/out" >/dev/null
cmp "$tmp/root/System/Apps/hello.txt" "$tmp/out/System/Apps/hello.txt"

# Installing a package needs a mounted volume.  rvfs.c runs on the host over
# a RAM-backed DiskPart, so the test formats one, puts the package on it and
# checks the installed tree.
mkdir -p "$tmp/install/System/Apps" "$tmp/install/System/Docs/Sub"
printf 'hello' > "$tmp/install/System/Apps/hello.txt"
printf 'sideload note\n' > "$tmp/install/System/Docs/note.txt"
python3 tools/rvpkg.py create "$tmp/install" -o "$tmp/install.rvpkg" \
    --name "Host install" --version 1.0 >/dev/null
$CC -O1 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Ikernel \
    -o build/rvfs_install_test tools/hosttest/rvfs_install_test.c \
    kernel/rvfs.c kernel/rvpkg.c
./build/rvfs_install_test "$tmp/install.rvpkg"

rm -rf "$tmp"
