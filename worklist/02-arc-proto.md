# 02 Protocol and records

The public schema describes session messages. The private worker channel uses its own schema. Framing and dedicated input records have independent wire contracts.

See [native/proto/desktoparc.proto](../native/proto/desktoparc.proto).

## Work and verification

- [ ] Exercise unknown fields, unsupported versions, truncated records, oversize messages and invalid gamepad or pen data against the wire fixtures.
- [ ] Keep the descriptor, generated bindings and round-trip tests consistent across targets. Fuzz both framing and protobuf decoding.
