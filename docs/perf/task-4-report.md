# Task 4 report: Hybrid subfolder opening

Status: DONE. After fix round 1, 20-round interleaved A/B runs on C: show parity with Task 3 at 8 and 12 threads: the chance that a Task 3 run is faster than a hybrid run is 50 / 48 %; medians favour the hybrid; best times are within 0.5–0.7 %. The original 5-round table understated this (see "Fix round 1" below).
Commit: `7139c3b` "Folder walk: hybrid subfolder opening (big directories open in the parent's worker)" on branch `perf`, parent `084e6d1`.
Files changed:
- `src/scanner.cpp`: walker and the `DefaultThreadCount()` comment only.
- `src/bench.cpp`: adds a `BENCH_CANCEL=<ms>` option for the cancellation test.

## Policy chosen

- **Directories with fewer than 16 subfolders:** unchanged from Task 3. The worker that takes a child task opens it with `NtOpenFile` relative to the ref-counted `ParentDir`.
- **Directories with 16 or more subfolders** (`kEagerMinSubdirs = 16`):
  - The parent's worker opens every child itself, relative to its own handle, then closes that handle. No `ParentDir` is created.
  - Opened children are published in chunks of 64 (`kEagerChunk`) as soon as each chunk is full, so other workers start on them while the parent's worker keeps opening. The remainder goes through the normal push path.
  - Tasks for these children carry the open handle in `Task::h`, with `parent == nullptr`.
- `push()` gained `selfTakes`. A chunk push wakes `min(k, sleepers)` workers, because the pusher is not about to take one; a normal push still wakes `k-1`.

## How the policy was found

A temporary build (in the scratchpad, not committed) had an env-selected policy, per-bucket QPC timers and a histogram of subfolder counts.

Where the G: slowdown comes from (12 threads, thread-seconds of `NtOpenFile`, split by the parent's subfolder count):

| G: | opens under parents with <256 subdirs (121k) | opens under parents with ≥256 subdirs (72k) | wall |
|---|---|---|---|
| Task 3 (open in the taking worker) | 9.7–10.3 s | **15.5–20.9 s (~250 µs/open)** | 2.59–3.10 |
| eager (open in the parent's worker) | 9.5–10.2 s | **3.9–4.1 s (~55 µs/open)** | 2.30–2.38 |

On C: both columns cost the same under either policy (big-parent opens 8.3–9.3 s vs 7.5–9.4 s). So G:'s regression is concurrent sibling opens under one **large** parent. Both volumes have such directories:
- C:: 2 directories with 16k–32k subfolders and ~143k of its 359k subfolders in directories with ≥2048.
- G:: ~62k of 193k subfolders in directories with ≥2048.

Candidates measured (12 threads, seconds, best / typical of 3–7 interleaved runs):

| policy | G: | C: | notes |
|---|---|---|---|
| Task 3 (taker) | 2.50–2.58 | 3.16–3.38 | |
| eager, unchunked (old behaviour on the new queue) | 2.20–2.23 | 3.68–4.05 | a 20k-subfolder directory is opened serially before anything is pushed |
| eager when ≤4 subdirs, else taker | 3.45 | – | wrong direction |
| first 2 children eager, rest taker | 3.29 | – | |
| eager only while workers are idle (`sleepers_ > 0`) | 3.76 | – | |
| eager when fewer than 64 tasks are queued | – | 4.22 | |
| eager, chunk 64, all directories | 1.91–1.97 | 3.39–3.47 | |
| eager ≥256, no chunks | 2.31 | 3.78 | |
| eager ≥4 / ≥16 / ≥64 / ≥256, chunk 64 | 1.93–2.00 (all within noise) | 3.16–3.49 (within noise) | |
| eager ≥16, chunk 8 / 16 / 32 / 256 | within noise of chunk 64 | within noise | |

Chunked publishing is what fixes G:, not eager versus taker as such. It keeps sibling opens single-threaded (no contention) without the serial stall of the old eager walker. A threshold of 16 was chosen because:
- it keeps Task 3's taker path, and its `ParentDir` guarantees, for the ~200k directories on C: with 1–15 subfolders;
- it had the best C: median in the sweep;
- any value from 4 to 256 was within noise.

### Why it is not volume-specific

The rule depends only on a directory's own subfolder count, which is known after enumeration, and it runs identically on every volume. There is no drive check and no per-volume tuning. It is also no slower on volumes without the filter contention: on C: the eager big-directory opens cost less than taker opens (6.7 vs 8.3 thread-s in one paired run). On D: it fixes a Task 3 regression (Task 3 0.066 s → 0.055 s; old eager 0.054 s).

## Correctness: handle lifetime and termination

- **Task kinds:**
  - `h != nullptr`: pre-opened, `parent == nullptr`.
  - `parent != nullptr`: taker opens it.
  - Both null: the root, opened by path.
  - `openDir` returns `task.h` first, so a pre-opened task never touches a `ParentDir`.
- **ParentDir refs:** only small directories (1–15 subdirs) create a `ParentDir`, with `refs = nd` equal to the number of tasks pushed. Every one of those tasks releases exactly once, either in `openDir` or in the cancel branch. Large directories never create one; their handle is closed at the end of `openChildren`.
- **Pre-opened handles:**
  - Closed by `processDir`, same as Task 3: right after enumeration if the directory is empty or has only files, or given to the `ParentDir` / closed after its own children are opened.
  - Or closed by the worker's cancel branch (`else if (task.h) CloseHandle(task.h)`).
- **Open failures:**
  - A failed eager open marks the child `NF_ERROR`, increments `errors`, and does not push or count the task. That is the same accounting as a failed taker open (the child's `dirs` is not counted either way).
  - A query failure still keeps the partial child list.
- **Termination:** each chunk does `pending_.fetch_add(out)` before `push`, while the parent task still holds its own `pending_` count (released by the worker's `fetch_sub(1)` after `processDir` returns). So `pending_` cannot reach 0 while chunk children exist. `queued_` is still counted before publishing inside `push`.
- **Publication:** chunk pushes happen after `dir.firstChild` / `dir.childCount` and all child nodes are written, so thieves only see fully initialised nodes. The SRWLOCK release/acquire in `push` / `steal` orders these writes.
- **Cancellation:** `openChildren` checks `prog_.cancel` before each open. On cancel it stops, drops the unopened rest (as cancel drops unprocessed subtrees anyway), still pushes what it already opened (the cancel branch closes those), and closes `h`.
- **Other invariants:**
  - Children are still allocated contiguously, since allocation happens before any opening.
  - Work stealing, LIFO own / FIFO steal, and the `notify_one` handshake are unchanged.
  - No lock is held while opening.

## Tests

Build: `build.bat` prints `BUILD OK` with no compiler warnings. The `'vswhere.exe' is not recognized` line comes from vcvars and was already there.

**Integrity:** 0 in every run: all 213 timing runs of old / Task 3 / hybrid on C:, D: and G: at 4–20 threads, plus every experimental run and every cancellation run. Final binary:
- `bench.exe C:\` (MFT-incremental): integrity 0.
- `bench.exe D:\`, `bench.exe G:\`: integrity 0.
- `bench.exe <drive> 12 nomft` on all three: integrity 0.

**Counts versus the Task 3 walker, back to back:**
- G: `nodes=670191 files=476911 dirs=193067 errors=0 allocated=93038864784`, identical in all 51 runs (old 15, Task 3 15, hybrid 21).
- D: `nodes=61710 files=52290 dirs=9420 allocated=412484865504`, identical in all 45 runs.
- C: is a live system disk and drifts between consecutive runs of the same binary. Adjacent Task 3 / hybrid pairs match within that drift, for example:
  - `1734423/1734423 nodes`, allocated `430547184600 / 430547303384`;
  - `1725764/1725764`, `430535826240 / 430535830336`;
  - `1726441/1726441`, `430534152280 / 430534164568`;
  - final check (hybrid, Task 3, alternating): 1726988 / 1726987 / 1726988 / 1726987 / 1726984 / 1726985.

**Error path (non-admin).** Every admin run had `errors=0`, so this is the only run that exercises the eager open-failure branch (for example, access-denied folders under System32's hundreds of subfolders).
- Command: `runas /trustlevel:0x20000 "cmd /c build\bench_<v>.exe C:\ 12 nomft > out"`, hybrid and Task 3 alternating twice.
- Hybrid: `nodes=1092055 dirs=269984 errors=870` and `nodes=1092328 dirs=270086 errors=870`.
- Task 3: `nodes=1092324 dirs=270085 errors=870` and `nodes=1092329 dirs=270086 errors=870`.
- `errors` is identical, the other counts match within live-disk drift, and integrity is 0 in all four runs. Times: hybrid 2.90 / 2.47 s, Task 3 2.48 / 2.65 s.

**Cancellation** (`set BENCH_CANCEL=<ms>` then `bench.exe <drive> 12 nomft`): 13 cancel times from 50 to 2500 ms on both C: and G:, 26 runs. No hang, and the handle count was flat in every run:
- the first series was `before=73 after=73`;
- the second was `before=76 after=76`, plus one `before=82 after=82`.

The cancel branch for pre-opened tasks is shown only indirectly, by these flat handle counts. The walk returned 50–230 ms after the cancel in most runs, including post-processing of ~15–30 ms; one C: run took 670 ms. Uninterruptible enumeration of huge directories already existed in Task 3; the new eager loop checks cancel before every open. Example line: `cancelled after 1000ms: handles before=73 after=73` / `[dir-walk] path=C:\ ... time=1.106s nodes=988572 ...` / `integrity problems: 0`.

## Timing (nomft, warm cache, seconds; best (median) of 5 interleaved rounds)

Binaries:
- old: `bench_before.exe`, from `ebd200f`, the old eager walker.
- Task 3: `bench_t3.exe`, built from `084e6d1`.
- hybrid: `bench_t4.exe`, identical to the committed code.

| drive / threads | old eager | Task 3 | hybrid |
|---|---|---|---|
| G: 8  | 2.208 (2.229) | 2.467 (2.518) | **2.023 (2.063)** |
| G: 12 (default) | 2.190 (2.196) | 2.395 (2.478) | **1.853 (1.897)** |
| G: 16 | 2.258 (2.301) | 2.588 (2.671) | **1.921 (1.944)** |
| C: 8  | 3.462 (3.596) | 3.129 (3.193) | 3.147 (3.642) |
| C: 12 (default) | 3.649 (3.730) | 3.133 (3.169) | 3.263 (3.388) |
| C: 12, separate 12-round A/B | – | 3.144 (median ~3.44) | 3.209 (median ~3.35) |
| C: 16 | 3.855 (3.974) | 3.466 (3.542) | 3.126 (3.590) |
| D: 8  | 0.065 (0.068) | 0.073 (0.080) | 0.065 (0.066) |
| D: 12 (default) | 0.054 (0.055) | 0.066 (0.067) | 0.055 (0.057) |
| D: 16 | 0.048 (0.049) | 0.063 (0.065) | 0.049 (0.050) |

- **G::** the hybrid is 15–20 % faster than old eager and 18–26 % faster than Task 3.
- **C::** the hybrid is within noise of Task 3; best-of ranges from −10 % to +4 %.
- **D::** the hybrid equals old eager and removes Task 3's ~20 % regression.

Noise: C: single runs vary widely because close time on C: swings from 13 to 35 thread-s between identical runs of the same binary. One unrelated `bench.exe C:\ 12 nomft` run right after an MFT-incremental run took 34.5 s; 8 follow-up runs gave 3.2–4.7 s, so it did not reproduce.

## DefaultThreadCount

Hybrid, best of 5 (4 and 20: best of 3):

| drive | 4 | 8 | 12 | 16 | 20 |
|---|---|---|---|---|---|
| C: | 5.38 | 3.15 | 3.21 | 3.13 | 3.63 |
| G: | 2.96 | 2.02 | 1.85 | 1.92 | 2.08 |
| D: | – | 0.065 | 0.055 | 0.049 | – |

- Kept `clamp(hardware_concurrency, 4, 12)`: 12 is best on G:, and 8/12/16 are within noise on C:.
- The comment now gives this table and states exactly what was measured for the MFT reader: on C: 12 = 20 (2.82 s) and 8 was 2.94 s; on G: only 8 vs 20 (5.76 vs 5.65 s), 12 not measured.
- This removes the Task 3 overclaims "keeps the MFT reader as fast as with 20" (only shown on C:) and "12 is best on C:". MFT was not re-measured, since this task does not touch it.

## Self-review

- The diff is limited to the walker (`Task::h`, `kEagerMinSubdirs`/`kEagerChunk`, `openChildren`, the `push` `selfTakes` flag, `openDir` / cancel branch) and the `DefaultThreadCount` comment. `ScanInto`, `ScanOptions` and the mft code are untouched.
- Experimental code (env policy knob, timers, histogram) was not committed. The committed version was rebuilt from HEAD with clean edits.
- `tasks[out++] = t` inside `openChildren` writes only to indices ≤ i, which have already been read. The `chunk` scratch vector is per worker.
- A `size_t` compare against the constant has no signedness warning; the build is warning-free.
- `bench.cpp`: the canceller thread is joined before `prog` goes out of scope. Handle counts are read before the scan and after the join, so the thread's own handle is not counted.
- Line endings stay LF, as in HEAD. The diff is 94+/22−.

## Concerns

1. **C: parity (corrected in fix round 1):** the 5-round table above is too short to decide C:. Its medians favour Task 3 at 8 threads (3.19 vs 3.64) and 12 threads (3.17 vs 3.39), and the earlier wording "median equal/better" misstated that table. The 20-round A/B in "Fix round 1" shows no difference: best times are within 0.5–0.7 %, and medians are 3.29 vs 3.50 s at 12 threads and 3.38 vs 3.46 s at 8.
2. **Peak open handles:** while a large directory is being opened, up to "subfolders not yet consumed" child handles are open at once. That is bounded by consumer speed thanks to chunking, but can reach thousands in a 20k-subfolder directory. The old eager walker had the same property; Task 3 did not.
3. **Threshold 16 and chunk 64 were chosen on one machine** with C:/D:/G:. Values from 4 to 256 were within noise here, so the choice is not sharp.
4. **Cancel latency** is dominated by single enumerations of huge directories (up to ~0.7 s once on C:); this was not changed.
5. **Baseline binaries** `build\bench_t3.exe` and `build\bench_t4.exe` were left in `build\` (untracked) for review. The experimental binary and source are in the session scratchpad only.

---

# Fix round 1

Reviewer finding: C: parity was not demonstrated, and the report misstated the 5-round table (at C: 12 threads the Task 3 median was 3.169 vs 3.388 for the hybrid; at 8 threads 3.193 vs 3.642). The controller asked for a longer A/B and a policy change if C: is really slower.

## Long interleaved A/B (`bench_t3.exe` = Task 3 at `084e6d1`, `bench_t4.exe` = hybrid at `7139c3b`)

Method: `run.sh 20 C:\ <T> t3 t4`, which runs `bench_<v>.exe C:\ <T> nomft` alternately for 20 rounds.

- "P(T3 > hybrid)" is the chance that a random Task 3 run is slower than a random hybrid run (Mann-Whitney U / n²). 0.50 means no difference.
- q1 is the lower quartile.

| C:, seconds | runs | best | q1 | median | P(T3 > hybrid) |
|---|---|---|---|---|---|
| 12 thr (default), Task 3 | 20 | 3.064 | 3.196 | 3.502 | |
| 12 thr (default), hybrid | 20 | 3.085 | 3.266 | 3.294 | 0.52 |
| 8 thr, Task 3  | 20 | 3.151 | 3.261 | 3.461 | |
| 8 thr, hybrid  | 20 | 3.168 | 3.269 | 3.375 | 0.50 |

Earlier 12-round series of the same kind:
- 12 threads: best 3.149 vs 3.185, median 3.30 vs 3.26.
- 8 threads: best 3.129 vs 3.232, median 3.23 vs 3.29.

Conclusion: at 8 and 12 threads the C: difference is statistically indistinguishable from zero. Best-of differs by less than 1 %, and the median favours the hybrid in the 20-round series.

| G:, seconds, 10 rounds each | best | median | P(T3 > hybrid) |
|---|---|---|---|
| 12 thr, Task 3 | 2.513 | 2.747 | |
| 12 thr, hybrid | 1.870 | 1.893 | 1.00 |
| 8 thr, Task 3  | 2.498 | 2.820 | |
| 8 thr, hybrid  | 2.008 | 2.047 | 1.00 |

Integrity was 0 in all 120 runs. The C: node counts of adjacent pairs match within live drift.

## Policy alternatives re-measured for C:

These used a temporary build with a runtime knob, not committed. Setup: 8 threads, 10 interleaved rounds on C: and 5 on G:, in seconds (best … median).

| variant | C: | G: |
|---|---|---|
| Task 3 (`bench_t3`) | 3.10–3.13 … 3.21–3.32 | 2.48 … 2.73 |
| hybrid 16/64 (committed) | 3.17 … 3.27–3.28 | 2.01–2.04 … 2.05–2.07 |
| hybrid, but taker for dirs ≥2048 subfolders | 3.11 … 3.27 | 2.60 … 2.73 |
| hybrid, but taker for dirs ≥8192 | 3.13 … 3.23 | 2.47 … 2.68 |
| hybrid with threshold 256 / 2048 | 3.27–3.28 … 3.33–3.36 | – |
| dirs ≥2048 split between 2 openers (range tasks) | 3.19 … 3.26 | 2.12 … 2.14 |
| dirs ≥2048 split between 3 openers | 3.13 … 3.22 | 2.24 … 2.35 |
| dirs ≥1024 split between 4 openers | 3.19 … 3.26 | 2.27 … 2.44 |

- Opening the huge directories in the taker (or splitting them) brings back G:'s contention. The gain on C: is at most ~1 %, which is inside the noise of this measurement.
- Splitting between 3 openers also costs G: 12 %.
- No variant beats the committed policy on both drives. Since the 20-round A/B shows C: parity, **the walker is unchanged**, and the cancellation test from the main report still applies (the walker code is identical).

## What changed in this round (comments only, `src/scanner.cpp`)

- **Policy comment:** it now credits chunked publishing as what makes single-thread opening pay off (unchunked eager: G: 2.2 s, C: 3.7–4.0 s; chunked: G: 1.9–2.0 s, C: equal to taker). It also records that splitting huge directories between 2–3 openers was measured and rejected.
- **`DefaultThreadCount()` table:** now gives best / median from the long A/B runs at 8 and 12 threads (C: 3.17/3.38 and 3.09/3.29; G: 2.01/2.05 and 1.87/1.89). The default is unchanged at 12.
- **This report:** the Status line and Concern 1 are corrected to match the data.

## Verification after the change

`build.bat` prints `BUILD OK` with no warnings. Then `bench.exe <drive> 12 nomft`:
- `C:\`: `nodes=1735851 files=1368833 dirs=363792 errors=0`, integrity problems: 0 (3.28 s).
- `D:\`: `nodes=61782 files=52362 dirs=9420 errors=0`, integrity problems: 0.
- `G:\`: `nodes=670195 files=476915 dirs=193067 errors=0`, integrity problems: 0 (1.79 s).
