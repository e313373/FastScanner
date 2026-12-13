#pragma once
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// Tree storage: one arena of nodes per scanned volume/folder.
// Children of a directory are contiguous [firstChild, firstChild+childCount)
// and always have larger indices than their parent, so subtree sizes can be
// aggregated with a single reverse pass.
// ---------------------------------------------------------------------------

enum NodeFlags : uint16_t {
    NF_DIR = 1,
    NF_COLLAPSED = 2,  // "Hide" folder contents in the chart
    NF_DELETED = 4,
    NF_ERROR = 8,      // directory could not be read
    NF_REPARSE = 16,   // junction / symlink, not followed
    NF_RECYCLE = 32,   // $Recycle.Bin
    NF_FREE = 64,      // pseudo node: free space of a drive
};

struct Node {
    uint64_t size = 0;      // allocated bytes (whole subtree for directories)
    uint32_t files = 0;     // number of files in subtree
    uint32_t parent = 0;
    uint32_t firstChild = 0;
    uint32_t childCount = 0;
    const wchar_t* name = nullptr;
    uint16_t nameLen = 0;
    uint16_t flags = 0;
    bool isDir() const { return flags & NF_DIR; }
};

class Tree {
public:
    static constexpr uint32_t kSegBits = 16;
    static constexpr uint32_t kSegSize = 1u << kSegBits;
    static constexpr uint32_t kMaxSegs = 1u << 14;  // ~1 billion nodes

    Tree();
    ~Tree();
    Tree(const Tree&) = delete;
    Tree& operator=(const Tree&) = delete;

    Node& at(uint32_t i) { return segs_[i >> kSegBits].load(std::memory_order_acquire)[i & (kSegSize - 1)]; }
    const Node& at(uint32_t i) const { return segs_[i >> kSegBits].load(std::memory_order_acquire)[i & (kSegSize - 1)]; }
    uint32_t count() const { return count_.load(); }

    uint32_t allocNodes(uint32_t n);                  // thread safe, returns first index
    const wchar_t* storeName(const wchar_t* s, size_t len);  // thread safe (locks)
    wchar_t* allocNameChunk(size_t chars);            // thread safe, owned by tree

    std::wstring pathOf(uint32_t i) const;            // full path, "C:\dir\file"
    std::wstring nameOf(uint32_t i) const { const Node& n = at(i); return std::wstring(n.name, n.nameLen); }

    // Mark node deleted and subtract its size from all ancestors.
    void removeNode(uint32_t i);

    // Keeps storage alive that node names point into (MFT name chunks shared
    // with the MFT state, which outlives or is updated beside this tree).
    void keep(std::shared_ptr<const void> p);

    std::wstring rootPath;  // e.g. "C:\" or "D:\Games"

private:
    std::atomic<Node*> segs_[kMaxSegs];
    std::atomic<uint32_t> count_{0};
    std::mutex segMutex_;
    std::mutex nameMutex_;
    std::vector<wchar_t*> nameChunks_;
    std::vector<std::shared_ptr<const void>> kept_;
    wchar_t* nameCur_ = nullptr;
    size_t nameLeft_ = 0;
};

// ---------------------------------------------------------------------------
// Parallel scanner
// ---------------------------------------------------------------------------

enum ScanMode : int {
    SCAN_WALK = 0,         // folder walk
    SCAN_MFT = 1,          // whole $MFT read
    SCAN_INCREMENTAL = 2,  // snapshot / kept state updated from the USN journal
};

struct ScanProgress {
    std::atomic<uint64_t> bytes{0};
    std::atomic<uint64_t> files{0};
    std::atomic<uint64_t> dirs{0};
    std::atomic<uint64_t> errors{0};
    std::atomic<uint64_t> phaseTotal{0};  // MFT mode: bytes of $MFT to read
    std::atomic<uint64_t> phaseDone{0};
    std::atomic<bool> usedMft{false};   // result came from the MFT (full or incremental)
    std::atomic<int> mode{SCAN_WALK};  // ScanMode of the result
    std::atomic<bool> unchanged{false};  // ScanOptions::skipUnchanged took effect: tree left empty
    std::atomic<uint64_t> journalId{0};  // USN journal the result is current to (0: none)
    std::atomic<int64_t> journalUsn{0};
    std::atomic<uint64_t> openFiles{0};  // files the journal shows as still open (re-read on every update)
    std::atomic<bool> saved{false};      // the snapshot file was written (after `done`)
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};      // result complete (tree may be used)
    std::atomic<bool> finished{false};  // scan thread's work over, incl. snapshot write after `done`
    std::chrono::steady_clock::time_point doneAt;  // written before `done`
};

// MFT state of a volume: per-record flags/sizes and names. Defined in mft.cpp.
struct MftState;

struct ScanOptions {
    bool allowMft = true;
    bool allowWalk = true;       // false: fail instead of falling back to the folder walk
    bool useSnapshot = true;     // full scan of a drive root may update a kept state / snapshot
                                 // from the USN journal instead of reading the whole $MFT
    bool saveSnapshot = true;    // write the snapshot after an MFT scan that changed the state
    bool skipUnchanged = false;  // update of the kept *state: if nothing visible changed, leave the
                                 // tree empty and set progress.unchanged (live update; the caller
                                 // must be showing the tree built from that state)
    // In/out: MFT state kept in memory between scans of the same drive root.
    std::shared_ptr<MftState>* state = nullptr;
};

// Scans the directory `tree.pathOf(root)` into `tree`, replacing previous
// children of `root`. Blocks until finished (or cancelled). Afterwards sizes
// of `root` and all its ancestors are up to date.
// A full scan of an NTFS drive root tries the MFT reader first when allowMft.
// Snapshot writing happens after `progress.done`, before `progress.finished`.
void ScanInto(Tree& tree, uint32_t root, ScanProgress& progress, int threads, const ScanOptions& opt = {});

// Creates a tree for a path (drive root or folder) with node 0 as root.
std::unique_ptr<Tree> NewTree(const std::wstring& path);

// Enables SeBackupPrivilege (when running as admin) so ACL-protected folders
// can be listed too.
void EnableBackupPrivilege();

int DefaultThreadCount();

// Junctions / mount points / symlinks / ProjFS roots are not followed while
// scanning (enumerating a ProjFS root would trigger provider callbacks).
inline bool IsLinkTag(unsigned long tag) {
    return tag == 0xA0000003UL || tag == 0xA000000CUL || tag == 0x9000001CUL;
}

// Reads the NTFS master file table of a drive root directly (needs admin).
// Appends nodes under `root` and returns true; returns false without touching
// the tree when the volume can't be read that way (no rights, not NTFS...).
// With opt.useSnapshot it first tries to bring a kept state (*opt.state) or the
// snapshot file up to date from the USN journal; any problem there silently
// means a whole $MFT read. `state` receives the resulting state, `save` tells
// whether it should be written with SaveMftSnapshot.
bool ScanMft(Tree& tree, uint32_t root, ScanProgress& progress, int threads, const ScanOptions& opt,
             std::shared_ptr<MftState>& state, bool& save);

// Writes %LOCALAPPDATA%\FastScanner\<volume serial>.snap (temp file + rename).
bool SaveMftSnapshot(const MftState& state);  // true if written

// Current USN journal of a drive ("C:\"), false if it has none / not readable.
// Cheap: one FSCTL_QUERY_USN_JOURNAL.
bool QueryUsnJournal(wchar_t letter, uint64_t& journalId, int64_t& nextUsn);
