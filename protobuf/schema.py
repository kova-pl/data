"""Parse and resolve the message declarations in a single proto3 schema."""

from __future__ import annotations

from dataclasses import dataclass, field
import re


# The scalar payload type is distinct from the wire type used for packed lists.
SCALAR_WIRES = {
    "int32": 0, "int64": 0, "uint32": 0, "uint64": 0,
    "sint32": 0, "sint64": 0, "bool": 0,
    "double": 1, "fixed64": 1, "sfixed64": 1,
    "string": 2, "bytes": 2,
    "float": 5, "fixed32": 5, "sfixed32": 5,
}
MAP_KEYS = set(SCALAR_WIRES) - {"float", "double", "bytes"}
MAX_FIELD_NUMBER = (1 << 29) - 1
INT32_MIN = -(1 << 31)
INT32_MAX = (1 << 31) - 1

_TOKEN = re.compile(
    r"""(?P<ignore>\s+|//[^\n]*|/\*[\s\S]*?\*/)|"""
    r"""(?P<string>"(?:[^"\\\r\n]|\\.)*"|'(?:[^'\\\r\n]|\\.)*')|"""
    r"""(?P<identifier>[A-Za-z_][A-Za-z_0-9]*)|"""
    r"""(?P<integer>0[xX][0-9A-Fa-f]+|[0-9]+)|"""
    r"""(?P<symbol>[{}\[\]();=,.<>:+\-])"""
)


class SchemaError(ValueError):
    pass


@dataclass(frozen=True)
class Token:
    kind: str
    text: str
    line: int
    column: int

    def error(self, message: str) -> SchemaError:
        return SchemaError(f"{self.line}:{self.column}: {message}")


def _tokens(source: str):
    offset, line, column = 0, 1, 1
    while offset < len(source):
        match = _TOKEN.match(source, offset)
        if match is None:
            raise SchemaError(f"{line}:{column}: unexpected character {source[offset]!r}")
        text = match[0]
        if match.lastgroup != "ignore":
            yield Token(match.lastgroup, text, line, column)
        newlines = text.count("\n")
        line += newlines
        column = len(text) - text.rfind("\n") if newlines else column + len(text)
        offset = match.end()
    yield Token("eof", "", line, column)


@dataclass
class Field:
    name: str
    type_name: str
    number: int
    location: Token
    label: str = ""
    oneof: str = ""
    map_key: str = ""
    packed_option: bool | None = None
    type: Message | Enum | str = ""

    @property
    def wire(self) -> int:
        if self.map_key or isinstance(self.type, Message):
            return 2
        if isinstance(self.type, Enum):
            return 0
        return SCALAR_WIRES[self.type]

    @property
    def packable(self) -> bool:
        return self.label == "repeated" and self.wire != 2

    @property
    def packed(self) -> bool:
        return self.packable and self.packed_option is not False


@dataclass
class Message:
    path: tuple[str, ...]
    location: Token
    fields: list[Field] = field(default_factory=list)
    oneofs: set[str] = field(default_factory=set)


@dataclass
class Enum:
    path: tuple[str, ...]
    location: Token
    values: dict[str, int] = field(default_factory=dict)


@dataclass
class Schema:
    package: tuple[str, ...] = ()
    types: dict[tuple[str, ...], Message | Enum] = field(default_factory=dict)

    def resolve(self, name: str, scope: tuple[str, ...], at: Token) -> Message | Enum | str:
        if name in SCALAR_WIRES:
            return name
        parts = tuple(name.lstrip(".").split("."))
        bases = [()] if name.startswith(".") else [
            (*self.package, *scope)[:end]
            for end in range(len(self.package) + len(scope), -1, -1)
        ]
        for base in bases:
            candidate = (*base, *parts)
            if candidate[:len(self.package)] != self.package:
                continue
            target = self.types.get(candidate[len(self.package):])
            if target is not None:
                return target
            # A nearer declaration of the first component shadows outer names.
            prefix = (*base, parts[0])
            if prefix[:len(self.package)] == self.package and prefix[len(self.package):] in self.types:
                break
        raise at.error(f"unknown type {name!r}")


@dataclass
class Reserved:
    names: set[str] = field(default_factory=set)
    ranges: list[tuple[int, int]] = field(default_factory=list)

    def check(self, name: str, number: int, token: Token):
        if name in self.names or any(low <= number <= high for low, high in self.ranges):
            raise token.error(f"{name!r} uses a reserved name or number")


class Parser:
    def __init__(self, source: str):
        self.tokens = iter(_tokens(source))
        self.current = next(self.tokens)
        self.schema = Schema()
        self.symbols: set[tuple[str, ...]] = set()

    def _advance(self) -> Token:
        token = self.current
        if token.kind == "eof":
            raise token.error("unexpected end of schema")
        self.current = next(self.tokens)
        return token

    def _accept(self, text: str) -> bool:
        if self.current.text != text:
            return False
        self._advance()
        return True

    def _expect(self, text: str):
        if not self._accept(text):
            raise self.current.error(f"expected {text!r}, found {self.current.text!r}")

    def _kind(self, kind: str) -> Token:
        if self.current.kind != kind:
            raise self.current.error(f"expected {kind}, found {self.current.text!r}")
        return self._advance()

    def _name(self, *, absolute: bool = False) -> str:
        prefix = "." if absolute and self._accept(".") else ""
        parts = [self._kind("identifier").text]
        while self._accept("."):
            parts.append(self._kind("identifier").text)
        return prefix + ".".join(parts)

    def _integer(self, *, signed: bool = False) -> int:
        sign = -1 if signed and self._accept("-") else 1
        token = self._kind("integer")
        base = 16 if token.text.lower().startswith("0x") else 8 if token.text.startswith("0") else 10
        try:
            return sign * int(token.text, base)
        except ValueError as error:
            raise token.error("invalid integer literal") from error

    def _option_name(self) -> str:
        if self._accept("("):
            name = "(" + self._name(absolute=True) + ")"
            self._expect(")")
            if self._accept("."):
                name += "." + self._name()
            return name
        return self._name()

    def _option_value(self, ends: set[str]) -> list[str]:
        parts = []
        stack = []
        closing = {"{": "}", "[": "]", "(": ")", "<": ">"}
        while stack or self.current.text not in ends:
            token = self._advance()
            if token.text in closing:
                stack.append(closing[token.text])
            elif token.text in closing.values():
                if not stack or stack.pop() != token.text:
                    raise token.error("unbalanced option value")
            parts.append(token.text)
        if not parts:
            raise self.current.error("expected option value")
        return parts

    @staticmethod
    def _boolean(parts: list[str], token: Token) -> bool:
        if parts not in (["true"], ["false"]):
            raise token.error("expected a boolean option value")
        return parts == ["true"]

    def _reserved(self, reserved: Reserved, low: int, high: int):
        if self.current.kind == "string":
            while True:
                token = self._kind("string")
                name = token.text[1:-1]
                if not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", name) or name in reserved.names:
                    raise token.error("invalid or duplicate reserved name")
                reserved.names.add(name)
                if not self._accept(","):
                    break
        else:
            while True:
                token = self.current
                start = self._integer(signed=low < 0)
                end = start
                if self._accept("to"):
                    end = high if self._accept("max") else self._integer(signed=low < 0)
                if not low <= start <= end <= high or any(
                    start <= last and first <= end for first, last in reserved.ranges
                ):
                    raise token.error("invalid or overlapping reserved range")
                reserved.ranges.append((start, end))
                if not self._accept(","):
                    break
        self._expect(";")

    def _option(self) -> tuple[str, list[str]]:
        name = self._option_name()
        self._expect("=")
        parts = self._option_value({";"})
        self._expect(";")
        return name, parts

    def _field_options(self) -> dict[str, list[str]]:
        values = {}
        if self._accept("["):
            while True:
                token = self.current
                name = self._option_name()
                self._expect("=")
                if name in values:
                    raise token.error(f"duplicate option {name!r}")
                values[name] = self._option_value({",", "]"})
                if not self._accept(","):
                    break
            self._expect("]")
        return values

    def _symbol(self, scope: tuple[str, ...], token: Token):
        path = (*scope, token.text)
        if path in self.symbols:
            raise token.error(f"duplicate declaration {token.text!r}")
        self.symbols.add(path)

    def _declare(self, declaration: Message | Enum):
        self._symbol(declaration.path[:-1], declaration.location)
        self.schema.types[declaration.path] = declaration

    def _enum(self, parent: tuple[str, ...]):
        token = self._kind("identifier")
        enum = Enum((*parent, token.text), token)
        self._declare(enum)
        self._expect("{")
        reserved = Reserved()
        locations = {}
        allow_alias = False
        while not self._accept("}"):
            if self._accept(";"):
                continue
            if self._accept("option"):
                at = self.current
                name, value = self._option()
                if name == "allow_alias":
                    allow_alias = self._boolean(value, at)
            elif self._accept("reserved"):
                self._reserved(reserved, INT32_MIN, INT32_MAX)
            else:
                item = self._kind("identifier")
                self._expect("=")
                number = self._integer(signed=True)
                if item.text in enum.values or not INT32_MIN <= number <= INT32_MAX:
                    raise item.error("duplicate enum name or out-of-range enum value")
                # Protobuf puts enum values in the enum's enclosing scope.
                self._symbol(parent, item)
                enum.values[item.text] = number
                locations[item.text] = item
                self._field_options()
                self._expect(";")
        if next(iter(enum.values.values()), None) != 0:
            raise token.error("the first proto3 enum value must be zero")
        if not allow_alias and len(set(enum.values.values())) != len(enum.values):
            raise token.error("enum value aliases require allow_alias = true")
        for name, number in enum.values.items():
            reserved.check(name, number, locations[name])

    def _field(self, oneof: str = "") -> Field:
        label = ""
        if self.current.text in {"optional", "repeated", "required"}:
            qualifier = self._advance()
            label = qualifier.text
            if oneof or label == "required":
                raise qualifier.error(f"invalid field label {label!r}")
        map_key = ""
        if self.current.text == "map":
            if label or oneof:
                raise self.current.error("map fields cannot have a label or belong to a oneof")
            self._advance()
            self._expect("<")
            key = self._kind("identifier")
            if key.text not in MAP_KEYS:
                raise key.error("invalid map key type")
            map_key = key.text
            self._expect(",")
            type_name = self._name(absolute=True)
            self._expect(">")
        else:
            type_name = self._name(absolute=True)
        token = self._kind("identifier")
        self._expect("=")
        number = self._integer()
        if not 1 <= number <= MAX_FIELD_NUMBER or 19000 <= number <= 19999:
            raise token.error(f"invalid field number {number}")
        options = self._field_options()
        self._expect(";")
        if "default" in options:
            raise token.error("proto3 does not allow explicit default values")
        packed = self._boolean(options["packed"], token) if "packed" in options else None
        return Field(token.text, type_name, number, token, label, oneof, map_key, packed)

    def _oneof(self, message: Message):
        token = self._kind("identifier")
        if token.text in message.oneofs:
            raise token.error(f"duplicate oneof {token.text!r}")
        self._symbol(message.path, token)
        message.oneofs.add(token.text)
        self._expect("{")
        count = len(message.fields)
        while not self._accept("}"):
            if self._accept(";"):
                continue
            if self._accept("option"):
                self._option()
            else:
                message.fields.append(self._field(token.text))
        if len(message.fields) == count:
            raise token.error("oneof must have at least one field")

    def _message(self, parent: tuple[str, ...]):
        token = self._kind("identifier")
        message = Message((*parent, token.text), token)
        self._declare(message)
        self._expect("{")
        reserved = Reserved()
        while not self._accept("}"):
            if self._accept(";"):
                continue
            if self._accept("message"):
                self._message(message.path)
            elif self._accept("enum"):
                self._enum(message.path)
            elif self._accept("oneof"):
                self._oneof(message)
            elif self._accept("reserved"):
                self._reserved(reserved, 1, MAX_FIELD_NUMBER)
            elif self._accept("option"):
                self._option()
            else:
                message.fields.append(self._field())
        names = set(message.oneofs)
        numbers = set()
        for item in message.fields:
            reserved.check(item.name, item.number, item.location)
            if item.name in names or item.number in numbers:
                raise item.location.error(f"duplicate field name or number for {item.name!r}")
            self._symbol(message.path, item.location)
            names.add(item.name)
            numbers.add(item.number)

    def parse(self) -> Schema:
        self._expect("syntax")
        self._expect("=")
        syntax = self._kind("string")
        if syntax.text[1:-1] != "proto3":
            raise syntax.error("expected proto3 syntax")
        self._expect(";")
        while self.current.kind != "eof":
            if self._accept(";"):
                continue
            if self._accept("package"):
                if self.schema.package:
                    raise self.current.error("duplicate package declaration")
                self.schema.package = tuple(self._name().split("."))
                self._expect(";")
            elif self._accept("message"):
                self._message(())
            elif self._accept("enum"):
                self._enum(())
            elif self._accept("option"):
                self._option()
            else:
                raise self.current.error(f"unsupported declaration {self.current.text!r}")
        for declaration in self.schema.types.values():
            if isinstance(declaration, Message):
                for item in declaration.fields:
                    item.type = self.schema.resolve(item.type_name, declaration.path, item.location)
                    if item.packed_option is not None and not item.packable:
                        raise item.location.error("packed requires a repeated numeric, bool, or enum field")
                declaration.fields.sort(key=lambda item: item.number)
        return self.schema


def parse(source: str) -> Schema:
    return Parser(source).parse()
