# Fast Scanner

[![e313373/FastScanner MCP server](https://glama.ai/mcp/servers/e313373/FastScanner/badges/score.svg)](https://glama.ai/mcp/servers/e313373/FastScanner)

A fast disk usage viewer for Windows: a sunburst chart of what takes space on your drives, in the
spirit of Scanner 2.13 by Steffen Gerlach. On NTFS it reads the master file table (MFT) directly,
so a whole drive with two million files is scanned in a few seconds, and repeat scans take a
fraction of a second. A console version, `fsscan.exe`, gives the same data to scripts.

- **Requirements:** Windows 10 or 11, x64. Run as administrator for the fast MFT mode; without
  admin rights it still works by walking the folders.
- **Download:** `FastScanner.exe` and `fsscan.exe` from the Releases page; no installer, no
  dependencies. Windows SmartScreen may warn on first start because the files are not signed.
  Each release file carries a GitHub build attestation: `gh attestation verify <file> --repo e313373/FastScanner`.
- **Scoop:** `scoop install https://raw.githubusercontent.com/e313373/FastScanner/main/packaging/scoop/fastscanner.json`
  (winget: submitted, pending review).

## Performance
Measured on one machine: Intel Core i5-13600KF, Windows 11; C: is an NVMe SSD, D: and G: are SATA
SSDs. Warm cache unless noted, as administrator. Ranges are the spread of repeated runs.

**Whole drive, C: (NVMe, about 2 million files and folders, December 2026)**

| Scan | Time |
|---|---|
| First scan: whole $MFT read directly (2.4 GB of records) | 3.5-3.7 s |
| Repeat scan: snapshot + USN change journal | 0.24-0.58 s (depends on how much changed) |
| Whole $MFT read through NTFS (fallback for volumes that refuse raw reads) | 5.6-5.7 s |
| `fsscan list C:\ --format tsv` to a file: 1.64 million lines, 196 MB | 0.8 s including the scan |

**Comparison with other tools, C: (1.36 million files, September 2026)**

| Tool | Time |
|---|---|
| **FastScanner, MFT mode** | **2.7-2.8 s** |
| FastScanner, folder walk (no admin rights) | 3.9-8.6 s |
| dua-cli 2.45 | 5.6-6.9 s |
| WizTree 4.33 (`/export`, start to CSV written) | 9.5-16.1 s |
| gdu 5.37 | 9.6-11.5 s |
| robocopy `/L /E /MT:16` | 13.2 s |
| dust 1.2.6 | 32.3-32.7 s |
| .NET `EnumerateFileSystemInfos` | 44.0 s |
| Scanner 2.13 (2012) | 50.5 s |
| `cmd dir /s /a /b` | 83.1 s |
| PowerShell `Get-ChildItem -Recurse -Force` | 124.2 s |

The tools also report different totals for the same drive (from 324 GiB to 448 GB): stale sizes in
directory indexes, hard links counted once or per link, NTFS system files counted or not. The MFT
mode reads each file's own record, so its sizes are exact (see "Accuracy" below).

**SATA SSD drives**

| Drive | Scan | Time |
|---|---|---|
| G: (477 thousand files, September 2026) | whole $MFT read, before / after skipping free records | 6.9-11.2 s / 5.8 s |
| G: | repeat scan: snapshot + journal | 0.08 s |
| G: | folder walk, before / after the hybrid subfolder opening | 2.40 s / 1.85 s |
| D: (216 thousand files and folders, December 2026) | whole $MFT through NTFS (raw reads refused there) | 1.15 s (0.95 s of it reading) |
| D: | repeat scan: snapshot + journal | 0.02 s |

**One folder instead of a drive, fsscan (C:\Users, 1.1 million files)**

| Command | Time |
|---|---|
| `fsscan find C:\Users "*.exe" --min-size 100MB` (MFT, subtree of the drive's snapshot) | 0.24 s |
| the same with `--no-mft` (folder walk; directory cache state not controlled) | 19 s |

Both runs found the same 59 files.

What the speed comes from (details and profiles in `docs/research.md`):
- **One sequential read instead of a million folder opens.** The walk spends 94-97 % of its time in
  the kernel and file system filters (about 70 us per folder) and stops scaling at 8-12 threads; the
  MFT read runs at the device's speed (about 690-760 MB/s on C:), and parsing all records costs about
  0.2 s of CPU in total.
- **Reading less.** Free MFT records are skipped using the $MFT bitmap (G: 6.9 -> 5.8 s), and repeat
  scans read only the records the USN journal names (C: about 3 s -> 0.2-0.6 s).
- **Compact data.** 40 bytes per tree node, parallel sorting, Direct2D rendering with caching.
- Assembly would not help: user-mode code is under 10 % of the time.

## Running
`FastScanner.exe` scans all local drives in parallel and shows the "Summary".
`FastScanner.exe "D:\Games"` opens a folder or a drive right away.
`install.cmd` adds a "Show Usage with Fast Scanner" item to the Explorer context menu of folders and
drives: it writes the path of the `FastScanner.exe` next to the script into the current user's
registry, no admin rights needed. Run it again after moving the folder. `uninstall.cmd` removes the
item; run as administrator, it also removes the machine-wide item that the old
`Add FastScanner to Context Menu.reg` used to install.
Running as administrator also gives access to protected folders (SeBackupPrivilege).

## Controls
- Left click on a folder: zoom in; left click on the center / Alt+Up: go up; Backspace / Alt+Left /
  mouse side button: back
- Right click: menu - zoom, show/hide contents, rescan, open, show in Explorer, copy path, move to
  Recycle Bin, delete
- Right click on a drive in the left panel: include in / exclude from the summary; clicking the
  selected drive again rescans it
- Mouse wheel / + / -: ring depth; F5: rescan the current folder (for a drive root: update from the
  journal); Shift+F5 or right click on a drive -> "Full rescan": read the whole MFT, ignoring the
  snapshot and the journal; Esc: cancel the scan

## Console version: fsscan.exe (for scripts and models)
`fsscan.exe` is built by `build.bat` next to `FastScanner.exe`. It is the same engine without a
window: the result goes to stdout, PowerShell waits for it to finish, and the output can be piped.
Full reference: `fsscan --help` (plain ASCII; it can be handed to a model as is).

```
fsscan top  <path> [--depth N] [--min SIZE] [--limit N] [--files]
fsscan find <path> <mask>... [--min-size SIZE] [--newer 7d] [--older 30d] [--dirs] [--sort size|path|none] [--limit N]
fsscan list <path> [--min-size SIZE]
```
- `top`: the folder tree by size down to `--depth` (default 1). The first row is the path itself
  with the total. `--min` hides everything below the threshold. `--limit N` keeps at most the N
  largest entries per folder. `--files` also shows files next to folders (e.g. `pagefile.sys` in `C:\`).
- `find`: search by NAME (masks `*` and `?`, case-insensitive, the path is not matched) on the
  in-memory tree, largest first. `--dirs` searches folders instead of files. `--newer` / `--older`
  filter by modification time (`30m`, `12h`, `7d`, `2w` or a date `2026-12-01`); this costs one file
  system query per candidate left after the name and size filters, and adds the field `modified`.
- `list`: every file with its size, in tree order.
- Common options: `--format table|tsv|csv|json` (default: a table for people; the other formats give
  sizes in bytes), `--no-header`, `--no-mft`, `--full` (whole MFT, no snapshot), `--threads N`,
  `-q` (no notes on stderr). SIZE: `500MB`, `1.5GB`, `1024` (1024-based). `--min` and `--min-size`
  are the same option.

**Output.** stdout carries only the result, UTF-8 without a BOM. JSON is one object and pure ASCII
(non-ASCII characters are written as `\uXXXX`), so it survives any console code page:
`fsscan top C:\ --format json | ConvertFrom-Json`. For tsv/csv/table in PowerShell set
`[Console]::OutputEncoding = [Text.Encoding]::UTF8` first. Notes and the summary line (mode, time,
node count) go to stderr; JSON carries the same in the fields `mode`, `scan_seconds`,
`scanned_nodes`, `notes`. Exit codes: 0 success (also when `find` finds nothing), 1 usage error,
2 the path cannot be opened or the scan was cancelled (Ctrl+C). Sizes are the allocated space on
disk, as in the GUI.

**Mode.** As administrator on a local NTFS drive the MFT of the whole drive is read; a subfolder is
cut out of the drive's tree, so `find C:\Users` goes through the MFT too. Without admin rights, on a
non-NTFS or network drive, for a junction / mount point and with `--no-mft` the folders are walked:
slower, and files with hard links may show 0 bytes. stderr and `notes` say so. If the MFT could not
be read although the rights are there, fsscan says that too (`MFT_DEBUG=1` prints the reason). The
MFT snapshot is written after the result is out: the process exits after the write.

Write a drive root as `C:\` or `C:`, not `"C:\"` in quotes: the shell turns `\"` into a quote.
fsscan detects this case and says what to write instead. Quote the masks.

```
fsscan top C:\ --depth 2 --min 1GB
fsscan top C:\Users --depth 3 --min 500MB --limit 10 --format json
fsscan find C:\ "*.iso" "*.vhdx" --min-size 1GB
fsscan find D:\ node_modules --dirs --limit 20
fsscan find C:\Users "*.log" --newer 7d --format tsv
fsscan list D:\Projects --min-size 100MB --format csv > big.csv
```

Timings: see Performance above. Size history (`record` / `growth` commands) is not implemented yet.

## MCP server for AI agents
`fsscan mcp` turns the same engine into an MCP (Model Context Protocol) server, so AI agents such as
Claude Desktop, Claude Code or Cursor can call it as a tool. It talks over stdin/stdout only: no
network port is opened, nothing runs in the background, and the process exists only while the agent
that started it runs. The tools only read; they never change or delete anything.

| Tool | What it returns |
|---|---|
| `disk_usage_top` | the largest folders under a folder or drive, as a tree (`path`, `depth` 0-6, `min_size`, `limit` per folder, `include_files`) |
| `find_files` | files or folders by name pattern, largest first (`path`, `patterns`, `min_size`, `newer`, `older`, `directories`, `sort`, `limit`) |
| `list_files` | files with their sizes, at most `limit` (default 500), marked `truncated` when there were more |

Results are the same JSON as `--format json`. Paths must be absolute.

**Install in Claude Desktop:** download `fastscanner-<version>.mcpb` from the Releases page and open
it (or drag it into Settings -> Extensions). **Any other MCP client:** point it at `fsscan.exe` with
the argument `mcp`, for example in `claude_desktop_config.json`:

```json
{
  "mcpServers": {
    "fastscanner": { "command": "C:\\Tools\\FastScanner\\fsscan.exe", "args": ["mcp"] }
  }
}
```

or for Claude Code: `claude mcp add fastscanner -- C:\Tools\FastScanner\fsscan.exe mcp`.

The fast MFT mode needs administrator rights, and an MCP server runs with the rights of the agent
that starts it: start the agent as administrator to get it. Otherwise the tools walk the folders
(slower; the `mode` and `notes` fields say so). The server speaks both the `initialize` handshake
(protocol 2024-11-05 to 2025-11-25) and the per-request versions of 2026-07-28;
`tests/mcp_test.py` checks the protocol on every build.

## Two ways to scan
**MFT read (fast mode, `src\mft.cpp`).** For a full scan of an NTFS drive root the program opens the
volume (`\\.\C:`) and reads the master file table $MFT directly: in 256 KB blocks (at least one
cluster), in several threads, bypassing the OS cache. From the records it takes names and parents
($FILE_NAME), the size on disk ($DATA; for compressed/sparse files the space actually allocated, for
WOF/CompactOS the WofCompressedData stream), extension records and hard links. The tree is then
built in one pass. Administrator rights are required.

If the volume refuses direct reads, the records are taken from NTFS itself:
`FSCTL_GET_NTFS_FILE_RECORD`, one request per record in use, in several threads. This was seen on two
non-system SATA volumes (2026-12-12): `ReadFile` on `\\.\D:` fails with error 50
(ERROR_NOT_SUPPORTED) although the same sectors read through `\\.\PhysicalDriveN`, so something in
the volume stack refuses the reads; the SSDs are fine. The refusing layer is the Windows filter
`wcifs` (Windows Container Isolation), attached to those two volumes but not to C:. Tested on a
scratch VHD: without the filter the direct read passes, after `fltmc attach wcifs` it fails with the
same error 50, after detaching it passes again. `FileCrypt`, also attached to those volumes,
declined to attach to the test volume (0x801f000f) and is not needed to reproduce the failure.
`wcifs` has no permanent attach rules in the registry: some Windows service attaches it (probably
for Store apps / games in `WindowsApps` and `XboxGames` on those drives - not verified), so do not
detach it; the NTFS path works without that.
This path is slower than the raw read (C: 5.6 s vs 3.5 s; the two affected volumes 0.95 s and
1.6 s), needs no boot sector and no $MFT layout, and so should also cover a $MFT that has an
`$ATTRIBUTE_LIST` (not tested: no such volume at hand). Repeat scans go through the journal as
before. One exception: if a changed file's attribute list lives outside its record (a heavily
fragmented file), the update reads that list directly; on such volumes this fails and a full read
through NTFS is done instead (0.15-1 s on the affected volume). `MFT_DEBUG=1` prints the reasons.

**Folder walk (fallback mode).** Used automatically when there are no admin rights, the drive is not
NTFS (FAT32, exFAT, network) or the $MFT structure is unusual; also for rescanning single folders
(F5), where it is faster. Directories are read with `NtQueryDirectoryFile` in large blocks,
subfolders are opened relative to the parent's handle (`NtOpenFile` + RootDirectory), with a thread
pool sized to the CPU (4 to 12: beyond that, opening folders is bound by the kernel and filters and
gets no faster).

The MFT mode can be turned off: right click on a drive -> "Fast mode..." (the drive is rescanned at
once). The status bar on the right shows which mode was used ("MFT read" / "folder walk" /
"journal update").

### Snapshots and the change journal (USN)
After an MFT read the program saves the result (flags, sizes and names of all records) to a snapshot
`%LOCALAPPDATA%\FastScanner\<volume serial>.snap` (C: about 140 MB; written to a temporary file and
renamed, after the result is shown). The next full scan of the same drive loads the snapshot and
reads the NTFS change journal (USN) from the saved position: only the changed records are read again
(`FSCTL_GET_NTFS_FILE_RECORD`), the rest comes from the snapshot. On C: that is about 0.2-0.3 s
instead of about 3 s.

The snapshot is not used (and a full MFT read is done silently, writing a fresh snapshot) when: the
drive has no journal (the program does **not** create one), the journal was recreated or moved past
the saved position, the snapshot is damaged or from another volume, more than a quarter of the
records changed, or a read error occurs.

While a drive is on screen, the program asks the journal every 2 s whether anything changed and, if
so, updates the tree in the background (at most once per 10 s; the current folder, the "Back"
history and hidden folders are kept by path). While a menu or a dialog is open, the tree is not
swapped.

Open files: NTFS journals a file's growth only on the first write and on close, so a file that is
open and growing right now (a virtual machine disk, a download, a log) is invisible to the journal.
The program remembers files whose journal history has no close yet (the set is kept in the snapshot)
and re-reads them on every update - on F5 and in the background (then every 10 s, even if the
journal did not change).

Forcing a full read: Shift+F5 / "Full rescan" in the program, `bench.exe C:\ 0 full`; the
environment variable `FASTSCANNER_NO_SNAPSHOT=1` turns snapshots off completely (neither read nor
written), for bench and for the program.

**Privacy:** a snapshot contains the names and sizes of **all** files of the drive, including other
users' profiles and folders closed by permissions (the MFT is read past the permissions). So the file
is created with access for SYSTEM and the Administrators group only: a normal (non-elevated) program
of the same user cannot read it. The snapshot is never sent anywhere; it can be deleted at any time
(folder `%LOCALAPPDATA%\FastScanner`), the next scan is then simply a full one. Unfinished temporary
files (`*.snap.<pid>.tmp`, if the program was killed while writing) are deleted on the next snapshot
read or write.

### Accuracy
- The folder walk takes sizes from the directory index, and NTFS does not always update that copy.
  It is especially often stale for files with hard links: on a system drive thousands of files show
  as 0 bytes (about 14 GB "missing" on one test drive). The MFT mode takes the size from the file's
  own record and is exact.
- A file with several hard links (WinSxS, Edge, WindowsApps) is counted in every folder where it is
  visible, in both modes, so the MFT total is slightly larger than the space Windows reports as used.
- The MFT mode shows the NTFS system files ($MFT, $LogFile, $Extend...) - that space is really used.

## Building and debugging
`build.bat` (needs Visual Studio or Build Tools with the C++ x64 tools + Windows SDK; it finds them
itself) builds `build\bench.exe`, `fsscan.exe` and `FastScanner.exe`. If the program is running,
relinking it fails (LNK1104): close the window before building.
Release files are built by GitHub Actions from the tagged source (`.github/workflows/build.yml`); every
push to `main` is built and checked the same way.
`build\bench.exe <path> [threads] [nomft|full]` is a console speed test (`nomft` forces the folder
walk, `full` a full MFT read without the snapshot; `0` threads means the default). It prints the
mode: `[MFT]`, `[MFT-incremental]`, `[dir-walk]`; `time=` is the time to the finished result, the
snapshot write after it is reported separately.
Environment variables for bench: `MFT_DEBUG=1` - stage timings and the reason the MFT was not read;
`FASTSCANNER_MFT_VIA_NTFS=1` - read the records through NTFS even where the raw read works (to compare
the two paths); `BENCH_TOP=1` - top-level folder sizes; `BENCH_LIST=file` - dump "size -> path" of
every file (to compare modes).

AI agents: `AGENTS.md` says when and how to call `fsscan`. Package manager manifests (winget, Scoop,
Chocolatey): `packaging/`.
Background research and measurements: `docs/research.md`; the performance work: `docs/plans/` and
`docs/perf/`.

## Code signing policy
Release files are built only by GitHub Actions from the tagged source (`.github/workflows/build.yml`)
and carry a GitHub build provenance attestation. They are not code-signed yet; free code signing for
this open source project has been requested from SignPath Foundation.

Team roles:
- Committers and reviewers: [e313373](https://github.com/e313373)
- Approvers (every release): [e313373](https://github.com/e313373)

Changes from people outside the team are reviewed before they are merged.

## Privacy
This program will not transfer any information to other networked systems unless specifically
requested by the user or the person installing or operating it. It keeps its MFT snapshots only on the
local disk (`%LOCALAPPDATA%\FastScanner`, see "Snapshots and the change journal" above), and the only system change it makes is
the optional Explorer context menu entry written by `install.cmd` and removed by `uninstall.cmd`.

## License
MIT, see `LICENSE`.
