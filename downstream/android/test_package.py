"""Packaging metadata must keep the provider and engine contracts stable."""
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest import mock
import xml.etree.ElementTree as ET

from artifact_files import artifact_files, replace_tree, sha256, write_checksums
from build import LIBRARIES, LOCK, source_lock_digest
from package import SCORED_DECODE_SYMBOLS, defined_function_symbols, verify
from package_engine import (ENGINE_EXPORTS, MAX_ENGINE_BYTES,
                            validate_dynamic_contract, validate_elf_contract)
from package_plugin_apk import DISCOVERY_ACTION, PACKAGE_NAME, package, render_manifest


class SdkPrivateSymbolsTest(unittest.TestCase):
    commit = "a" * 40
    architectures = {"armeabi-v7a": (1, 40), "arm64-v8a": (2, 183),
                     "x86": (1, 3), "x86_64": (2, 62)}

    @classmethod
    def elf(cls, abi, *, omitted=None, undefined=None, local=None, data=None):
        """Minimal relocatable objects containing independently controlled ELF symbols."""
        bits, machine = cls.architectures[abi]
        wide = bits == 2
        header_size, section_size, symbol_size = (64, 64, 24) if wide else (52, 40, 16)
        strings = bytearray(b"\0")
        symbols = bytearray(symbol_size)  # Mandatory null symbol.
        for name in sorted(SCORED_DECODE_SYMBOLS):
            if name == omitted:
                continue
            offset = len(strings)
            strings.extend(name.encode() + b"\0")
            info = (0 if name == local else 1) << 4 | (1 if name == data else 2)
            section = 0 if name == undefined else 3
            symbols.extend(struct.pack("<IBBHQQ", offset, info, 0, section, 0, 1) if wide else
                           struct.pack("<IIIBBH", offset, 0, 1, info, 0, section))
        strings_offset = header_size + 4 * section_size
        symbols_offset = strings_offset + len(strings)
        text_offset = symbols_offset + len(symbols)
        ident = b"\x7fELF" + bytes((bits, 1, 1)) + b"\0" * 9
        header = struct.pack("<16sHHIQQQIHHHHHH" if wide else "<16sHHIIIIIHHHHHH",
                             ident, 1, machine, 1, 0, 0, header_size, 0,
                             header_size, 0, 0, section_size, 4, 0)
        sections = bytearray(section_size)
        for kind, offset, size, link, stride in (
                (3, strings_offset, len(strings), 0, 0),
                (2, symbols_offset, len(symbols), 1, symbol_size),
                (1, text_offset, 1, 0, 0)):
            sections.extend(struct.pack("<IIQQQQIIQQ" if wide else "<IIIIIIIIII",
                                        0, kind, 0, 0, offset, size, link, 0, 1, stride))
        return header + sections + strings + symbols + b"\0"

    @staticmethod
    def archive(obj):
        member = f"{'fixture.o/':<16}{0:<12}{0:<6}{0:<6}{'100644':<8}{len(obj):<10}`\n".encode()
        return b"!<arch>\n" + member + obj + (b"\n" if len(obj) % 2 else b"")

    def make_sdk(self, root):
        lock = json.loads(LOCK.read_text())
        for abi in lock["abis"]:
            manifest = {"abi": abi, "librime_commit": self.commit, "source_tree": "b" * 40,
                        "sources_lock_sha256": source_lock_digest(), "sources": lock["sources"],
                        "link_smoke_test": "passed", "dependency_archives_sha256": {},
                        **{key: lock[key] for key in ("ndk", "cmake", "platform")}}
            for name, library in LIBRARIES.items():
                archive = root / name / abi / "lib" / library
                archive.parent.mkdir(parents=True, exist_ok=True)
                archive.write_bytes(self.archive(self.elf(abi)))
                if name == "librime":
                    manifest["archive_sha256"] = sha256(archive)
                else:
                    manifest["dependency_archives_sha256"][name] = sha256(archive)
            include = root / "librime" / abi / "include"
            include.mkdir(parents=True)
            header = include / "rime_api.h"
            header.write_text("get_input_tabs free_input_tabs select_tab clear_tabs delete_candidate")
            (include / "lince_scored_decode.h").write_text("/* private ABI fixture */")
            manifest["rime_api_sha256"] = sha256(header)
            path = root / "librime" / abi / "share/rime/source-manifest.json"
            path.parent.mkdir(parents=True)
            path.write_text(json.dumps(manifest))
        (root / "opencc/data").mkdir(parents=True)
        (root / "opencc/data/s2t.json").write_text("{}")
        (root / "licenses").mkdir()
        (root / "licenses/librime-LICENSE").write_text("fixture")
        return lock["abis"]

    def test_complete_four_abi_sdk_passes(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            abis = self.make_sdk(root)
            self.assertEqual(abis, [item["abi"] for item in verify(root, self.commit)])

    def test_missing_header_fails_for_each_abi(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for abi in self.make_sdk(root):
                with self.subTest(abi=abi):
                    header = root / "librime" / abi / "include/lince_scored_decode.h"
                    header.unlink()
                    with self.assertRaisesRegex(ValueError, f"Missing private scored-decode header: {abi}"):
                        verify(root, self.commit)
                    header.write_text("/* restored fixture */")

    def test_missing_or_undefined_functions_fail_for_each_abi(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for abi in self.make_sdk(root):
                archive = root / "librime" / abi / "lib/librime.a"
                manifest_path = root / "librime" / abi / "share/rime/source-manifest.json"
                manifest = json.loads(manifest_path.read_text())
                for symbol in sorted(SCORED_DECODE_SYMBOLS):
                    for defect in ("omitted", "undefined", "local", "data"):
                        with self.subTest(abi=abi, symbol=symbol, defect=defect):
                            archive.write_bytes(self.archive(self.elf(abi, **{defect: symbol})))
                            manifest["archive_sha256"] = sha256(archive)
                            manifest_path.write_text(json.dumps(manifest))
                            with self.assertRaisesRegex(ValueError, f"Missing defined.*{abi}: {symbol}"):
                                verify(root, self.commit)
                archive.write_bytes(self.archive(self.elf(abi)))
                manifest["archive_sha256"] = sha256(archive)
                manifest_path.write_text(json.dumps(manifest))

    def test_malformed_symbol_tables_fail_closed(self):
        for abi in self.architectures:
            valid = self.elf(abi)
            for obj in (b"not ELF", valid[:51], valid[:-2]):
                with self.subTest(abi=abi, bytes=len(obj)), self.assertRaises(ValueError):
                    defined_function_symbols(obj)


class PluginManifestTest(unittest.TestCase):
    def test_provider_is_discoverable_without_shipping_executable_dex(self):
        commit = "a" * 40
        manifest = render_manifest({"librime_commit": commit, "librime_version": "1.17.0"}, "test")
        self.assertIn(f'package="{PACKAGE_NAME}"', manifest)
        self.assertIn(f'<action android:name="{DISCOVERY_ACTION}"', manifest)
        self.assertIn('android:hasCode="false"', manifest)
        self.assertIn('android:extractNativeLibs="true"', manifest)
        self.assertIn('org.rime.plugin.RIME_API_ABI" android:value="1"', manifest)
        self.assertIn('org.rime.plugin.SONAME" android:value="librime.so"', manifest)
        self.assertIn('1.17.0-aaaaaaaa', manifest)

    def test_untrusted_xml_fields_are_rejected(self):
        for commit, version, channel in (("short", "1.17.0", "test"),
                                         ("a" * 40, "${bad}", "test"),
                                         ("a" * 40, "1.17.0", "nightly")):
            with self.subTest(commit=commit, version=version, channel=channel), self.assertRaises(ValueError):
                render_manifest({"librime_commit": commit, "librime_version": version}, channel)


class PluginPackagingInputsTest(unittest.TestCase):
    def test_overlapping_output_is_rejected_before_any_input_or_tool_access(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "so"
            source.mkdir()
            engine = source / "engine.so"
            manifest = source / "engine-manifest.json"
            license_file = source / "licenses" / "LICENSE"
            license_file.parent.mkdir()
            engine.write_bytes(b"engine")
            manifest.write_bytes(b"manifest")
            license_file.write_bytes(b"license")
            original = {path.relative_to(root): path.read_bytes()
                        for path in root.rglob("*") if path.is_file()}
            for output in (source, root, source / "nested"):
                with self.subTest(output=output), mock.patch.dict(os.environ, {}, clear=True), \
                        self.assertRaisesRegex(ValueError, "must not overlap"):
                    package(engine, manifest, output, "test")
                self.assertEqual(original, {path.relative_to(root): path.read_bytes()
                                           for path in root.rglob("*") if path.is_file()})
            self.assertFalse((source / "nested").exists())

    def test_engine_in_output_is_rejected_before_packaging(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            output = root / "apk"
            output.mkdir()
            engine = output / "engine.so"
            engine.write_bytes(b"engine")
            with self.assertRaisesRegex(ValueError, "Engine input must be outside"):
                package(engine, root / "so" / "engine-manifest.json", output, "test")
            self.assertEqual(b"engine", engine.read_bytes())

    def test_resources_are_utf8_even_with_a_legacy_default_encoding(self):
        class ResourcesChecked(Exception):
            pass

        original_write_text = Path.write_text

        def legacy_write_text(path, text, encoding=None, **kwargs):
            return original_write_text(path, text, encoding=encoding or "cp936", **kwargs)

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "so"
            source.mkdir()
            engine = source / "engine.so"
            engine.write_bytes(b"engine")
            manifest = source / "engine-manifest.json"
            manifest.write_text(json.dumps({
                "abi": "arm64-v8a", "sha256": sha256(engine), "soname": "librime.so",
                "entry_symbol": "rime_get_api", "librime_commit": "a" * 40,
                "librime_version": "1.17.0",
            }), encoding="utf-8")
            sdk = root / "sdk"
            tools = sdk / "build-tools" / "36.1.0"
            tools.mkdir(parents=True)
            for name in (("aapt2.exe", "zipalign.exe", "apksigner.bat") if os.name == "nt"
                         else ("aapt2", "zipalign", "apksigner")):
                (tools / name).touch()
            android_jar = sdk / "platforms" / "android-36" / "android.jar"
            android_jar.parent.mkdir(parents=True)
            android_jar.touch()

            def check_resources(*args, **kwargs):
                self.assertEqual("compile", args[1])
                resource_dir = Path(args[3])
                resources = ET.fromstring((resource_dir / "values" / "strings.xml").read_bytes())
                self.assertEqual("librime 引擎", resources.find("string").text)
                app_manifest = ET.fromstring((resource_dir.parent / "AndroidManifest.xml").read_bytes())
                self.assertEqual(PACKAGE_NAME, app_manifest.attrib["package"])
                raise ResourcesChecked

            environment = {
                "ANDROID_SDK_ROOT": str(sdk), "BUILD_TOOLS_VERSION": "36.1.0",
                "KEYSTORE_FILE": str(root / "unused.jks"), "KEYSTORE_PASSWORD": "unused",
                "KEY_ALIAS": "unused", "KEY_PASSWORD": "unused",
            }
            with mock.patch.dict(os.environ, environment), \
                    mock.patch.object(Path, "write_text", legacy_write_text), \
                    mock.patch("package_plugin_apk.run", side_effect=check_resources), \
                    self.assertRaises(ResourcesChecked):
                package(engine, manifest, root / "apk", "test")


class EngineElfContractTest(unittest.TestCase):
    headers = """ELF Header:
  Type:                              DYN (Shared object file)
  Machine:                           AArch64
"""
    segments = """Program Headers:
  LOAD 0x000000 0x0 0x0 0x1000 0x1000 R   0x4000
  LOAD 0x004000 0x4000 0x4000 0x2000 0x2000 R E 0x4000
  LOAD 0x008000 0x8000 0x8000 0x1000 0x1800 RW  0x4000
  GNU_STACK 0x000000 0x0 0x0 0x0 0x0 RW 0x0
"""
    dynamic = """Dynamic section:
  0x0000000000000001 (NEEDED) Shared library: [libc.so]
  0x000000000000000e (SONAME) Library soname: [librime.so]
"""

    def test_safe_shared_object_is_accepted(self):
        self.assertEqual([0x4000, 0x4000, 0x4000],
                         validate_elf_contract(self.headers, self.segments, "arm64-v8a", 4096))

    def test_executable_or_unsafe_images_are_rejected(self):
        cases = (
            (self.headers.replace("DYN (Shared object file)", "EXEC (Executable file)"), self.segments, 4096),
            (self.headers, self.segments.replace("0x1800 RW  0x4000", "0x1800 RWE 0x4000"), 4096),
            (self.headers, self.segments.replace("GNU_STACK 0x000000 0x0 0x0 0x0 0x0 RW 0x0",
                                                 "GNU_STACK 0x000000 0x0 0x0 0x0 0x0 RWE 0x0"), 4096),
            (self.headers, self.segments, MAX_ENGINE_BYTES + 1),
        )
        for headers, segments, size in cases:
            with self.subTest(size=size, headers=headers), self.assertRaises(ValueError):
                validate_elf_contract(headers, segments, "arm64-v8a", size)

    def test_dynamic_contract_pins_system_dependencies_and_soname(self):
        self.assertEqual((["libc.so"], "librime.so"),
                         validate_dynamic_contract(self.dynamic))
        for dynamic in (self.dynamic.replace("librime.so", "librime-evo.so"),
                        self.dynamic + "  0x1 (NEEDED) Shared library: [libevil.so]\n",
                        self.dynamic + "  0x1d (RUNPATH) Library runpath: [/tmp]\n"):
            with self.subTest(dynamic=dynamic), self.assertRaises(ValueError):
                validate_dynamic_contract(dynamic)


class EngineExportContractTest(unittest.TestCase):
    def test_version_script_exposes_exactly_the_engine_export_allowlist(self):
        script = Path(__file__).with_name("engine-exports.map").read_text()
        global_symbols = []
        global_lines = script.split("global:", 1)[1].split("local:", 1)[0]
        for line in global_lines.splitlines():
            value = line.strip().rstrip(";")
            if value:
                global_symbols.append(value)
        self.assertEqual(
            list(ENGINE_EXPORTS),
            sorted(global_symbols),
        )
        self.assertEqual(
            ["lince_scored_decode_abi_version", "lince_scored_decode_free",
             "lince_scored_decode_query", "rime_get_api"],
            list(ENGINE_EXPORTS),
        )
        self.assertIn("local:", script)
        self.assertIn("*;", script)


class ArtifactChecksumsTest(unittest.TestCase):
    def test_replace_tree_rejects_overlap_without_removing_either_tree(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "licenses"
            child = source / "nested"
            child.mkdir(parents=True)
            (source / "LICENSE").write_bytes(b"outer license")
            (child / "LICENSE").write_bytes(b"inner license")
            original = {path.relative_to(root): path.read_bytes()
                        for path in root.rglob("*") if path.is_file()}
            for first, second in ((source, source), (source, child), (child, source)):
                with self.subTest(source=first, destination=second), \
                        self.assertRaisesRegex(ValueError, "must not overlap"):
                    replace_tree(first, second)
                self.assertEqual(original, {path.relative_to(root): path.read_bytes()
                                           for path in root.rglob("*") if path.is_file()})

    def test_checksum_manifest_is_relative_and_self_contained(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            engine = root / "engine.so"
            source_licenses = root / "source-licenses"
            source_license = source_licenses / "dependency/LICENSE"
            source_license.parent.mkdir(parents=True)
            source_license.write_bytes(b"license")
            licenses = replace_tree(source_licenses, root / "licenses")
            license_file = licenses / "dependency/LICENSE"
            engine.write_bytes(b"engine")
            sums = write_checksums(root, artifact_files(engine, licenses))
            self.assertEqual(
                f"{sha256(engine)}  engine.so\n"
                f"{sha256(license_file)}  licenses/dependency/LICENSE\n",
                sums.read_text(),
            )
            self.assertNotIn(b"\r", sums.read_bytes())
            for line in sums.read_text().splitlines():
                digest, name = line.split("  ", 1)
                self.assertEqual(digest, sha256(root / name))


if __name__ == "__main__":
    unittest.main()
