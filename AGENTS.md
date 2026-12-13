# FastScanner - notes for AI agents

FastScanner answers "what takes space on this Windows disk?" and "where are the big / old / matching
files?" in seconds, even on a drive with millions of files. Use its console tool `fsscan.exe` instead
of `Get-ChildItem -Recurse`, `dir /s`, `du` or a hand-written folder walk: on a whole drive it is 10
to 50 times faster (README, section "Performance"), and its JSON output is made for programs.

## When to use it
- The user's disk is full or nearly full, and they ask what to delete or clean up.
- Find the largest folders or files on a drive or under a folder.
- Find files by name mask (`*.iso`, `node_modules`, `*.log`), size and age anywhere on a drive.
- List every file with its size for a report or a comparison.

Windows only (10/11, x64). Local NTFS drives are fastest; FAT32, exFAT and network drives work
through the slower folder walk.

## Get it
- Release zip: https://github.com/e313373/FastScanner/releases (`fsscan.exe` and the GUI
  `FastScanner.exe`; no installer, no dependencies).
- Or build from source: `build.bat` (MSVC Build Tools + Windows SDK).

## As an MCP server
If your client supports MCP, use `fsscan mcp` (stdio) instead of running commands: tools
`disk_usage_top`, `find_files`, `list_files`, the same JSON as below. Claude Desktop: install the
`fastscanner-<version>.mcpb` bundle from the Releases page. Other clients: command `<folder>\fsscan.exe`,
argument `mcp`. Registry name: `io.github.e313373/fastscanner`.

## Use it
Run it elevated (as administrator) when you can: it then reads the NTFS master file table, a whole
drive in a few seconds and a repeat in under a second. Without admin rights it still works, slower,
and says so in the output.

Prefer `--format json`: one ASCII-only object on stdout, safe in any console code page.

```
fsscan top C:\ --depth 2 --min 1GB --format json
fsscan top C:\Users --depth 3 --min 500MB --limit 10 --format json
fsscan find C:\ "*.iso" "*.vhdx" --min-size 1GB --format json
fsscan find D:\ node_modules --dirs --limit 20 --format json
fsscan find C:\Users "*.log" --newer 7d --format json
fsscan list D:\Projects --min-size 100MB --format csv > big.csv
```

In PowerShell: `fsscan top C:\ --format json | ConvertFrom-Json`.

- `top <path>`: folder tree by size, largest first, down to `--depth` (default 1). `--min SIZE`,
  `--limit N` per folder, `--files` to show files too.
- `find <path> <mask>...`: by name (`*` and `?`, case-insensitive; the path is not matched).
  `--dirs`, `--min-size SIZE`, `--newer AGE` / `--older AGE` (`30m`, `12h`, `7d`, `2w`, a date),
  `--sort size|path|none`, `--limit N`.
- `list <path>`: every file with its size.
- SIZE is 1024-based: `500MB`, `1.5GB`, `2TB`.

JSON fields: `command`, `path`, `mode` (`MFT`, `MFT-incremental` or `dir-walk`), `scan_seconds`,
`scanned_nodes`, `total_size`, `total_files`, `unreadable_dirs`, `notes`, `items`, `count`; `find`
adds `matches` (before `--limit`). Item keys: `top` - size, files, depth, type, path; `find` - size,
files, type, path (+ modified); `list` - size, path. Sizes are bytes allocated on disk.

Exit codes: 0 ok (also when `find` matches nothing), 1 usage error, 2 path or scan error.

## Things to know
- Write a drive root as `C:\` or `C:`, never `"C:\"` in quotes (the shell turns `\"` into a quote).
  Quote the masks.
- Sizes are the allocated space on disk, folders include their whole subtree, and a hard-linked file
  counts in every folder it appears in.
- `fsscan` only reads. It never deletes or moves anything; deleting is up to you and the user -
  confirm with the user before you delete what it found.
- As administrator it reads file names past folder permissions (other users' profiles included).
  Report what the user asked for, not the contents of other people's folders.
- Full reference: `fsscan --help` (plain ASCII, written to be read by a model).
