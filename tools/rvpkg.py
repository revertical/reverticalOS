#!/usr/bin/env python3
"""Pack and inspect .rvpkg sideloading packages.

A package is the container ReverticalOS installs when the user double-clicks
a .rvpkg in Files or Downloads.  The header, entry table and data layout are
documented in kernel/rvpkg.h; this tool is the reference writer and checker.

    python3 tools/rvpkg.py create System/ -o demo.rvpkg \
        --name "Demo pack" --version 1.0 --author "you"
    python3 tools/rvpkg.py list demo.rvpkg
    python3 tools/rvpkg.py verify demo.rvpkg
    python3 tools/rvpkg.py extract demo.rvpkg -o /tmp/unpacked

`create` takes a directory whose contents mirror the volume: a file at
System/Apps/hello.rvx in the directory installs to /System/Apps/hello.rvx.
"""
from __future__ import annotations

import argparse
import struct
import sys
import zlib
from pathlib import Path

MAGIC = b"RVOSPKG\x00"
FORMAT = 1
HDR = 256
ENTRY = 16
PATH_MAX = 160
NAME_MAX = 63
MAX_FILES = 1024
TABLE_MAX = 192 * 1024

TYPE_FILE = 0
TYPE_DIR = 1


class PkgError(Exception):
    pass


def align4(n: int) -> int:
    return (n + 3) & ~3


def safe_relative(name: str) -> str:
    """Validate a package path and return it with '/' separators."""
    if not name or name.startswith("/") or name.endswith("/"):
        raise PkgError(f"unsafe path: {name!r}")
    raw = name.encode("utf-8")
    if len(raw) > PATH_MAX:
        raise PkgError(f"path too long: {name!r}")
    for part in name.split("/"):
        if part in ("", ".", ".."):
            raise PkgError(f"unsafe path: {name!r}")
        if len(part.encode("utf-8")) > NAME_MAX:
            raise PkgError(f"component too long: {part!r}")
        if "\\" in part or any(ord(c) < 0x20 or ord(c) == 0x7F for c in part):
            raise PkgError(f"bad character in path: {name!r}")
    return name


def collect(root: Path) -> list[tuple[str, int, Path | None]]:
    """Return (relative path, type, disk path) for the package, sorted."""
    root = root.resolve()
    found: list[tuple[str, int, Path | None]] = []

    def walk(directory: Path, prefix: str) -> None:
        for child in sorted(directory.iterdir(), key=lambda p: p.name):
            rel = f"{prefix}{child.name}"
            safe_relative(rel)
            if child.is_symlink():
                raise PkgError(f"symlink not allowed: {child}")
            if child.is_dir():
                found.append((rel, TYPE_DIR, None))
                walk(child, rel + "/")
            elif child.is_file():
                found.append((rel, TYPE_FILE, child))
            else:
                raise PkgError(f"not a regular file: {child}")

    if not root.is_dir():
        raise PkgError(f"not a directory: {root}")
    walk(root, "")
    if not found:
        raise PkgError("the directory is empty")
    if len(found) > MAX_FILES:
        raise PkgError(f"more than {MAX_FILES} entries")
    return found


def pack(entries: list[tuple[str, int, bytes | None]], name: str,
         version: str, author: str) -> bytes:
    """Build a package from (path, type, payload) entries."""
    if not entries:
        raise PkgError("the package is empty")
    if len(entries) > MAX_FILES:
        raise PkgError(f"more than {MAX_FILES} entries")

    name_b = name.encode("utf-8")
    version_b = version.encode("utf-8")
    author_b = author.encode("utf-8")
    for label, raw, limit in (("name", name_b, 63),
                              ("version", version_b, 31),
                              ("author", author_b, 63)):
        if len(raw) > limit:
            raise PkgError(f"{label} is longer than {limit} bytes")

    table = bytearray()
    data = bytearray()
    total = 0
    for rel, kind, payload in entries:
        raw = rel.encode("utf-8")
        safe_relative(rel)
        if kind == TYPE_FILE:
            if payload is None:
                raise PkgError(f"file entry without data: {rel}")
            offset = len(data)
            crc = zlib.crc32(payload) & 0xFFFFFFFF
            data += payload
            total += len(payload)
            size = len(payload)
        elif kind == TYPE_DIR:
            offset = len(data)
            crc = 0
            size = 0
        else:
            raise PkgError(f"unknown entry type {kind}: {rel}")
        table += struct.pack("<HBBI", len(raw), kind, 0, offset)
        table += struct.pack("<II", size, crc)
        table += raw
        table += b"\x00" * (align4(len(raw)) - len(raw))

    if len(table) > TABLE_MAX:
        raise PkgError("entry table is too large")
    data_off = align4(HDR + len(table))
    header = bytearray(HDR)
    header[0:8] = MAGIC
    struct.pack_into("<IIIIIIII", header, 8, FORMAT, 0, len(entries),
                     HDR, len(table), data_off, len(data), total)
    header[40:40 + len(name_b)] = name_b
    header[104:104 + len(version_b)] = version_b
    header[136:136 + len(author_b)] = author_b
    struct.pack_into("<I", header, 200, 0)
    struct.pack_into("<I", header, 200, zlib.crc32(header) & 0xFFFFFFFF)

    out = bytearray(header)
    out += table
    out += b"\x00" * (data_off - len(out))
    out += data
    return bytes(out)


def build(root: Path, name: str, version: str, author: str,
          skip: Path | None = None) -> bytes:
    entries = collect(root)
    if skip is not None:
        skip = skip.resolve()
        entries = [e for e in entries
                   if e[2] is None or e[2].resolve() != skip]
    payloads = []
    for rel, kind, disk in entries:
        if kind == TYPE_FILE:
            assert disk is not None
            payloads.append((rel, kind, disk.read_bytes()))
        else:
            payloads.append((rel, kind, None))
    return pack(payloads, name, version, author)


def parse(raw: bytes) -> tuple[dict, list[dict]]:
    if len(raw) < HDR:
        raise PkgError("file is shorter than the 256-byte header")
    if raw[0:8] != MAGIC:
        raise PkgError("not an RVOS package (bad magic)")

    (fmt, flags, count, table_off, table_len, data_off, data_len,
     total) = struct.unpack_from("<IIIIIIII", raw, 8)
    if fmt != FORMAT:
        raise PkgError(f"unsupported format {fmt}")
    if flags != 0:
        raise PkgError("unknown header flags")
    if not 1 <= count <= MAX_FILES:
        raise PkgError("bad entry count")
    if table_off != HDR or table_len <= 0 or table_len > TABLE_MAX:
        raise PkgError("bad table location")
    if data_off < table_off + table_len or data_off & 3:
        raise PkgError("bad data offset")
    if total != data_len:
        raise PkgError("total_bytes does not match data_len")

    check = bytearray(raw[:HDR])
    stored = struct.unpack_from("<I", check, 200)[0]
    struct.pack_into("<I", check, 200, 0)
    if zlib.crc32(check) & 0xFFFFFFFF != stored:
        raise PkgError("header checksum mismatch")

    def text(off: int, size: int, label: str) -> str:
        field = raw[off:off + size]
        end = field.find(b"\x00")
        if end < 0:
            raise PkgError(f"{label} is not terminated")
        try:
            return field[:end].decode("utf-8")
        except UnicodeDecodeError:
            raise PkgError(f"{label} is not valid UTF-8")

    info = {
        "format": fmt,
        "count": count,
        "table_off": table_off,
        "table_len": table_len,
        "data_off": data_off,
        "data_len": data_len,
        "total_bytes": total,
        "name": text(40, 64, "name"),
        "version": text(104, 32, "version"),
        "author": text(136, 64, "author"),
    }

    if data_off + data_len > len(raw):
        raise PkgError("file data runs past the end of the package")

    table = raw[table_off:table_off + table_len]
    pos = 0
    prev_end = 0
    total_seen = 0
    entries: list[dict] = []
    for _ in range(count):
        if pos + ENTRY > len(table):
            raise PkgError("entry table ends early")
        path_len, kind, _res, offset = struct.unpack_from("<HBBI", table, pos)
        size, crc = struct.unpack_from("<II", table, pos + 8)
        if path_len == 0 or path_len > PATH_MAX:
            raise PkgError("entry path length out of range")
        need = ENTRY + align4(path_len)
        if pos + need > len(table):
            raise PkgError("entry runs past the table")
        try:
            name = table[pos + ENTRY:pos + ENTRY + path_len].decode("utf-8")
        except UnicodeDecodeError:
            raise PkgError("entry path is not valid UTF-8")
        safe_relative(name)
        if kind not in (TYPE_FILE, TYPE_DIR):
            raise PkgError(f"unknown entry type {kind}")
        if kind == TYPE_DIR:
            if size or crc:
                raise PkgError(f"directory entry {name} carries data")
        else:
            if offset < prev_end or size > data_len - offset:
                raise PkgError(f"entry {name} has a bad data range")
            if total_seen > data_len or size > data_len - total_seen:
                raise PkgError("file data does not fit data_len")
            prev_end = offset + size
            total_seen += size
        entries.append({"path": name, "type": kind, "offset": offset,
                        "size": size, "crc": crc})
        pos += need

    if pos != len(table):
        raise PkgError("entry table has trailing bytes")
    if total_seen != data_len:
        raise PkgError("file sizes do not add up to data_len")

    for entry in entries:
        if entry["type"] != TYPE_FILE:
            continue
        start = data_off + entry["offset"]
        blob = raw[start:start + entry["size"]]
        if zlib.crc32(blob) & 0xFFFFFFFF != entry["crc"]:
            raise PkgError(f"checksum mismatch for {entry['path']}")

    return info, entries


def human(n: int) -> str:
    if n < 1024:
        return f"{n} B"
    if n < 1024 * 1024:
        return f"{n / 1024:.1f} KiB"
    return f"{n / (1024 * 1024):.1f} MiB"


def cmd_create(args: argparse.Namespace) -> int:
    root = Path(args.directory)
    out = Path(args.output)
    blob = build(root, args.name or root.resolve().name, args.version,
                 args.author, out if out.exists() else None)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(blob)
    info, entries = parse(blob)
    files = sum(1 for e in entries if e["type"] == TYPE_FILE)
    print(f"{out}: {len(blob)} bytes, {files} files, "
          f"{human(info['total_bytes'])} of data")
    return 0


def cmd_list(args: argparse.Namespace) -> int:
    info, entries = parse(Path(args.package).read_bytes())
    print(f"name:    {info['name']}")
    print(f"version: {info['version']}")
    if info["author"]:
        print(f"author:  {info['author']}")
    print(f"files:   {sum(1 for e in entries if e['type'] == TYPE_FILE)}")
    print(f"dirs:    {sum(1 for e in entries if e['type'] == TYPE_DIR)}")
    print(f"data:    {human(info['total_bytes'])}")
    print()
    for entry in entries:
        if entry["type"] == TYPE_DIR:
            print(f"  d {entry['path']}/")
        else:
            print(f"  f {entry['path']}  {human(entry['size'])}")
    return 0


def cmd_verify(args: argparse.Namespace) -> int:
    info, entries = parse(Path(args.package).read_bytes())
    files = sum(1 for e in entries if e["type"] == TYPE_FILE)
    print(f"ok: {info['name']} {info['version']}, {files} files, "
          f"{human(info['total_bytes'])}")
    return 0


def cmd_extract(args: argparse.Namespace) -> int:
    info, entries = parse(Path(args.package).read_bytes())
    raw = Path(args.package).read_bytes()
    dest = Path(args.output)
    dest.mkdir(parents=True, exist_ok=True)
    root = dest.resolve()
    for entry in entries:
        target = (dest / entry["path"]).resolve()
        if target != root and root not in target.parents:
            raise PkgError(
                f"entry escapes the output directory: {entry['path']}")
        if entry["type"] == TYPE_DIR:
            target.mkdir(parents=True, exist_ok=True)
        else:
            target.parent.mkdir(parents=True, exist_ok=True)
            start = info["data_off"] + entry["offset"]
            target.write_bytes(raw[start:start + entry["size"]])
    print(f"extracted {len(entries)} entries to {dest}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)

    create = sub.add_parser("create", help="pack a directory into a .rvpkg")
    create.add_argument("directory")
    create.add_argument("-o", "--output", required=True)
    create.add_argument("--name", default="")
    create.add_argument("--version", default="1.0")
    create.add_argument("--author", default="")
    create.set_defaults(func=cmd_create)

    for name, func, help_text in (
            ("list", cmd_list, "show the header and entries"),
            ("verify", cmd_verify, "check the header, paths and checksums")):
        p = sub.add_parser(name, help=help_text)
        p.add_argument("package")
        p.set_defaults(func=func)

    extract = sub.add_parser("extract", help="unpack into a directory")
    extract.add_argument("package")
    extract.add_argument("-o", "--output", required=True)
    extract.set_defaults(func=cmd_extract)

    args = parser.parse_args()
    try:
        return args.func(args)
    except (PkgError, OSError) as exc:
        print(f"rvpkg: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
