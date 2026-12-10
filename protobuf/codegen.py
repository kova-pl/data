#!/usr/bin/env python3
"""Generate Kova message bindings and binary codecs from a proto3 schema."""

from __future__ import annotations

import argparse
from contextlib import contextmanager
from pathlib import Path
import re
import sys

sys.dont_write_bytecode = True
from schema import Enum, Field, Message, Schema, SchemaError, parse


SCALAR_TYPES = {
    "int32": "i32", "int64": "i64", "uint32": "u32", "uint64": "u64",
    "sint32": "i32", "sint64": "i64", "bool": "bool",
    "fixed32": "u32", "fixed64": "u64", "sfixed32": "i32", "sfixed64": "i64",
    "float": "f32", "double": "f64", "string": "ProtoString", "bytes": "ByteString",
}
INTEGER_CASTS = {
    "int32": "i32", "int64": "i64", "sfixed32": "i32", "sfixed64": "i64",
}
KOVA_KEYWORDS = set("""
    _ as bench break catch comptime const context continue defer dyn else enum errdefer
    extern false fn for fuzz if impl import in let match move mut new orelse own package
    pub ref return select struct test trait true try type unsafe void while with
""".split())
KOVA_BUILTINS = set("""
    Option Some None Result Ok Err String i8 i16 i32 i64 i128 isize u8 u16 u32 u64
    u128 usize f32 f64 bool
""".split())
RUNTIME_NAMES = set("""
    ArenaMgr ByteBuffer ByteString ProtoError ProtoList ProtoMap ProtoMapEntry ProtoRef
    ProtoString UnknownFields WireReader WireWriter double_bits float_bits protobuf_max_depth
""".split())


class Names:
    def __init__(self, reserved=()):
        self.used = KOVA_KEYWORDS | KOVA_BUILTINS | set(reserved)

    def claim(self, name: str) -> str:
        while name in self.used:
            name = "pb_" + name
        self.used.add(name)
        return name


class Source:
    def __init__(self):
        self.lines = []
        self.indent = 0

    def line(self, text: str = ""):
        self.lines.append("    " * self.indent + text if text else "")

    @contextmanager
    def block(self, head: str, tail: str = ""):
        self.line(head + " {")
        self.indent += 1
        yield
        self.indent -= 1
        self.line("}" + tail)

    def render(self) -> str:
        return "\n".join(self.lines).rstrip() + "\n"


class Generator:
    def __init__(self, schema: Schema):
        self.source = Source()
        self.schema = schema
        names = Names(RUNTIME_NAMES)
        self.types = {path: names.claim("_".join(path)) for path in sorted(schema.types)}
        self.oneofs = {}
        self.entries = {}
        self.members = {}
        self.variants = {}
        self.enum_values = {}
        self.map_comparators = {}
        for path, declaration in sorted(schema.types.items()):
            owner = self.types[path]
            if isinstance(declaration, Enum):
                for value in sorted(declaration.values):
                    self.enum_values[path, value] = names.claim(f"{owner}_{value}")
                continue
            members = Names({
                "unknown_fields", "create", "marshal", "unmarshal",
                "initialize", "read_message", "merge_message", "write_message",
                *(f"seen_{index}" for index in range((len(declaration.fields) + 63) // 64)),
            })
            for oneof in sorted(declaration.oneofs):
                self.oneofs[path, oneof] = names.claim(f"{owner}_{oneof}")
                self.members[path, oneof] = members.claim(oneof)
                variants = Names()
                for field in declaration.fields:
                    if field.oneof == oneof:
                        self.variants[path, field.number] = variants.claim(field.name)
            for field in declaration.fields:
                self.members[path, field.name] = members.claim(field.name)
                if field.map_key:
                    self.entries[path, field.number] = names.claim(f"{owner}_{field.name}_Entry")
                    if field.map_key not in self.map_comparators:
                        self.map_comparators[field.map_key] = names.claim(f"proto_less_{field.map_key}")

    def value_type(self, kind: Message | Enum | str) -> str:
        if isinstance(kind, Message):
            return f"ProtoRef[{self.types[kind.path]}]"
        if isinstance(kind, Enum):
            return self.types[kind.path]
        return SCALAR_TYPES[kind]

    def field_type(self, field: Field) -> str:
        value = self.value_type(field.type)
        if field.map_key:
            return f"ProtoMap[{SCALAR_TYPES[field.map_key]}, {self.map_value_type(field)}]"
        if field.label == "repeated":
            return f"ProtoList[{value}]"
        if field.label == "optional" or isinstance(field.type, Message):
            return f"Option[{value}]"
        return value

    def map_value_type(self, field: Field) -> str:
        value = self.value_type(field.type)
        return f"Option[{value}]" if isinstance(field.type, Message) else value

    @staticmethod
    def default(field: Field) -> str:
        if field.label == "optional" or isinstance(field.type, Message):
            return "None"
        if field.type == "string":
            return "ProtoString.empty()"
        if field.type == "bytes":
            return 'ByteString.from_str("")'
        if field.type == "bool":
            return "false"
        if isinstance(field.type, str) and field.type in {"float", "double"}:
            return "0.0"
        return "0"

    def initialize(self, field: Field) -> str:
        if field.map_key:
            comparator = self.map_comparators[field.map_key]
            return f"try {self.field_type(field)}.create({comparator})"
        if field.label == "repeated":
            return f"try {self.field_type(field)}.create()"
        return self.default(field)

    @staticmethod
    def map_entry(field: Field) -> list[Field]:
        return [
            Field("key", field.map_key, 1, field.location, type=field.map_key),
            Field("value", field.type_name, 2, field.location, type=field.type),
        ]

    @staticmethod
    def read_value(field: Field, reader: str) -> str:
        kind = "int32" if isinstance(field.type, Enum) else field.type
        if kind in INTEGER_CASTS:
            method = {0: "varint", 1: "fixed64", 5: "fixed32"}[field.wire]
            cast = "truncate" if kind == "int32" else "bitcast"
            return f"builtin.{cast}[{INTEGER_CASTS[kind]}](try {reader}.read_{method}())"
        if kind == "bool":
            return f"(try {reader}.read_varint()) != 0"
        if kind == "uint64":
            kind = "varint"
        return f"try {reader}.read_{kind}()"

    def write_payload(self, field: Field, value: str, writer: str):
        kind = "int32" if isinstance(field.type, Enum) else field.type
        if kind == "int32":
            kind, value = "varint", f"builtin.bitcast[u64]({value} as i64)"
        elif kind == "int64":
            kind, value = "varint", f"builtin.bitcast[u64]({value})"
        elif kind == "uint32":
            kind, value = "varint", f"{value} as u64"
        elif kind == "uint64":
            kind = "varint"
        elif kind == "bool":
            kind, value = "varint", f"if {value} {{ 1 }} else {{ 0 }}"
        elif kind in {"sfixed32", "sfixed64"}:
            kind, value = kind[1:], f"builtin.bitcast[u{kind[-2:]}]({value})"
        elif kind == "string":
            kind, value = "bytes", f"{value}.bytes()"
        self.source.line(f"try {writer}.write_{kind}({value})")

    def write_tagged(self, field: Field, value: str, writer: str):
        out = self.source
        if isinstance(field.type, Message):
            out.line("let child = try WireWriter.create()")
            out.line("defer child.destroy()")
            out.line(f"let message = try {value}.load()")
            out.line("try message.write_message(child, depth + 1)")
            out.line(f"try {writer}.write_delimited({field.number}, child)")
        else:
            out.line(f"try {writer}.write_tag({field.number}, {field.wire})")
            self.write_payload(field, value, writer)

    def write_field(self, field: Field, expr: str, oneof_type: str, variant: str):
        out = self.source
        if field.label == "repeated":
            if field.packed:
                with out.block(f"if {expr}.len() > 0"):
                    out.line("let packed = try WireWriter.create()")
                    out.line("defer packed.destroy()")
                    with out.block(f"for index in 0..{expr}.len()"):
                        out.line(f"let value = {expr}.get(index) ?? {{ return Err(ProtoError.InvalidReference) }}")
                        self.write_payload(field, "value", "packed")
                    out.line(f"try out.write_delimited({field.number}, packed)")
            else:
                with out.block(f"for index in 0..{expr}.len()"):
                    out.line(f"let value = {expr}.get(index) ?? {{ return Err(ProtoError.InvalidReference) }}")
                    self.write_tagged(field, "value", "out")
        elif oneof_type:
            with out.block(f"if let Some(choice) = {expr}"):
                with out.block(f"if let {oneof_type}.{variant}(value) = choice"):
                    self.write_tagged(field, "value", "out")
        elif field.label == "optional" or isinstance(field.type, Message):
            with out.block(f"if let Some(value) = {expr}"):
                self.write_tagged(field, "value", "out")
        else:
            if field.type in ("string", "bytes"):
                condition = f"{expr}.len() != 0"
            elif field.type == "bool":
                condition = expr
            elif isinstance(field.type, str) and field.type in {"float", "double"}:
                condition = f"(try {field.type}_bits({expr})) != 0"
            else:
                condition = f"{expr} != 0"
            with out.block(f"if {condition}"):
                self.write_tagged(field, expr, "out")

    def write_map(self, field: Field, expr: str):
        out = self.source
        with out.block(f"for index in 0..{expr}.len()"):
            out.line(f"let entry = {expr}.at(index) ?? {{ return Err(ProtoError.InvalidReference) }}")
            out.line("if depth >= protobuf_max_depth() { return Err(ProtoError.DepthLimit) }")
            out.line("let encoded = try WireWriter.create()")
            out.line("defer encoded.destroy()")
            key, value = self.map_entry(field)
            self.write_tagged(key, "entry.key", "encoded")
            if isinstance(value.type, Message):
                with out.block("if let Some(value) = entry.value"):
                    out.line("let child = try WireWriter.create()")
                    out.line("defer child.destroy()")
                    out.line("let message = try value.load()")
                    out.line("try message.write_message(child, depth + 2)")
                    out.line("try encoded.write_delimited(2, child)")
            else:
                self.write_tagged(value, "entry.value", "encoded")
            with out.block("if let Some(unknown) = entry.unknown_fields"):
                out.line("try encoded.write_unknown(unknown)")
            out.line(f"try out.write_delimited({field.number}, encoded)")

    def read_tagged(self, field: Field, target: str, oneof_type: str, variant: str):
        out = self.source
        out.line(f"if tag.wire_type != {field.wire} {{ return Err(ProtoError.WrongWireType) }}")
        if isinstance(field.type, Message):
            name = self.types[field.type.path]
            out.line("let child = try reader.read_delimited()")
            if field.label == "repeated":
                out.line(f"let nested = try {name}.read_message(child, arena, depth + 1)")
            else:
                if oneof_type:
                    with out.block(f"let previous: Option[ProtoRef[{name}]] = match {target}"):
                        out.line(f"Some({oneof_type}.{variant}(reference)) => Some(reference),")
                        out.line("_ => None,")
                else:
                    out.line(f"let previous = {target}")
                with out.block("let mut nested = match previous"):
                    out.line("Some(reference) => try reference.load(),")
                    out.line(f"_ => try {name}.initialize(),")
                out.line("try nested.merge_message(child, arena, depth + 1)")
            out.line(f"let value = try ProtoRef[{name}].store(arena, nested)")
        else:
            out.line(f"let value = {self.read_value(field, 'reader')}")
        if field.label == "repeated":
            out.line(f"try {target}.push(value)")
        elif oneof_type:
            out.line(f"{target} = Some({oneof_type}.{variant}(value))")
        elif field.label == "optional" or isinstance(field.type, Message):
            out.line(f"{target} = Some(value)")
        else:
            out.line(f"{target} = value")

    def read_field(self, field: Field, target: str, seen: int, oneof_type: str, variant: str):
        out = self.source
        if seen >= 0:
            flags = f"self.seen_{seen // 64}"
            out.line(f"let mask: u64 = 1 << {seen % 64}")
            out.line(f"if ({flags} & mask) != 0 {{ return Err(ProtoError.DuplicateScalar) }}")
            out.line(f"{flags} |= mask")
        if field.packable:
            with out.block("if tag.wire_type == 2"):
                out.line("let mut packed = try reader.read_delimited()")
                with out.block("while packed.remaining() > 0"):
                    out.line(f"let value = {self.read_value(field, 'packed')}")
                    out.line(f"try {target}.push(value)")
            with out.block("else"):
                self.read_tagged(field, target, oneof_type, variant)
        else:
            self.read_tagged(field, target, oneof_type, variant)

    def read_map(self, field: Field, target: str, entry: str):
        out = self.source
        out.line("if tag.wire_type != 2 { return Err(ProtoError.WrongWireType) }")
        out.line("let payload = try reader.read_delimited()")
        out.line(f"let entry = try {entry}.read_message(payload, arena, depth + 1)")
        out.line(f"let mut unknown: Option[UnknownFields] = None")
        out.line("if entry.unknown_fields.wire().len() != 0 { unknown = Some(entry.unknown_fields) }")
        out.line(f"try {target}.put_entry(ProtoMapEntry {{ key: entry.key, value: entry.value, unknown_fields: unknown }})")

    def message(self, name: str, fields: list[Field], path: tuple[str, ...] | None = None):
        out = self.source
        visibility = "pub " if path is not None else ""
        members = self.members
        oneofs = self.schema.types[path].oneofs if path is not None else ()
        scalar_numbers = [
            field.number for field in fields
            if not field.map_key and field.label != "repeated" and not isinstance(field.type, Message)
        ]
        seen = {number: index for index, number in enumerate(scalar_numbers)}
        flag_count = (len(seen) + 63) // 64

        def member(proto_name: str) -> str:
            return members.get((path, proto_name), proto_name)

        with out.block(f"{visibility}struct {name}"):
            for field in fields:
                if not field.oneof:
                    out.line(f"{visibility}{member(field.name)}: {self.field_type(field)},")
            for oneof in sorted(oneofs):
                out.line(f"pub {member(oneof)}: Option[{self.oneofs[path, oneof]}],")
            out.line(f"{visibility}unknown_fields: UnknownFields,")
            for index in range(flag_count):
                out.line(f"seen_{index}: u64,")
        out.line()
        with out.block(f"impl {name}"):
            if path is not None:
                with out.block(f"pub fn create(arena: ArenaMgr) -> Result[{name}, ProtoError]"):
                    out.line(f"return with (mem: arena) {{ {name}.initialize() }}")
                out.line()
                out.line("@io")
                with out.block(f"pub fn unmarshal(input: ByteBuffer, arena: ArenaMgr) -> Result[{name}, ProtoError]"):
                    with out.block("return with (mem: arena)"):
                        out.line(f"{name}.read_message(WireReader.create(input), arena, 0)")
                out.line()
                out.line("@io")
                with out.block("pub fn marshal(self) -> Result[ByteBuffer, ProtoError]"):
                    out.line("let out = try WireWriter.create()")
                    with out.block("self.write_message(out, 0) catch error"):
                        out.line("out.destroy()")
                        out.line("return Err(error)")
                    out.line("return Ok(out.buffer())")
                out.line()
            with out.block(f"fn initialize() -> Result[{name}, ProtoError]"):
                with out.block(f"return Ok({name}", ")"):
                    for field in fields:
                        if not field.oneof:
                            out.line(f"{member(field.name)}: {self.initialize(field)},")
                    for oneof in sorted(oneofs):
                        out.line(f"{member(oneof)}: None,")
                    out.line("unknown_fields: try UnknownFields.create(),")
                    for index in range(flag_count):
                        out.line(f"seen_{index}: 0,")
            out.line()
            if path is not None:
                with out.block("fn write_message(self, out: WireWriter, depth: i64) -> Result[void, ProtoError]"):
                    out.line("if depth > protobuf_max_depth() { return Err(ProtoError.DepthLimit) }")
                    for field in fields:
                        expr = f"self.{member(field.oneof or field.name)}"
                        if field.map_key:
                            self.write_map(field, expr)
                        else:
                            self.write_field(
                                field, expr, self.oneofs.get((path, field.oneof), ""),
                                self.variants.get((path, field.number), ""),
                            )
                    out.line("return out.write_unknown(self.unknown_fields)")
                out.line()
            with out.block(f"fn read_message(reader: WireReader, arena: ArenaMgr, depth: i64) -> Result[{name}, ProtoError]"):
                out.line(f"let mut message = try {name}.initialize()")
                out.line("try message.merge_message(reader, arena, depth)")
                out.line("return Ok(message)")
            out.line()
            with out.block("fn merge_message(mut self, mut reader: WireReader, arena: ArenaMgr, depth: i64) -> Result[void, ProtoError]"):
                out.line("if depth > protobuf_max_depth() { return Err(ProtoError.DepthLimit) }")
                with out.block("while reader.remaining() > 0"):
                    out.line("let tag = try reader.read_tag()")
                    out.line("if tag.wire_type == 4 { return Err(ProtoError.UnexpectedEndGroup) }")
                    if fields:
                        with out.block("match tag.number"):
                            for field in fields:
                                with out.block(f"{field.number} =>", ","):
                                    target = f"self.{member(field.oneof or field.name)}"
                                    if field.map_key:
                                        self.read_map(field, target, self.entries[path, field.number])
                                    else:
                                        self.read_field(
                                            field, target, seen.get(field.number, -1),
                                            self.oneofs.get((path, field.oneof), ""),
                                            self.variants.get((path, field.number), ""),
                                        )
                            out.line("_ => { try reader.retain_field(tag, depth, self.unknown_fields) },")
                    else:
                        out.line("try reader.retain_field(tag, depth, self.unknown_fields)")
                out.line("return Ok(void)")
        out.line()

    def generate(self, package: str) -> str:
        out = self.source
        out.line("// Generated by protobuf/codegen.py. Do not edit.")
        out.line(f"package {package}")
        out.line()
        out.line("import std.bytes.{ByteBuffer}")
        out.line("import std.encoding.{ByteString}")
        out.line("import std.mem.{ArenaMgr}")
        out.line("import protobuf.{ProtoError, ProtoList, ProtoMap, ProtoMapEntry, ProtoRef, ProtoString, UnknownFields,")
        out.line("    WireReader, WireWriter, double_bits, float_bits, protobuf_max_depth}")
        out.line()

        for kind, comparator in sorted(self.map_comparators.items()):
            ty = SCALAR_TYPES[kind]
            expression = {"string": "left.less(right)", "bool": "!left && right"}.get(kind, "left < right")
            with out.block(f"fn {comparator}(left: {ty}, right: {ty}) -> bool"):
                out.line(f"return {expression}")
            out.line()
        for path, declaration in sorted(self.schema.types.items()):
            name = self.types[path]
            if isinstance(declaration, Enum):
                out.line(f"pub type {name} = i32")
                for item, number in sorted(declaration.values.items()):
                    fn = self.enum_values[path, item]
                    # The positive magnitude of INT32_MIN is outside i32.
                    literal = "-2147483647 - 1" if number == -2147483648 else str(number)
                    out.line(f"pub fn {fn}() -> {name} {{ return {literal} }}")
                out.line()
                continue
            for oneof in sorted(declaration.oneofs):
                with out.block(f"pub enum {self.oneofs[path, oneof]}"):
                    for field in declaration.fields:
                        if field.oneof == oneof:
                            out.line(f"{self.variants[path, field.number]}({self.value_type(field.type)}),")
                out.line()
            for field in declaration.fields:
                if field.map_key:
                    self.message(self.entries[path, field.number], self.map_entry(field))
            self.message(name, declaration.fields, path)
        return out.render()


def generate(source: str, package: str) -> str:
    names = package.split(".")
    if any(not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", name) or name in KOVA_KEYWORDS for name in names):
        raise SchemaError(f"invalid Kova package name {package!r}")
    if package == "protobuf":
        raise SchemaError("choose a package name other than the protobuf runtime package")
    return Generator(parse(source)).generate(package)


def main() -> int:
    args = argparse.ArgumentParser(description=__doc__)
    args.add_argument("schema", type=Path)
    args.add_argument("-o", "--out", type=Path, help="output .kova file (default: stdout)")
    args.add_argument("--package", help="Kova package name (default: output or schema stem)")
    options = args.parse_args()
    try:
        package = options.package or (options.out or options.schema).stem
        code = generate(options.schema.read_text(encoding="utf-8"), package)
        if options.out:
            options.out.write_bytes(code.encode("utf-8"))
        else:
            sys.stdout.write(code)
    except (OSError, UnicodeError, SchemaError, RecursionError) as error:
        args.exit(1, f"{options.schema}: {error}\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
