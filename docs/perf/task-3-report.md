# Task 3 report: Faster folder walk

Status: DONE_WITH_CONCERNS. Commit `bc7a6ab` "Folder walk: work-stealing deques, open subfolders in the taking worker" (branch `perf`).
Files changed: `src/scanner.cpp` only.

## Design

### Queue
- Each worker has its own `Queue` (`alignas(64)`, an `SRWLOCK` and a `std::deque<Task>`).
- The owner pushes its new child tasks to the back and pops from the back (LIFO, depth first).
- A worker whose own deque is empty steals from the front (FIFO) of the others, scanning `self+1 ... self+n-1`. Front tasks are the oldest and shallowest, so a steal carries a large subtree.
- Counters:
  - `pending_` (atomic): tasks queued or being processed.
  - `queued_` (atomic): tasks sitting in some deque.
  - `sleepers_` (atomic): workers that are asleep.
  - `done_`: a plain bool guarded by `sleepM_`.
- Sleep and wake:
  - A worker with nothing to pop or steal locks `sleepM_`, does `sleepers_++`, and waits on `cv_` with the predicate `queued_ > 0 || done_`.
  - `push()` does `queued_ += k` *before* publishing the tasks, then reads `sleepers_`. It wakes `min(k-1, sleepers_)` workers, each with `notify_one` under `sleepM_`. It wakes k-1 because the pusher takes one of the tasks itself.
  - All of these operations are seq_cst, which gives a Dekker-style guarantee: either the pusher sees the sleeper (and notifies under the mutex, so the wake-up cannot be lost), or the sleeper sees `queued_ > 0` and doesn't sleep.
  - Counting before publishing means `queued_` can be too high for a moment (a harmless spurious wake) but can never wrap below 0. An earlier version incremented after publishing, so a thief could decrement first; this was fixed before measuring.
- Termination:
  - After processing a task, the worker adds its child count to `pending_`, pushes the children, then does `pending_.fetch_sub(1)`.
  - Children are counted before their parent is removed, so `pending_` reaches 0 only when nothing is queued or running.
  - The worker that brings it to 0 sets `done_` under `sleepM_` and calls `notify_all`. This happens exactly once, at the end.
- Deadlock-freedom does not depend on the wake heuristic. An owner always drains its own deque, and a worker only sleeps after seeing `queued_ == 0` under the lock.

### Handle lifetime
- A `Task` is `{node, ParentDir* parent, name, len}`. The name points into the tree's name arena, the same string stored in the child node.
- The root task has `parent == nullptr` and is opened by path with `CreateFileW(LongPath(pathOf(node)))`, as before. The root is now opened inside the worker instead of in `run()`.
- After enumerating a directory, the worker allocates its children contiguously (unchanged) and collects the child-directory tasks (not reparse/link directories).
  - If there are none, it closes the handle immediately.
  - Otherwise it moves the handle into a heap `ParentDir{h, refs = number of child tasks}` shared by those tasks.
- The worker that takes a child task calls `OpenChildDir(parent->h, name)` (NtOpenFile relative to the parent), then `ReleaseParent`. The last reference closes the parent handle and frees the `ParentDir`.
- On cancellation (`prog.cancel`), tasks are still drained, each just releasing its parent reference. No handles or `ParentDir`s leak.
- NF_ERROR accounting is unchanged in effect:
  - If a child fails to open, the taker marks that child node `NF_ERROR` and increments `errors`, and `dirs` is not counted.
  - A root open failure is handled the same way.
- Everything else is unchanged: reparse handling, the recycle-bin flag, the progress counters, contiguous children, and `ScanInto` / MFT dispatch.

## Tests

Build: `build.bat` output is `BUILD OK` with no warnings. The `'vswhere.exe' is not recognized` line comes from vcvars and was already there.

### Integrity and counts, same thread count, old (`bench_before.exe`, HEAD `ebd200f`) vs new, back to back

| run | old (nodes, allocated) | new (nodes, allocated) |
|---|---|---|
| C: nomft, first pair (old run cold) | 1722726, 432039253512 | 1722726, 433448605352 |
| C: nomft, second series (new, old, new, old) | 1722725 / 1722729 / 1722729 / 1722729; 433448597000 / 433448609472 / 433449281352 / 433449310160 | (interleaved in the same series) |
| D: nomft | 60780, 412310713408 | 60780, 412310713408 |
| G: nomft | 670140, 93037353264 | 670140, 93037353264 |

- D: and G: counts are identical. C: counts differ by a few nodes and kilobytes in both directions between consecutive runs of the same binary, i.e. live-disk drift.
- The first C: pair differed by 1.4 GB. The following alternating runs converged to within KB, so it was a transient file on the live disk, not a walker difference.
- Integrity was 0 in every run of both binaries (≈150 runs, all modes).

Other checks:
- **Timing matrices:** every row printed `integrity problems: 0`, and nodes were equal between old and new within the same pass.
- **Final binary:**
  - `bench.exe C:\ | D:\ | G:\` (MFT, default threads = 12): integrity 0.
  - `bench.exe <drive> 12 nomft`: integrity 0.
- **Error path (non-admin):** `runas /trustlevel:0x20000 "cmd /c <copy>.exe C:\ 12 nomft > ..."`, old and new alternating twice. Both gave `nodes=1086049 files=815599 dirs=268668 errors=810`, integrity 0. Time: old 4.00 / 2.95 s, new 2.52 / 2.51 s.
- **MFT path with the new default** (it shares `DefaultThreadCount()`): C: best of 3 was 12 threads 2.82 s, 20 threads 2.82 s, 8 threads 2.94 s. G: was 8 threads 5.76 s vs 20 threads 5.65 s (12 not measured on G:).

## Timing (nomft, warm cache, unpinned, seconds; best of 2 runs, best of 5 at 8/12/16)

| threads | C: old | C: new | G: old | G: new |
|---|---|---|---|---|
| 1  | 23.90 | 24.36 | 15.85 | 16.51 |
| 4  | 5.41  | 5.38  | 2.87  | 3.25  |
| 8  | 3.56  | 3.22  | 2.15  | 2.46  |
| 12 | 3.70  | 3.19  | 2.15  | 2.52  |
| 16 | 3.81  | 3.57  | 2.22  | 2.40  |
| 20 | 4.33  | 4.17  | 2.39  | 2.55  |
| 32 | 3.83  | 3.73  | 2.45  | 2.59  |

Old default (20) vs new default (12): **C: 4.33 → 3.19 s (−26%)**, **G: 2.39 → 2.52 s (+5%)**.

Noise:
- Individual runs vary ±10–30% (for example C: old at 16 threads ranged 3.8–5.6 s, G: new at 16 ranged 2.40–3.35 s).
- The 1-thread figures depend on whether the thread lands on a P- or E-core. Pinned to a P-core, G: runs in 8.7 s with every variant; unpinned it takes 16–17 s.

Chosen default: `clamp(hardware_concurrency, 4, 12)`.
- At 12 the new walker is best on C: (tied with 8) and within ~5% of best on G:, which is inside run-to-run noise there.
- 8 is equally good for the walker but costs the MFT reader ~4% on C: (2.94 vs 2.82 s). 12 matches 20 for MFT.
- The table is in the comment above `DefaultThreadCount()`.

## Investigation of the G: regression (temporary instrumented builds, not committed)

Timers (QPC, summed over threads, in thread-seconds) around open, query, close, time spent waiting in the queue ("take"), and the ParentDir close. Three variants:
- **old:** HEAD walker.
- **new:** the committed code.
- **eager:** the new queue, but children opened in the parent's worker as before.

| G:, 8 threads, all cores | wall | open | query | close | take |
|---|---|---|---|---|---|
| old | 2.19–2.24 | 11.1–11.4 | 2.6 | 2.0–2.1 | 1.6 |
| new | 2.61–2.79 | 16.6–17.9 | 3.0 | 1.1 (+0.5 parent) | 0.04 |
| eager | 2.30–2.34 | 11.4–11.5 | 2.6 | 2.0–2.2 | 2.0–2.2 |

| C:, 12 threads | wall | open | close | take |
|---|---|---|---|---|
| old | 3.85–4.02 | 15.8–16.6 | 15.1–16.3 | 5.0 |
| new | 3.23–3.31 | 18.6–21.0 | 8.8–9.9 (+1.2–5.1 parent) | 0.07 |
| eager | 3.80–3.88 | 15.9–17.1 | 17.2–19.6 | 0.5 |

What this shows:
- The new queue removes the queue waiting (1.6–5 thread-s → <0.1).
- Opening in the taker costs more on G: at 8+ threads: NtOpenFile time rises about 40–70%.
  - The cost disappears when pinned to 4 physical P-cores (old / new / eager all 2.9–3.0 s) and on 8 E-cores only (all ~4.0 s).
  - So it is contention that grows with concurrency, not a per-open cost.
- A likely cause is concurrent opens relative to the same parent handle in G:'s filter stack. G: additionally has wcifs and FileCrypt attached; C: does not.
  - Supporting evidence: a "steal the whole same-parent sibling run" policy cut open time (24 → 19 thread-s at 12 threads) but brought idle time back, and wall time did not improve.
- On C: opening in the taker is what wins: CloseHandle time roughly halves, and eager is no faster than old.

## Self-review
- Lock order: an SRWLOCK is never held while taking `sleepM_` or another deque's lock, so there is no lock-order deadlock.
- `queued_` can no longer wrap below 0 (count before publishing).
- `done_` is read and written only under `sleepM_`.
- `ReleaseParent` handles `nullptr` (root); cancellation drains every task, so no handle or `ParentDir` leaks.
- `refs` counts exactly the pushed child tasks. Reparse and link directories are neither pushed nor counted.
- A query failure after some entries still yields the partial child list, as before.
- Reviewed but not tested: cancellation mid-walk (no GUI run).
- Only `src/scanner.cpp` changed; `scanner.h` is untouched.

## Concerns
1. **G: is 5–15% slower** at equal thread counts (8–16) with open-in-taker, and +5% default vs default (2.39 → 2.52 s). The cause is filter/NTFS contention on concurrent sibling opens against a shared parent handle; details above.
   - C: (the system drive, and the case the profiling study targeted) gains 10–26%.
   - The brief mandates open-in-taker, so it was kept. The eager variant (new queue, eager opens) matches old on G: but loses C:'s gain.
   - If G:-like volumes matter, a hybrid is worth deciding on explicitly, for example eager opens for small sibling groups, or while the owner is the only active thread.
2. `DefaultThreadCount()` also sets the MFT reader's thread count. 12 was checked to equal 20 on C: MFT; on G: MFT only 8 vs 20 was measured (5.76 vs 5.65 s), not 12.
3. Benchmarks share the disk and a hybrid CPU: single runs vary ±10–30%, and 1-thread figures depend on core placement.
