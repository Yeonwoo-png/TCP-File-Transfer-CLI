# TCP Transfer CLI — decision log

Decisions 001–018 remain in force. On 17 December 2026 the owner approved [P1](PROTOCOL.md) and [P2–P3](ARCHITECTURE.md) with two clarifications. Decision 007 takes precedence over STORE_FAILED on any digest mismatch. Under decision 003, every pending write must complete successfully before final verification and publication. On 21 December 2026 the owner approved decision 018, which changes the codec interface and the ERROR code for a field of the wrong JSON type. Frame bytes are unchanged. Decision 019 is deferred and changes nothing yet. On 29 December 2026 the owner approved decision 020, which changes recovery in P2.

## 001 · Create-only uploads in the first milestone

**Accepted · 16 December 2026**

The first milestone supports uploading new files, listing files and downloading them. Reject uploads to an existing name within the same namespace. Preserve the original file. Defer updates and user-visible revision history until a later milestone.

**Reasoning.** This lets us verify a complete transfer without requiring users to select a base revision or resolve stale updates. A user who wants to upload different contents must choose a new name for now.

**Acceptance criteria**

- Upload a file, list it and download identical bytes.
- Upload different bytes under the same name. Verify rejection and confirm that the original bytes remain available.
- When concurrent clients are supported, race two valid uploads for the same absent name. Under normal operating conditions exactly one succeeds.

## 002 · Reserve the destination before READY

**Accepted · 16 December 2026**

Only one upload at a time may hold a given (namespace, filename) pair. The server must acquire the reservation atomically before sending READY. Reject a competing request as busy before its client sends file bytes. Once the file is committed, reject new creates as already existing. Identical filenames in separate namespaces do not compete.

**Tradeoff.** This prevents duplicate transfers for the same destination. A stalled sender can temporarily block that name.

**Acceptance criteria**

- Race two requests for the same free destination. While one holds the reservation, only its client receives READY. The other receives a busy response and sends no payload.
- After a definitive abort, a fresh upload can acquire the name. A late completion from the old upload cannot publish or release the new reservation.

## 003 · Keep the reservation through finalization

**Accepted · 16 December 2026**

The transfer owns the reservation. If the client disconnects before the server receives the declared payload and the complete 32-byte digest, abort and release the name once pending work can no longer publish. Once both have arrived, continue verification and, if valid, publication even if the client disconnects. Keep the reservation until the outcome is definitive. A lost acknowledgement never reverses a commit.

**Acceptance criteria**

- Disconnect one byte short of the digest. No file becomes visible and the name becomes available after safe cancellation.
- Pause finalization after receiving a complete submission, then disconnect. A competing upload receives a busy response until finalization ends.
- With a valid digest and successful commit, the file remains visible. With an invalid digest, discard staging data and allow a fresh upload.

## 004 · Identify uploads after a lost acknowledgement

**Accepted · 16 December 2026**

The server generates a unique candidate revision ID before sending READY and includes it in READY. The client retains the ID for comparison after reconnecting. On successful publication, the server records that same ID in the committed metadata and exposes it in authorized LIST results. Each new attempt gets a fresh ID.

If publication is possible and the final reply is lost, report an unknown outcome and avoid automatic retries. A matching revision ID for the intended destination confirms publication. The filename alone is insufficient. An absent entry while finalization may still be running leaves the outcome unknown.

**Acceptance criteria**

- Pause publication, disconnect and reconnect. An early LIST without the revision must leave the outcome unknown. Resume publication and verify that LIST returns the exact ID from READY.
- Reject an upload with a bad digest, then publish a new upload under the same name. The new ID must differ and must never confirm the earlier attempt.

**Settled · 28 December 2026.** The client prints a pending revision ID and keeps it for the CLI session only. It is not saved to disk.

## 005 · File size in JSON metadata

**Accepted · 16 December 2026**

Each control message starts with a fixed 12-byte binary header. Multibyte integers use big-endian byte order.

| Byte offset | Field | Width |
| --- | --- | --- |
| 0 | Magic number | 4 bytes |
| 4 | Version | 1 byte |
| 5 | Message type | 1 byte |
| 6 | Flags, zero in V1 | 2 bytes |
| 8 | JSON metadata length in bytes | 4 bytes |

The metadata length counts only the encoded JSON bytes immediately following the header. Transfer metadata carries `file_size` as a nonnegative JSON integer counting only raw file bytes. Validate it exactly and reject out-of-range values before accepting the transfer. There is no separate payload length in the header.

The upload request ends after its JSON metadata. The server must be able to respond before receiving any file bytes. After READY the client sends exactly `file_size` bytes followed by the 32-byte SHA-256 digest. Even an empty file requires its digest.

**Acceptance criteria**

- A client that sends only a valid upload control message can receive READY without sending a body first.
- A zero-byte upload consumes just the digest after READY. The next command on the session parses correctly.
- Reject missing, negative, fractional or oversized upload sizes before READY.

## 006 · Bound metadata and paginate LIST

**Accepted · 16 December 2026**

| Resource | Limit |
| --- | --- |
| Encoded JSON metadata per control message | 64 KiB (65,536 bytes) |
| Filename | 255 bytes |
| Entries per LIST page | 100 |
| Raw file size | Configurable server maximum |

Validate the declared metadata length before allocating a buffer of that size. Check the file size independently before READY.

A LIST page must satisfy both the entry limit and the byte limit. Count the entire encoded JSON response, including any continuation cursor. When more entries remain, return a cursor so the client can request another page. A short page alone does not signal completion.

**Acceptance criteria**

- Reject a header declaring 65,537 metadata bytes before allocating the declared buffer.
- Reject a 256-byte filename and an upload exceeding the configured file limit.
- For 101 small entries in an unchanged namespace, retrieve every entry exactly once across pages.
- Force an early page break by reaching the byte limit. Verify the next page starts with the first omitted entry.

## 007 · Protocol errors and session reuse

**Accepted · 16 December 2026**

For a fully consumed control frame with a known next boundary, return an error and keep the connection open for an existing, reserved, missing or invalid filename, an excessive declared file size, insufficient storage detected before READY, or malformed JSON within that complete frame.

Close the connection for invalid magic, unsupported version, metadata exceeding 65,536 bytes, an unexpected message during a transfer, truncated payload, disk failure during payload transmission, transfer timeout or SHA-256 mismatch. Clean up failed transfers. A disconnect alone after complete submission still follows decision 003.

A wrong file length can shift the apparent boundary between file and digest. Even if the receiver consumed the declared byte count, a digest mismatch leaves alignment uncertain. V1 closes the session rather than attempting to find the next header inside arbitrary data.

**Acceptance criteria**

- Send malformed JSON in a complete, correctly sized control frame. Receive an error and successfully issue LIST on the same session.
- Declare oversized metadata and send no body. The receiver closes without waiting for the body.
- Supply an incorrect digest followed by bytes resembling a valid command. Confirm the session closes, the command never executes and the failed file remains unpublished.

## 008 · Require client READY before a download

**Accepted · 16 December 2026**

READY is bidirectional. The receiver of the file signals when transmission may begin.

1. The client sends DOWNLOAD.
2. The server responds with FILE_INFO, including the file size.
3. The client can check local space and prepare a temporary file. It sends READY to accept or declines before transmission.
4. Only after READY may the server send the advertised file bytes followed by the 32-byte SHA-256 digest.

The extra round trip lets a client decline a download before the server sends any file bytes. A free-space check cannot guarantee that later writes will succeed. Decision 007 still applies to mid-transfer disk failures.

**Acceptance criteria**

- Delay READY after FILE_INFO. The server sends neither file data nor the digest while waiting, even for an empty file.
- Decline because local staging failed. No payload is sent and the server releases download resources.
- Accept an empty file. The server sends the digest after READY.

## 009 · Transfer cancellation

**Accepted · 16 December 2026**

- After FILE_INFO, while the server awaits client confirmation, the client may send CANCEL instead of READY. The server releases the download resources, sends SUCCESS to acknowledge cancellation and returns to the request state. The client waits for SUCCESS before issuing another command.
- During payload or digest transmission, cancel by closing the connection. Discard incomplete staging data and safely release any reservation as described in decision 003.
- Once the receiver has the entire payload and digest, let verification and finalization finish. A disconnect cannot reverse a commit. Apply decision 004 if an upload outcome is unknown.

**Acceptance criteria**

- Cancel after FILE_INFO. No payload or digest is sent. After SUCCESS, LIST works on the same connection.
- Interrupt an incomplete upload or download. No partial file becomes visible.
- Disconnect after complete submission. Verification still runs and a successful commit survives.

## 010 · Close the session when cancelling a pending upload

**Accepted · 16 December 2026**

If the client cancels after sending UPLOAD while awaiting READY, it closes the connection without sending CANCEL. The client must reconnect and authenticate before issuing further commands. No extra upload confirmation is required. The server may already have sent READY and switched to reading file bytes.

The server abandons incomplete work and releases any reservation once it is safe to do so. A late worker result must never reactivate a cancelled upload or affect a new connection. Decision 009 still allows a client to decline a download after FILE_INFO while keeping the session open.

**Acceptance criteria**

- Interrupt before the server sends READY and again with READY in transit. In both cases no CANCEL frame enters the upload stream, no file is published and the name becomes available after cleanup.
- Reconnect, authenticate and upload under the same name after cleanup. Verify that a late completion from the first attempt cannot affect the second.

## 011 · Double buffering for server transfers

**Accepted · 16 December 2026**

Start with two reusable application payload buffers per active transfer. The aim is to overlap socket and file I/O while bounding buffered file data. The buffers are internal to the server and add no chunk framing or acknowledgements to the protocol. Any throughput benefit remains unmeasured.

- **Upload.** While a worker writes A, the event loop can receive file bytes into B. If B fills before A is released, pause further payload reads for this transfer. Resume when there is writable capacity.
- **Download.** While the event loop sends A, a worker can read ahead into B. Stop scheduling file reads when neither buffer is free. Preserve unsent bytes across partial writes.
- **Ownership.** Never reuse a buffer while a pending operation can still access it. Keep file bytes in order. Queued work must not create unbounded copies of the payload.

**Acceptance criteria**

- Stall an upload write and fill the other buffer. Verify that no third payload buffer is allocated and another admitted connection can make progress.
- Stall a download receiver, then resume it. Check that read-ahead stops at two buffers and that the downloaded bytes and digest match across a short final buffer.
- Disconnect during pending disk I/O. Verify that cleanup cannot recycle a buffer still in use.

**Sizing, settled 28 December 2026.** By default a buffer holds 64 KiB and 16 transfers can be active, so one transfer uses 128 KiB of payload capacity and all of them 2 MiB. This excludes TLS, socket buffers and other overhead. Both are server options.

## 012 · Allocate transfer buffers on demand

**Accepted · 16 December 2026**

Enforce a configurable server-wide limit on active transfers across uploads and downloads. Allocate the two payload buffers when admitting a transfer. Idle authenticated connections consume no transfer buffers. Defer preallocation unless measurement justifies it.

**Accounting rule.** Reserve a slot before allocating the pair. If setup fails, release acquired resources and return the slot. When a connection closes, outstanding work can still own buffers. Continue counting the slot until the transfer has finished or safely aborted and its buffers have been released. Otherwise repeated disconnects could exceed the intended memory bound.

With N slots and B bytes per buffer, the transfer buffers hold at most 2 × N × B bytes. This bounds only application payload capacity. Connection state, TLS, worker queues and kernel buffers have separate costs.

**Acceptance criteria**

- Open idle sessions and verify no transfer payload buffers are allocated.
- Mix uploads and downloads at the configured limit. Confirm no extra buffer pair is allocated.
- Disconnect while a worker still owns a buffer. Verify capacity is returned exactly once after safe cleanup.
- Fail the second allocation and verify the first buffer, slot and any associated filename reservation are released.

## 013 · Reject new transfers immediately at capacity

**Accepted · 16 December 2026**

When all transfer slots are occupied, respond to a valid, authorized UPLOAD or DOWNLOAD request with a recoverable ERROR carrying the code SERVER_BUSY. Reject before sending READY for an upload or FILE_INFO for a download. Keep the session usable for permitted commands such as LIST and for a later retry.

Do not queue the request, allocate payload buffers or retain a filename reservation for it. A client must issue a new request to try again. This policy avoids managing a waiting queue but gives retrying clients no guaranteed order.

**Acceptance criteria**

- With one configured slot occupied, request an upload and a download on a second session. Each returns SERVER_BUSY without beginning a transfer. LIST still works on that session.
- Free the slot. Neither rejected request starts automatically. A fresh valid request can now acquire the slot.

## 014 · Shared bounded FIFO worker queue

**Accepted · 16 December 2026**

All workers draw jobs from one bounded FIFO queue. A mutex protects the queue and idle workers wait on a condition variable. Workers remove jobs in enqueue order, release the mutex before doing I/O and leave all client socket operations to the event loop. Several workers can finish in a different order.

Each transfer has at most one disk job outstanding, including time queued or running. The event loop may use the other buffer for socket I/O while that job is outstanding. Process the completion before dispatching the transfer's next disk job.

When the queue fills, the event loop defers submission for admitted transfers and retries fairly as capacity returns. It never waits for queue space or spins on a full queue. Keep at most one pending submission per transfer using its existing buffers. Apply backpressure as in decision 011. The admission error SERVER_BUSY in decision 013 does not interrupt an admitted transfer.

**Acceptance criteria**

- With one worker and a one-entry queue, hold one job in progress and another queued. A third admitted transfer must resume after capacity returns without relying on new socket traffic.
- Under sustained load, deferred transfers make progress and no transfer submits duplicate jobs. Independent clients can finish out of order.
- Cancel a deferred transfer. A later retry must not dispatch its cancelled job.

## 015 · Wake the event loop with eventfd

**Accepted · 16 December 2026**

Register a shared Linux eventfd with epoll. Workers publish results to a synchronized completion queue before signaling eventfd. Workers also signal when removing a job changes the work queue from full to having space, so deferred work can resume before the job finishes.

On wakeup, the event loop reads eventfd, checks the completion queue and retries eligible submissions. The counter can combine several signals, including capacity changes. Never use its value as the number of results to remove. If processing is split across turns, keep remaining work scheduled so the loop cannot sleep with unprocessed results.

**Acceptance criteria**

- Publish several results and a capacity notification before the loop wakes. Process every result exactly once, even if epoll reports a single wakeup.
- Free a slot in a full work queue and hold the worker's new job open. A deferred submission can proceed without waiting for a result or socket traffic.
- Publish another result while the loop processes the previous batch. The result must be handled without requiring an unrelated event.

## 016 · Reserve completion capacity before dispatch

**Accepted · 16 December 2026**

Reserve one completion slot before making a job visible to workers. Each admitted job has room for one terminal result, including failure or cancellation. When no slot is free, defer dispatch fairly and continue servicing the event loop. Workers never need to wait for space to report a result.

Count all reserved slots against the configured capacity, including jobs awaiting enqueue, queued or running jobs and results the event loop has yet to finish processing. The limit bounds result count. Variable-size data still needs its own bounds.

- If enqueue fails, return the unused reservation immediately. Retry only after reserving again.
- After dispatch, keep the reservation until the event loop settles the job. A disconnect alone cannot free it. Even a result that no longer needs a reply requires cleanup.
- Release the slot exactly once and retry deferred work when capacity returns. An eventfd wakeup alone releases no slots.

**Acceptance criteria**

- Set capacity to one. Hold the first result unprocessed. A second job remains deferred even with an empty work queue. Processing the first result allows the second submission.
- Force enqueue failure after reservation. Verify that the available capacity returns to its previous value.
- Disconnect during an active job. Its result can still be published, consumed and cleaned up without leaking or double-releasing capacity.

## 017 · Connection identity and transfer lifetime

**Accepted · 16 December 2026**

The event loop exclusively owns connection objects, sockets and their protocol state. Assign a monotonically increasing 64-bit connection ID unique within the server process. Each operation also has its own ID. A worker receives only the resources its job needs and returns both IDs with its result. Never retain raw pointers to connection objects in workers or route a result by socket descriptor alone.

Before updating a live connection or sending a reply, the event loop must match both the connection and its operation. A missing or stale match suppresses delivery. Still settle the original job, preserve any required finalization under decision 003 and release the original resources exactly once. Transfer resources can outlive the socket. The public revision ID in decision 004 serves a separate purpose.

**Acceptance criteria**

- Disconnect A while its job is active. Reuse the descriptor for B and deliver A's result. B receives no reply or state change from A's operation.
- On the correct connection, inject a mismatched operation ID. The current operation remains untouched.
- Close the connection after a complete upload but before verification finishes. A valid transfer can still commit and all resources are reclaimed once.

## 018 · Typed messages and one connection table

**Accepted · 21 December 2026**

The codec exposes one C++ struct per V1 message, held in a `Message` variant, instead of raw JSON. The decoder returns exactly one outcome per call. A rejected frame keeps its message type. Fatal framing errors and recoverable request errors have separate types, and each request error maps to its wire ERROR code. A field of the wrong JSON type is INVALID_REQUEST, where a non-string filename or cursor was INVALID_NAME or INVALID_CURSOR. Frame layouts, schemas and every other error are unchanged.

Both sides track the exchanges with one `Conversation` table, keyed by phase and sender. It replaces the upload-only gate. Body accounting advances only by bytes a socket actually accepted or delivered, so a short write or would-block counts nothing twice. [ARCHITECTURE.md](ARCHITECTURE.md#codec-and-connection-phases) lists the phases.

**Reasoning.** With raw JSON, every client and server handler would extract fields by name and trust that validation ran earlier. The upload gate returned one boolean for both a recoverable ERROR and a protocol violation, and it discarded the revision ID that decision 004 requires the client to keep. Counting bytes when they were handed out, before the socket wrote them, left exact-once accounting to the caller.

**Tradeoff.** The configured file maximum stays in the decoder until T3 adds server admission. The table closes the connection in cases the wire contract leaves open, listed below.

**Acceptance criteria**

- Decode and re-encode a fixed corpus with the previous codec and this one. Results match except that a non-string filename or cursor is INVALID_REQUEST instead of INVALID_NAME or INVALID_CURSOR.
- An ERROR before upload READY returns both sides to idle. A SUCCESS, an empty READY or a malformed READY closes the client.
- CANCEL cannot be sent while an upload waits for READY. No body byte moves before READY, even for an empty file.
- A short write advances the body only by the bytes written. The payload and digest are counted separately.

**Approved defaults · 21 December 2026.** The owner approved these four cases, which the wire contract left open.

- A malformed frame outside idle, such as READY or CANCEL after FILE_INFO, closes the connection. The alternative is ERROR, which is unsafe after READY because the peer may already expect raw bytes.
- A request other than AUTH before authentication closes the connection.
- A malformed AUTH receives ERROR and then the server closes, as for failed authentication.
- The conversation checks that upload SUCCESS carries a revision ID. The client keeps the revision ID from READY and compares it with the one in SUCCESS. A mismatch closes the connection and reports the publication outcome as unknown, as in decision 004. The client never retries the upload automatically. T3 implements this comparison in the client.

## 019 · Checkpoint the user database after each change

**Deferred · 29 December 2026**

While the server runs, a new user, token or revocation may exist only in `auth.db-wal`. If that file is lost after a crash, or left out of a backup, `auth.db` alone is a valid older database. Nothing in it shows that later changes existed, so a revoked user or a replaced token can work again.

The proposal is to move the log into `auth.db` with a checkpoint after every change made by a `user` command. The owner deferred it. The current behaviour and its limits stay as [USAGE.md](USAGE.md#backup-and-recovery) describes them.

**Reasoning.** SQLite itself recovers the log after a crash, so only losing or omitting the file causes the problem. The documented backup procedure avoids that.

**Tradeoff.** A checkpoint cannot finish while a lookup still reads the older state, so a command would have to retry and to report a change that is made but not yet checkpointed. With a rollback journal instead of a log, every confirmed change would be in `auth.db` itself, but lookups and changes would block each other. A change counter kept elsewhere would also detect an older `auth.db`, but adds state that must stay consistent across two files.

**Reconsider** if the server has to survive the loss of single files, or if backups are taken while it runs.

## 020 · Set aside objects without a record

**Accepted · 29 December 2026**

Recovery used to delete every object that no record mentions. Such an object is left by a publication that was interrupted before its commit, but also by a commit that the database lost, for example with `store.db-wal` or after an older `store.db` was put back. The second kind was acknowledged, and nothing in the object tells the two apart.

Recovery now moves these objects to `store/lost/` and logs how many. If a restored database mentions an object there, recovery moves it back. It never replaces a file. If `store.db` is missing, objects in `store/lost/` keep the server from creating a new one, like those in `store/objects/`. An object that cannot be moved stays in place, and the server logs that and starts. Staging files are still deleted, because no acknowledged upload has one. Publication does not change.

**Reasoning.** Deleting is the only step that cannot be undone, and recovery cannot know that it is safe.

**Tradeoff.** The administrator has to delete files from `store/lost/`, which grows by at most the uploads being published at each crash, or by everything that a database lost. An object there has no name or owner, and only its database can tell them. Leaving objects in place would be simpler, but would hide them among live files. Marking objects as acknowledged could tell the two kinds apart, but changes every publication.

**Acceptance criteria**

- Lose the log of the database after acknowledged uploads. No file is deleted, and restoring the database with its log makes them available again.
- Interrupt recovery at any synchronization. Every object still exists, and the next recovery completes.
- Block the move with a file, a link, an object of the same name or a failing disk. The object stays, and the server starts and logs it.
