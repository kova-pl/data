# Protobuf for Keel

This package generates typed Keel bindings and binary codecs from a single
proto3 file. The generator uses Python 3.10 or later and its standard library.
The generated code uses this package and the public Keel standard library.

```sh
python3 protobuf/codegen.py contracts/data-protocols/protobuf/interop.proto -o interop.keel
```

The output filename stem is the default Keel package name. Use `--package`
for a module with a different package path. Import the generated module from
your application and make the `protobuf` runtime package available alongside
it.

```keel
import interop.{Presence}
import protobuf.{ProtoError, ProtoString}
import std.mem.{ArenaMgr}

fn example(arena: ArenaMgr) -> Result[void, ProtoError] {
    let mut message = try Presence.create(arena)
    message.explicit_i64 = Some(0)
    message.explicit_text = Some(try ProtoString.from_str("ready"))
    try message.samples.push(-1)

    let wire = try message.marshal()
    defer wire.destroy()
    let decoded = try Presence.unmarshal(wire, arena)
    assert(decoded.explicit_i64 == Some(0 as i64))
    return Ok(void)
}
```

- Keep the caller-owned arena alive as long as you use the message and its
  members. Decoding copies retained input data into the arena. Destroy the
  buffer returned by `marshal()` after use.
- Optional scalars, singular messages, and oneofs use `Option`. A `ProtoRef[T]`
  holds a nested message in the arena and can be read with `load()`. Use
  `ProtoRef[T].store(arena, value)` to populate a nested field. A oneof uses a
  generated enum with one variant per field.
- A generated `ProtoList[T]` supports `len()`, `get(index)`, and `push(value)`.
  A `ProtoMap[K, V]` supports `put(key, value)` and `get(key)`. Encoding
  orders entries by key. A message-valued map uses `Option[ProtoRef[T]]` for
  its values. `None` represents an entry with an omitted value.
  Protobuf enums use an `i32` alias and generated value functions so
  undeclared numeric enum values can round-trip.
- String fields use `ProtoString` so valid UTF-8 containing U+0000 can
  round-trip. Use `from_str()` to populate a field and `as_str()` to get a Keel
  string when the value is NUL-free. `bytes()` exposes the full UTF-8 value as
  a `ByteString`, which is also the type of protobuf `bytes` fields. Keep
  backing storage for values you assign alive and immutable during use.
- Known fields encode in field-number order. Repeated packable fields decode
  both forms and encode according to the schema. The codec omits implicit
  scalar defaults, emits present explicit defaults, and rejects duplicate
  singular scalars. Unknown slices appear after the known fields and retain
  their bytes and relative order, including both tags of an unknown group.

Use `WireReader` and `WireWriter` from `protobuf` for low-level field I/O.
`read_tag()` reads a field number and wire type. `skip_field()` validates
the payload, including matching tags for groups. Length-delimited reads are
bounded by the current reader and can create a subreader without copying.
Use an active arena scope for low-level reads that return copied bytes or
strings. Writers own their buffers. A reader borrows its input for its
lifetime.

The generator accepts message, nested message, enum, map, oneof, option, and
reserved declarations in one file. Import resolution and service generation
are outside this package's scope. Deprecated groups are supported at the wire
level. The codec limits nesting to 100 levels and length-delimited payloads
to 2 GiB minus one byte.

Run the standalone verification suite with Keel 0.2.0 on `PATH`, or set
`KEELC` to its executable.

```sh
bash tests/v2/160/run_tests.sh
```
