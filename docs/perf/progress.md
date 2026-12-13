# SDD ledger — plan: docs/plans/perf-plan.md

Spec: user message "Do all three items" -> three items of docs/research.md §4 as restated in plan header. No separate spec file; rulings provisional against that.
Base commit (branch perf start): see `git log` — plan commit on top of 48a0770.

## Preflight scan
| Pair / task | Shared | Finding |
|---|---|---|
| T1 x T2 | src/mft.cpp (chunk list / MftState) | T2 refactors ScanMft into state + build; T1 changes chunk building. Sequential order T1 then T2 -> T2 must keep T1's bitmap skip in the full-read path. No contradiction. |
| T2 x T3 | src/scanner.cpp (ScanInto dispatch vs ScanJob) | Different regions; T3 must not change ScanInto's MFT/snapshot dispatch that T2 adds. No contradiction. |
| T1 self | mft.cpp only | consistent (tests = bench integrity + counts) |
| T2 self | many files + build.bat | consistent; "do NOT create journal" + fallback consistent with Global Constraints |
| T3 self | scanner.cpp | consistent |
Ruling: hard-link counting stays per-link — user did not answer the hard-link question in their last message; keeping existing behaviour is the reversible choice — cost if wrong: one follow-up change in mft.cpp build step.
Ruling: execution order T1 -> T3 -> T2 (walker before snapshot) — T3 is small and independent, T2 is largest and benefits from a stable scanner.cpp — cost if wrong: none (tasks independent).
Task 1: dispatched (BASE 1533cb4, implementer sonnet)
Task 1: implementer DONE_WITH_CONCERNS ebd200f (G: 6.86->5.83s, chunk 4MB->256KB; scattered free records limit skip to ~14% bytes)
Task 1: review dispatched (package review-1533cb4..ebd200f.diff)
Task 1: minor (deferred): kChunkBytes 256KB makes clusters >256KB fail the guard -> fallback (regression for 512KB-2MB clusters); fix: chunk = max(kChunkBytes, cluster)
Task 1: minor (deferred): $BITMAP parsing nested in ScanMft; extract ReadMftBitmap helper; hoist recUsed check
Task 1: minor (deferred): on-disk $MFT bitmap may lag on live volume (brief mandates bitmap authoritative)
Task 1: warn resolved — counts/integrity evidence present in task-1-report.md
Task 1: complete (commits 1533cb4..ebd200f, review clean)
Task 3: dispatched (BASE ebd200f, implementer opus — concurrency design)
Task 3: implementer DONE_WITH_CONCERNS bc7a6ab (C: 4.33->3.19s, G: 2.39->2.52s, default threads 12)
Task 3: Ruling: keep open-in-taking-worker per brief despite G: +5% — C: -26% on the system disk outweighs; parent-worker variant loses the C: gain — cost if wrong: ~0.1 s on G:-like disks, a later hybrid tweak
Task 3: Ruling: MFT reader shares DefaultThreadCount()=12 — measured C: MFT 12==20, G: I/O-bound regardless — cost if wrong: small MFT slowdown on very fast NVMe
Task 3: Important (plan-mandated trade-off) G: +5..17% vs C: -10..26% — Ruling: accept, see earlier ruling; hybrid eager-open deferred as follow-up — cost if wrong: ~0.1-0.4 s on G:
Task 3: minor (deferred): DefaultThreadCount comment overclaims (G: MFT@12 unmeasured, 12 ties 8)
Task 3: minor (deferred): comment wake-count heuristic & publish-window spin
Task 3: minor (deferred): cancellation mid-walk untested — exercise in final verification
Task 3: complete (commits ebd200f..bc7a6ab, review clean, 1 ruled)
Task 2: dispatched (BASE bc7a6ab, implementer opus)
Task 2: Ruling: corrupt snapshot => full scan; incremental timing includes snapshot load; polling only Ready MFT-produced drives — cost if wrong: minor perf
Task 2: implementer DONE 209b5ef..8332b6f (C: 3s->0.2s incl 0.1s load of 141MB snap; G: 6s->0.08s)
Task 2: verified no leftover VHD/test folder; snapshots 3.5/141/69 MB in LOCALAPPDATA
Task 2: review dispatched (review-bc7a6ab..8332b6f.diff)
Task 4: added by user request (hybrid for G:), BASE cf9e7b2; Ruling: run T4 implementer concurrently with read-only T2 review; any T2 fix round waits until T4 is committed — cost if wrong: none (reviewer is read-only)
Task 2: review Needs fixes — Critical: live tree swap during modal loop (menu/MessageBox/SHFileOperation) -> stale node index -> wrong file recycled/removed or OOB (main.cpp nodeMenu/fileOp/swapTree)
Task 2: minor (deferred): UI thread join up to ~0.5s in stopWorker (no cancel checks between phases)
Task 2: minor (deferred): QueryUsnJournal on UI thread every 2s
Task 2: minor (deferred): lastSave advanced when nothing saved
Task 2: minor (deferred): attribute-walk loop duplicated x5 in mft.cpp; mft.cpp ~1270 lines — move snapshot code to snapshot.cpp
Task 2: minor (deferred): history duplicates after swap re-resolution
Task 2: minor (deferred): no FlushFileBuffers before rename (hash catches it)
Task 2: minor (deferred): kept state not freed when MFT mode off
Task 2: minor (deferred): live update ~13% of a core on C:; min interval between rebuilds
Task 2: fix round 1/5 dispatched (resume implementer; FIX_BASE 8332b6f; HEAD now cf9e7b2 incl plan commit)
Task 2: fix round 1 implementer DONE 084e6d1 (ModalScope guard + tree-identity check)
Task 2: fix round 1 re-review dispatched (review-cf9e7b2..084e6d1.diff)
Task 4: dispatched (BASE 084e6d1, implementer opus) concurrently with read-only T2 re-review
Task 2: fix round 1/5 (1 addressed, 0 open; commits cf9e7b2..084e6d1)
Task 2: minor (deferred): Tree::at unchecked — future modal paths skipping modal_ would read OOB silently
Task 2: minor (deferred): finishUpdate early returns without invalidate (unverified harmless)
Task 2: complete (commits bc7a6ab..084e6d1, review clean after 1 fix round)
Task 4: implementer DONE_WITH_CONCERNS 7139c3b (G: 2.40->1.85s, C: 3.13->3.21 best/median equal, D: same; threshold 16 subdirs, batch 64)
Task 4: review Needs fixes — Important: C: parity not shown (5-round medians hybrid 7-14% worse at 8/12; report summary misstates)
Task 4: minor (deferred): markOpenError helper (dup NF_ERROR/errors); bad_alloc leak note; many handles open for huge dirs comment; BENCH_CANCEL message when scan finished early; comment should credit chunked publishing
Task 4: fix round 1/5 dispatched (resume implementer; FIX_BASE 7139c3b)
Task 4: fix round 1 implementer DONE 425eab2 (comments only; 20-round interleaved A/B C: parity: P(T3 slower)=52%/50%; G: median 2.75->1.89s)
Task 4: fix round 1/5 (1 addressed, 0 open; commits 7139c3b..425eab2)
Task 4: minor (deferred): comment nits — header says 20 runs but D: from 5-round; 'unchunked C: 3.7-4.0s' slightly overstated; 'thresholds 4..256 within noise' loose (256 ~3% on C:)
Task 4: complete (commits 084e6d1..425eab2, review clean after 1 fix round)
Final: whole-branch review dispatched (48a0770..425eab2, opus)
Final: review With fixes — Important: (1) clusters >256KB lost MFT mode (regression); (2) F5 root can't refresh open growing files (journal only logs first write/close) + no GUI full rescan
Final: Ruling: fix wave includes both Importants (open-set tracking + Shift+F5/menu full rescan), minors 1,2,3,4,5,6,7, lastSave fix, min live rebuild interval ~10 s — cheap and user-visible; remaining deferred minors stay per reviewer triage — cost if wrong: small extra scope
Final: fix wave dispatched (resume T2 implementer; FIX_BASE 425eab2)
Final: fix wave DONE 4e8af58, a440022 (GUI verified via uncommitted trace build; no screenshots — console session disconnected)
Final: re-review — all 11 addressed, no new Critical/Important
Final: parked — dropUpdate not cleared on stopWorker/startScan/early returns (one valid update dropped, ~10 s delay) — Ruling: minor, deferred
Final: parked — open set only pruned by CLOSE/free; crash leftovers keep 10 s updates until touched — Ruling: minor, deferred
Final: parked — lastClosed map up to 8M entries on huge custom journals (transient memory) — Ruling: minor, deferred
Final: parked — stopWorker/WM_CLOSE joins bypass reap() so lastSave not updated — Ruling: minor, deferred
Final: complete (48a0770..a440022)
