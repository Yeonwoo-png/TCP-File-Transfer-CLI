# TCP Transfer CLI — decision log

Decisions 001–018 remain in force, except where a later decision replaces them. On 17 December 2026 the owner approved [P1](PROTOCOL.md) and [P2–P3](ARCHITECTURE.md) with two clarifications. Decision 007 takes precedence over STORE_FAILED on any digest mismatch. Under decision 003, every pending write must complete successfully before final verification and publication. On 21 December 2026 the owner approved decision 018, which changes the codec interface and the ERROR code for a field of the wrong JSON type. Frame bytes are unchanged. Decision 019 is deferred and changes nothing yet. On 29 December 2026 the owner approved decision 020, which changes recovery in P2. On the same day the owner approved decisions 021–024, which change timeouts, revocation, the space one user can take and the worker queue of decision 014. Later that day the owner approved amendments to decisions 022–024 and decision 025, which replaces decision 016 and the queue limit of decision 014. On 30 December 2026 the owner approved a clarification of the acceptance criteria of decision 021, which changes no limit and no behaviour.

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

**Accepted · 16 December 2026. Amended by decisions 024 and 025 · 29 December 2026**

The queue limit and the deferral rules are replaced by [decision 025](#025--keep-waiting-jobs-in-one-list). One job per transfer, and no I/O under the mutex, remain.

All workers draw jobs from one bounded FIFO queue. A mutex protects the queue and idle workers wait on a condition variable. Workers remove jobs in enqueue order, release the mutex before doing I/O and leave all client socket operations to the event loop. Several workers can finish in a different order.

Each transfer has at most one disk job outstanding, including time queued or running. The event loop may use the other buffer for socket I/O while that job is outstanding. Process the completion before dispatching the transfer's next disk job.

When the queue fills, the event loop defers submission for admitted transfers and retries fairly as capacity returns. It never waits for queue space or spins on a full queue. Keep at most one pending submission per transfer using its existing buffers. Apply backpressure as in decision 011. The admission error SERVER_BUSY in decision 013 does not interrupt an admitted transfer.

**Acceptance criteria**

- With one worker and a one-entry queue, hold one job in progress and another queued. A third admitted transfer must resume after capacity returns without relying on new socket traffic.
- Under sustained load, deferred transfers make progress and no transfer submits duplicate jobs. Independent clients can finish out of order.
- Cancel a deferred transfer. A later retry must not dispatch its cancelled job.

## 015 · Wake the event loop with eventfd

**Accepted · 16 December 2026. Amended by decision 025 · 29 December 2026**

Workers no longer signal free queue space, because submissions never wait for it. The rules for results remain.

Register a shared Linux eventfd with epoll. Workers publish results to a synchronized completion queue before signaling eventfd. Workers also signal when removing a job changes the work queue from full to having space, so deferred work can resume before the job finishes.

On wakeup, the event loop reads eventfd, checks the completion queue and retries eligible submissions. The counter can combine several signals, including capacity changes. Never use its value as the number of results to remove. If processing is split across turns, keep remaining work scheduled so the loop cannot sleep with unprocessed results.

**Acceptance criteria**

- Publish several results and a capacity notification before the loop wakes. Process every result exactly once, even if epoll reports a single wakeup.
- Free a slot in a full work queue and hold the worker's new job open. A deferred submission can proceed without waiting for a result or socket traffic.
- Publish another result while the loop processes the previous batch. The result must be handled without requiring an unrelated event.

## 016 · Reserve completion capacity before dispatch

**Replaced by decision 025 · 29 December 2026. Accepted · 16 December 2026**

Replaced by [decision 025](#025--keep-waiting-jobs-in-one-list). A result that no longer needs a reply still has to be cleaned up exactly once.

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

## 021 · Require a minimum transfer rate

**Accepted · 29 December 2026. Clarified · 30 December 2026**

The standard for this decision and the related ones: one authenticated user, whether faulty, selfish or using a leaked token, must not deny service to other users. Limits count per user across all connections and tokens. Several users acting together are out of scope.

Any byte used to renew the 60-second transfer timeout, so one byte a minute could hold a transfer slot for years. Now a client must keep up a minimum rate, measured in windows.

- **Window.** A window is `--transfer-timeout` long, 60 seconds by default. The minimum progress is that length times `--min-transfer-rate`, by default 65,536 bytes per second, so 3.75 MiB. Moving that much file data starts a new window. Any excess is not carried over. If less than the minimum remains, the transfer has to finish within the current window.
- **Fixed steps.** Sending READY, sending FILE_INFO, waiting for the client's READY or CANCEL, and the body with its digest each start with one fresh window. Only the body can renew it. Control bytes never do.
- **Server waits.** The window pauses while the client can do nothing because both upload buffers are full or no download data is ready. It continues with the same time left and the same progress.
- **Expiry.** The server closes the connection, as decision 007 requires for a timeout. It logs one line with the direction, the bytes moved and the reason, but no user name, file name or credential. The existing limit on log lines applies.
- **Configuration.** The server refuses to start if the rate is not positive or if rate times window overflows.

**Reasoning.** A window needs one counter and one saved duration per connection, and it scales with the file size. An average since the start would let a fast beginning pay for hours of dribbling. A fixed maximum duration would end honest large files, which cannot resume. Evicting the slowest transfer could end one that is nearly complete.

**Tradeoff.** A client at exactly the minimum can still hold a slot for about 45 hours with a 10 GiB file. The limit on transfers per user is what keeps slots free for others. The rate is approximate: a download counts bytes that the kernel accepted, which arrive in bursts, and a short window makes that worse. A disk that never answers still holds a slot, as decision 024 explains.

**Acceptance criteria**

- Send or receive one byte at a time below the minimum. The transfer ends after one window and its slot and name become free.
- Start fast, then dribble. The early speed earns no extra time.
- Fill both buffers repeatedly while the disk is held. Each wait preserves the time left and the progress, and a wait longer than the window does not end the transfer.
- Read a reply one byte at a time. It does not extend the step.
- Measure in both directions at default settings with a deliberately slow peer. At 96 KiB/s a transfer is never cut off. At 32 KiB/s it is always cut off within three windows of client time, 180 seconds by default. *(Clarified.)* The server has to end it by then, as defined below. Record the actual cutoff in MEASUREMENTS.md. If downloads fail, try `TCP_NOTSENT_LOWAT` and return to the owner before changing the default.

**Clarified · 30 December 2026.** The end of a slow transfer has three moments, and the three windows apply to the first.

- **The server ends the transfer.** It notices that the window has run out and closes the connection. Client time is the time in which the window runs. It starts with the body and leaves out server waits.
- **The server releases what the transfer held.** Its slot, buffers and name become free right after the close, or once a disk job that is still running returns, as decisions 012 and 024 describe.
- **The client sees the connection end.** A client that reads slowly first gets what the kernel already holds, so it can notice minutes later. The criterion does not limit this. By then the transfer no longer holds a slot.

**Conditions and limits.** The criterion was measured over loopback TLS on one machine, with the default rate and window and a client that reads at a steady rate. The server ended all 55 downloads at 32 KiB/s within 121 seconds, also with larger socket buffers. Clients with default buffers noticed after 189 to 206 seconds. [MEASUREMENTS.md](MEASUREMENTS.md#when-a-slow-transfer-ends) has the details.

- Kernel buffering can earn a download more windows than its client's rate would. To pass 180 seconds at 32 KiB/s, the kernel would have to hold at least 5.6 MiB at one time and accept it at the right moments. With default buffers it held at most 4.2 MiB. A client that asked for a larger receive buffer reached 11.8 MiB and was still ended within 116 seconds. So the measurements meet the target, but do not prove it for every client and kernel setting.
- Closer to the minimum rate a download can last longer. At 60 KiB/s the longest took 210 seconds. The criterion sets no limit there.
- A slow physical network was not measured.

## 022 · Stop active transfers after a revocation

**Accepted · 29 December 2026. Amended · 29 December 2026**

Revoking a user or replacing a token used to let admitted transfers finish. With a leaked token, a download could go on for hours. The regular check of idle sessions now covers active transfers too and stops those whose identity is revoked. It runs about every 5 seconds.

- **Three answers.** An authorization check returns Allowed, Revoked or Unknown. Revoked covers a replaced token. Unknown means that the user database could not answer. Login tells a wrong token from Unknown in the same way.
- **New work.** On Unknown, a login or request is refused by closing the connection without a reply. FORBIDDEN is only for a definite denial.
- **Existing sessions.** While checks give no complete answer, idle sessions and active transfers continue for up to 60 seconds, counted from the start of the first such check. If no check has completed by then, the server closes them. This covers a check that returns Unknown and one that never returns. Only a check that completes with definite answers ends the period. The 60 seconds are not configurable.
- **One check at a time.** A check ends at its first Unknown, because the fault concerns the database and not one user. Sessions already found to be revoked are still stopped.
- **One rule for ending connections.** *(Amended.)* A server stop, a revocation and the 60-second limit end connections in the same way. The server first reads what is already there. It then keeps a connection only while a completely read upload awaits its result, or while the last reply of an exchange is being sent, and closes it right after. It closes every other one at once, including a download that lacks only its digest.
- **What counts as complete.** *(Amended.)* An upload is complete once the server has read its last digest byte, not when that byte reaches the machine. It is then verified and published as decision 003 requires. If the disk is slow, the end of an upload can still wait in the network. TLS hides how much that is, and reading on would let a revoked client keep sending.
- **Waiting requests.** *(Amended.)* A request that still waits for storage is closed without a reply. At the 60-second limit, logins in progress are left alone.
- **Log.** Each check that stops transfers writes one line with their number and no names.

**Reasoning.** A revocation should contain a leaked token without a second command that the administrator has to remember. Stopping everything at the first Unknown would let a brief database fault end every transfer. Waiting without a limit would let a lasting fault cancel the revocation.

**Tradeoff.** Replacing a token as a routine also stops that user's transfers. An upload that completes between the revocation and the next check is still published. If the user database stays unreadable, honest transfers end too, although by then no new request would be accepted either.

The check does not wait for slow storage, because [decision 024](#024--keep-slow-storage-from-blocking-other-users) gives it a queue of its own.

**Acceptance criteria**

- Revoke a user during an upload and a download, and replace a token likewise. Both end at the next check, and their slots, names and promised space become free. Other users' transfers and sessions with the new token continue.
- Revoke after the last digest byte but before publication. The client receives SUCCESS, then the connection closes.
- Make the user database unreadable. Logins and requests close without FORBIDDEN, and transfers continue. Restore it within 60 seconds and they finish. Leave it and they end. A check that never returns ends them after the same time.
- Revoke a user whose LIST waits for storage. The connection closes without a reply, and the LIST never runs if it had not started.
- Revoke during the publication of a completely read upload. SUCCESS arrives, and the connection closes without waiting for the next check.
- With many sessions and a locked database, one check waits for at most one lookup.

## 023 · Limit the disk space of one user

**Accepted · 29 December 2026. Amended · 29 December 2026**

The server used to compare only the total of all promised space with the free space. One user could declare eight files of 10 GiB, send nothing and hold 80 GiB, so that others got NO_SPACE. Reconnecting renewed this without end. The standard is that of decision 021.

- **Share of the promises.** The promised space of one user, including the new upload, may be at most half of what is available to that user: the free space, less the 16 MiB database reserve, less the space promised to other users. The half is not configurable. The check of the total stays.
- **Optional total.** `--space-per-user BYTES` limits what one user has in the store, with the same limit for everyone. It is off by default. It counts published files and the full declared size of each unfinished upload, including one whose commit is uncertain. Every file counts 4 KiB more than its size. Files in `store/lost/` have no owner and do not count.
- **Settling uncertain uploads.** *(Amended.)* When any upload begins, the server settles all uncertain ones, whoever they belong to. This frees their names, removes files that were not published and ends double counting. Settling the database resolves all earlier commits at once, so settling one name at a time gained nothing. If it fails, the names stay reserved and the new upload goes on under the usual limits. While something is uncertain, a new upload waits for the database writer.
- **At admission only.** An upload that was admitted is never stopped by either limit. Lowering the total deletes nothing and leaves LIST and downloads alone.
- **Refusal.** Both limits answer NO_SPACE before READY and keep the session. The protocol does not change.

**Reasoning.** A share adapts to the size of the disk, where a fixed number of bytes would be too much on a small one and too little on a large one. Promising space only as data arrives would make empty declarations free, but honest uploads could fail near their end and cannot resume. The extra 4 KiB keeps empty files from being free. The total is computed from the records at each admission, because a stored sum could drift from them.

**Tradeoff.** A file larger than half of the available space is refused even if nobody else uses the server. Exempting a first upload would let one empty declaration block a nearly full disk again. Without the optional total one user can still fill the disk with real files, and there is no command to delete them. That is an exception to the standard, because any default would be a guess that leaves honest users stuck. NO_SPACE does not say which limit applied. An upload may count twice for a moment while it is published, which can refuse another one near the limit but never lets the total be exceeded.

**Acceptance criteria**

- With 40 GiB available, one user can promise 20 GiB in any number of uploads and no more. A second user can then still promise 10 GiB.
- Race uploads of one user on several connections. Their promises never exceed the share, nor their files the total.
- Write part of an upload under a total. The written part still counts. Abort it, and all of it is free again.
- Leave a commit uncertain. It counts until it is settled.
- Leave a commit uncertain although its record is visible. The user's next upload under another name counts it once.
- Create empty files under a total. They are refused once their 4 KiB each reach it.
- Restart with a lower total than a user already has. LIST and downloads work, and uploads get NO_SPACE.

## 024 · Keep slow storage from blocking other users

**Accepted · 29 December 2026. Amended · 29 December 2026**

All jobs used to share one queue and four workers, and each transfer can have one job in progress. One user's eight transfers could occupy every worker with slow disk work. Others could then neither log in nor start a request, and revocations were not noticed. The standard is that of decision 021.

- **Identity jobs have their own queue** with one thread. These are logins, the regular check for revocations and the check of the user before every request. They read only the user database.
- **The user first.** *(Amended.)* Every request first runs an identity job. Only if the user is allowed does the server look for a free slot, and only then does a storage job start. Storage jobs no longer read the user database, so a slow one cannot occupy the storage workers. The check is older when the storage job runs. The rule in decision 022 covers a revocation in between. [Decision 025](#025--keep-waiting-jobs-in-one-list) now defines the order of jobs and what counts toward the share.
- **Storage jobs of one user** run on at most half of the workers, rounded down but at least one. This includes admission, LIST, and the publication and cleanup of transfers whose client has gone. The default number of workers rises from 4 to 8, so one user can still occupy four.
- **Order.** The event loop holds back jobs of a user who is at the limit and starts the oldest job of a user who is not. Each user's jobs keep their order. Holding a job back counts as a server wait under decision 021.
- **Login limit.** Waiting for the login check still counts toward the 10 seconds. That limit protects the server from connections that have not logged in, so it does not follow the rule for server waits.
- **A storage call that does not return.** The server logs one line once a job has run for 60 seconds, and nothing else. The transfer keeps its slot, buffers and name until the call returns or the server restarts.

This amends decision 014, which put all jobs in one first-in, first-out queue. Its other rules and decisions 015–017 apply to both queues. It also settles the point left open in decision 022.

**Reasoning.** More workers in one queue would help only while their number stays above the number of transfers. Priority in one queue does not help once every worker is waiting for the disk. A queue for identity jobs alone would let others log in and then wait for everything else. One identity thread is enough, because the user database answers one lookup at a time. A thread that waits in the kernel cannot be cancelled and still owns its buffer and file, so freeing its slot would break decisions 003 and 012.

**Tradeoff.** All users still share one disk, and publications share one database writer. Others can be slowed down, but not kept from the workers. A user's own LIST waits behind that user's uploads. With one worker there is no protection between users. A disk that hangs completely can also stop identity jobs.

**Reconsider** starting to write data back during an upload, for example with `sync_file_range`, if large uploads on slow disks end in an unknown outcome because the final synchronization outlasts the client's timeout.

**Acceptance criteria**

- Block the disk while one user fills their share of the workers. Another user can log in, list, upload and download, and a revocation still takes effect.
- Hold back several jobs of one user. They run in order as that user's jobs finish, without new socket traffic. Cancel one, and it never runs.
- Disconnect a user during storage jobs. The jobs count toward the share until they finish, and the share is then free again exactly once.
- Hold one storage job for more than 60 seconds. One line is logged, and the transfer completes once the job returns.
- Run the benchmark before and after on the same machine, with a second user for the LIST requests. Upload and download throughput stay within 10 percent. Otherwise return to the owner before changing the share or the number of workers.
- Hold every user lookup while an admitted upload finishes. It is published and answered.
- Revoke a user, then request a transfer. The user gets FORBIDDEN and never holds a slot.

## 025 · Keep waiting jobs in one list

**Accepted · 29 December 2026. Replaces the queue limit of decision 014 and all of decision 016. Amends decisions 015 and 024.**

Decision 014 limited the queue to 64 jobs and decision 016 limited unfinished results to 128. A job that did not fit waited in the event loop instead, in a list without a limit. So the two limits moved waiting jobs without reducing them, and needed a refusal, a retry and an extra wakeup. The limit per user from decision 024 was applied outside the module that runs the jobs.

- **One list.** `Workers` holds every waiting job of its pool and accepts every submission. The identity thread and the storage workers each have their own list.
- **What bounds it.** An operation has at most one job, waiting, running or finished but not yet handled. Every connection has at most one operation. An operation without a connection is a transfer, the regular check for revocations, or a job that was running when its client left. So connections, transfers and threads bound the lists, and no separate capacity is needed.
- **Share.** A free storage worker takes the oldest job of a user who has fewer jobs running than the share allows. Only running jobs count, and a job stops counting as soon as it ends.
- **Cancellation.** A job that has not started can be cancelled. It then never runs, and what it owned is released by a cleanup job. A job that has started always finishes. The jobs of an upload that the server has read completely are never cancelled because its client left.
- **Results.** Room for the result is set aside at submission, so a worker can always report it. The eventfd signals results only.

**Reasoning.** The rule of one job per operation already limited memory. Limits that hand their overflow to an unlimited list add states to test, not protection. With the share inside `Workers`, it can be tested without a server.

**Tradeoff.** The bound now depends on the event loop keeping its rule, so a test has to watch it. Choosing a job can mean passing over every waiting job of users at their limit, at most a few hundred with the default limits.

Workers also no longer wait for the event loop, so under load each of its turns has more finished jobs to handle, and small requests wait longer. With 16 transfers of 64 MiB, the median LIST of another user rose from 0.28 to 1.79 ms. Counting unhandled results toward the share brought it to 0.6 ms in a trial, but downloads became about 12 percent slower. The owner accepted the longer LIST. [MEASUREMENTS.md](MEASUREMENTS.md) has the numbers.

**Acceptance criteria**

- Submit far more jobs than there are workers. Each runs exactly once, and each user's jobs start in order.
- Let one user fill the share. That user's next job starts when one ends, even if the event loop has not handled the result yet. Other users' jobs pass meanwhile.
- Race cancellation against the start of a job. It is either cancelled or runs, never both.
- Connect, request and disconnect repeatedly while the disk is held. The number of jobs stays within the bound.
- Run the benchmark against commit f3e8541. Upload and download throughput stay within 10 percent. Otherwise return to the owner.
