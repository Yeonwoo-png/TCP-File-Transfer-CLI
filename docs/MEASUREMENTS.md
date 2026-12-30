# TCP File Transfer CLI · Measurements

All results here are for loopback on one machine. They say nothing about the speed over a physical network, which has [not been measured](#two-machines).

## Release candidate

**Loopback · 30 December 2026.** Commit 362e2ed, built from a clean clone.

| | |
| --- | --- |
| Hardware | Laptop, Intel Core Ultra 7 155H with 16 cores and 22 logical CPUs, 30 GiB memory, Samsung MZAL81T0HDLB NVMe drive |
| Power | External power, checked before and after every run. Platform profile `performance`, governor `powersave` with preference `balance_performance` (intel_pstate) |
| System | Arch Linux, Linux 7.3.11, glibc 2.44, ext4 (`rw,relatime`) |
| Build | GCC 16.2.1, CMake 4.5.2, OpenSSL 4.1.1, SQLite 3.55.0, nlohmann/json 3.12.0 |
| Flags | `CMAKE_BUILD_TYPE=Release`: `-O3 -DNDEBUG -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -D_GLIBCXX_ASSERTIONS`, PIE, `-z relro -z now` |
| Server | Defaults except `--transfers-per-user 16`: 8 workers, of which one user can occupy 4, 16 transfers, two 64 KiB buffers each |

Server and clients share the machine, so they compete for the same CPUs. Protocol V1 over TLS 1.3. The store is on the NVMe drive. Client files are in memory, so client disk speed plays no part. Downloads probably come from the page cache.

Every client uploads one file at the same moment, then every client downloads it. All of them are one user. Upload time includes the server's synchronization to disk. Meanwhile a session of another user repeatedly requests the first LIST page. That user has no files, so these times say nothing about large listings.

Median of 25 runs, each with a new server, and the lowest and highest run in parentheses.

| Clients | MiB each | Upload MiB/s | Download MiB/s | Server idle MiB | Server peak MiB |
| --- | --- | --- | --- | --- | --- |
| 1 | 1024 | 748 (670–825) | 959 (932–1014) | 13.4 | 14.6 (14.5–14.6) |
| 4 | 256 | 1444 (1393–1513) | 2063 (1973–2112) | 13.4 | 14.8 (14.7–15.2) |
| 16 | 64 | 1216 (1081–1292) | 2025 (1887–2102) | 13.4 | 16.8 (16.5–17.1) |
| 16 | 1 | 109 (100–113) | 1278 (653–1526) | 13.5 | 16.9 (16.3–17.3) |

LIST latency of the other user during these transfers. Each run has its own p50, p99 and maximum.

| Clients | MiB each | p50 ms | p99 ms | Maximum ms |
| --- | --- | --- | --- | --- |
| 1 | 1024 | 0.14 (0.12–0.22) | 0.73 (0.54–1.15) | 1.68 (0.95–2.89) |
| 4 | 256 | 0.40 (0.34–0.58) | 1.06 (0.73–1.50) | 1.40 (1.09–3.53) |
| 16 | 64 | 1.80 (1.64–1.98) | 3.65 (2.60–5.26) | 4.82 (3.49–11.10) |
| 16 | 1 | 0.12 (0.11–0.27) | 3.46 (2.32–5.59) | 3.90 (2.49–6.44) |

- **Variability.** The standard deviation of throughput is 2 to 5 percent of the mean, except 16 percent for downloads of 1 MiB files, which last only about 12 ms. For p99 it is 16 to 23 percent. The processor reported thermal throttling during most runs, for both builds compared below.
- **Memory.** The idle server uses about 13.4 MiB. Peak memory rises by at most 4 MiB at the full transfer limit and does not depend on file size.
- **Small uploads** are limited by synchronizing each file and its record, not by bandwidth.
- **Integrity.** Files of 0 bytes, 1 byte, 65,537 bytes and 1 GiB, and 16 files of 64 MiB from 16 clients at once, came back identical through the installed programs. `cmp` compared them outside the client.

### Compared with commit 3a68b85

Commit 3a68b85 gave the [previous results](#previous-results). Its build, without the later hardening, alternated with the release candidate in the same 25 rounds.

| Clients | MiB each | Upload | Download | LIST p99 ms |
| --- | --- | --- | --- | --- |
| 1 | 1024 | +0.5% | -0.4% | 0.79 → 0.73 |
| 4 | 256 | -0.6% | -1.1% | 0.93 → 1.06 |
| 16 | 64 | -1.5% | -1.4% | 3.25 → 3.65 |
| 16 | 1 | +0.9% | +6.9% | 3.49 → 3.46 |

- **No material regression.** Permutation tests gave p > 0.1 for every throughput difference. Peak memory differs by at most 0.2 MiB.
- **LIST p99** looked 12 to 14 percent higher with 4 and 16 large transfers (p = 0.06 each). Another 40 alternating rounds of only these two rows showed the opposite, 6 and 10 percent lower. A difference that changes direction between batches is not evidence of a change in the code.
- **Hardening.** In 12 of the rounds a third build, 3a68b85 with only the hardening flags added, differed from 3a68b85 by -0.9 to +2.3 percent in throughput, and by +9.6 percent for the noisy downloads of 1 MiB files. So hardening has no measurable cost here.

## Minimum transfer rate

**30 December 2026**, commit 362e2ed, same machine. Default rate of 64 KiB/s and window of 60 seconds. For 300 seconds, clients wrote or read at a fixed rate over loopback TLS. Five measurements, each with its own server, ran at the same time and agreed in every cell.

| Rate KiB/s | Upload | Download |
| --- | --- | --- |
| 32, 48, 56, 60 | ended | ended |
| 64 | ended | kept |
| 68, 72, 80, 96 | kept | kept |

This is the same result as on 29 December 2026 for the build with decision 021 alone and for commit 3a68b85.

### When a slow transfer ends

Three moments matter: the server notices that a window has run out, it frees the slot, and the client sees the connection end. The five measurements above gave these times. The first column comes from the server's log, whose clock starts up to about 2 seconds before the transfers.

| Download KiB/s | Server ended it after | Client noticed after |
| --- | --- | --- |
| 32 | 61–62 s, once 121 s | 189–206 s |
| 48 | 60–62 s | 146 s |
| 56 | 60–62 s, once 153 s | 132–199 s |
| 60 | 61–62 s, once 121 s and once 182 s | 128–248 s |

Uploads ended after 60 seconds on both sides.

A copy of the server that also logged each new window, each pause, the close and the release of the slot then ran 80 downloads and 20 uploads at 32 and 60 KiB/s, with five settings of the kernel's socket buffers. Times count from the client's READY.

| Socket buffers | 32 KiB/s, server | 60 KiB/s, server | Held by the kernel at the end |
| --- | --- | --- | --- |
| At most 64 KiB each way | 60.0 s | 60.0 s | 0.1 MiB |
| System defaults (send up to 4 MiB) | 60.0–116.5 s | 60.1–210.1 s | 2.5–4.2 MiB |
| Send up to 32 MiB | 60.0–120.0 s | 180.1–210.1 s | 2.6–4.5 MiB |
| Client asks for a 4 MiB receive buffer | 60.1–115.9 s | 60.1–60.2 s | 10.8–11.8 MiB |
| Defaults, `TCP_NOTSENT_LOWAT` of 128 KiB | 60.0 s | 60.0–119.7 s | 0.2–0.6 MiB |

- **Detection** came at most 3 ms after the window ran out. Every last window lasted 60.0 seconds.
- **Release.** The socket was closed within 0.4 ms of detection and the slot was free within 1 ms.
- **The client** first reads what the kernel already holds, so it can notice more than two minutes later. Until then, the server holds nothing for it except kernel memory.
- **Why some last longer than one window.** A download counts bytes when the kernel accepts them, as decision 021 says. The kernel takes several MiB at once at the start and later in lumps, and each 3.75 MiB earns a new window. With small buffers the effect disappears. Server waits and scheduling add well under a second.
- **Decision 021** requires that 32 KiB/s is cut off within three windows, 180 seconds. The server did so in all 55 such downloads, after at most 121 seconds. To last longer, the kernel would have to hold at least 5.6 MiB at one time and accept it at the right moments. The 182 seconds were at 60 KiB/s, for which the decision sets no limit. They consist of a first window that the initial burst completed at once, three full windows, and the early start of the log's clock.

A slow network was not measured.

## Two machines

Not measured. No second machine was available. The loopback numbers cannot predict it, because they involve no network card and no real latency or loss, and client and server share the CPUs.

## Previous results

**Loopback · 29 December 2026.** The build with decisions 021–025, commit 3a68b85, on the same machine and with the same method. The power source was not recorded. Median of three runs. The LIST maximum is the worst of the three.

| Clients | MiB each | Upload MiB/s | Download MiB/s | LIST p50 ms | LIST p99 ms | LIST max ms | Server peak MiB |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 1024 | 767 | 971 | 0.14 | 0.87 | 1.62 | 14.6 |
| 4 | 256 | 1432 | 2091 | 0.39 | 0.89 | 3.47 | 14.7 |
| 16 | 64 | 1236 | 2067 | 1.79 | 2.85 | 6.89 | 16.8 |
| 16 | 1 | 109 | 1380 | 0.12 | 3.48 | 4.74 | 16.4 |

- **Before and after decision 025** and the amendments of 022–024. Three runs of commit f3e8541 alternated with these. Median uploads now differ by -3.5 to +5.6 percent and downloads by -0.6 to +33.9 percent. With 16 files of 64 MiB, the median LIST of the other user rose from 0.28 to 1.79 ms. A share is free again as soon as a job ends, so each turn of the event loop has about 14 finished jobs to handle first. Counting unhandled results toward the share again, as a trial, brought that to 0.6 ms but made downloads about 12 percent slower.
- **Before and after decision 024.** Three runs of the build before it, with 4 workers in one queue, alternated with commit f3e8541. Median throughput differed by -6.2 to +2.3 percent, with uploads 2.2 to 6.2 percent slower. The longest LIST wait of the other user fell from 253 ms to 2.5 ms.

## Repeat it

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target tcli-server tcli-bench
tools/measure_loopback.sh build ./bench-data    # creates and removes ./bench-data
```

One call is one run of each row. Repeat it for medians, on external power and with the machine otherwise idle. To compare two commits, alternate their builds.

The throughput results above come from 13 rounds with an earlier version of the script and 12 with the current one. The earlier one could read the log of the previous server, get no port and stop with `connect: Connection refused`. Completed rows were not affected.

`tools/measure_minimum_rate.py build/tcli-server ./rate-data` repeats the table of minimum rates in five minutes.

For two machines, start `tcli-server` on one and run `TCLI_TOKEN=... TCLI_LIST_TOKEN=... build/tcli-bench CA_FILE HOST PORT CLIENTS MIB WORK_DIR` on the other. It prints the same columns without memory and leaves its uploads on the server.
