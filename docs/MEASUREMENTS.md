# TCP Transfer CLI · Measurements

**Loopback · 29 December 2026.** The build with decisions 021–025, release build, GCC 16.2.1, OpenSSL 4.1.1, SQLite 3.55.0, Linux 7.3.11. Intel Core Ultra 7 155H laptop with 22 logical CPUs, 30 GiB memory, Samsung MZAL81T0HDLB NVMe drive, ext4.

Server and clients share the machine, so they compete for the same CPUs. Protocol V1 over TLS 1.3, default limits except that one user may have all 16 transfers: 8 workers, of which that user can occupy 4, and 64 KiB buffers. The store is on the NVMe drive. Client files are in memory, so client disk speed plays no part. Downloads probably come from the page cache.

Every client uploads one file at the same moment, then every client downloads it. All of them are one user. Upload time includes the server's synchronization to disk. Meanwhile a session of another user requests the first LIST page over and over. That user has no files, so these times say nothing about large listings. Median of three runs, each with a new server. The LIST maximum is the worst of the three.

| Clients | MiB each | Upload MiB/s | Download MiB/s | LIST p50 ms | LIST p99 ms | LIST max ms | Server peak MiB |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 1024 | 767 | 971 | 0.14 | 0.87 | 1.62 | 14.6 |
| 4 | 256 | 1432 | 2091 | 0.39 | 0.89 | 3.47 | 14.7 |
| 16 | 64 | 1236 | 2067 | 1.79 | 2.85 | 6.89 | 16.8 |
| 16 | 1 | 109 | 1380 | 0.12 | 3.48 | 4.74 | 16.4 |

- **Memory.** The idle server uses about 13.4 MiB. Peak memory rises by at most 4 MiB at the full transfer limit and does not depend on file size.
- **Small uploads** are limited by synchronizing each file and its record, not by bandwidth.
- **Before and after decision 025** and the amendments of 022–024. Three runs of commit f3e8541 alternated with these. Median uploads now differ by -3.5 to +5.6 percent and downloads by -0.6 to +33.9 percent. With 16 files of 64 MiB, the median LIST of the other user rose from 0.28 to 1.79 ms. A share is free again as soon as a job ends, so each turn of the event loop has about 14 finished jobs to handle first. Counting unhandled results toward the share again, as a trial, brought that to 0.6 ms but made downloads about 12 percent slower.
- **Before and after decision 024.** Three runs of the build before it, with 4 workers in one queue, alternated with commit f3e8541. Median throughput differed by -6.2 to +2.3 percent, with uploads 2.2 to 6.2 percent slower. The longest LIST wait of the other user fell from 253 ms to 2.5 ms.

## Minimum transfer rate

**29 December 2026**, same machine, the build with decision 021 alone. Repeated on commit 3a68b85, after decision 025 and the move of the window into its own module, with the same result in every cell. Default rate of 64 KiB/s and window of 60 seconds. For 300 seconds, clients wrote or read at a fixed rate over loopback TLS.

| Rate KiB/s | Upload | Download |
| --- | --- | --- |
| 32, 48, 56, 60 | ended | ended |
| 64 | ended | kept |
| 68, 72, 80, 96 | kept | kept |

At 32 KiB/s the server ended both after about one window. The client of the download noticed only after 189 seconds, because it first read the 6 MB that the kernel already held. The slot was free long before. A slow network and larger kernel buffers were not measured.

**Two machines.** Not measured. No second machine was available.

## Repeat it

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target tcli-server tcli-bench
tools/measure_loopback.sh build ./bench-data    # creates and removes ./bench-data
```

`tools/measure_minimum_rate.py build/tcli-server ./rate-data` repeats the second table in five minutes.

For two machines, start `tcli-server` on one and run `TCLI_TOKEN=... TCLI_LIST_TOKEN=... build/tcli-bench CA_FILE HOST PORT CLIENTS MIB WORK_DIR` on the other. It prints the same columns without memory and leaves its uploads on the server.
