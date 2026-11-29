# gRPC for Keel

This package implements the gRPC-over-HTTP/2 wire contract and a loopback
client/server runtime using only public `std.*` APIs.

- `frame.keel` incrementally decodes the five-byte length-prefixed message
  envelope with strict message-size and end-of-stream checks.
- `metadata.keel` validates request/response headers, trailers, metadata,
  percent-encoded messages, and every `grpc-timeout` unit.
- `status.keel` pins the canonical status registry and HTTP fallback mapping.
- `http2.keel` and `runtime.keel` provide the streaming transport and calls.

Run the standalone contract and loopback suite with:

```sh
KEELC=/path/to/keelc tests/v3/172/run_tests.sh
```
