"""Unit checks for the paced distribution. Build profiles also run the extracted executable."""
import hashlib
import json
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
from unittest import mock


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import package_paced as bundle
sys.path.pop(0)


class PacedPackage(unittest.TestCase):
    base = {"version": bundle.xmake_version(), "crypto": "none", "features": ["http1"]}

    def test_reproducible_archive_contains_only_staged_files(self):
        with tempfile.TemporaryDirectory() as work:
            path = Path(work)
            binary = path / "built"
            binary.write_bytes(b"test executable")
            (path / "unrelated").write_bytes(b"omit")
            with mock.patch.object(bundle, "inspect", return_value=self.base), \
                    mock.patch.object(bundle, "dependencies", return_value={"os": "linux", "arch": "arm64"}):
                archive = bundle.package(binary, path)
                first = archive.read_bytes()
                self.assertEqual(bundle.package(binary, path).read_bytes(), first)
                checksum = archive.with_name(archive.name + ".sha256").read_text()
                self.assertEqual(checksum, f"{hashlib.sha256(first).hexdigest()}  {archive.name}\n")
            folder = archive.name[:-len(".tar.gz")]
            with tarfile.open(archive, "r:gz") as package:
                manifest = json.load(package.extractfile(folder + "/manifest.json"))
                self.assertEqual(manifest["build"], self.base)
                self.assertIn("public/index.html", manifest["sha256"])
                self.assertIn("licenses/tomlplusplus.txt", manifest["sha256"])
                self.assertNotIn("licenses/openssl.txt", manifest["sha256"])
                self.assertNotIn("unrelated", manifest["sha256"])
                self.assertEqual(len(package.getmembers()), len(manifest["sha256"]) + 1)
                for name, digest in manifest["sha256"].items():
                    item = package.getmember(folder + "/" + name)
                    self.assertTrue(item.isfile())
                    self.assertEqual(item.mode, 0o755 if name == "paced" else 0o644)
                    self.assertEqual(hashlib.sha256(package.extractfile(item).read()).hexdigest(), digest)

    def test_reject_inconsistent_binaries(self):
        for case in [{"version": "0.0.0"}, {"features": ["http1", "http3"]}, {"features": ["http2"]},
                     {"crypto": "aws-lc"}, {"features": ["http1", "tls"]}, {"features": ["http1", "http1"]}]:
            with self.subTest(case=case), mock.patch.object(bundle, "output", return_value=json.dumps(self.base | case)):
                with self.assertRaises(ValueError):
                    bundle.inspect(Path("paced"))

    def test_macos_uses_the_executable_slice_and_deployment_target(self):
        dylib = "paced:\n    /usr/lib/libSystem.B.dylib (compatibility version 1.0.0)\n"
        with mock.patch.object(bundle.platform, "system", return_value="Darwin"), \
                mock.patch.object(bundle, "output", side_effect=["x86_64\n", dylib, "   minos 15.0\n"]):
            self.assertEqual(bundle.dependencies(Path("paced")), {
                "os": "macos", "arch": "x86_64", "libraries": ["/usr/lib/libSystem.B.dylib"], "min_macos": "15.0"})
        for output in [["x86_64 arm64"], ["arm64", dylib, ""], ["arm64", dylib.replace("/usr/lib", "/build")]]:
            with mock.patch.object(bundle.platform, "system", return_value="Darwin"), \
                    mock.patch.object(bundle, "output", side_effect=output), self.assertRaises(ValueError):
                bundle.dependencies(Path("paced"))

    def test_embedded_build_paths_prevent_distribution(self):
        for entry in ("(RPATH) Library rpath: [/build]", "(RUNPATH) Library runpath: [/build]",
                      "(NEEDED) Shared library: [/build/libdep.so]"):
            with mock.patch.object(bundle.platform, "system", return_value="Linux"), \
                    mock.patch.object(bundle, "output", return_value="Machine: AArch64\n " + entry), \
                    self.assertRaises(ValueError):
                bundle.dependencies(Path("paced"))

    def test_elf_metadata_includes_exact_library_requirements(self):
        readelf = """
  Machine:                           Advanced Micro Devices X86-64
 0x0000000000000001 (NEEDED)             Shared library: [libstdc++.so.6]
 0x0000000000000001 (NEEDED)             Shared library: [libc.so.6]
  0x0700:   Name: GLIBC_2.9  Flags: none  Version: 3
  0x0701:   Name: GLIBC_2.32  Flags: none  Version: 7
  0x0800:   Name: GLIBCXX_3.4.30  Flags: none  Version: 5
"""
        with mock.patch.object(bundle.platform, "system", return_value="Linux"), \
                mock.patch.object(bundle, "output", return_value=readelf):
            result = bundle.dependencies(Path("paced"))
        self.assertEqual(result["arch"], "x86_64")
        self.assertEqual(result["libraries"], ["libc.so.6", "libstdc++.so.6"])
        self.assertEqual(result["required_symbol_versions"], {"GLIBC": "2.32", "GLIBCXX": "3.4.30"})

    def test_provider_specific_notices(self):
        notices = bundle.notice_files({"crypto": "aws-lc", "features": ["http1", "tls", "mldsa_botan"]}, [])
        for name in ("aws-lc", "aws-lc-notice", "blake2", "blake3", "bearssl", "botan", "tomlplusplus"):
            self.assertTrue(notices[f"licenses/{name}.txt"])
        with self.assertRaises(ValueError):
            bundle.notice_files(self.base, [bundle.APP / "licenses/tomlplusplus.txt"])

    def test_liburing_notice_follows_the_backend_independently_of_tls(self):
        path = "licenses/liburing.txt"
        self.assertNotIn(path, bundle.notice_files(self.base, []))
        for crypto, features in (("none", ["http1"]), ("openssl", ["http1", "tls"])):
            info = {"crypto": crypto, "features": [*features, "io_uring"]}
            self.assertEqual(bundle.notice_files(info, [])[path], (bundle.APP / path).read_bytes())
            with self.assertRaises(ValueError):
                bundle.notice_files(info, [bundle.APP / path])
