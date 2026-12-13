# Task 1 report: skip unused $MFT records via $BITMAP

Files: src/mft.cpp. Commit on `perf`: see `git log -1`.

Implemented
- Record 0 loop no longer stops at $DATA; also handles unnamed $BITMAP (0xB0), resident or non-resident (runs via ParseRuns, real size at 0x30, unbuffered cluster reads). Any failure -> empty bitmap -> read everything. Sanity check: bits 0 and 5 must be set, else bitmap discarded. Records beyond bitmap length count as used.
- Chunk list: wholly-free chunks dropped, edges trimmed to cluster alignment, firstRecord adjusted. No splitting.
- Workers skip records with bit clear (bitmap authoritative). prog.phaseTotal = scheduled bytes. MFT_DEBUG prints "bitmap used, scheduled X of Y MB (skipped Z)".
- kChunkBytes 4 MB -> 256 KB. Sweep (best of 2, G: read+parse / skipped): 4MB 6.13s/75MB; 1MB 6.05s/98MB; 256KB 5.75s/140MB; 64KB 5.75s/192MB but C: slower (2.95s vs 2.4s). 256 KB chosen.

Tests (bench.exe <X>:\ with MFT_DEBUG=1, old = copy of pre-change binary, back-to-back)
- G: old 6860 ms (147 MB/s) -> new 5828 ms; total run 6.92s -> 5.90s; MFT bytes 1010 -> 870 MB. nodes=670159 files=476874 allocated identical; integrity 0.
- C: old 2469 ms -> new 2422 ms (skips only ~12 MB of 1724); nodes=1722834 files=1361070 allocated differ by <1 MB between runs only due to live disk; old/new equal nodes/files back-to-back; integrity 0.
- D: 266 -> 281 ms (noise, 89 -> 63 MB read); nodes=60804 files=51461 identical; integrity 0.
- Build warning-free (BUILD OK).

Concerns
- Free records on G: are scattered, so even 256 KB chunks skip only ~14 % of bytes (not the ~40% implied by 60 % usage); further gain would need splitting reads (excluded by brief). G: gain ~15 %.
- C: counts drift between runs (live system), not a regression.
- Self-review: no issues found; git warns about LF->CRLF on mft.cpp (pre-existing autocrlf).
