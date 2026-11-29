# DWU 085 JetStream admin fixtures

- `codec_test.keel` checks stream, consumer, and purge JSON, including
  policy and subject validation, integer bounds, and JetStream API errors.
- `broker_test.keel` checks every admin subject and request shape over NATS,
  reply correlation by inbox and subscription ID, and offset pagination.
  It exercises TLS with the DWU 058 test certificates and checks timeout,
  cancellation, transport EOF, and the NATS no-responders status.

Run from the repository root with a TLS-enabled Keel runtime.

```sh
for test in tests/dwu/085/*.keel; do
    keelc check "$test" || exit
    keelc run "$test" || exit
    keelc run "$test" --sanitize=mem || exit
done
```
