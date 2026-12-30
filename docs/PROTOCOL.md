# TCP Transfer CLI · V1 wire contract

**P1 approved · 17 December 2026.** This V1 contract specifies the wire values, schemas, error names and exchange endings for decisions 001–010 and 013. **Amended · 21 December 2026** under decision 018 and **29 December 2026** under decision 022. A field of the wrong JSON type is INVALID_REQUEST.

## Accepted boundaries

Control frames have a 12-byte header followed by the stated number of JSON bytes. Multibyte integers are big-endian. File bytes are streamed separately. Process one request at a time. Preserve partial reads and writes and any remaining bytes across state transitions. The wire has no per-buffer headers.

| Offset | Width | Meaning | V1 encoding |
| --- | --- | --- | --- |
| 0 | 4 | Magic | ASCII TCLI |
| 4 | 1 | Version | 1 |
| 5 | 1 | Message type | Numeric table below |
| 6 | 2 | Flags | Zero in V1 as agreed |
| 8 | 4 | Encoded JSON length | Unsigned. Maximum 65,536 bytes as agreed |

The declared file size counts raw payload bytes only. A successful body contains exactly that many bytes followed by 32 raw SHA-256 bytes, including for an empty file. A receiver never waits for the body before the READY handshake. Check metadata size before allocation. Validate the configured file maximum before transfer.

## P1 · Message registry

Numbers below are decimal. Each message has a UTF-8 JSON object. Use the two bytes `{}` when there are no fields. Fields are required unless marked optional. Reject duplicate keys and unexpected fields in V1. Never log token contents.

| ID | Message | Sender | Metadata |
| --- | --- | --- | --- |
| 1 | AUTH | Client | token, only over verified TLS |
| 2 | UPLOAD | Client | filename, file_size |
| 3 | DOWNLOAD | Client | filename |
| 4 | LIST | Client | cursor optional |
| 5 | DISCONNECT | Client | Empty object |
| 6 | READY | Receiver | Server gives revision_id for upload. Client sends empty object for download. |
| 7 | FILE_INFO | Server | filename, file_size, revision_id |
| 8 | LIST_RESULT | Server | entries array, next_cursor optional |
| 9 | SUCCESS | Server | revision_id for upload, otherwise empty object |
| 10 | ERROR | Server | code, optional human-readable message |
| 11 | CANCEL | Client | Empty object while responding to FILE_INFO |

**Data rules.** A filename is a single case-sensitive UTF-8 component of 1–255 bytes after JSON decoding. Reject dot, dot-dot, slash, backslash, NUL and control characters. Compare exact bytes without normalization. Derive the authorized namespace from the session. Treat revision IDs and cursors as opaque nonempty strings. Limit IDs to 128 encoded ASCII characters and cursors to 1,024 ASCII characters. Parse file_size as an exact nonnegative decimal integer with no fraction, exponent or floating conversion. Cap at the lesser of the configured maximum and 2⁶³ − 1 for SQLite integer storage. JSON strings are not numbers. A field of the wrong JSON type is INVALID_REQUEST, not INVALID_NAME or INVALID_CURSOR.

**LIST.** Return authorized committed entries with filename, file_size and revision_id. Order by filename bytes. Resume strictly after the last returned name in the same authorized namespace. Limit each page to 100 entries and 65,536 total encoded JSON bytes including the cursor. Omit next_cursor only on the last page. Reauthorize each request. Under concurrent creates, entries inserted behind the cursor may require a fresh listing.

## Exchanges

1. **Session.** After verified TLS, AUTH expects SUCCESS or an authentication error. Reject failed authentication and close. DISCONNECT at idle closes the session.
2. **Upload.** UPLOAD ends after metadata. Reject invalid requests before READY. On acceptance send READY with the reserved candidate revision ID. Receive the exact body and trailer. After successful durable publication, send SUCCESS with the same ID. To cancel while waiting for READY, the client closes the connection. Never send CANCEL into a stream that might already expect file bytes.
3. **Download.** DOWNLOAD yields ERROR or FILE_INFO. After FILE_INFO the client replies with CANCEL and waits for SUCCESS to reuse the session, or sends READY. Only after READY does the server send the body and trailer. The trailer ends a normal download with no further control reply. Client success requires local verification and publication.
4. **Interruption.** Close to cancel mid-body. After full submission the server completes verification and eligible publication even if the socket closes. If the upload result is unknown, display the revision ID. Compare it with an authorized LIST entry after reconnect. Never retry automatically. A name match alone is insufficient.
5. **Capacity.** SERVER_BUSY precedes upload READY or download FILE_INFO. No waiting list. Internal worker pressure is handled by pausing the admitted transfer.

## Errors

- **Recoverable at a known boundary.** Send ERROR and accept another request. Codes include INVALID_REQUEST, INVALID_NAME, NAME_BUSY, ALREADY_EXISTS, NOT_FOUND, TOO_LARGE, NO_SPACE, INVALID_CURSOR and SERVER_BUSY. Malformed JSON inside a fully consumed request with a valid header falls here.
- **Denied.** Send ERROR with FORBIDDEN, then close. This answers a failed AUTH, and any request after the user was revoked or the token replaced. A transfer that was already admitted is stopped by closing the connection, unless the server has read the upload completely: that one still gets its result first. A request that still waits for storage is closed without a reply.
- **Unknown authorization.** If the server cannot read its users, it closes the connection without a reply to AUTH or to a request. No work was started.
- **Fatal.** Close on bad magic or version, nonzero V1 flags, unknown message type, oversized metadata, truncated content, unexpected transfer state, timeout, an I/O failure inside a raw stream or digest mismatch. Do not inject an ERROR frame into raw file bytes. A digest mismatch always takes precedence over STORE_FAILED. Close and discard the failed upload without interpreting trailing bytes as commands.
- **After successful verification.** Return ERROR with STORE_FAILED only for a definitive storage failure with intact framing. If the commit outcome is uncertain, close and reconcile. Never assert a definitive failure based solely on a lost response.

## Test vector

An UPLOAD for the empty file named a has this exact 30-byte metadata representation, without a trailing newline.

```json
{"filename":"a","file_size":0}
```

Its 12 header bytes in hexadecimal are `54 43 4c 49 01 02 00 00 00 00 00 1e`. That is a complete 42-byte request. The sender waits for READY before sending the 32-byte digest of the empty payload. Other legal JSON layouts must count their actual encoded bytes.

See [RFC 9293 §3.7](https://www.rfc-editor.org/rfc/rfc9293.html#section-3.7) for stream segmentation and [RFC 8259](https://www.rfc-editor.org/rfc/rfc8259.html) for JSON syntax.
