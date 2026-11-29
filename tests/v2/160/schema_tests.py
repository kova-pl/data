"""Exercise schema resolution, wire metadata, and invalid declarations."""

from pathlib import Path
import sys
import unittest


sys.path.insert(0, str(Path(__file__).resolve().parents[3] / "protobuf"))
from codegen import generate
from schema import Enum, Message, SchemaError, parse


def proto(body):
    return 'syntax = "proto3";\n' + body


class SchemaTests(unittest.TestCase):
    def test_wire_types_and_scope(self):
        schema = parse(proto("""
            package my.app;
            message Outer {
                message Thing {}
                enum Value { ZERO = 0; ONE = 1; }
                optional Value value = 1;
                Outer.Thing other = 2;
                repeated fixed64 packed = 3;
                repeated fixed32 unpacked = 4 [packed = false];
                map<string, .my.app.Outer.Thing> mapped = 5;
                oneof choice { uint64 id = 6; bytes data = 7; }
            }
        """))
        declaration = schema.types["Outer",]
        self.assertIsInstance(declaration, Message)
        self.assertEqual(declaration.oneofs, {"choice"})
        self.assertEqual([field.wire for field in declaration.fields], [0, 2, 1, 5, 2, 0, 2])
        self.assertEqual([field.packed for field in declaration.fields], [False, False, True, False, False, False, False])
        self.assertIsInstance(declaration.fields[0].type, Enum)
        self.assertIs(declaration.fields[1].type, declaration.fields[4].type)
        self.assertEqual(declaration.fields[0].label, "optional")
        self.assertEqual(declaration.fields[4].map_key, "string")
        self.assertEqual(declaration.fields[5].oneof, "choice")
        self.assertTrue(declaration.fields[3].packable)

    def test_generation_order(self):
        first = proto("""
            message M {
                optional int32 a = 1;
                // An option and declaration layout that do not affect the wire.
                repeated N b = 4 [deprecated = true];
                oneof c { bytes d = 2; fixed64 e = 3; }
            }
            message N {}
        """)
        second = proto("""
            message N {}
            message M {
                oneof c { fixed64 e = 3; bytes d = 2; }
                repeated N b = 4;
                optional int32 a = 1;
            }
        """)
        self.assertEqual(generate(first, "bindings"), generate(second, "bindings"))

    def test_reserved_and_numeric_declarations(self):
        schema = parse(proto("""
            message A {
                reserved 2, 4 to 7, 10 to 20;
                reserved "prior";
                int32 first = 0x1;
                int64 second = 010;
                enum E {
                    ZERO = 0;
                    NEG = -0x80000000;
                    POS = 2147483647;
                    reserved -100 to -50, 100;
                }
            }
        """))
        self.assertEqual([field.number for field in schema.types["A",].fields], [1, 8])
        self.assertEqual(schema.types["A", "E"].values["NEG"], -(1 << 31))

    def test_invalid_declarations(self):
        for body, expected in [
            ("message A { int32 a = 1; int32 b = 1; }", "duplicate field"),
            ("message A { int32 a = 1; int64 a = 2; }", "duplicate field"),
            ("message A { int32 a = 0; }", "invalid field number"),
            ("message A { int32 a = 19000; }", "invalid field number"),
            ("message A { int32 a = 536870912; }", "invalid field number"),
            ("message A { required int32 a = 1; }", "invalid field label"),
            ("message A { repeated bytes a = 1 [packed = true]; }", "packed requires"),
            ("message A { optional int32 a = 1 [default = 0]; }", "does not allow"),
            ("message A { repeated int32 a = 1 [packed = 1]; }", "boolean option"),
            ("message A { map<bytes, int32> a = 1; }", "invalid map key"),
            ("message A { oneof a { repeated int32 b = 1; } }", "invalid field label"),
            ("message A { oneof a { map<bool, int32> b = 1; } }", "cannot have a label"),
            ("message A { oneof a {} }", "at least one"),
            ("message A { reserved 10 to 20; bool b = 15; }", "reserved name or number"),
            ('message A { reserved "b"; bool b = 15; }', "reserved name or number"),
            ("message A { Missing a = 1; }", "unknown type"),
            ("message A {} message A {}", "duplicate declaration"),
            ("message A { message B {} int32 B = 1; }", "duplicate declaration"),
            ("enum A { ZERO = 0; } enum B { ZERO = 0; }", "duplicate declaration"),
            ("enum A { FIRST = 1; }", "must be zero"),
            ("enum A { FIRST = 0; SECOND = 0; }", "allow_alias"),
            ("enum A { FIRST = 0; SECOND = -2147483649; }", "out-of-range"),
            ("message A { int32 a = 1;", "expected identifier"),
            ("/* unterminated", "unexpected character"),
        ]:
            with self.subTest(body=body):
                with self.assertRaisesRegex(SchemaError, expected):
                    parse(proto(body))
        with self.assertRaisesRegex(SchemaError, "expected proto3"):
            parse('syntax = "proto2";')
        with self.assertRaisesRegex(SchemaError, "invalid Keel package"):
            generate(proto("message A {}"), "1wrong")


if __name__ == "__main__":
    unittest.main(verbosity=2)
