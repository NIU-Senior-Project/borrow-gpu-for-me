# Architecture and trust contract

## Product baseline

Version 1 is an authenticated **private GPU-sharing cluster**. Users have separate
identities and can only administer their own jobs. Node owners control their own
nodes; administrators can inspect the cluster. Registered users and submitted
programs are trusted by the cluster operator. Resource limits protect availability
against mistakes, but an ordinary Podman container and GPU access are **not**
claimed to be a security boundary against hostile native code.

Public, mutually hostile multi-tenancy is out of scope until a separately reviewed,
GPU-compatible isolation backend is configured and tested end to end. The node agent
therefore refuses to start when `require_isolated_runtime` is true and its runtime
preflight does not pass.

There are three deployable components:

- `bgfm-manager`: user API, persistent registry, scheduling, routing and usage ledger.
- `bgfm-node-agent`: node identity, heartbeat, authoritative GPU allocation, job
  supervision, private job storage and artifact collection.
- `bgfm`: user and node-owner CLI for batch work plus interactive dev shells.

Manager and node are separate processes. All manager-to-node requests use a unique,
random node credential issued during registration. User tokens never authorize the
internal node API. A cluster join token is used only for initial node registration.

## Trust boundaries

1. **User to Manager**: bearer identity plus per-job authorization. Non-loopback
   plaintext listeners are rejected by default. Production uses an HTTPS reverse
   proxy, with the application bound to its private interface.
2. **Node to Manager**: join token at initial registration, then a per-node token.
   A node supplies its callback URL and capabilities; admission to the cluster is
   controlled by possession of the join token.
3. **Manager to Node**: the per-node token authenticates dispatch, status, log,
   cancellation and artifact requests. Node credentials are not exposed by the user
   API or persisted in user-visible records.
4. **Supervisor to workload**: workload scripts cannot modify supervisor state.
   The supervisor passes only the job work directory and explicitly allocated
   devices. Inputs are bounded, image policy is enforced, and no host shell is used.
5. **Workstation to node SSH**: the authenticated Manager API authorizes a short-lived
   public-key grant, but OpenSSH and forced `podman exec` carry the terminal directly
   between workstation and node. User bearer tokens are not sent to sshd, stored in
   grants or mounted into containers. A host public key is pinned for strict checking.

The optional native Rust/GPUI desktop is a separate sibling project. It calls the same
Manager API and invokes this CLI in a real local terminal rather than implementing a
second SSH/grant protocol or adding GUI code to the core service project.

## Resource and lease model

A node registers an array of physical or logical GPU devices. Each device has a
stable node-local ID, vendor, model, VRAM and optional runtime device path. A job
requests count, minimum VRAM, optional vendor and exact model. The node allocator,
under one mutex, assigns an exact set of device IDs. The set is released on every
terminal path. Advertised devices are never implicitly treated as `all`.

Manager scheduling is advisory; node allocation is authoritative. The manager
selects online, non-draining, price-compatible candidates. A node can reject an
assignment with `GPU_UNAVAILABLE`, in which case the manager retries another
candidate until the queue deadline. A heartbeat is a time-limited lease, not a
permanent online flag. Node drain rejects new assignments while existing jobs end.

A normal heartbeat must not clear drain or overwrite owner-controlled pricing.

## Interactive dev-shell lease model

A dedicated dev-shell job replaces its requested script with a supervisor-owned
keepalive. Manager scheduling admits it only to nodes that advertise dev-shell support
and an absolute `max_session_seconds` at least as large as the initial timeout. Node
admission enforces the same capability rather than trusting the scheduler.

At transition to RUNNING, the node records both the dynamic `deadline_at_ms` and the
immutable `lease_limit_at_ms = started_at_ms + max_session_seconds`. A lease PATCH sets
a new remaining duration and is capped by that absolute limit. The supervisor's deadline
wait observes extension and shortening without reverting to the original timeout. Lease
changes append timestamps and old/new deadlines to a bounded audit list containing the
latest 64 changes. Node metadata carries a monotonically increasing `node_revision`; the
Manager accepts only a newer revision and never rolls back its own terminal record after a
delayed poll, lease or dispatch response. SSH connection count is deliberately independent
of billing: actual RUNNING runtime remains the basis of cost, regardless of the number of
sequential or attached terminals.

Every local launch creates a new Ed25519 key pair in a private temporary directory. Only
its public key is submitted for a bounded grant. The node's `authorized_keys` line binds
that key to `restrict,pty`, a UTC expiry and a fixed forced command containing only
validated configured paths and the grant identifier. Each job retains at most one
outstanding grant; a replacement revokes its predecessor. Forced entry requires the
expected SSH context and original command, validates live RUNNING metadata and atomically
consumes a one-time grant before fixed-argv `podman exec` at an absolute executable path.
Consuming a grant does not terminate an already authenticated terminal; expiry/cancellation
controls the container to which all sessions attach. Reconnecting to an owned RUNNING job
obtains a fresh grant rather than creating another allocation. Grant endpoints explicitly
reject ordinary batch jobs.

The dedicated SSH login and Node Agent share one Unix UID for rootless Podman and
`authorized_keys` ownership. This account is not a general shell service. Containers do
not run sshd. Grant files and keys are not bearer user tokens and must never appear in
ordinary logs. Grant issuance, lease/cancel/final transitions and forced entry serialize on
a per-job lock. Cancellation persists `grants_closed` before stop/revocation, and forced
entry rechecks that state after container readiness and at the exec boundary. Terminal jobs,
Node restart reconciliation and retention pruning revoke authorized keys; if storage cleanup
fails, forced entry still rejects absent/expired grants and closed, terminal or expired job
metadata rather than fail open. Protected metadata is read through verified regular-file
descriptors, not replaced path lookups.

## Job state machine

Terminal states are `SUCCEEDED`, `FAILED`, `CANCELED`, `TIMED_OUT` and `LOST`.

```text
QUEUED -> DISPATCHING -> RUNNING -> SUCCEEDED
   |           |            +----> FAILED
   |           |            +----> CANCELED
   |           |            +----> TIMED_OUT
   |           +----------------> LOST
   +------------------------------> CANCELED
   +------------------------------> FAILED (queue deadline/dispatch rejected)
```

`DISPATCHING` is transient and persisted so crash analysis can distinguish it from
an unassigned queue item. A node may acknowledge an allocated job as `QUEUED` until its
worker starts. The manager keeps that node binding and polls it; it neither redispatches
the job nor applies the unassigned queue deadline to it. Every state carries timestamps
and an optional structured
error `{code,message,retryable}`. A non-zero exit, signal, image failure and exec
failure yield `FAILED`; deadline expiry yields `TIMED_OUT`. Not-found jobs yield
404, never an indefinite `202`.

Cancellation is idempotent. The Manager first persists `cancel_requested`, independently
of whether node I/O succeeds. Queued cancellation then completes locally through a
compare-and-swap transition; assignment or a delayed dispatch response cannot overwrite a
newer canceled state. If assignment won the race, the Manager cancels that node, including
after a late dispatch acknowledgement, and ordinary reconciliation repeats cancellation
until a terminal node snapshot arrives. A `CANCEL_NOT_CONFIRMED` response therefore means
the intent is durable while remote confirmation is pending, not that cancellation was
forgotten. Node snapshots cannot clear the Manager-owned flag, and pending cancellation
closes new shell grants and lease changes.

The manager marks an active job `LOST` only after contact has failed past the configured
threshold, using a compare-and-swap against the exact polled state. A newer lease or state
makes that transition a no-op with no node-cancel or ledger side effect. The node deadline
still bounds local resource use after actual contact loss.

## Persistence and recovery

The manager uses a versioned JSON snapshot protected by one mutex. Each mutation is
written to a mode-0600 temporary file, flushed and atomically renamed. This provides
single-process crash-safe snapshots without pretending to be multi-writer storage.
Node snapshots merge by revision under that same lock. Manager-owned identity, specification,
idempotency, cancellation intent and dispatch-price fields are preserved, and terminal state
cannot be resurrected. Local assignment, cancellation and conditional failure transitions
verify their preconditions under that lock instead of saving a stale queue snapshot.
A terminal job and its first usage ledger entry are persisted in one snapshot mutation;
startup and background reconciliation idempotently repair a missing terminal ledger. The
storage interface can later be replaced by a transactional database.

The node keeps one private directory per job with metadata, script, combined log and
artifacts. Metadata is atomically replaced after every transition. On restart,
unfinished metadata is reconciled before new work is accepted: unfinished jobs first
become durably `FAILED` with `NODE_RESTARTED` and close dev-shell grants, keys are revoked,
and only then does fallible container cleanup run. Artifact collection follows successful
cleanup and is retried for `NODE_RESTARTED` records after an interrupted recovery; a cleanup
failure cannot leave a persistent route back into an old container. Shutdown also sets
each worker-visible cancellation flag before richer fallible cleanup, with direct runner
stop as a fallback. Allocations are rebuilt from recovered state.

HTTP POST submit and internal dispatch use caller-supplied or generated idempotency
keys. Repeating a key returns the original job and never starts another container. The
batch and dev-shell operation kinds are distinct: neither endpoint can reuse the other's
key even when their effective job specifications happen to match.

## Logs and artifacts

Job status is structured JSON and never embeds unbounded output. Logs are separately
read with a byte cursor and a bounded response. The response contains the requested
cursor, next cursor, data and whether the job reached a terminal state. Logs over the
configured limit are discarded after appending an explicit truncation marker.

Regular files below `/work/artifacts` are collected after execution. Symlinks and
special files are ignored. File count, individual size and total bytes are bounded.
Metadata contains name, size and SHA-256. Content downloads are authorized by job
owner and are looked up in recorded metadata, not by arbitrary host paths. Containers
are removed; artifacts and metadata follow the configured retention policy.

## Pricing and usage semantics

Prices are integer micro-units per hour plus an explicit currency code. No binary
floating point money is used. A borrower supplies `max_price_micros_per_hour`; only
free nodes or nodes at or below that ceiling are eligible. The accepted unit price is
snapshotted on dispatch, so later price changes do not alter an existing job.

The usage ledger records actual milliseconds in `RUNNING`, the price snapshot and
estimated cost with `ceil(billable_runtime_ms * unit_price_micros_per_hour / 3600000)`.
Queueing and manager dispatch delay are not charged. `/v1/jobs/{id}/billing` exposes the
same integer formula as a `live_estimate` while running and as a `terminal_ledger` once
terminal usage exists. An interrupted ledger commit is exposed as `terminal_provisional`
using the already measured runtime, never substituted wall time; Manager reconciliation and
Client refresh continue until a durable ledger exists. The Client must not supply any input
to the calculation. Billing reads take a coherent job-plus-usage snapshot, so their record
type and ledger values cannot come from different writes. Dev-shell lease changes alter the
future stop deadline, never the dispatch price or elapsed time.

The ledger is an auditable usage estimate, **not a payment settlement or a claim of
non-repudiation**. Free jobs have zero cost. One terminal job produces at most one ledger
entry.

## API, configuration and observability

`/api/openapi.yaml` is the versioned external contract. Shared C++ domain serializers
are used by manager, node and clients so internal and external field meanings do not
drift. Errors use a common object and HTTP status; list and log responses have explicit
bounds. Service secrets are read from protected JSON configuration, not positional
arguments. Client URL and credentials live in
`${XDG_CONFIG_HOME:-$HOME/.config}/bgfm/config.json`, written atomically with mode 0600 by
`bgfm login`/`config set`. The CLI never prints the saved token; `logout` removes that
client configuration. Environment and
explicit command options are temporary overrides, not a second persistent store.

Health endpoints expose only liveness/readiness. Metrics require an administrator.
Audit entries contain timestamp, actor, action and resource ID, but never script,
bearer token or job log text.

## Acceptance boundaries

The test suite uses real HTTP sockets and a deterministic fake execution backend.
It covers fragmented bodies through the HTTP library, authentication and object
ownership, scheduling, cancellation, dynamic lease enforcement, one-time grant metadata,
terminal cleanup, timeout, process exit status, restart recovery, logs, artifacts and
usage accounting. A real OpenSSH/Podman acceptance separately verifies PTY input,
reattachment and lifecycle behavior. A real GPU workload remains another distinct
hardware acceptance test; neither fake execution, device enumeration nor a successful
interactive shell is evidence of CUDA/ROCm computation.
