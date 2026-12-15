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
Convert old-style EXPLAIN/ANALYZE FORMAT=JSON output to the current format.

MariaDB 10.8.1 changed the layout of EXPLAIN FORMAT=JSON (MDEV-27036,
MDEV-27204) so that an object never has two members with the same name:

  * the tables of a join are wrapped in a "nested_loop" array, with one
    single-member object per table:
      "table": {...}, "table": {...}
    became
      "nested_loop": [{"table": {...}}, {"table": {...}}]
    The same applies to "block-nl-join", "read_sorted_file",
    "range-checked-for-each-record" and "full-scan-on-null_key";
  * "duplicates_removal" became an array of such objects;
  * "sorts" in "window_functions_computation" became an array of
    {"filesort": {...}} objects;
  * index_merge children ("sort_union", "union", "intersect",
    "sort_intersect") became arrays of single-member objects.

Output of older servers therefore differs from the output of newer servers
on almost every line, even where the query plan is the same.  This script
rewrites old output into the new layout, using the same indentation and
line-wrapping rules as the server's Json_writer, so that the two can be
compared with diff.

The input can be a mysql-test .result file, the output of the mariadb
client in vertical (\\G) or raw (-r) mode, or a file holding one JSON
document.  Every JSON document that starts with a line containing only
"{" (optionally after a "COLUMN: " prefix) and ends with a line containing
only "}" is examined; everything else is copied unchanged.  Documents that
are already in the new layout, and JSON that is not EXPLAIN output, are
left as they are.

Usage:
  convert_old_explain_json.py [FILE ...]          print converted text
  convert_old_explain_json.py --in-place FILE ... rewrite FILEs

Example:
  convert_old_explain_json.py old/explain_json.result > /tmp/converted
  diff -u /tmp/converted mysql-test/main/explain_json.result
"""

import argparse
import re
import sys


# Tree for a parsed JSON document.  Scalars keep their exact source text,
# objects keep member order and duplicate member names.

class JObject(object):
    __slots__ = ("members",)

    def __init__(self, members):
        # list of (raw_name, value); raw_name is the text between the quotes
        self.members = members

    def has(self, name):
        return any(key == name for key, _ in self.members)


class JArray(object):
    __slots__ = ("items",)

    def __init__(self, items):
        self.items = items


class JScalar(object):
    __slots__ = ("text",)

    def __init__(self, text):
        self.text = text


class ParseError(ValueError):
    pass


_WS = " \t\r\n"
_NUMBER = re.compile(r"-?(?:0|[1-9][0-9]*)(?:\.[0-9]+)?(?:[eE][-+]?[0-9]+)?")


class _Parser(object):
    def __init__(self, text, lenient):
        self.text = text
        self.pos = 0
        # mysql-test .result files often mask values with --replace_regex,
        # leaving text such as '"r_engine_stats": REPLACED,' that is not
        # valid JSON.  In lenient mode a scalar that is not followed by
        # ',', '}' or ']' extends to the end of its line, which matches how
        # Json_writer prints every member on a line of its own.
        self.lenient = lenient

    def fail(self, what):
        raise ParseError("%s at offset %d" % (what, self.pos))

    def skip_ws(self):
        text, pos = self.text, self.pos
        while pos < len(text) and text[pos] in _WS:
            pos += 1
        self.pos = pos

    def parse_document(self):
        value = self.parse_value()
        self.skip_ws()
        if self.pos != len(self.text):
            self.fail("trailing data")
        return value

    def parse_value(self):
        self.skip_ws()
        if self.pos >= len(self.text):
            self.fail("unexpected end of input")
        ch = self.text[self.pos]
        if ch == "{":
            return self.parse_object()
        if ch == "[":
            return self.parse_array()
        start = self.pos
        if ch == '"':
            self.parse_string()
        else:
            for literal in ("true", "false", "null"):
                if self.text.startswith(literal, self.pos):
                    self.pos += len(literal)
                    break
            else:
                match = _NUMBER.match(self.text, self.pos)
                if match:
                    self.pos = match.end()
                elif not self.lenient:
                    self.fail("unexpected character %r" % ch)
        if self.lenient:
            self.extend_to_end_of_line(start)
        return JScalar(self.text[start:self.pos])

    def extend_to_end_of_line(self, start):
        rest = self.text[self.pos:].split("\n", 1)[0]
        if rest.strip() in ("", ",") or rest.lstrip()[:1] in ("}", "]") or \
           rest.lstrip().startswith(", "):
            return
        line_end = self.pos + len(rest.rstrip())
        if self.text[line_end - 1] == ",":
            line_end -= 1
        if line_end <= start:
            self.fail("empty value")
        self.pos = line_end

    def parse_string(self):
        # Returns the string with its quotes, exactly as written.
        text = self.text
        start = self.pos
        pos = start + 1
        while True:
            if pos >= len(text):
                self.fail("unterminated string")
            ch = text[pos]
            if ch == "\\":
                pos += 2
            elif ch == '"':
                pos += 1
                break
            elif ch == "\n":
                self.fail("newline in string")
            else:
                pos += 1
        self.pos = pos
        return text[start:pos]

    def parse_object(self):
        self.pos += 1
        members = []
        self.skip_ws()
        if self.text.startswith("}", self.pos):
            self.pos += 1
            return JObject(members)
        while True:
            self.skip_ws()
            if not self.text.startswith('"', self.pos):
                self.fail("expected member name")
            name = self.parse_string()[1:-1]
            self.skip_ws()
            if not self.text.startswith(":", self.pos):
                self.fail("expected ':'")
            self.pos += 1
            members.append((name, self.parse_value()))
            self.skip_ws()
            if self.text.startswith(",", self.pos):
                self.pos += 1
            elif self.text.startswith("}", self.pos):
                self.pos += 1
                return JObject(members)
            else:
                self.fail("expected ',' or '}'")

    def parse_array(self):
        self.pos += 1
        items = []
        self.skip_ws()
        if self.text.startswith("]", self.pos):
            self.pos += 1
            return JArray(items)
        while True:
            items.append(self.parse_value())
            self.skip_ws()
            if self.text.startswith(",", self.pos):
                self.pos += 1
            elif self.text.startswith("]", self.pos):
                self.pos += 1
                return JArray(items)
            else:
                self.fail("expected ',' or ']'")


def parse(text, lenient=False):
    return _Parser(text, lenient).parse_document()


def _parse_any(text):
    try:
        return parse(text)
    except ParseError:
        return parse(text, lenient=True)


# Serialization, following sql/my_json_writer.cc: two-space indentation,
# '"name": value', and a named array of scalars printed on one line when it
# fits in Single_line_formatting_helper::MAX_LINE_LEN.

INDENT_SIZE = 2
MAX_LINE_LEN = 80


def _byte_len(text):
    return len(text.encode("utf-8", "surrogateescape"))


def _fits_on_one_line(name, array, indent):
    if not all(isinstance(item, JScalar) for item in array.items):
        return False
    if _byte_len(name) >= MAX_LINE_LEN:
        return False
    line_len = indent + _byte_len(name) + 1
    for item in array.items:
        item_len = _byte_len(item.text)
        if line_len + item_len + 2 > MAX_LINE_LEN:
            return False
        line_len += item_len + 2
    return True


def _write(value, indent, out):
    if isinstance(value, JScalar):
        out.append(value.text)
        return
    if isinstance(value, JObject):
        open_ch, close_ch = "{", "}"
        children = value.members
    else:
        open_ch, close_ch = "[", "]"
        children = [(None, item) for item in value.items]
    out.append(open_ch)
    child_indent = indent + INDENT_SIZE
    for nr, (name, child) in enumerate(children):
        if nr:
            out.append(",")
        out.append("\n" + " " * child_indent)
        if name is None:
            _write(child, child_indent, out)
            continue
        out.append('"%s": ' % name)
        if isinstance(child, JArray) and _fits_on_one_line(name, child,
                                                           child_indent):
            out.append("[" + ", ".join(i.text for i in child.items) + "]")
        else:
            _write(child, child_indent, out)
    if children:
        out.append("\n" + " " * indent)
    out.append(close_ch)


def serialize(value):
    out = []
    _write(value, 0, out)
    return "".join(out)


# Conversion from the old layout to the new one.

# Members that Explain_table_access::print_explain_json() may print as the
# outermost member for one table of a join (see sql/sql_explain.cc).
TABLE_WRAPPERS = ("read_sorted_file", "block-nl-join",
                  "range-checked-for-each-record", "full-scan-on-null_key")

# Names from Explain_quick_select::get_name_by_type().
INDEX_MERGE_TYPES = ("sort_union", "union", "intersect", "sort_intersect")


class ConversionError(ValueError):
    pass


def _is_join_tab(name, value):
    """True if this member was printed for one table of a join."""
    if not isinstance(value, JObject):
        return False
    if name in TABLE_WRAPPERS or name == "duplicates_removal":
        return True
    # Explain_table_access always prints "access_type".  "table" members
    # without it, or with "message", "update" or "delete", come from
    # Explain_select with a message, Explain_update, Explain_delete or
    # Explain_insert, which still print a single "table" member today.
    return (name == "table" and value.has("access_type") and
            not value.has("message") and not value.has("update") and
            not value.has("delete"))


def _single(name, value):
    return JObject([(name, value)])


def _convert_join_tab(name, value):
    if name == "duplicates_removal":
        items = []
        for sub_name, sub_value in value.members:
            if not _is_join_tab(sub_name, sub_value):
                raise ConversionError('unexpected "%s" in "duplicates_removal"'
                                      % sub_name)
            items.append(_single(sub_name,
                                 _convert_join_tab(sub_name, sub_value)))
        return JArray(items)
    if name == "table":
        return _convert_object(value, wrap_join=True)
    # A wrapper such as "block-nl-join": the "table" inside it belongs to
    # the same join tab and must not get a "nested_loop" of its own.
    return _convert_object(value, wrap_join=False)


def _convert_index_merge(name, value):
    # "sort_union": {"range": {...}, "range": {...}} becomes
    # "sort_union": [{"range": {...}}, {"range": {...}}], at every level.
    if name in INDEX_MERGE_TYPES and isinstance(value, JObject):
        return JArray([_single(sub_name,
                               _convert_index_merge(sub_name, sub_value))
                       for sub_name, sub_value in value.members])
    return value


def _convert_value(name, value, parent_wraps_join):
    if isinstance(value, JArray):
        return JArray([_convert_value(None, item, True)
                       for item in value.items])
    if not isinstance(value, JObject):
        return value
    if name == "index_merge":
        return JObject([(sub_name, _convert_index_merge(sub_name, sub_value))
                        for sub_name, sub_value in value.members])
    if name == "sorts":
        return JArray([_single(sub_name, _convert_object(sub_value, True))
                       for sub_name, sub_value in value.members])
    # Inside a wrapper such as "block-nl-join" (and inside the "filesort" of
    # "read_sorted_file") the members still belong to one join tab.
    # Everything else, e.g. "table" or "materialized", may hold a join.
    in_join_tab = (name in TABLE_WRAPPERS or
                   (name == "filesort" and not parent_wraps_join))
    return _convert_object(value, wrap_join=not in_join_tab)


def _convert_object(obj, wrap_join):
    members = []
    nested_loop = None
    previous_was_tab = False
    for name, value in obj.members:
        if wrap_join and _is_join_tab(name, value):
            if nested_loop is None:
                nested_loop = JArray([])
                members.append(("nested_loop", nested_loop))
            elif not previous_was_tab:
                raise ConversionError("join tables are not contiguous")
            nested_loop.items.append(_single(name,
                                             _convert_join_tab(name, value)))
            previous_was_tab = True
        else:
            members.append((name, _convert_value(name, value, wrap_join)))
            previous_was_tab = False
    return JObject(members)


def _contains_member(value, wanted):
    if isinstance(value, JObject):
        return any(name == wanted or _contains_member(child, wanted)
                   for name, child in value.members)
    if isinstance(value, JArray):
        return any(_contains_member(item, wanted) for item in value.items)
    return False


def convert_document(doc):
    """Return the converted tree, or None if doc needs no conversion."""
    if not isinstance(doc, JObject) or not doc.has("query_block"):
        return None
    if _contains_member(doc, "nested_loop"):
        return None             # already in the new layout
    new_doc = _convert_object(doc, wrap_join=True)
    if serialize(new_doc) == serialize(doc):
        return None
    return new_doc


# Finding EXPLAIN documents in text.

_DOC_START = re.compile(r"^((?: *[A-Za-z_][A-Za-z0-9_ ]*: )?)\{\s*$")


def _try_convert(block, line_nr, warn):
    try:
        return convert_document(_parse_any(block))
    except ConversionError as error:
        if warn:
            warn(line_nr, str(error))
    except ParseError as error:
        if warn and '"query_block"' in block:
            warn(line_nr, "cannot parse JSON: %s" % error)
    return None


def convert_text(text, warn=None):
    """
    Convert every old-style EXPLAIN document found in text.

    warn, if given, is called as warn(line_number, message) for each
    EXPLAIN document that is left unchanged because it cannot be converted.
    """
    stripped = text.strip()
    if stripped.startswith("{") and "\n}" not in text:
        # A single document that is not split into lines (e.g. compact JSON)
        new_doc = _try_convert(stripped, 1, warn)
        if new_doc is None:
            return text
        return serialize(new_doc) + ("\n" if text.endswith("\n") else "")

    lines = text.split("\n")
    out = []
    i = 0
    while i < len(lines):
        match = _DOC_START.match(lines[i])
        end = None
        if match:
            for j in range(i + 1, len(lines)):
                if lines[j].rstrip() == "}":
                    end = j
                    break
                if _DOC_START.match(lines[j]):
                    break
        if end is None:
            out.append(lines[i])
            i += 1
            continue
        prefix = match.group(1)
        block = "\n".join([lines[i][len(prefix):]] + lines[i + 1:end + 1])
        new_doc = _try_convert(block, i + 1, warn)
        if new_doc is None:
            out.extend(lines[i:end + 1])
        else:
            out.append(prefix + serialize(new_doc))
        i = end + 1
    return "\n".join(out)


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Convert EXPLAIN/ANALYZE FORMAT=JSON output of MariaDB "
                    "10.7 and earlier to the layout used since 10.8, so "
                    "that old and new output can be compared with diff.")
    parser.add_argument("files", nargs="*", metavar="FILE",
                        help="input files (default: standard input)")
    parser.add_argument("-i", "--in-place", action="store_true",
                        help="rewrite the given files instead of printing")
    args = parser.parse_args(argv)

    if args.in_place and not args.files:
        parser.error("--in-place needs at least one FILE")

    # .result files are not always valid UTF-8; keep such bytes unchanged.
    def decode(data):
        return data.decode("utf-8", "surrogateescape")

    def encode(text):
        return text.encode("utf-8", "surrogateescape")

    for name in args.files or ["-"]:
        def warn(line_nr, message, name=name):
            sys.stderr.write("%s:%d: not converted: %s\n"
                             % ("<stdin>" if name == "-" else name,
                                line_nr, message))
        if name == "-":
            text = decode(sys.stdin.buffer.read())
        else:
            with open(name, "rb") as f:
                text = decode(f.read())
        converted = convert_text(text, warn)
        if args.in_place:
            if converted != text:
                with open(name, "wb") as f:
                    f.write(encode(converted))
        else:
            sys.stdout.flush()
            sys.stdout.buffer.write(encode(converted))
    return 0


if __name__ == "__main__":
    sys.exit(main())
