#!/usr/bin/env python3
#
# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; version 2 of the License.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program; if not, write to the Free Software
# Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1335 USA

"""
Tests for convert_old_explain_json.py.

Run with:
  python3 scripts/convert_old_explain_json_test.py

Each convert_old_explain_json_testdata/NAME.old.result is an excerpt of a
mysql-test .result file as it was before commit 73df7a30094 (MDEV-27036),
and NAME.new.result is the same excerpt after that commit, or, for
excerpts of main.explain_json, after c88e37ff857 (MDEV-27204).  Both
commits are in 10.8.1.  The excerpts are copied unchanged from the
repository history, so the expected output is real server output.
"""

import json
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.dont_write_bytecode = True      # keep the source tree clean

import convert_old_explain_json as conv  # noqa: E402

TESTDATA = os.path.join(HERE, "convert_old_explain_json_testdata")
SCRIPT = os.path.join(HERE, "convert_old_explain_json.py")


def read(path):
    with open(path, encoding="utf-8", newline="") as f:
        return f.read()


def cases():
    names = sorted(name[:-len(".old.result")]
                   for name in os.listdir(TESTDATA)
                   if name.endswith(".old.result"))
    return [(name,
             read(os.path.join(TESTDATA, name + ".old.result")),
             read(os.path.join(TESTDATA, name + ".new.result")))
            for name in names]


class RealOutputTest(unittest.TestCase):

    def test_have_cases(self):
        self.assertGreaterEqual(len(cases()), 14)

    def test_old_output_converts_to_new_output(self):
        for name, old, new in cases():
            with self.subTest(case=name):
                self.assertEqual(conv.convert_text(old), new)

    def test_new_output_is_left_unchanged(self):
        for name, _, new in cases():
            with self.subTest(case=name):
                self.assertEqual(conv.convert_text(new), new)

    def test_new_output_round_trips(self):
        # The serializer must reproduce Json_writer's layout exactly,
        # including where it puts arrays on one line.
        for name, _, new in cases():
            for block in new.split("\n{")[1:]:
                text = "{" + block[:block.index("\n}") + 2]
                with self.subTest(case=name):
                    self.assertEqual(conv.serialize(conv._parse_any(text)),
                                     text)

    def test_unchanged_case_needs_no_conversion(self):
        # Message-only plans and single-table UPDATE/DELETE/INSERT still
        # print a bare "table" member.
        old = read(os.path.join(TESTDATA, "no_join_unchanged.old.result"))
        self.assertEqual(conv.convert_text(old), old)


class ParserTest(unittest.TestCase):

    def test_duplicate_members_are_kept(self):
        text = '{"query_block": {"table": {"a": 1}, "table": {"a": 2}}}'
        # The json module silently drops the first "table"...
        self.assertEqual(len(json.loads(text)["query_block"]), 1)
        # ...the converter must not.
        block = conv.parse(text).members[0][1]
        self.assertEqual([name for name, _ in block.members],
                         ["table", "table"])

    def test_scalars_keep_their_text(self):
        doc = conv.parse('{"cost": 1.0e-05, "s": "a\\u00e9\\"b"}')
        self.assertEqual([v.text for _, v in doc.members],
                         ['1.0e-05', '"a\\u00e9\\"b"'])

    def test_masked_values_need_lenient_mode(self):
        text = '{\n  "r_engine_stats": REPLACED,\n  "rows": 1\n}'
        with self.assertRaises(conv.ParseError):
            conv.parse(text)
        self.assertEqual(conv.serialize(conv.parse(text, lenient=True)), text)


class InputFormatTest(unittest.TestCase):

    OLD = ('{"query_block": {"select_id": 1, '
           '"table": {"table_name": "t0", "access_type": "ALL"}, '
           '"table": {"table_name": "t1", "access_type": "ALL"}}}')
    NEW = """{
  "query_block": {
    "select_id": 1,
    "nested_loop": [
      {
        "table": {
          "table_name": "t0",
          "access_type": "ALL"
        }
      },
      {
        "table": {
          "table_name": "t1",
          "access_type": "ALL"
        }
      }
    ]
  }
}"""

    def test_compact_document(self):
        self.assertEqual(conv.convert_text(self.OLD + "\n"), self.NEW + "\n")

    def test_vertical_client_output(self):
        row = "*" * 27 + " 1. row " + "*" * 27 + "\n"
        pretty_old = conv.serialize(conv.parse(self.OLD))
        self.assertEqual(conv.convert_text(row + "EXPLAIN: " + pretty_old),
                         row + "EXPLAIN: " + self.NEW)

    def test_other_json_is_left_unchanged(self):
        text = 'select 1;\n{\n  "table": {\n    "access_type": "ALL"\n  }\n}\n'
        self.assertEqual(conv.convert_text(text), text)

    def test_unconvertible_document_is_reported(self):
        text = ('EXPLAIN\n{\n  "query_block": {\n'
                '    "table": {\n      "access_type": "ALL"\n    },\n'
                '    "select_id": 1,\n'
                '    "table": {\n      "access_type": "ALL"\n    }\n'
                '  }\n}\n')
        warnings = []
        self.assertEqual(conv.convert_text(
            text, lambda line, msg: warnings.append((line, msg))), text)
        self.assertEqual(warnings, [(2, "join tables are not contiguous")])


class CommandLineTest(unittest.TestCase):

    def run_script(self, *args, **kwargs):
        return subprocess.run([sys.executable, SCRIPT] + list(args),
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                              check=True, **kwargs)

    def test_stdin_to_stdout(self):
        name, old, new = cases()[0]
        result = self.run_script(input=old.encode("utf-8"))
        self.assertEqual(result.stdout.decode("utf-8"), new)

    def test_in_place(self):
        with tempfile.TemporaryDirectory() as tmp:
            paths = []
            for name, old, _ in cases()[:2]:
                path = os.path.join(tmp, name + ".result")
                with open(path, "w", encoding="utf-8", newline="") as f:
                    f.write(old)
                paths.append(path)
            self.run_script("--in-place", *paths)
            for path, (_, _, new) in zip(paths, cases()[:2]):
                self.assertEqual(read(path), new)


if __name__ == "__main__":
    unittest.main()
