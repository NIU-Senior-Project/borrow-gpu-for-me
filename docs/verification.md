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

## Real OpenSSH/Podman dev-shell acceptance — 2026-12-29

`scripts/dev_shell_acceptance.py` launched the actual Manager, Node Agent, an unprivileged
OpenSSH `sshd` with `StrictModes yes`, the product CLI, and a real digest-pinned rootless
Podman container. The configured AMD device was the RX 9070 XT / renderD128 allocation
listed above; no GPU kernel was claimed by this Debian shell test.

The passing job `job_e2fd32ce7c3ab45ab6d79c09c90c2b42` produced
`BGFM_REAL_DEV_SHELL_ACCEPTANCE_PASS` and verified interactive PTY commands and `/work`,
fresh-key reattachment, cross-user 404, lease extension, live estimate and terminal ledger,
independent integer ceiling recomputation, consumed-grant replay rejection using the exact
same OpenSSH key, natural grant-expiry rejection, terminal authorized-key cleanup and
absence of generated credentials in service logs. The test uses redacted failure diagnostics
and removes its private temporary state.

This acceptance initially exposed an OpenSSH UTC-expiry interoperability issue: generated
`expiry-time` values now end in `Z`. A stricter test also confirmed that terminal runner
runtime may precede wall-clock finalization slightly, so clients verify it does not exceed
the start/finish window rather than incorrectly requiring equality. Neither result changes
or substitutes for the separate `HIP_VECTOR_ADD_PASS value=42` GPU-computation evidence.

### Final concurrency, recovery and client regression rerun

The final security follow-up on the same day added deterministic regressions for a cancel
winning before a delayed dispatch acknowledgement, an early node 404 followed by a second
cancel, stale LOST decisions racing a newer lease, Store compare-and-swap behavior,
recovery cleanup throwing after the durable authorization barrier, and artifact recovery
on the next successful restart. Dev-shell configuration also rejects relative state paths.
A cancellation API test accepts the documented retryable `CANCEL_NOT_CONFIRMED` outcome and
then requires the asynchronously reconciled terminal record rather than assuming every
node acknowledgement is immediate.

A newly cleaned Release build and the separate AddressSanitizer build each passed **37/37
C++ tests with the opt-in real no-GPU Podman test enabled and 2/2 CTest entries**. The real
OpenSSH/rootless-Podman acceptance was repeated after these changes and passed as job
`job_7ac6281d8a89a522981fbcbe123709f5`, with the same independent terminal-ledger and
credential-redaction checks listed above. These execution checks do not replace the distinct
ROCm kernel acceptance record.

The independent sibling GPUI client passed `cargo fmt --check`, strict all-target/all-feature
Clippy, **19 library tests, 3 GPUI smoke tests** (the opt-in live test remained ignored by
default), and a locked release build. Its cancellation regression verifies that a persisted
`cancel_requested` job cannot launch another terminal or submit a lease change while the
terminal response is pending. Its earlier opt-in read-only live acceptance against
`job_4fbfbc2a019fab49b572f710202b53e6` verified billing, 162 log bytes and both artifact
SHA-256 digests without submitting new work.

The deployment follow-up also adds a fake-Podman argv regression proving that AMD allocation
uses `--group-add keep-groups`, supplies KFD once, and exposes only the selected render nodes.
It is an argument/construction test, not a real device-accessibility or GPU-computation check.
Fresh installations additionally need the service-UID device access preflight and Podman 4.3+
described in the deployment guide; a live HIP/CUDA workload remains mandatory for hardware
acceptance.

### One-click deployment tooling — 2026-12-30

`test/deploy_test.py` adds 26 standard-library offline unit tests for topology and digest
validation, preflight argument rejection, secret 0700/0600 storage and reuse, non-secret remote
argv, trusted host-key
comparison, authenticated inventory/capability checks, unfinished-job restart protection,
subordinate ID allocation, root-owned service configuration, token redaction, and explicit
`/run/user/UID`/D-Bus paths. These are registered as the additional `bgfm-deployment-tests`
CTest entry. They do not modify or connect to the live deployment. Actual new-cluster
installation and its real GPU/OpenSSH acceptance remain a separate operator procedure in
[deployment.md](deployment.md); successful offline tests are not evidence that either has
run on a particular production host.
