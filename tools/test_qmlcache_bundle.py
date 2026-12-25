"""Layout checks for qmlcache-bundle.py on synthetic units. Needs neither Qt nor qmlcachegen."""

import hashlib
import importlib.util
import pathlib
import struct
import unittest

SCRIPT = pathlib.Path(__file__).with_name("qmlcache-bundle.py")
spec = importlib.util.spec_from_file_location("qmlcache_bundle", SCRIPT)
tool = importlib.util.module_from_spec(spec)
spec.loader.exec_module(tool)

BODY = b"tables and strings" * 8


def make_unit(checksum_offset, version=0x50, body=BODY, flags=0x200):
    size = checksum_offset + 36 + len(body)
    head = tool.UNIT_HEADER.pack(tool.UNIT_MAGIC, version, 0, 0, size)
    head += b"\0" * (checksum_offset - len(head))
    rest = b"\0" * 16 + struct.pack("<I", flags) + body
    stored = tool.STATIC_DATA | tool.PENDING_TYPE_COMPILATION | flags
    return head + hashlib.md5(rest).digest() + b"\0" * 16 + struct.pack("<I", stored) + body


class LayoutTest(unittest.TestCase):
    def refuse(self, pattern, *args):
        with self.assertRaisesRegex(SystemExit, pattern):
            tool.check_unit("a.qml", *args)

    def test_finds_the_layout_of_each_qt(self):
        # 28 before Qt 6.12, 44 since sourceChecksum was added, 60 stands for a later move.
        for offset in (28, 44, 60):
            with self.subTest(offset=offset):
                self.assertEqual(tool.check_unit("a.qml", make_unit(offset), None), (0x50, offset))

    def test_refuses_an_unknown_layout(self):
        unit = bytearray(make_unit(44))
        unit[44] ^= 1
        self.refuse("unknown unit layout", bytes(unit), None)

    def test_refuses_a_unit_that_differs_from_the_first(self):
        self.refuse("checksum", make_unit(28), (0x50, 44))
        self.refuse("version", make_unit(44, version=0x51), (0x50, 44))

    def test_refuses_damaged_units(self):
        unit = make_unit(44)
        self.refuse("truncated", unit[:20], None)
        self.refuse("header", unit[:-1], None)
        self.refuse("checksum", unit[:-1] + b"!", (0x50, 44))

    def test_refuses_build_paths(self):
        root = "C:\\build\\Shell"
        for text in ("c:/build/shell/a.qml", "C:\\build\\Shell\\a.qml"):
            for encoding in ("utf-8", "utf-16-le"):
                with self.subTest(text=text, encoding=encoding):
                    with self.assertRaisesRegex(SystemExit, "build path"):
                        tool.check_private_paths("a.qml", b"x" + text.encode(encoding), (root,))
        tool.check_private_paths("a.qml", BODY, (root,))


if __name__ == "__main__":
    unittest.main()
