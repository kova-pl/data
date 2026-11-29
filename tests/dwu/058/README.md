# DWU 058: NATS TLS

These fixtures exercise `x.nats.tls` against a loopback NATS broker that sends
plaintext `INFO` before requiring a TLS upgrade.

- `endpoint_test.keel` covers `nats+tls://` parsing, default ports, TLS
  selection, and INFO capability parsing.
- `broker_test.keel` covers a verified handshake, authenticated `CONNECT`,
  publish/flush traffic, hostname and SAN mismatch rejection, untrusted CA
  rejection, plaintext-downgrade rejection, clean `close_notify`, and abrupt
  EOF state.
- `certs/server.pem` has SANs for `localhost` and `127.0.0.1`.
  `certs/wrong_san.pem` is signed by the same test CA but names only
  `nats.internal`. `certs/untrusted_ca.pem` is an unrelated CA.

Run from the repository root:

```sh
for f in tests/dwu/058/*.keel; do
  keelc check "$f"
  keelc run "$f"
  keelc run "$f" --sanitize=mem
done
```
