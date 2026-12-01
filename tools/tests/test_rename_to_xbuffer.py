"""Synthetic trees for tools/rename/rename_to_xbuffer.py (export mode: no Git)."""
import importlib.util
from pathlib import Path
import tempfile
import unittest

SPEC = importlib.util.spec_from_file_location(
    "rename", Path(__file__).resolve().parents[1] / "rename" / "rename_to_xbuffer.py")
R = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(R)


class RenameTextTests(unittest.TestCase):
    def test_class_rules_run_before_the_library_rules(self):
        self.assertEqual(R.rename_text("XOffsetDatastructure::XBuffer b; TypedXBuffer<T> t;"),
                         "xbuffer::XUntypedBuffer b; XBuffer<T> t;")
        self.assertEqual(R.rename_text("XBufferCore XBufferPool XBuffers"), "XBufferCore XBufferPool XBuffers")

    def test_namespace_contexts(self):
        self.assertEqual(R.rename_text("namespace XOffsetDatastructure {"), "namespace xbuffer {")
        self.assertEqual(R.rename_text("using namespace XOffsetDatastructure;"), "using namespace xbuffer;")
        self.assertEqual(R.rename_text("namespace xo = ::XOffsetDatastructure;"), "namespace xo = ::xbuffer;")
        self.assertEqual(R.rename_text("Library namespace `XOffsetDatastructure`;"), "Library namespace `xbuffer`;")
        self.assertEqual(R.rename_text('"XOffsetDatastructure::" #Tmpl'), '"xbuffer::" #Tmpl')

    def test_package_and_prose(self):
        self.assertEqual(R.rename_text("find_package(XOffsetDatastructure 2.0 CONFIG) XOffset::xoffset"),
                         "find_package(XBuffer 2.0 CONFIG) XBuffer::xbuffer")
        self.assertEqual(R.rename_text("#include \"xoffsetdatastructure.hpp\" // xoffset_arena.hpp"),
                         "#include \"xbuffer.hpp\" // xbuffer_arena.hpp")
        self.assertEqual(R.rename_text("SLG_WITH_XOFFSET XOFFSET-INJECT -DXOFFSET_CHECK_UPLINK=0"),
                         "SLG_WITH_XBUFFER XBUFFER-INJECT -DXBUFFER_CHECK_UPLINK=0")
        self.assertEqual(R.rename_text("#ifndef X_OFFSET_DATA_STRUCTURE_HPP\n#define X_OFFSET_ARENA_HPP"),
                         "#ifndef XBUFFER_HPP\n#define XBUFFER_ARENA_HPP")

    def test_kept_spellings(self):
        kept = ('"xoffset.hello" "xoffset.hello.ack" seed "xoffset-competitor-v1" com.ximicpp.xoffset.testhost '
                "/Volumes/XOffsetCS/x https://github.com/ximicpp/XOffsetDatastructure/releases/download/"
                "v2.0.0-preview.8/xoffsetdatastructure-2.0.0-preview.8.tar.gz --repo ximicpp/XOffsetDatastructure")
        self.assertEqual(R.rename_text(kept), kept)
        self.assertEqual(R.rename_text("(https://github.com/ximicpp/XOffsetDatastructure.git) xoffset"),
                         "(https://github.com/ximicpp/XOffsetDatastructure.git) xbuffer")

    def test_paths(self):
        self.assertEqual(R.rename_path("cmake/XOffsetDatastructureConfig.cmake.in"), "cmake/XBufferConfig.cmake.in")
        self.assertEqual(R.rename_path("xoffsetdatastructure.hpp"), "xbuffer.hpp")
        self.assertEqual(R.rename_path("bench/formal/adapters/xoffset/adapter.hpp"), "bench/formal/adapters/xbuffer/adapter.hpp")
        self.assertEqual(R.rename_path("XOFFSET_VERSION"), "XBUFFER_VERSION")


class RenameTreeTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)

    def write(self, rel, text):
        path = self.root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(text.encode("utf-8") if isinstance(text, str) else text)

    def tree(self):
        self.write("xoffsetdatastructure.hpp", '#include "xoffset_buffer.hpp"\n')
        self.write("xoffset_buffer.hpp", "namespace XOffsetDatastructure { class XBuffer; template <class T> class TypedXBuffer; }\n")
        self.write("CHANGELOG.md", "XOffsetDatastructure 2.0.0-preview.8\n")
        self.write("docs/validation/old.md", "xoffset_trusted\n")
        self.write("bench/formal/adapters/xoffset/adapter.hpp", "struct XOffsetAdapter {};\n")
        self.write("data.bin", b"\0XOFFSET")

    def test_export_rewrites_moves_and_keeps_history(self):
        self.tree()
        self.assertEqual(R.main(["--export", str(self.root), "--quiet"]), 0)
        self.assertFalse((self.root / "xoffsetdatastructure.hpp").exists())
        self.assertEqual((self.root / "xbuffer.hpp").read_text(), '#include "xbuffer_buffer.hpp"\n')
        self.assertEqual((self.root / "xbuffer_buffer.hpp").read_text(),
                         "namespace xbuffer { class XUntypedBuffer; template <class T> class XBuffer; }\n")
        self.assertEqual((self.root / "bench/formal/adapters/xbuffer/adapter.hpp").read_text(), "struct XBufferAdapter {};\n")
        self.assertFalse((self.root / "bench/formal/adapters/xoffset").exists())
        self.assertEqual((self.root / "CHANGELOG.md").read_text(), "XOffsetDatastructure 2.0.0-preview.8\n")
        self.assertEqual((self.root / "docs/validation/old.md").read_text(), "xoffset_trusted\n")
        self.assertEqual((self.root / "data.bin").read_bytes(), b"\0XOFFSET")

    def test_refuses_a_renamed_tree(self):
        self.tree()
        self.assertEqual(R.main(["--export", str(self.root), "--quiet"]), 0)
        self.write("xoffsetdatastructure.hpp", "")
        self.assertEqual(R.main(["--export", str(self.root), "--quiet"]), 2)

    def test_collisions_stop_before_writing(self):
        self.tree()
        self.write("a.hpp", "int XOFFSET_LIMIT; int XBUFFER_LIMIT;\n")
        self.assertEqual(R.main(["--export", str(self.root), "--quiet"]), 1)
        self.assertTrue((self.root / "xoffsetdatastructure.hpp").exists())
        self.assertEqual((self.root / "a.hpp").read_text(), "int XOFFSET_LIMIT; int XBUFFER_LIMIT;\n")

    def test_identifier_merges_stop(self):
        self.tree()
        self.write("a.hpp", "int xoffset_demo; int xoffsetdatastructure_demo;\n")
        self.assertEqual(R.main(["--export", str(self.root), "--quiet"]), 1)

    def test_path_collisions_stop(self):
        self.tree()
        self.write("xbuffer_buffer.hpp", "\n")
        self.assertEqual(R.main(["--export", str(self.root), "--quiet"]), 1)


if __name__ == "__main__":
    unittest.main()
