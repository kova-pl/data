"""Check the frozen contract with its reference and generate Keel fixture tests."""

import json
from pathlib import Path
import sys


CONTRACT = Path(__file__).resolve().parents[3] / "contracts" / "data-protocols"
sys.path.insert(0, str(CONTRACT))
from verifylib import protobuf as ref
from verifylib.verify_protobuf import verify


def literal(value):
    return json.dumps(value, ensure_ascii=False)


def scalar_checks(name, value):
    if value is None:
        return [f"assert(msg.{name} == None)"]
    if name in {"explicit_text", "label"}:
        return [f"assert((msg.{name} orelse {{ return Err(ProtoError.InvalidReference) }}).as_str() == Some({literal(value)}))"]
    if isinstance(value, str):
        return [f"assert(msg.{name}.as_str() == Some({literal(value)}))"]
    if name == "explicit_i64":
        return [f"assert(msg.{name} == Some({value} as i64))"]
    if name == "archived":
        return [f"assert(msg.{name} == Some({literal(value)}))"]
    if isinstance(value, list):
        typ = {"samples": "i32", "shards": "u64"}[name]
        return [f"assert(msg.{name}.len() == {len(value)})"] + [
            f"assert(msg.{name}.get({index}) == Some({item} as {typ}))"
            for index, item in enumerate(value)
        ]
    return [f"assert(msg.{name} == {value})"]


def emit_case(kind, index, case):
    function = f"{kind}_{index}"
    if kind == "presence":
        cls = "Presence"
        source = case["wire_hex"]
        # Explicit field defaults remain on the wire. The reference identifies
        # the two implicit fields, whose default encodings are canonicalized away.
        _, fields = ref.parse_hex(source)
        expected = b"".join(
            field.raw for field in fields
            if not (field.number == 2 and field.value == 0)
            and not (field.number == 4 and field.value == b"")
        ).hex()
        decoded = {
            key: case[key]
            for key in ("explicit_i64", "implicit_i64", "explicit_text", "implicit_text", "samples")
        }
        unknown = []
    elif kind == "evolution":
        cls = case["reader_message"].split(".")[-1]
        source = case["source_wire_hex"]
        expected = case["reserialized_hex"]
        decoded = case["decoded"]
        unknown = case["unknown_fields_hex"]
    else:
        cls = "UnknownEnvelope"
        source = case["wire_hex"]
        expected = case["reserialized_hex"]
        decoded = case["known"]
        unknown = case["unknown_fields_hex"]

    lines = [
        "let arena = ArenaMgr.create(1048576)",
        "defer arena.destroy()",
        f"let input = try input_hex({literal(source)})",
        f"let msg = {cls}.unmarshal(input, arena) catch |error| {{",
        "    input.destroy()",
        "    return Err(error)",
        "}",
        "input.destroy()",
    ]
    for name, value in decoded.items():
        lines.extend(scalar_checks(name, value))

    lines.extend([
        f'assert(hex_encode_bytes(msg.unknown_fields.wire()) == "{"".join(unknown)}")',
        "let wire = try msg.marshal()",
        "defer wire.destroy()",
        f"assert(hex_encode_bytes(ByteString.from_bytes(wire)) == {literal(expected)})",
        f"let decoded = try {cls}.unmarshal(wire, arena)",
        "let second = try decoded.marshal()",
        "defer second.destroy()",
        "assert(second.eq(wire))",
        "return Ok(void)",
    ])
    if case["id"] == "v1-preserves-v2-fields":
        lines[-1:-1] = [
            "let upgraded = try EvolutionV2.unmarshal(wire, arena)",
            'assert((upgraded.label orelse { return Err(ProtoError.InvalidReference) }).as_str() == Some("canary"))',
            "assert(upgraded.shards.len() == 3)",
            "assert(upgraded.archived == Some(true))",
            "assert(upgraded.unknown_fields.wire().len() == 0)",
        ]

    print(f"fn {function}() -> Result[void, ProtoError] {{")
    print("\n".join("    " + line for line in lines))
    print("}\n")
    return function, f"{kind}/{case['id']}"


def main():
    counts = verify()
    print(f"PASS frozen reference verifier ({sum(counts.values())} fixtures)", file=sys.stderr)
    print('''import interop.{Presence, EvolutionV1, EvolutionV2, UnknownEnvelope}
import protobuf.{ProtoError}
import std.bytes.{ByteBuffer}
import std.encoding.{ByteString, hex_decode, hex_encode_bytes}
import std.mem.{ArenaMgr}

fn input_hex(text: String) -> Result[ByteBuffer, ProtoError] {
    let bytes = hex_decode(text) catch |_| { return Err(ProtoError.InvalidLength) }
    let input = bytes.to_bytes() catch |_| { return Err(ProtoError.OutOfMemory) }
    return Ok(input)
}
''')
    cases = []
    for kind in ("presence", "evolution", "unknown-fields"):
        fixture = CONTRACT / "protobuf" / "fixtures" / f"{kind}.json"
        for index, case in enumerate(json.loads(fixture.read_text(encoding="utf-8"))["cases"]):
            cases.append(emit_case(kind.replace("-", "_"), index, case))
    print("fn main() -> void {")
    for function, label in cases:
        print(f'    {function}() catch |_| {{ assert_msg(false, "fixture {label}") }}')
        print(f'    println("PASS {label}")')
    print("}")


if __name__ == "__main__":
    main()
