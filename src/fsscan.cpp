// fsscan: console front-end of the FastScanner engine for scripts and models.
//   fsscan top  <path> [--depth N] [--min SIZE] [--limit N] [--files]
//   fsscan find <path> <mask>... [--min-size SIZE] [--newer AGE] [--older AGE] [--dirs]
//               [--sort size|path|none] [--limit N]
//   fsscan list <path> [--min-size SIZE]
// stdout carries the result only (UTF-8 without BOM; JSON is pure ASCII);
// notes and a one-line summary go to stderr. Exit codes: 0 ok, 1 usage, 2 scan error.
// `fsscan --help` is the full reference.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "scanner.h"

namespace {

constexpr int kExitOk = 0, kExitUsage = 1, kExitScan = 2;

const wchar_t kHelp[] =
    L"fsscan - fast disk usage scanner (FastScanner engine), console front-end for scripts and models.\n"
    L"\n"
    L"USAGE\n"
    L"  fsscan top  <path> [--depth N] [--min SIZE] [--limit N] [--files]\n"
    L"  fsscan find <path> <mask> [<mask>...] [--min-size SIZE] [--newer AGE] [--older AGE]\n"
    L"              [--dirs] [--sort size|path|none] [--limit N]\n"
    L"  fsscan list <path> [--min-size SIZE]\n"
    L"  fsscan --help\n"
    L"\n"
    L"COMMANDS\n"
    L"  top   Folders under <path> by size, largest first, as a tree down to --depth levels\n"
    L"        (default 1). The first row is <path> itself (depth 0) with the total.\n"
    L"          --min SIZE     leave out entries smaller than SIZE (default 0)\n"
    L"          --limit N      at most N largest entries per folder (default: all)\n"
    L"          --files        show files next to folders (e.g. pagefile.sys at C:\\)\n"
    L"  find  Files whose NAME matches any mask: * and ?, case-insensitive; a mask without\n"
    L"        wildcards is an exact name; the path is not matched. Largest first.\n"
    L"          --dirs         match folders instead of files (folder size = whole subtree)\n"
    L"          --min-size SIZE  only entries of at least SIZE\n"
    L"          --newer AGE    modified within AGE; --older AGE: modified longer ago than AGE.\n"
    L"                         AGE: 30m, 12h, 7d, 2w, or a local date 2026-12-01 [T08:00].\n"
    L"                         Costs one file system query per candidate left after the\n"
    L"                         name and size filters; adds the field \"modified\".\n"
    L"          --sort size|path|none   default size; none = tree order\n"
    L"          --limit N      first N results (default: all)\n"
    L"  list  Every file under <path> with its size, in tree order (largest folders first).\n"
    L"          --min-size SIZE  only files of at least SIZE\n"
    L"\n"
    L"COMMON OPTIONS\n"
    L"  --format table|tsv|csv|json  default table (human sizes, for people). tsv/csv/json give\n"
    L"                 sizes in bytes. JSON is one object and pure ASCII (non-ASCII escaped as\n"
    L"                 \\uXXXX), so it survives any console code page: prefer it in scripts.\n"
    L"  --no-header    tsv/csv/table without the header line\n"
    L"  --no-mft       never read the MFT, walk folders (slower, see HOW IT SCANS)\n"
    L"  --full         read the whole MFT, ignoring the saved snapshot\n"
    L"  --threads N    worker threads (default: CPU count, 4..12)\n"
    L"  -q, --quiet    no notes or summary on stderr (errors are still printed)\n"
    L"  --min and --min-size are the same option. SIZE: 1024, 500KB, 1.5MB, 2GB, 1TB\n"
    L"  (1024-based; K/KB/KiB, M/MB/MiB, G/GB/GiB, T/TB/TiB; any case). --opt=value works too.\n"
    L"\n"
    L"SIZES\n"
    L"  Every size is the ALLOCATED size on disk (what the disk loses), not the file length.\n"
    L"  A folder's size and file count cover its whole subtree. A hard-linked file counts in\n"
    L"  every folder it appears in. Junctions and symlinks are not followed.\n"
    L"\n"
    L"HOW IT SCANS\n"
    L"  As administrator on a local NTFS drive fsscan reads the master file table (MFT) of the\n"
    L"  whole drive: a few seconds; a snapshot of the previous run plus the USN journal make a\n"
    L"  repeat about 1 s. A subfolder is cut out of the scan of its drive. Without admin rights,\n"
    L"  on non-NTFS or network drives, or with --no-mft it walks the folders instead: slower,\n"
    L"  folders it may not read are skipped, hard-linked files may show 0 bytes. stderr and\n"
    L"  the JSON fields \"mode\" and \"notes\" say which way was used.\n"
    L"\n"
    L"OUTPUT\n"
    L"  stdout: the result only, UTF-8 without BOM. stderr: notes and one summary line (mode,\n"
    L"  seconds, nodes). Columns (tsv/csv header, JSON item keys):\n"
    L"    top:   size, files, depth, type (dir|file), path\n"
    L"    find:  size, files, type, path [, modified - UTC ISO 8601, with --newer/--older]\n"
    L"    list:  size, path\n"
    L"  JSON: {\"command\", \"path\", \"mode\" (MFT | MFT-incremental | dir-walk), \"scan_seconds\",\n"
    L"         \"scanned_nodes\", \"total_size\", \"total_files\", \"unreadable_dirs\", \"notes\": [...],\n"
    L"         \"items\": [{...}, ...], \"count\"}; find adds \"matches\" (before --limit).\n"
    L"\n"
    L"EXIT CODES\n"
    L"  0 ok (also when find matches nothing), 1 usage error, 2 path or scan error.\n"
    L"\n"
    L"SHELL NOTES\n"
    L"  Write a drive root as C:\\ or C: - not \"C:\\\" in quotes: \\\" becomes a quote and swallows\n"
    L"  the rest of the line. Quote masks (\"*.iso\") so no shell expands them. PowerShell\n"
    L"  decodes captured text with the console code page: use --format json, or set\n"
    L"  [Console]::OutputEncoding = [Text.Encoding]::UTF8 before reading tsv/csv/table.\n"
    L"\n"
    L"EXAMPLES\n"
    L"  fsscan top C:\\ --depth 2 --min 1GB\n"
    L"  fsscan top C:\\Users --depth 3 --min 500MB --limit 10 --format json\n"
    L"  fsscan find C:\\ \"*.iso\" \"*.vhdx\" --min-size 1GB\n"
    L"  fsscan find D:\\ node_modules --dirs --limit 20\n"
    L"  fsscan find C:\\Users \"*.log\" --newer 7d --format tsv\n"
    L"  fsscan list D:\\Projects --min-size 100MB --format csv > big.csv\n";

// ---------------------------------------------------------------------------
// Output: a console gets UTF-16 through WriteConsoleW, anything else (pipe,
// file) gets UTF-8 bytes through WriteFile. No CRT stdio, no BOM.
// ---------------------------------------------------------------------------

class Out {
public:
    explicit Out(DWORD which) : h_(GetStdHandle(which)) {
        DWORD mode;
        if (!h_ || h_ == INVALID_HANDLE_VALUE) broken_ = true;
        else console_ = GetConsoleMode(h_, &mode) != 0;
    }
    ~Out() { flush(); }
    void put(std::wstring_view s) {
        if (broken_) return;
        if (console_) {
            wbuf_.append(s);
            if (wbuf_.size() >= (1u << 15)) flush();
        } else {
            AppendUtf8(bbuf_, s);
            if (bbuf_.size() >= (1u << 20)) flush();
        }
    }
    void flush() {
        if (broken_) {
            wbuf_.clear();
            bbuf_.clear();
            return;
        }
        if (console_) {
            const wchar_t* p = wbuf_.data();
            size_t left = wbuf_.size();
            while (left) {
                DWORD done = 0;
                if (!WriteConsoleW(h_, p, (DWORD)std::min<size_t>(left, 8192), &done, nullptr) || !done) {
                    broken_ = true;
                    break;
                }
                p += done;
                left -= done;
            }
            wbuf_.clear();
        } else {
            const char* p = bbuf_.data();
            size_t left = bbuf_.size();
            while (left) {
                DWORD done = 0;
                if (!WriteFile(h_, p, (DWORD)std::min<size_t>(left, 1u << 20), &done, nullptr) || !done) {
                    broken_ = true;  // reader went away (closed pipe): stop writing
                    break;
                }
                p += done;
                left -= done;
            }
            bbuf_.clear();
        }
    }
    bool broken() const { return broken_; }

private:
    static void AppendUtf8(std::string& o, std::wstring_view s) {
        for (size_t i = 0; i < s.size(); ++i) {
            uint32_t c = s[i];
            if (c < 0x80) {
                o.push_back((char)c);
                continue;
            }
            if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
                c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
                ++i;
            } else if (c >= 0xD800 && c <= 0xDFFF) {
                c = 0xFFFD;  // lone surrogate: NTFS allows it in names, UTF-8 does not
            }
            if (c < 0x800) {
                o.push_back((char)(0xC0 | (c >> 6)));
            } else if (c < 0x10000) {
                o.push_back((char)(0xE0 | (c >> 12)));
                o.push_back((char)(0x80 | ((c >> 6) & 0x3F)));
            } else {
                o.push_back((char)(0xF0 | (c >> 18)));
                o.push_back((char)(0x80 | ((c >> 12) & 0x3F)));
                o.push_back((char)(0x80 | ((c >> 6) & 0x3F)));
            }
            o.push_back((char)(0x80 | (c & 0x3F)));
        }
    }

    HANDLE h_;
    bool console_ = false;
    bool broken_ = false;
    std::wstring wbuf_;
    std::string bbuf_;
};

Out& StdOut() {
    static Out o(STD_OUTPUT_HANDLE);
    return o;
}
Out& StdErr() {
    static Out o(STD_ERROR_HANDLE);
    return o;
}

void ErrLine(const std::wstring& s) {
    StdErr().put(L"fsscan: " + s + L"\n");
    StdErr().flush();
}

int UsageError(const std::wstring& s) {
    ErrLine(s);
    ErrLine(L"run 'fsscan --help' for the syntax");
    return kExitUsage;
}

std::wstring SysMessage(DWORD code) {
    wchar_t* buf = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             nullptr, code, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), (LPWSTR)&buf, 0, nullptr);
    if (!n) n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                               nullptr, code, 0, (LPWSTR)&buf, 0, nullptr);
    std::wstring r = n ? std::wstring(buf, n) : L"error " + std::to_wstring(code);
    if (buf) LocalFree(buf);
    while (!r.empty() && (r.back() == L'\n' || r.back() == L'\r' || r.back() == L' ' || r.back() == L'.')) r.pop_back();
    return r;
}

// ---------------------------------------------------------------------------
// Small helpers: case folding, wildcard match, number / size / age parsing
// ---------------------------------------------------------------------------

wchar_t g_up[65536];  // simple (1:1) uppercase mapping of every UTF-16 unit

void InitUpcase() {
    std::vector<wchar_t> src(65536), dst(65536);
    auto skip = [](uint32_t i) { return i == 0 || (i >= 0xD800 && i <= 0xDFFF); };
    for (uint32_t i = 0; i < 65536; ++i) {
        g_up[i] = (wchar_t)i;
        src[i] = skip(i) ? L' ' : (wchar_t)i;
    }
    int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, src.data(), 65536, dst.data(), 65536, nullptr,
                          nullptr, 0);
    if (n == 65536) {
        for (uint32_t i = 0x80; i < 65536; ++i)
            if (!skip(i)) g_up[i] = dst[i];
    } else {  // one by one if the bulk call did not map 1:1
        for (uint32_t i = 0x80; i < 65536; ++i) {
            wchar_t c = (wchar_t)i, u = 0;
            if (!skip(i) && LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, &c, 1, &u, 1, nullptr, nullptr, 0) == 1)
                g_up[i] = u;
        }
    }
    for (wchar_t c = L'a'; c <= L'z'; ++c) g_up[c] = (wchar_t)(c - 32);
}

// `p` is already folded with g_up; `s` is folded on the fly.
bool WildMatch(const std::wstring& p, const wchar_t* s, size_t sl) {
    const size_t pl = p.size(), npos = (size_t)-1;
    size_t pi = 0, si = 0, star = npos, mark = 0;
    while (si < sl) {
        if (pi < pl && (p[pi] == L'?' || p[pi] == g_up[(uint16_t)s[si]])) {
            ++pi;
            ++si;
        } else if (pi < pl && p[pi] == L'*') {
            star = pi++;
            mark = si;
        } else if (star != npos) {
            pi = star + 1;
            si = ++mark;
        } else {
            return false;
        }
    }
    while (pi < pl && p[pi] == L'*') ++pi;
    return pi == pl;
}

std::wstring Lower(std::wstring s) {
    for (auto& c : s)
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
    return s;
}

bool ParseCount(const std::wstring& s, uint64_t& out) {
    if (s.empty() || s.size() > 12) return false;
    uint64_t v = 0;
    for (wchar_t c : s) {
        if (c < L'0' || c > L'9') return false;
        v = v * 10 + (c - L'0');
    }
    out = v;
    return true;
}

bool ParseSize(const std::wstring& s, uint64_t& out) {
    size_t i = 0;
    while (i < s.size() && ((s[i] >= L'0' && s[i] <= L'9') || s[i] == L'.')) ++i;
    if (i == 0) return false;
    std::wstring num = s.substr(0, i), unit = Lower(s.substr(i));
    if (std::count(num.begin(), num.end(), L'.') > 1 || num == L".") return false;
    double v = _wtof(num.c_str());
    double mult;
    if (unit.empty() || unit == L"b") mult = 1;
    else if (unit == L"k" || unit == L"kb" || unit == L"kib") mult = 1024.0;
    else if (unit == L"m" || unit == L"mb" || unit == L"mib") mult = 1024.0 * 1024;
    else if (unit == L"g" || unit == L"gb" || unit == L"gib") mult = 1024.0 * 1024 * 1024;
    else if (unit == L"t" || unit == L"tb" || unit == L"tib") mult = 1024.0 * 1024 * 1024 * 1024;
    else return false;
    double b = v * mult;
    if (b > 1.8e19) return false;
    out = (uint64_t)(b + 0.5);
    return true;
}

uint64_t NowFt() {
    FILETIME f;
    GetSystemTimeAsFileTime(&f);
    return ((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime;
}

// AGE -> FILETIME threshold (UTC, 100 ns units): "7d" = now minus 7 days;
// "2026-12-01" or "2026-12-01T08:00" = that local time.
bool ParseAge(const std::wstring& s, uint64_t& out) {
    auto digits = [&](size_t at, size_t n, int& v) {
        if (at + n > s.size()) return false;
        v = 0;
        for (size_t k = at; k < at + n; ++k) {
            if (s[k] < L'0' || s[k] > L'9') return false;
            v = v * 10 + (s[k] - L'0');
        }
        return true;
    };
    int y, mo, d, h = 0, mi = 0;
    if (s.size() >= 10 && s[4] == L'-' && s[7] == L'-' && digits(0, 4, y) && digits(5, 2, mo) && digits(8, 2, d)) {
        if (s.size() != 10) {
            if (s.size() != 16 || (s[10] != L'T' && s[10] != L' ') || s[13] != L':' || !digits(11, 2, h) ||
                !digits(14, 2, mi))
                return false;
        }
        SYSTEMTIME lt{}, ut{};
        lt.wYear = (WORD)y;
        lt.wMonth = (WORD)mo;
        lt.wDay = (WORD)d;
        lt.wHour = (WORD)h;
        lt.wMinute = (WORD)mi;
        FILETIME f;
        if (!TzSpecificLocalTimeToSystemTime(nullptr, &lt, &ut) || !SystemTimeToFileTime(&ut, &f)) return false;
        out = ((uint64_t)f.dwHighDateTime << 32) | f.dwLowDateTime;
        return true;
    }
    size_t i = 0;
    while (i < s.size() && ((s[i] >= L'0' && s[i] <= L'9') || s[i] == L'.')) ++i;
    if (i == 0 || i + 1 != s.size()) return false;
    double v = _wtof(s.substr(0, i).c_str());
    double sec;
    switch (s[i]) {
        case L's': case L'S': sec = 1; break;
        case L'm': case L'M': sec = 60; break;
        case L'h': case L'H': sec = 3600; break;
        case L'd': case L'D': sec = 86400; break;
        case L'w': case L'W': sec = 7 * 86400.0; break;
        default: return false;
    }
    uint64_t now = NowFt(), back = (uint64_t)(v * sec * 1e7);
    out = back < now ? now - back : 0;
    return true;
}

std::wstring Human(uint64_t b) {
    static const wchar_t* kUnits[] = {L"B", L"KB", L"MB", L"GB", L"TB", L"PB"};
    wchar_t buf[32];
    if (b < 1024) {
        swprintf(buf, 32, L"%llu B", b);
        return buf;
    }
    double v = (double)b;
    int u = 0;
    while (v >= 1024 && u < 5) {
        v /= 1024;
        ++u;
    }
    swprintf(buf, 32, L"%.1f %ls", v, kUnits[u]);
    return buf;
}

std::wstring Grouped(uint64_t v) {
    std::wstring d = std::to_wstring(v), r;
    for (size_t i = 0; i < d.size(); ++i) {
        if (i && (d.size() - i) % 3 == 0) r.push_back(L',');
        r.push_back(d[i]);
    }
    return r;
}

std::wstring PadLeft(const std::wstring& s, size_t w) { return s.size() >= w ? s : std::wstring(w - s.size(), L' ') + s; }

std::wstring FtToText(uint64_t ft, bool isoUtc) {
    FILETIME f{(DWORD)ft, (DWORD)(ft >> 32)};
    SYSTEMTIME u{}, l{};
    wchar_t buf[40];
    if (!FileTimeToSystemTime(&f, &u)) return L"";
    if (isoUtc) {
        swprintf(buf, 40, L"%04u-%02u-%02uT%02u:%02u:%02uZ", u.wYear, u.wMonth, u.wDay, u.wHour, u.wMinute, u.wSecond);
    } else {
        if (!SystemTimeToTzSpecificLocalTime(nullptr, &u, &l)) l = u;
        swprintf(buf, 40, L"%04u-%02u-%02u %02u:%02u", l.wYear, l.wMonth, l.wDay, l.wHour, l.wMinute);
    }
    return buf;
}

std::wstring LongPath(const std::wstring& p) {
    if (p.rfind(L"\\\\?\\", 0) == 0) return p;
    if (p.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

// Whether the volume of drive `letter` can be opened for raw reading, the
// way the MFT reader opens it. TokenElevation is not enough: a restricted
// token (runas /trustlevel) still reports elevated but cannot open it.
bool CanOpenVolume(wchar_t letter, DWORD& err) {
    wchar_t path[] = L"\\\\.\\X:";
    path[4] = letter;
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        return false;
    }
    CloseHandle(h);
    return true;
}

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

enum class Fmt { Table, Tsv, Csv, Json };
enum class Sort { Size, Path, None };

struct Options {
    std::wstring cmd;
    std::vector<std::wstring> pos;  // path, then masks
    uint64_t depth = 1, limit = 0, minSize = 0, threads = 0;
    bool files = false, dirs = false;
    bool newer = false, older = false;
    uint64_t newerFt = 0, olderFt = 0;
    Sort sort = Sort::Size;
    Fmt fmt = Fmt::Table;
    bool header = true, noMft = false, full = false, quiet = false;
};

// Returns -1 to go on, otherwise the exit code (help printed or usage error).
int ParseArgs(int argc, wchar_t** argv, Options& o) {
    auto isHelp = [](const std::wstring& a) {
        return a == L"--help" || a == L"-h" || a == L"/?" || a == L"-?" || a == L"help";
    };
    if (argc < 2) {
        StdErr().put(L"usage: fsscan top|find|list <path> [options]   (fsscan --help: full reference)\n");
        return kExitUsage;
    }
    bool optsDone = false;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (!optsDone && (isHelp(a) && (a != L"help" || o.cmd.empty()))) {
            StdOut().put(kHelp);
            return kExitOk;
        }
        if (!optsDone && a == L"--") {
            optsDone = true;
            continue;
        }
        if (optsDone || a.size() < 2 || a[0] != L'-') {
            if (o.cmd.empty()) o.cmd = a;
            else o.pos.push_back(a);
            continue;
        }
        std::wstring name = a, val;
        bool hasVal = false;
        if (size_t eq = a.find(L'='); eq != std::wstring::npos && a.rfind(L"--", 0) == 0) {
            name = a.substr(0, eq);
            val = a.substr(eq + 1);
            hasVal = true;
        }
        static const wchar_t* kValued[] = {L"--depth", L"--min", L"--min-size", L"--limit", L"--newer",
                                           L"--older", L"--sort",  L"--format",   L"--threads"};
        bool valued = std::any_of(std::begin(kValued), std::end(kValued), [&](const wchar_t* v) { return name == v; });
        if (valued && !hasVal) {
            if (i + 1 >= argc) return UsageError(name + L" needs a value");
            val = argv[++i];
        } else if (!valued && hasVal) {
            return UsageError(name + L" takes no value");
        }
        if (name == L"--depth") {
            if (!ParseCount(val, o.depth)) return UsageError(L"--depth: not a number: " + val);
        } else if (name == L"--limit") {
            if (!ParseCount(val, o.limit)) return UsageError(L"--limit: not a number: " + val);
        } else if (name == L"--threads") {
            if (!ParseCount(val, o.threads) || o.threads > 256) return UsageError(L"--threads: not a number 0..256: " + val);
        } else if (name == L"--min" || name == L"--min-size") {
            if (!ParseSize(val, o.minSize)) return UsageError(name + L": not a size (examples: 1GB, 500MB, 1024): " + val);
        } else if (name == L"--newer" || name == L"--older") {
            uint64_t ft;
            if (!ParseAge(val, ft)) return UsageError(name + L": not an age (examples: 30m, 12h, 7d, 2w, 2026-12-01): " + val);
            if (name == L"--newer") o.newer = true, o.newerFt = ft;
            else o.older = true, o.olderFt = ft;
        } else if (name == L"--sort") {
            std::wstring v = Lower(val);
            if (v == L"size") o.sort = Sort::Size;
            else if (v == L"path") o.sort = Sort::Path;
            else if (v == L"none") o.sort = Sort::None;
            else return UsageError(L"--sort: size, path or none, not " + val);
        } else if (name == L"--format") {
            std::wstring v = Lower(val);
            if (v == L"table") o.fmt = Fmt::Table;
            else if (v == L"tsv") o.fmt = Fmt::Tsv;
            else if (v == L"csv") o.fmt = Fmt::Csv;
            else if (v == L"json") o.fmt = Fmt::Json;
            else return UsageError(L"--format: table, tsv, csv or json, not " + val);
        } else if (name == L"--files") {
            o.files = true;
        } else if (name == L"--dirs") {
            o.dirs = true;
        } else if (name == L"--no-header") {
            o.header = false;
        } else if (name == L"--no-mft") {
            o.noMft = true;
        } else if (name == L"--full") {
            o.full = true;
        } else if (name == L"-q" || name == L"--quiet") {
            o.quiet = true;
        } else {
            return UsageError(L"unknown option " + name);
        }
        // Options that only one command understands.
        static const struct { const wchar_t* opt; const wchar_t* cmds; } kOnly[] = {
            {L"--depth", L"top"}, {L"--files", L"top"},   {L"--newer", L"find"},
            {L"--older", L"find"}, {L"--dirs", L"find"},  {L"--sort", L"find"},
            {L"--limit", L"top find"},
        };
        for (auto& r : kOnly) {
            if (name == r.opt && !o.cmd.empty() && std::wstring(r.cmds).find(o.cmd) == std::wstring::npos)
                return UsageError(name + L" is not an option of '" + o.cmd + L"' (only: " + r.cmds + L")");
        }
    }
    if (o.cmd.empty()) return UsageError(L"no command: top, find or list");
    if (o.cmd != L"top" && o.cmd != L"find" && o.cmd != L"list") return UsageError(L"unknown command '" + o.cmd + L"'");
    // Re-check command-only options given before the command word.
    if (o.cmd != L"top" && (o.depth != 1 || o.files)) return UsageError(L"--depth and --files belong to 'top'");
    if (o.cmd != L"find" && (o.newer || o.older || o.dirs || o.sort != Sort::Size))
        return UsageError(L"--newer, --older, --dirs and --sort belong to 'find'");
    if (o.cmd == L"list" && o.limit) return UsageError(L"--limit belongs to 'top' and 'find'");
    if (o.pos.empty()) return UsageError(L"'" + o.cmd + L"' needs a path");
    if (o.cmd == L"find" && o.pos.size() < 2) return UsageError(L"'find' needs a path and at least one mask, e.g. \"*.iso\"");
    if (o.cmd != L"find" && o.pos.size() > 1) return UsageError(L"'" + o.cmd + L"' takes one path, got also: " + o.pos[1]);
    return -1;
}

// Normalizes the path argument the way the GUI does: "C:" -> "C:\", full
// long path, no trailing backslash except on a drive root.
bool NormalizePath(std::wstring arg, std::wstring& out, std::wstring& err) {
    if (arg.find(L'"') != std::wstring::npos) {
        err = L"the path contains a quote: " + arg +
              L"\n  a quoted \"C:\\\" reaches the program as C:\" (the shell reads \\\" as a quote). "
              L"Write C:\\ or C: without quotes, or \"C:\\\\\".";
        return false;
    }
    std::replace(arg.begin(), arg.end(), L'/', L'\\');
    if (arg.size() == 2 && arg[1] == L':') arg += L'\\';
    std::vector<wchar_t> buf(32768);
    DWORD n = GetFullPathNameW(arg.c_str(), (DWORD)buf.size(), buf.data(), nullptr);
    if (!n || n >= buf.size()) {
        err = L"bad path: " + arg;
        return false;
    }
    std::wstring p(buf.data(), n);
    n = GetLongPathNameW(p.c_str(), buf.data(), (DWORD)buf.size());
    if (n && n < buf.size()) p.assign(buf.data(), n);
    while (p.size() > 3 && p.back() == L'\\') p.pop_back();
    if (p.size() >= 2 && p[1] == L':' && p[0] >= L'a' && p[0] <= L'z') p[0] = (wchar_t)(p[0] - 32);
    out = p;
    return true;
}

// ---------------------------------------------------------------------------
// Scan
// ---------------------------------------------------------------------------

std::atomic<ScanProgress*> g_scanning{nullptr};

BOOL WINAPI CtrlHandler(DWORD type) {
    if (type == CTRL_C_EVENT || type == CTRL_BREAK_EVENT) {
        if (ScanProgress* p = g_scanning.load()) {
            p->cancel = true;
            return TRUE;
        }
    }
    return FALSE;
}

struct Scan {
    std::unique_ptr<Tree> tree;
    uint32_t root = 0;  // node of the requested path
    std::unique_ptr<ScanProgress> prog;
    std::thread worker;  // may still write the MFT snapshot after the result is out
    std::wstring mode;
    double seconds = 0;
    std::vector<std::wstring> notes;
    bool quiet = false;

    ~Scan() { join(); }
    void join() {
        if (worker.joinable()) worker.join();
    }
    void note(const std::wstring& s) {
        notes.push_back(s);
        if (!quiet) ErrLine(L"note: " + s);
    }
    // Runs ScanInto on a worker thread and returns once the result is
    // complete; the snapshot write after it overlaps with the output.
    void start(const std::wstring& rootPath, const ScanOptions& opt, int threads) {
        join();
        tree = NewTree(rootPath);
        prog = std::make_unique<ScanProgress>();
        ScanProgress* p = prog.get();
        Tree* t = tree.get();
        g_scanning = p;
        worker = std::thread([t, p, threads, opt] { ScanInto(*t, 0, *p, threads, opt); });
        while (!p->done) Sleep(2);
        g_scanning = nullptr;
    }
};

// Finds the folder `path` ("C:\a\b") in a tree of its drive root.
bool ResolveInDrive(const Tree& t, const std::wstring& path, uint32_t& out) {
    uint32_t cur = 0;
    size_t i = 3;
    while (i < path.size()) {
        size_t j = path.find(L'\\', i);
        if (j == std::wstring::npos) j = path.size();
        if (j > i) {
            const Node& d = t.at(cur);
            bool found = false;
            for (uint32_t k = 0; k < d.childCount && !found; ++k) {
                uint32_t ci = d.firstChild + k;
                const Node& c = t.at(ci);
                if (!c.isDir() || (c.flags & NF_DELETED)) continue;
                if (CompareStringOrdinal(c.name, c.nameLen, path.data() + i, (int)(j - i), TRUE) == CSTR_EQUAL) {
                    cur = ci;
                    found = true;
                }
            }
            if (!found || (t.at(cur).flags & NF_REPARSE)) return false;  // junctions have no children here
        }
        i = j + 1;
    }
    out = cur;
    return true;
}

bool DoScan(const Options& o, const std::wstring& path, Scan& s) {
    s.quiet = o.quiet;
    EnableBackupPrivilege();
    const int threads = o.threads > 0 ? (int)o.threads : DefaultThreadCount();
    const bool letter = path.size() >= 3 && path[0] >= L'A' && path[0] <= L'Z' && path[1] == L':' && path[2] == L'\\';
    const bool isRoot = letter && path.size() == 3;
    const std::wstring drive = letter ? path.substr(0, 3) : L"";
    const std::wstring dl = letter ? path.substr(0, 2) : L"";
    bool tryMft = false;
    if (letter && !o.noMft) {
        wchar_t fs[MAX_PATH + 1] = {};
        bool ntfs = GetVolumeInformationW(drive.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fs, MAX_PATH) &&
                    wcscmp(fs, L"NTFS") == 0;
        DWORD volErr = 0;
        if (GetDriveTypeW(drive.c_str()) == DRIVE_REMOTE)
            s.note(dl + L" is a network drive: no MFT access, walking folders");
        else if (!ntfs)
            s.note(dl + L" is " + (fs[0] ? std::wstring(fs) : L"not NTFS") + L": no MFT, walking folders");
        else if (!CanOpenVolume(path[0], volErr))
            s.note(volErr == ERROR_ACCESS_DENIED
                       ? L"not running as administrator (elevated): the MFT reader needs admin rights, walking folders "
                         L"instead (slower; folders it may not read are skipped, hard-linked files may show 0 bytes)"
                       : L"cannot open volume " + dl + L" (" + SysMessage(volErr) + L"): walking folders instead");
        else
            tryMft = true;
    } else if (!letter && !o.noMft) {
        s.note(L"not a drive-letter path: walking folders");
    }
    ScanOptions opt;
    opt.useSnapshot = !o.full;
    const auto t0 = std::chrono::steady_clock::now();
    bool walk = !tryMft;
    if (tryMft) {
        opt.allowMft = true;
        opt.allowWalk = isRoot;  // a drive root may fall back inside the engine
        s.start(drive, opt, threads);
        if (s.prog->cancel) {
            ErrLine(L"cancelled");
            return false;
        }
        if (s.prog->usedMft) {
            if (!isRoot && !ResolveInDrive(*s.tree, path, s.root)) {
                s.note(path + L" is not a plain folder in the MFT of " + dl +
                       L" (junction or mount point?): walking it instead");
                walk = true;
            }
        } else {
            s.note(L"MFT read failed on " + dl + L" although the volume opens (MFT_DEBUG=1 prints the reason): " +
                   (isRoot ? L"the engine fell back to walking folders" : L"walking folders instead"));
            walk = !isRoot;
        }
    }
    if (walk) {
        opt.allowMft = false;
        opt.allowWalk = true;
        s.root = 0;
        s.start(path, opt, threads);
    }
    s.seconds = std::chrono::duration<double>(s.prog->doneAt - t0).count();
    static const wchar_t* kModes[] = {L"dir-walk", L"MFT", L"MFT-incremental"};
    int m = s.prog->mode.load();
    s.mode = kModes[m >= 0 && m <= 2 ? m : 0];
    if (s.prog->cancel) {
        ErrLine(L"cancelled");
        return false;
    }
    if (s.tree->at(s.root).flags & NF_ERROR) {
        ErrLine(L"cannot read " + path);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Rows in tsv / csv / json (table is written by each command)
// ---------------------------------------------------------------------------

void JsonStr(std::wstring& o, std::wstring_view s) {
    o.push_back(L'"');
    for (wchar_t c : s) {
        switch (c) {
            case L'"': o += L"\\\""; break;
            case L'\\': o += L"\\\\"; break;
            case L'\n': o += L"\\n"; break;
            case L'\r': o += L"\\r"; break;
            case L'\t': o += L"\\t"; break;
            default:
                if (c < 0x20 || c > 0x7E) {
                    wchar_t b[8];
                    swprintf(b, 8, L"\\u%04x", (unsigned)c);
                    o += b;
                } else {
                    o.push_back(c);
                }
        }
    }
    o.push_back(L'"');
}

class Rows {
public:
    Rows(Out& out, Fmt fmt, bool header, std::vector<const wchar_t*> cols)
        : out_(out), fmt_(fmt), header_(header), cols_(std::move(cols)) {}

    // JSON: opens the object with the scan metadata; tsv/csv: header line.
    void begin(const wchar_t* cmd, const Scan& s) {
        if (fmt_ == Fmt::Json) {
            const Node& r = s.tree->at(s.root);
            std::wstring l = L"{\"command\":";
            JsonStr(l, cmd);
            l += L",\"path\":";
            JsonStr(l, s.tree->pathOf(s.root));
            l += L",\"mode\":";
            JsonStr(l, s.mode);
            wchar_t sec[32];
            swprintf(sec, 32, L"%.3f", s.seconds);
            l += L",\"scan_seconds\":" + std::wstring(sec);
            l += L",\"scanned_nodes\":" + std::to_wstring(s.tree->count());
            l += L",\"total_size\":" + std::to_wstring(r.size);
            l += L",\"total_files\":" + std::to_wstring(r.files);
            l += L",\"unreadable_dirs\":" + std::to_wstring(s.prog->errors.load());
            l += L",\"notes\":[";
            for (size_t i = 0; i < s.notes.size(); ++i) {
                if (i) l += L",";
                JsonStr(l, s.notes[i]);
            }
            l += L"],\"items\":[";
            out_.put(l);
        } else if (header_) {
            std::wstring l;
            for (size_t i = 0; i < cols_.size(); ++i) {
                if (i) l += fmt_ == Fmt::Csv ? L"," : L"\t";
                l += cols_[i];
            }
            out_.put(l + L"\n");
        }
    }
    void num(uint64_t v) {
        sep();
        line_ += std::to_wstring(v);
    }
    void str(std::wstring_view v) {
        sep();
        if (fmt_ == Fmt::Json) {
            JsonStr(line_, v);
        } else if (fmt_ == Fmt::Csv) {
            if (v.find_first_of(L",\"\r\n") == std::wstring_view::npos && (v.empty() || (v.front() != L' ' && v.back() != L' '))) {
                line_ += v;
            } else {
                line_.push_back(L'"');
                for (wchar_t c : v) {
                    if (c == L'"') line_.push_back(L'"');
                    line_.push_back(c);
                }
                line_.push_back(L'"');
            }
        } else {  // tsv: a tab or newline inside a name would break the row
            for (wchar_t c : v) line_.push_back(c == L'\t' || c == L'\n' || c == L'\r' ? L' ' : c);
        }
    }
    void null() {
        sep();
        if (fmt_ == Fmt::Json) line_ += L"null";
    }
    void endRow() {
        if (fmt_ == Fmt::Json) {
            line_.push_back(L'}');
            out_.put((rows_ ? L",\n" : L"\n") + line_);
        } else {
            line_.push_back(L'\n');
            out_.put(line_);
        }
        line_.clear();
        col_ = 0;
        ++rows_;
    }
    // JSON: closes the items and the object, `extra` is ",\"key\":value...".
    void end(const std::wstring& extra = L"") {
        if (fmt_ == Fmt::Json) out_.put(L"\n],\"count\":" + std::to_wstring(rows_) + extra + L"}\n");
    }

private:
    void sep() {
        if (fmt_ == Fmt::Json) {
            line_ += col_ ? L",\"" : L"{\"";
            line_ += cols_[col_];
            line_ += L"\":";
        } else if (col_) {
            line_.push_back(fmt_ == Fmt::Csv ? L',' : L'\t');
        }
        ++col_;
    }

    Out& out_;
    Fmt fmt_;
    bool header_;
    std::vector<const wchar_t*> cols_;
    std::wstring line_;
    size_t col_ = 0;
    uint64_t rows_ = 0;
};

// Visits every node below `root` in tree order (each folder's children
// largest first) with its full path; `fn(index, node, path)`.
template <class F>
void ForEachBelow(const Tree& t, uint32_t root, F&& fn) {
    struct Frame {
        uint32_t dir;
        uint32_t k;
        size_t pathLen;
    };
    std::wstring path = t.pathOf(root);
    std::vector<Frame> st{{root, 0, path.size()}};
    while (!st.empty()) {
        Frame& f = st.back();
        const Node& d = t.at(f.dir);
        if (f.k >= d.childCount) {
            st.pop_back();
            continue;
        }
        uint32_t ci = d.firstChild + f.k++;
        const Node& c = t.at(ci);
        if (c.flags & (NF_DELETED | NF_FREE)) continue;
        path.resize(f.pathLen);
        if (path.empty() || path.back() != L'\\') path.push_back(L'\\');
        path.append(c.name, c.nameLen);
        if (!fn(ci, c, path)) return;
        if (c.childCount) st.push_back({ci, 0, path.size()});
    }
}

// ---------------------------------------------------------------------------
// Commands; each returns the number of rows written
// ---------------------------------------------------------------------------

uint64_t CmdTop(const Options& o, const Scan& s) {
    const Tree& t = *s.tree;
    Out& out = StdOut();
    const bool table = o.fmt == Fmt::Table;
    Rows rows(out, o.fmt, o.header, {L"size", L"files", L"depth", L"type", L"path"});
    if (table) {
        if (o.header) out.put(PadLeft(L"SIZE", 10) + L"  " + PadLeft(L"FILES", 12) + L"  PATH\n");
    } else {
        rows.begin(L"top", s);
    }
    uint64_t count = 0;
    auto emit = [&](uint32_t i, uint64_t depth, const std::wstring& path) {
        const Node& n = t.at(i);
        ++count;
        if (table) {
            std::wstring l = PadLeft(Human(n.size), 10) + L"  " + PadLeft(n.isDir() ? Grouped(n.files) : L"", 12) + L"  ";
            l.append((size_t)depth * 2, L' ');
            if (depth == 0) l += path;
            else l.append(n.name, n.nameLen);
            if (depth && n.isDir()) l += L"\\";
            if (n.flags & NF_ERROR) l += L"  [unreadable]";
            if (n.flags & NF_REPARSE) l += L"  [link, not followed]";
            out.put(l + L"\n");
        } else {
            rows.num(n.size);
            rows.num(n.files);
            rows.num(depth);
            rows.str(n.isDir() ? L"dir" : L"file");
            rows.str(path);
            rows.endRow();
        }
    };
    std::wstring path = t.pathOf(s.root);
    emit(s.root, 0, path);
    // Children are sorted largest first, so the first matches are the largest.
    auto rec = [&](auto&& self, uint32_t dir, uint64_t depth) -> void {
        const Node& d = t.at(dir);
        uint64_t shown = 0;
        for (uint32_t k = 0; k < d.childCount && !out.broken(); ++k) {
            uint32_t ci = d.firstChild + k;
            const Node& c = t.at(ci);
            if (c.flags & (NF_DELETED | NF_FREE)) continue;
            if (c.size < o.minSize) continue;
            if (!c.isDir() && !o.files) continue;
            if (o.limit && shown >= o.limit) break;
            ++shown;
            size_t len = path.size();
            if (path.back() != L'\\') path.push_back(L'\\');
            path.append(c.name, c.nameLen);
            emit(ci, depth + 1, path);
            if (c.isDir() && depth + 1 < o.depth) self(self, ci, depth + 1);
            path.resize(len);
        }
    };
    if (o.depth > 0) rec(rec, s.root, 0);
    if (!table) rows.end();
    return count;
}

uint64_t CmdFind(const Options& o, const Scan& s) {
    const Tree& t = *s.tree;
    Out& out = StdOut();
    std::vector<std::wstring> masks;
    for (size_t i = 1; i < o.pos.size(); ++i) {
        std::wstring m = o.pos[i];
        for (auto& c : m) c = g_up[(uint16_t)c];
        masks.push_back(m);
    }
    const bool timed = o.newer || o.older;
    struct Match {
        uint32_t idx;
        uint64_t mtime;
    };
    std::vector<Match> found;
    uint64_t statFailed = 0;
    ForEachBelow(t, s.root, [&](uint32_t i, const Node& n, const std::wstring& path) {
        if (n.isDir() != o.dirs || n.size < o.minSize) return true;
        bool hit = false;
        for (auto& m : masks)
            if (WildMatch(m, n.name, n.nameLen)) {
                hit = true;
                break;
            }
        if (!hit) return true;
        uint64_t mt = 0;
        if (timed) {
            WIN32_FILE_ATTRIBUTE_DATA a;
            if (!GetFileAttributesExW(LongPath(path).c_str(), GetFileExInfoStandard, &a)) {
                ++statFailed;
                return true;
            }
            mt = ((uint64_t)a.ftLastWriteTime.dwHighDateTime << 32) | a.ftLastWriteTime.dwLowDateTime;
            if (o.newer && mt < o.newerFt) return true;
            if (o.older && mt >= o.olderFt) return true;
        }
        found.push_back({i, mt});
        return true;
    });
    if (statFailed && !o.quiet)
        ErrLine(L"note: " + std::to_wstring(statFailed) + L" candidates left out: modification time not readable");
    const uint64_t matches = found.size();
    if (o.sort == Sort::Size) {
        std::stable_sort(found.begin(), found.end(),
                         [&](const Match& a, const Match& b) { return t.at(a.idx).size > t.at(b.idx).size; });
    } else if (o.sort == Sort::Path) {
        std::vector<std::pair<std::wstring, Match>> keyed;
        keyed.reserve(found.size());
        for (auto& m : found) keyed.push_back({t.pathOf(m.idx), m});
        std::stable_sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) {
            return CompareStringOrdinal(a.first.data(), (int)a.first.size(), b.first.data(), (int)b.first.size(), TRUE) ==
                   CSTR_LESS_THAN;
        });
        for (size_t k = 0; k < keyed.size(); ++k) found[k] = keyed[k].second;
    }
    if (o.limit && found.size() > o.limit) found.resize((size_t)o.limit);

    const bool table = o.fmt == Fmt::Table;
    std::vector<const wchar_t*> cols{L"size", L"files", L"type", L"path"};
    if (timed) cols.push_back(L"modified");
    Rows rows(out, o.fmt, o.header, cols);
    if (table) {
        if (o.header) out.put(PadLeft(L"SIZE", 10) + (timed ? L"  MODIFIED (local)" : L"") + L"  PATH\n");
    } else {
        rows.begin(L"find", s);
    }
    for (auto& m : found) {
        if (out.broken()) break;
        const Node& n = t.at(m.idx);
        std::wstring path = t.pathOf(m.idx);
        if (table) {
            std::wstring l = PadLeft(Human(n.size), 10);
            if (timed) l += L"  " + PadLeft(FtToText(m.mtime, false), 16);
            l += L"  " + path + (n.isDir() ? L"\\" : L"") + L"\n";
            out.put(l);
        } else {
            rows.num(n.size);
            rows.num(n.files);
            rows.str(n.isDir() ? L"dir" : L"file");
            rows.str(path);
            if (timed) rows.str(FtToText(m.mtime, true));
            rows.endRow();
        }
    }
    if (!table) rows.end(L",\"matches\":" + std::to_wstring(matches));
    if (!o.quiet && found.size() < matches)
        ErrLine(L"note: showing " + std::to_wstring(found.size()) + L" of " + std::to_wstring(matches) + L" matches (--limit)");
    return found.size();
}

uint64_t CmdList(const Options& o, const Scan& s) {
    const Tree& t = *s.tree;
    Out& out = StdOut();
    const bool table = o.fmt == Fmt::Table;
    Rows rows(out, o.fmt, o.header, {L"size", L"path"});
    if (table) {
        if (o.header) out.put(PadLeft(L"SIZE", 10) + L"  PATH\n");
    } else {
        rows.begin(L"list", s);
    }
    uint64_t count = 0;
    ForEachBelow(t, s.root, [&](uint32_t, const Node& n, const std::wstring& path) {
        if (n.isDir() || n.size < o.minSize) return true;
        ++count;
        if (table) {
            out.put(PadLeft(Human(n.size), 10) + L"  " + path + L"\n");
        } else {
            rows.num(n.size);
            rows.str(path);
            rows.endRow();
        }
        return !out.broken();
    });
    if (!table) rows.end();
    return count;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    Options o;
    if (int rc = ParseArgs(argc, argv, o); rc >= 0) {
        StdOut().flush();
        StdErr().flush();
        return rc;
    }
    std::wstring path, err;
    if (!NormalizePath(o.pos[0], path, err)) return UsageError(err);
    DWORD attr = GetFileAttributesW(LongPath(path).c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        ErrLine(L"cannot open " + path + L": " + SysMessage(GetLastError()));
        return kExitScan;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        ErrLine(path + L" is a file, not a folder");
        return kExitScan;
    }
    InitUpcase();
    SetConsoleCtrlHandler(CtrlHandler, TRUE);

    Scan s;
    if (!DoScan(o, path, s)) return kExitScan;
    uint64_t rows = o.cmd == L"top" ? CmdTop(o, s) : o.cmd == L"find" ? CmdFind(o, s) : CmdList(o, s);
    StdOut().flush();
    if (!o.quiet) {
        const Node& r = s.tree->at(s.root);
        wchar_t sec[32];
        swprintf(sec, 32, L"%.2f", s.seconds);
        ErrLine(s.mode + L", " + s.tree->pathOf(s.root) + L", " + sec + L" s, " + std::to_wstring(s.tree->count()) +
                L" nodes scanned, " + Human(r.size) + L" in " + std::to_wstring(r.files) + L" files, " +
                std::to_wstring(s.prog->errors.load()) + L" unreadable folders, " + std::to_wstring(rows) + L" rows");
    }
    s.join();  // snapshot write, if any
    return kExitOk;
}
