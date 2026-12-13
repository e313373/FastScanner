// Direct NTFS $MFT reader: the fast path for full scans of a drive root.
// Needs a readable volume handle (administrator). Any unexpected layout makes
// ScanMft return false so the caller falls back to directory enumeration.
//
// The per-record results (MftState) are kept and saved as a snapshot under
// %LOCALAPPDATA%\FastScanner. A later full scan of the same volume loads it and
// replays the NTFS change journal (USN journal) instead of reading the whole
// $MFT again: only records named in the journal are re-read. Anything unusual
// (no journal, journal recreated or wrapped, bad snapshot, read error, too many
// changes) silently means a whole $MFT read, which writes a fresh snapshot.
#include <windows.h>
#include <winioctl.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sddl.h>

#include <mutex>
#include <unordered_map>
#include <thread>
#include <vector>

#include "scanner.h"

// One non-DOS $FILE_NAME: `child` (base record) is named `name` inside `parent`.
struct MftName {
    uint32_t child;
    uint32_t parent;
    const wchar_t* name;
    uint16_t len;
};

// Per-record results. During a parallel parse every slot has a single writer:
// the base record writes inUse/isDir, whichever record holds the attribute
// writes size/wof/link (always into the slot of its base record).
struct MftState {
    uint64_t serial = 0;  // NTFS volume serial
    uint64_t mftStartLcn = 0, totalClusters = 0;  // more volume identity (a reformat keeps no serial promise)
    uint32_t recSize = 0;
    uint64_t records = 0;
    uint64_t journalId = 0;  // 0: no USN journal, the state can't be brought up to date
    int64_t usn = 0;         // journal position the state reflects
    // Records whose last journal entry has no USN_REASON_CLOSE: a handle is
    // (probably) still open. NTFS journals an open file's growth only on the
    // first write and on close, so these are re-read on every update.
    std::vector<uint32_t> open;  // sorted
    // (base record, extension record) pairs, sorted. Lets an update re-read an
    // open file without reading a non-resident $ATTRIBUTE_LIST raw (the first
    // raw read on a volume handle costs a 0.2-0.5 s flush on a busy volume).
    std::vector<std::pair<uint32_t, uint32_t>> exts;
    std::vector<uint8_t> inUse, isDir, isLink;
    std::vector<uint64_t> size, wof;
    std::vector<std::vector<MftName>> names;
    // Name characters. Chunks are shared with the trees built from this state,
    // never modified once handed out, so an old tree stays valid while the
    // state is updated for the next one.
    std::vector<std::shared_ptr<wchar_t[]>> chunks;
    uint32_t updateChunks = 0;  // chunks added by journal updates since the last compaction
    std::mutex chunkMutex;

    void resize(uint64_t n) {
        records = n;
        inUse.resize(n);
        isDir.resize(n);
        isLink.resize(n);
        size.resize(n);
        wof.resize(n);
    }
    wchar_t* allocChars(size_t n) {
        std::shared_ptr<wchar_t[]> c(new wchar_t[std::max<size_t>(n, 1)]);
        std::lock_guard<std::mutex> lk(chunkMutex);
        chunks.push_back(c);
        return c.get();
    }
};

namespace {

constexpr uint64_t kRefMask = 0x0000FFFFFFFFFFFFULL;
constexpr uint32_t kRootRecord = 5;
constexpr size_t kChunkBytes = 256 << 10;  // small chunks let the $MFT bitmap skip free stretches; read speed is flat 256 KB..16 MB
constexpr uint64_t kAnyOwner = ~0ULL;
// NTFS metadata files ($MFT, $LogFile, $Bitmap...) change without journal
// entries, so a journal update always re-reads records 0-15.
constexpr uint64_t kSysRecords = 16;

template <class T>
T Get(const uint8_t* p, size_t off) {
    T v;
    memcpy(&v, p + off, sizeof(T));
    return v;
}

struct Extent {
    uint64_t lcn;
    uint64_t clusters;
};

struct Chunk {
    uint64_t volOffset;
    uint32_t bytes;
    uint64_t firstRecord;
};

// Page aligned buffer for FILE_FLAG_NO_BUFFERING reads.
struct AlignedBuf {
    uint8_t* p = nullptr;
    explicit AlignedBuf(size_t n) { p = (uint8_t*)VirtualAlloc(nullptr, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); }
    ~AlignedBuf() {
        if (p) VirtualFree(p, 0, MEM_RELEASE);
    }
};

HANDLE OpenVolume(wchar_t letter) {
    wchar_t path[] = L"\\\\.\\X:";
    path[4] = letter;
    return CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                       OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr);
}

bool ReadAt(HANDLE h, uint64_t off, void* buf, uint32_t bytes) {
    OVERLAPPED ov{};
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    return ReadFile(h, buf, bytes, &got, &ov) && got == bytes;
}

// Applies the update sequence array; false if the record is torn/corrupt.
bool Fixup(uint8_t* rec, uint32_t recSize) {
    uint16_t usaOfs = Get<uint16_t>(rec, 4), usaCnt = Get<uint16_t>(rec, 6);
    if (usaCnt < 2 || usaOfs + usaCnt * 2u > recSize) return false;
    uint32_t stride = recSize / (usaCnt - 1);
    uint16_t usn = Get<uint16_t>(rec, usaOfs);
    for (uint32_t i = 1; i < usaCnt; ++i) {
        uint32_t pos = i * stride - 2;
        if (Get<uint16_t>(rec, pos) != usn) return false;
        memcpy(rec + pos, rec + usaOfs + i * 2, 2);
    }
    return true;
}

bool ParseRuns(const uint8_t* p, const uint8_t* end, std::vector<Extent>& out) {
    int64_t lcn = 0;
    while (p < end && *p) {
        int lenBytes = *p & 15, offBytes = *p >> 4;
        ++p;
        if (!lenBytes || lenBytes > 8 || offBytes > 8 || p + lenBytes + offBytes > end) return false;
        uint64_t len = 0;
        for (int i = 0; i < lenBytes; ++i) len |= (uint64_t)p[i] << (8 * i);
        p += lenBytes;
        if (!offBytes) return false;  // sparse run: not expected in $MFT
        int64_t delta = 0;
        for (int i = 0; i < offBytes; ++i) delta |= (int64_t)p[i] << (8 * i);
        if (p[offBytes - 1] & 0x80) delta |= -1LL << (8 * offBytes);  // sign extend
        p += offBytes;
        lcn += delta;
        out.push_back({(uint64_t)lcn, len});
    }
    return true;
}

// Reads a non-resident attribute's data (cluster aligned, unbuffered).
bool ReadNonResident(HANDLE vol, uint64_t cluster, const uint8_t* attr, uint32_t attrLen, std::vector<uint8_t>& out,
                     uint64_t maxBytes) {
    if (attrLen < 0x40) return false;
    uint64_t bytes = Get<uint64_t>(attr, 0x30);
    uint16_t runOfs = Get<uint16_t>(attr, 0x20);
    std::vector<Extent> runs;
    if (!bytes || bytes > maxBytes || runOfs >= attrLen || !ParseRuns(attr + runOfs, attr + attrLen, runs)) return false;
    uint64_t need = (bytes + cluster - 1) / cluster * cluster, have = 0;
    AlignedBuf raw((size_t)need);
    if (!raw.p) return false;
    for (auto& e : runs) {
        if (have >= need) break;
        uint64_t n = std::min<uint64_t>(e.clusters * cluster, need - have);
        for (uint64_t d = 0; d < n;) {
            // Pieces stay whole clusters, which can be larger than kChunkBytes.
            uint32_t piece = (uint32_t)std::min<uint64_t>(n - d, std::max<uint64_t>(kChunkBytes, cluster));
            if (!ReadAt(vol, e.lcn * cluster + d, raw.p + have + d, piece)) return false;
            d += piece;
        }
        have += n;
    }
    if (have < need) return false;
    out.assign(raw.p, raw.p + bytes);
    return true;
}

// Stores names: into shared state chunks (whole $MFT read) or into private
// scratch chunks that a journal update later merges (most re-read names are
// unchanged and keep their old storage).
struct NameOut {
    MftState* st;  // nullptr: scratch
    std::vector<MftName>& v;
    size_t chunkChars;
    wchar_t* cur = nullptr;
    size_t left = 0;
    std::vector<std::unique_ptr<wchar_t[]>> scratch;

    void add(uint32_t child, uint32_t parent, const uint8_t* src, uint8_t len) {
        if (len > left) {
            left = chunkChars;
            if (st) {
                cur = st->allocChars(left);
            } else {
                scratch.emplace_back(new wchar_t[left]);
                cur = scratch.back().get();
            }
        }
        memcpy(cur, src, len * sizeof(wchar_t));
        v.push_back({child, parent, cur, len});
        cur += len;
        left -= len;
    }
};

bool IsWofName(const uint8_t* p, uint8_t len) {
    static const wchar_t kWof[] = L"WofCompressedData";
    return len == 17 && memcmp(p, kWof, 17 * sizeof(wchar_t)) == 0;
}

// Parses one record into the slot of its base record. `fixedUp`: the update
// sequence is already applied (FSCTL_GET_NTFS_FILE_RECORD output). With
// `expect`, records belonging to another base record are ignored.
void ParseRecord(uint8_t* rec, uint32_t recSize, uint64_t recNo, MftState& st, NameOut& names, bool fixedUp,
                 uint64_t expect = kAnyOwner, std::vector<std::pair<uint32_t, uint32_t>>* exts = nullptr) {
    if (memcmp(rec, "FILE", 4) != 0 || (!fixedUp && !Fixup(rec, recSize))) return;
    uint16_t flags = Get<uint16_t>(rec, 0x16);
    if (!(flags & 1)) return;
    uint64_t base = Get<uint64_t>(rec, 0x20) & kRefMask;
    uint64_t owner = base ? base : recNo;
    if (owner >= st.records || (expect != kAnyOwner && owner != expect)) return;
    if (base && exts) exts->push_back({(uint32_t)owner, (uint32_t)recNo});
    if (!base) {
        st.inUse[recNo] = 1;
        st.isDir[recNo] = (flags & 2) ? 1 : 0;
    }
    uint32_t a = Get<uint16_t>(rec, 0x14);
    uint32_t used = std::min<uint32_t>(Get<uint32_t>(rec, 0x18), recSize);
    while (a + 16 <= used) {
        uint32_t type = Get<uint32_t>(rec, a);
        if (type == 0xFFFFFFFF) break;
        uint32_t len = Get<uint32_t>(rec, a + 4);
        if (len < 16 || a + len > used) break;
        const uint8_t* at = rec + a;
        uint8_t nonRes = at[8], nameLen = at[9];
        uint16_t nameOfs = Get<uint16_t>(at, 0x0A);
        if (type == 0x30 && !nonRes) {  // $FILE_NAME
            uint16_t vofs = Get<uint16_t>(at, 0x14);
            uint32_t vlen = Get<uint32_t>(at, 0x10);
            if (vofs + vlen <= len && vlen >= 0x42) {
                const uint8_t* v = at + vofs;
                uint8_t nlen = v[0x40], ns = v[0x41];
                if (ns != 2 && 0x42u + nlen * 2u <= vlen)  // skip DOS 8.3 duplicates
                    names.add((uint32_t)owner, (uint32_t)(Get<uint64_t>(v, 0) & kRefMask), v + 0x42, nlen);
            }
        } else if (type == 0x80 && nonRes && len >= 0x40) {  // $DATA
            if (Get<uint64_t>(at, 0x10) == 0) {             // first extent carries the sizes
                // Compressed (0x0001) / sparse (0x8000) attributes have a longer
                // header with the real on-disk size ("total allocated") at 0x40.
                uint16_t aflags = Get<uint16_t>(at, 0x0C);
                uint64_t alloc = (aflags & 0x8001) && len >= 0x48 ? Get<uint64_t>(at, 0x40) : Get<uint64_t>(at, 0x28);
                if (nameLen == 0) st.size[owner] = alloc;
                else if (nameOfs + nameLen * 2u <= len && IsWofName(at + nameOfs, nameLen)) st.wof[owner] = alloc;
            }
        } else if (type == 0x80 && !nonRes && nameLen == 0) {
            // Data stored inside the record: report it 8-byte aligned, the
            // way directory enumeration does.
            st.size[owner] = (Get<uint32_t>(at, 0x10) + 7ull) & ~7ull;
        } else if (type == 0xC0 && !nonRes) {  // $REPARSE_POINT
            uint16_t vofs = Get<uint16_t>(at, 0x14);
            if (vofs + 4u <= len && IsLinkTag(Get<uint32_t>(at, vofs))) st.isLink[owner] = 1;
        }
        a += len;
    }
}

bool IsRecycleName(const wchar_t* s, size_t len) {
    return (len >= 8 && _wcsnicmp(s, L"$Recycle", 8) == 0) || (len >= 6 && _wcsnicmp(s, L"RECYCL", 6) == 0);
}

bool SnapshotsDisabled() {
    const wchar_t* v = _wgetenv(L"FASTSCANNER_NO_SNAPSHOT");
    return v && *v && wcscmp(v, L"0") != 0;
}

// FASTSCANNER_MFT_VIA_NTFS=1: skip the raw read, take records from NTFS
// (ReadMftViaNtfs) - to compare the fallback with the raw read.
bool MftViaNtfsForced() {
    const wchar_t* v = _wgetenv(L"FASTSCANNER_MFT_VIA_NTFS");
    return v && *v && wcscmp(v, L"0") != 0;
}

struct VolInfo {
    uint64_t serial = 0;
    uint64_t mftStartLcn = 0, totalClusters = 0;
    uint32_t recSize = 0;
    uint64_t cluster = 0;
    bool journal = false;
    uint64_t journalId = 0;
    int64_t firstUsn = 0, nextUsn = 0;
};

bool QueryVolInfo(HANDLE vol, VolInfo& vi) {
    NTFS_VOLUME_DATA_BUFFER vd{};
    DWORD got = 0;
    if (!DeviceIoControl(vol, FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0, &vd, sizeof(vd), &got, nullptr)) return false;
    vi.serial = (uint64_t)vd.VolumeSerialNumber.QuadPart;
    vi.mftStartLcn = (uint64_t)vd.MftStartLcn.QuadPart;
    vi.totalClusters = (uint64_t)vd.TotalClusters.QuadPart;
    vi.recSize = vd.BytesPerFileRecordSegment;
    vi.cluster = vd.BytesPerCluster;
    USN_JOURNAL_DATA_V0 jd{};
    // No journal (ERROR_JOURNAL_NOT_ACTIVE) is fine: whole reads only. Never create one.
    vi.journal = DeviceIoControl(vol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &got, nullptr) != 0 &&
                 jd.UsnJournalID != 0;
    if (vi.journal) {
        vi.journalId = jd.UsnJournalID;
        vi.firstUsn = jd.FirstUsn;
        vi.nextUsn = jd.NextUsn;
    }
    return vi.recSize >= 512 && vi.cluster;
}

// ---------------------------------------------------------------------------
// Whole $MFT read
// ---------------------------------------------------------------------------

bool ReadWholeMft(wchar_t letter, MftState& st, ScanProgress& prog, int threads, bool debug) {
    ULONGLONG tStart = GetTickCount64();
    // Every early exit says why under MFT_DEBUG; the caller only sees false.
    auto fail = [debug](const wchar_t* why, DWORD err = 0) {
        if (debug && err) fwprintf(stderr, L"mft: whole read failed: %s (error %lu)\n", why, err);
        else if (debug) fwprintf(stderr, L"mft: whole read failed: %s\n", why);
        return false;
    };
    HANDLE vol = OpenVolume(letter);
    if (vol == INVALID_HANDLE_VALUE) return fail(L"cannot open the volume", GetLastError());  // typically: not elevated

    // Boot sector
    AlignedBuf boot(65536);
    if (!ReadAt(vol, 0, boot.p, 4096)) {
        DWORD err = GetLastError();
        CloseHandle(vol);
        return fail(L"raw read of the boot sector", err);
    }
    if (memcmp(boot.p + 3, "NTFS    ", 8) != 0) {
        CloseHandle(vol);
        return fail(L"no NTFS boot sector");
    }
    uint32_t bps = Get<uint16_t>(boot.p, 0x0B);
    uint8_t spcRaw = boot.p[0x0D];
    uint32_t spc = spcRaw > 0x80 ? 1u << (256 - spcRaw) : spcRaw;
    uint64_t cluster = (uint64_t)bps * spc;
    uint64_t mftLcn = Get<uint64_t>(boot.p, 0x30);
    int8_t cpr = (int8_t)boot.p[0x40];
    uint32_t recSize = cpr > 0 ? (uint32_t)(cpr * cluster) : 1u << (-cpr);
    // Clusters are powers of two up to 2 MB; a read chunk holds whole clusters.
    if (!bps || !cluster || (cluster & (cluster - 1)) || cluster > (2u << 20) || recSize < 512 || recSize > 65536 ||
        cluster < recSize) {
        CloseHandle(vol);
        if (debug) fwprintf(stderr, L"mft: geometry: sector %u, cluster %llu, record %u\n", bps, cluster, recSize);
        return fail(L"unsupported geometry");
    }

    // Record 0 describes $MFT itself: find its data runs.
    std::vector<Extent> runs;
    uint64_t mftBytes = 0;
    std::vector<uint8_t> bitmap;  // $MFT $BITMAP (bit set = record in use); empty if unavailable
    {
        // Unbuffered reads are whole clusters, which can be up to 2 MB.
        AlignedBuf rec0((size_t)cluster);
        if (!rec0.p || !ReadAt(vol, mftLcn * cluster, rec0.p, (uint32_t)cluster)) {
            DWORD err = GetLastError();
            CloseHandle(vol);
            return fail(L"raw read of $MFT record 0", err);
        }
        if (memcmp(rec0.p, "FILE", 4) != 0 || !Fixup(rec0.p, recSize)) {
            CloseHandle(vol);
            return fail(L"$MFT record 0: no FILE signature or a torn update sequence");
        }
        uint8_t* r = rec0.p;
        uint32_t a = Get<uint16_t>(r, 0x14), used = std::min<uint32_t>(Get<uint32_t>(r, 0x18), recSize);
        bool ok = false, attrList = false;
        while (a + 16 <= used) {
            uint32_t type = Get<uint32_t>(r, a), len = Get<uint32_t>(r, a + 4);
            if (type == 0xFFFFFFFF || len < 16 || a + len > used) break;
            if (type == 0x20) {  // $ATTRIBUTE_LIST: $MFT split over records, not handled
                attrList = true;
                break;
            }
            if (type == 0x80 && r[a + 8] && r[a + 9] == 0) {
                mftBytes = Get<uint64_t>(r, a + 0x30);
                ok = ParseRuns(r + a + Get<uint16_t>(r, a + 0x20), r + a + len, runs);
            } else if (type == 0xB0 && r[a + 9] == 0) {
                // $BITMAP of $MFT. Optional: any problem just means "read everything".
                if (!r[a + 8]) {  // resident (tiny volumes)
                    uint16_t vofs = Get<uint16_t>(r, a + 0x14);
                    uint32_t vlen = Get<uint32_t>(r, a + 0x10);
                    if (vofs + (uint64_t)vlen <= len) bitmap.assign(r + a + vofs, r + a + vofs + vlen);
                } else if (!ReadNonResident(vol, cluster, r + a, len, bitmap, 256ull << 20)) {
                    bitmap.clear();
                }
            }
            a += len;
        }
        // Sanity: $MFT (0) and the root directory (5) must be marked in use.
        if (bitmap.size() * 8 <= kRootRecord || !(bitmap[0] & 1) || !(bitmap[kRootRecord / 8] & (1 << (kRootRecord % 8))))
            bitmap.clear();
        uint64_t runBytes = 0;
        for (auto& e : runs) runBytes += e.clusters * cluster;
        if (attrList || !ok || !mftBytes || runBytes < mftBytes) {
            CloseHandle(vol);
            return fail(attrList ? L"$MFT has an $ATTRIBUTE_LIST (split over records, not handled)"
                                 : L"$MFT data runs missing, unreadable or shorter than its size");
        }
    }
    CloseHandle(vol);

    st.recSize = recSize;
    if (mftBytes / recSize > 0xFFFFFFF0ULL) return fail(L"more records than the tree can index");
    st.resize(mftBytes / recSize);

    const uint64_t chunkBytes = std::max<uint64_t>(kChunkBytes, cluster);  // both powers of two
    // Records beyond the bitmap count as in use (conservative).
    auto recUsed = [&](uint64_t rec) {
        return bitmap.empty() || rec / 8 >= bitmap.size() || (bitmap[rec / 8] >> (rec % 8) & 1);
    };
    std::vector<Chunk> chunks;
    uint64_t scheduled = 0;
    {
        uint64_t vbyte = 0;
        for (auto& e : runs) {
            uint64_t bytes = e.clusters * cluster, done = 0;
            while (done < bytes && vbyte + done < mftBytes) {
                uint64_t n = std::min<uint64_t>({chunkBytes, bytes - done, mftBytes - vbyte - done});
                n = (n + cluster - 1) / cluster * cluster;  // unbuffered reads: whole clusters
                uint64_t first = (vbyte + done) / recSize, cnt = std::min<uint64_t>(n / recSize, st.records - first);
                // Trim unused records at both edges (cluster aligned) or drop the chunk entirely.
                uint64_t lo = 0, hi = cnt;
                while (lo < hi && !recUsed(first + lo)) ++lo;
                while (hi > lo && !recUsed(first + hi - 1)) --hi;
                if (lo < hi) {
                    uint64_t b0 = lo * recSize / cluster * cluster;
                    uint64_t b1 = std::min<uint64_t>(n, (hi * recSize + cluster - 1) / cluster * cluster);
                    chunks.push_back({e.lcn * cluster + done + b0, (uint32_t)(b1 - b0), first + b0 / recSize});
                    scheduled += b1 - b0;
                }
                done += n;
            }
            vbyte += bytes;
        }
    }
    ULONGLONG t0 = GetTickCount64();
    if (debug) fwprintf(stderr, L"mft: prologue (open, boot, record 0, bitmap, buffers) %llu ms\n", t0 - tStart);
    if (debug) fwprintf(stderr, L"mft: %zu extents, %zu chunks, record %u, cluster %llu\n", runs.size(), chunks.size(), recSize, cluster);
    if (debug)
        fwprintf(stderr, L"mft: bitmap %s, scheduled %.1f MB of %.1f MB (skipped %.1f MB)\n",
                 bitmap.empty() ? L"unavailable" : L"used", scheduled / 1048576.0, mftBytes / 1048576.0,
                 (mftBytes - std::min(mftBytes, scheduled)) / 1048576.0);
    prog.phaseTotal = scheduled;

    // Parallel read + parse: each worker has its own handle so reads overlap.
    int nThreads = std::clamp(threads, 1, 16);
    st.names.assign(nThreads, {});
    std::atomic<size_t> next{0};
    std::atomic<bool> failed{false};
    std::atomic<DWORD> failErr{0};
    std::atomic<uint64_t> failOffset{0};
    std::vector<std::thread> pool;
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> exts(nThreads);
    for (int t = 0; t < nThreads; ++t) {
        pool.emplace_back([&, t] {
            HANDLE h = OpenVolume(letter);
            if (h == INVALID_HANDLE_VALUE) {
                failErr = GetLastError();
                failed = true;
                return;
            }
            AlignedBuf buf((size_t)chunkBytes);
            NameOut names{&st, st.names[t], 256 * 1024};
            for (;;) {
                size_t ci = next.fetch_add(1);
                if (ci >= chunks.size() || failed || prog.cancel) break;
                const Chunk& c = chunks[ci];
                if (!ReadAt(h, c.volOffset, buf.p, c.bytes)) {
                    failErr = GetLastError();
                    failOffset = c.volOffset;
                    failed = true;
                    break;
                }
                uint64_t n = c.bytes / recSize;
                for (uint64_t i = 0; i < n && c.firstRecord + i < st.records; ++i)
                    if (recUsed(c.firstRecord + i))  // the bitmap is authoritative
                        ParseRecord(buf.p + i * recSize, recSize, c.firstRecord + i, st, names, false, kAnyOwner,
                                    &exts[t]);
                prog.phaseDone.fetch_add(c.bytes, std::memory_order_relaxed);
            }
            CloseHandle(h);
        });
    }
    for (auto& th : pool) th.join();
    for (auto& v : exts) st.exts.insert(st.exts.end(), v.begin(), v.end());
    std::sort(st.exts.begin(), st.exts.end());
    if (debug)
        fwprintf(stderr, L"mft: read+parse %llu ms (%.0f MB/s)\n", GetTickCount64() - t0,
                 mftBytes / 1048576.0 / std::max<ULONGLONG>(1, GetTickCount64() - t0) * 1000);
    if (failed) {
        if (debug)
            fwprintf(stderr, L"mft: whole read failed: raw read of $MFT at volume offset %llu (error %lu)\n",
                     failOffset.load(), failErr.load());
        return false;
    }
    if (prog.cancel) return false;
    if (!st.inUse[kRootRecord] || !st.isDir[kRootRecord]) return fail(L"root directory record missing");
    return true;
}

// Whole $MFT through NTFS, for volumes that refuse raw reads: on two
// non-system SATA volumes (2026-12-12) ReadFile on \\.\D: fails with
// ERROR_NOT_SUPPORTED while the same sectors read through the physical disk,
// so something in the volume stack refuses them. FSCTL_GET_NTFS_FILE_RECORD
// needs no boot sector, no $MFT runs and no raw read. For a free record
// number NTFS returns the nearest lower record in use, so a slice of record
// numbers walked downwards costs one call per record in use.
bool ReadMftViaNtfs(wchar_t letter, MftState& st, ScanProgress& prog, int threads, bool debug) {
    ULONGLONG t0 = GetTickCount64();
    auto fail = [debug](const wchar_t* why, DWORD err) {
        if (debug) fwprintf(stderr, L"mft: read through NTFS failed: %s (error %lu)\n", why, err);
        return false;
    };
    HANDLE vol = OpenVolume(letter);
    if (vol == INVALID_HANDLE_VALUE) return fail(L"cannot open the volume", GetLastError());
    NTFS_VOLUME_DATA_BUFFER vd{};
    DWORD got = 0;
    bool ok = DeviceIoControl(vol, FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0, &vd, sizeof(vd), &got, nullptr) != 0;
    DWORD err = ok ? 0 : GetLastError();
    CloseHandle(vol);
    if (!ok) return fail(L"FSCTL_GET_NTFS_VOLUME_DATA", err);
    const uint32_t recSize = vd.BytesPerFileRecordSegment;
    const uint64_t records = recSize ? (uint64_t)vd.MftValidDataLength.QuadPart / recSize : 0;
    if (recSize < 512 || recSize > 65536 || records <= kRootRecord || records > 0xFFFFFFF0ULL)
        return fail(L"unexpected record size or count", 0);
    st.recSize = recSize;
    st.resize(records);
    prog.phaseTotal = records * recSize;

    const int nThreads = std::clamp(threads, 1, 16);
    const uint64_t kSlice = 8192;  // record numbers per work item
    const uint64_t slices = (records + kSlice - 1) / kSlice;
    st.names.assign(nThreads, {});
    std::atomic<uint64_t> next{0}, calls{0};
    std::atomic<bool> failed{false};
    std::atomic<DWORD> failErr{0};
    std::atomic<uint64_t> failRec{0};
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> exts(nThreads);
    std::vector<std::thread> pool;
    for (int t = 0; t < nThreads; ++t) {
        pool.emplace_back([&, t] {
            HANDLE h = OpenVolume(letter);
            if (h == INVALID_HANDLE_VALUE) {
                failErr = GetLastError();
                failed = true;
                return;
            }
            std::vector<uint8_t> buf(sizeof(NTFS_FILE_RECORD_OUTPUT_BUFFER) + recSize);
            auto* o = (NTFS_FILE_RECORD_OUTPUT_BUFFER*)buf.data();
            const DWORD head = (DWORD)offsetof(NTFS_FILE_RECORD_OUTPUT_BUFFER, FileRecordBuffer);
            NameOut names{&st, st.names[t], 256 * 1024};
            uint64_t n = 0;
            for (;;) {
                uint64_t s = next.fetch_add(1);
                if (s >= slices || failed || prog.cancel) break;
                const uint64_t lo = s * kSlice, hi = std::min(records, lo + kSlice);
                uint64_t top = hi;  // records [top, hi) are done
                while (top > lo && !failed && !prog.cancel) {
                    NTFS_FILE_RECORD_INPUT_BUFFER in{};
                    in.FileReferenceNumber.QuadPart = (LONGLONG)(top - 1);
                    DWORD len = 0;
                    ++n;
                    if (!DeviceIoControl(h, FSCTL_GET_NTFS_FILE_RECORD, &in, sizeof(in), buf.data(), (DWORD)buf.size(),
                                         &len, nullptr)) {
                        failErr = GetLastError();
                        failRec = top - 1;
                        failed = true;
                        break;
                    }
                    uint64_t r = (uint64_t)o->FileReferenceNumber.QuadPart & kRefMask;
                    if (r >= top) {  // NTFS answers with the record asked for or a lower one
                        failRec = top - 1;
                        failed = true;
                        break;
                    }
                    if (r < lo) break;  // nothing in use left in this slice
                    if (o->FileRecordLength >= recSize && len >= head + recSize)
                        ParseRecord(o->FileRecordBuffer, recSize, r, st, names, true, kAnyOwner, &exts[t]);
                    prog.phaseDone.fetch_add((top - r) * recSize, std::memory_order_relaxed);
                    top = r;
                }
                prog.phaseDone.fetch_add((top - lo) * recSize, std::memory_order_relaxed);
            }
            calls += n;
            CloseHandle(h);
        });
    }
    for (auto& th : pool) th.join();
    for (auto& v : exts) st.exts.insert(st.exts.end(), v.begin(), v.end());
    std::sort(st.exts.begin(), st.exts.end());
    if (debug)
        fwprintf(stderr, L"mft: read through NTFS: %llu records, %llu calls, %d threads, %llu ms\n", records,
                 calls.load(), nThreads, GetTickCount64() - t0);
    if (failed) {
        if (debug)
            fwprintf(stderr, L"mft: read through NTFS failed at record %llu (error %lu)\n", failRec.load(),
                     failErr.load());
        return false;
    }
    if (prog.cancel) return false;
    if (!st.inUse[kRootRecord] || !st.isDir[kRootRecord]) return fail(L"root directory record missing", 0);
    return true;
}

// ---------------------------------------------------------------------------
// Journal update
// ---------------------------------------------------------------------------

// Collects record numbers (file and parent) of journal entries in [from, to)
// into `recs` (if given) and updates the sorted `open` set: a record whose
// last entry lacks USN_REASON_CLOSE is added, one with it removed.
// `from` must be a record boundary: a NextUsn from the journal itself.
bool ReadJournal(HANDLE vol, uint64_t journalId, int64_t from, int64_t to, std::vector<uint64_t>* recs,
                 std::vector<uint32_t>& open, size_t limit, size_t& entries) {
    std::unordered_map<uint64_t, bool> lastClosed;  // record -> its last entry had CLOSE
    auto entry = [&](uint64_t frn, uint64_t parent, uint32_t reason) {
        ++entries;
        frn &= kRefMask;
        if (recs) {
            recs->push_back(frn);
            recs->push_back(parent & kRefMask);
        }
        lastClosed[frn] = (reason & USN_REASON_CLOSE) != 0;
    };
    READ_USN_JOURNAL_DATA_V0 rd{};
    rd.StartUsn = from;
    rd.ReasonMask = 0xFFFFFFFF;
    rd.ReturnOnlyOnClose = 0;
    rd.Timeout = 0;
    rd.BytesToWaitFor = 0;
    rd.UsnJournalID = journalId;
    std::vector<uint8_t> buf(256 << 10);
    while (rd.StartUsn < to) {
        DWORD got = 0;
        // Fails with ERROR_JOURNAL_ENTRY_DELETED when the journal wrapped past `from`.
        if (!DeviceIoControl(vol, FSCTL_READ_USN_JOURNAL, &rd, sizeof(rd), buf.data(), (DWORD)buf.size(), &got,
                             nullptr) ||
            got < 8)
            return false;
        const uint8_t* b = buf.data();
        int64_t next = Get<int64_t>(b, 0);
        for (DWORD p = 8; p + 8 <= got;) {
            uint32_t len = Get<uint32_t>(b, p);
            uint16_t major = Get<uint16_t>(b, p + 4);
            if (len < 8 || p + len > got) return false;
            if (major == 2 && len >= offsetof(USN_RECORD_V2, FileName)) {
                entry(Get<uint64_t>(b, p + offsetof(USN_RECORD_V2, FileReferenceNumber)),
                      Get<uint64_t>(b, p + offsetof(USN_RECORD_V2, ParentFileReferenceNumber)),
                      Get<uint32_t>(b, p + offsetof(USN_RECORD_V2, Reason)));
            } else if (major == 3 && len >= offsetof(USN_RECORD_V3, FileName)) {
                // 128-bit ids; on NTFS the low 64 bits are the file reference.
                entry(Get<uint64_t>(b, p + offsetof(USN_RECORD_V3, FileReferenceNumber)),
                      Get<uint64_t>(b, p + offsetof(USN_RECORD_V3, ParentFileReferenceNumber)),
                      Get<uint32_t>(b, p + offsetof(USN_RECORD_V3, Reason)));
            }  // V4: range tracking only, the V2/V3 record of the same change names the file
            p += len;
        }
        if (recs && recs->size() > 2 * limit) {
            std::sort(recs->begin(), recs->end());
            recs->erase(std::unique(recs->begin(), recs->end()), recs->end());
            if (recs->size() > limit) return false;
        }
        if (lastClosed.size() > (8u << 20)) return false;  // bounded memory; caller falls back
        if (next <= rd.StartUsn) return false;  // no progress although records should exist
        rd.StartUsn = next;
    }
    std::vector<uint32_t> add;
    for (auto& [frn, closed] : lastClosed) {
        if (frn > 0xFFFFFFFFULL) continue;
        auto it = std::lower_bound(open.begin(), open.end(), (uint32_t)frn);
        bool in = it != open.end() && *it == (uint32_t)frn;
        if (closed && in) open.erase(it);
        else if (!closed && !in) add.push_back((uint32_t)frn);
    }
    open.insert(open.end(), add.begin(), add.end());
    std::sort(open.begin(), open.end());
    return true;
}

// Reads single records through NTFS (coherent with its cache). The returned
// record already has the update sequence applied.
struct RecReader {
    HANDLE h;
    uint32_t recSize;
    std::vector<uint8_t> buf;
    RecReader(HANDLE vol, uint32_t rs) : h(vol), recSize(rs), buf(sizeof(NTFS_FILE_RECORD_OUTPUT_BUFFER) + rs) {}

    // False on error; `rec` = nullptr when the record is not in use.
    bool get(uint64_t no, uint8_t*& rec, uint32_t& len) {
        NTFS_FILE_RECORD_INPUT_BUFFER in{};
        in.FileReferenceNumber.QuadPart = (LONGLONG)no;
        DWORD got = 0;
        rec = nullptr;
        if (!DeviceIoControl(h, FSCTL_GET_NTFS_FILE_RECORD, &in, sizeof(in), buf.data(), (DWORD)buf.size(), &got,
                             nullptr))
            return false;
        auto* o = (NTFS_FILE_RECORD_OUTPUT_BUFFER*)buf.data();
        // For a free record NTFS returns the nearest lower record in use.
        if (((uint64_t)o->FileReferenceNumber.QuadPart & kRefMask) != no) return true;
        len = std::min<uint32_t>(o->FileRecordLength, recSize);
        if (len < 0x38 || got < offsetof(NTFS_FILE_RECORD_OUTPUT_BUFFER, FileRecordBuffer) + len) return false;
        uint8_t* r = o->FileRecordBuffer;
        if (memcmp(r, "FILE", 4) == 0 && (Get<uint16_t>(r, 0x16) & 1)) rec = r;
        return true;
    }
};

// Extension records named in a base record's $ATTRIBUTE_LIST (none if it has
// no list). False when the list can't be read.
bool ListExtensions(HANDLE vol, uint64_t cluster, const uint8_t* rec, uint32_t recLen, uint64_t self,
                    std::vector<uint64_t>& out) {
    out.clear();
    uint32_t a = Get<uint16_t>(rec, 0x14), used = std::min<uint32_t>(Get<uint32_t>(rec, 0x18), recLen);
    while (a + 16 <= used) {
        uint32_t type = Get<uint32_t>(rec, a), len = Get<uint32_t>(rec, a + 4);
        if (type == 0xFFFFFFFF || len < 16 || a + len > used) break;
        if (type == 0x20) {
            const uint8_t* at = rec + a;
            std::vector<uint8_t> nonRes;
            const uint8_t* v;
            uint32_t vlen;
            if (!at[8]) {
                uint16_t vofs = Get<uint16_t>(at, 0x14);
                vlen = Get<uint32_t>(at, 0x10);
                if (vofs + (uint64_t)vlen > len) return false;
                v = at + vofs;
            } else {
                if (!ReadNonResident(vol, cluster, at, len, nonRes, 64u << 20)) return false;
                v = nonRes.data();
                vlen = (uint32_t)nonRes.size();
            }
            for (uint32_t p = 0; p + 0x1A <= vlen;) {
                uint16_t elen = Get<uint16_t>(v, p + 4);
                if (elen < 0x1A || p + elen > vlen) return false;
                uint64_t ref = Get<uint64_t>(v, p + 0x10) & kRefMask;
                if (ref != self) out.push_back(ref);
                p += elen;
            }
            std::sort(out.begin(), out.end());
            out.erase(std::unique(out.begin(), out.end()), out.end());
            return true;
        }
        a += len;
    }
    return true;
}

bool HasNonResidentList(const uint8_t* rec, uint32_t recLen) {
    uint32_t a = Get<uint16_t>(rec, 0x14), used = std::min<uint32_t>(Get<uint32_t>(rec, 0x18), recLen);
    while (a + 16 <= used) {
        uint32_t type = Get<uint32_t>(rec, a), len = Get<uint32_t>(rec, a + 4);
        if (type == 0xFFFFFFFF || len < 16 || a + len > used) break;
        if (type == 0x20) return rec[a + 8] != 0;
        a += len;
    }
    return false;
}

// $DATA size of $MFT from record 0.
bool MftDataBytes(const uint8_t* r, uint32_t recLen, uint64_t& bytes) {
    uint32_t a = Get<uint16_t>(r, 0x14), used = std::min<uint32_t>(Get<uint32_t>(r, 0x18), recLen);
    while (a + 16 <= used) {
        uint32_t type = Get<uint32_t>(r, a), len = Get<uint32_t>(r, a + 4);
        if (type == 0xFFFFFFFF || len < 16 || a + len > used || type == 0x20) return false;
        if (type == 0x80 && r[a + 8] && r[a + 9] == 0 && len >= 0x40) {
            bytes = Get<uint64_t>(r, a + 0x30);
            return bytes != 0;
        }
        a += len;
    }
    return false;
}

bool NameLess(const MftName& x, const MftName& y) {
    if (x.child != y.child) return x.child < y.child;
    if (x.parent != y.parent) return x.parent < y.parent;
    if (x.len != y.len) return x.len < y.len;
    return wmemcmp(x.name, y.name, x.len) < 0;
}

bool NameEq(const MftName& x, const MftName& y) {
    return x.child == y.child && x.parent == y.parent && x.len == y.len && wmemcmp(x.name, y.name, x.len) == 0;
}

// Copies all names into one fresh chunk. Old chunks stay alive as long as a
// tree still points into them.
void CompactNames(MftState& st) {
    size_t chars = 0, count = 0;
    for (auto& v : st.names) {
        count += v.size();
        for (auto& e : v) chars += e.len;
    }
    std::shared_ptr<wchar_t[]> c(new wchar_t[std::max<size_t>(chars, 1)]);
    std::vector<MftName> all;
    all.reserve(count);
    wchar_t* cur = c.get();
    for (auto& v : st.names)
        for (auto& e : v) {
            memcpy(cur, e.name, e.len * sizeof(wchar_t));
            all.push_back({e.child, e.parent, cur, e.len});
            cur += e.len;
        }
    st.names.assign(1, std::move(all));
    st.chunks.assign(1, c);
    st.updateChunks = 0;
}

// Brings `st` from st.usn to the journal's current position by re-reading
// the records the journal names. False: the state is unusable (the caller
// drops it and reads the whole $MFT). `changed`: anything the tree shows.
bool UpdateFromJournal(wchar_t letter, HANDLE vol, const VolInfo& vi, MftState& st, ScanProgress& prog, int threads,
                       bool& changed, bool debug) {
    ULONGLONG t0 = GetTickCount64();
    if (!vi.journal || vi.journalId != st.journalId || st.usn < vi.firstUsn || st.usn > vi.nextUsn) {
        if (debug) fwprintf(stderr, L"mft: journal id/range doesn't match the state\n");
        return false;
    }
    std::vector<uint64_t> recs;
    size_t journalEntries = 0;
    if (!ReadJournal(vol, vi.journalId, st.usn, vi.nextUsn, &recs, st.open, (size_t)(st.records / 4),
                     journalEntries)) {
        if (debug) fwprintf(stderr, L"mft: journal read failed / too many changes (err %lu)\n", GetLastError());
        return false;
    }
    // $MFT may have grown: its size from record 0, read through NTFS.
    RecReader r0(vol, st.recSize);
    uint8_t* rec0;
    uint32_t len0 = 0;
    uint64_t mftBytes = 0;
    if (!r0.get(0, rec0, len0) || !rec0 || !MftDataBytes(rec0, len0, mftBytes)) {
        if (debug) fwprintf(stderr, L"mft: journal update failed: $MFT size from record 0 (error %lu)\n", GetLastError());
        return false;
    }
    uint64_t records = mftBytes / st.recSize;
    if (records < st.records || records > 0xFFFFFFF0ULL) {
        if (debug) fwprintf(stderr, L"mft: journal update failed: $MFT record count %llu -> %llu\n", st.records, records);
        return false;
    }
    for (uint64_t r = 0; r < std::min(kSysRecords, records); ++r) recs.push_back(r);
    std::sort(recs.begin(), recs.end());
    recs.erase(std::unique(recs.begin(), recs.end()), recs.end());
    const std::vector<uint64_t> journaled = recs;  // sorted
    // Files still open may have grown without a journal entry.
    for (uint32_t r : st.open)
        if (r < records) recs.push_back(r);
    std::sort(recs.begin(), recs.end());
    recs.erase(std::unique(recs.begin(), recs.end()), recs.end());
    if (recs.back() >= records) return false;
    if (recs.size() > records / 4) {  // re-reading that much is slower than one sequential read
        if (debug) fwprintf(stderr, L"mft: %zu changed records, reading the whole $MFT\n", recs.size());
        return false;
    }
    ULONGLONG t1 = GetTickCount64();

    // From here on the state is modified; failing leaves it unusable.
    if (debug && records != st.records) fwprintf(stderr, L"mft: $MFT grew: %llu -> %llu records\n", st.records, records);
    st.resize(records);
    std::vector<uint8_t> touched(records, 0);
    struct Old {
        uint64_t rec, size, wof;
        uint8_t inUse, isDir, isLink;
    };
    struct Work {
        std::vector<MftName> names;
        std::vector<Old> old;
        std::vector<uint64_t> bases;  // base records found through extension records
        std::vector<std::pair<uint32_t, uint32_t>> exts;  // new (owner, extension) pairs
        std::vector<std::unique_ptr<wchar_t[]>> scratch;
    };
    int nThreads = recs.size() < 2048 ? 1 : std::clamp(threads, 1, 16);
    std::vector<Work> work(nThreads);
    std::atomic<bool> failed{false};
    // First failure, for MFT_DEBUG (the update then gives way to a whole read).
    std::atomic<const wchar_t*> failWhy{L""};
    std::atomic<uint64_t> failRec{0};
    std::atomic<DWORD> failErr{0};
    auto fail = [&](const wchar_t* why, uint64_t rec) {
        DWORD err = GetLastError();
        if (!failed.exchange(true)) {
            failWhy = why;
            failRec = rec;
            failErr = err;
        }
    };
    std::atomic<uint32_t> rawLists{0};  // debug: raw volume reads of attribute lists
    std::atomic<uint64_t> rawListMs{0};
    prog.phaseTotal = recs.size();

    // Re-parses every record in `list` as the owner of its slot (phase 1:
    // extension records only report their base record for phase 2).
    auto run = [&](const std::vector<uint64_t>& list, bool phase1) {
        std::atomic<size_t> next{0};
        std::vector<std::thread> pool;
        int n = list.size() < 2048 ? 1 : nThreads;
        for (int t = 0; t < n; ++t) {
            pool.emplace_back([&, t] {
                HANDLE h = OpenVolume(letter);
                if (h == INVALID_HANDLE_VALUE) {
                    fail(L"cannot open the volume", 0);
                    return;
                }
                Work& w = work[t];
                RecReader rr(h, st.recSize), rx(h, st.recSize);
                NameOut out{nullptr, w.names, 16 * 1024};
                std::vector<uint64_t> exts;
                for (;;) {
                    size_t i = next.fetch_add(1);
                    if (i >= list.size() || failed || prog.cancel) break;
                    uint64_t no = list[i];
                    uint8_t* p;
                    uint32_t len = 0;
                    if (!rr.get(no, p, len)) {
                        fail(L"record not readable through NTFS", no);
                        break;
                    }
                    if (phase1) prog.phaseDone.fetch_add(1, std::memory_order_relaxed);
                    uint64_t base = p ? Get<uint64_t>(p, 0x20) & kRefMask : 0;
                    // Reading a non-resident list means a raw volume read, and the
                    // first one on a handle costs a volume flush (0.2-0.5 s on a
                    // busy C:). $Secure has one; its sizes/names don't change.
                    if (no < kSysRecords && p && !base && HasNonResidentList(p, len)) continue;
                    // Always clear the record's own slot: a deleted file's record
                    // may since have been reused as an extension record.
                    w.old.push_back({no, st.size[no], st.wof[no], st.inUse[no], st.isDir[no], st.isLink[no]});
                    st.inUse[no] = st.isDir[no] = st.isLink[no] = 0;
                    st.size[no] = st.wof[no] = 0;
                    touched[no] = 1;  // its old names get dropped
                    if (!p) continue;
                    if (base) {  // extension record: its base record is parsed as the owner
                        if (!phase1) continue;
                        if (base >= records) fail(L"extension record names a base beyond $MFT", no);
                        else w.bases.push_back(base);
                        continue;
                    }
                    ParseRecord(p, len, no, st, out, true, no);
                    if (!st.inUse[no]) continue;
                    // Attributes (names, $DATA) may live in extension records.
                    ULONGLONG tl = debug && HasNonResidentList(p, len) ? GetTickCount64() : 0;
                    // Re-read only because it is open (no journal entry): its extension
                    // records come from the map instead of a raw list read.
                    bool openOnly = phase1 && !std::binary_search(journaled.begin(), journaled.end(), no);
                    if (openOnly && HasNonResidentList(p, len)) {
                        exts.clear();
                        auto lo = std::lower_bound(st.exts.begin(), st.exts.end(), std::make_pair((uint32_t)no, 0u));
                        for (; lo != st.exts.end() && lo->first == no; ++lo) exts.push_back(lo->second);
                    } else if (!ListExtensions(h, vi.cluster, p, len, no, exts)) {
                        // A non-resident list is read raw; refused on some volumes
                        // (error 50): the caller then reads the whole $MFT instead.
                        fail(L"$ATTRIBUTE_LIST not readable", no);
                        break;
                    }
                    for (uint64_t e : exts)
                        if (e < records) w.exts.push_back({(uint32_t)no, (uint32_t)e});
                    if (tl) {
                        rawLists.fetch_add(1);
                        rawListMs.fetch_add(GetTickCount64() - tl);
                        fwprintf(stderr, L"mft: record %llu: non-resident $ATTRIBUTE_LIST read raw\n", no);
                    }
                    for (uint64_t e : exts) {
                        uint8_t* q;
                        uint32_t qlen = 0;
                        if (e >= records || !rx.get(e, q, qlen)) {
                            fail(L"extension record not readable", e);
                            break;
                        }
                        if (q) ParseRecord(q, qlen, e, st, out, true, no);
                    }
                }
                // w.names points into these; phase 2 adds to phase 1's.
                for (auto& s : out.scratch) w.scratch.push_back(std::move(s));
                CloseHandle(h);
            });
        }
        for (auto& th : pool) th.join();
    };
    run(recs, true);
    std::vector<uint64_t> bases;
    for (auto& w : work) bases.insert(bases.end(), w.bases.begin(), w.bases.end());
    std::sort(bases.begin(), bases.end());
    bases.erase(std::unique(bases.begin(), bases.end()), bases.end());
    bases.erase(std::remove_if(bases.begin(), bases.end(),
                               [&](uint64_t b) { return std::binary_search(recs.begin(), recs.end(), b); }),
                bases.end());
    if (!failed && !bases.empty()) run(bases, false);
    if (failed && debug)
        fwprintf(stderr, L"mft: journal update failed: %s, record %llu (error %lu)\n", failWhy.load(), failRec.load(),
                 failErr.load());
    if (failed || prog.cancel) return false;
    ULONGLONG t2 = GetTickCount64();

    // Merge: drop the old names of every re-read record, keep the storage of
    // names that came back unchanged, copy only new ones into the state.
    changed = false;
    for (auto& w : work)
        for (auto& o : w.old)
            if (o.inUse != st.inUse[o.rec] || o.isDir != st.isDir[o.rec] || o.isLink != st.isLink[o.rec] ||
                o.size != st.size[o.rec] || o.wof != st.wof[o.rec])
                changed = true;
    std::vector<MftName> removed, added;
    for (auto& v : st.names) {
        size_t k = 0;
        for (size_t i = 0; i < v.size(); ++i) {
            if (touched[v[i].child]) removed.push_back(v[i]);
            else v[k++] = v[i];
        }
        v.resize(k);
    }
    for (auto& w : work) added.insert(added.end(), w.names.begin(), w.names.end());
    std::sort(removed.begin(), removed.end(), NameLess);
    std::sort(added.begin(), added.end(), NameLess);
    size_t newChars = 0;
    std::vector<uint8_t> fresh(added.size(), 0);
    for (size_t i = 0, j = 0; i < added.size(); ++i) {
        while (j < removed.size() && NameLess(removed[j], added[i])) ++j;
        if (j < removed.size() && NameEq(removed[j], added[i])) {
            added[i].name = removed[j++].name;  // same name as before: keep its storage
        } else {
            fresh[i] = 1;
            newChars += added[i].len;
        }
    }
    // Same count and every new name matched an old one: the names are unchanged.
    if (removed.size() != added.size() || std::count(fresh.begin(), fresh.end(), (uint8_t)1) != 0) changed = true;
    if (newChars) {
        wchar_t* cur = st.allocChars(newChars);
        ++st.updateChunks;
        for (size_t i = 0; i < added.size(); ++i)
            if (fresh[i]) {
                memcpy(cur, added[i].name, added[i].len * sizeof(wchar_t));
                added[i].name = cur;
                cur += added[i].len;
            }
    }
    if (st.names.empty()) st.names.emplace_back();
    st.names.back().insert(st.names.back().end(), added.begin(), added.end());
    // Every journal update adds a chunk and leaves the removed names behind.
    if (st.updateChunks > 256) CompactNames(st);
    // Extension map: processed owners get their new lists.
    st.exts.erase(std::remove_if(st.exts.begin(), st.exts.end(),
                                 [&](const std::pair<uint32_t, uint32_t>& e) { return touched[e.first] != 0; }),
                  st.exts.end());
    for (auto& w : work) st.exts.insert(st.exts.end(), w.exts.begin(), w.exts.end());
    std::sort(st.exts.begin(), st.exts.end());
    // A record that is gone (or out of range) can't be open any more.
    st.open.erase(std::remove_if(st.open.begin(), st.open.end(),
                                 [&](uint32_t r) { return r >= st.records || !st.inUse[r]; }),
                  st.open.end());
    st.usn = vi.nextUsn;
    if (debug)
        fwprintf(stderr,
                 L"mft: journal %llu ms (%zu entries), re-read %zu records + %zu via extensions %llu ms, merge %llu ms, "
                 L"%zu names out / %zu in, %s; %u raw attribute lists (%llu ms); %zu open files\n",
                 t1 - t0, journalEntries, recs.size(), bases.size(), t2 - t1, GetTickCount64() - t2, removed.size(),
                 added.size(), changed ? L"changed" : L"unchanged", rawLists.load(), rawListMs.load(), st.open.size());
    return st.inUse[kRootRecord] && st.isDir[kRootRecord];
}

// ---------------------------------------------------------------------------
// Snapshot file
// ---------------------------------------------------------------------------

constexpr char kSnapMagic[8] = {'F', 'S', 'C', 'N', 'S', 'N', 'A', 'P'};
constexpr uint32_t kSnapVersion = 2;  // 2: volume identity, open-file set, extension map

// File layout (little endian): SnapHeader, inUse[records], isDir[records],
// isLink[records], size[records] (u64), wofCount x {u32 record, u64 size},
// openCount x u32 record, extCount x {u32 base, u32 extension record},
// nameCount x {u32 child, u32 parent, u16 len},
// charCount UTF-16 chars, u64 hash of everything before it.
struct SnapHeader {
    char magic[8];
    uint32_t version;
    uint32_t recSize;
    uint64_t serial;
    uint64_t records;
    uint64_t journalId;
    int64_t usn;
    uint64_t wofCount;
    uint64_t nameCount;
    uint64_t charCount;
    uint64_t mftStartLcn;
    uint64_t totalClusters;
    uint64_t openCount;
    uint64_t extCount;
};
static_assert(sizeof(SnapHeader) == 104, "packed header");

// Fast 64-bit hash over a byte stream (any split into pieces gives the same
// result); detects truncated or damaged snapshots.
struct Hasher {
    uint64_t h = 0x9E3779B97F4A7C15ULL, total = 0;
    uint8_t tail[8] = {};
    size_t nt = 0;
    void word(uint64_t w) {
        h = (h ^ w) * 0xBF58476D1CE4E5B9ULL;
        h ^= h >> 31;
    }
    void add(const void* data, size_t n) {
        auto* p = (const uint8_t*)data;
        total += n;
        while (nt && n) {
            tail[nt++] = *p++;
            --n;
            if (nt == 8) {
                word(Get<uint64_t>(tail, 0));
                nt = 0;
            }
        }
        for (; n >= 8; p += 8, n -= 8) word(Get<uint64_t>(p, 0));
        while (n) {
            tail[nt++] = *p++;
            --n;
        }
    }
    uint64_t final() {
        uint64_t w = 0;
        memcpy(&w, tail, nt);
        word(w);
        word(total);
        return h;
    }
};

class FileOut {
public:
    explicit FileOut(HANDLE h) : h_(h), buf_(1 << 20) {}
    void put(const void* p, size_t n) {
        hash_.add(p, n);
        raw(p, n);
    }
    bool finish() {
        uint64_t hv = hash_.final();
        raw(&hv, sizeof(hv));
        flush();
        return ok_;
    }

private:
    void raw(const void* p, size_t n) {
        auto* s = (const uint8_t*)p;
        while (n) {
            size_t k = std::min(n, buf_.size() - used_);
            memcpy(buf_.data() + used_, s, k);
            used_ += k;
            s += k;
            n -= k;
            if (used_ == buf_.size()) flush();
        }
    }
    void flush() {
        DWORD w = 0;
        if (used_ && ok_) ok_ = WriteFile(h_, buf_.data(), (DWORD)used_, &w, nullptr) && w == used_;
        used_ = 0;
    }
    HANDLE h_;
    std::vector<uint8_t> buf_;
    size_t used_ = 0;
    bool ok_ = true;
    Hasher hash_;
};

class FileIn {
public:
    FileIn(HANDLE h, uint64_t body) : h_(h), left_(body) {}
    bool get(void* p, uint64_t n) {
        if (n > left_) return false;
        auto* d = (uint8_t*)p;
        for (uint64_t off = 0; off < n;) {
            DWORD k = (DWORD)std::min<uint64_t>(n - off, 64u << 20), got = 0;
            if (!ReadFile(h_, d + off, k, &got, nullptr) || got != k) return false;
            off += k;
        }
        hash_.add(p, (size_t)n);
        left_ -= n;
        return true;
    }
    bool check() {
        uint64_t hv = 0;
        DWORD got = 0;
        return left_ == 0 && ReadFile(h_, &hv, sizeof(hv), &got, nullptr) && got == sizeof(hv) && hv == hash_.final();
    }

private:
    HANDLE h_;
    uint64_t left_;
    Hasher hash_;
};

std::wstring SnapshotDir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (!n || n >= MAX_PATH) return {};
    return std::wstring(buf) + L"\\FastScanner";
}

std::wstring SnapshotPath(uint64_t serial) {
    std::wstring dir = SnapshotDir();
    if (dir.empty()) return {};
    wchar_t name[32];
    swprintf(name, 32, L"\\%016llX.snap", serial);
    return dir + name;
}

// Deletes `<snapshot>.<pid>.tmp` files left by a killed instance. A temp file
// another instance is still writing is open without sharing, so it survives.
void DeleteStaleTemps(const std::wstring& path) {
    std::wstring dir = SnapshotDir();
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((path + L".*.tmp").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
    } while (FindNextFileW(f, &fd));
    FindClose(f);
}

bool SameVolume(const MftState& st, const VolInfo& vi) {
    return st.serial == vi.serial && st.recSize == vi.recSize && st.mftStartLcn == vi.mftStartLcn &&
           st.totalClusters == vi.totalClusters;
}

// Loads and validates a snapshot; nullptr if missing, damaged or for another
// volume layout. Every index is checked before use.
std::shared_ptr<MftState> LoadSnapshot(const VolInfo& vi, bool debug) {
    std::wstring path = SnapshotPath(vi.serial);
    if (path.empty()) return nullptr;
    ULONGLONG t0 = GetTickCount64();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    DeleteStaleTemps(path);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    auto st = std::make_shared<MftState>();
    bool ok = false;
    do {
        LARGE_INTEGER fsz;
        if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < (LONGLONG)(sizeof(SnapHeader) + 8)) break;
        FileIn in(h, (uint64_t)fsz.QuadPart - 8);
        SnapHeader hd;
        if (!in.get(&hd, sizeof(hd))) break;
        if (memcmp(hd.magic, kSnapMagic, 8) != 0 || hd.version != kSnapVersion || hd.serial != vi.serial ||
            hd.recSize != vi.recSize || hd.mftStartLcn != vi.mftStartLcn || hd.totalClusters != vi.totalClusters ||
            hd.records <= kRootRecord || hd.records > 0xFFFFFFF0ULL)
            break;
        // Journal recreated or wrapped past the snapshot: no use loading the rest.
        if (hd.journalId != vi.journalId || hd.usn < vi.firstUsn || hd.usn > vi.nextUsn) {
            if (debug) fwprintf(stderr, L"mft: snapshot journal id/position no longer in the journal\n");
            break;
        }
        // Sizes must add up exactly (catches truncation before allocating).
        const uint64_t lim = 1ULL << 40;
        if (hd.wofCount > hd.records || hd.openCount > hd.records || hd.extCount > hd.records ||
            hd.nameCount > lim || hd.charCount > lim)
            break;
        uint64_t expect = sizeof(SnapHeader) + hd.records * 11 + hd.wofCount * 12 + hd.openCount * 4 +
                          hd.extCount * 8 + hd.nameCount * 10 + hd.charCount * 2 + 8;
        if (expect != (uint64_t)fsz.QuadPart) break;
        st->serial = hd.serial;
        st->mftStartLcn = hd.mftStartLcn;
        st->totalClusters = hd.totalClusters;
        st->recSize = hd.recSize;
        st->journalId = hd.journalId;
        st->usn = hd.usn;
        st->resize(hd.records);
        if (!in.get(st->inUse.data(), hd.records) || !in.get(st->isDir.data(), hd.records) ||
            !in.get(st->isLink.data(), hd.records) || !in.get(st->size.data(), hd.records * 8))
            break;
        std::vector<uint8_t> wof(hd.wofCount * 12), ents(hd.nameCount * 10);
        std::shared_ptr<wchar_t[]> chars(new wchar_t[std::max<uint64_t>(hd.charCount, 1)]);
        st->open.resize(hd.openCount);
        st->exts.resize(hd.extCount);
        static_assert(sizeof(std::pair<uint32_t, uint32_t>) == 8, "packed pair");
        if (!in.get(wof.data(), wof.size()) || !in.get(st->open.data(), hd.openCount * 4) ||
            !in.get(st->exts.data(), hd.extCount * 8) ||
            !in.get(ents.data(), ents.size()) ||
            !in.get(chars.get(), hd.charCount * 2) || !in.check())
            break;
        bool bad = false;
        for (uint64_t i = 0; i < hd.wofCount && !bad; ++i) {
            uint32_t r = Get<uint32_t>(wof.data(), i * 12);
            if (r >= hd.records) bad = true;
            else st->wof[r] = Get<uint64_t>(wof.data(), i * 12 + 4);
        }
        for (uint32_t r : st->open)
            if (r >= hd.records) bad = true;
        std::sort(st->open.begin(), st->open.end());
        for (auto& e : st->exts)
            if (e.first >= hd.records || e.second >= hd.records) bad = true;
        std::sort(st->exts.begin(), st->exts.end());
        std::vector<MftName> names(hd.nameCount);
        uint64_t off = 0;
        for (uint64_t i = 0; i < hd.nameCount && !bad; ++i) {
            const uint8_t* e = ents.data() + i * 10;
            uint32_t child = Get<uint32_t>(e, 0), parent = Get<uint32_t>(e, 4);
            uint16_t len = Get<uint16_t>(e, 8);
            if (child >= hd.records || len > 255 || off + len > hd.charCount) {
                bad = true;
                break;
            }
            names[i] = {child, parent, chars.get() + off, len};
            off += len;
        }
        if (bad || off != hd.charCount) break;
        st->names.assign(1, std::move(names));
        st->chunks.assign(1, chars);
        ok = true;
    } while (false);
    CloseHandle(h);
    if (debug)
        fwprintf(stderr, L"mft: snapshot load %s %llu ms\n", ok ? L"ok" : L"REJECTED", GetTickCount64() - t0);
    return ok ? st : nullptr;
}

// ---------------------------------------------------------------------------
// Tree
// ---------------------------------------------------------------------------

void BuildTree(const MftState& st, Tree& tree, uint32_t root, ScanProgress& prog) {
    // Group names by parent directory (counting sort), then build the tree
    // breadth-first so every directory's children are one contiguous range.
    auto valid = [&](const MftName& e) {
        return e.parent < st.records && e.child < st.records && e.child != e.parent && st.inUse[e.child] &&
               st.inUse[e.parent] && st.isDir[e.parent];
    };
    std::vector<uint32_t> start(st.records + 1, 0);
    size_t total = 0;
    for (auto& v : st.names)
        for (auto& e : v)
            if (valid(e)) {
                ++start[e.parent + 1];
                ++total;
            }
    for (uint64_t i = 0; i < st.records; ++i) start[i + 1] += start[i];
    std::vector<const MftName*> byParent(total);
    {
        std::vector<uint32_t> pos(start.begin(), start.end() - 1);
        for (auto& v : st.names)
            for (auto& e : v)
                if (valid(e)) byParent[pos[e.parent]++] = &e;
    }
    // Node names point into the state's chunks.
    for (auto& c : st.chunks) tree.keep(c);

    std::vector<uint8_t> visited(st.records, 0);
    std::vector<std::pair<uint32_t, uint32_t>> queue;  // (record, node)
    queue.push_back({kRootRecord, root});
    visited[kRootRecord] = 1;
    uint64_t files = 0, dirs = 0, bytes = 0;
    for (size_t qi = 0; qi < queue.size(); ++qi) {
        auto [rec, node] = queue[qi];
        uint32_t b = start[rec], e = start[rec + 1];
        ++dirs;
        if (b == e) continue;
        uint32_t first = tree.allocNodes(e - b);
        for (uint32_t k = b; k < e; ++k) {
            const MftName& ne = *byParent[k];
            Node& c = tree.at(first + (k - b));
            c.name = ne.name;
            c.nameLen = ne.len;
            c.parent = node;
            c.firstChild = c.childCount = 0;
            c.flags = 0;
            if (st.isDir[ne.child]) {
                c.flags = NF_DIR;
                c.size = 0;
                c.files = 0;
                if (st.isLink[ne.child]) c.flags |= NF_REPARSE;
                if (rec == kRootRecord && IsRecycleName(ne.name, ne.len)) c.flags |= NF_RECYCLE;
                if (!(c.flags & NF_REPARSE) && !visited[ne.child]) {
                    visited[ne.child] = 1;
                    queue.push_back({ne.child, first + (k - b)});
                }
            } else {
                c.size = st.wof[ne.child] ? st.wof[ne.child] : st.size[ne.child];  // WOF: compressed stream holds the data
                c.files = 1;
                bytes += c.size;
                ++files;
            }
        }
        Node& dn = tree.at(node);
        dn.firstChild = first;
        dn.childCount = e - b;
    }
    prog.files = files;
    prog.dirs = dirs;
    prog.bytes = bytes;
}

void ResetProgress(ScanProgress& prog) {
    prog.usedMft = false;
    prog.mode = SCAN_WALK;
    prog.phaseTotal = 0;
    prog.phaseDone = 0;
}

}  // namespace

bool SaveMftSnapshot(const MftState& st) {
    if (!st.journalId || SnapshotsDisabled()) return false;
    std::wstring dir = SnapshotDir(), path = SnapshotPath(st.serial);
    if (dir.empty() || path.empty()) return false;
    CreateDirectoryW(dir.c_str(), nullptr);
    DeleteStaleTemps(path);
    // Unique temp name: another instance may be saving the same volume.
    wchar_t suffix[32];
    swprintf(suffix, 32, L".%lu.tmp", GetCurrentProcessId());
    std::wstring tmp = path + suffix;
    // The snapshot lists every file name on the volume, including ones only an
    // administrator may see: readable by SYSTEM and Administrators only (the
    // DACL moves with the file on rename).
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
    ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1,
                                                         &sa.lpSecurityDescriptor, nullptr);
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, sa.lpSecurityDescriptor ? &sa : nullptr, CREATE_ALWAYS,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (sa.lpSecurityDescriptor) LocalFree(sa.lpSecurityDescriptor);
    if (h == INVALID_HANDLE_VALUE) return false;
    SnapHeader hd{};
    memcpy(hd.magic, kSnapMagic, 8);
    hd.version = kSnapVersion;
    hd.recSize = st.recSize;
    hd.serial = st.serial;
    hd.records = st.records;
    hd.journalId = st.journalId;
    hd.usn = st.usn;
    hd.mftStartLcn = st.mftStartLcn;
    hd.totalClusters = st.totalClusters;
    hd.openCount = st.open.size();
    hd.extCount = st.exts.size();
    for (uint64_t r = 0; r < st.records; ++r) hd.wofCount += st.wof[r] != 0;
    for (auto& v : st.names) {
        hd.nameCount += v.size();
        for (auto& e : v) hd.charCount += e.len;
    }
    FileOut out(h);
    out.put(&hd, sizeof(hd));
    out.put(st.inUse.data(), st.records);
    out.put(st.isDir.data(), st.records);
    out.put(st.isLink.data(), st.records);
    out.put(st.size.data(), st.records * 8);
    for (uint64_t r = 0; r < st.records; ++r)
        if (st.wof[r]) {
            uint8_t e[12];
            uint32_t r32 = (uint32_t)r;
            memcpy(e, &r32, 4);
            memcpy(e + 4, &st.wof[r], 8);
            out.put(e, 12);
        }
    out.put(st.open.data(), st.open.size() * 4);
    out.put(st.exts.data(), st.exts.size() * 8);
    for (auto& v : st.names)
        for (auto& n : v) {
            uint8_t e[10];
            memcpy(e, &n.child, 4);
            memcpy(e + 4, &n.parent, 4);
            memcpy(e + 8, &n.len, 2);
            out.put(e, 10);
        }
    for (auto& v : st.names)
        for (auto& n : v) out.put(n.name, n.len * sizeof(wchar_t));
    bool ok = out.finish();
    CloseHandle(h);
    // Rename only a complete file: a reader never sees a torn snapshot.
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

bool QueryUsnJournal(wchar_t letter, uint64_t& journalId, int64_t& nextUsn) {
    HANDLE vol = OpenVolume(letter);
    if (vol == INVALID_HANDLE_VALUE) return false;
    USN_JOURNAL_DATA_V0 jd{};
    DWORD got = 0;
    bool ok = DeviceIoControl(vol, FSCTL_QUERY_USN_JOURNAL, nullptr, 0, &jd, sizeof(jd), &got, nullptr) != 0;
    CloseHandle(vol);
    if (!ok || !jd.UsnJournalID) return false;
    journalId = jd.UsnJournalID;
    nextUsn = jd.NextUsn;
    return true;
}

bool ScanMft(Tree& tree, uint32_t root, ScanProgress& prog, int threads, const ScanOptions& opt,
             std::shared_ptr<MftState>& out, bool& save) {
    save = false;
    const std::wstring& rp = tree.rootPath;
    if (root != 0 || rp.size() != 3 || rp[1] != L':' || rp[2] != L'\\') return false;
    const bool debug = _wgetenv(L"MFT_DEBUG") != nullptr;
    wchar_t fs[MAX_PATH + 1] = {};
    if (!GetVolumeInformationW(rp.c_str(), nullptr, 0, nullptr, nullptr, nullptr, fs, MAX_PATH) ||
        wcscmp(fs, L"NTFS") != 0) {
        if (debug) fwprintf(stderr, L"mft: not used: %s is %s\n", rp.c_str(), fs[0] ? fs : L"not readable as NTFS");
        return false;
    }
    const bool snapOff = SnapshotsDisabled();
    HANDLE vol = OpenVolume(rp[0]);
    if (vol == INVALID_HANDLE_VALUE) {  // typically: not elevated
        if (debug) fwprintf(stderr, L"mft: not used: cannot open the volume (error %lu)\n", GetLastError());
        return false;
    }
    // Journal position first: whatever changes while the $MFT is read is
    // replayed by the next update.
    VolInfo vi;
    bool haveVi = QueryVolInfo(vol, vi);

    std::shared_ptr<MftState> st;
    bool changed = true, incremental = false, kept = false;
    if (haveVi && vi.journal && opt.useSnapshot) {
        st = opt.state ? *opt.state : nullptr;
        if (st && !SameVolume(*st, vi)) st = nullptr;
        kept = st != nullptr;
        if (!st && !snapOff) st = LoadSnapshot(vi, debug);
        if (st) {
            prog.usedMft = true;
            prog.mode = SCAN_INCREMENTAL;
            incremental = UpdateFromJournal(rp[0], vol, vi, *st, prog, threads, changed, debug);
            if (!incremental) {
                st = nullptr;
                ResetProgress(prog);
            }
        }
    } else if (debug) {
        fwprintf(stderr, L"mft: %s\n", !haveVi ? L"no NTFS volume data" : !vi.journal ? L"no USN journal" : L"snapshot not used");
    }
    if (!st) {
        if (prog.cancel) {
            CloseHandle(vol);
            return false;
        }
        st = std::make_shared<MftState>();
        prog.usedMft = true;
        prog.mode = SCAN_MFT;
        bool read = !MftViaNtfsForced() && ReadWholeMft(rp[0], *st, prog, threads, debug);
        if (!read && !prog.cancel) {
            // Raw reads refused (or a layout the raw reader skips): ask NTFS for each record.
            if (debug) fwprintf(stderr, L"mft: reading the records through NTFS instead\n");
            st = std::make_shared<MftState>();
            prog.phaseTotal = 0;
            prog.phaseDone = 0;
            read = ReadMftViaNtfs(rp[0], *st, prog, threads, debug);
        }
        if (!read) {
            CloseHandle(vol);
            ResetProgress(prog);
            return false;
        }
        bool sameVolume = haveVi && vi.recSize == st->recSize;
        st->serial = vi.serial;
        st->mftStartLcn = vi.mftStartLcn;
        st->totalClusters = vi.totalClusters;
        st->journalId = sameVolume && vi.journal ? vi.journalId : 0;
        st->usn = vi.nextUsn;
        if (st->journalId) {
            // Files open since before the read: the journal history up to the
            // state's position tells which ones have not been closed.
            ULONGLONG tj = GetTickCount64();
            size_t entries = 0;
            if (!ReadJournal(vol, vi.journalId, vi.firstUsn, vi.nextUsn, nullptr, st->open, SIZE_MAX, entries))
                st->open.clear();
            st->open.erase(std::remove_if(st->open.begin(), st->open.end(),
                                          [&](uint32_t r) { return r >= st->records || !st->inUse[r]; }),
                           st->open.end());
            if (debug)
                fwprintf(stderr, L"mft: journal history %llu ms (%zu entries), %zu open files\n",
                         GetTickCount64() - tj, entries, st->open.size());
        }
    }
    CloseHandle(vol);
    if (prog.cancel) {
        ResetProgress(prog);
        return false;
    }
    ULONGLONG t = GetTickCount64();
    // "Unchanged" is relative to the state the update started from; only the
    // kept state is known to match the caller's current tree (not a snapshot file).
    if (incremental && kept && opt.skipUnchanged && !changed) prog.unchanged = true;
    else BuildTree(*st, tree, root, prog);
    if (debug) fwprintf(stderr, L"mft: build %llu ms\n", GetTickCount64() - t);
    prog.journalId = st->journalId;
    prog.journalUsn = st->usn;
    prog.openFiles = st->open.size();
    out = st;
    save = opt.saveSnapshot && !snapOff && st->journalId && changed;
    return true;
}
