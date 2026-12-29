# TCP Transfer CLI · Measurements

**Loopback · 28 December 2026.** The build after the code review, release build, GCC 16.2.1, OpenSSL 4.1.1, SQLite 3.55.0, Linux 7.3.11. Intel Core Ultra 7 155H laptop with 22 logical CPUs, 30 GiB memory, Samsung MZAL81T0HDLB NVMe drive, ext4.

Server and clients share the machine, so they compete for the same CPUs. Protocol V1 over TLS 1.3, default limits: 4 workers, 16 transfers, 64 KiB buffers. The store is on the NVMe drive. Client files are in memory, so client disk speed plays no part. Downloads probably come from the page cache.

Every client uploads one file at the same moment, then every client downloads it. Upload time includes the server's synchronization to disk. Meanwhile one more session requests the first LIST page over and over. The listing holds at most 37 files, so these times say nothing about large listings. Median of three runs, each with a new server. The LIST maximum is the worst of the three.

| Clients | MiB each | Upload MiB/s | Download MiB/s | LIST p50 ms | LIST p99 ms | LIST max ms | Server peak MiB |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 1024 | 803 | 961 | 0.11 | 0.56 | 0.83 | 14.5 |
| 4 | 256 | 1511 | 2019 | 0.37 | 0.82 | 255.22 | 14.6 |
| 16 | 64 | 1236 | 2016 | 1.28 | 3.03 | 302.11 | 16.9 |
| 16 | 1 | 111 | 1334 | 1.16 | 35.65 | 70.01 | 16.8 |

- **Memory.** The idle server uses about 13.3 MiB. Peak memory rises by at most 4 MiB at the full transfer limit and does not depend on file size.
- **Small uploads** are limited by synchronizing each file and its record, not by bandwidth.
- **LIST under load** is normally fast but sometimes waits up to 0.3 seconds. LIST shares the workers with uploads, and all of them can be synchronizing large files at once. With `--workers 8` the wait disappears for 4 clients (at most 2 ms in two runs) but not for 16.

**Two machines.** Not measured. No second machine was available.

## Repeat it

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target tcli-server tcli-bench
tools/measure_loopback.sh build ./bench-data    # creates and removes ./bench-data
```

For two machines, start `tcli-server` on one and run `TCLI_TOKEN=... build/tcli-bench CA_FILE HOST PORT CLIENTS MIB WORK_DIR` on the other. It prints the same columns without memory and leaves its uploads on the server.
