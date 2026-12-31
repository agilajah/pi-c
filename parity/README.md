# `pi-c` Parity Ledger

Tracks feature parity between `pi-c` and upstream `earendil-works/pi` (plus additive features like Swarm mode and warm RPC daemon controls).

## Quick Checks

```sh
make parity          # Summary counts from parity/matrix.tsv
make sync-upstream   # Live diff against installed @earendil-works/pi
make test            # All C unit tests + E2E / PTY / conformance suites
```

## Status Legend
- `done`: implemented and covered by unit or E2E test listed in `test_ref`.
- `partial`: core behavior works; remaining edge cases noted in `notes`.
- `missing`: not yet implemented.
