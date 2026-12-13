# FastScanner: similar tools, ways to speed it up, and the question of assembly

Date: 2026-09-30.

Machine: Intel Core i5-13600KF (6P+8E cores, 20 threads), Windows 11 Pro 26200.

| Drive | Device | Volume | $MFT |
|---|---|---|---|
| C: | NVMe DGSM4512GG23T | NTFS 476 GB, USN journal on (32 MB) | 1.68 GB (1 KB per record) |
| G: | SATA SSD "SPCC" | NTFS 111 GB | 1010 MB |

File system filters on the volumes (from `fltmc`): WdFilter (Defender), **vsdatant** (Check Point/ZoneAlarm), bindflt, UCPD, wcifs, CldFlt, bfs, FileCrypt, Wof, FileInfo. This stack matters: it explains why the directory walk is bound by the kernel (section 2.1).

> **How to read this.**
> - The numbers in section 2 were **measured on this machine**. The numbers in sections 3-4 **come from the internet**, each with its URL.
> - All local runs were on a warm cache.
> - Work on the project (builds and bench.exe runs) went on at the same time, so the spread is large in places. A range or the best of 2-3 runs is given everywhere.

---

## 0. In short

1. **The MFT mode is already bound by reading.**
   - A full scan of C: takes 2.66-2.78 s. About 2.4 s of it is reading 1.72 GB of $MFT at about 690 MB/s. That is the ceiling of the volume read path.
   - Parsing the records takes **0.18 s of CPU in total over 16 threads**.
   - The only way to go faster is to **read less**: the USN journal with a snapshot, and skipping free records via $MFT:$BITMAP.
2. **The directory walk is 94-97 % kernel time.**
   - Per directory, single-threaded: about 39 us in NtOpenFile, about 21 us in NtQueryDirectoryFile, about 11 us in CloseHandle.
   - It scales poorly beyond 8-12 threads (locks in the kernel and in the filters).
3. **Assembly would give nothing measurable.**
   - MSVC x64 has no inline `__asm` at all.
   - User-mode CPU is at most 6 % of the walk time and under 10 % of the wall time in MFT mode.
4. **Of the tools I ran on C:, FastScanner is the fastest.**

---

## 1. Method

- For the measurements a copy of the scanner with QueryPerformanceCounter timers was built (`benchprof`).
  - Per-thread sums were taken for open, query, close and queue waits.
  - For MFT: sums of ReadFile and ParseRecord.
  - CPU time from GetProcessTimes.
- `mftio.exe` gets the extents of `$MFT::$DATA` with FSCTL_GET_RETRIEVAL_POINTERS, then reads them through IOCP with the block size and queue depth given as parameters. A second mode tests FSCTL_ENUM_USN_DATA.
- Third-party tools: portable versions from official sources only. WizTree 4.33 from diskanalyzer.com; gdu 5.37.0, dust 1.2.6, dua-cli 2.45.0 from GitHub releases. Nothing was installed.

---

## 2. Measurements

### 2.1 FastScanner on C: (1.36 million files, 363 thousand directories)

| Mode | Time | CPU user / kernel |
|---|---|---|
| **MFT** (16 threads, 4 MB blocks) | **2.66-2.78 s** | 0.13-0.27 / 0.16-0.20 s |
| **Directory walk**, 20 threads | **3.9-8.6 s** | 1.0-2.5 / **33-40 s** |

MFT breakdown:
- read about 2.4 s;
- ParseRecord 0.18 s of CPU in total;
- post phase 0.09-0.14 s;
- aggregation about 0.01 s;
- sorting about 0.04 s.

Directory walk by thread count:

| Threads | 1 | 2 | 4 | 8 | 12 | 16 | 20 | 32 | 48 |
|---|---|---|---|---|---|---|---|---|---|
| Time, s | 27.3 | 13.8 | 6.1 | **4.2** | 4.3 | 5.6 | 5.3 | **4.1** | 4.3 |
| Kernel CPU, s | 25.8 | 25.7 | 23.0 | 27.2 | 28.6 | 35.5 | 35.3 | 34.9 | 36.0 |
| User CPU, s | 0.67 | 0.59 | 0.69 | 1.67 | 1.31 | 2.27 | 2.45 | 2.13 | 2.97 |
| Sum of queue waits, s | 0.02 | 0.02 | 0.02 | 0.7 | 0.1 | 13.2 | 18.6 | 0.4 | 0.2 |

Conclusions:
- A directory costs about 71 us of kernel CPU; an average directory has 4.75 entries.
- Past 8 threads the time plateaus; 8 of the 14 cores are efficiency cores (E-cores).
- With 16-20 threads up to 15 % goes into waiting on the shared queue (notify_all).
- CloseHandle on a directory is expensive and unstable: the filters process it.

### 2.2 FastScanner on G: (SATA SSD, 477 thousand files)

| Mode | Time |
|---|---|
| MFT | 6.9-11.2 s (read about 90-150 MB/s; parsing 0.12-0.16 s of CPU) |
| Directory walk | 8.3-16.2 s |
| dua 2.45 | 19.7 s |

Only about 60 % of the MFT slots on G: are in use, so skipping by the bitmap is especially useful here.

### 2.3 Reading $MFT on C: (mftio.exe; 1723 MB, 10 extents)

| Block x queue depth | Time | Speed |
|---|---|---|
| 4 MB x 1 | 3.38 s | 511 MB/s |
| 4 MB x 16 | 2.51 s | 688 MB/s |
| 1 MB x 4 | 2.53 s | 682 MB/s |
| 1 MB x 32 | 2.47 s | 697 MB/s |
| 256 KB x 64 | 2.49 s | 694 MB/s |
| 16 MB x 8 | 2.48 s | 694 MB/s |
| 1 MB x 32, buffered, twice in a row | 2.49 / 2.79 s | the volume cache does not help |

- **The plateau of about 690-700 MB/s is reached already at queue depth 4.** The current mft.cpp is on it; IOCP or IoRing are not needed here.
- **FSCTL_ENUM_USN_DATA:** 1.68 million records in 1.9 s on a warm cache and 8.8 s on a cold one. The output has no file sizes, so it cannot replace the MFT read.
- **$MFT::$BITMAP cannot be opened with GENERIC_READ** (ACCESS_DENIED). Options: get its extents with FSCTL_GET_RETRIEVAL_POINTERS, or parse the runs of attribute 0xB0 in record 0.
- **MFT occupancy:** on C: at least 95 % of the slots (skipping by the bitmap saves at most 5 %); on G: about 40 % are empty.

### 2.4 Other tools on C: (warm cache)

| Tool | Time | Size / note |
|---|---|---|
| FastScanner MFT | **2.66-2.78 s** | 426.4 GB |
| FastScanner, directory walk | 3.9-8.6 s | 403.4 GB |
| FSCTL_ENUM_USN_DATA | 1.9 / 8.8 s | names only |
| dua-cli 2.45 | 5.6-6.9 s | 364 GiB |
| WizTree 4.33 /export | 9.5-16.1 s (from start to the CSV written) | 448.4 GB |
| gdu 5.37 | 9.6-11.5 s | 324 GiB |
| robocopy /L /E /MT:16 | 13.2 s | |
| dust 1.2.6 | 32.3-32.7 s | |
| .NET EnumerateFileSystemInfos | 44.0 s | |
| `cmd dir /s /a /b` | 83.1 s | |
| Get-ChildItem -Recurse -Force | 124.2 s | |
| Scanner.exe (2012) | 50.5 s | |

The totals differ (403 / 426 / 448 GB). Reasons: stale sizes in the directory indexes, the hard link counting policy (WizTree counts a hard link once), NTFS system files.

---

## 3. Similar tools (data from the internet)

### 3.1 Windows

- **WizTree.** Reads $MFT when run as admin, walks the directories on other drives; a hard link is counted once. https://diskanalyzer.com/guide
- **WinDirStat 2.x.**
  - `FinderNtfs.cpp`: reads $MFT in unbuffered 4 MiB blocks, extents from FSCTL_GET_RETRIEVAL_POINTERS, in parallel per extent.
  - `FinderBasic.cpp`: NtQueryDirectoryFile.
  - No skipping by $BITMAP and no non-resident $ATTRIBUTE_LIST.
  - https://github.com/windirstat/windirstat
- **TreeSize.** MFT for local NTFS; without MFT up to 32-64 threads. https://www.jam-software.com/treesize/features.shtml
- **Everything.** Builds its index by reading the MFT and then keeps it up to date from the USN journal. https://www.voidtools.com/support/everything/indexes/
- **UltraFastFileSearch** - a model MFT pipeline. It reads $MFT::$BITMAP first; the free edges of 1 MB chunks are not read; IOCP. https://github.com/githubrobbi/Ultra-Fast-File-Search
- **.NET / PowerShell.** NtQueryDirectoryFile with a 4 KB buffer on a single thread - hence the 44-124 s.

### 3.2 Unix and cross-platform

- **ncdu 2.** openat relative to the parent, a shared queue + per-thread local stacks, 25 B per file. https://dev.yorhel.nl/doc/ncdu2
- **gdu.** A goroutine per directory. https://github.com/dundee/gdu
- **dua.** A deque per thread + work stealing; on Windows FileIdBothDirectoryInfo. https://github.com/Byron/dua-cli
- **diskus.** rayon, 3x as many threads as cores. https://github.com/sharkdp/diskus
- **pdu.** https://github.com/KSXGitHub/parallel-disk-usage
- **duc.** An index in a database. https://duc.zevv.nl/

### 3.3 Servers and HPC

- **GPFS mmapplypolicy.** Reads the inode file sequentially: 10 billion files in 43 min. https://www.spectrumscale.org/wp-content/uploads/2018/12/USA/SpectrumScalePolicyBP.pdf
- **Lustre `lfs find`.** Uses LSOM since version 2.13. https://wiki.lustre.org/Lustre_2.13.0_Changelog
- **Robinhood.** An initial scan, then the changelog. https://arxiv.org/html/1505.01448v1
- **mpiFileUtils.** Work stealing between nodes. https://github.com/hpc/mpifileutils
- **GUFI.** SQLite per directory. https://zhengqmark.github.io/papers/gufi-sc22.pdf
- **Qumulo, NetApp FSA.** Aggregates are maintained in real time.
- **Conclusion.** Fast systems do not walk the tree. They read the inode table (for us: $MFT), keep aggregates inside the file system, or do one scan and then apply a change stream (for us: USN).

---

## 4. What is not used yet (by expected gain)

| # | Technique | Expected effect | Complexity |
|---|---|---|---|
| 1 | Snapshot + USN journal for repeat scans and live updates | repeat scan of C: 2.7 -> about 0.1-0.3 s (estimate) | high |
| 2 | Skipping by $MFT:$BITMAP | C: at most 5 %, G: up to about 40 %, on servers possibly several times | medium |
| 3 | Snapshot for rescanning subfolders (F5) | almost instant | medium |
| 4 | Work stealing / local stacks, notify_one, SRWLOCK | 0-15 % in walk mode | medium |
| 5 | Open a subdirectory in the thread that took the task | removes the tail on wide directories | low-medium |
| 6 | Tune the default thread count (plateau from 8) | 0-25 % | low |
| 7 | FileId and an explicit hard link policy | correctness | low |
| 8 | Non-resident $ATTRIBUTE_LIST (also in record 0 for $MFT) | fewer fallbacks to the walk | medium |
| 9 | IOCP, IoRing, deeper queue | 0 on these drives | medium |
| 10 | NtQueryDirectoryFileEx, LARGE_FETCH, a buffer over 256 KB | about 0 | - |

USN journal documentation:
- https://learn.microsoft.com/en-us/windows/win32/api/winioctl/ni-winioctl-fsctl_read_usn_journal
- https://learn.microsoft.com/en-us/windows/win32/fileio/using-the-change-journal-identifier

---

## 5. Verdict on assembly

**Technically.** MSVC has no inline `__asm` for x64 and ARM64, only for 32-bit x86. What remains are intrinsics (SSE2/AVX2) or separate .asm files through ml64. Such code cannot be inlined at the call site and is hard to debug.

**Where the time actually goes:**

| Part | Time (measured) | Would asm/SIMD help | Maximum gain |
|---|---|---|---|
| NtOpenFile / Query / Close (kernel + filters) | 94-97 % of the walk CPU | no, it is kernel code | 0 |
| Reading $MFT | about 90 % of wall time | no, bound by the device | 0 |
| ParseRecord | 0.18 s of CPU for 1.76 million records (about 100 ns per record), hidden behind I/O | branchy parsing, SIMD does not fit | at most 5 ms |
| MFT post phase | 0.09-0.14 s | memory-bound | threads help |
| SortChildren | 0.04 s | it is the algorithms | - |
| memcpy of names | under 1 % | the CRT is already vectorized | under 1 % |

**Result.** Even making the whole user-mode part twice as fast would change the total time by less than 1 % in MFT mode and by at most 3 % in walk mode. Assembly inserts are not needed: there is no gain, and the risks are real (bugs, losing ARM64, worse readability).

The right levers, in order:
1. read less (USN, bitmap);
2. go into the kernel less often;
3. algorithms in the post phase;
4. optionally PGO and `/GL /LTCG`.
