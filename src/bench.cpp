// Console benchmark: bench.exe <path> [threads] [nomft|full]
//   nomft: folder walk only; full: whole $MFT read, ignoring the snapshot
//   (a fresh snapshot is still written). FASTSCANNER_NO_SNAPSHOT=1: neither
//   read nor write snapshots. BENCH_CANCEL=<ms>: cancel the scan after <ms>
//   and print the process handle count before and after it.
#include <chrono>
#include <cstdio>
#include <cwchar>
#include <thread>

#include "scanner.h"

int wmain(int argc, wchar_t** argv) {
    if (argc < 2) {
        wprintf(L"usage: bench <path> [threads] [nomft|full]\n");
        return 1;
    }
    EnableBackupPrivilege();
    int threads = argc > 2 && _wtoi(argv[2]) > 0 ? _wtoi(argv[2]) : DefaultThreadCount();
    auto tree = NewTree(argv[1]);
    ScanProgress prog;
    ScanOptions opt;
    if (argc > 3 && wcscmp(argv[3], L"nomft") == 0) opt.allowMft = false;
    if (argc > 3 && wcscmp(argv[3], L"full") == 0) opt.useSnapshot = false;
    const wchar_t* cancelMs = _wgetenv(L"BENCH_CANCEL");
    DWORD handlesBefore = 0, handlesAfter = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handlesBefore);
    std::thread canceller;
    if (cancelMs)
        canceller = std::thread([&prog, ms = _wtoi(cancelMs)] {
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            prog.cancel = true;
        });
    auto t0 = std::chrono::steady_clock::now();
    ScanInto(*tree, 0, prog, threads, opt);
    if (canceller.joinable()) {
        canceller.join();
        GetProcessHandleCount(GetCurrentProcess(), &handlesAfter);
        wprintf(L"cancelled after %sms: handles before=%lu after=%lu\n", cancelMs, handlesBefore, handlesAfter);
    }
    // Time to the result; the snapshot write after it is reported separately.
    double sec = std::chrono::duration<double>(prog.doneAt - t0).count();
    double total = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const Node& r = tree->at(0);
    static const wchar_t* kModes[] = {L"dir-walk", L"MFT", L"MFT-incremental"};
    int mode = prog.mode.load();
    if (mode < 0 || mode > 2) mode = 0;
    if (mode == SCAN_INCREMENTAL) wprintf(L"[%s records=%llu] ", kModes[mode], prog.phaseTotal.load());
    else wprintf(L"[%s mft=%.0fMB] ", kModes[mode], prog.phaseTotal / 1048576.0);
    wprintf(L"path=%s threads=%d time=%.3fs nodes=%u files=%u dirs=%llu errors=%llu allocated=%llu (%.2f GB)\n",
            argv[1], threads, sec, tree->count(), r.files, prog.dirs.load(), prog.errors.load(), r.size,
            r.size / 1073741824.0);
    if (total - sec > 0.0005) wprintf(L"snapshot write after the result: %.3fs\n", total - sec);
    if (_wgetenv(L"BENCH_TOP")) {  // top-level breakdown for comparing scan modes
        for (uint32_t k = 0; k < r.childCount && k < 25; ++k) {
            const Node& c = tree->at(r.firstChild + k);
            wprintf(L"  %14llu  %.*s\n", c.size, (int)c.nameLen, c.name);
        }
    }
    if (const wchar_t* list = _wgetenv(L"BENCH_LIST")) {  // "size<TAB>path" of every file, UTF-8
        FILE* f = _wfopen(list, L"w, ccs=UTF-8");
        for (uint32_t i = 1; f && i < tree->count(); ++i) {
            const Node& n = tree->at(i);
            if (!n.isDir()) fwprintf(f, L"%llu\t%s\n", n.size, tree->pathOf(i).c_str());
        }
        if (f) fclose(f);
    }
    // Integrity check: parent links, sort order, aggregated sizes.
    uint64_t bad = 0;
    for (uint32_t i = 1; i < tree->count(); ++i) {
        const Node& n = tree->at(i);
        const Node& p = tree->at(n.parent);
        if (i < p.firstChild || i >= p.firstChild + p.childCount) ++bad;
        if (i > p.firstChild && tree->at(i - 1).size < n.size) ++bad;
        if (n.childCount) {
            uint64_t s = 0;
            for (uint32_t k = 0; k < n.childCount; ++k) s += tree->at(n.firstChild + k).size;
            if (s != n.size) ++bad;
        }
    }
    wprintf(L"integrity problems: %llu\n", bad);
    return 0;
}
