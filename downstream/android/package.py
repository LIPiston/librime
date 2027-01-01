#!/usr/bin/env python3
"""Assemble and verify a versioned SDK containing only Direct Rime inputs."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import struct
import tempfile
import zipfile

from build import LIBRARIES, LOCK, sha256, source_lock_digest


SCORED_DECODE_SYMBOLS = frozenset({
    "lince_scored_decode_abi_version",
    "lince_scored_decode_query",
    "lince_scored_decode_free",
})


def defined_function_symbols(obj):
    """Read ELF32/ELF64 static symbols without needing an NDK in the package job."""
    if len(obj) < 52 or obj[:4] != b"\x7fELF" or obj[4] not in (1, 2) or obj[5] != 1:
        raise ValueError("Invalid little-endian ELF object")
    elf64 = obj[4] == 2
    header_size, section_size, symbol_size = (64, 64, 24) if elf64 else (52, 40, 16)
    if len(obj) < header_size:
        raise ValueError("Truncated ELF header")
    section_offset = struct.unpack_from("<Q" if elf64 else "<I", obj, 40 if elf64 else 32)[0]
    entry_size, count = struct.unpack_from("<HH", obj, 58 if elf64 else 46)
    if entry_size != section_size or not count or section_offset < header_size:
        raise ValueError("Invalid ELF section table")

    def region(offset, size):
        if offset > len(obj) or size > len(obj) - offset:
            raise ValueError("Truncated ELF section")
        return obj[offset:offset + size]

    region(section_offset, count * entry_size)
    sections = []
    for index in range(count):
        start = section_offset + index * entry_size
        kind = struct.unpack_from("<I", obj, start + 4)[0]
        offset, size, link, _, _, stride = struct.unpack_from(
            "<QQIIQQ" if elf64 else "<IIIIII", obj, start + (24 if elf64 else 16))
        sections.append((kind, offset, size, link, stride))
    defined = set()
    for kind, offset, size, link, stride in sections:
        if kind != 2:  # SHT_SYMTAB; dynamic symbols do not establish archive definitions.
            continue
        if stride != symbol_size or size % stride or link >= count or sections[link][0] != 3:
            raise ValueError("Invalid ELF symbol table")
        strings = region(sections[link][1], sections[link][2])
        symbols = region(offset, size)
        for start in range(0, size, stride):
            name = struct.unpack_from("<I", symbols, start)[0]
            info = symbols[start + (4 if elf64 else 12)]
            section = struct.unpack_from("<H", symbols, start + (6 if elf64 else 14))[0]
            if not section or info >> 4 not in (1, 2) or info & 0x0f != 2:
                continue  # Undefined, local and non-function symbols cannot satisfy this ABI.
            end = strings.find(b"\0", name)
            if name >= len(strings) or end < 0:
                raise ValueError("Invalid ELF symbol name")
            defined.add(strings[name:end])
    return defined


def verify_scored_decode(include, objects, abi):
    if not (include / "lince_scored_decode.h").is_file():
        raise ValueError(f"Missing private scored-decode header: {abi}")
    defined = set().union(*(defined_function_symbols(obj) for obj in objects))
    missing = SCORED_DECODE_SYMBOLS - {name.decode("ascii") for name in defined if name.isascii()}
    if missing:
        raise ValueError(f"Missing defined private scored-decode symbols: {abi}: {', '.join(sorted(missing))}")


def archive_objects(path):
    data = path.read_bytes()
    if not data.startswith(b"!<arch>\n"):
        raise ValueError(f"Invalid archive: {path}")
    offset = 8
    while offset < len(data):
        header = data[offset:offset + 60]
        if len(header) != 60 or header[58:60] != b"`\n":
            raise ValueError(f"Invalid ar member: {path}")
        size = int(header[48:58])
        member = data[offset + 60:offset + 60 + size]
        if len(member) != size:
            raise ValueError(f"Truncated ar member: {path}")
        if member.startswith(b"\x7fELF"):
            yield member
        offset += 60 + size + size % 2


def verify(root, commit, development=False, abis=None):
    lock = json.loads(LOCK.read_text())
    selected = abis if development and abis else lock["abis"]
    if not selected or len(selected) != len(set(selected)) or not set(selected) <= set(lock["abis"]):
        raise ValueError("Invalid SDK ABI selection")
    if abis and not development:
        raise ValueError("Release SDK verification always requires all four ABIs")
    architectures = {"armeabi-v7a": (1, 40), "arm64-v8a": (2, 183), "x86": (1, 3), "x86_64": (2, 62)}
    manifests = []
    for abi in selected:
        manifest = json.loads((root / "librime" / abi / "share/rime/source-manifest.json").read_text())
        if bool(manifest.get("development")) != development:
            raise ValueError("Development SDK inputs must not be packaged as a release")
        if manifest["librime_commit"] != commit or manifest["abi"] != abi:
            raise ValueError(f"Wrong SDK source/ABI: {abi}")
        if manifest["sources_lock_sha256"] != source_lock_digest() or manifest["sources"] != lock["sources"]:
            raise ValueError(f"Wrong dependency sources: {abi}")
        for key in ("ndk", "cmake", "platform"):
            if manifest[key] != lock[key]:
                raise ValueError(f"Wrong toolchain: {abi}/{key}")
        if manifest["link_smoke_test"] != "passed":
            raise ValueError(f"Missing final link verification: {abi}")
        for name, library in LIBRARIES.items():
            path = root / name / abi / "lib" / library
            digest = manifest["archive_sha256"] if name == "librime" else manifest["dependency_archives_sha256"][name]
            if sha256(path) != digest:
                raise ValueError(f"Archive checksum mismatch: {path}")
            objects = list(archive_objects(path))
            if not objects or any((obj[4], struct.unpack_from("<H", obj, 18)[0]) != architectures[abi] for obj in objects):
                raise ValueError(f"Wrong object architecture: {path}")
            if name == "librime":
                verify_scored_decode(root / name / abi / "include", objects, abi)
        header = root / "librime" / abi / "include/rime_api.h"
        if sha256(header) != manifest["rime_api_sha256"]:
            raise ValueError(f"API checksum mismatch: {abi}")
        if any(api not in header.read_text() for api in ("get_input_tabs", "free_input_tabs", "select_tab", "clear_tabs", "delete_candidate")):
            raise ValueError(f"Missing custom public API: {abi}")
        manifests.append(manifest)
    if len({m["rime_api_sha256"] for m in manifests}) != 1:
        raise ValueError("Inconsistent public API across ABIs")
    if len({m["source_tree"] for m in manifests}) != 1:
        raise ValueError("Inconsistent source trees across ABIs")
    for path in (root / "opencc/data").glob("*.json"):
        config = json.loads(path.read_text())
        def dictionaries(value):
            if isinstance(value, dict):
                if "file" in value:
                    yield value["file"]
                for child in value.values():
                    yield from dictionaries(child)
            elif isinstance(value, list):
                for child in value:
                    yield from dictionaries(child)
        for name in dictionaries(config):
            if not (path.parent / name).is_file():
                raise ValueError(f"Missing OpenCC dictionary: {name}")
    if not (root / "opencc/data/s2t.json").is_file() or not (root / "licenses/librime-LICENSE").is_file():
        raise ValueError("Missing shared data/licenses")
    return manifests


def development_sdk(root, output, commit, abis):
    root, output = root.resolve(), output.resolve()
    if root == output or root.is_relative_to(output) or output.is_relative_to(root):
        raise ValueError("Development SDK must be separate from build products")
    manifests = verify(root, commit, development=True, abis=abis)
    if output.exists() and any(output.iterdir()):
        existing = output / "sdk-manifest.json"
        if not existing.is_file() or not json.loads(existing.read_text()).get("development"):
            raise ValueError("Refusing to replace an unmanaged SDK directory")
    paths = set()
    for abi in abis:
        for name, library in LIBRARIES.items():
            paths.add(root / name / abi / "lib" / library)
            paths.update(path for path in (root / name / abi / "include").rglob("*") if path.is_file())
        paths.add(root / "librime" / abi / "share/rime/source-manifest.json")
    paths.update(path for folder in ("opencc/data", "licenses") for path in (root / folder).rglob("*") if path.is_file())
    names = {path.relative_to(root).as_posix(): path for path in paths}
    record = {"schema_version": 1, "librime_commit": commit,
              "upstream_commit": manifests[0]["upstream_commit"], "abis": abis,
              "sources_lock_sha256": source_lock_digest(), "source_tree": manifests[0]["source_tree"],
              "development": True, "files": {name: sha256(path) for name, path in sorted(names.items())}}
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as temporary:
        staging, previous = Path(temporary) / "sdk", Path(temporary) / "previous"
        staging.mkdir()
        for name, path in names.items():
            target = staging / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(path, target)
        (staging / "sdk-manifest.json").write_text(json.dumps(record, indent=2) + "\n")
        if output.exists():
            output.rename(previous)
        try:
            staging.rename(output)
        except Exception:
            if previous.exists():
                previous.rename(output)
            raise
    print(json.dumps({"development_sdk": str(output), "source_tree": record["source_tree"], "abis": abis, "files": len(names)}))


def package(root, output, commit):
    manifests = verify(root, commit)
    # CMake package files and host tools contain build-machine paths and are
    # unnecessary for the consumer. Ship explicit libraries, public headers,
    # generated dictionaries, licenses and provenance only.
    paths = set()
    for abi in json.loads(LOCK.read_text())["abis"]:
        for name, library in LIBRARIES.items():
            paths.add(root / name / abi / "lib" / library)
            paths.update(p for p in (root / name / abi / "include").rglob("*") if p.is_file())
        paths.add(root / "librime" / abi / "share/rime/source-manifest.json")
    paths.update(p for folder in ("opencc/data", "licenses") for p in (root / folder).rglob("*") if p.is_file())
    names = {p.relative_to(root).as_posix(): p for p in paths}
    record = {
        "schema_version": 1, "librime_commit": commit,
        "upstream_commit": manifests[0]["upstream_commit"],
        "abis": json.loads(LOCK.read_text())["abis"],
        "sources_lock_sha256": source_lock_digest(),
        "files": {name: sha256(path) for name, path in sorted(names.items())},
    }
    output.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(output, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
        for name, path in sorted(names.items()):
            info = zipfile.ZipInfo(name, (2026, 1, 1, 0, 0, 0))
            info.compress_type = zipfile.ZIP_DEFLATED
            info.external_attr = 0o100644 << 16
            archive.writestr(info, path.read_bytes())
        archive.writestr("sdk-manifest.json", json.dumps(record, indent=2) + "\n")
    output.with_name("SHA256SUMS").write_text(f"{sha256(output)}  {output.name}\n")
    output.with_name("sdk-manifest.json").write_text(json.dumps(record, indent=2) + "\n")
    print(json.dumps({"asset": output.name, "sha256": sha256(output), "files": len(names), "bytes": output.stat().st_size}))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("product", type=Path)
    parser.add_argument("--commit", required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--development-output", type=Path, help="Create a verified local SDK directory; never a release archive")
    parser.add_argument("--abis", nargs="+", help="ABIs for a development SDK")
    args = parser.parse_args()
    if args.development_output:
        if args.output or not args.abis:
            parser.error("--development-output requires --abis and cannot be combined with --output")
        development_sdk(args.product, args.development_output, args.commit, args.abis)
    elif args.abis:
        parser.error("--abis is only valid with --development-output")
    elif args.output:
        package(args.product, args.output, args.commit)
    else:
        verify(args.product, args.commit)
        print("Four ABI archives, API, toolchain, dependencies and shared data verified")
