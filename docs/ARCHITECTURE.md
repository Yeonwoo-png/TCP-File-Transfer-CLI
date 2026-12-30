# TCP File Transfer CLI · Architecture

## Inherited design and accepted decisions

Build a Linux C++20 interactive client and persistent TCP server with POSIX sockets, level-triggered epoll and a worker pool. Multiple connections may progress concurrently. Each connection processes one request at a time. There is no pipelining, multiplexing or resume. Use authenticated sessions for the networked release. [DECISIONS.md](DECISIONS.md) records the refinements to this baseline.

The first milestone is create-only upload, list and download. Use generated internal storage IDs, flat namespaces, immutable file content and SQLite as the authority for visibility. P3 starts with a private test namespace. Keep logical filenames separate from storage paths. A user-visible revision ID identifies a publication attempt. It is neither a socket identifier nor proof of authorization.

### Ownership and progress

| Owner | Responsibility |
| --- | --- |
| Event loop | Exclusively own connections, socket I/O, TLS state, request transitions and timeouts. Match the connection ID and operation ID before delivering results. |
| Transfer | Retain two reusable payload buffers, ordered progress, digest state, staging resources, slot and any name reservation across pending work. A transfer can outlive its connection. |
| Workers | Two pools: one thread for jobs that only ask who a user is, the others for storage. Take the oldest job that the user's share allows from the pool's list, under a mutex and condition variable. Release the lock before blocking work. Publish one terminal result per dispatched job. Never call client socket I/O or dereference a connection object. |
| SQLite and object directory | Metadata controls visibility. Stage bytes privately, publish an immutable object, commit metadata, then acknowledge. Reconcile interrupted publications. |

**Admission.** Check the user of every request on the identity thread before the request takes a slot or a storage worker. Share a configurable transfer limit across directions. Allocate two buffers on demand after reserving a slot. Reject excess transfers with SERVER_BUSY. For uploads, atomically reserve the namespace and filename before READY. Committed duplicates must leave the original untouched. Roll back partial setup. Hold reservations through finalization.

**Backpressure.** Allow at most one outstanding disk job per transfer. Overlap disk work on one buffer with socket work on the other. Pause payload reads or disk read-ahead when no space remains. Retain unsent bytes. Never give a worker and the socket layer simultaneous mutable access to one buffer. A paused payload must still allow necessary TLS progress. Two buffers of size B for N slots cap payload capacity at 2 × B × N. Other allocations require separate limits.

**Dispatch.** Give one user at most half of the storage workers, and let other users' jobs pass jobs that wait for their user's share. Every submission is accepted, because each operation has at most one unfinished job. Take back the waiting job of a client that left, unless the server has read its upload completely. Allocate room for the result with the job, so publishing cannot fail. Publish results before signaling eventfd. A stale result still requires cleanup exactly once. No resource can be reused while a worker still owns it.

**Disconnect.** Before complete receipt, cancel safely. After all payload and digest bytes arrive, finish verification and any valid publication even without a socket. Verification must wait for outstanding writes. Keep cleanup scoped to the owning operation.

### Codec and connection phases

The codec turns bytes into typed messages and back. `Decoder::feed` returns the bytes it consumed and exactly one outcome: more input needed, a `Message`, a `Rejected` frame with its type and a recoverable `RequestError`, a `Fatal` `FrameError`, or a clean end of input. `encode` takes a `Message` and applies the same schema rules as the decoder. `wire_code` names the ERROR code for each `RequestError`. JSON stays inside the codec.

A `Conversation` records where one connection stands. Client and server run the same table, each with its own role. Each side calls `send` after `encode` succeeds and before writing the frame, `receive` for each decoded message and `receive_rejected` for each rejected frame. A peer frame with no entry closes the conversation. During a body, `body_left` and `body_part` say how many payload or digest bytes may move next. `advance_body` counts only bytes the socket actually accepted or delivered. The conversation owns no socket, buffer or file. The event loop owns it with the connection. Disk progress and digest state stay with the transfer.

| Phase | Next frame or event | Then |
| --- | --- | --- |
| unauthenticated | Client AUTH | authenticating |
| unauthenticated | Server rejects a malformed AUTH | rejecting_auth |
| authenticating | Server empty SUCCESS, or ERROR | idle, or closed |
| rejecting_auth | Server ERROR | closed |
| idle | Client UPLOAD, DOWNLOAD, LIST or DISCONNECT | awaiting_upload_ready, awaiting_file_info, awaiting_list_result or closed |
| idle | Server rejects a malformed request | rejecting |
| rejecting | Server ERROR | idle |
| awaiting_upload_ready | Server READY with a revision ID, or ERROR | upload_body, or idle |
| upload_body | Last digest byte from the client | awaiting_upload_result |
| awaiting_upload_result | Server SUCCESS with a revision ID, or ERROR | idle |
| awaiting_file_info | Server FILE_INFO, or ERROR | download_offered, or idle |
| download_offered | Client empty READY, or CANCEL | download_body, or awaiting_cancel_ack |
| awaiting_cancel_ack | Server empty SUCCESS | idle |
| download_body | Last digest byte from the server | idle |
| awaiting_list_result | Server LIST_RESULT or ERROR | idle |

Every other frame, including any frame during a body, breaks V1. A rejected frame is recoverable only as a new request at idle. Closing is the only way to cancel a pending upload or a body in progress, so `send` refuses CANCEL while an upload waits for READY. A conversation starts unauthenticated. Only tests of the client and of this table use `Conversation::authenticated`, which starts at idle. The server always requires AUTH. The client and the server connect this table to their sockets. The server passes its configured file maximum to `Decoder`.

## P2 · Storage contract

**Approved · 17 December 2026**

Assume one server process exclusively owns the store on a local Linux filesystem. Use SQLite WAL with synchronous FULL on each writing connection. An acknowledged upload should survive restart under the filesystem and device synchronization guarantees. A process kill alone cannot demonstrate power-loss durability.

1. Reserve the name and prepare a unique temporary file beside the final object, in a server-controlled directory. Check known capacity constraints before READY, including the limits for one user from [decision 023](DECISIONS.md#023--limit-the-disk-space-of-one-user). Handle later write failures even if the capacity check passed.
2. Hash the payload incrementally in stream order. Finish and check every outstanding write before final verification. If any write failed, do not publish. Compare the completed SHA-256 digest with the trailer. On a match, synchronize the file and check close errors before proceeding.
3. Rename to a generated immutable ID without replacement on the same filesystem. Synchronize the containing directory. If the filesystem lacks the required semantics or a sync fails, treat it as a publication error.
4. Use a short SQLite transaction to record the namespace, unique logical name, candidate revision ID, storage ID, size and verified digest together. Enforce unique names at commit. Keep database write transactions out of the network transfer.
5. Only after commit may the server report success. On ambiguous commit errors, reconcile against authoritative metadata before deleting objects. Do not release a name for reuse while its status is uncertain.

**Recovery before accepting clients.** After SQLite recovery, remove abandoned staging files and reconcile generated objects against all revision references while no publishers are active. Preserve anything uncertain. Stop destructive cleanup on database errors. Treat missing referenced bytes as a storage fault. An orphan is preferable to a committed row pointing at missing content.

An object without a revision reference moves to `store/lost/` and is never deleted, because an interrupted publication looks the same as a commit that the database lost. It returns when its reference does. See [decision 020](DECISIONS.md#020--set-aside-objects-without-a-record).

**Downloads.** Pin one immutable object and its original size and verified upload digest. Send that stored digest as the trailer. A fresh checksum of damaged stored bytes would let the client accept corrupted content. The client hashes while receiving into a temporary file beside the requested local destination. Verify before publication. Refuse to overwrite local files by default. Never let a server-supplied name select an arbitrary local path.

## P3 · Delivery order and tooling

**Approved · 17 December 2026**

Use CMake, CTest, nlohmann/json, OpenSSL and SQLite with C++20. Begin with in-memory tests. Server tests run the shipped server over loopback with synthetic data and made-up users, who log in as real ones do. Keep test identities and the plaintext transport out of the deployable binary. Provide no plaintext fallback for a real token or remote endpoint.

The target release uses TLS with verified server identity and administrator-provisioned tokens. Recheck authorization before every request is admitted. Before network exposure, settle certificate trust, token verification and persistence, and resource and timeout settings. The TLS state machine must be able to retry reads that need write readiness and writes that need read readiness.

**Deferred commitments.** Later updates require the latest base, immutable parents and atomic comparison at commit. Further scope includes shared namespaces and multiple independently revocable tokens. For identity revocation, persist denial at initiation, reject new work across sessions and stop transfers that the server has not read completely, as [decision 022](DECISIONS.md#022--stop-active-transfers-after-a-revocation) does for users. Clarify token versus identity scope before enabling that feature. The first milestone has no deletion, branching, automatic retry, resume or custom cryptography.

## Targeted references

- [Linux eventfd](https://man7.org/linux/man-pages/man2/eventfd.2.html) and [descriptor reuse](https://man7.org/linux/man-pages/man2/close.2.html)
- [Linux fsync](https://man7.org/linux/man-pages/man2/fsync.2.html) and [rename without replacement](https://man7.org/linux/man-pages/man2/rename.2.html)
- [SQLite synchronization modes](https://sqlite.org/pragma.html#pragma_synchronous) and [transaction rules](https://sqlite.org/lang_transaction.html)
- [OpenSSL I/O retries](https://docs.openssl.org/3.5/man3/SSL_get_error/) and [hostname verification](https://docs.openssl.org/3.5/man3/SSL_set1_host/)
