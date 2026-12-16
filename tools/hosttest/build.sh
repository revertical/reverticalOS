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
$CC -O1 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Ikernel -Ilibs/gfx \
    -o build/js_test tools/hosttest/js_test.c kernel/js.c kernel/html.c -lm
./build/js_test

# The HTML + CSS engine runs the same way: display and resources are stubbed.
$CC -O1 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Ikernel -Ilibs/gfx \
    -o build/html_test tools/hosttest/html_test.c kernel/html.c
./build/html_test

# The AI module runs on the host too: the display list is stubbed and the
# HTTPS call is replaced by a canned Groq reply, which covers the request
# JSON, the reply decoder and the 200-character limit.
$CC -O1 -std=gnu11 -Wall -Wextra -Wno-unused-parameter \
    -o build/ai_test tools/hosttest/ai_test.c
./build/ai_test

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

# A library is linked from several objects (c.lib has one per header).  A
# call from one object to another must bind inside the library: if rvlink
# leaves it as an import, the loader looks for that symbol in another
# library instead of this one.
cat > "$tmp/a.c" <<'EOF'
int callee(int v) { return v + 1; }
EOF
cat > "$tmp/b.c" <<'EOF'
int callee(int v);
int caller(int v) { return callee(v); }
EOF
$CC -O1 -std=gnu11 -ffreestanding -fno-builtin -c "$tmp/a.c" -o "$tmp/a.o"
$CC -O1 -std=gnu11 -ffreestanding -fno-builtin -c "$tmp/b.c" -o "$tmp/b.o"
python3 tools/rvlink.py lib --name multi --allow-imports --export-all \
    --object "$tmp/a.o" --object "$tmp/b.o" \
    --output "$tmp/multi.lib" >/dev/null
if python3 tools/rvlink.py inspect "$tmp/multi.lib" | grep -q "import 'callee'"; then
    echo "multi-object library left a self-import" >&2
    exit 1
fi

rm -rf "$tmp"
