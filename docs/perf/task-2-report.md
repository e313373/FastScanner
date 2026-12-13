# Task 2 report: snapshot + USN journal (incremental rescans and live update)

Status: DONE. Branch `perf`, commits:

- `209b5ef` MFT: snapshot + USN journal incremental rescans
- `2fd8372` GUI: live update from the USN journal, journal-update status text
- `c1d26a0` Live update: never skip a rebuild against a state the screen doesn't show
- `8332b6f` Journal update: always clear a re-read record's own slot

## Design

### State / tree split (`src/mft.cpp`)
- `MftState` (global struct, forward-declared in `scanner.h`) holds `serial`, `recSize`, `records`,
  `journalId`, `usn`, the per-record arrays `inUse/isDir/isLink/size/wof`, the name entries
  (`MftName{child,parent,name,len}` in per-worker vectors), and **its own name chunks**
  (`std::shared_ptr<wchar_t[]>`).
- `ReadWholeMft` is the old full read (boot sector, record 0 runs + `$BITMAP`, 256 KB unbuffered chunks,
  per-thread handles). It is unchanged apart from writing names into state chunks instead of tree chunks.
  `BuildTree(state, tree, root, prog)` is the old counting sort + BFS. It also calls the new
  `Tree::keep(shared_ptr)` for every state chunk, so the tree's node names point into memory the tree
  co-owns. An old tree stays valid while the state is updated for the next one, and nothing is copied.
- Semantics are unchanged: hard links (one entry per non-DOS name, full size each), WOF size, resident
  data aligned to 8, link reparse tags not followed, `$Recycle` flag.

### Snapshot format (`%LOCALAPPDATA%\FastScanner\<16 hex digit NTFS serial>.snap`, version 1)
The file is little-endian. It starts with a 72-byte header: magic `FSCNSNAP`, version, recSize, 64-bit
volume serial (`FSCTL_GET_NTFS_VOLUME_DATA`), records, journalId, usn, wofCount, nameCount and charCount.
The body follows in this order:
1. `inUse[records]`, `isDir[records]`, `isLink[records]`
2. `size[records]` (u64)
3. sparse WOF pairs `{u32 rec, u64 size}`
4. `{u32 child, u32 parent, u16 len}` for each name
5. all name characters (UTF-16)
6. a u64 hash of everything before it (streaming multiply/xor-shift hash, split-independent)

- The `usn` is the journal `NextUsn` queried *before* the `$MFT` read (for a full read) or before the
  journal read (for an update). Nothing that changes during the read is missed; it gets replayed by the
  next update, and re-reading a record is idempotent.
- Writing goes to `<name>.<pid>.tmp` through a 1 MB buffer, then `MoveFileExW(REPLACE_EXISTING)`. It runs
  on the scan thread **after** `progress.done`, and `progress.finished` is set once the write is over. Bench
  reports `time=` up to `done` and prints the write time separately. The GUI joins the thread lazily.
- Loading happens in these steps:
  1. Check the header: magic, version, serial, recSize and records.
  2. Check the journal ID and `FirstUsn <= usn <= NextUsn` from the header alone, so no body is read for
     a stale snapshot.
  3. Require the sizes in the header to add up **exactly** to the file size. This catches truncation
     before any allocation.
  4. Read the sections straight into their final buffers, with the name characters in one chunk.
  5. Check the hash.
  6. Validate every index (`child < records`, WOF record < records, `len <= 255`, lengths summing to
     `charCount`).
- Any failure returns nullptr, which means a full read.

### Journal handling
- `FSCTL_QUERY_USN_JOURNAL` runs on the volume handle. No journal means whole reads only, and no snapshot
  is written. The program never creates a journal.
- An update happens only if the journal ID matches and `FirstUsn <= saved usn <= NextUsn`.
- The update calls `FSCTL_READ_USN_JOURNAL` (V0 input, `ReasonMask=0xFFFFFFFF`, `ReturnOnlyOnClose=0`)
  from the saved USN up to the queried `NextUsn`. It advances only by the `next` USN the call returns. My
  experiment showed an arbitrary `StartUsn` fails with error 87. V2 and V3 records are parsed via
  `offsetof`; both `FileReferenceNumber` and `ParentFileReferenceNumber` are taken, masked to 48 bits.
- The update fails, which means a full read, in these cases:
  - Any read error, e.g. `ERROR_JOURNAL_ENTRY_DELETED` after a wrap.
  - A call that makes no progress.
  - A record number `>= records`.
  - More than `records/4` distinct changed records.

### Record re-read method
- Records are re-read with `FSCTL_GET_NTFS_FILE_RECORD`, which goes through NTFS and is coherent with its
  cache.
  - The buffer comes back already fixed up, so `ParseRecord` got a `fixedUp` flag.
  - A returned record number different from the one requested means "free" (NTFS returns the nearest
    lower record in use).
  - Measured cost: about 2 µs per record warm and 10–15 µs cold. Sets of 2048 records or more are spread
    over per-thread handles.
- Record 0 is always re-read this way. It gives the new `$MFT` size, and so the record count. If the MFT
  grew, the arrays are extended; if it shrank, a full read is done.
- Records 0–15 (the NTFS metadata files, which are not journaled) are always re-read. One exception: a
  metadata record with a *non-resident* `$ATTRIBUTE_LIST` is left untouched (in practice `$Secure`, whose
  size and names don't change). See the finding below.
- **Finding:** the first raw (`\\.\C:`) read on a new volume handle cost 180–435 ms on the busy C:, while
  a second read took 0.1 ms. NTFS apparently flushes the volume for DASD coherency. This is also why my
  staleness experiment (`stale.cpp`, raw read compared with the FSCTL output right after a file
  creation, and after a 3 MB write + close) showed raw reads always current. It also explains part of the
  full scan's prologue time. So the update avoids raw reads.

### Extension records
- In phase 1, a re-read record that is an extension record only reports its base record.
- In phase 2, bases not already in the set are processed.
- Processing an owner O works like this:
  1. Save O's old values.
  2. Reset O's slot and mark it `touched`.
  3. Parse the base record with `expect = O`.
  4. Parse every extension record listed in O's `$ATTRIBUTE_LIST`, also with `expect = O`. The guard
     means a stray record can never write another thread's slot. A resident list is read from the
     record; a non-resident list is read raw through its runs, which is rare and costs the one-off flush
     above.
- Every slot therefore still has exactly one writer.

### State update (merge)
1. Remove every name whose `child` is touched (one pass over all name vectors).
2. Sort the removed and the new names by (child, parent, name).
3. A new name equal to a removed one keeps its **old storage**. Only genuinely new names are copied, into
   one exactly-sized state chunk. The per-thread scratch buffers are then freed.
4. `changed` is true if any old value differs, or if the name multisets differ.
5. After 256 update chunks the names are compacted into a fresh chunk. Old trees keep the old chunks alive.

### Paths and fallbacks (`ScanMft`)
- `opt.useSnapshot`, with a journal: use the kept in-memory state (GUI) if its serial and recSize match,
  otherwise load the file. Then run `UpdateFromJournal`.
- If that fails, the state is discarded, since it may be half-updated, and a whole read follows.
- `ScanProgress.mode` = `SCAN_MFT` / `SCAN_INCREMENTAL` / `SCAN_WALK`, plus `journalId/journalUsn`,
  `unchanged`, `finished` and `doneAt`.
- `ScanOptions` = allowMft, allowWalk, useSnapshot, saveSnapshot, skipUnchanged, state.
- A snapshot is saved when the state changed and the volume has a journal.
- `FASTSCANNER_NO_SNAPSHOT=1` disables loading and saving snapshot files. An in-memory state is still used.

### GUI live update and view re-resolution (`src/main.cpp`)
- A `Drive` keeps `mft` (the shared state). A drive-root rescan (`startScan(di,0)`) passes `&d.mft`, so
  it is a journal update whenever possible.
- `live` is set after a root scan whose result came from the MFT on a volume with a journal.
- Timer 2 fires every 2 s and runs `liveTick`. For shown drives (the current one, or those in the summary)
  that are Ready, live, not updating and not minimized, it calls `QueryUsnJournal` (open `\\.\X:`, one
  FSCTL, close). The handle is not kept open, so removable drives can still be ejected. If `NextUsn` or
  the ID moved, or a rebuild is pending, `startUpdate` runs.
- The update runs on the drive's `th` (never concurrently with a scan) with these options: `allowWalk=false`
  (MFT unreadable → `live=false`), `skipUnchanged` (no rebuild when only timestamps changed), and a
  snapshot save at most every 5 minutes.
- `pollScans` → `finishUpdate`. If the result changed, `swapTree` runs:
  1. Record the paths (name lists) of `cur_`, every `history_` entry of the drive and every `NF_COLLAPSED`
     folder.
  2. Clear `segs_`/`hoverSeg_`/`R_`.
  3. Swap the tree.
  4. Resolve the paths in the new tree. `cur_` goes to the deepest surviving ancestor; history entries
     whose path no longer exists are dropped; hidden folders are re-flagged.
  5. Run `validateViews()` and `updateTitle()`.
  6. Set the status text to "journal update: C:\ 0.17 s · N files".
- `startScan` calls `stopWorker` first: cancel and join a running update, or join a finished scan that is
  still writing its snapshot.
- A cancelled update sets `rebuild=true`. The next update always builds a tree, and `ScanMft` only honours
  `skipUnchanged` for the kept state, never for a snapshot file (fixed in `c1d26a0`, see self-review).
- `WM_CLOSE` cancels updates as well.
- Strings: `modeJournal` was added after `modeWalk` in both tables. The status bar uses it for incremental
  scans and live updates.

## Tests

The build is warning-free (`build.bat`: BUILD OK, no C4xxx).

### Integrity gate (after `c1d26a0`; after `8332b6f` I re-ran incremental C:/D:/G: and a full read of G:, all 0 problems)
`build\bench.exe X:\ 0 full`, then `bench X:\`, then `bench X:\ 0 nomft`:

| Drive | Mode | Time | Nodes | Files | Allocated | Integrity problems |
|---|---|---|---|---|---|---|
| C: | full MFT | 2.919 s | 1724061 | 1361909 | 458902267472 | 0 |
| C: | incremental | 0.185 s | 1723870 | 1361825 | 458893492288 | 0 |
| C: | dir-walk | 5.842 s | 1723762 | 1361722 | 434439854000 | 0 |
| D: | full MFT | 0.418 s | 61233 | 51852 | 412602103304 | 0 |
| D: | incremental | 0.006 s | 61233 | 51852 | 412602103304 | 0 |
| D: | dir-walk | 0.078 s | 61209 | 51833 | — | 0 |
| G: | full MFT | 5.674 s | 670196 | 476911 | 107999140248 | 0 |
| G: | incremental | 0.079 s | 670196 | 476911 | 107999140248 | 0 |
| G: | dir-walk | 4.189 s | 670172 | 476892 | — | 0 |

- Counts are consistent with the pre-change binary: C: had 1722847–1726590 nodes at session start, G:
  670174, D: 60836. The differences come from live activity, and D: grew during the session.
- C: changes between the runs (pytest temp files, browser caches), so C:'s incremental and full numbers
  differ slightly.

### Incremental equals a fresh full read
Script: `scratchpad\usn_test.ps1`. Steps:
1. Full read to take a snapshot.
2. Mutate the test folder:
   - create resident and non-resident files, a nested directory and a hard link (`mklink /H`)
   - append 1 MB to a file, and shrink a resident file
   - rename a file (to a Unicode name `renamed_Ωmega.txt`) and a directory
   - move a file between directories
   - delete a file and a directory tree
3. Run `BENCH_LIST=inc.txt bench X:\` and, right after it, `BENCH_LIST=full.txt bench X:\ 0 full`.
4. Compare.

Results:
- **G:\fs_usn_test (quiet drive):**
  - incremental `[MFT-incremental records=31] 0.082s nodes=670201 files=476912 allocated=108006594984`
  - full `[MFT] 5.557s nodes=670201 files=476912 allocated=108006594984`
  - The sorted per-file lists (476 912 lines) are **byte-identical**. The unsorted lists differ only in
    the order of same-size siblings.
- **C:\Users\Public\fs_usn_test:**
  - The test-folder lines are identical: 7 files, including both hard-link names at 3 145 728 bytes and
    the renamed dir `sub_renamed`, with the deleted items gone.
  - The whole-volume diff is 27 lines out of 1.36 M. All of them are files written between the two runs:
    the `.snap` file itself (rewritten by run A), `inc.txt`, the task output file, pytest `journal.db*`
    temp files, `Windows.db-wal`, Chrome/Slack/Claude `QuotaManager-journal`, and prefetch.
- Both test folders are deleted afterwards.

### Fallback paths
All fallback cases printed `integrity problems: 0`.

**Damaged or unusable snapshot file** (`scratchpad\corrupt_test*.ps1`, run on G:). Each case below printed
`snapshot load REJECTED` or `snapshot journal id/position no longer in the journal`, then
`[MFT] ... 5.5 s` with correct counts:

- a flipped byte in the name section (the hash catches it)
- the file truncated to half (the size check catches it)
- the header journal ID changed
- the header USN set to 0, i.e. before `FirstUsn` (as after a wrap)
- the header USN set to −8 (the hash catches it)
- a 200-byte garbage file
- an empty file

After these, the next run was `[MFT-incremental] 0.073s`, because the full read had written a fresh
snapshot.

**No journal (scratch VHD):** I created a 300 MB VHD with `diskpart`, formatted it NTFS and mounted it as
V:. `fsutil usn queryjournal V:` returned "Error 1179: The volume change journal is not active."
- Two bench runs both printed `mft: no USN journal` and `[MFT]`.
- No `.snap` file was written.
- No journal was created.

**On that disposable VHD only**, I then created a 1 MB journal (`fsutil usn createjournal`) to test the
remaining paths:

| Case | Result |
|---|---|
| Small change | `[MFT-incremental records=18]` |
| 3000 new files (> 25 % of records) | `journal read failed / too many changes` → `[MFT]`, then incremental again |
| `fsutil usn deletejournal` + recreate (new ID) | `snapshot journal id/position no longer in the journal` → `[MFT]`, then incremental again |
| 60 000 renames: `FirstUsn` 0 → 0xC80000, past the saved USN (journal wrapped) | rejected → `[MFT]`, then incremental again |

The forced full read after these gave identical counts. The VHD was detached and deleted, and its
snapshot removed.

**Other options:**
- Forced full read: `bench X:\ 0 full` always prints `[MFT]` and still writes a fresh snapshot.
- `FASTSCANNER_NO_SNAPSHOT=1`: `[MFT]`, and the snapshot file's timestamp was unchanged.

### GUI (screenshots taken with PrintWindow, window driven by PostMessage)
- `FastScanner.exe C:\` starts as a journal update: sidebar "0.3 s", status bar
  "journal update: C:\ 0.11 s · 1 361 636 files". Live updates then follow every few seconds
  (0.16–0.19 s each) as C: changes.
- Navigate C:\ → Users → me, then create a 3 GB file in `C:\Users\Public\fs_usn_test\bigdir`:
  - After 5 s the title is still `C:\Users\me`, so the view was preserved across the swap.
  - Back goes to `C:\Users`, which now shows 278 GB (275 GB before), with C: at 430 GB (427 before). The
    Public segment appeared.
- Navigate to Public → fs_usn_test → bigdir, then delete `bigdir`:
  - The view falls back to `C:\Users\Public\fs_usn_test`.
  - Back then goes to fs_usn_test → Public → Users, so the history was preserved by path.
- 60 × F5 (a subfolder rescan) every 0.33 s, so some presses cancel running live updates:
  - The app kept responding and live updates continued afterwards: a 1 GB file created after the stress
    showed up (C: 427 → 428 GB).
  - The GUI file count (1 360 646) matched a full bench read taken seconds earlier (1 360 630).
- Steady state with C: shown: 13.5 % of one core (4.06 s CPU in 30 s). Private memory 274 → 275 MB over
  90 s. `CloseMainWindow` exits cleanly.
- Not exercised visually: re-applying a hidden (`NF_COLLAPSED`) folder after a swap (it needs the context
  menu); the code path is the same path resolution as for history.

## Timings (i5-13600KF, best of 2–3 runs, disks shared with other activity)

| Drive | Full MFT read | Incremental (total, incl. snapshot load) | Snapshot load | Snapshot write (after result) | Snapshot size |
|---|---|---|---|---|---|
| C: (1.72 GB $MFT, 1.36 M files) | 2.9–3.6 s (4.3–4.5 s in noisy runs) | **0.19–0.21 s** (5 s of activity: 350–620 journal entries, 73–138 records) | 78–110 ms (up to 170 ms noisy) | 95–170 ms | 140.9 MB |
| G: (870 MB read, 0.48 M files) | 5.5–7.0 s (device bound) | **0.074–0.082 s** | 31–47 ms | 80 ms | 68.6 MB |
| D: (63 MB) | 0.32–0.42 s | 0.006–0.007 s | — | 4 ms | 3.5 MB |

C: incremental breakdown (`MFT_DEBUG=1`): load 78–94 ms, journal read under 1 ms, re-read of about 100
records 0–1 ms (single-threaded FSCTL), merge 0–16 ms, tree build 78–94 ms, sizes + sort 15–30 ms. G: had
no activity during its 5 s gaps (only the 16 system records were re-read); with 31 changed records after
the mutation test it took 0.082 s.

## Files changed
- `src/mft.cpp`:
  - state/tree split and state-owned names
  - snapshot load/save with hash and validation
  - journal update: read, FSCTL re-read, extension records, merge, compaction
  - `QueryUsnJournal`
- `src/scanner.h`: `ScanMode`; new `ScanProgress` fields; `MftState` forward declaration; `ScanOptions`;
  `Tree::keep`; `ScanInto`/`ScanMft` signatures; `SaveMftSnapshot`; `QueryUsnJournal`.
- `src/scanner.cpp`: `Tree::keep`; `ScanInto` with options, kept-state hand-over, snapshot save after
  `done`, `finished`.
- `src/bench.cpp`: mode tags, `full` argument, `threads=0` meaning default, result time vs write time.
- `src/main.cpp`: live update (`liveTick`, `startUpdate`, `finishUpdate`, `swapTree`, `stopWorker`),
  lazy join, per-drive kept state, status text.
- `src/strings.h`: `modeJournal` (RU and EN).
- `README.md`: snapshots, fallbacks, forcing a full read, `FASTSCANNER_NO_SNAPSHOT`, the privacy note,
  and the bench arguments.
- There is no new `.cpp`, so `build.bat` is unchanged.

## Self-review findings (fixed)
1. Phase 2 of the re-read overwrote phase 1's name scratch buffers, which would have left dangling name
   pointers. They are now appended. Found before the first run.
2. The snapshot was loaded fully before the journal ID/range was checked. The check now uses the header
   only.
3. The forced re-read of records 0–63 hit `$Secure`'s non-resident attribute list, and so a 180–435 ms
   volume flush on every update. It is now limited to records 0–15, and a metadata record with a
   non-resident list is left untouched.
4. `skipUnchanged` was relative to the starting state. After a cancelled live update the state was dropped
   (which stopped live updates), and a later update from the older snapshot could wrongly report
   "unchanged" (e.g. a file created and then deleted in between would stay on screen). Fixed in
   `c1d26a0`: the skip applies to the kept state only, and a discarded result forces a rebuild.
5. The journal-entry debug count was reported after deduplication; it now counts the raw entries.
6. (Found in the final review, fixed in `8332b6f`.) In phase 1, a journaled record that is *now* an
   extension record returned before its own slot was reset. If a deleted file's record had been reused as
   another file's extension record, the deleted file would have stayed in the tree and the snapshot. Now
   every re-read record's slot is reset first, and then an extension record is handed to its base. After
   the fix, the G: mutation test is again byte-identical (sorted, 476 918 lines) and the C:/D:/G: gate
   shows 0 problems.

### Additional measurements (after `8332b6f`, `MFT_DEBUG=1`)
- 10 000 new files in the C: test folder: 10 029 records re-read in 6 ms (12 threads), 0.24 s in total.
- 10 000 rewrites of those files: 0.21 s. Deleting them: 0.21 s.
- 60 000 new files: `$MFT grew: 1765120 -> 1794048 records`. 60 199 records re-read in 47 ms, 0.298 s in
  total, `nodes=1781778`. A forced full read right after gave `nodes=1781777` and took 4.24 s.
- Deleting them: 60 964 records, 0.284 s.
- Extrapolated, the 25 % limit (~440 k records on C:) is about 0.35 s of re-reading, so the threshold is
  sound.
- Eight normal C: updates at 8 s intervals: 0.186–0.202 s each, with 0 raw attribute-list reads.
- Two unexplained outliers: 0.70 s (515 ms in the re-read phase, 10 032 records) and 0.985 s (9 013
  records after about 10 min of activity). Both happened before the raw-list counter existed. The likely
  causes are a raw attribute-list read (volume flush) or cold record reads. `MFT_DEBUG` now reports raw
  list reads and `$MFT` growth, so future runs will show which.

## Concerns
- **Live-update CPU on C:.** C: has real size changes almost every 2 s (logs, browser caches), so most
  polls rebuild the tree. That is about 0.17 s per rebuild, roughly 13 % of one core while C: is on
  screen. Minimized windows and drives not shown are not polled. A minimum interval between rebuilds
  (e.g. 10 s) would cut this if wanted; the brief asked for about 2 s.
- **Snapshot size.** The C: snapshot is 141 MB (about 100 bytes per record, 70 % of it name characters).
  It is rewritten after every changed full scan or incremental rescan (about 0.1 s after the result, not
  delaying it). During live updates it is rewritten at most every 5 min. An unchanged incremental does not
  rewrite it, so on a quiet drive the saved USN can age until the journal wraps; that just costs one full
  read.
- **Metadata records with a non-resident `$ATTRIBUTE_LIST`** (`$Secure`) are not re-read by updates. Their
  shown size is always 0 (named streams only). A user file with a non-resident list is re-read, including
  one raw read, costing the one-off volume flush (0.2–0.5 s on C:).
- **Open-and-growing files.** NTFS journals such a file on the first write and again on close. Until the
  close, an incremental result can show a smaller size than a full read would. This is inherent to the
  journal, and it converges.
- **The > 25 % threshold.** The fallback itself was tested on the tiny VHD. On C:, re-reading 60 k records
  took 47 ms, so 25 % (about 440 k records) extrapolates to about 0.35 s warm; I did not measure it at
  that scale.
- **Cost of a cancelled live update.** A rescan that cancels a live update (e.g. F5 in a subfolder) drops
  the kept state. The next update then reloads the snapshot file (about 0.1 s on C:). With
  `FASTSCANNER_NO_SNAPSHOT=1` it does one full read in the background instead. Either way the result is
  correct, because of the `rebuild` flag.
- **Pre-existing rendering bug, not touched:** a very long file name label under `C:\Users\user2`
  (Downloads) is drawn radially far outside its segment.

---

## Fix round 1: live swap during a modal loop (Critical, commit `084e6d1`)

**Finding.** `TrackPopupMenu`, `MessageBoxW`, `SHFileOperationW` and `SHEmptyRecycleBinW` run modal
loops that still dispatch `WM_TIMER`. Through the chain liveTick → startUpdate → pollScans →
finishUpdate → swapTree, the drive's tree could be replaced while `nodeMenu` or `fileOp` held a node index
into the old tree. The command then acted on whatever node now had that index.

**What changed (`src/main.cpp`).**
- A new `App::modal_` counter with an RAII `ModalScope`. It wraps the bodies of `nodeMenu` (menu plus
  command, including the nested `fileOp`), `fileOp` (message box and shell delete), `driveMenu` and
  `emptyRecycleBin`.
- While `modal_ > 0`, `liveTick` starts no update. `pollScans` leaves a finished update pending (its
  `finishUpdate`/`swapTree` runs on the first poll after the modal loop ends; timer 1 stays alive because
  the drive is still `updating`).
- Belt and braces: `nodeMenu` captures the `Tree*` before the menu and returns without acting if the tree
  object changed, the drive isn't Ready, or `node >= count()`. `fileOp` only calls `removeNode` if the
  tree is still the same object.
- I audited the other paths. Nothing else keeps a node index or a `Tree&` across a modal call or a timer
  tick:
  - `driveMenu` holds only the drive index.
  - `emptyRecycleBin` reads the tree only after the modal call returns.
  - `segs_`/`hoverSeg_` are cleared by `swapTree`.
  - `cur_`/`history_` are re-resolved by path.
  - `onClick` acts on the current `segs_` synchronously.
  - A subfolder rescan (`startScan(di,node)`) first cancels a running update in `stopWorker`, which
    discards it without swapping.

**Test** (scratchpad `gui.ps1`: the window is driven with PostMessage; keys are posted to the popup menu
window `#32768`; the message box is answered with WM_COMMAND IDYES):
1. Create `C:\Users\Public\fs_usn_test\deep\er\big.bin` (20 GB, so the path is a wide sector) and start
   `FastScanner.exe C:\`.
2. Click the `er` ring. Title: `C:\Users\Public\fs_usn_test\deep\er`.
3. Right-click the centre disk to open the node menu for `er`, and post Down.
4. While the menu is open, create 50 files in `fs_usn_test`. These are level-4 nodes, so every level-5
   index, including `er`'s, moves in a rebuilt tree. Wait 7 s (3+ polls; I checked that the journal
   NextUsn moved).
5. Post Down ×5 and Enter to select "Copy path".

| Build | Clipboard after "Copy path" |
|---|---|
| Fixed build (run 1) | `C:\Users\Public\fs_usn_test\deep\er` |
| Fixed build (run 2, final binary) | `C:\Users\Public\fs_usn_test\deep\er` |
| **Negative control** (temporary build with ModalScope and the post-menu check disabled, same steps) | `C:\Users\other-user\Pictures\Desktop Backgrounds\23. Windows Logo 2.jpg` |

The negative control reproduces the hazard and shows the test detects it. The temporary build was
discarded and the fixed source restored before the final build.

**File-operation test on the final binary.** Same steps, but I chose "Delete permanently":
- A change and 7 s of polls happened while the menu was open; 50 more files and 6 s of polls happened
  while the confirmation box was open. Then I posted IDYES.
- Result: `er exists after delete: False`, `deep exists: True`, and `fs_usn_test` went from 351 to 451
  entries, which is exactly the 100 files created during the test. Nothing else was deleted.
- The deferred update then applied: the view moved to the closest surviving folder
  (`C:\Users\Public\fs_usn_test\deep`).

Two of the attempts (one Copy path, one Delete) aborted because Windows dismissed the popup menu when the
app lost activation during the scripted run. In both cases nothing was executed and nothing was deleted,
and a retry succeeded.

**Build and gate.** `build.bat` gave BUILD OK with no warnings. Bench on C::
- `[MFT-incremental records=10810] time=0.241s nodes=1736095 files=1366962 … integrity problems: 0`
- `[MFT mft=1712MB] time=2.995s nodes=1736126 files=1366971 … integrity problems: 0`

The two results differ by activity between the runs. The test folder was removed and the app exited
cleanly.

---

## Final fix wave (whole-branch review of 48a0770..425eab2)

Commits on `perf`, on top of 425eab2:
- `4e8af58` MFT: large clusters, open-file set, snapshot v2 (identity, DACL, temp cleanup)
- `a440022` GUI: full rescan (Shift+F5, drive menu), live-update throttle and fixes

### Changes, by finding

1. **Clusters of 512 KB to 2 MB.**
   - The read chunk is now `max(256 KB, cluster)`. This applies to the chunk list, the worker
     `AlignedBuf`, and the `ReadNonResident` piece size. Both values are powers of two, so every chunk
     holds whole clusters.
   - The guard `kChunkBytes % cluster` was replaced with "cluster is a power of two and ≤ 2 MB".
2. **Open and growing files.**
   - (a) `MftState::open` is a sorted set of records whose last journal entry lacks
     `USN_REASON_CLOSE`.
     - `ReadJournal` now also reads `Reason`, tracks the last entry per record, and adds or removes
       records from the set.
     - Every update re-reads the open set. A record that is freed or out of range leaves the set.
     - A whole read seeds the set from the journal history (`FirstUsn..NextUsn`): 15–62 ms and about
       300 k entries on C:, giving about 300–480 open files.
     - Because re-reading the open files every time would repeatedly hit a file with a non-resident
       `$ATTRIBUTE_LIST` (a 0.2–1.2 s raw-read volume flush each time), the state also keeps a
       `(base, extension)` map. It is collected for free during the whole read. An update uses it for
       records re-read only because they are open; journaled records still read their list.
     - The snapshot is now **v2**. It adds `MftStartLcn`, `TotalClusters`, the open set and the
       extension map. v1 snapshots are rejected, which costs one whole read per volume.
   - (b) `startScan(di, node, full)` passes `useSnapshot=false`. It is triggered by **Shift+F5** and by
     the drive menu item "Full rescan (ignore journal)". Both
     strings show `Shift+F5`.
3. **Fast mode off.** `liveTick` returns while `!allowMft_`. Turning fast mode off stops live updates
   and releases every drive's kept state. A drive that is still scanning drops its state when the scan
   finishes (`pollScans`).
4. **Orphan temp files.** `DeleteStaleTemps` removes `<snapshot>.*.tmp` at the start of both load and
   save. A temp file another instance is still writing is opened with share mode 0, so it survives.
   `WM_QUERYENDSESSION` returns TRUE, and `WM_ENDSESSION(TRUE)` falls through to the `WM_CLOSE` path,
   which cancels and joins the workers.
5. **Snapshot access rights.** The snapshot is created with SDDL `D:P(A;;FA;;;SY)(A;;FA;;;BA)`; the
   DACL moves with the file on rename. The README privacy wording is fixed.
6. **Deleted item reappearing.** If `removeNode` runs while an update is running or waiting behind a
   dialog, `dropUpdate` makes `finishUpdate` discard that tree and set `rebuild`.
7. **Journal query failures.** It now takes 5 failed `QueryUsnJournal` calls in a row before a drive
   stops live updating.
8. **Snapshot identity.** Header and kept state are compared on serial, recSize, **MftStartLcn** and
   **TotalClusters** (`SameVolume`).
9. **README.** Updated for the walker thread count (4–12), the 256 KB read chunk, Shift+F5 / full
   rescan, open files, the 10 s throttle, and access rights.
10. **`lastSave`.** It is set only when `ScanProgress::saved` is true; `SaveMftSnapshot` now returns bool.
11. **Throttle.** At most one live update per 10 s per drive (`kLiveMinInterval`); the journal is still
    polled every 2 s. Drives with open files are re-read every 10 s even when the journal hasn't moved.
    F5, Shift+F5 and the menus are not throttled.

### Validation

**Build.** `build.bat` gives BUILD OK with no warnings (the final binaries were built from the
committed source).

**Integrity gate** (`bench X:\ 0 full` / `bench X:\` / `bench X:\ 0 nomft`):

| Drive | Full MFT | Incremental | Folder walk |
|---|---|---|---|
| C: | 2.738 s, 1736364 nodes, 0 problems | 0.203 s, 1736364 nodes, 0 problems | 12.0 s (cold), 1736253 nodes, 0 problems |
| D: | 0.741 s, 61819 nodes, 0 | 0.014 s, 61819 nodes, 0 | 0.121 s, 0 |
| G: | 6.863 s, 670227 nodes, 0 | 0.081 s, 670227 nodes, 0 | 6.58 s, 0 |

**Incremental equals a full read (G:).** I re-ran the mutation script on G:: `[MFT-incremental
records=35] 0.090s nodes=670239 files=476950` against `[MFT] nodes=670239 files=476950`, with the same
allocated total. The sorted per-file lists are byte-identical (476 950 lines).

**Fallbacks with v2** (`corrupt_test.ps1`):
- A flipped byte, a truncated file, a changed journal ID, a USN before FirstUsn, a garbage file and an
  empty file were all REJECTED and led to `[MFT]`. The next run was `[MFT-incremental]`.
- `FASTSCANNER_NO_SNAPSHOT=1` left the snapshot untouched.
- A leftover v1 snapshot was REJECTED once on the first run.

**Large clusters (item 1).** Scratch 2 GB VHDs: partition `align=4096`, `format V: /FS:NTFS /A:2M` (or
`/A:512K`). Diskpart's `unit=` rejected these sizes. Journal created on the scratch volume only.
- **2 MB clusters:**
  1. Without a journal: `[MFT mft=2MB] … integrity problems: 0`.
  2. After creating a journal: `[MFT]` again, and a snapshot is written.
  3. After 50 new files, 111 deletions and a rename: `[MFT-incremental records=180] nodes=266
     files=258` against the full read `[MFT] nodes=266 files=258`. The per-file lists are identical
     (258 files).
- **512 KB clusters:**
  1. `[MFT] … integrity problems: 0`.
  2. The big change set exceeded 25 % of this tiny MFT (about 256 records), so it fell back to a full
     read, which is expected.
  3. A small change afterwards: `mft: journal … re-read 20 records … changed; 0 open files` and
     `[MFT-incremental records=20] … integrity problems: 0`.
  4. The "identical: False" line in that run compares two *full* reads, between which Windows created
     2 items on the fresh volume.
- Both VHDs were detached and deleted, and their snapshots removed.

**Open and growing file (item 2a)**, `grow_test.ps1`. A PowerShell job keeps
`C:\Users\Public\fs_usn_test\grow.bin` open and appends 4 MB per second for 45 s. `bench C:\` output:
```
--- file opened after the snapshot: incremental rescans while it grows
MFT-incremental  grow.bin=    29360128  real on-disk:     29360128  integrity problems: 0
MFT-incremental  grow.bin=    62914560  real on-disk:     75497472  integrity problems: 0
MFT-incremental  grow.bin=   130023424  real on-disk:   121634816  integrity problems: 0
--- full read, then incrementals from its snapshot (open set seeded from the journal history)
MFT              grow.bin=   130023424  real on-disk:    146800640  integrity problems: 0
MFT-incremental  grow.bin=   197132288  real on-disk:    184549376  integrity problems: 0
MFT-incremental  grow.bin=   188743680  real on-disk:    188743680  integrity problems: 0
--- after close
MFT-incremental  grow.bin=   188743680  real on-disk:    188743680  integrity problems: 0
MFT              grow.bin=   188743680  real on-disk:    188743680  integrity problems: 0
```
- "real on-disk" is the file length read *after* each bench run. The bench value is the allocated
  size, which includes NTFS preallocation, so it can briefly exceed the length.
- Before this fix, the second and third incremental values would have stayed at the first one: no
  journal entries are written while the handle stays open.

**Access rights, temp files, identity (items 4, 5, 8).**
- `icacls F44EF0104EEFC986.snap` shows `NT AUTHORITY\SYSTEM:(F)` and `BUILTIN\Administrators:(F)`
  only.
- A process with a basic-user token (`runas /trustlevel:0x20000`) reading the snapshot gets
  **ACCESS-DENIED**. The same token reading README.md gets READ-OK (control).
- A planted `F44EF0104EEFC986.snap.99999.tmp` exists before `bench G:\` and is gone after it.
- `SameVolume` and the header check are exercised on every load. No mismatch was tested separately:
  the header is covered by the hash.

**GUI smoke check (items 2b, 3, 11).**
- Screenshots were not possible this time: our session (ID 1) was disconnected and the console belonged
  to another user (`query user`), so DWM composes nothing and PrintWindow returns black.
- Instead I used a **temporary trace build**. It adds a `Trace()` call at startScan, scan done, live
  swap / unchanged and the drive-menu command, writing to `%TEMP%\fs_trace.txt`. The build was driven
  with posted input: `WM_KEYDOWN VK_F5`; Shift+F5 through `AttachThreadInput` + `SetKeyboardState`; the
  drive menu through right-click, `MN_GETHMENU` + `GetMenuString`, and keys posted to `#32768`.
- The committed `main.cpp` was restored and rebuilt afterwards (`git status` clean, no `Trace(`
  left).
- The layout and drawing code is unchanged since the earlier screenshots in this report, apart from the
  new menu item.

Trace output (a 20 MB/s writer held `grow.bin` open from 20:11:19; no keys were pressed until 20:12:13):
```
20:11:19.002 SCAN DONE  [journal update:  C:\  0.65 s  ·  1 369 169 files]  view=C:\ size=474786934000
20:11:30.482 LIVE SWAP  view=C:\ size=474787032424 openFiles=473
20:11:40.508 LIVE SWAP  view=C:\ size=474789621160 openFiles=479
20:11:50.605 LIVE SWAP  view=C:\ size=474978184680 openFiles=479      (+189 MB)
20:12:00.581 LIVE SWAP  view=C:\ size=475229474344 openFiles=479      (+251 MB)
20:12:10.620 LIVE SWAP  view=C:\ size=475418275440 openFiles=478      (+189 MB)
20:12:13.513 startScan drive=C:\ node=0                               <- F5
20:12:13.640 SCAN DONE  [journal update:  C:\  0.11 s  ·  1 369 171 files]  size=475481153296
20:12:16.541 startScan drive=C:\ node=0 FULL                          <- Shift+F5
20:12:19.491 SCAN DONE  [MFT read:  C:\  2.94 s  ·  1 369 171 files]  size=475535629552
drive menu items: Zoom | Rescan | Full rescan (ignore journal)<TAB>Shift+F5 | Open | — | Include in summary | Fast mode…
20:12:45.889 driveMenu cmd=11                                         <- "Full rescan" chosen
20:12:45.922 startScan drive=C:\ node=0 FULL
20:12:48.736 SCAN DONE  [MFT read:  C:\  2.79 s  ·  1 369 171 files]
20:13:05.413 driveMenu cmd=10                                         <- fast mode off
20:13:11.957 SCAN DONE  [folder walk:  C:\  6.49 s  ·  1 369 067 files]
(no LIVE line in the following 30 s; private memory 315 MB -> 221 MB; CloseMainWindow -> exited)
```
Findings from the trace:
- Live swaps come exactly every ~10 s (the throttle).
- The growing file adds about 190–250 MB per swap, matching 20 MB/s, and the journal isn't involved.
- F5 on the root is a journal update, and Shift+F5 and the menu item are whole reads.
- With fast mode off, live updates stop and the states are released.

**Not exercised at run time:**
- WM_ENDSESSION (the code path is the same as WM_CLOSE, which is tested).
- Item 6: an app deletion racing a running update.
- Item 7: transient `QueryUsnJournal` failures.

Items 6 and 7 are simple state checks and are reviewed in code only.

**Clean-up.** No VHD is attached (`Test-Path V:\` returns False) and no `.vhdx` is left. The test
folders on C: and G: are removed, the trace file is deleted, and the scratch-volume snapshots are
removed.

### Remaining concerns
- **Journaled records with a non-resident attribute list** still get a raw list read. On C: two busy
  records do this; the cost is 0 ms to 1.2 s per bench run, depending on how much dirty metadata the
  volume flush has to write. Records re-read only because they are open use the extension map.
- **Cost of the open set.** C: has about 300–480 open files (logs, hives, databases). They are re-read on
  every update, and a drive with open files is updated every 10 s even when the journal is quiet. This
  costs a few ms of FSCTLs plus the merge; it rebuilds only when something visible changed.
- **Snapshot size** grew slightly with v2 (C: 142.5 MB).
