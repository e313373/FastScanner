# FastScanner performance plan: MFT bitmap skip, faster folder walk, snapshot + USN journal

Spec: user request (30.09.2026) "Do all three items" referring to the three items of `docs/research.md` §4
as summarized to the user:
1. Snapshot + NTFS change journal (USN): save the scan result; next full scan of the same NTFS drive
   applies only journal changes (estimated 0.1–0.3 s instead of 2.7 s on C:), plus live updating of the
   chart while the app is open.
2. Skip unused $MFT records using the $MFT bitmap (C: up to ~5 %, G: up to ~40 % of MFT read time).
3. Folder-walk speed-ups: per-thread work queues with work stealing, open a subfolder in the worker
   that takes the task, tune default thread count (plateau from ~8 threads measured).

## Global Constraints

- Language/toolchain: C++20, MSVC (`build.bat`), Win32 only, no third-party libraries. Keep the code
  style of the surrounding files (4-space indent, `namespace {}` helpers, short comments explaining why).
- Build must stay warning-free with `build.bat` (it compiles `src\bench.cpp src\scanner.cpp src\mft.cpp`
  into `build\bench.exe` and the GUI into `FastScanner.exe`). Kill a running `FastScanner.exe` before
  building (the linker cannot overwrite it).
- Correctness gate for every task: `build\bench.exe <drive> [threads] [nomft]` must print
  `integrity problems: 0` for `C:\`, `D:\` and `G:\` in the modes the task touches. Node/file counts and
  the total `allocated` must stay consistent with the pre-change binary (differences only where the
  task legitimately changes semantics, explained in the report).
- Fallback rule (user requirement): if the MFT fast path is not possible (no admin rights, non-NTFS,
  unexpected layout, journal missing/invalid, snapshot unusable) the program silently falls back to the
  next slower correct method. It never fails a scan because of an optimisation.
- `ScanMft` must still return false *without touching the tree* on any failure (see its contract in
  `src/scanner.h`).
- Hard-link counting policy stays as today: a file is counted in every directory where one of its names
  appears (matches the original Scanner and the folder walk).
- The shell has administrator rights. Benchmarks share the disk with other processes; report ranges
  (best of ≥2 runs), and say when a number is noisy.
- Debug output only behind the existing `MFT_DEBUG` environment variable (stderr).
- Commit your work on the current branch (`perf`) with a descriptive message ending with the line
  `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>`; use
  `git -c user.name="your-name" -c user.email="you@example.com" commit ...`.

## Task 1: Skip unused $MFT records via the $MFT bitmap

Files: `src/mft.cpp` (only).

- Record 0 ($MFT) carries a `$BITMAP` attribute (type `0xB0`, unnamed, normally non-resident; may be
  resident on tiny volumes). One bit per MFT record, bit set = record in use. Parse its runlist from the
  already-read record 0 (reuse `ParseRuns`) and read it from the volume with the same unbuffered
  cluster-aligned `ReadAt` (bitmap size = attribute real size at 0x30, read whole clusters).
  If the bitmap cannot be obtained, continue exactly as today (read everything) — no failure.
- When building the read chunk list, drop chunks whose records are all unused, and trim unused records
  at the beginning/end of each chunk (keep reads cluster aligned; `firstRecord` must stay correct).
  Do not split a chunk into many tiny reads: only trim edges and skip wholly-free chunks (the UFFS
  skip_begin/skip_end approach). Optionally shrink the chunk size to 1 MB if that makes skipping more
  effective — measure before deciding (research showed flat throughput from 256 KB to 16 MB).
- `prog.phaseTotal` must equal the bytes actually scheduled for reading so the progress bar reaches 100 %.
- Records that the bitmap marks free but that still contain a valid "FILE" header with the in-use flag
  must not appear: the bitmap is authoritative (skip them even inside a read chunk).
- Under `MFT_DEBUG`, print bytes skipped vs total.
- Verify: integrity 0 on C:, D:, G:; node/file counts identical to before; report MFT read time before
  vs after on C: and G: (`MFT_DEBUG=1`).

## Task 2: Snapshot + USN journal (incremental rescans and live update)

Files: `src/mft.cpp`, `src/scanner.h`, `src/scanner.cpp`, `src/main.cpp`, optionally a new
`src/snapshot.cpp` (add it to both `cl` lines in `build.bat`), `README.md`.

Design (binding outline; details are the implementer's call):
- Refactor `ScanMft` so that the per-record state (`MftState`: in-use/dir/link flags, sizes, WOF sizes,
  name entries) is kept and the tree is built from it by a separate function. The full MFT read fills
  the state; building the tree from a state is the existing counting-sort + BFS step.
- After a successful full MFT scan of a drive root, save a snapshot to
  `%LOCALAPPDATA%\FastScanner\<volume serial hex>.snap`: magic + format version, volume serial, MFT record
  size, record count, `UsnJournalID` and the journal `NextUsn` queried (FSCTL_QUERY_USN_JOURNAL)
  *before* the MFT was read (so no change is missed), then the state arrays and name entries
  (child, parent, name). Write to a temp file and rename (never leave a torn snapshot). Snapshot writing
  must not noticeably delay showing the result (write on the scan thread after the tree is ready, or on
  a separate thread).
- On a full scan request for an NTFS drive root with MFT allowed: if a snapshot exists and the volume
  serial, record size and journal ID match and the saved `NextUsn >= FirstUsn` of the live journal,
  load it, read the journal from the saved USN (FSCTL_READ_USN_JOURNAL, `ReturnOnlyOnClose = 0`,
  `ReasonMask = 0xFFFFFFFF`) up to the current `NextUsn`, collect the set of affected file reference
  numbers (the record number is the low 48 bits of `FileReferenceNumber`; also include
  `ParentFileReferenceNumber` records), re-read only those records, update the state, rebuild the tree.
  Re-reading a record: `FSCTL_GET_NTFS_FILE_RECORD` (note: it returns the nearest *lower* in-use
  record when the requested one is free — compare the returned number; the returned buffer already has
  the update-sequence fixup applied, so parsing must not apply `Fixup` again) or a raw read through the
  known MFT extents. A re-read base record with an `$ATTRIBUTE_LIST` (0x20) must also cause its
  extension records to be re-read; the old name entries and attribute values owned by every re-read
  record must be removed/reset before re-parsing. If the MFT grew, extend the arrays (re-read record 0
  for the new size). Then save an updated snapshot.
- Anything unexpected (journal disabled — do NOT create one —, journal ID changed, journal wrapped,
  snapshot version/serial mismatch, read error, too many changes such that a full read is cheaper,
  e.g. > 25 % of records) → full MFT scan (which then writes a fresh snapshot). Record in
  `ScanProgress` which path was taken (full MFT / incremental) so the GUI and bench can show it.
- `bench.exe` must report the path (e.g. `[MFT]`, `[MFT-incremental]`, `[dir-walk]`) and accept a way to
  force a full scan (e.g. argument `full` or env `FASTSCANNER_NO_SNAPSHOT=1`). Verification must show:
  the incremental result equals a fresh full scan (compare node count, file count, total allocated and
  a `BENCH_LIST` per-file diff after creating, modifying, renaming and deleting a few test files in a
  scratch folder such as `C:\Users\Public\fs_usn_test`; clean the folder up afterwards).
- Live update in the GUI: while a drive's tree is shown and it was produced by the MFT path, poll the
  journal's `NextUsn` about every 2 s (cheap FSCTL_QUERY_USN_JOURNAL on a UI timer or a background
  thread). If it changed, run the incremental update in the background and swap in the new tree when
  done. Node indices change on rebuild: preserve the current view and the Back history by re-resolving
  them by path (drop entries whose path no longer exists); keep hover/cache consistent (clear segments
  before the swap, like `startScan` does). Must not trigger while a scan of that drive is running.
- Status bar mode text: add "journal update" (in `strings.h`).
- README: document snapshots (location, when used, how to force a full scan, privacy note that file
  names are stored in the snapshot file under `%LOCALAPPDATA%`).
- Report timings: full MFT scan vs incremental on C: and G: (after a few seconds of normal system
  activity), plus snapshot file sizes.

## Task 3: Faster folder walk

Files: `src/scanner.cpp`, `src/scanner.h` (only if needed).

- Replace the single mutex-protected LIFO stack with per-worker deques plus work stealing (owner pops
  LIFO from its own deque, thieves steal FIFO from others; idle workers sleep and are woken with
  `notify_one`, not `notify_all`; termination detection must stay correct). SRWLOCK or std::mutex per
  deque are both fine.
- Open a subfolder in the worker that *takes* the task instead of in the parent's worker: a task
  carries `{node, shared parent directory handle (ref-counted, closed when the last child task opened
  its child), child name}`; the root task opens by path as today. Keep `NF_ERROR` accounting
  (open failure marks the child node, counts `errors`).
- Tune `DefaultThreadCount()` from measurements of the new walker on C: and G: in `nomft` mode
  (1, 4, 8, 12, 16, 20, 32 threads, ≥2 runs each); choose the value that is best or within noise of
  best on both, and document the measurements in a short comment next to the function.
- Keep everything else of `ScanJob` semantics: reparse/link handling, recycle-bin flag, progress
  counters, cancellation (`prog.cancel`), children allocated contiguously per directory.
- Verify: integrity 0 on C:, D:, G: with `nomft`; counts equal to the previous walker; report the
  timing table before/after.

## Task 4: Hybrid subfolder opening (no slowdown on G:)

Files: `src/scanner.cpp` (walker only; do not touch `ScanInto`'s MFT/snapshot dispatch).

User request (30.09.2026): "make the hybrid variant for G: so that it does not slow down".
Context: Task 3 opens a subfolder in the worker that takes the task. That made C: 10–26 % faster but
G: 5–17 % slower (G:'s extra filter drivers make concurrent opens under one parent expensive); opening
all child folders in the parent's worker ("eager", the old behaviour) matches the old speed on G: but
loses the C: gain.
- Implement a hybrid policy that is at least as fast as the better of the two on BOTH C: and G:
  (within run-to-run noise), and not slower on D:. Candidate ideas (measure, pick, justify): open eagerly
  in the parent's worker when the directory has few subfolders (threshold) and/or when there are idle
  workers / few queued tasks; per-volume adaptive choice from observed open latency; batch the first K
  child opens eagerly and defer the rest. Avoid volume-specific hard-coding (no "if drive == G:").
- Keep all Task 3 guarantees: work stealing, notify_one, termination detection, ref-counted parent
  handle lifetime on every path (incl. cancellation and open failures), NF_ERROR/errors accounting,
  contiguous child allocation.
- Re-check `DefaultThreadCount()` with the hybrid (8/12/16) and update the comment with measured data
  (fix the Task 3 overclaims: say what was measured on which drive).
- Verify: integrity 0 on C:\, D:\, G:\ with `nomft`; counts equal to the Task 3 walker (back-to-back runs);
  timing table old-eager vs Task 3 vs hybrid, best of ≥3 runs, at the default thread count and at 8/16.
- Also exercise cancellation mid-walk once (e.g. a tiny test harness or bench option that sets
  `prog.cancel` after N ms) and show no hang and no handle leak (process handle count before/after).
