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
- `bgfm`: non-interactive user and node-owner CLI.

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

Cancellation is idempotent. Queued cancellation completes locally. Running
cancellation requests the node to stop the workload and then waits for a terminal
record. The manager marks an active job `LOST` only after contact has failed past the
configured threshold; it still relies on the node's absolute execution deadline to
bound local resource use.

## Persistence and recovery

The manager uses a versioned JSON snapshot protected by one mutex. Each mutation is
written to a mode-0600 temporary file, flushed and atomically renamed. This provides
single-process crash-safe snapshots without pretending to be multi-writer storage.
The storage interface can later be replaced by a transactional database.

The node keeps one private directory per job with metadata, script, combined log and
artifacts. Metadata is atomically replaced after every transition. On restart,
unfinished metadata is reconciled before new work is accepted: stale runtime
containers are removed best-effort and unfinished jobs become `FAILED` with
`NODE_RESTARTED`. Allocations are rebuilt from recovered state.

HTTP POST submit and internal dispatch use caller-supplied or generated idempotency
keys. Repeating a key returns the original job and never starts another container.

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

The usage ledger records milliseconds in `RUNNING`, the price snapshot and estimated
cost rounded up to the next micro-unit. Queueing and manager dispatch delay are not
charged. The ledger is an auditable usage estimate, **not a payment settlement or a
claim of non-repudiation**. Free jobs have zero cost. One terminal job produces at
most one ledger entry.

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
ownership, scheduling, cancellation, timeout, process exit status, restart recovery,
logs, artifacts and usage accounting. A real GPU/Podman run is a separate hardware
acceptance test and is never inferred from fake-backend success.
