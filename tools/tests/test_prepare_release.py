"""Offline synthetic fixtures; no compiler, native program, Git, or network."""
import copy
import gzip
import importlib.util
import io
import json
import os
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest import mock

SPEC = importlib.util.spec_from_file_location("release", Path(__file__).resolve().parents[1] / "prepare_release.py")
A = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(A)


def version_header(full=A.VERSION):
    """An xbuffer_version.hpp that agrees with the version string full."""
    return "".join("#define " + name + " " + value + "\n"
                   for name, value in A.version_header_macros(full).items()).encode()


class ReleaseArchiveTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.source = self.root / "source"
        self.source.mkdir()
        for name in A.REQUIRED_FILES:
            self.write(name, b"// synthetic fixture\n")
        self.write("XBUFFER_VERSION", (A.VERSION + "\n").encode())
        self.write(A.VERSION_HEADER, version_header())
        self.write("tests/CMakeLists.txt", b"# fixture\n")
        self.write("examples/CMakeLists.txt", b"# fixture\n")
        trees = {}
        self.tree_members = {}
        for tree in A.DEPENDENCY_TREES:
            component = "typelayout" if "typelayout" in tree else tree.split("/")[3]
            relative = "boost/" + component + "/fixture.hpp"
            data = ("// pinned " + component + "\n").encode()
            self.write(tree + "/" + relative, data)
            self.tree_members[tree] = {relative: data}
            trees[tree] = A.sha((relative + " " + A.sha(data) + "\n").encode())
        licenses = {}
        for name in A.DEPENDENCY_LICENSES:
            self.write(name, b"synthetic license\n")
            licenses[name] = A.sha(b"synthetic license\n")
        lock = "set(XBUFFER_DEPENDENCY_TREES\n" + "".join('  "' + name + "|" + digest + '"\n' for name, digest in trees.items()) + ")\n"
        lock += "set(XBUFFER_DEPENDENCY_LICENSES\n" + "".join('  "' + name + "|" + digest + '"\n' for name, digest in licenses.items()) + ")\n"
        lock += "".join("set(XBUFFER_" + name.upper() + "_REVISION " + revision + ")\n" for name, revision in A.EXPECTED_REVISIONS.items())
        self.write("cmake/XBufferDependencyLock.cmake", lock.encode())

    def write(self, name, data):
        path = self.source / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)

    def create(self, name="release"):
        out = self.root / name
        record = A.create(self.source, out)
        return out, Path(record["archive"])

    def payload(self):
        _, payload, lock = A.collect_source(self.source)
        return payload, A.json_bytes(A.source_manifest(payload, lock))

    def archive_from_members(self, rows, filename="hostile.tar.gz"):
        output = io.BytesIO()
        with tarfile.open(fileobj=output, mode="w", format=tarfile.GNU_FORMAT) as bundle:
            for name, data, kind in rows:
                member = tarfile.TarInfo(name)
                member.uid = member.gid = member.mtime = 0
                member.mode = A.normalized_mode(name.split("/", 1)[-1])
                member.type = kind
                member.size = len(data) if kind == tarfile.REGTYPE else 0
                if kind in (tarfile.SYMTYPE, tarfile.LNKTYPE):
                    member.linkname = "../../escape"
                bundle.addfile(member, io.BytesIO(data))
        archive = self.root / filename
        archive.write_bytes(A.canonical_gzip(output.getvalue()))
        return archive

    def make_prefix(self, component, cxx_standard="26"):
        suffix = component if cxx_standard == "26" else (component + "-cpp" + cxx_standard)
        prefix = self.root / ("prefix-" + suffix)
        with_deps = (component == "full" and cxx_standard == "26")
        payload = {name: b"// synthetic fixture\n" for name in A.install_required(component, with_deps=with_deps)}
        payload["share/XBuffer/VERSION"] = (A.VERSION + "\n").encode()
        payload["include/" + A.VERSION_HEADER] = version_header()
        config = {
            "XBuffer_VERSION": '"' + A.VERSION + '"',
            "XBuffer_VERSION_NUMERIC": '"' + A.VERSION_NUMERIC + '"',
            "XBuffer_VERSION_PRERELEASE": '"' + A.VERSION_PRERELEASE + '"',
            "XBuffer_IS_PRERELEASE": "TRUE" if A.VERSION_PRERELEASE else "FALSE",
            "XBuffer_VERSION_COMPATIBILITY": '"' + ("exact-full-version-only" if A.VERSION_PRERELEASE else "same-major-version") + '"',
            "XBuffer_full_FOUND": "ON" if component == "full" else "OFF",
            "XBuffer_storage_FOUND": "TRUE",
            "XBuffer_CXX_STANDARD": '"' + cxx_standard + '"',
        }
        payload["lib/cmake/XBuffer/XBufferConfig.cmake"] = "".join("set(" + key + " " + value + ")\n" for key, value in config.items()).encode()
        payload["lib/cmake/XBuffer/XBufferConfigVersion.cmake"] = ('set(PACKAGE_VERSION "' + A.VERSION + '")\n').encode()
        targets = ["XBuffer::storage"] + (["XBuffer::xbuffer"] if component == "full" else [])
        payload["lib/cmake/XBuffer/XBufferTargets.cmake"] = "".join("add_library(" + target + " INTERFACE IMPORTED)\n" for target in targets).encode()
        if component == "full" and cxx_standard == "26":
            lines = ["Boost " + A.EXPECTED_REVISIONS["boost"], "TypeLayout " + A.EXPECTED_REVISIONS["typelayout"], ""]
            for tree, members in self.tree_members.items():
                records = "".join(name + " " + A.sha(data) + "\n" for name, data in sorted(members.items()))
                lines.append("[" + tree + "] " + A.sha(records.encode()))
                for name, data in sorted(members.items()):
                    lines.append(name + " " + A.sha(data))
                    payload["include/xbuffer-deps/" + name] = data
                lines.append("")
            for name in A.DEPENDENCY_LICENSES:
                data = (self.source / name).read_bytes()
                payload["share/XBuffer/licenses/" + name.removeprefix("external/")] = data
                lines.append(name + " " + A.sha(data))
            payload["share/XBuffer/xbuffer-third-party-manifest.txt"] = ("\n".join(lines) + "\n").encode()
        elif component == "full":
            payload["share/XBuffer/xbuffer-third-party-manifest.txt"] = (
                "None (C++" + cxx_standard + " field-list build uses only the C++ standard library)\n"
            ).encode()
        for name, data in payload.items():
            path = prefix / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        return prefix

    def test_deterministic_working_files_and_normalized_metadata(self):
        self.write("xbuffer.hpp", b"// current uncommitted working bytes\n")
        self.write(".git/HEAD", b"obsolete-unrelated-commit")
        self.write("build/private-binary", b"not distributed")
        self.write("docs/validation/history.tar.gz", b"not distributed")
        first, archive = self.create("first")
        for path in self.source.rglob("*"):
            if path.is_file():
                os.utime(path, (123456789, 123456789))
        second, other = self.create("second")
        self.assertEqual(archive.read_bytes(), other.read_bytes())
        self.assertEqual((first / "SHA256SUMS").read_bytes(), (second / "SHA256SUMS").read_bytes())
        _, payload, manifest_data = A.read_archive(archive)
        self.assertEqual(payload["xbuffer.hpp"], b"// current uncommitted working bytes\n")
        self.assertFalse(any(name.startswith((".git/", "build/", "docs/validation/")) for name in payload
                             if name not in A.REQUIRED_FILES))
        self.assertNotIn("docs/validation/history.tar.gz", payload)
        self.assertEqual(A.parse_json(manifest_data)["version"], A.VERSION)

    def test_real_extract_without_original_source_or_git_and_repackage(self):
        out, archive = self.create()
        moved = self.root / "original-unavailable"
        self.source.rename(moved)
        result = A.extract(archive, self.root / "extracted", out / (A.PACKAGE_NAME + ".manifest.json"), out / "SHA256SUMS")
        extracted = Path(result["source_dir"])
        self.assertTrue((extracted / "external/typelayout/include/boost/typelayout/fixture.hpp").is_file())
        self.assertFalse((extracted / ".git").exists())
        reproduced = A.create(extracted, self.root / "reproduced")
        self.assertEqual(Path(reproduced["archive"]).read_bytes(), archive.read_bytes())

    def test_extract_pins_identity_and_payload_to_one_archive_read(self):
        out_a, archive_a = self.create("release-a")
        readme_a = (self.source / "README.md").read_bytes()
        self.write("README.md", b"different but independently valid source B\n")
        _, archive_b = self.create("release-b")
        loaded_a, loaded_b = A.read_archive(archive_a), A.read_archive(archive_b)
        self.assertNotEqual(A.sha(loaded_a[0]), A.sha(loaded_b[0]))
        # An archive can be replaced between reads. Old extract audited A,
        # reread B, and returned A's hash while extracting B's content.
        with mock.patch.object(A, "read_archive", side_effect=[loaded_a, loaded_b]) as read:
            result = A.extract(archive_a, self.root / "single-read",
                               out_a / (A.PACKAGE_NAME + ".manifest.json"), out_a / "SHA256SUMS")
        self.assertEqual(read.call_count, 1)
        self.assertEqual(result["archive_sha256"], A.sha(loaded_a[0]))
        self.assertEqual((Path(result["source_dir"]) / "README.md").read_bytes(), readme_a)

    def test_overwrite_and_output_inside_source_are_rejected(self):
        out, archive = self.create()
        original = archive.read_bytes()
        with self.assertRaisesRegex(ValueError, "already exists"):
            A.create(self.source, out)
        self.assertEqual(archive.read_bytes(), original)
        with self.assertRaisesRegex(ValueError, "copied source tree"):
            A.create(self.source, self.source / "tests/new-output")
        with self.assertRaisesRegex(ValueError, "already exists"):
            A.extract(archive, self.source)

    def test_version_dependency_license_and_cpp_closure_fail_closed(self):
        for name, data, expected in (
                ("XBUFFER_VERSION", b"0.1.0\n", "VERSION differs"),
                (A.DEPENDENCY_TREES[0] + "/boost/typelayout/fixture.hpp", b"changed", "content mismatch"),
                (A.DEPENDENCY_LICENSES[0], b"changed", "license mismatch"),
                ("tests/missing.cpp", b'#include "absent.hpp"\n', "include missing"),
                ("docs/USER_GUIDE.md", b"See [the guide](MISSING.md).\n", "link target missing")):
            path = self.source / name
            original = path.read_bytes() if path.exists() else None
            self.write(name, data)
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, expected):
                A.create(self.source, self.root / "never-created")
            self.assertFalse((self.root / "never-created").exists())
            if original is None:
                path.unlink()
            else:
                path.write_bytes(original)

    def test_markdown_links_resolve_inside_the_archive(self):
        self.write("docs/USER_GUIDE.md", (
            "[top](#start) [web](https://example.com/a.md) [mail](mailto:a@example.com)\n"
            "[file](PACKAGING.md#section) [titled](../README.md \"README\") [dir](../examples/)\n"
            "```md\n[inside a fence](not-shipped.md)\n```\n").encode())
        _, archive = self.create()
        self.assertTrue(archive.exists())
        for target in ("../../outside.md", "../demo/absent/", "PACKAGING.md/extra"):
            self.write("docs/USER_GUIDE.md", ("[x](" + target + ")\n").encode())
            with self.subTest(target=target), self.assertRaisesRegex(ValueError, "link target missing"):
                A.create(self.source, self.root / "never-created")
            self.assertFalse((self.root / "never-created").exists())

    def test_native_source_archive_contains_executable_runners(self):
        scripts = ("tools/native_targets.sh", "tools/device/adb_run.sh",
                   "tools/msvc-wine/cl", "tools/msvc-wine/link", "tools/msvc-wine/lib",
                   "tools/msvc-wine/msvc_wine.py", "tools/msvc-wine/fetch_msvc.py", "tools/msvc-wine/case_links.py",
                   "tools/test_host/xo_host_run.py", "tools/test_host/sign_ios_app.sh")
        _, archive = self.create()
        with tarfile.open(archive, "r:gz") as bundle:
            for script in scripts:
                with self.subTest(script=script):
                    member = bundle.getmember(A.PACKAGE_NAME + "/" + script)
                    self.assertTrue(member.isfile())
                    self.assertEqual(member.mode, 0o755)

        missing = ("tools/msvc-wine/link", "tools/test_host/host_ios.mm", "bench/slg/bench/slg_bench.cpp")
        for name in missing:
            (self.source / name).unlink()
        self.assertCountEqual(A.check_closure(self.source)["errors"],
                              ["required file missing from the tree: " + name for name in missing])

    def test_check_closure_reports_every_problem_without_dependency_trees(self):
        self.assertEqual(A.check_closure(self.source)["status"], "passed")
        for tree in A.DEPENDENCY_TREES:
            self.assertFalse(any(name.startswith(tree + "/") for name in A.closure_payload(self.source)))
        self.write("tests/broken.cpp", b'#include "absent.hpp"\n')
        self.write("docs/USER_GUIDE.md", b"See [the guide](MISSING.md).\n")
        self.write("CMakeLists.txt", b"add_subdirectory(demo/absent)\n")
        (self.source / "SECURITY.md").unlink()
        result = A.check_closure(self.source)
        self.assertEqual(result["status"], "failed")
        self.assertEqual(result["errors"], [
            "required file missing from the tree: SECURITY.md",
            "CMake subdirectory missing: CMakeLists.txt -> demo/absent",
            "local C++ include missing from source closure: tests/broken.cpp -> absent.hpp",
            "documentation link target missing from source closure: docs/USER_GUIDE.md -> MISSING.md"])
        # With an explicit name list (the tracked files) only those files count.
        names = [name for name in A.closure_payload(self.source) if name != "tests/broken.cpp"]
        names.append("SECURITY.md")
        result = A.check_closure(self.source, names)
        self.assertEqual(result["errors"], [
            "required file missing from the tree: SECURITY.md",
            "CMake subdirectory missing: CMakeLists.txt -> demo/absent",
            "documentation link target missing from source closure: docs/USER_GUIDE.md -> MISSING.md"])

    def test_check_closure_command_reads_names_and_fails_closed(self):
        names = self.root / "names"
        names.write_bytes(b"\0".join(name.encode() for name in A.closure_payload(self.source)))
        with mock.patch("sys.stdout", new_callable=io.StringIO) as out:
            self.assertEqual(A.main(["check-closure", "--source-dir", str(self.source), "--names-from", str(names)]), 0)
        self.assertEqual(json.loads(out.getvalue())["status"], "passed")
        self.write("docs/USER_GUIDE.md", b"[x](absent.md)\n")
        with mock.patch("sys.stdout", new_callable=io.StringIO) as out:
            self.assertEqual(A.main(["check-closure", "--source-dir", str(self.source)]), 1)
        self.assertIn("docs/USER_GUIDE.md -> absent.md", json.loads(out.getvalue())["errors"][0])

    def test_game_server_demo_ships_its_readme_and_not_its_sources(self):
        self.assertIn("docs/GAME_SERVER_ARCHITECTURE.md", A.DOC_FILES)
        self.assertIn("demo/gameserver/README.md", A.DOC_FILES)
        self.assertIn("demo/gameserver", A.UNDISTRIBUTED_SUBDIRECTORIES)
        self.write("CMakeLists.txt", b"if(XBUFFER_BUILD_GAMESERVER_DEMO)\n  add_subdirectory(demo/gameserver)\nendif()\n")
        self.write("docs/GAME_SERVER_ARCHITECTURE.md", b"[demo](../demo/gameserver/README.md)\n")
        self.write("demo/gameserver/README.md", b"[doc](../../docs/GAME_SERVER_ARCHITECTURE.md)\n")
        self.write("demo/gameserver/src/gateway.cpp", b"int main() {}\n")
        _, archive = self.create()
        _, payload, _ = A.read_archive(archive)
        self.assertIn("demo/gameserver/README.md", payload)
        self.assertNotIn("demo/gameserver/src/gateway.cpp", payload)
        self.write("demo/gameserver/README.md", b"[frames](include/gs/protocol.hpp)\n")
        with self.assertRaisesRegex(ValueError, "demo/gameserver/README.md -> include/gs/protocol.hpp"):
            A.create(self.source, self.root / "never-created")

    def test_this_tree_passes_the_closure_checks(self):
        """The checkout (or extracted archive) this test belongs to; no Git, no dependency trees."""
        result = A.check_closure(Path(__file__).resolve().parents[2])
        self.assertEqual(result["errors"], [])

    def test_version_header_must_agree_with_xbuffer_version(self):
        self.assertEqual(A.version_header_macros("2.0.0"), {
            "XBUFFER_VERSION_MAJOR": "2", "XBUFFER_VERSION_MINOR": "0", "XBUFFER_VERSION_PATCH": "0",
            "XBUFFER_VERSION_PRERELEASE": '""', "XBUFFER_VERSION_STRING": '"2.0.0"',
            "XBUFFER_DETAIL_VERSION_PRERELEASE_CODE": "9000000"})
        self.assertEqual(A.version_header_macros("3.1.4-rc.2")["XBUFFER_DETAIL_VERSION_PRERELEASE_CODE"], "4000002")
        self.assertEqual(A.version_header_macros("2.0.0-preview.6")["XBUFFER_VERSION_PRERELEASE"], '"preview.6"')
        self.assertEqual(A.version_header_errors(version_header(), A.VERSION), [])
        stale = version_header("0.9.0")
        self.write(A.VERSION_HEADER, stale)
        with self.assertRaisesRegex(ValueError, "xbuffer_version.hpp disagrees with XBUFFER_VERSION"):
            A.create(self.source, self.root / "never-created")
        self.assertFalse((self.root / "never-created").exists())
        errors = A.check_closure(self.source)["errors"]
        self.assertTrue(errors and all("xbuffer_version.hpp disagrees" in e for e in errors), errors)
        self.write(A.VERSION_HEADER, version_header() + b"#define XBUFFER_VERSION_MAJOR 9\n")
        self.assertIn("found", A.check_closure(self.source)["errors"][0])
        # audit: an archive whose header was replaced (manifest recomputed) is refused too.
        self.write(A.VERSION_HEADER, version_header())
        payload, _ = self.payload()
        payload[A.VERSION_HEADER] = stale
        manifest = {"schema": A.SCHEMA, "version": A.VERSION, "archive_root": A.PACKAGE_NAME,
                    "files": {name: {"bytes": len(data), "sha256": A.sha(data), "mode": A.normalized_mode(name)}
                              for name, data in sorted(payload.items())}}
        bad = self.root / "stale-header.tar.gz"
        bad.write_bytes(A.canonical_gzip(A.canonical_tar(payload, A.json_bytes(manifest))))
        with self.assertRaisesRegex(ValueError, "xbuffer_version.hpp disagrees"):
            A.audit(bad)

    def test_install_prefix_version_header_must_agree(self):
        prefix = self.make_prefix("storage")
        (prefix / "include" / A.VERSION_HEADER).write_bytes(version_header("0.9.0"))
        with self.assertRaisesRegex(ValueError, "installed include/xbuffer_version.hpp disagrees"):
            A.create_install_package(prefix, "storage", self.root / "never-packed")
        (prefix / "include" / A.VERSION_HEADER).unlink()
        with self.assertRaisesRegex(ValueError, "installed package is missing: include/xbuffer_version.hpp"):
            A.create_install_package(prefix, "storage", self.root / "never-packed")

    def test_source_mutation_is_not_published(self):
        first = A.collect_source(self.source)
        changed = copy.deepcopy(first[1])
        changed["README.md"] = b"changed"
        with mock.patch.object(A, "collect_source", side_effect=[first, (first[0], changed, first[2])]):
            with self.assertRaisesRegex(ValueError, "changed while packaging"):
                A.create(self.source, self.root / "not-created")
        self.assertFalse((self.root / "not-created").exists())

    def test_tampered_member_and_manifest_must_be_rejected_before_extract(self):
        payload, manifest_data = self.payload()
        payload["README.md"] = b"tampered"
        bad = self.root / "changed.tar.gz"
        bad.write_bytes(A.canonical_gzip(A.canonical_tar(payload, manifest_data)))
        with self.assertRaisesRegex(ValueError, "differ from manifest"):
            A.extract(bad, self.root / "not-extracted")
        self.assertFalse((self.root / "not-extracted").exists())
        duplicate = manifest_data.replace(b'"version":', b'"version": "ignored", "version":', 1)
        bad.write_bytes(A.canonical_gzip(A.canonical_tar(payload, duplicate)))
        with self.assertRaisesRegex(ValueError, "duplicate JSON"):
            A.audit(bad)

    def test_external_manifest_and_checksum_tampering(self):
        out, archive = self.create()
        manifest = out / (A.PACKAGE_NAME + ".manifest.json")
        manifest.write_bytes(manifest.read_bytes() + b" ")
        with self.assertRaisesRegex(ValueError, "external manifest"):
            A.audit(archive, manifest)
        (out / "SHA256SUMS").write_text("wrong")
        with self.assertRaisesRegex(ValueError, "SHA256SUMS"):
            A.audit(archive, checksums=out / "SHA256SUMS")

    def test_duplicate_path_traversal_links_devices_and_case_aliases(self):
        invalid_names = ["../escape", "/escape", A.PACKAGE_NAME + "/../escape",
                         A.PACKAGE_NAME + "/a\\b", A.PACKAGE_NAME + "/a:b",
                         A.PACKAGE_NAME + "/CON", A.PACKAGE_NAME + "/bad.",
                         A.PACKAGE_NAME + "/a//b"]
        for name in invalid_names:
            with self.subTest(name=name):
                bad = self.archive_from_members([(name, b"x", tarfile.REGTYPE)])
                with self.assertRaises(ValueError):
                    A.extract(bad, self.root / "escape-output")
        for kind in (tarfile.SYMTYPE, tarfile.LNKTYPE, tarfile.DIRTYPE, tarfile.CHRTYPE, tarfile.FIFOTYPE):
            with self.subTest(kind=kind):
                bad = self.archive_from_members([(A.PACKAGE_NAME + "/README.md", b"", kind)])
                with self.assertRaisesRegex(ValueError, "non-regular"):
                    A.audit(bad)
        for pair in (("README.md", "README.md"), ("README.md", "readme.md")):
            bad = self.archive_from_members([(A.PACKAGE_NAME + "/" + name, b"x", tarfile.REGTYPE) for name in pair])
            with self.assertRaisesRegex(ValueError, "duplicate"):
                A.audit(bad)

    def test_noncanonical_order_and_trailing_gzip_data(self):
        payload, manifest = self.payload()
        rows = [(A.PACKAGE_NAME + "/" + name, data, tarfile.REGTYPE)
                for name, data in reversed(sorted({**payload, A.MANIFEST_NAME: manifest}.items()))]
        bad = self.archive_from_members(rows)
        with self.assertRaisesRegex(ValueError, "noncanonical"):
            A.audit(bad)
        _, valid = self.create()
        for extra in (b"trailing", gzip.compress(b"")):
            bad.write_bytes(valid.read_bytes() + extra)
            with self.assertRaisesRegex(ValueError, "trailing gzip"):
                A.audit(bad)

    def test_ancestor_case_alias_and_file_directory_conflicts_are_rejected(self):
        for names, expected in ((["tests/A/one.hpp", "tests/a/two.hpp"], "case-colliding"),
                                (["tests/parent", "tests/parent/child.hpp"], "directory prefix")):
            payload, _ = self.payload()
            payload.update({name: b"fixture\n" for name in names})
            with self.subTest(names=names):
                with self.assertRaisesRegex(ValueError, expected):
                    A.validate_payload(payload)
                # A hostile archive can carry an otherwise self-consistent
                # manifest. Reject its implicit directory aliases before write.
                manifest = A.json_bytes(A.source_manifest(payload, A.dependency_lock(payload)))
                bad = self.root / "directory-alias.tar.gz"
                bad.write_bytes(A.canonical_gzip(A.canonical_tar(payload, manifest)))
                with self.assertRaisesRegex(ValueError, expected):
                    A.extract(bad, self.root / "not-extracted-alias")
                self.assertFalse((self.root / "not-extracted-alias").exists())
        prefix = self.make_prefix("storage")
        installed = A.collect_install_prefix(prefix)
        installed.update({"include/A/one.hpp": b"one", "include/a/two.hpp": b"two"})
        with self.assertRaisesRegex(ValueError, "case-colliding"):
            A.validate_install_payload(installed, "storage")

    def test_source_and_output_symbolic_links_are_rejected(self):
        target = self.root / "outside"
        target.write_text("private")
        link = self.source / "tests/linked.hpp"
        try:
            link.symlink_to(target)
        except OSError as exc:
            self.skipTest("symlink creation unavailable: " + str(exc))
        with self.assertRaisesRegex(ValueError, "symbolic link"):
            A.create(self.source, self.root / "not-created")
        link.unlink()
        parent = self.root / "output-link"
        parent.symlink_to(self.source, target_is_directory=True)
        with self.assertRaisesRegex(ValueError, "symbolic link"):
            A.create(self.source, parent / "child")

    def test_full_and_storage_prefix_packages_extract_and_audit(self):
        for component in ("full", "storage"):
            with self.subTest(component=component):
                prefix = self.make_prefix(component)
                result = A.create_install_package(prefix, component, self.root / ("package-" + component))
                audit = A.audit(Path(result["archive"]))
                self.assertEqual(audit["component"], component)
                extracted = A.extract(Path(result["archive"]), self.root / ("extracted-" + component))
                root = Path(extracted["source_dir"])
                self.assertTrue((root / "lib/cmake/XBuffer/XBufferTargets.cmake").is_file())
                self.assertEqual((root / "share/XBuffer/VERSION").read_text().strip(), A.VERSION)
                self.assertEqual((root / "include/xbuffer.hpp").exists(), component == "full")

    def test_crlf_prefix_metadata_parses_without_changing_bound_bytes(self):
        prefix = self.make_prefix("storage")
        for path in (prefix / "lib/cmake/XBuffer").glob("*.cmake"):
            path.write_bytes(path.read_bytes().replace(b"\n", b"\r\n"))
        result = A.create_install_package(prefix, "storage", self.root / "crlf-package")
        _, payload, _ = A.read_archive(Path(result["archive"]))
        key = "lib/cmake/XBuffer/XBufferConfig.cmake"
        self.assertEqual(payload[key], (prefix / key).read_bytes())
        self.assertIn(b"\r\n", payload[key])
        with (prefix / key).open("ab") as stream:
            stream.write(('set(XBuffer_VERSION "' + A.VERSION + '")\r\n').encode())
        with self.assertRaisesRegex(ValueError, "component/version"):
            A.create_install_package(prefix, "storage", self.root / "duplicate-declaration")

    def test_prefix_wrong_component_missing_metadata_extra_binary_and_changed_header(self):
        full = self.make_prefix("full")
        with self.assertRaisesRegex(ValueError, "component/version"):
            A.create_install_package(full, "storage", self.root / "wrong-component")
        changes = [("share/XBuffer/CHANGELOG.md", None, "missing"),
                   ("bin/unwanted.dll", b"binary", "unexpected"),
                   ("share/XBuffer/VERSION", b"0.1.0", "VERSION differs"),
                   ("include/xbuffer-deps/boost/typelayout/fixture.hpp", b"changed", "bytes differ")]
        for name, data, expected in changes:
            path = full / name
            old = path.read_bytes() if path.exists() else None
            if data is None:
                path.unlink()
            else:
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, expected):
                A.create_install_package(full, "full", self.root / "bad-prefix")
            if old is None:
                path.unlink()
            else:
                path.write_bytes(old)

    def test_prefix_symbolic_link_is_rejected(self):
        prefix = self.make_prefix("storage")
        target = prefix / "share/XBuffer/CHANGELOG.md"
        target.unlink()
        try:
            target.symlink_to(self.source / "CHANGELOG.md")
        except OSError as exc:
            self.skipTest("symlink creation unavailable: " + str(exc))
        with self.assertRaisesRegex(ValueError, "symbolic link"):
            A.create_install_package(prefix, "storage", self.root / "bad-prefix")

    def test_zero_dependency_cpp20_and_cpp23_full_prefix_packages_extract_and_audit(self):
        for std in ("20", "23"):
            with self.subTest(std=std):
                prefix = self.make_prefix("full", cxx_standard=std)
                result = A.create_install_package(prefix, "full", self.root / ("package-full-cpp" + std))
                audit = A.audit(Path(result["archive"]))
                self.assertEqual(audit["component"], "full")
                extracted = A.extract(Path(result["archive"]), self.root / ("extracted-full-cpp" + std))
                root = Path(extracted["source_dir"])
                self.assertTrue((root / "include/xbuffer.hpp").is_file())
                self.assertFalse((root / "include/xbuffer-deps").exists())
                self.assertFalse((root / "share/XBuffer/licenses/boost").exists())
                self.assertFalse((root / "share/XBuffer/licenses/typelayout").exists())

    def test_zero_dependency_full_prefix_rejects_mismatched_standard_stray_deps_and_bad_manifest(self):
        prefix = self.make_prefix("full", cxx_standard="20")
        config_path = prefix / "lib/cmake/XBuffer/XBufferConfig.cmake"
        orig_config = config_path.read_bytes()
        for bad_std in ("23", "26"):
            config_path.write_bytes(orig_config.replace(b'"20"', ('"' + bad_std + '"').encode()))
            with self.subTest(bad_std=bad_std), self.assertRaisesRegex(ValueError, "C\\+\\+ standard differs"):
                A.create_install_package(prefix, "full", self.root / ("bad-std-" + bad_std))
        config_path.write_bytes(orig_config)

        stray_cases = [
            ("include/xbuffer-deps/boost/core/fixture.hpp", b"// stray\n", "unexpected"),
            ("share/XBuffer/licenses/boost/LICENSE_1_0.txt", b"license\n", "unexpected"),
            ("share/XBuffer/xbuffer-third-party-manifest.txt",
             b"None (C++17 field-list build uses only the C++ standard library)\n", "missing"),
            ("include/xbuffer_buffer.hpp", None, "missing"),
        ]
        for rel, data, expected in stray_cases:
            path = prefix / rel
            old = path.read_bytes() if path.exists() else None
            if data is None:
                path.unlink()
            else:
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
            with self.subTest(rel=rel), self.assertRaisesRegex(ValueError, expected):
                A.create_install_package(prefix, "full", self.root / "bad-zero-dep")
            if old is None:
                path.unlink()
            else:
                path.write_bytes(old)


if __name__ == "__main__":
    unittest.main()
