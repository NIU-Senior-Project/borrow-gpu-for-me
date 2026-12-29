# Verification record

## Stage 2 — core

Commands (build directories deliberately live outside the repository):

```bash
cmake -S . -B /tmp/opencode/borrow-gpu-for-me-v1-build \
  -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON
cmake --build /tmp/opencode/borrow-gpu-for-me-v1-build -j2
ctest --test-dir /tmp/opencode/borrow-gpu-for-me-v1-build --output-on-failure
```

Result: **16/16 tests passed** in the ordinary build. The same suite was separately
rebuilt with AddressSanitizer and also passed (16/16, leak reporting disabled because
third-party HTTP worker shutdown has process-lifetime allocations).

Covered behavior:

- JSON round trips, control characters, terminal states and integer ceiling cost.
- Atomic persistent store, 0600 state permissions and owner-scoped idempotency.
- Authentication, owner vs administrator rights, sanitized node listing.
- Per-node join and internal API credentials.
- Successful execution, exact allocated device and reuse after completion.
- Non-zero exit, execution timeout, idempotent cancellation and queue deadline.
- Byte-cursor logs, artifact download, cross-user 404 and usage estimates.
- Fragmented TCP request bodies honoring Content-Length.
- Manager restart and reattachment to a live job.
- Node restart reconciliation of unfinished work and explicit node-contact LOST.
- Default rejection of non-loopback plaintext listeners.

Hardware record at the time of testing: `/dev/kfd` exists, `podman` is not installed.
No physical-GPU claim is made. The Podman backend is present but the runtime/hardware
acceptance checklist in `operations.md` remains a machine-specific deployment step.
