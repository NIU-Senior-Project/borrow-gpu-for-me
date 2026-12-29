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

- [ ] Implement durable Manager, authenticated routing and polling/reconciliation.
- [ ] Implement Node Agent registration, heartbeat and restart recovery.
- [ ] Implement allocation, supervisor, timeout, cancellation and exit propagation.
- [ ] Implement direct-argv Podman backend and deterministic Fake backend.
- [ ] Test all core success and failure paths over real HTTP sockets.

## Stage 3 — product and acceptance

- [ ] Non-interactive CLI: nodes, submit/run, jobs/status, logs, cancel, artifacts,
      download, usage, owner pricing and drain.
- [ ] Owner-oriented usage output and administrator aggregate metrics.
- [ ] Protected configuration examples and service templates.
- [ ] Automated CLI-to-Manager-to-Node end-to-end acceptance.
- [ ] Clean build, tests, acceptance, leftover-process/state audit and hardware
      capability record.

Completion requires checked evidence for every item; Fake execution is explicitly not
recorded as physical GPU validation.
