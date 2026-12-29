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

## Stage 3 — product and final acceptance

Final acceptance on 2026-12-29 used a cleaned Release build directory and a separately
cleaned AddressSanitizer build:

```bash
cmake --build /tmp/opencode/borrow-gpu-for-me-final-clean --target clean
cmake -S . -B /tmp/opencode/borrow-gpu-for-me-final-clean \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build /tmp/opencode/borrow-gpu-for-me-final-clean -j2
ctest --test-dir /tmp/opencode/borrow-gpu-for-me-final-clean --output-on-failure
/tmp/opencode/borrow-gpu-for-me-final-clean/bgfm-tests --gtest_brief=1
ASAN_OPTIONS=detect_leaks=0 ctest \
  --test-dir /tmp/opencode/borrow-gpu-for-me-asan --output-on-failure
```

Results in both builds: **20/20 C++ tests passed and 2/2 CTest entries passed**.
The second CTest entry invokes `scripts/acceptance.py`, launching the three product
binaries as separate processes over real HTTP sockets. ASan leak reporting was disabled
because third-party HTTP worker shutdown has process-lifetime allocations.

The final suite adds persistent-write rollback, readiness failure after background
storage errors, Podman log-sink cleanup, and EOF/child-reaping regression tests. The CLI
acceptance separately checks:

- authenticated registration and sanitized node listing;
- idempotent submit, success, incremental logs, owner isolation and usage;
- artifact metadata, download and independent SHA-256 verification;
- non-zero exit, timeout, cancellation, drain and queue deadline;
- reconnectable `run`, administrator metrics and clean SIGTERM shutdown;
- Manager restart with durable history and `0600` persistent state.

Python and shell syntax checks and all three JSON example files also passed. The final
process/state audit found no surviving Manager, Node Agent, test or fake-Podman process
and no generated state, identity, acceptance temporary directory or bytecode file in the
repository. Build and test state is outside the repository under `/tmp/opencode`.

## Hardware capability boundary

Hardware record at the time of testing: `/dev/kfd` exists, `podman` is not installed.
**No physical-GPU or actual-Podman validation claim is made.** The direct-argv Podman
backend and its cleanup paths are implemented, but the runtime/hardware acceptance
checklist in `operations.md` remains a machine-specific deployment step. Fake execution
validates only the control plane and deterministic failure behavior.

## Real Podman, no-GPU follow-up — 2026-12-29

After Podman was installed, the non-GPU runtime checks were executed on the host with:

- Podman `6.2.1`, rootless `true`, OCI runtime `crun 1.32`, cgroup v2 with systemd;
- `docker.io/library/debian@sha256:110eb7328fd5fe79e6ffe98b9049db1d444f645f6978f5b3575aefdf998d4dea`;
- no `--device` argument and no CUDA/ROCm runtime or GPU workload.

A direct policy probe passed: `cpu.max=50000 100000`, `memory.max=268435456`,
`pids.max=64`, loopback-only networking, zero effective capabilities,
`NoNewPrivs=1`, read-only rootfs, noexec tmpfs and a writable `/work` artifact mount.

The opt-in `PodmanReal.NoGpuPolicyAndLifecycle` test then exercised the project's actual
`PodmanRunner`: successful execution and artifact output, propagated exit 7, a one-second
execution timeout, cancellation after the workload became ready, and explicit absence of
every named container afterward. Full regression results with that test enabled were
**22/22 C++ tests and 2/2 CTest entries**, also reproduced under AddressSanitizer.

This follow-up found and fixed two real defects before the passing run: a 71/72-byte SHA
digest validation error and forced cleanup timing out before `podman rm -f` removed the
workload. Cleanup now uses `rm -f -t 0`, allows synchronous cleanup time, and verifies
container absence rather than equating CLI termination with workload termination.

**Still unverified:** physical GPU device mapping, isolation between allocated GPUs, and
any CUDA/ROCm execution. The installed host GPU was explicitly treated as incompatible
with ROCm, so no claim of GPU runtime acceptance is made.

## Client-managed dotfiles configuration — 2026-12-29

The client now owns `${XDG_CONFIG_HOME:-$HOME/.config}/bgfm/config.json`. Two unit tests
cover XDG/HOME path selection, URL/token validation, atomic round trips, removal of saved
credentials and 0700/0600 permissions. The real-binary acceptance logs in with a token on
stdin, runs ordinary authenticated commands without connection environment variables,
checks redacted `config show`, preserves credentials across `config set`, and verifies
`logout` removes the file. Explicit environment credentials still work as temporary
overrides. The cancellation scenario also uses bounded retries only for the API's explicit
`CANCEL_NOT_CONFIRMED` retryable result.

The final cleaned Release build and separately rebuilt AddressSanitizer build each passed
**24/24 C++ tests with the real no-GPU Podman test enabled and 2/2 CTest entries**. This
changes only client configuration and test coverage; the hardware boundary above remains
unchanged.

## Live two-host ROCm acceptance — 2026-12-29

A live deployment connected a manager on `100.80.108.20:18080` (Tailscale) to a rootless
Podman node on a separate CachyOS host at `100.87.219.33:18081`. The local client logged in
through its managed `~/.config/bgfm/config.json` and submitted through the Manager without
connection environment overrides. The node reported one AMD Radeon RX 9070 XT (`gfx1201`,
16304 MiB) as `amd-0` and remained online through heartbeats.

The digest-pinned `docker.io/rocm/dev-ubuntu-22.04` image received only `/dev/kfd` and
`/dev/dri/renderD128`. Its job compiled a HIP kernel for `gfx1201`, executed it on the GPU,
and produced `HIP_VECTOR_ADD_PASS value=42`. The successful job was
`job_4fbfbc2a019fab49b572f710202b53e6`, with `status=SUCCEEDED`, `runtime_ms=1300`, two
artifacts and a zero-priced usage record. The local client downloaded both artifacts and
independently verified their SHA-256 digests; `rocminfo.txt` contains `gfx1201` and
`hip-result.txt` contains the kernel result. No `bgfm-*` workload container remained.

The first live attempt (`job_cc094bc62965eead77bb9f1ed2f82129`) executed the kernel but
exposed a manager race: an assigned job acknowledged as `QUEUED` was redispatched instead
of polled, saw its own GPU reservation as unavailable, and was incorrectly failed at the
queue deadline. A deterministic HTTP-node regression now holds the assigned response in
`QUEUED` beyond that deadline before reporting success. The fix polls assigned queue states
and prevents their redispatch/queue expiry; the second live job above then passed end to
end. Release and AddressSanitizer builds both passed **25/25 C++ tests with real no-GPU
Podman enabled and 2/2 CTest entries** before the successful deployment retry.

This verifies one real GPU mapping and ROCm/HIP execution path on this host/image pair.
Multi-GPU assignment isolation and other GPU models, images or runtimes remain outside the
scope of this single-device acceptance.
