# TCP File Transfer CLI · Running it

Two programs: `tcli-server` stores files and `tcli` is the interactive client. They speak the [V1 protocol](PROTOCOL.md) over TLS 1.3 only. The project requires Linux, a C++20 compiler, and at least CMake 3.24, OpenSSL 3.0 and SQLite 3.37.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure --no-tests=error
```

To treat compiler warnings as errors, configure with `-DCMAKE_COMPILE_WARNING_AS_ERROR=ON`. The tests also use `bash` and the `openssl` command. Without the `sqlite3` command, the end-to-end test skips the checks of unknown outcomes and database failures and says so.

`sudo cmake --install build` installs both programs in `/usr/local/bin`. Add `--prefix DIR` to install them in `DIR/bin` instead.

## Try it on one machine

```sh
# A private certificate for localhost. Use a real one for real use.
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:prime256v1 -nodes -days 30 \
    -keyout key.pem -out cert.pem -subj /CN=localhost -addext subjectAltName=DNS:localhost

(umask 077; build/tcli-server user add alice --data ./data > alice.token)
build/tcli-server serve --data ./data --cert cert.pem --key key.pem
```

In another terminal:

```sh
build/tcli --ca cert.pem --token-file alice.token localhost
tcli> upload report.pdf
tcli> list
tcli> download report.pdf copy.pdf
tcli> quit
```

`list` prints the size, revision ID and name of each file. Commands can also come from a pipe or file. The exit status of `tcli` is one of these:

| Status | Meaning |
| --- | --- |
| 0 | Every command succeeded. |
| 1 | A command, the connection, the login, the input or the output failed. An unknown upload outcome counts as failed, so read the message before you send a file again. |
| 2 | The command line was wrong. |
| 128 + N | Signal N ended the program, for example 143 for SIGTERM. Ctrl-C gives 130 while commands from a pipe or file run, but 1 before the login is complete. At a terminal prompt it does not end the program. |

## Server

- `--data DIR` holds everything: `store/` for files and their metadata, `auth.db` for users. Only the system user who runs the server can read it, so run the `user` commands as that user. One server at a time can use a directory.
- `--cert` is the certificate chain, the server's own certificate first. `--key` is its unencrypted private key. Both are read at start, so restart to renew them.
- `tcli-server --help` lists the limits and their defaults. 16 transfers with two 64 KiB buffers each hold at most 2 MiB of file data in memory.
- One user can use at most 8 of the 16 transfers (`--transfers-per-user`), and further ones get `SERVER_BUSY`. The same user can occupy at most half of the 8 disk workers (`--workers`), so slow storage for one user does not lock out the others. A user's own `list` can wait for that user's transfers. One address can have at most 32 of the 256 connections (`--connections-per-address`), and further ones are closed at once. For IPv6 the limit applies to each /64 network, because one host usually has a whole /64. Raise the limit if many users share one address, for example behind a proxy.
- A transfer has to move about 64 KiB per second (`--min-transfer-rate`), measured over windows of 60 seconds (`--transfer-timeout`). Waiting for the server does not count. The server ends a slower transfer, and its client sees a lost connection. The rate is approximate, so do not combine a short window with a high rate.
- Failures of the disk or a database, transfers that were too slow, and transfers stopped by a revocation are written to standard error, one line each with the time in UTC. Lines name internal object IDs, never tokens, users, file names or contents. Refused requests and other lost connections are not logged. A job that has run for a minute is reported once: the disk or the user database may hang, and only a restart frees what the job holds. The server writes at most about 60 lines a minute, and a later line says how many were left out. The server never waits for the reader of standard error, but at exit it drops lines that are not read within a second.
- Uploads are refused with `NO_SPACE` for one of three reasons:
  - They would leave less than 16 MiB free on the disk. The databases need that space, including to revoke a user.
  - The user's unfinished uploads would need more than half of the space that other users' uploads leave. So a file larger than half of the free space is always refused.
  - The user would exceed `--space-per-user`, which is off by default. It counts files and whole unfinished uploads, with 4096 bytes more for each than `list` shows. Lowering it deletes nothing. An upload whose outcome the server itself could not determine after a database failure can count twice until the next upload by anyone begins.
- **Without `--space-per-user` one user can fill the disk** with real files, and there is no command to delete them.
- On Ctrl-C or SIGTERM the server stops accepting connections, drops incomplete transfers and finishes uploads that it has read completely. If the end of an upload still waits in the network, the upload is dropped and its client may report an unknown outcome. A second signal ends the process at once, which is safe for stored files.
- **A stop can take a while.** A client that does not read its last reply can delay it by up to `--transfer-timeout`, 60 seconds by default. A disk that does not answer delays the stop until it does. Send a second signal if you cannot wait.

### Backup and recovery

- **Back up** by stopping the server and copying the whole directory. `auth.db` and `store.db` each belong together with their `-wal` file, which exists while the server runs and after a crash.
- **Restore** the whole directory into an empty location. SQLite would apply a leftover `-wal` file to an older database and damage it. Everything after the backup is lost, so repeat its revocations and token replacements.
- **A lost database.** The server does not start if `auth.db` is missing from a directory that was in use, or if `store.db` is missing while files exist, including files in `store/lost/`. Without `auth.db` the `user` commands fail too, because a new database would forget who was revoked, and a new user would get the files of an old one with the same name.
- **Files without a record.** If `store.db` does not know a stored file, the server moves it to `store/lost/` when it starts, and logs how many it moved. After a crash, a few such files are normal: uploads that were never confirmed. Many of them mean that the database lost confirmed uploads, for example because `store.db-wal` is missing. The files there have no names or owners, and the server never deletes them. Delete them yourself once you are sure that nothing is missing.
- **Get lost files back** with a `store.db` that knows them, if you have one. Stop the server and copy the whole directory first. Remove `store.db`, `store.db-wal` and `store.db-shm`, then put in the other `store.db`, together with its own `-wal` file if it had one. The next start returns the files that this database knows. Uploads that it does not know, such as those made since the loss, move to `store/lost/` instead.
- **No backup of `auth.db`.** Move everything out of the data directory and start again. Do not put the old `store/` back.
- **Never leave out `auth.db-wal`.** It can hold the latest changes. Without it a revoked user or a replaced token may work again, and a user may be missing from `user list`, so that somebody else can be given the name and its files. The server cannot reliably detect this. If it may have happened and you have no backup, repeat the revocations and token replacements, and do not add a name that may have been used before.

## Users and tokens

- `user add NAME` prints a token once. Only its SHA-256 is stored. Each user sees only their own files.
- `user revoke NAME` works while the server runs. New requests are refused at once. Idle sessions and transfers end within about 5 seconds, and the server logs how many transfers it stopped. Only an upload that the server has read completely is still published. One whose end still waits in the network while the disk is slow is stopped, and its client may report an unknown outcome. If the server cannot read the user database, sessions and transfers go on for up to a minute and then all end.
- `user replace-token NAME` prints a new token for a lost or exposed one and keeps the user's files. It also works while the server runs. The old token stops working at once, and sessions that logged in with it end as if the user were revoked. Restart a server that was started before this command existed, because it does not end such sessions.
- A revoked name can never be used again, because a new user would inherit the old files. A revoked user cannot get a new token either.

## Client

- The token comes from `--token-file`, `TCLI_TOKEN` or a hidden prompt. It is sent only after the server's certificate and host name are verified. There is no option to skip that.
- Without `--ca` the system's certificate authorities are trusted. With it, only those in the file.
- Files are never overwritten, on either side. A download appears under its name only after its checksum matches.
- The filesystem that receives a download must support either a rename that never replaces a file or hard links. Otherwise the download fails with `destination_unsupported`, but only after the whole file has arrived. A name that the filesystem does not accept can give the same error. Common local filesystems and NFS support at least one.
- Ctrl-C cancels the running command and closes the connection. The next command opens a new one.
- **Unknown outcome.** If the connection fails after a whole upload was sent, the server may or may not have published it. The client says so, shows the revision ID and never retries by itself. Run `list`: the same revision ID confirms the upload. If it is missing, the server may still be finishing.
- Killing the client with SIGKILL can leave a `.tcli-*.part` file, which is safe to delete. If the client cannot remove such a file after it put a download in place, it says so. This alone does not make the download fail.
- Under `nohup`, with commands from a pipe or file, the client goes on after its terminal closes.

## Not included

No deletion, overwriting, resuming or shared files.

**No defence against many addresses.** Someone who controls enough addresses can still use up all connections, or slow the server down with expensive handshakes. Restrict who can reach the port, for example with a firewall.

Real power loss and use between two machines have not been tested.
