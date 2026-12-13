#include "scanner.h"

#include <winternl.h>

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>

// ---------------------------------------------------------------------------
// ntdll directory enumeration
// ---------------------------------------------------------------------------

namespace {

struct FILE_FULL_DIR_INFORMATION_ {
    ULONG NextEntryOffset;
    ULONG FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    ULONG FileAttributes;
    ULONG FileNameLength;
    ULONG EaSize;  // holds the reparse tag for reparse points
    WCHAR FileName[1];
};

constexpr int kFileFullDirectoryInformation = 2;
constexpr NTSTATUS kStatusNoMoreFiles = (NTSTATUS)0x80000006L;

using NtQueryDirectoryFile_t = NTSTATUS(NTAPI*)(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG,
                                                 int, BOOLEAN, PUNICODE_STRING, BOOLEAN);

NtQueryDirectoryFile_t NtQueryDirectoryFileFn() {
    static NtQueryDirectoryFile_t fn =
        (NtQueryDirectoryFile_t)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryDirectoryFile");
    return fn;
}

std::wstring LongPath(const std::wstring& p) {
    if (p.rfind(L"\\\\?\\", 0) == 0) return p;
    if (p.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

std::wstring JoinPath(const std::wstring& dir, const wchar_t* name, size_t len) {
    std::wstring r;
    r.reserve(dir.size() + len + 1);
    r = dir;
    if (r.empty() || r.back() != L'\\') r.push_back(L'\\');
    r.append(name, len);
    return r;
}

bool IsRecycleName(const wchar_t* s, size_t len) {
    // "$Recycle.Bin", "RECYCLER", "RECYCLED"
    if (len >= 8 && _wcsnicmp(s, L"$Recycle", 8) == 0) return true;
    if (len >= 6 && _wcsnicmp(s, L"RECYCL", 6) == 0) return true;
    return false;
}

// Per-thread bump allocator for names, chunks are owned by the tree.
struct NameArena {
    Tree* tree = nullptr;
    wchar_t* cur = nullptr;
    size_t left = 0;
    const wchar_t* store(const wchar_t* s, size_t len) {
        if (len > left) {
            size_t n = std::max<size_t>(len, 256 * 1024);
            cur = tree->allocNameChunk(n);
            left = n;
        }
        wchar_t* r = cur;
        memcpy(r, s, len * sizeof(wchar_t));
        cur += len;
        left -= len;
        return r;
    }
};

struct Entry {
    const wchar_t* name;
    uint16_t len;
    uint16_t flags;
    uint64_t size;
};

using NtOpenFile_t = NTSTATUS(NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, ULONG, ULONG);

NtOpenFile_t NtOpenFileFn() {
    static NtOpenFile_t fn = (NtOpenFile_t)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtOpenFile");
    return fn;
}

// Opens a child directory relative to an already opened parent handle,
// which avoids re-parsing the full path in the kernel for every folder.
HANDLE OpenChildDir(HANDLE parent, const wchar_t* name, size_t len) {
    UNICODE_STRING us;
    us.Buffer = const_cast<wchar_t*>(name);
    us.Length = us.MaximumLength = (USHORT)(len * sizeof(wchar_t));
    OBJECT_ATTRIBUTES oa;
    InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, parent, nullptr);
    IO_STATUS_BLOCK iosb{};
    HANDLE h = nullptr;
    NTSTATUS st = NtOpenFileFn()(&h, FILE_LIST_DIRECTORY | SYNCHRONIZE, &oa, &iosb,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 0x1 /*FILE_DIRECTORY_FILE*/ | 0x20 /*FILE_SYNCHRONOUS_IO_NONALERT*/ |
                                     0x4000 /*FILE_OPEN_FOR_BACKUP_INTENT*/);
    return st < 0 ? INVALID_HANDLE_VALUE : h;
}

// A directory handle shared by the tasks of its child directories: each child
// is opened relative to it by the worker that takes the child task, and the
// last child to be opened closes it.
struct ParentDir {
    HANDLE h;
    std::atomic<uint32_t> refs;
};

struct Task {
    uint32_t node;
    ParentDir* parent;  // open relative to this; nullptr and no h: open by path (scan root)
    const wchar_t* name;
    uint16_t len;
    HANDLE h;  // already opened by the parent's worker (then parent == nullptr), or nullptr
};

// Directories with at least this many subfolders open them in the parent's
// worker instead of in the worker that takes each child. Many workers opening
// siblings under one parent at once contend in some filter stacks: on G:
// (wcifs, FileCrypt) such an open took ~250 us against ~55 us from a single
// thread; C: showed no such difference. Small directories keep opening in the
// taker (thresholds 4 to 256 measured within noise of each other on C: and G:).
constexpr size_t kEagerMinSubdirs = 16;
// Opened children are published in chunks of this size so other workers start
// on them while the parent's worker is still opening the rest. This is what
// made single-thread opening pay off: without it a directory with 20k
// subfolders is a long serial step (unchunked: G: 2.2 s, C: 3.7-4.0 s; chunked:
// G: 1.9-2.0 s, C: equal to opening in the taker). Splitting such a directory
// between 2-3 openers helped C: by ~1 % and cost G: 4-12 %, so it isn't done.
constexpr size_t kEagerChunk = 64;

void ReleaseParent(ParentDir* p) {
    if (p && p->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        CloseHandle(p->h);
        delete p;
    }
}

// Folder walker. Every worker owns a deque: it pushes and pops its own work
// LIFO (depth first, so few parent handles stay open) and steals FIFO from the
// others when empty (old tasks sit near the root, so a steal carries a big
// subtree). Idle workers sleep on one condition variable and are woken one per
// new task; a single shared stack with notify_all made the threads herd.
class ScanJob {
public:
    ScanJob(Tree& t, ScanProgress& p) : tree_(t), prog_(p) {}

    void run(uint32_t root, int threads) {
        rootIsDrive_ = root == 0 && tree_.rootPath.size() <= 3;
        nQueues_ = std::max(threads, 1);
        queues_ = std::make_unique<Queue[]>(nQueues_);
        queues_[0].tasks.push_back({root, nullptr, nullptr, 0, nullptr});
        pending_ = 1;
        queued_ = 1;
        std::vector<std::thread> pool;
        for (int i = 0; i < nQueues_; ++i) pool.emplace_back([this, i] { worker(i); });
        for (auto& th : pool) th.join();
    }

private:
    struct alignas(64) Queue {
        SRWLOCK lock = SRWLOCK_INIT;
        std::deque<Task> tasks;
    };

    bool popOwn(int self, Task& t) {
        Queue& q = queues_[self];
        AcquireSRWLockExclusive(&q.lock);
        bool ok = !q.tasks.empty();
        if (ok) {
            t = q.tasks.back();
            q.tasks.pop_back();
        }
        ReleaseSRWLockExclusive(&q.lock);
        return ok;
    }

    bool steal(int self, Task& t) {
        for (int k = 1; k < nQueues_; ++k) {
            Queue& q = queues_[(self + k) % nQueues_];
            AcquireSRWLockExclusive(&q.lock);
            bool ok = !q.tasks.empty();
            if (ok) {
                t = q.tasks.front();
                q.tasks.pop_front();
            }
            ReleaseSRWLockExclusive(&q.lock);
            if (ok) return true;
        }
        return false;
    }

    // Next task for worker `self`; false once the walk is finished.
    bool take(int self, Task& t) {
        for (;;) {
            if (popOwn(self, t) || steal(self, t)) {
                queued_.fetch_sub(1);
                return true;
            }
            std::unique_lock<std::mutex> lk(sleepM_);
            // Handshake with push() (all seq_cst): either the pusher sees
            // sleepers_ > 0 and notifies under sleepM_, or we see queued_ > 0.
            sleepers_.fetch_add(1);
            cv_.wait(lk, [this] { return queued_.load() > 0 || done_; });
            sleepers_.fetch_sub(1);
            if (done_) return false;
        }
    }

    // selfTakes: the pushing worker will take one of the tasks itself next.
    void push(int self, const std::vector<Task>& newTasks, bool selfTakes = true) {
        size_t k = newTasks.size();
        if (!k) return;
        // Count before publishing: a thief's decrement must never precede it
        // (a wrapped counter would keep sleepers spinning).
        queued_.fetch_add(k);
        Queue& q = queues_[self];
        AcquireSRWLockExclusive(&q.lock);
        for (const auto& t : newTasks) q.tasks.push_back(t);
        ReleaseSRWLockExclusive(&q.lock);
        // Wake one sleeper per task this worker won't take itself.
        size_t wake = std::min<size_t>(selfTakes ? k - 1 : k, sleepers_.load());
        if (wake) {
            std::lock_guard<std::mutex> lk(sleepM_);
            for (size_t i = 0; i < wake; ++i) cv_.notify_one();
        }
    }

    void worker(int self) {
        NameArena names{&tree_};
        std::vector<uint8_t> buf(256 * 1024);
        std::vector<Entry> entries;
        std::vector<Task> newTasks, chunk;
        Task task;
        while (take(self, task)) {
            newTasks.clear();
            if (!prog_.cancel.load(std::memory_order_relaxed))
                processDir(self, task, names, buf, entries, newTasks, chunk);
            else if (task.h)
                CloseHandle(task.h);
            else
                ReleaseParent(task.parent);
            // Children are counted before the finished task is removed, so
            // pending_ reaches 0 only when nothing is queued or running.
            pending_.fetch_add(newTasks.size());
            push(self, newTasks);
            if (pending_.fetch_sub(1) == 1) {
                std::lock_guard<std::mutex> lk(sleepM_);
                done_ = true;
                cv_.notify_all();
            }
        }
    }

    HANDLE openDir(const Task& task) {
        if (task.h) return task.h;
        if (!task.parent)
            return CreateFileW(LongPath(tree_.pathOf(task.node)).c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        HANDLE h = OpenChildDir(task.parent->h, task.name, task.len);
        ReleaseParent(task.parent);
        return h;
    }

    void processDir(int self, const Task& task, NameArena& names, std::vector<uint8_t>& buf,
                    std::vector<Entry>& entries, std::vector<Task>& newTasks, std::vector<Task>& chunk) {
        Node& dir = tree_.at(task.node);
        HANDLE h = openDir(task);
        if (h == INVALID_HANDLE_VALUE) {
            dir.flags |= NF_ERROR;
            prog_.errors.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        entries.clear();
        bool first = true;
        bool isRoot = task.node == 0 && rootIsDrive_;
        uint64_t bytes = 0, files = 0;
        auto query = NtQueryDirectoryFileFn();
        for (;;) {
            IO_STATUS_BLOCK iosb{};
            NTSTATUS st = query(h, nullptr, nullptr, nullptr, &iosb, buf.data(), (ULONG)buf.size(),
                                kFileFullDirectoryInformation, FALSE, nullptr, first ? TRUE : FALSE);
            first = false;
            if (st == kStatusNoMoreFiles) break;
            if (st < 0) {
                if (entries.empty()) {
                    dir.flags |= NF_ERROR;
                    prog_.errors.fetch_add(1, std::memory_order_relaxed);
                }
                break;
            }
            auto* p = (const uint8_t*)buf.data();
            for (;;) {
                auto* fi = (const FILE_FULL_DIR_INFORMATION_*)p;
                size_t len = fi->FileNameLength / sizeof(WCHAR);
                const wchar_t* nm = fi->FileName;
                bool dot = (len == 1 && nm[0] == L'.') || (len == 2 && nm[0] == L'.' && nm[1] == L'.');
                if (!dot) {
                    Entry e;
                    e.name = names.store(nm, len);
                    e.len = (uint16_t)std::min<size_t>(len, 0xFFFF);
                    e.flags = 0;
                    e.size = 0;
                    if (fi->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                        e.flags |= NF_DIR;
                        // Only real links are skipped; cloud folders (OneDrive) etc. are followed.
                        if ((fi->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && IsLinkTag(fi->EaSize))
                            e.flags |= NF_REPARSE;
                        if (isRoot && IsRecycleName(nm, len)) e.flags |= NF_RECYCLE;
                    } else {
                        e.size = (uint64_t)fi->AllocationSize.QuadPart;
                        bytes += e.size;
                        ++files;
                    }
                    entries.push_back(e);
                }
                if (!fi->NextEntryOffset) break;
                p += fi->NextEntryOffset;
            }
        }
        prog_.bytes.fetch_add(bytes, std::memory_order_relaxed);
        prog_.files.fetch_add(files, std::memory_order_relaxed);
        prog_.dirs.fetch_add(1, std::memory_order_relaxed);

        uint32_t n = (uint32_t)entries.size();
        if (!n) {
            CloseHandle(h);
            return;
        }
        uint32_t firstIdx = tree_.allocNodes(n);
        for (uint32_t i = 0; i < n; ++i) {
            const Entry& e = entries[i];
            Node& c = tree_.at(firstIdx + i);
            c.name = e.name;
            c.nameLen = e.len;
            c.flags = e.flags;
            c.parent = task.node;
            c.size = e.size;
            c.files = (e.flags & NF_DIR) ? 0 : 1;
            c.firstChild = 0;
            c.childCount = 0;
            if ((e.flags & NF_DIR) && !(e.flags & NF_REPARSE))
                newTasks.push_back({firstIdx + i, nullptr, e.name, e.len, nullptr});
        }
        dir.firstChild = firstIdx;
        dir.childCount = n;
        size_t nd = newTasks.size();
        if (nd >= kEagerMinSubdirs) {
            openChildren(self, h, newTasks, chunk);
        } else if (nd == 0) {
            CloseHandle(h);
        } else {
            // The handle now belongs to the child tasks; whoever takes one opens
            // that child relative to it (open failures mark the child NF_ERROR).
            auto* pd = new ParentDir{h, {}};
            pd->refs.store((uint32_t)nd, std::memory_order_relaxed);
            for (auto& t : newTasks) t.parent = pd;
        }
    }

    // Opens every child task's directory here, relative to `h`, and closes `h`.
    // Full chunks are published at once; the rest stay in `tasks` for the
    // caller to push. On cancellation the unopened rest is dropped.
    void openChildren(int self, HANDLE h, std::vector<Task>& tasks, std::vector<Task>& chunk) {
        size_t out = 0, nd = tasks.size();
        for (size_t i = 0; i < nd; ++i) {
            if (prog_.cancel.load(std::memory_order_relaxed)) break;
            Task t = tasks[i];
            t.h = OpenChildDir(h, t.name, t.len);
            if (t.h == INVALID_HANDLE_VALUE) {
                tree_.at(t.node).flags |= NF_ERROR;
                prog_.errors.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
            tasks[out++] = t;  // out <= i: never overwrites an unread task
            if (out == kEagerChunk && i + 1 < nd) {
                chunk.assign(tasks.begin(), tasks.begin() + out);
                // Counted before publishing, while this task still holds its
                // own pending_ count, so termination can't be signalled early.
                pending_.fetch_add(out);
                push(self, chunk, false);
                out = 0;
            }
        }
        tasks.resize(out);
        CloseHandle(h);
    }

    Tree& tree_;
    ScanProgress& prog_;
    std::unique_ptr<Queue[]> queues_;
    int nQueues_ = 0;
    std::atomic<size_t> pending_{0};  // tasks queued or being processed
    std::atomic<size_t> queued_{0};   // tasks sitting in a deque
    std::atomic<size_t> sleepers_{0};
    std::mutex sleepM_;
    std::condition_variable cv_;
    bool done_ = false;  // guarded by sleepM_
    bool rootIsDrive_ = false;
};

}  // namespace

// ---------------------------------------------------------------------------
// Tree
// ---------------------------------------------------------------------------

Tree::Tree() {
    for (auto& s : segs_) s.store(nullptr, std::memory_order_relaxed);
}

Tree::~Tree() {
    for (auto& s : segs_) delete[] s.load();
    for (auto* c : nameChunks_) delete[] c;
}

uint32_t Tree::allocNodes(uint32_t n) {
    uint32_t first = count_.fetch_add(n);
    uint32_t last = first + n - 1;
    for (uint32_t s = first >> kSegBits; s <= (last >> kSegBits); ++s) {
        if (!segs_[s].load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(segMutex_);
            if (!segs_[s].load(std::memory_order_relaxed)) segs_[s].store(new Node[kSegSize], std::memory_order_release);
        }
    }
    return first;
}

wchar_t* Tree::allocNameChunk(size_t chars) {
    wchar_t* c = new wchar_t[chars];
    std::lock_guard<std::mutex> lk(nameMutex_);
    nameChunks_.push_back(c);
    return c;
}

const wchar_t* Tree::storeName(const wchar_t* s, size_t len) {
    std::lock_guard<std::mutex> lk(nameMutex_);
    if (len > nameLeft_) {
        size_t n = std::max<size_t>(len, 4096);
        nameCur_ = new wchar_t[n];
        nameChunks_.push_back(nameCur_);
        nameLeft_ = n;
    }
    wchar_t* r = nameCur_;
    memcpy(r, s, len * sizeof(wchar_t));
    nameCur_ += len;
    nameLeft_ -= len;
    return r;
}

void Tree::keep(std::shared_ptr<const void> p) {
    std::lock_guard<std::mutex> lk(nameMutex_);
    kept_.push_back(std::move(p));
}

std::wstring Tree::pathOf(uint32_t i) const {
    std::vector<uint32_t> chain;
    while (i != 0) {
        chain.push_back(i);
        i = at(i).parent;
    }
    std::wstring r = rootPath;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        if (r.empty() || r.back() != L'\\') r.push_back(L'\\');
        const Node& n = at(*it);
        r.append(n.name, n.nameLen);
    }
    return r;
}

void Tree::removeNode(uint32_t i) {
    Node& n = at(i);
    if (n.flags & NF_DELETED) return;
    n.flags |= NF_DELETED;
    uint64_t sz = n.size;
    uint32_t fl = n.files;
    while (i != 0) {
        i = at(i).parent;
        at(i).size -= sz;
        at(i).files -= fl;
    }
}

std::unique_ptr<Tree> NewTree(const std::wstring& path) {
    auto t = std::make_unique<Tree>();
    t->rootPath = path;
    uint32_t r = t->allocNodes(1);
    Node& n = t->at(r);
    n.name = t->storeName(path.c_str(), path.size());
    n.nameLen = (uint16_t)path.size();
    n.flags = NF_DIR;
    return t;
}

// ---------------------------------------------------------------------------
// Scan
// ---------------------------------------------------------------------------

namespace {

// Sorts the child range of every directory created by a scan (plus `root`)
// by size, largest first, and repairs parent links of moved directories.
void SortChildren(Tree& tree, uint32_t root, uint32_t start, uint32_t end) {
    // Collect ranges first: sorting moves nodes, but a range descriptor
    // (firstChild, childCount) travels with its directory node.
    std::vector<std::pair<uint32_t, uint32_t>> ranges;
    auto addRange = [&](uint32_t d) {
        const Node& dn = tree.at(d);
        if (dn.childCount > 1) ranges.push_back({dn.firstChild, dn.childCount});
    };
    addRange(root);
    for (uint32_t i = start; i < end; ++i) addRange(i);
    // Both phases run on all cores: ranges are disjoint, and in phase 2 each
    // child's parent field is written only by its own directory.
    int nThreads = end - start < 50000 ? 1 : (int)std::clamp<unsigned>(std::thread::hardware_concurrency(), 1, 32);
    auto parallel = [&](size_t count, size_t batch, auto&& body) {
        std::atomic<size_t> next{0};
        auto work = [&] {
            for (size_t b; (b = next.fetch_add(batch)) < count;) body(b, std::min(count, b + batch));
        };
        std::vector<std::thread> pool;
        for (int t = 1; t < nThreads; ++t) pool.emplace_back(work);
        work();
        for (auto& th : pool) th.join();
    };
    // Phase 1: sort ranges.
    parallel(ranges.size(), 512, [&](size_t b, size_t e) {
        std::vector<Node> tmp;
        for (size_t r = b; r < e; ++r) {
            auto [f, n] = ranges[r];
            tmp.resize(n);
            for (uint32_t k = 0; k < n; ++k) tmp[k] = tree.at(f + k);
            std::sort(tmp.begin(), tmp.end(), [](const Node& x, const Node& y) { return x.size > y.size; });
            for (uint32_t k = 0; k < n; ++k) tree.at(f + k) = tmp[k];
        }
    });
    // Phase 2: every directory re-announces itself as parent of its children.
    auto fix = [&](uint32_t d) {
        const Node& dn = tree.at(d);
        for (uint32_t k = 0; k < dn.childCount; ++k) tree.at(dn.firstChild + k).parent = d;
    };
    fix(root);
    parallel(end - start, 16384, [&](size_t b, size_t e) {
        for (size_t i = start + b; i < start + e; ++i)
            if (tree.at((uint32_t)i).childCount) fix((uint32_t)i);
    });
}

}  // namespace

void ScanInto(Tree& tree, uint32_t root, ScanProgress& progress, int threads, const ScanOptions& opt) {
    // Detach old content of `root` from ancestors.
    {
        Node& r = tree.at(root);
        uint64_t sz = r.size;
        uint32_t fl = r.files;
        for (uint32_t i = root; i != 0;) {
            i = tree.at(i).parent;
            tree.at(i).size -= sz;
            tree.at(i).files -= fl;
        }
        r.size = 0;
        r.files = 0;
        r.childCount = 0;
        r.firstChild = 0;
        r.flags &= ~NF_ERROR;
    }
    uint32_t start = tree.count();
    std::shared_ptr<MftState> state;
    bool save = false;
    bool mft = opt.allowMft && ScanMft(tree, root, progress, threads, opt, state, save);
    // A kept state is only worth keeping if it produced this result.
    if (opt.state && opt.allowMft && root == 0) *opt.state = mft ? state : nullptr;
    if (!mft && !progress.cancel && opt.allowWalk) {
        ScanJob job(tree, progress);
        job.run(root, threads);
    }
    uint32_t end = tree.count();
    ULONGLONG tPost = GetTickCount64();

    // Aggregate the freshly created range (children always follow parents).
    for (uint32_t i = end; i-- > start;) {
        Node& n = tree.at(i);
        Node& p = tree.at(n.parent);
        p.size += n.size;
        p.files += n.files;
    }
    // Propagate the new total of `root` to its ancestors.
    Node& r = tree.at(root);
    for (uint32_t i = root; i != 0;) {
        i = tree.at(i).parent;
        tree.at(i).size += r.size;
        tree.at(i).files += r.files;
    }
    SortChildren(tree, root, start, end);
    const bool debug = _wgetenv(L"MFT_DEBUG") != nullptr;
    if (debug) fwprintf(stderr, L"post-process (sizes + sort): %llu ms\n", GetTickCount64() - tPost);
    progress.doneAt = std::chrono::steady_clock::now();
    progress.done = true;
    // The result is out; writing the snapshot doesn't delay it.
    if (save && state) {
        ULONGLONG t = GetTickCount64();
        progress.saved = SaveMftSnapshot(*state);
        if (debug) fwprintf(stderr, L"snapshot save: %llu ms\n", GetTickCount64() - t);
    }
    progress.finished = true;
}

void EnableBackupPrivilege() {
    HANDLE tok;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &tok)) return;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    if (LookupPrivilegeValueW(nullptr, SE_BACKUP_NAME, &tp.Privileges[0].Luid))
        AdjustTokenPrivileges(tok, FALSE, &tp, sizeof(tp), nullptr, nullptr);
    CloseHandle(tok);
}

// Folder walk (nomft, hybrid opening), i5-13600KF (6P+8E, 20 logical), warm
// cache, seconds, best / median of interleaved runs (8 and 12: 20 runs on C:,
// 10 on G:; 16: 5 runs; 4 and 20: best of 3). Disks are shared with other
// activity, single runs vary by 10-30%:
//   threads   4     8            12           16           20
//   C:       5.38  3.17 / 3.38  3.09 / 3.29  3.13 / 3.59  3.63   (1.73M nodes)
//   G:       2.96  2.01 / 2.05  1.87 / 1.89  1.92 / 1.94  2.08   (0.67M nodes)
//   D:        -    .065 / .066  .055 / .057  .049 / .050   -     (0.06M nodes)
// Directory opens are kernel/filter-driver bound and stop scaling around 8-16
// threads. 8, 12 and 16 are within noise on C:, 12 is best on G:. The MFT
// reader uses the same count: on C: 12 was as fast as 20 (2.82 s both, 8:
// 2.94 s); on G: only 8 vs 20 was measured (5.76 vs 5.65 s), 12 was not.
int DefaultThreadCount() {
    unsigned hc = std::thread::hardware_concurrency();
    if (!hc) hc = 4;
    return (int)std::clamp<unsigned>(hc, 4, 12);
}
