# Three-stage rework checklist

## Stage 1 — design contracts

- [x] Choose private-cluster rather than hostile public multi-tenancy baseline.
- [x] Separate user, owner, node and administrator identities.
- [x] Specify heartbeat lease, drain and authoritative per-device allocation.
- [x] Specify persistent job state machine and idempotent submission.
- [x] Specify bounded logs, artifact integrity and retention.
- [x] Specify integer price snapshot and usage-ledger semantics.
- [x] Publish a versioned external OpenAPI contract and operations boundaries.

## Stage 2 — verified core

- [x] Implement durable Manager, authenticated routing and polling/reconciliation.
- [x] Implement Node Agent registration, heartbeat and restart recovery.
- [x] Implement allocation, supervisor, timeout, cancellation and exit propagation.
- [x] Implement direct-argv Podman backend and deterministic Fake backend.
- [x] Test all core success and failure paths over real HTTP sockets.

## Stage 3 — product and acceptance

- [x] Non-interactive CLI: nodes, submit/run, jobs/status, logs, cancel, artifacts,
      download, usage, owner pricing and drain.
- [x] Owner-oriented usage output and administrator aggregate metrics.
- [x] Protected configuration examples and service templates.
- [x] Automated CLI-to-Manager-to-Node end-to-end acceptance.
- [x] Clean build, tests, acceptance, leftover-process/state audit and hardware
      capability record.

Completion requires checked evidence for every item; Fake execution is explicitly not
recorded as physical GPU validation.
