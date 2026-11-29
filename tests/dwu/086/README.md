# DWU 086: NATS JetStream publish acknowledgements

These fixtures cover `x.nats.publish_ack` without a live JetStream server.

- `ack_test.keel` covers PubAck JSON success/error decoding, stream and
  sequence fields, duplicate flags, and every supported publish header.
- `tracker_test.keel` covers bounded inflight windows, unread-result
  backpressure, typed stream/sequence mismatches, duplicate replay outcomes,
  and terminal socket-close failures.
- `broker_test.keel` drives the plaintext publisher against a loopback mock
  NATS broker: unique inboxes, `PUB`/`HPUB`, `Nats-Msg-Id` replay,
  `Nats-Expected-*`, `Nats-TTL`, API errors, timeouts, no-responders status,
  and abrupt socket close.
- `tls_test.keel` repeats a header publish and duplicate replay through the
  INFO-negotiated `x.nats.tls` transport. `certs/` contains the loopback test
  CA and server identity.

Run from the repository root:

```sh
for f in tests/dwu/086/*.keel; do
  keelc check "$f"
  keelc run "$f"
  keelc run "$f" --sanitize=mem
done
```
