#!/usr/bin/env python3
"""Independent HTTP/2 + HPACK + protobuf gRPC interop driver for DWU 172.

The driver launches the Keel server peer and speaks HTTP/2 directly with the
Python standard library. It deliberately does not import the Keel transport or
any Python HTTP/2 package.
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import urllib.parse
from dataclasses import dataclass
from pathlib import Path


SUITE = Path(__file__).resolve().parent
REPO = Path(__file__).resolve().parents[3]
FIXTURE_PATH = REPO / "contracts/data-protocols/grpc/fixtures/interop.json"

PREFACE = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
FRAME_HEADER_BYTES = 9
MAX_FRAME_BYTES = 16_777_215
MAX_HEADER_BLOCK = 65_536
MAX_MESSAGE_BYTES = 4_194_304

FRAME_DATA = 0
FRAME_HEADERS = 1
FRAME_PRIORITY = 2
FRAME_RST_STREAM = 3
FRAME_SETTINGS = 4
FRAME_PUSH_PROMISE = 5
FRAME_PING = 6
FRAME_GOAWAY = 7
FRAME_WINDOW_UPDATE = 8
FRAME_CONTINUATION = 9

FLAG_END_STREAM = 0x1
FLAG_ACK = 0x1
FLAG_END_HEADERS = 0x4
FLAG_PADDED = 0x8
FLAG_PRIORITY = 0x20

SETTINGS_INITIAL_WINDOW_SIZE = 4
SETTINGS_MAX_FRAME_SIZE = 5

UNARY = "/keel.contracts.data.v1.InteropService/Unary"
SERVER_STREAM = "/keel.contracts.data.v1.InteropService/ServerStream"
CLIENT_STREAM = "/keel.contracts.data.v1.InteropService/ClientStream"
BIDI_STREAM = "/keel.contracts.data.v1.InteropService/BidiStream"
BLOCKED_SEND = "/keel.contracts.data.v1.InteropService/BlockedSend"
SLOW = "/keel.contracts.data.v1.InteropService/Slow"
CANCELLABLE = "/keel.contracts.data.v1.InteropService/Cancellable"

RST_CANCEL = 8
INTEROP_CONNECTIONS = 13


class InteropFailure(Exception):
    pass


class ReadTimeout(Exception):
    pass


class PeerClosed(Exception):
    pass


class StreamReset(Exception):
    def __init__(self, code: int) -> None:
        super().__init__(f"peer reset stream with HTTP/2 code {code}")
        self.code = code


def require(condition: bool, message: str) -> None:
    if not condition:
        raise InteropFailure(message)


# RFC 7541 Appendix A.
HPACK_STATIC_TABLE: tuple[tuple[str, str], ...] = (
    ("", ""),
    (":authority", ""),
    (":method", "GET"),
    (":method", "POST"),
    (":path", "/"),
    (":path", "/index.html"),
    (":scheme", "http"),
    (":scheme", "https"),
    (":status", "200"),
    (":status", "204"),
    (":status", "206"),
    (":status", "304"),
    (":status", "400"),
    (":status", "404"),
    (":status", "500"),
    ("accept-charset", ""),
    ("accept-encoding", "gzip, deflate"),
    ("accept-language", ""),
    ("accept-ranges", ""),
    ("accept", ""),
    ("access-control-allow-origin", ""),
    ("age", ""),
    ("allow", ""),
    ("authorization", ""),
    ("cache-control", ""),
    ("content-disposition", ""),
    ("content-encoding", ""),
    ("content-language", ""),
    ("content-length", ""),
    ("content-location", ""),
    ("content-range", ""),
    ("content-type", ""),
    ("cookie", ""),
    ("date", ""),
    ("etag", ""),
    ("expect", ""),
    ("expires", ""),
    ("from", ""),
    ("host", ""),
    ("if-match", ""),
    ("if-modified-since", ""),
    ("if-none-match", ""),
    ("if-range", ""),
    ("if-unmodified-since", ""),
    ("last-modified", ""),
    ("link", ""),
    ("location", ""),
    ("max-forwards", ""),
    ("proxy-authenticate", ""),
    ("proxy-authorization", ""),
    ("range", ""),
    ("referer", ""),
    ("refresh", ""),
    ("retry-after", ""),
    ("server", ""),
    ("set-cookie", ""),
    ("strict-transport-security", ""),
    ("transfer-encoding", ""),
    ("user-agent", ""),
    ("vary", ""),
    ("via", ""),
    ("www-authenticate", ""),
)

HPACK_EXACT: dict[tuple[str, str], int] = {}
HPACK_NAME: dict[str, int] = {}
for _index, (_name, _value) in enumerate(HPACK_STATIC_TABLE):
    if _index == 0:
        continue
    HPACK_EXACT.setdefault((_name, _value), _index)
    HPACK_NAME.setdefault(_name, _index)


def hpack_integer(value: int, prefix_bits: int, first: int = 0) -> bytes:
    if value < 0:
        raise InteropFailure("negative HPACK integer")
    mask = (1 << prefix_bits) - 1
    if value < mask:
        return bytes((first | value,))
    out = bytearray((first | mask,))
    remaining = value - mask
    while remaining >= 128:
        out.append((remaining & 0x7F) | 0x80)
        remaining >>= 7
    out.append(remaining)
    return bytes(out)


def hpack_string(value: str) -> bytes:
    raw = value.encode("ascii")
    return hpack_integer(len(raw), 7) + raw


def hpack_encode(headers: list[tuple[str, str]]) -> bytes:
    out = bytearray()
    for name, value in headers:
        exact = HPACK_EXACT.get((name, value))
        if exact is not None:
            out.extend(hpack_integer(exact, 7, 0x80))
            continue
        name_index = HPACK_NAME.get(name, 0)
        out.extend(hpack_integer(name_index, 4, 0x00))
        if name_index == 0:
            out.extend(hpack_string(name))
        out.extend(hpack_string(value))
    return bytes(out)


def hpack_read_integer(data: bytes, position: int, prefix_bits: int) -> tuple[int, int]:
    if position >= len(data):
        raise InteropFailure("truncated HPACK integer")
    mask = (1 << prefix_bits) - 1
    value = data[position] & mask
    position += 1
    if value < mask:
        return value, position
    shift = 0
    while True:
        if position >= len(data) or shift >= 63:
            raise InteropFailure("invalid HPACK integer")
        byte = data[position]
        position += 1
        value += (byte & 0x7F) << shift
        if (byte & 0x80) == 0:
            return value, position
        shift += 7


def hpack_read_string(data: bytes, position: int) -> tuple[str, int]:
    if position >= len(data):
        raise InteropFailure("truncated HPACK string")
    huffman = (data[position] & 0x80) != 0
    size, position = hpack_read_integer(data, position, 7)
    end = position + size
    if end > len(data):
        raise InteropFailure("HPACK string exceeds header block")
    raw = data[position:end]
    if huffman:
        raise InteropFailure("Huffman HPACK input is not expected from the Keel peer")
    try:
        return raw.decode("ascii"), end
    except UnicodeDecodeError as error:
        raise InteropFailure("non-ASCII HPACK field") from error


class HpackDecoder:
    def __init__(self) -> None:
        self.dynamic: list[tuple[str, str]] = []
        self.max_size = 4096
        self.size = 0

    def _evict(self) -> None:
        while self.size > self.max_size and self.dynamic:
            name, value = self.dynamic.pop()
            self.size -= len(name.encode("ascii")) + len(value.encode("ascii")) + 32

    def _resize(self, size: int) -> None:
        if size < 0 or size > 4096:
            raise InteropFailure("invalid HPACK dynamic table size")
        self.max_size = size
        self._evict()

    def _lookup(self, index: int) -> tuple[str, str]:
        if 1 <= index < len(HPACK_STATIC_TABLE):
            return HPACK_STATIC_TABLE[index]
        dynamic_index = index - len(HPACK_STATIC_TABLE)
        if 0 <= dynamic_index < len(self.dynamic):
            return self.dynamic[dynamic_index]
        raise InteropFailure(f"invalid HPACK index {index}")

    def _insert(self, name: str, value: str) -> None:
        cost = len(name.encode("ascii")) + len(value.encode("ascii")) + 32
        if cost > self.max_size:
            self.dynamic.clear()
            self.size = 0
            return
        self._evict()
        self.dynamic.insert(0, (name, value))
        self.size += cost
        self._evict()

    def decode(self, block: bytes) -> list[tuple[str, str]]:
        if len(block) > MAX_HEADER_BLOCK:
            raise InteropFailure("response header block exceeds limit")
        headers: list[tuple[str, str]] = []
        position = 0
        while position < len(block):
            first = block[position]
            if first & 0x80:
                index, position = hpack_read_integer(block, position, 7)
                headers.append(self._lookup(index))
            elif (first & 0xE0) == 0x20:
                size, position = hpack_read_integer(block, position, 5)
                self._resize(size)
            else:
                incremental = (first & 0x40) != 0
                name_index, position = hpack_read_integer(
                    block, position, 6 if incremental else 4
                )
                if name_index == 0:
                    name, position = hpack_read_string(block, position)
                else:
                    name = self._lookup(name_index)[0]
                value, position = hpack_read_string(block, position)
                if incremental:
                    self._insert(name, value)
                headers.append((name, value))
        return headers


def recv_exact(sock: socket.socket, size: int, deadline: float) -> bytes:
    out = bytearray()
    while len(out) < size:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise ReadTimeout("socket read deadline expired")
        sock.settimeout(remaining)
        try:
            chunk = sock.recv(size - len(out))
        except socket.timeout as error:
            raise ReadTimeout("socket read timed out") from error
        if not chunk:
            raise PeerClosed("peer closed the connection")
        out.extend(chunk)
    return bytes(out)


@dataclass
class Frame:
    kind: int
    flags: int
    stream_id: int
    payload: bytes


class Http2Client:
    def __init__(self, sock: socket.socket, initial_stream_window: int) -> None:
        self.sock = sock
        self.initial_stream_window = initial_stream_window
        self.peer_initial_window = 65_535
        self.peer_max_frame = 16_384
        self.send_connection_window = 65_535
        self.send_stream_window = 65_535
        self.recv_connection_window = 65_535
        self.recv_stream_window = initial_stream_window
        self.stream_id = 0
        self.hpack = HpackDecoder()
        self.window_updates: list[tuple[int, int]] = []
        self.closed = False

    @classmethod
    def connect(
        cls, port: int, initial_stream_window: int = 65_535
    ) -> "Http2Client":
        sock = socket.create_connection(("127.0.0.1", port), timeout=3.0)
        client = cls(sock, initial_stream_window)
        try:
            client._handshake()
        except BaseException:
            client.close()
            raise
        return client

    def _send_frame(self, kind: int, flags: int, stream_id: int, payload: bytes) -> None:
        if self.closed:
            raise PeerClosed("HTTP/2 client is closed")
        if len(payload) > MAX_FRAME_BYTES:
            raise InteropFailure("outbound HTTP/2 frame is too large")
        header = (
            len(payload).to_bytes(3, "big")
            + bytes((kind, flags))
            + struct.pack(">I", stream_id & 0x7FFFFFFF)
        )
        self.sock.sendall(header + payload)

    def _send_settings(self) -> None:
        payload = struct.pack(
            ">HI",
            SETTINGS_INITIAL_WINDOW_SIZE,
            self.initial_stream_window,
        )
        self._send_frame(FRAME_SETTINGS, 0, 0, payload)

    def _apply_peer_settings(self, payload: bytes) -> None:
        if len(payload) % 6 != 0:
            raise InteropFailure("invalid SETTINGS payload")
        for offset in range(0, len(payload), 6):
            identifier, value = struct.unpack(">HI", payload[offset : offset + 6])
            if identifier == SETTINGS_INITIAL_WINDOW_SIZE:
                if value > 0x7FFFFFFF:
                    raise InteropFailure("peer initial window exceeds HTTP/2 range")
                self.send_stream_window += value - self.peer_initial_window
                self.peer_initial_window = value
                if self.send_stream_window > 0x7FFFFFFF:
                    raise InteropFailure("peer initial window overflow")
            elif identifier == SETTINGS_MAX_FRAME_SIZE:
                if value < 16_384 or value > 16_777_215:
                    raise InteropFailure("invalid peer max frame size")
                self.peer_max_frame = value

    def _apply_window_update(self, stream_id: int, payload: bytes) -> None:
        if len(payload) != 4:
            raise InteropFailure("invalid WINDOW_UPDATE payload")
        increment = struct.unpack(">I", payload)[0] & 0x7FFFFFFF
        if increment == 0:
            raise InteropFailure("zero WINDOW_UPDATE increment")
        if stream_id == 0:
            if self.send_connection_window > 0x7FFFFFFF - increment:
                raise InteropFailure("connection send window overflow")
            self.send_connection_window += increment
        elif stream_id == self.stream_id:
            if self.send_stream_window > 0x7FFFFFFF - increment:
                raise InteropFailure("stream send window overflow")
            self.send_stream_window += increment
        self.window_updates.append((stream_id, increment))

    def _read_frame(self, deadline: float) -> Frame:
        header = recv_exact(self.sock, FRAME_HEADER_BYTES, deadline)
        size = int.from_bytes(header[0:3], "big")
        if size > MAX_FRAME_BYTES:
            raise InteropFailure("inbound HTTP/2 frame is too large")
        payload = recv_exact(self.sock, size, deadline)
        return Frame(
            kind=header[3],
            flags=header[4],
            stream_id=int.from_bytes(header[5:9], "big") & 0x7FFFFFFF,
            payload=payload,
        )

    def _handshake(self) -> None:
        deadline = time.monotonic() + 5.0
        self.sock.sendall(PREFACE)
        self._send_settings()
        received_settings = False
        while not received_settings:
            frame = self._read_frame(deadline)
            if frame.kind == FRAME_SETTINGS:
                if frame.flags & FLAG_ACK:
                    continue
                self._apply_peer_settings(frame.payload)
                self._send_frame(FRAME_SETTINGS, FLAG_ACK, 0, b"")
                received_settings = True
            elif frame.kind == FRAME_WINDOW_UPDATE:
                self._apply_window_update(frame.stream_id, frame.payload)
            elif frame.kind == FRAME_PING:
                if not frame.flags & FLAG_ACK:
                    self._send_frame(FRAME_PING, FLAG_ACK, 0, frame.payload)
            elif frame.kind == FRAME_GOAWAY:
                raise PeerClosed("peer sent GOAWAY during handshake")
            else:
                raise InteropFailure(
                    f"unexpected HTTP/2 frame {frame.kind} during handshake"
                )

    def send_headers(self, headers: list[tuple[str, str]]) -> None:
        if self.stream_id != 0:
            raise InteropFailure("HTTP/2 client supports one stream per connection")
        self.stream_id = 1
        self.send_stream_window = self.peer_initial_window
        block = hpack_encode(headers)
        if len(block) > MAX_HEADER_BLOCK or len(block) > self.peer_max_frame:
            raise InteropFailure("request header block exceeds peer limits")
        self._send_frame(FRAME_HEADERS, FLAG_END_HEADERS, self.stream_id, block)

    def send_data(self, data: bytes, end_stream: bool = False) -> None:
        if self.stream_id == 0:
            raise InteropFailure("DATA before request headers")
        if not data:
            if end_stream:
                self._send_frame(FRAME_DATA, FLAG_END_STREAM, self.stream_id, b"")
            return
        offset = 0
        while offset < len(data):
            available = min(
                self.send_connection_window,
                self.send_stream_window,
                self.peer_max_frame,
            )
            if available <= 0:
                raise InteropFailure("request flow-control window exhausted")
            size = min(available, len(data) - offset)
            final = offset + size == len(data)
            flags = FLAG_END_STREAM if end_stream and final else 0
            self._send_frame(
                FRAME_DATA,
                flags,
                self.stream_id,
                data[offset : offset + size],
            )
            self.send_connection_window -= size
            self.send_stream_window -= size
            offset += size

    def close_send(self) -> None:
        self.send_data(b"", end_stream=True)

    def send_reset(self, code: int) -> None:
        if self.stream_id == 0:
            raise InteropFailure("RST_STREAM before request headers")
        self._send_frame(
            FRAME_RST_STREAM,
            0,
            self.stream_id,
            struct.pack(">I", code),
        )

    def grant_stream_window(self, increment: int) -> None:
        if increment <= 0 or self.recv_stream_window > 0x7FFFFFFF - increment:
            raise InteropFailure("invalid receive stream window increment")
        self._send_frame(
            FRAME_WINDOW_UPDATE,
            0,
            self.stream_id,
            struct.pack(">I", increment),
        )
        self.recv_stream_window += increment

    def _strip_padding(self, frame: Frame) -> bytes:
        payload = frame.payload
        if not frame.flags & FLAG_PADDED:
            return payload
        if not payload:
            raise InteropFailure("padded frame lacks pad length")
        padding = payload[0]
        if padding + 1 > len(payload):
            raise InteropFailure("invalid frame padding")
        return payload[1 : len(payload) - padding]

    def _read_header_block(self, first: Frame, deadline: float) -> bytes:
        block = bytearray(self._strip_padding(first))
        if first.flags & FLAG_PRIORITY:
            if len(block) < 5:
                raise InteropFailure("HEADERS priority section is truncated")
            del block[:5]
        ended = (first.flags & FLAG_END_HEADERS) != 0
        while not ended:
            frame = self._read_frame(deadline)
            if (
                frame.kind != FRAME_CONTINUATION
                or frame.stream_id != first.stream_id
            ):
                raise InteropFailure("expected CONTINUATION frame")
            block.extend(frame.payload)
            if len(block) > MAX_HEADER_BLOCK:
                raise InteropFailure("response header block exceeds limit")
            ended = (frame.flags & FLAG_END_HEADERS) != 0
        return bytes(block)

    def _account_received_data(self, data: bytes) -> None:
        size = len(data)
        if size > self.recv_connection_window or size > self.recv_stream_window:
            raise InteropFailure("peer exceeded the advertised receive window")
        self.recv_connection_window -= size
        self.recv_stream_window -= size

    def read_stream_event(self, deadline: float):
        while True:
            frame = self._read_frame(deadline)
            if frame.kind == FRAME_DATA:
                if frame.stream_id != self.stream_id:
                    raise InteropFailure("DATA on an unexpected stream")
                data = self._strip_padding(frame)
                self._account_received_data(data)
                return ("data", data, (frame.flags & FLAG_END_STREAM) != 0)
            if frame.kind == FRAME_HEADERS:
                if self.stream_id == 0:
                    self.stream_id = frame.stream_id
                if frame.stream_id != self.stream_id:
                    raise InteropFailure("HEADERS on an unexpected stream")
                end_stream = (frame.flags & FLAG_END_STREAM) != 0
                block = self._read_header_block(frame, deadline)
                return ("headers", self.hpack.decode(block), end_stream)
            if frame.kind == FRAME_SETTINGS:
                if not frame.flags & FLAG_ACK:
                    self._apply_peer_settings(frame.payload)
                    self._send_frame(FRAME_SETTINGS, FLAG_ACK, 0, b"")
                continue
            if frame.kind == FRAME_WINDOW_UPDATE:
                self._apply_window_update(frame.stream_id, frame.payload)
                continue
            if frame.kind == FRAME_PING:
                if not frame.flags & FLAG_ACK:
                    self._send_frame(FRAME_PING, FLAG_ACK, 0, frame.payload)
                continue
            if frame.kind == FRAME_PRIORITY:
                continue
            if frame.kind == FRAME_RST_STREAM:
                if len(frame.payload) != 4:
                    raise InteropFailure("invalid RST_STREAM payload")
                return ("reset", struct.unpack(">I", frame.payload)[0], True)
            if frame.kind == FRAME_GOAWAY:
                return ("closed", None, True)
            if frame.kind == FRAME_PUSH_PROMISE:
                raise InteropFailure("unexpected PUSH_PROMISE")
            raise InteropFailure(f"unexpected HTTP/2 frame {frame.kind}")

    def close(self) -> None:
        if self.closed:
            return
        self.closed = True
        try:
            self.sock.close()
        except OSError:
            pass


def grpc_frame(payload: bytes) -> bytes:
    if len(payload) > MAX_MESSAGE_BYTES:
        raise InteropFailure("request protobuf exceeds max message size")
    return b"\x00" + struct.pack(">I", len(payload)) + payload


def take_grpc_messages(buffer: bytearray) -> list[bytes]:
    messages: list[bytes] = []
    while len(buffer) >= 5:
        compressed = buffer[0]
        size = int.from_bytes(buffer[1:5], "big")
        if size > MAX_MESSAGE_BYTES:
            raise InteropFailure("response message exceeds max message size")
        if len(buffer) < 5 + size:
            break
        if compressed != 0:
            raise InteropFailure("compressed gRPC response is not supported")
        messages.append(bytes(buffer[5 : 5 + size]))
        del buffer[: 5 + size]
    return messages


def header_values(headers: list[tuple[str, str]], name: str) -> list[str]:
    return [value for header_name, value in headers if header_name == name]


def single_header(
    headers: list[tuple[str, str]], name: str, required: bool = True
) -> str:
    values = header_values(headers, name)
    if len(values) > 1:
        raise InteropFailure(f"duplicate {name} header")
    if not values:
        if required:
            raise InteropFailure(f"missing {name} header")
        return ""
    return values[0]


def decode_grpc_status(headers: list[tuple[str, str]]) -> int:
    value = single_header(headers, "grpc-status")
    if not value.isdigit():
        raise InteropFailure("grpc-status must contain decimal digits")
    code = int(value, 10)
    return code if 0 <= code <= 16 else 2


def decode_grpc_message(headers: list[tuple[str, str]]) -> str:
    value = single_header(headers, "grpc-message", required=False)
    try:
        return urllib.parse.unquote_to_bytes(value).decode("utf-8")
    except UnicodeDecodeError as error:
        raise InteropFailure("grpc-message is not valid UTF-8") from error


def validate_initial_headers(headers: list[tuple[str, str]]) -> None:
    if single_header(headers, ":status") != "200":
        raise InteropFailure("gRPC response did not use HTTP 200")
    content_type = single_header(headers, "content-type")
    if content_type not in ("application/grpc", "application/grpc+proto"):
        raise InteropFailure(f"unexpected response content-type {content_type!r}")


@dataclass
class GrpcResponse:
    headers: list[tuple[str, str]] | None
    messages: list[bytes]
    trailers: list[tuple[str, str]]
    trailers_only: bool

    @property
    def status(self) -> int:
        return decode_grpc_status(self.trailers)

    @property
    def message(self) -> str:
        return decode_grpc_message(self.trailers)


class ResponseReader:
    def __init__(self, client: Http2Client) -> None:
        self.client = client
        self.headers: list[tuple[str, str]] | None = None
        self.trailers: list[tuple[str, str]] | None = None
        self.trailers_only = False
        self.terminal = False
        self.buffer = bytearray()
        self.pending: list[bytes] = []

    def _advance(self, deadline: float) -> None:
        kind, value, end_stream = self.client.read_stream_event(deadline)
        if kind == "headers":
            headers: list[tuple[str, str]] = value
            if self.headers is None:
                if header_values(headers, "grpc-status"):
                    require(end_stream, "trailers-only response must end the stream")
                    require(
                        single_header(headers, ":status") == "200",
                        "trailers-only gRPC response did not use HTTP 200",
                    )
                    self.trailers = headers
                    self.trailers_only = True
                    self.terminal = True
                    decode_grpc_status(headers)
                    return
                validate_initial_headers(headers)
                require(not end_stream, "response ended without grpc-status")
                self.headers = headers
                return
            require(self.trailers is None, "received multiple trailer blocks")
            require(end_stream, "response trailers must end the stream")
            require(
                bool(header_values(headers, "grpc-status")),
                "terminal response headers are missing grpc-status",
            )
            self.trailers = headers
            self.terminal = True
            decode_grpc_status(headers)
            return
        if kind == "data":
            data: bytes = value
            self.buffer.extend(data)
            self.pending.extend(take_grpc_messages(self.buffer))
            if end_stream:
                if self.buffer:
                    raise InteropFailure("response ended with a partial gRPC frame")
                raise InteropFailure("response DATA ended without grpc-status")
            return
        if kind == "reset":
            raise StreamReset(value)
        raise PeerClosed("peer closed before terminal gRPC trailers")

    def recv_message(self, deadline: float | None = None) -> bytes | None:
        if deadline is None:
            deadline = time.monotonic() + 5.0
        while not self.pending and not self.terminal:
            self._advance(deadline)
        if self.pending:
            return self.pending.pop(0)
        return None

    def finish(self, deadline: float | None = None) -> GrpcResponse:
        if deadline is None:
            deadline = time.monotonic() + 5.0
        messages: list[bytes] = []
        while True:
            message = self.recv_message(deadline)
            if message is None:
                break
            messages.append(message)
        require(self.trailers is not None, "response has no terminal trailers")
        return GrpcResponse(
            headers=self.headers,
            messages=messages,
            trailers=self.trailers,
            trailers_only=self.trailers_only,
        )


def read_grpc_response(
    client: Http2Client, timeout: float = 5.0
) -> GrpcResponse:
    return ResponseReader(client).finish(time.monotonic() + timeout)


def encode_varint(value: int) -> bytes:
    if value < 0:
        raise InteropFailure("negative protobuf varint")
    out = bytearray()
    while value >= 0x80:
        out.append((value & 0x7F) | 0x80)
        value >>= 7
    out.append(value)
    return bytes(out)


def encode_request(text: str, sequence: int) -> bytes:
    raw = text.encode("utf-8")
    out = bytearray()
    if raw:
        out.append(0x0A)
        out.extend(encode_varint(len(raw)))
        out.extend(raw)
    if sequence != 0:
        out.append(0x10)
        out.extend(encode_varint(sequence))
    return bytes(out)


def read_varint(data: bytes, position: int) -> tuple[int, int]:
    value = 0
    shift = 0
    while True:
        if position >= len(data) or shift >= 70:
            raise InteropFailure("truncated or oversized protobuf varint")
        byte = data[position]
        position += 1
        value |= (byte & 0x7F) << shift
        if not byte & 0x80:
            return value, position
        shift += 7


def decode_echo_response(payload: bytes) -> tuple[str, int, int]:
    position = 0
    text = ""
    sequence = 0
    delivered = 0
    while position < len(payload):
        tag, position = read_varint(payload, position)
        field = tag >> 3
        wire_type = tag & 7
        if wire_type == 0:
            value, position = read_varint(payload, position)
            if field == 2:
                sequence = value
            elif field == 3:
                delivered = value
        elif wire_type == 2:
            size, position = read_varint(payload, position)
            end = position + size
            if end > len(payload):
                raise InteropFailure("protobuf string exceeds response")
            if field == 1:
                try:
                    text = payload[position:end].decode("utf-8")
                except UnicodeDecodeError as error:
                    raise InteropFailure("EchoResponse.text is not UTF-8") from error
            position = end
        else:
            raise InteropFailure(f"unsupported protobuf wire type {wire_type}")
    return text, sequence, delivered


def request_headers(
    port: int,
    path: str,
    timeout: str,
    extra: list[tuple[str, str]] | None = None,
) -> list[tuple[str, str]]:
    headers = [
        (":method", "POST"),
        (":scheme", "http"),
        (":path", path),
        (":authority", f"127.0.0.1:{port}"),
        ("content-type", "application/grpc+proto"),
        ("te", "trailers"),
        ("grpc-timeout", timeout),
    ]
    if extra:
        headers.extend(extra)
    return headers


def scenario(fixtures: dict, scenario_id: str) -> dict:
    for item in fixtures["scenarios"]:
        if item["id"] == scenario_id:
            return item
    raise InteropFailure(f"fixture scenario {scenario_id!r} is missing")


PEER_METADATA = [("x-peer", "python"), ("x-peer-bin", "AAEC")]


def test_unary(port: int, fixtures: dict) -> None:
    fixture = scenario(fixtures, "unary-ok")
    request = bytes.fromhex(fixture["client_messages"][0]["payload_hex"])
    expected = bytes.fromhex(fixture["server_messages"][0]["payload_hex"])
    client = Http2Client.connect(port)
    try:
        client.send_headers(
            request_headers(port, UNARY, "5S", PEER_METADATA)
        )
        client.send_data(grpc_frame(request))
        client.close_send()
        response = read_grpc_response(client)
        require(not response.trailers_only, "unary response is not trailers-only")
        require(response.status == 0, "unary response status is not OK")
        require(response.messages == [expected], "unary response payload mismatch")
        require(
            decode_echo_response(response.messages[0]) == ("hello", 1, 1),
            "unary response protobuf fields mismatch",
        )
    finally:
        client.close()


def test_trailers_only(port: int, fixtures: dict) -> None:
    fixture = scenario(fixtures, "unary-not-found")
    request = bytes.fromhex(fixture["client_messages"][0]["payload_hex"])
    client = Http2Client.connect(port)
    try:
        client.send_headers(
            request_headers(port, UNARY, "5S", PEER_METADATA)
        )
        client.send_data(grpc_frame(request))
        client.close_send()
        response = read_grpc_response(client)
        require(response.trailers_only, "missing response is not trailers-only")
        require(response.headers is None, "trailers-only response exposed headers")
        require(response.messages == [], "trailers-only response carried a message")
        require(response.status == 5, "trailers-only status is not NOT_FOUND")
        require(
            single_header(response.trailers, "grpc-message")
            == fixture["events"][2]["grpc_message"],
            "trailers-only grpc-message is not percent-encoded canonically",
        )
        require(
            response.message == "record not found",
            "trailers-only grpc-message did not decode",
        )
    finally:
        client.close()


def test_server_streaming(port: int, fixtures: dict) -> None:
    fixture = scenario(fixtures, "server-streaming")
    request = bytes.fromhex(fixture["client_messages"][0]["payload_hex"])
    expected = [
        bytes.fromhex(message["payload_hex"])
        for message in fixture["server_messages"]
    ]
    client = Http2Client.connect(port)
    try:
        client.send_headers(request_headers(port, SERVER_STREAM, "5S"))
        client.send_data(grpc_frame(request))
        client.close_send()
        response = read_grpc_response(client)
        require(response.status == 0, "server-streaming status is not OK")
        require(
            response.messages == expected,
            "server-streaming payloads mismatch: "
            f"actual={[message.hex() for message in response.messages]} "
            f"expected={[message.hex() for message in expected]}",
        )
        decoded = [decode_echo_response(message) for message in response.messages]
        require(
            decoded
            == [
                ("part-0", 1, 1),
                ("part-1", 2, 2),
                ("part-2", 3, 3),
            ],
            "server-streaming protobuf fields mismatch",
        )
    finally:
        client.close()


def test_client_streaming(port: int, fixtures: dict) -> None:
    fixture = scenario(fixtures, "client-streaming")
    messages = [
        bytes.fromhex(message["payload_hex"])
        for message in fixture["client_messages"]
    ]
    client = Http2Client.connect(port)
    try:
        client.send_headers(request_headers(port, CLIENT_STREAM, "5S"))
        client.send_data(grpc_frame(messages[0]) + grpc_frame(messages[1]))
        client.send_data(grpc_frame(messages[2]))
        client.close_send()
        response = read_grpc_response(client)
        require(response.status == 0, "client-streaming status is not OK")
        require(len(response.messages) == 1, "client-streaming response count")
        require(
            decode_echo_response(response.messages[0]) == ("accepted", 0, 3),
            "client-streaming response fields mismatch",
        )
    finally:
        client.close()


def check_truncated_request(port: int, data: bytes) -> None:
    client = Http2Client.connect(port)
    try:
        client.send_headers(request_headers(port, CLIENT_STREAM, "5S"))
        client.send_data(data, end_stream=True)
        response = read_grpc_response(client)
        require(response.trailers_only, "truncated request response is not trailers-only")
        require(response.messages == [], "truncated request produced a response message")
        require(response.status == 13, "truncated request did not fail with INTERNAL")
        require(response.message == "truncated request", "wrong truncation error")
    finally:
        client.close()


def test_truncated_request_prefix(port: int, fixtures: dict) -> None:
    del fixtures
    check_truncated_request(port, b"\x00\x00")


def test_truncated_request_payload(port: int, fixtures: dict) -> None:
    del fixtures
    check_truncated_request(port, grpc_frame(b"abc")[:-2])


def test_padded_data_flow_control(port: int, fixtures: dict) -> None:
    fixture = scenario(fixtures, "client-streaming")
    message = bytes.fromhex(fixture["client_messages"][0]["payload_hex"])
    frame = grpc_frame(message)
    padding = 8
    flow_payload = bytes((padding,)) + frame + b"\x00" * padding
    client = Http2Client.connect(port)
    try:
        client.window_updates.clear()
        client.send_headers(request_headers(port, CLIENT_STREAM, "5S"))
        client._send_frame(
            FRAME_DATA,
            FLAG_PADDED | FLAG_END_STREAM,
            client.stream_id,
            flow_payload,
        )
        client.send_connection_window -= len(flow_payload)
        client.send_stream_window -= len(flow_payload)
        response = read_grpc_response(client)
        require(response.status == 0, "padded request status is not OK")
        require(
            decode_echo_response(response.messages[0]) == ("accepted", 0, 1),
            "padded request payload mismatch",
        )
        expected = len(flow_payload)
        require(
            (0, expected) in client.window_updates
            and (1, expected) in client.window_updates,
            f"padded DATA charged {expected} bytes but updates were "
            f"{client.window_updates}",
        )
    finally:
        client.close()


def test_bidi_streaming(port: int, fixtures: dict) -> None:
    del fixtures
    client = Http2Client.connect(port)
    try:
        reader = ResponseReader(client)
        client.send_headers(request_headers(port, BIDI_STREAM, "5S"))
        client.send_data(grpc_frame(encode_request("echo-0", 1)))
        first = reader.recv_message(time.monotonic() + 5.0)
        require(first is not None, "bidi first response is missing")
        require(
            decode_echo_response(first) == ("echo-0", 1, 1),
            "bidi first response mismatch",
        )
        client.send_data(grpc_frame(encode_request("echo-1", 2)))
        second = reader.recv_message(time.monotonic() + 5.0)
        require(second is not None, "bidi second response is missing")
        require(
            decode_echo_response(second) == ("echo-1", 2, 2),
            "bidi second response mismatch",
        )
        client.close_send()
        require(
            reader.recv_message(time.monotonic() + 5.0) is None,
            "bidi response has an extra message",
        )
        require(reader.trailers is not None, "bidi trailers are missing")
        require(decode_grpc_status(reader.trailers) == 0, "bidi status is not OK")
    finally:
        client.close()


def test_deadline_exceeded(port: int, fixtures: dict) -> None:
    del fixtures
    client = Http2Client.connect(port)
    try:
        started = time.monotonic()
        client.send_headers(request_headers(port, SLOW, "100m"))
        client.send_data(grpc_frame(encode_request("slow", 1)))
        response = read_grpc_response(client, timeout=3.0)
        elapsed = time.monotonic() - started
        require(response.status == 4, "deadline status is not DEADLINE_EXCEEDED")
        require(response.message == "deadline exceeded", "deadline message mismatch")
        require(elapsed >= 0.09, "deadline expired before the requested timeout")
    finally:
        client.close()


def test_server_send_deadline(port: int, fixtures: dict) -> None:
    fixture = scenario(fixtures, "server-streaming")
    request = bytes.fromhex(fixture["client_messages"][0]["payload_hex"])
    client = Http2Client.connect(port, initial_stream_window=0)
    try:
        started = time.monotonic()
        client.send_headers(request_headers(port, SERVER_STREAM, "100m"))
        client.send_data(grpc_frame(request))
        client.close_send()
        deadline = time.monotonic() + 1.0
        closed = False
        while time.monotonic() < deadline:
            try:
                kind, _value, _end_stream = client.read_stream_event(deadline)
            except (PeerClosed, ReadTimeout):
                closed = True
                break
            if kind in ("closed", "reset"):
                closed = True
                break
        require(
            closed,
            "server ignored grpc-timeout while waiting for stream send credit",
        )
        require(
            time.monotonic() - started < 0.9,
            "server exceeded grpc-timeout before aborting a blocked send",
        )
    finally:
        client.close()


def test_server_finish_after_partial_frame(port: int, fixtures: dict) -> None:
    del fixtures
    with socket.socket() as sock:
        sock.settimeout(3.0)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 32_768)
        sock.connect(("127.0.0.1", port))
        frame_size = MAX_MESSAGE_BYTES + 5
        client = Http2Client(sock, frame_size)
        client._handshake()
        client._send_frame(
            FRAME_SETTINGS, 0, 0, struct.pack(">HI", SETTINGS_MAX_FRAME_SIZE, frame_size)
        )
        client._send_frame(
            FRAME_WINDOW_UPDATE, 0, 0, struct.pack(">I", frame_size - 65_535)
        )
        client.send_headers(request_headers(port, BLOCKED_SEND, "500m"))
        client.close_send()

        kind, _, _ = client.read_stream_event(time.monotonic() + 2.0)
        require(kind == "headers", "blocked-send response headers are missing")
        header = recv_exact(sock, FRAME_HEADER_BYTES, time.monotonic() + 2.0)
        require(header[3] == FRAME_DATA, "expected a large DATA frame")
        require(
            int.from_bytes(header[:3], "big") == frame_size,
            "the entire response must be in one DATA frame",
        )
        # Leave the socket backed up until after the server's send deadline.
        time.sleep(0.65)
        deadline = time.monotonic() + 2.0
        body = bytearray()
        while True:
            remaining = deadline - time.monotonic()
            require(remaining > 0, "the server did not close after a partial frame")
            sock.settimeout(remaining)
            chunk = sock.recv(65_536)
            if not chunk:
                break
            body.extend(chunk)
        require(5 < len(body) < frame_size, "the DATA write was not partial")
        require(
            body[:5] == b"\x00" + struct.pack(">I", MAX_MESSAGE_BYTES)
            and body[5:] == b"x" * (len(body) - 5),
            "trailers corrupted the partial DATA frame",
        )


def test_local_cancel(port: int, fixtures: dict) -> None:
    fixture = scenario(fixtures, "bidi-cancel")
    request = bytes.fromhex(fixture["client_messages"][0]["payload_hex"])
    expected = bytes.fromhex(fixture["server_messages"][0]["payload_hex"])
    client = Http2Client.connect(port)
    try:
        reader = ResponseReader(client)
        client.send_headers(request_headers(port, CANCELLABLE, "5S"))
        client.send_data(grpc_frame(request))
        message = reader.recv_message(time.monotonic() + 5.0)
        require(message == expected, "cancel setup response mismatch")
        client.send_reset(RST_CANCEL)

        deadline = time.monotonic() + 0.5
        while True:
            try:
                kind, value, _end_stream = client.read_stream_event(deadline)
            except (PeerClosed, ReadTimeout):
                break
            if kind == "closed":
                break
            require(
                kind != "headers" or not header_values(value, "grpc-status"),
                "peer fabricated gRPC trailers after local cancellation",
            )
    finally:
        client.close()


def test_backpressure(port: int, fixtures: dict) -> None:
    fixture = scenario(fixtures, "server-streaming-backpressure")
    request = bytes.fromhex(fixture["client_messages"][0]["payload_hex"])
    expected = [
        bytes.fromhex(message["payload_hex"])
        for message in fixture["server_messages"]
    ]
    client = Http2Client.connect(port, initial_stream_window=40)
    try:
        reader = ResponseReader(client)
        client.send_headers(
            request_headers(port, SERVER_STREAM, "5S", [("x-flow", "1")])
        )
        client.send_data(grpc_frame(request))
        client.close_send()
        first = reader.recv_message(time.monotonic() + 5.0)
        second = reader.recv_message(time.monotonic() + 5.0)
        require(first == expected[0], "backpressure first message mismatch")
        require(second == expected[1], "backpressure second message mismatch")
        require(client.recv_stream_window == 4, "paused window is not 4 bytes")
        try:
            third = reader.recv_message(time.monotonic() + 0.3)
        except ReadTimeout:
            third = None
        else:
            if third is not None:
                raise InteropFailure("third message ignored the exhausted window")
        require(
            client.recv_stream_window == 0,
            "third message did not pause after exhausting the window",
        )
        require(
            len(reader.buffer) == 4,
            "paused third message did not retain its partial frame prefix",
        )
        client.grant_stream_window(32)
        require(client.recv_stream_window == 32, "WINDOW_UPDATE was not applied")
        third = reader.recv_message(time.monotonic() + 5.0)
        require(third == expected[2], "backpressure resumed message mismatch")
        require(
            reader.recv_message(time.monotonic() + 5.0) is None,
            "backpressure response has an extra message",
        )
        require(reader.trailers is not None, "backpressure trailers are missing")
        require(
            decode_grpc_status(reader.trailers) == 0,
            "backpressure status is not OK",
        )
        require(client.recv_stream_window == 18, "final receive window is not 18")
    finally:
        client.close()


SCENARIOS = (
    test_unary,
    test_trailers_only,
    test_server_streaming,
    test_client_streaming,
    test_truncated_request_prefix,
    test_truncated_request_payload,
    test_padded_data_flow_control,
    test_bidi_streaming,
    test_deadline_exceeded,
    test_server_send_deadline,
    test_server_finish_after_partial_frame,
    test_local_cancel,
    test_backpressure,
)


def find_kova(explicit: str | None) -> Path:
    candidates: list[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    compiler = os.environ.get("KOVA_BIN") or os.environ.get("KEELC")
    if compiler:
        candidates.append(Path(shutil.which(compiler) or compiler))
    which = shutil.which("kova")
    if which:
        candidates.append(Path(which))
    for candidate in candidates:
        candidate = candidate.expanduser()
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return candidate.resolve()
    raise InteropFailure(
        "cannot find kova; set KOVA_BIN or pass --kova=/path/to/kova"
    )


def prepare_scratch(scratch: Path) -> None:
    (scratch / "rpc").mkdir(parents=True, exist_ok=True)
    (scratch / "tmp").mkdir(parents=True, exist_ok=True)
    shutil.copytree(REPO / "rpc/grpc", scratch / "rpc/grpc", dirs_exist_ok=True)
    shutil.copytree(REPO / "protobuf", scratch / "protobuf", dirs_exist_ok=True)
    for source in SUITE.glob("*.kova"):
        shutil.copy2(source, scratch / source.name)
    manifest = (
        "pub const mod_info = Mod {\n"
        '    name: "test_grpc",\n'
        '    version: "0.1.0",\n'
        '    kova: "0.4.5",\n'
        '    paths: ["mod.kova", "wire_test.kova", "loopback_test.kova", '
        '"interop_peer.kova", "interop.kova", "rpc", "protobuf"],\n'
        "}\n"
    )
    (scratch / "mod.kova").write_text(manifest, encoding="utf-8")


def compiler_env(scratch: Path) -> dict[str, str]:
    env = os.environ.copy()
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    env["TMPDIR"] = str(scratch / "tmp")
    env["KOVA_CACHE_DIR"] = str(scratch / "cache")
    env["KOVA_LOCAL_CACHE_DIR"] = str(scratch / "local-cache")
    env["KOVA_GLOBAL_CACHE_DIR"] = str(scratch / "global-cache")
    return env


def check_peer(kova: Path, scratch: Path, env: dict[str, str]) -> None:
    completed = subprocess.run(
        [str(kova), "check", "interop_peer.kova"],
        cwd=scratch,
        env=env,
        capture_output=True,
        text=True,
        timeout=120,
    )
    if completed.returncode != 0:
        detail = (completed.stdout + completed.stderr).strip()
        raise InteropFailure(f"kova check interop_peer.kova failed:\n{detail}")


def wait_for_ready(
    ready: Path, process: subprocess.Popen, timeout: float = 10.0
) -> int:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if ready.is_file():
            text = ready.read_text(encoding="ascii").strip()
            if text:
                try:
                    port = int(text, 10)
                except ValueError as error:
                    raise InteropFailure(
                        f"invalid readiness port {text!r}"
                    ) from error
                require(1 <= port <= 65_535, "readiness port is out of range")
                return port
        if process.poll() is not None:
            raise InteropFailure(
                f"interop peer exited before readiness with code {process.returncode}"
            )
        time.sleep(0.02)
    raise InteropFailure("interop peer did not publish readiness")


def stop_process(process: subprocess.Popen) -> None:
    if process.poll() is not None:
        return
    process.terminate()
    try:
        process.wait(timeout=2.0)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait(timeout=2.0)


def log_tail(path: Path, limit: int = 12_000) -> str:
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return ""
    return text[-limit:].strip()


def run_peer(
    kova: Path,
    scratch: Path,
    fixtures: dict,
    sanitize: str | None,
) -> None:
    require(
        len(SCENARIOS) == INTEROP_CONNECTIONS,
        "interop connection count is out of sync with the peer",
    )
    env = compiler_env(scratch)
    check_peer(kova, scratch, env)
    ready = scratch / f".interop-ready-{os.getpid()}"
    log = scratch / f".interop-peer-{os.getpid()}.log"
    for path in (ready, log):
        try:
            path.unlink()
        except FileNotFoundError:
            pass
    command = [str(kova), "run"]
    if sys.platform.startswith("linux"):
        command.append("--libc=gnu")
    if sanitize:
        command.append("--sanitize=mem")
    command.extend(("interop_peer.kova", "--", ready.name))
    failure: BaseException | None = None
    exit_code: int | None = None
    log_handle = log.open("w", encoding="utf-8")
    try:
        process = subprocess.Popen(
            command,
            cwd=scratch,
            env=env,
            stdout=log_handle,
            stderr=subprocess.STDOUT,
        )
    except BaseException:
        log_handle.close()
        raise
    try:
        port = wait_for_ready(ready, process)
        for test in SCENARIOS:
            test(port, fixtures)
        exit_code = process.wait(timeout=5.0)
        if exit_code != 0:
            raise InteropFailure(
                f"interop peer exited with code {exit_code}"
            )
    except BaseException as error:
        failure = error
    finally:
        stop_process(process)
        log_handle.flush()
        log_handle.close()
    if failure is not None:
        tail = log_tail(log)
        suffix = f"\npeer log:\n{tail}" if tail else ""
        if isinstance(failure, InteropFailure):
            raise InteropFailure(f"{failure}{suffix}") from failure
        raise InteropFailure(f"{failure!r}{suffix}") from failure


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", choices=("mem",), default=None)
    parser.add_argument("--keep-scratch", type=Path, default=None)
    parser.add_argument("--kova", default=None)
    args = parser.parse_args(argv)

    fixtures = json.loads(FIXTURE_PATH.read_text(encoding="utf-8"))
    kova = find_kova(args.kova)
    if args.keep_scratch is not None:
        scratch = args.keep_scratch.resolve()
        require(scratch.is_dir(), f"scratch directory does not exist: {scratch}")
        if not (scratch / "interop_peer.kova").is_file():
            prepare_scratch(scratch)
        run_peer(kova, scratch, fixtures, args.sanitize)
    else:
        with tempfile.TemporaryDirectory(prefix="kova-grpc-172-python-") as root:
            scratch = Path(root)
            prepare_scratch(scratch)
            run_peer(kova, scratch, fixtures, args.sanitize)

    mode = "sanitize=mem" if args.sanitize else "regular"
    print(
        "DWU 172 gRPC Python HTTP/2 interop PASS "
        f"({len(SCENARIOS)} scenarios, {mode})"
    )
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main(sys.argv[1:]))
    except InteropFailure as error:
        print(f"DWU 172 gRPC Python HTTP/2 interop FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
