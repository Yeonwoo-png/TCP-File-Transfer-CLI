# TCP File Transfer CLI

A durable file server and an interactive client for Linux, written in C++20. They speak a [custom binary protocol](docs/PROTOCOL.md) over TCP and TLS 1.3.

One `epoll` thread handles all socket I/O, and a bounded pool of storage workers handles the disk. Double buffering lets the network and disk I/O of a transfer overlap while it holds at most two fixed-size buffers. The receiver verifies every file with SHA-256. After a crash, the server recovers from interrupted uploads when it restarts.

Version 1 is feature complete, but it has been tested on only one machine. Read the [known limitations](#known-limitations) before you rely on it.

[Quick start](#quick-start) · [Security](#authentication-and-tls) · [Architecture](#architecture) · [Durability](#file-integrity-and-storage-durability) · [Performance](#performance) · [Testing](#testing) · [Limitations](#known-limitations) · [Documentation](#documentation)

## Features

- **Private storage.** Each user uploads, downloads, and lists files in a separate namespace.
- **Create-only files.** Neither the server nor the client overwrites an existing file.
- **Managed access.** An administrator can add users, replace tokens, and revoke users while the server runs.
- **Fair sharing.** Limits for each user keep transfer slots and storage workers available to others.
- **Protection from stalled clients.** A transfer that stays below the minimum rate loses its slot.
- **Scriptable client.** Commands can come from a terminal, a pipe, or a file, and the exit status reports failures.

## Requirements

- Linux and a C++20 compiler
- CMake 3.24 or newer
- OpenSSL 3.0 or newer
- SQLite 3.37 or newer
- nlohmann/json 3.11 or newer. CMake downloads a pinned release if it finds none.
- For the tests, `bash` and the `openssl` command. Without the `sqlite3` command, the end-to-end test skips some checks.

CI installs these packages on Ubuntu 24.04:

```sh
sudo apt-get install g++ cmake libssl-dev libsqlite3-dev nlohmann-json3-dev openssl sqlite3
```

## Build and install

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
```

Release builds enable stack protection, `_FORTIFY_SOURCE`, libstdc++ assertions, position-independent executables, and full RELRO.

Install both programs into `/usr/local/bin`:

```sh
sudo cmake --install build
```

To install them into `DIR/bin` instead, add `--prefix DIR`.

## Quick start

This example runs both programs on one machine, directly from the build directory.

1. Create a working directory and a self-signed certificate for `localhost`.

   ```sh
   mkdir build/demo
   cd build/demo
   openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 30 \
       -keyout key.pem -out cert.pem -subj /CN=localhost -addext subjectAltName=DNS:localhost
   ```

2. Create a user. The command prints the token once, and `umask` keeps the token file private.

   ```sh
   (umask 077; ../tcli-server user add alice --data ./data > alice.token)
   ```

3. Start the server. It prints `Listening on port 7443`.

   ```sh
   ../tcli-server serve --data ./data --cert cert.pem --key key.pem --listen 127.0.0.1
   ```

4. In a second terminal, go to `build/demo` and connect.

   ```sh
   echo "hello" > notes.txt
   ../tcli --ca cert.pem --token-file alice.token localhost
   ```

5. Transfer a file at the prompt. Your revision ID will differ, and it is shortened here.

   ```text
   Connected to localhost. Type help for the commands.
   tcli> upload notes.txt
   Uploaded notes.txt, revision e566b034...
   tcli> list
   6	e566b034...	notes.txt
   tcli> download notes.txt copy.txt
   Saved copy.txt, 6 bytes
   tcli> quit
   ```

The same commands work from a pipe or a file:

```sh
printf 'upload notes.txt second.txt\nlist\n' | ../tcli --ca cert.pem --token-file alice.token localhost
```

Press Ctrl-C to stop the server. The [usage guide](docs/USAGE.md) covers the options, exit statuses, backup, and recovery.

## Authentication and TLS

**Certificates.** The server needs a certificate chain (`--cert`) and an unencrypted private key (`--key`). The certificate must name the host or IP address that clients connect to. The client trusts the system's certificate authorities, or only those in `FILE` with `--ca FILE`. Verification cannot be turned off.

**Tokens.** Each user has one random 256-bit token. The server stores only its SHA-256 hash. The client reads the token from `--token-file`, the `TCLI_TOKEN` environment variable, or a hidden prompt. It sends the token only after it verifies the server.

**User management.** Run these commands as the system user that owns the data directory. The server can keep running.

```sh
tcli-server user add NAME --data DIR
tcli-server user replace-token NAME --data DIR
tcli-server user revoke NAME --data DIR
tcli-server user list --data DIR
```

The server refuses new requests from a revoked user at once. It ends that user's idle sessions and unfinished transfers within about 5 seconds. A revoked name cannot be reused, because a new user would inherit the old files.

## Architecture

```mermaid
flowchart LR
    client["tcli"]

    subgraph server["tcli-server"]
        loop["Event loop<br/>one thread, epoll<br/>sockets, TLS, protocol state"]
        identity["Identity thread<br/>logins and access checks"]
        storage["Storage workers<br/>8 threads by default"]
    end

    auth[("auth.db<br/>users and token hashes")]
    meta[("store.db<br/>file metadata")]
    objects[("Object directory<br/>file contents")]

    client <-->|"TCLI protocol over TLS 1.3"| loop
    loop -->|jobs| identity
    identity -->|"results, eventfd"| loop
    loop -->|jobs| storage
    storage -->|"results, eventfd"| loop
    identity --> auth
    storage --> meta
    storage --> objects
```

The event loop alone owns connections, TLS state, and protocol state. File and database work runs as jobs on other threads, and a job never touches a socket or a connection object. Each job carries a connection ID and an operation ID, so a late result cannot reach a newer connection that reuses the same file descriptor.

Each control message is a 12-byte header and a JSON object of at most 64 KiB. File bytes travel outside these messages, followed by a 32-byte SHA-256 digest. The sender starts only after the receiver has sent `READY`, so either side can decline a transfer before any file data moves.

| Path | Contents |
| --- | --- |
| [`apps/`](apps) | The two programs |
| [`src/`](src), [`include/tcli/`](include/tcli) | Protocol codec, client, server, storage, users, and TLS |
| [`tests/`](tests) | Unit, integration, and end-to-end tests |
| [`tools/`](tools) | Benchmark client and scripts |

## Concurrency and resource management

The defaults below bound what clients can take from the server. `tcli-server --help` lists the options that change them.

| Resource | Default limit | At the limit |
| --- | --- | --- |
| Transfers | 16 in total, 8 for each user | The server answers `SERVER_BUSY` and does not queue the request. |
| Storage workers | 8 in total, half of them for each user | Further jobs of that user wait, and jobs of other users pass them. |
| Payload buffers | Two of 64 KiB for each transfer, 2 MiB in total | The server stops reading from the socket or reading ahead from the disk. |
| Connections | 256 in total, 32 from one address | The server leaves new connections waiting, or closes those over the address limit. |
| Minimum rate | About 64 KiB per second over 60 seconds | The server ends the transfer. Time spent waiting for the server does not count. |
| Unfinished uploads | Half of the disk space available to the user | The server answers `NO_SPACE` before any file data moves. |

The [design decisions](docs/DECISIONS.md) explain the reasons and tradeoffs.

## File integrity and storage durability

The server hashes an upload as it arrives and compares the result with the client's digest. It then publishes the file in this order:

1. Synchronize the staged file with `fsync`.
2. Rename the file to its final object name without replacing anything.
3. Synchronize the directory.
4. Commit the metadata to SQLite in WAL mode with `synchronous=FULL`.
5. Report success to the client.

An incomplete upload therefore never appears in a listing. At startup, the server deletes unfinished staging files. It moves stored files that have no database record to `store/lost/` and never deletes them.

For a download, the server sends the digest that it verified during the upload, not a new hash of the stored bytes. The client can therefore detect damage to the stored file. A download appears under its requested name only after the digest matches.

If the connection fails after the client sends a whole upload, the client cannot tell whether the server published it. It reports an unknown outcome with the revision ID and does not retry. The upload succeeded if a later listing shows that revision ID.

These guarantees depend on the filesystem and the drive honoring synchronization requests. The tests interrupt publication at every step, but they do not include a real power loss.

## Performance

**These results come from loopback on one laptop. Throughput over a physical network has not been measured, and these numbers do not predict it.** Client and server shared the same CPUs.

Each row shows medians of 25 runs. File size is per client. Throughput is the aggregate of all clients.

| Clients | File size per client | Aggregate upload | Aggregate download | LIST p50 | LIST p99 | Peak server memory |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | 1 GiB | 748 MiB/s | 959 MiB/s | 0.14 ms | 0.73 ms | 14.6 MiB |
| 4 | 256 MiB | 1444 MiB/s | 2063 MiB/s | 0.40 ms | 1.06 ms | 14.8 MiB |
| 16 | 64 MiB | 1216 MiB/s | 2025 MiB/s | 1.80 ms | 3.65 ms | 16.8 MiB |
| 16 | 1 MiB | 109 MiB/s | 1278 MiB/s | 0.12 ms | 3.46 ms | 16.9 MiB |

- **What is timed.** Throughput includes TLS and SHA-256. Uploads also include synchronization to disk. Client files were in memory, and downloads probably came from the page cache.
- **Listings.** A second user with no files requested them during the transfers, so they do not represent large listings.
- **Setup.** Commit `362e2ed`, Intel Core Ultra 7 155H, NVMe drive, ext4, 30 December 2026. One user was allowed all 16 transfers instead of the default 8. The CPU throttled from heat during most runs.

[Measurements](docs/MEASUREMENTS.md) has the method, the spread of the results, comparisons with earlier builds, and the commands to repeat them.

## Testing

```sh
cmake -S . -B build-debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build-debug --parallel
ctest --test-dir build-debug --output-on-failure --no-tests=error --parallel 4
```

The 14 test programs cover the codec, storage, users, TLS, the client, and the server. They inject disk and database failures, interrupt publication, force partial socket reads and writes, and race concurrent requests. The end-to-end test runs both real programs over TLS.

The CI workflow builds with GCC in Release mode, and in Debug mode with AddressSanitizer and UndefinedBehaviorSanitizer. To run the sanitizers locally:

```sh
cmake -S . -B build-sanitize -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-sanitize-recover=all"
cmake --build build-sanitize --parallel
ctest --test-dir build-sanitize --output-on-failure --no-tests=error --parallel 4
```

## Known limitations

- **Untested conditions.** Use between two machines, slow physical networks, and real power loss have not been tested.
- **Missing operations.** Files cannot be deleted, replaced, or shared, and an interrupted transfer has to start again.
- **Disk use.** One user can fill the disk with stored files unless you set `--space-per-user`.
- **Many source addresses.** An attacker with enough addresses can use up all connections or slow the server with TLS handshakes. Restrict access to the port, for example with a firewall.
- **Single server.** There is no replication or failover. One server at a time can use a data directory, and the storage design assumes a local filesystem.
- **Offline maintenance.** Stop the server for a backup, and restart it to load a renewed certificate. An incomplete backup can bring back revoked users, so follow the [backup procedure](docs/USAGE.md#backup-and-recovery).

## Documentation

- [Usage guide](docs/USAGE.md): options, users, exit statuses, backup, and recovery
- [Wire protocol](docs/PROTOCOL.md): message formats, exchanges, and errors
- [Architecture](docs/ARCHITECTURE.md): ownership, connection phases, and the storage contract
- [Design decisions](docs/DECISIONS.md): choices, alternatives, tradeoffs, and acceptance criteria
- [Measurements](docs/MEASUREMENTS.md): benchmark method, results, and history
- [Glossary](GLOSSARY.md): project terms
