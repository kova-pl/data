# gRPC for Keel

This package implements the gRPC-over-HTTP/2 wire contract and a loopback
client/server runtime using only public `std.*` APIs.

- `frame.kova` incrementally decodes the five-byte length-prefixed message
  envelope with strict message-size and end-of-stream checks.
- `metadata.kova` validates request/response headers, trailers, metadata,
  percent-encoded messages, and every `grpc-timeout` unit.
- `status.kova` pins the canonical status registry and HTTP fallback mapping.
- `http2.kova` and `runtime.kova` provide the streaming transport and calls.

Run the standalone contract and loopback suite with:

```sh
KOVA_BIN=/path/to/keelc tests/v3/172/run_tests.sh
```
