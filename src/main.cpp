// Fast Scanner — disk usage sunburst chart (Win32 + Direct2D).
#include <windows.h>
#include <windowsx.h>
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwchar>
#include <string>
#include <vector>

#include "scanner.h"
#include "strings.h"

using Microsoft::WRL::ComPtr;

namespace {

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

constexpr double kPi = 3.14159265358979323846;

double Now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::wstring FormatSize(uint64_t b) {
    const auto& u = S().units;
    double v = (double)b;
    int i = 0;
    while (v >= 1024.0 && i < 4) {
        v /= 1024.0;
        ++i;
    }
    wchar_t buf[64];
    if (i == 0) swprintf(buf, 64, L"%llu %s", b, u[0]);
    else swprintf(buf, 64, v >= 100 ? L"%.0f %s" : (v >= 10 ? L"%.1f %s" : L"%.2f %s"), v, u[i]);
    return buf;
}

std::wstring FormatCount(uint64_t n) {
    std::wstring s = std::to_wstring(n);
    for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert((size_t)i, 1, L'\u202F');
    return s;
}

D2D1_COLOR_F Rgb(uint32_t rgb, float a = 1.f) {
    return D2D1::ColorF(((rgb >> 16) & 255) / 255.f, ((rgb >> 8) & 255) / 255.f, (rgb & 255) / 255.f, a);
}

D2D1_COLOR_F Hsl(double h, double s, double l) {
    h = fmod(h, 360.0);
    if (h < 0) h += 360.0;
    double c = (1 - fabs(2 * l - 1)) * s;
    double x = c * (1 - fabs(fmod(h / 60.0, 2) - 1));
    double m = l - c / 2;
    double r = 0, g = 0, b = 0;
    if (h < 60) r = c, g = x;
    else if (h < 120) r = x, g = c;
    else if (h < 180) g = c, b = x;
    else if (h < 240) g = x, b = c;
    else if (h < 300) r = x, b = c;
    else r = c, b = x;
    return D2D1::ColorF((float)(r + m), (float)(g + m), (float)(b + m));
}

// Theme
const uint32_t kBg = 0x1E1F22;
const uint32_t kPanel = 0x2B2D31;
const uint32_t kPanelHover = 0x383A40;
const uint32_t kAccent = 0x4C8DFF;
const uint32_t kText = 0xE8E8EA;
const uint32_t kTextDim = 0x9A9CA3;
const uint32_t kFree = 0x4A4E57;
const uint32_t kGroup = 0x5E6068;

// ---------------------------------------------------------------------------
// Model
// ---------------------------------------------------------------------------

struct Drive {
    std::wstring root;   // "C:\" or a folder path
    std::wstring label;  // volume label / folder name
    wchar_t letter = 0;
    bool isFolder = false;
    UINT type = DRIVE_UNKNOWN;
    uint64_t total = 0, free = 0;
    bool inSummary = false;

    enum State { Idle, Scanning, Ready } state = Idle;
    std::unique_ptr<Tree> tree;
    std::unique_ptr<ScanProgress> prog;
    std::thread th;
    uint32_t scanNode = 0;
    uint64_t expectBytes = 0;
    double scanStart = 0, scanSec = 0, fullScanSec = 0;
    bool cancelled = false;

    // Live update: the tree came from the MFT, so the USN journal tells when
    // it is stale; a journal update then builds a new tree in the background
    // (on `th`, the drive stays Ready) that replaces the shown one.
    std::shared_ptr<MftState> mft;  // kept between scans of the drive root
    bool live = false;
    uint64_t journalId = 0;
    int64_t journalUsn = 0;
    bool updating = false;
    bool rebuild = false;  // an update result was discarded: the next one must build a tree
    bool dropUpdate = false;  // a file was deleted meanwhile: the running update's tree is stale
    int liveFails = 0;        // consecutive failed journal queries
    uint64_t openFiles = 0;   // journal says still open: re-read by updates even without new entries
    std::unique_ptr<Tree> upTree;
    std::unique_ptr<ScanProgress> upProg;
    double upStart = 0, lastSave = 0;

    uint64_t used() const { return total > free ? total - free : 0; }
    // Scan progress in [0,1], or -1 when unknown.
    double fraction() const {
        if (!prog) return -1;
        if (uint64_t t = prog->phaseTotal) return std::min(1.0, (double)prog->phaseDone / (double)t);
        if (expectBytes) return std::min(1.0, (double)prog->bytes / (double)expectBytes);
        return -1;
    }
    void refreshSpace() {
        ULARGE_INTEGER avail, tot, fr;
        if (GetDiskFreeSpaceExW(root.c_str(), &avail, &tot, &fr)) {
            total = tot.QuadPart;
            free = fr.QuadPart;
        }
    }
};

struct View {
    int drive = -1;  // -1: summary
    uint32_t node = 0;
    bool operator==(const View& o) const { return drive == o.drive && node == o.node; }
};

// Live updates: journal polled every 2 s, but at most one update per 10 s
// (a rebuild of C: costs ~0.2 s of CPU). F5 and other explicit actions are
// not throttled.
constexpr double kLiveMinInterval = 10.0;
constexpr int kLiveMaxFails = 5;

enum SegKind : uint8_t { SK_NODE, SK_DRIVE, SK_FREE, SK_GROUP };

struct Seg {
    int drive;
    uint32_t node;
    SegKind kind;
    uint8_t depth;
    float a0, a1;
    uint32_t count;  // SK_GROUP: number of objects
    uint64_t bytes;
    D2D1_COLOR_F color;
};

enum ButtonId {
    B_NONE = 0,
    B_BACK,
    B_UP,
    B_RESCAN,
    B_EMPTY,
    B_PROGRAMS,
    B_DEPTH_DEC,
    B_DEPTH_INC,
    B_SUMMARY = 100,
    B_DRIVE = 200,
};

struct Button {
    D2D1_RECT_F rc;
    int id;
    bool enabled;
};

enum MenuId {
    M_ZOOM = 1,
    M_TOGGLE,
    M_RESCAN,
    M_OPEN,
    M_EXPLORER,
    M_COPY,
    M_RECYCLE,
    M_REMOVE,
    M_SUMMARY,
    M_MFT,
    M_FULLRESCAN,
};

// ---------------------------------------------------------------------------
// App
// ---------------------------------------------------------------------------

class App {
public:
    bool init(HINSTANCE inst, int show);

private:
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT, WPARAM, LPARAM);

    // Device
    bool createDevice();
    void discardDevice();
    void paint();

    // Drawing parts
    void drawSidebar(const D2D1_RECT_F& rc);
    void drawToolbar(const D2D1_RECT_F& rc);
    void drawStatus(const D2D1_RECT_F& rc);
    void drawChart(const D2D1_RECT_F& rc);
    void drawProgress(const D2D1_RECT_F& rc, Drive& d);
    void rebuildCache(float w, float h);
    void drawCenter();
    void drawText(const std::wstring& s, IDWriteTextFormat* f, const D2D1_RECT_F& rc, uint32_t color,
                  DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING, float alpha = 1.f);
    void drawButton(const D2D1_RECT_F& rc, int id, const wchar_t* icon, const wchar_t* text, bool enabled,
                    bool active = false);
    ComPtr<ID2D1PathGeometry> segGeometry(float cx, float cy, float r0, float r1, double a0, double a1);
    float ringInner(int depth) const { return r0_ + (depth - 1) * ringW_; }
    float ringOuter(int depth) const { return r0_ + depth * ringW_; }

    // Layout
    void layout();
    void layoutChildren(int di, uint32_t node, int depth, double a0, double span, double scale);
    void addSeg(int di, uint32_t node, SegKind kind, int depth, double a0, double a1, uint64_t bytes,
                uint32_t count = 0);

    // Model ops
    void enumerateDrives();
    void startScan(int di, uint32_t node, bool full = false);  // full: ignore snapshot/journal
    void reap(Drive& d);
    void pollScans();
    bool anyBusy() const;
    void stopWorker(Drive& d);
    void liveTick();
    void startUpdate(int di);
    void finishUpdate(int di);
    void swapTree(int di, std::unique_ptr<Tree> tree);
    void navigate(View v);
    void goBack();
    void goUp();
    bool reachable(const View& v) const;
    void validateViews();
    bool viewReady(const View& v) const;
    std::wstring displayName(int di, uint32_t node) const;
    std::wstring pathOf(int di, uint32_t node) const;

    // Input
    void onMouseMove(float x, float y);
    void onClick(float x, float y);
    void onRightClick(float x, float y, POINT screen);
    int hitButton(float x, float y) const;
    int hitSeg(float x, float y) const;
    void nodeMenu(int di, uint32_t node, POINT screen);
    void driveMenu(int di, POINT screen);
    void driveClick(int di);
    void fileOp(int di, uint32_t node, bool recycle);
    void emptyRecycleBin();
    void setDepth(int d);
    void invalidate(bool chart = false) {
        if (chart) cacheDirty_ = true;
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
    void updateTitle();

    HWND hwnd_ = nullptr;
    float dpi_ = 96.f;
    ComPtr<ID2D1Factory> d2d_;
    ComPtr<IDWriteFactory> dw_;
    ComPtr<ID2D1HwndRenderTarget> rt_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1BitmapRenderTarget> cacheRt_;
    ComPtr<IDWriteTextFormat> fUi_, fSmall_, fLabel_, fBig_, fIcon_, fLetter_, fName_;
    ComPtr<IDWriteInlineObject> ellipsis_;

    std::vector<std::unique_ptr<Drive>> drives_;
    View cur_;
    std::vector<View> history_;
    std::vector<Seg> segs_;
    std::vector<Button> buttons_;
    int maxDepth_ = 6;
    bool allowMft_ = true;
    bool cacheDirty_ = true;
    float cacheW_ = 0, cacheH_ = 0;
    D2D1_RECT_F chartRc_{};
    float cx_ = 0, cy_ = 0, R_ = 0, r0_ = 0, ringW_ = 0;
    int hoverSeg_ = -1;
    int hoverBtn_ = B_NONE;
    bool centerHover_ = false;
    bool tracking_ = false;
    // > 0 while a menu / message box / shell dialog runs its modal loop. That
    // loop still dispatches WM_TIMER, and the caller holds node indices of the
    // current tree across it, so live updates must not swap trees meanwhile.
    int modal_ = 0;
    struct ModalScope {
        int& n;
        explicit ModalScope(int& c) : n(c) { ++n; }
        ~ModalScope() { --n; }
    };
    std::wstring lastScanInfo_;
};

App* g_app = nullptr;

// ---------------------------------------------------------------------------
// Init / drives
// ---------------------------------------------------------------------------

void App::enumerateDrives() {
    DWORD mask = GetLogicalDrives();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[4] = {wchar_t(L'A' + i), L':', L'\\', 0};
        UINT type = GetDriveTypeW(root);
        if (type == DRIVE_NO_ROOT_DIR || type == DRIVE_UNKNOWN) continue;
        auto d = std::make_unique<Drive>();
        d->root = root;
        d->letter = root[0];
        d->type = type;
        wchar_t label[MAX_PATH + 1] = {};
        if (type != DRIVE_REMOTE && type != DRIVE_CDROM)
            GetVolumeInformationW(root, label, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0);
        d->label = label;
        d->refreshSpace();
        if (type == DRIVE_CDROM && !d->total) continue;  // empty optical drive
        d->inSummary = type == DRIVE_FIXED;
        drives_.push_back(std::move(d));
    }
}

bool App::init(HINSTANCE inst, int show) {
    g_app = this;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    EnableBackupPrivilege();
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2d_.GetAddressOf()))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(dw_.GetAddressOf()))))
        return false;

    auto mk = [&](ComPtr<IDWriteTextFormat>& f, const wchar_t* family, float size, DWRITE_FONT_WEIGHT w) {
        dw_->CreateTextFormat(family, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size,
                              L"", f.GetAddressOf());
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    };
    mk(fUi_, L"Segoe UI", 13.f, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fSmall_, L"Segoe UI", 11.5f, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fLabel_, L"Segoe UI", 11.f, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fBig_, L"Segoe UI", 20.f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    mk(fIcon_, L"Segoe MDL2 Assets", 14.f, DWRITE_FONT_WEIGHT_NORMAL);
    mk(fLetter_, L"Segoe UI", 18.f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    mk(fName_, L"Segoe UI", 14.f, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    dw_->CreateEllipsisTrimmingSign(fUi_.Get(), ellipsis_.GetAddressOf());
    DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
    for (auto* f : {fUi_.Get(), fSmall_.Get(), fLabel_.Get(), fBig_.Get(), fLetter_.Get(), fName_.Get()})
        f->SetTrimming(&trim, ellipsis_.Get());

    enumerateDrives();

    // Command line: optional initial drive or folder (Explorer context menu).
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring initial;
    if (argc > 1) {
        // Explorer passes "%1" for drives as "C:\" which argv parsing turns
        // into C:" (backslash escapes the quote), so strip stray quotes.
        std::wstring arg = argv[1];
        arg.erase(std::remove(arg.begin(), arg.end(), L'"'), arg.end());
        if (arg.size() == 2 && arg[1] == L':') arg += L'\\';
        wchar_t full[32768];
        if (!arg.empty() && GetFullPathNameW(arg.c_str(), 32768, full, nullptr)) initial = full;
    }
    LocalFree(argv);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"FastScannerWnd";
    RegisterClassExW(&wc);

    UINT sysDpi = GetDpiForSystem();
    int w = MulDiv(1200, sysDpi, 96), h = MulDiv(860, sysDpi, 96);
    RECT wa;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    w = std::min<int>(w, wa.right - wa.left);
    h = std::min<int>(h, wa.bottom - wa.top);
    hwnd_ = CreateWindowExW(0, wc.lpszClassName, S().appTitle, WS_OVERLAPPEDWINDOW,
                            wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - h) / 2, w, h,
                            nullptr, nullptr, inst, nullptr);
    if (!hwnd_) return false;
    dpi_ = (float)GetDpiForWindow(hwnd_);
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd_, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));

    bool started = false;
    if (!initial.empty()) {
        while (initial.size() > 3 && initial.back() == L'\\') initial.pop_back();
        if (initial.size() == 2 && initial[1] == L':') initial += L'\\';
        if (initial.size() == 3 && initial[1] == L':') {
            for (size_t i = 0; i < drives_.size(); ++i)
                if (towupper(drives_[i]->letter) == towupper(initial[0])) {
                    startScan((int)i, 0);
                    cur_ = {(int)i, 0};
                    started = true;
                }
        } else if (DWORD attr = GetFileAttributesW(initial.c_str());
                   attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            auto d = std::make_unique<Drive>();
            d->root = initial;
            d->isFolder = true;
            d->type = DRIVE_UNKNOWN;
            size_t p = initial.find_last_of(L'\\');
            d->label = p == std::wstring::npos ? initial : initial.substr(p + 1);
            d->refreshSpace();
            drives_.push_back(std::move(d));
            int di = (int)drives_.size() - 1;
            startScan(di, 0);
            cur_ = {di, 0};
            started = true;
        }
    }
    if (!started) {
        for (size_t i = 0; i < drives_.size(); ++i)
            if (drives_[i]->type == DRIVE_FIXED) startScan((int)i, 0);
        cur_ = {-1, 0};
    }
    updateTitle();
    SetTimer(hwnd_, 2, 2000, nullptr);  // live update: poll the USN journal of shown drives
    ShowWindow(hwnd_, show);
    UpdateWindow(hwnd_);
    return true;
}

// ---------------------------------------------------------------------------
// Scanning
// ---------------------------------------------------------------------------

void App::startScan(int di, uint32_t node, bool full) {
    Drive& d = *drives_[di];
    if (d.state == Drive::Scanning) return;
    stopWorker(d);
    d.refreshSpace();
    if (node == 0 || !d.tree || d.state != Drive::Ready) {
        // Full rescan: fresh tree, drop views into the old one.
        history_.erase(std::remove_if(history_.begin(), history_.end(), [&](const View& v) { return v.drive == di; }),
                       history_.end());
        if (cur_.drive == di) cur_.node = 0;
        d.tree = NewTree(d.root);
        node = 0;
        d.expectBytes = d.isFolder ? 0 : d.used();
    } else {
        d.expectBytes = d.tree->at(node).size;
    }
    // Segments may reference the replaced tree: drop them until next layout.
    segs_.clear();
    hoverSeg_ = -1;
    R_ = 0;
    d.prog = std::make_unique<ScanProgress>();
    d.state = Drive::Scanning;
    d.scanNode = node;
    d.cancelled = false;
    d.scanStart = Now();
    Drive* dp = &d;
    ScanOptions opt;
    opt.allowMft = allowMft_;
    // A drive root rescan updates the kept MFT state from the journal when it
    // can; a full rescan reads the whole $MFT (and writes a fresh snapshot).
    opt.useSnapshot = !full;
    if (node == 0 && !d.isFolder) opt.state = &d.mft;
    d.th = std::thread([dp, node, opt] { ScanInto(*dp->tree, node, *dp->prog, DefaultThreadCount(), opt); });
    SetTimer(hwnd_, 1, 50, nullptr);
    invalidate(true);
}

bool App::anyBusy() const {
    for (auto& d : drives_)
        if (d->state == Drive::Scanning || d->updating || d->th.joinable()) return true;
    return false;
}

// Joins a finished scan thread (its snapshot write is over).
void App::reap(Drive& d) {
    d.th.join();
    if (d.prog && d.prog->saved) d.lastSave = Now();
}

// Waits for the drive's background thread: a live update is cancelled, a
// finished scan may still be writing its snapshot.
void App::stopWorker(Drive& d) {
    if (!d.th.joinable()) return;
    if (d.updating) d.upProg->cancel = true;
    d.th.join();
    if (d.updating) {
        // The kept state may be ahead of the shown tree now (or dropped).
        d.rebuild = true;
        d.updating = false;
        d.upTree.reset();
        d.upProg.reset();
    }
}

void App::pollScans() {
    bool changed = false;
    for (size_t i = 0; i < drives_.size(); ++i) {
        Drive& d = *drives_[i];
        if (d.updating) {
            // A finished update waits until no modal loop holds node indices.
            if (d.upProg->finished && !modal_) finishUpdate((int)i);
            continue;
        }
        // The thread may still be writing the snapshot after the result is done.
        if (d.state != Drive::Scanning && d.th.joinable() && d.prog && d.prog->finished) reap(d);
        if (d.state != Drive::Scanning || !d.prog->done) continue;
        d.state = Drive::Ready;
        d.cancelled = d.prog->cancel.load();
        d.scanSec = std::chrono::duration<double>(d.prog->doneAt.time_since_epoch()).count() - d.scanStart;
        if (d.scanNode == 0) {
            d.fullScanSec = d.scanSec;
            d.live = !d.isFolder && !d.cancelled && d.prog->usedMft && d.prog->journalId;
            d.journalId = d.prog->journalId;
            d.journalUsn = d.prog->journalUsn;
            d.openFiles = d.prog->openFiles;
            d.upStart = Now();  // first live update no sooner than kLiveMinInterval
            d.liveFails = 0;
            d.rebuild = false;
            // Fast mode turned off meanwhile: the scan thread no longer writes
            // *opt.state after `done`, so the kept state can go.
            if (!allowMft_) d.mft.reset();
        }
        d.refreshSpace();
        wchar_t secs[32];
        swprintf(secs, 32, L"%.2f", d.scanSec);
        const wchar_t* mode = d.prog->mode == SCAN_INCREMENTAL ? S().modeJournal
                              : d.prog->usedMft                 ? S().modeMft
                                                                : S().modeWalk;
        // Mode first so it survives trimming in a narrow status bar.
        lastScanInfo_ = std::wstring(mode) + L":  " + d.tree->pathOf(d.scanNode) + L"  " + secs + L" " + S().sec +
                        L"  ·  " + FormatCount(d.prog->files) + L" " + S().files;
        if (d.prog->errors) lastScanInfo_ += L"  ·  " + FormatCount(d.prog->errors) + L" " + S().errors;
        if (d.cancelled) lastScanInfo_ += L"  ·  " + std::wstring(S().cancelled);
        changed = true;
    }
    if (changed) {
        validateViews();
        updateTitle();
    }
    if (!anyBusy()) KillTimer(hwnd_, 1);
    invalidate(changed);
}

// Every 2 s: shown drives whose tree came from the MFT ask the journal
// whether anything changed (one cheap FSCTL each).
void App::liveTick() {
    if (IsIconic(hwnd_) || modal_ || !allowMft_) return;
    for (size_t i = 0; i < drives_.size(); ++i) {
        Drive& d = *drives_[i];
        // Without a kept state (dropped by a cancelled update) the update
        // starts from the snapshot file.
        if (!d.live || d.state != Drive::Ready || d.updating) continue;
        bool shown = cur_.drive == (int)i || (cur_.drive < 0 && d.inSummary);
        if (!shown) continue;
        if (d.th.joinable()) {
            if (!d.prog || !d.prog->finished) continue;  // still writing the snapshot
            reap(d);
        }
        if (Now() - d.upStart < kLiveMinInterval) continue;
        uint64_t id = 0;
        int64_t next = 0;
        if (!QueryUsnJournal(d.letter, id, next)) {
            // A transient failure (volume busy) shouldn't end live updates.
            if (++d.liveFails >= kLiveMaxFails) d.live = false;
            continue;
        }
        d.liveFails = 0;
        // Open files can grow without journal entries: re-read them anyway.
        if (d.rebuild || d.openFiles || id != d.journalId || next != d.journalUsn) startUpdate((int)i);
    }
}

void App::startUpdate(int di) {
    Drive& d = *drives_[di];
    d.upTree = NewTree(d.root);
    d.upProg = std::make_unique<ScanProgress>();
    d.updating = true;
    d.upStart = Now();
    // Live updates keep the state in memory; the snapshot file is refreshed
    // at most every 5 minutes (~100 bytes per file, 140 MB for C:).
    bool save = Now() - d.lastSave > 300;
    Drive* dp = &d;
    bool skip = !d.rebuild;
    d.th = std::thread([dp, save, skip] {
        ScanOptions opt;
        opt.allowWalk = false;  // no MFT any more: stop following instead of walking every 2 s
        opt.skipUnchanged = skip;
        opt.saveSnapshot = save;
        opt.state = &dp->mft;
        ScanInto(*dp->upTree, 0, *dp->upProg, DefaultThreadCount(), opt);
    });
    SetTimer(hwnd_, 1, 50, nullptr);
}

void App::finishUpdate(int di) {
    Drive& d = *drives_[di];
    d.th.join();
    d.updating = false;
    std::unique_ptr<Tree> tree = std::move(d.upTree);
    std::unique_ptr<ScanProgress> p = std::move(d.upProg);
    if (p->cancel) return;
    if (!p->usedMft) {  // MFT not readable any more
        d.live = false;
        return;
    }
    d.journalId = p->journalId;
    d.journalUsn = p->journalUsn;
    d.openFiles = p->openFiles;
    if (p->saved) d.lastSave = Now();
    if (d.dropUpdate) {
        // Built before a file deletion shown via removeNode: it would bring the
        // deleted item back for a moment. The next update builds a fresh tree.
        d.dropUpdate = false;
        d.rebuild = true;
        return;
    }
    d.rebuild = false;
    if (p->unchanged) return;  // only timestamps etc. changed
    swapTree(di, std::move(tree));
    wchar_t secs[32];
    swprintf(secs, 32, L"%.2f", std::chrono::duration<double>(p->doneAt.time_since_epoch()).count() - d.upStart);
    lastScanInfo_ = std::wstring(S().modeJournal) + L":  " + d.root + L"  " + secs + L" " + S().sec + L"  ·  " +
                    FormatCount(p->files) + L" " + S().files;
    invalidate(true);
}

namespace {

std::vector<std::wstring> PathParts(const Tree& t, uint32_t node) {
    std::vector<std::wstring> parts;
    for (; node != 0 && node < t.count(); node = t.at(node).parent) parts.push_back(t.nameOf(node));
    std::reverse(parts.begin(), parts.end());
    return parts;
}

// Deepest node matching a prefix of `parts`; `exact` if all of them matched.
uint32_t FindPath(const Tree& t, const std::vector<std::wstring>& parts, bool& exact) {
    uint32_t node = 0;
    size_t k = 0;
    for (; k < parts.size(); ++k) {
        const Node& n = t.at(node);
        uint32_t found = 0;
        for (uint32_t c = 0; c < n.childCount && !found; ++c) {
            const Node& ch = t.at(n.firstChild + c);
            if (ch.isDir() && ch.nameLen == parts[k].size() && !(ch.flags & NF_DELETED) &&
                wmemcmp(ch.name, parts[k].data(), ch.nameLen) == 0)
                found = n.firstChild + c;
        }
        if (!found) break;
        node = found;
    }
    exact = k == parts.size();
    return node;
}

}  // namespace

// Replaces a drive's tree with a rebuilt one. Node indices change, so the
// current view, the Back history and hidden folders are carried over by path.
void App::swapTree(int di, std::unique_ptr<Tree> tree) {
    Drive& d = *drives_[di];
    const Tree& old = *d.tree;
    std::vector<std::wstring> curPath;
    if (cur_.drive == di) curPath = PathParts(old, cur_.node);
    std::vector<std::vector<std::wstring>> histPaths(history_.size());
    for (size_t h = 0; h < history_.size(); ++h)
        if (history_[h].drive == di) histPaths[h] = PathParts(old, history_[h].node);
    std::vector<std::vector<std::wstring>> collapsed;
    for (uint32_t i = 1; i < old.count(); ++i)
        if (old.at(i).flags & NF_COLLAPSED) collapsed.push_back(PathParts(old, i));

    // Segments reference the old tree.
    segs_.clear();
    hoverSeg_ = -1;
    R_ = 0;
    d.tree = std::move(tree);

    bool exact;
    if (cur_.drive == di) cur_.node = FindPath(*d.tree, curPath, exact);  // closest surviving folder
    std::vector<View> hist;
    for (size_t h = 0; h < history_.size(); ++h) {
        if (history_[h].drive != di) {
            hist.push_back(history_[h]);
            continue;
        }
        uint32_t n = FindPath(*d.tree, histPaths[h], exact);
        if (exact) hist.push_back({di, n});
    }
    history_ = std::move(hist);
    for (auto& parts : collapsed)
        if (uint32_t n = FindPath(*d.tree, parts, exact); exact && n) d.tree->at(n).flags |= NF_COLLAPSED;
    d.refreshSpace();
    validateViews();
    updateTitle();
}

// ---------------------------------------------------------------------------
// Navigation
// ---------------------------------------------------------------------------

bool App::viewReady(const View& v) const {
    return v.drive < 0 || drives_[v.drive]->state == Drive::Ready;
}

bool App::reachable(const View& v) const {
    if (v.drive < 0) return true;
    const Drive& d = *drives_[v.drive];
    if (!d.tree) return false;
    if (d.state != Drive::Ready) return v.node == 0;
    uint32_t i = v.node;
    if (i >= d.tree->count()) return false;
    while (i != 0) {
        const Node& n = d.tree->at(i);
        if (n.flags & NF_DELETED) return false;
        const Node& p = d.tree->at(n.parent);
        if (i < p.firstChild || i >= p.firstChild + p.childCount) return false;
        i = n.parent;
    }
    return true;
}

void App::validateViews() {
    if (!reachable(cur_)) {
        // Walk up to the closest surviving ancestor.
        const Drive& d = *drives_[cur_.drive];
        uint32_t i = cur_.node;
        while (i != 0 && !reachable({cur_.drive, i})) i = i < d.tree->count() ? d.tree->at(i).parent : 0;
        cur_.node = i;
    }
    history_.erase(std::remove_if(history_.begin(), history_.end(), [&](const View& v) { return !reachable(v); }),
                   history_.end());
    hoverSeg_ = -1;
    cacheDirty_ = true;
}

void App::navigate(View v) {
    if (v == cur_) return;
    history_.push_back(cur_);
    if (history_.size() > 200) history_.erase(history_.begin());
    cur_ = v;
    hoverSeg_ = -1;
    updateTitle();
    invalidate(true);
}

void App::goBack() {
    if (history_.empty()) return;
    cur_ = history_.back();
    history_.pop_back();
    hoverSeg_ = -1;
    updateTitle();
    invalidate(true);
}

void App::goUp() {
    if (cur_.drive < 0) return;
    if (cur_.node == 0) {
        navigate({-1, 0});
        return;
    }
    const Drive& d = *drives_[cur_.drive];
    if (d.state != Drive::Ready) return;
    navigate({cur_.drive, d.tree->at(cur_.node).parent});
}

std::wstring App::displayName(int di, uint32_t node) const {
    const Drive& d = *drives_[di];
    if (node == 0) {
        if (d.isFolder) return d.label;
        std::wstring s = std::wstring(1, d.letter) + L":";
        if (!d.label.empty()) s += L" " + d.label;
        return s;
    }
    const Node& n = d.tree->at(node);
    if (n.flags & NF_RECYCLE) return S().recycleBin;
    return std::wstring(n.name, n.nameLen);
}

std::wstring App::pathOf(int di, uint32_t node) const {
    const Drive& d = *drives_[di];
    return d.tree ? d.tree->pathOf(node) : d.root;
}

void App::updateTitle() {
    std::wstring t = S().appTitle;
    if (cur_.drive >= 0) t += L" — " + pathOf(cur_.drive, cur_.node);
    else t += L" — " + std::wstring(S().summary);
    SetWindowTextW(hwnd_, t.c_str());
}

void App::setDepth(int d) {
    d = std::clamp(d, 2, 14);
    if (d == maxDepth_) return;
    maxDepth_ = d;
    hoverSeg_ = -1;
    invalidate(true);
}

// ---------------------------------------------------------------------------
// Layout of the sunburst
// ---------------------------------------------------------------------------

void App::addSeg(int di, uint32_t node, SegKind kind, int depth, double a0, double a1, uint64_t bytes,
                 uint32_t count) {
    Seg s{di, node, kind, (uint8_t)depth, (float)a0, (float)a1, count, bytes, {}};
    double mid = (a0 + a1) / 2;
    int k = depth - 1;
    switch (kind) {
        case SK_FREE: s.color = Rgb(kFree); break;
        case SK_GROUP: s.color = Rgb(kGroup); break;
        case SK_DRIVE: s.color = Hsl(mid + 200, 0.55, 0.50); break;
        case SK_NODE: {
            const Node& n = drives_[di]->tree->at(node);
            if (n.isDir())
                s.color = Hsl(mid + 200, std::max(0.30, 0.66 - 0.05 * k), std::min(0.74, 0.48 + 0.04 * k));
            else
                s.color = Hsl(mid + 200, 0.18, std::min(0.72, 0.52 + 0.03 * k));
            break;
        }
    }
    segs_.push_back(s);
}

void App::layoutChildren(int di, uint32_t node, int depth, double a0, double span, double scale) {
    if (depth > maxDepth_ || scale <= 0) return;
    const Tree& t = *drives_[di]->tree;
    const Node& p = t.at(node);
    // Segments narrower than ~2px at the ring's outer edge are merged.
    double minSpan = std::max(0.08, 2.0 / std::max(1.f, ringOuter(depth)) * 180.0 / kPi);
    double a = a0;
    uint64_t restBytes = 0;
    uint32_t restCount = 0;
    for (uint32_t k = 0; k < p.childCount; ++k) {
        uint32_t ci = p.firstChild + k;
        const Node& c = t.at(ci);
        if ((c.flags & NF_DELETED) || c.size == 0) continue;
        double s = span * (double)c.size / scale;
        if (s < minSpan) {
            restBytes += c.size;
            restCount += c.isDir() ? std::max<uint32_t>(c.files, 1) : 1;
            continue;
        }
        addSeg(di, ci, SK_NODE, depth, a, a + s, c.size);
        if (c.isDir() && c.childCount && !(c.flags & NF_COLLAPSED))
            layoutChildren(di, ci, depth + 1, a, s, (double)c.size);
        a += s;
    }
    if (restCount) {
        double s = span * (double)restBytes / scale;
        if (s >= 0.05) addSeg(di, node, SK_GROUP, depth, a, a + s, restBytes, restCount);
    }
}

void App::layout() {
    segs_.clear();
    if (cur_.drive >= 0) {
        const Drive& d = *drives_[cur_.drive];
        if (d.state != Drive::Ready) return;
        const Node& n = d.tree->at(cur_.node);
        layoutChildren(cur_.drive, cur_.node, 1, 0, 360, (double)n.size);
        return;
    }
    // Summary: every drive gets an angle proportional to its capacity,
    // split into used (with contents) and free space.
    uint64_t cap = 0;
    for (auto& d : drives_)
        if (d->inSummary && !d->isFolder) cap += d->total;
    if (!cap) return;
    double a = 0;
    for (size_t i = 0; i < drives_.size(); ++i) {
        const Drive& d = *drives_[i];
        if (!d.inSummary || d.isFolder || !d.total) continue;
        double span = 360.0 * (double)d.total / (double)cap;
        uint64_t used = d.used();
        double usedSpan = span * (double)used / (double)d.total;
        addSeg((int)i, 0, SK_DRIVE, 1, a, a + usedSpan, used);
        if (d.state == Drive::Ready) {
            double scale = (double)std::max<uint64_t>(used, d.tree->at(0).size);
            layoutChildren((int)i, 0, 2, a, usedSpan, scale);
        }
        addSeg((int)i, 0, SK_FREE, 1, a + usedSpan, a + span, d.free);
        a += span;
    }
}

// ---------------------------------------------------------------------------
// Device & drawing
// ---------------------------------------------------------------------------

bool App::createDevice() {
    if (rt_) return true;
    RECT rc;
    GetClientRect(hwnd_, &rc);
    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
    props.dpiX = props.dpiY = dpi_;
    if (FAILED(d2d_->CreateHwndRenderTarget(
            props, D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(rc.right, rc.bottom)), rt_.GetAddressOf())))
        return false;
    rt_->CreateSolidColorBrush(D2D1::ColorF(0), brush_.GetAddressOf());
    cacheDirty_ = true;
    return true;
}

void App::discardDevice() {
    cacheRt_.Reset();
    brush_.Reset();
    rt_.Reset();
}

void App::drawText(const std::wstring& s, IDWriteTextFormat* f, const D2D1_RECT_F& rc, uint32_t color,
                   DWRITE_TEXT_ALIGNMENT align, float alpha) {
    f->SetTextAlignment(align);
    brush_->SetColor(Rgb(color, alpha));
    rt_->DrawTextW(s.c_str(), (UINT32)s.size(), f, rc, brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

ComPtr<ID2D1PathGeometry> App::segGeometry(float cx, float cy, float r0, float r1, double a0, double a1) {
    auto pt = [&](float r, double a) {
        double rad = a * kPi / 180.0;
        return D2D1::Point2F(cx + r * (float)sin(rad), cy - r * (float)cos(rad));
    };
    ComPtr<ID2D1PathGeometry> g;
    d2d_->CreatePathGeometry(g.GetAddressOf());
    ComPtr<ID2D1GeometrySink> sink;
    g->Open(sink.GetAddressOf());
    sink->BeginFigure(pt(r1, a0), D2D1_FIGURE_BEGIN_FILLED);
    int steps = std::max(1, (int)ceil((a1 - a0) / 90.0));
    double st = (a1 - a0) / steps;
    for (int i = 1; i <= steps; ++i)
        sink->AddArc(D2D1::ArcSegment(pt(r1, a0 + st * i), D2D1::SizeF(r1, r1), 0, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                      D2D1_ARC_SIZE_SMALL));
    sink->AddLine(pt(r0, a1));
    for (int i = steps - 1; i >= 0; --i)
        sink->AddArc(D2D1::ArcSegment(pt(r0, a0 + st * i), D2D1::SizeF(r0, r0), 0,
                                      D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    return g;
}

void App::drawButton(const D2D1_RECT_F& rc, int id, const wchar_t* icon, const wchar_t* text, bool enabled,
                     bool active) {
    buttons_.push_back({rc, id, enabled});
    bool hov = enabled && hoverBtn_ == id;
    if (active || hov) {
        brush_->SetColor(Rgb(active ? kAccent : kPanelHover, active ? 0.35f : 1.f));
        rt_->FillRoundedRectangle(D2D1::RoundedRect(rc, 6, 6), brush_.Get());
    }
    uint32_t col = enabled ? kText : kTextDim;
    float alpha = enabled ? 1.f : 0.5f;
    if (text && *text) {
        D2D1_RECT_F ir = {rc.left + 8, rc.top, rc.left + 30, rc.bottom};
        drawText(icon, fIcon_.Get(), ir, col, DWRITE_TEXT_ALIGNMENT_CENTER, alpha);
        D2D1_RECT_F tr = {rc.left + 32, rc.top, rc.right - 6, rc.bottom};
        drawText(text, fUi_.Get(), tr, col, DWRITE_TEXT_ALIGNMENT_LEADING, alpha);
    } else {
        drawText(icon, fIcon_.Get(), rc, col, DWRITE_TEXT_ALIGNMENT_CENTER, alpha);
    }
}

void App::drawSidebar(const D2D1_RECT_F& rc) {
    brush_->SetColor(Rgb(kPanel));
    rt_->FillRectangle(rc, brush_.Get());
    float y = rc.top + 10;
    const float x0 = rc.left + 8, x1 = rc.right - 8;

    // Summary button
    {
        D2D1_RECT_F b = {x0, y, x1, y + 40};
        drawButton(b, B_SUMMARY, L"\uE9D2", S().summary, true, cur_.drive < 0);
        y += 48;
    }
    for (size_t i = 0; i < drives_.size(); ++i) {
        Drive& d = *drives_[i];
        D2D1_RECT_F b = {x0, y, x1, y + 62};
        int id = B_DRIVE + (int)i;
        buttons_.push_back({b, id, true});
        bool active = cur_.drive == (int)i;
        if (active || hoverBtn_ == id) {
            brush_->SetColor(Rgb(active ? kAccent : kPanelHover, active ? 0.35f : 1.f));
            rt_->FillRoundedRectangle(D2D1::RoundedRect(b, 6, 6), brush_.Get());
        }
        std::wstring big = d.isFolder ? L"\uE8B7" : std::wstring(1, d.letter) + L":";
        drawText(big, d.isFolder ? fIcon_.Get() : fLetter_.Get(), {b.left + 8, b.top + 4, b.left + 40, b.top + 30},
                 d.inSummary || d.isFolder ? kText : kTextDim);
        std::wstring label = d.label;
        if (label.empty()) {
            switch (d.type) {
                case DRIVE_REMOVABLE: label = L"USB"; break;
                case DRIVE_REMOTE: label = L"Network"; break;
                case DRIVE_CDROM: label = L"CD/DVD"; break;
                default: label = L"Disk"; break;
            }
        }
        drawText(label, fSmall_.Get(), {b.left + 42, b.top + 4, b.right - 6, b.top + 30}, kTextDim);

        // Usage bar
        D2D1_RECT_F bar = {b.left + 8, b.top + 33, b.right - 8, b.top + 38};
        brush_->SetColor(Rgb(kFree));
        rt_->FillRoundedRectangle(D2D1::RoundedRect(bar, 2, 2), brush_.Get());
        double frac = d.total ? (double)d.used() / (double)d.total : 0;
        if (d.state == Drive::Scanning) frac = std::max(0.0, d.fraction());
        D2D1_RECT_F fill = bar;
        fill.right = bar.left + (bar.right - bar.left) * (float)frac;
        brush_->SetColor(d.state == Drive::Scanning ? Rgb(0x43C59E) : Rgb(kAccent));
        rt_->FillRoundedRectangle(D2D1::RoundedRect(fill, 2, 2), brush_.Get());

        std::wstring st;
        if (d.state == Drive::Scanning) {
            st = S().scanning;
            if (d.fraction() >= 0) st += L" " + std::to_wstring((int)(frac * 100)) + L"%";
            else st += L" " + FormatCount(d.prog->files);
        } else if (d.state == Drive::Ready) {
            st = FormatSize(d.tree->at(0).size);
            if (d.total && !d.isFolder) st += L" " + std::wstring(S().of) + L" " + FormatSize(d.total);
            wchar_t t[32];
            swprintf(t, 32, L"  ·  %.1f %s", d.fullScanSec, S().sec);
            st += t;
        } else {
            st = d.total ? FormatSize(d.used()) + L" " + S().of + L" " + FormatSize(d.total) : S().notScanned;
        }
        drawText(st, fLabel_.Get(), {b.left + 8, b.top + 40, b.right - 6, b.top + 58}, kTextDim);
        y += 68;
    }
}

void App::drawToolbar(const D2D1_RECT_F& rc) {
    brush_->SetColor(Rgb(kBg));
    rt_->FillRectangle(rc, brush_.Get());
    float x = rc.left + 10, y0 = rc.top + 7, y1 = rc.bottom - 7;
    bool ready = viewReady(cur_);
    // Narrow windows: icon-only buttons so they never collide with the depth control.
    bool compact = rc.right - rc.left < 900;
    auto btn = [&](int id, const wchar_t* icon, const wchar_t* text, bool en, float w) {
        if (compact) w = 36;
        drawButton({x, y0, x + w, y1}, id, icon, compact ? nullptr : text, en);
        x += w + 4;
    };
    btn(B_BACK, L"\uE72B", S().back, !history_.empty(), 92);
    btn(B_UP, L"\uE74A", S().parent, cur_.drive >= 0 && ready, 86);
    btn(B_RESCAN, L"\uE72C", S().rescan, cur_.drive >= 0 && drives_[cur_.drive]->state != Drive::Scanning, 150);
    x += 10;
    btn(B_EMPTY, L"\uE74D", S().emptyRecycle, true, 168);
    btn(B_PROGRAMS, L"\uE71D", S().programs, true, 116);

    // Depth control on the right
    float rx = rc.right - 10;
    drawButton({rx - 30, y0, rx, y1}, B_DEPTH_INC, L"\uE710", nullptr, maxDepth_ < 14);
    rx -= 30;
    drawText(std::to_wstring(maxDepth_), fUi_.Get(), {rx - 26, y0, rx, y1}, kText, DWRITE_TEXT_ALIGNMENT_CENTER);
    rx -= 26;
    drawButton({rx - 30, y0, rx, y1}, B_DEPTH_DEC, L"\uE738", nullptr, maxDepth_ > 2);
    rx -= 34;
    drawText(S().depth, fSmall_.Get(), {rx - 80, y0, rx, y1}, kTextDim, DWRITE_TEXT_ALIGNMENT_TRAILING);
}

void App::drawStatus(const D2D1_RECT_F& rc) {
    brush_->SetColor(Rgb(kPanel));
    rt_->FillRectangle(rc, brush_.Get());
    std::wstring left;
    if (hoverSeg_ >= 0 && hoverSeg_ < (int)segs_.size()) {
        const Seg& s = segs_[hoverSeg_];
        const Drive& d = *drives_[s.drive];
        if (s.kind == SK_FREE) {
            left = std::wstring(S().freeOn) + L" " + d.root + L"  " + FormatSize(d.free) + L" " + S().of + L" " +
                   FormatSize(d.total);
        } else if (s.kind == SK_GROUP) {
            left = pathOf(s.drive, s.node) + L"  ·  " + FormatCount(s.count) + L" " + S().smallObjects + L"  ·  " +
                   FormatSize(s.bytes);
        } else if (s.kind == SK_DRIVE) {
            left = std::wstring(S().usedOn) + L" " + d.root + L"  " + FormatSize(d.used()) + L" " + S().of + L" " +
                   FormatSize(d.total);
        } else {
            const Node& n = d.tree->at(s.node);
            left = pathOf(s.drive, s.node) + L"  ·  " + FormatSize(n.size);
            if (n.isDir()) left += L"  ·  " + FormatCount(n.files) + L" " + S().files;
            if (n.flags & NF_ERROR) left += L"  ·  " + std::wstring(S().errors);
        }
    } else if (cur_.drive >= 0) {
        left = pathOf(cur_.drive, cur_.node);
    } else {
        left = S().hint;
    }
    float mid = rc.left + (rc.right - rc.left) * 0.62f;
    drawText(left, fSmall_.Get(), {rc.left + 12, rc.top, mid - 8, rc.bottom}, kText);
    drawText(lastScanInfo_, fSmall_.Get(), {mid, rc.top, rc.right - 12, rc.bottom}, kTextDim,
             DWRITE_TEXT_ALIGNMENT_TRAILING);
}

void App::rebuildCache(float w, float h) {
    if (!cacheRt_ || cacheW_ != w || cacheH_ != h) {
        cacheRt_.Reset();
        rt_->CreateCompatibleRenderTarget(D2D1::SizeF(w, h), cacheRt_.GetAddressOf());
        cacheW_ = w;
        cacheH_ = h;
    }
    layout();
    cacheDirty_ = false;

    ComPtr<ID2D1SolidColorBrush> br;
    cacheRt_->CreateSolidColorBrush(D2D1::ColorF(0), br.GetAddressOf());
    cacheRt_->BeginDraw();
    cacheRt_->Clear(Rgb(kBg));
    float cx = w / 2, cy = h / 2;
    for (const Seg& s : segs_) {
        auto g = segGeometry(cx, cy, ringInner(s.depth), ringOuter(s.depth), s.a0, s.a1);
        br->SetColor(s.color);
        cacheRt_->FillGeometry(g.Get(), br.Get());
        br->SetColor(Rgb(kBg));
        cacheRt_->DrawGeometry(g.Get(), br.Get(), 0.8f);
    }

    // Labels for segments large enough to hold their name.
    br->SetColor(D2D1::ColorF(0x10, 0.92f));
    std::vector<int> order(segs_.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = (int)i;
    std::sort(order.begin(), order.end(),
              [&](int a, int b) { return segs_[a].a1 - segs_[a].a0 > segs_[b].a1 - segs_[b].a0; });
    int drawn = 0;
    for (int idx : order) {
        if (drawn > 400) break;
        const Seg& s = segs_[idx];
        if (s.kind == SK_FREE) continue;
        double span = s.a1 - s.a0;
        float rMid = (ringInner(s.depth) + ringOuter(s.depth)) / 2;
        float arc = (float)(rMid * span * kPi / 180.0);
        float ring = ringW_;
        if (arc < 12 || ring < 12) continue;
        std::wstring name;
        if (s.kind == SK_DRIVE) name = std::wstring(1, drives_[s.drive]->letter) + L":";
        else if (s.kind == SK_GROUP) name = L"(" + FormatCount(s.count) + L")";
        else name = displayName(s.drive, s.node);

        double mid = (s.a0 + s.a1) / 2;
        double rad = mid * kPi / 180.0;
        D2D1_POINT_2F p = D2D1::Point2F(cx + rMid * (float)sin(rad), cy - rMid * (float)cos(rad));
        // Tangential text if the arc is long enough, radial otherwise.
        bool tangential = arc > ring;
        float availW = tangential ? arc - 8 : ring - 8;
        float availH = tangential ? ring - 2 : arc - 2;
        if (availW < 18 || availH < 12) continue;
        ComPtr<IDWriteTextLayout> tl;
        dw_->CreateTextLayout(name.c_str(), (UINT32)name.size(), fLabel_.Get(), availW, 14.f, tl.GetAddressOf());
        tl->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
        DWRITE_TEXT_METRICS m;
        tl->GetMetrics(&m);
        if (m.height > availH) continue;
        float rot;
        if (tangential) rot = (float)((mid > 90 && mid < 270) ? mid - 180 : mid);
        else rot = (float)(mid <= 180 ? mid - 90 : mid - 270);
        cacheRt_->SetTransform(D2D1::Matrix3x2F::Rotation(rot, p));
        br->SetColor(s.kind == SK_NODE && drives_[s.drive]->tree->at(s.node).isDir() ? D2D1::ColorF(0x0B0C0E)
                                                                                      : D2D1::ColorF(0x15161A));
        cacheRt_->DrawTextLayout(D2D1::Point2F(p.x - availW / 2, p.y - 7), tl.Get(), br.Get(),
                                 D2D1_DRAW_TEXT_OPTIONS_CLIP);
        cacheRt_->SetTransform(D2D1::Matrix3x2F::Identity());
        ++drawn;
    }

    // Center disk
    br->SetColor(Rgb(kPanel));
    cacheRt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r0_ - 2, r0_ - 2), br.Get());
    cacheRt_->EndDraw();
}

void App::drawCenter() {
    // Text inside the center disk: hovered object or current view.
    std::wstring name, size, extra;
    if (hoverSeg_ >= 0 && hoverSeg_ < (int)segs_.size()) {
        const Seg& s = segs_[hoverSeg_];
        const Drive& d = *drives_[s.drive];
        if (s.kind == SK_FREE) {
            name = std::wstring(S().freeOn) + L" " + std::wstring(1, d.letter) + L":";
            size = FormatSize(d.free);
            extra = std::wstring(S().of) + L" " + FormatSize(d.total);
        } else if (s.kind == SK_DRIVE) {
            name = displayName(s.drive, 0);
            size = FormatSize(d.used());
            extra = std::wstring(S().of) + L" " + FormatSize(d.total);
        } else if (s.kind == SK_GROUP) {
            name = FormatCount(s.count) + L" " + S().smallObjects;
            size = FormatSize(s.bytes);
        } else {
            const Node& n = d.tree->at(s.node);
            name = displayName(s.drive, s.node);
            size = FormatSize(n.size);
            if (n.isDir()) extra = FormatCount(n.files) + L" " + S().files;
        }
        // Share of the current view
        uint64_t total = 0;
        if (cur_.drive >= 0) total = drives_[cur_.drive]->tree->at(cur_.node).size;
        else
            for (auto& dd : drives_)
                if (dd->inSummary && !dd->isFolder) total += dd->total;
        if (total) {
            wchar_t buf[32];
            swprintf(buf, 32, L"%.1f%%", 100.0 * (double)s.bytes / (double)total);
            extra += extra.empty() ? buf : std::wstring(L"  ·  ") + buf;
        }
    } else if (cur_.drive >= 0) {
        const Drive& d = *drives_[cur_.drive];
        const Node& n = d.tree->at(cur_.node);
        name = displayName(cur_.drive, cur_.node);
        size = FormatSize(n.size);
        extra = FormatCount(n.files) + L" " + S().files;
    } else {
        uint64_t used = 0, total = 0;
        for (auto& d : drives_)
            if (d->inSummary && !d->isFolder) used += d->used(), total += d->total;
        name = S().summary;
        size = total ? FormatSize(used) : L"";
        extra = total ? std::wstring(S().of) + L" " + FormatSize(total) : S().noDrivesInSummary;
    }
    float w = r0_ * 1.6f;
    float x = cx_ - w / 2;
    if (centerHover_ && hoverSeg_ < 0) {
        brush_->SetColor(Rgb(kPanelHover));
        rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx_, cy_), r0_ - 2, r0_ - 2), brush_.Get());
    }
    drawText(name, fName_.Get(), {x, cy_ - 34, x + w, cy_ - 12}, kText, DWRITE_TEXT_ALIGNMENT_CENTER);
    drawText(size, fBig_.Get(), {x, cy_ - 12, x + w, cy_ + 14}, kText, DWRITE_TEXT_ALIGNMENT_CENTER);
    drawText(extra, fSmall_.Get(), {x, cy_ + 14, x + w, cy_ + 32}, kTextDim, DWRITE_TEXT_ALIGNMENT_CENTER);
}

void App::drawProgress(const D2D1_RECT_F& rc, Drive& d) {
    float cx = (rc.left + rc.right) / 2, cy = (rc.top + rc.bottom) / 2;
    float r = std::min(rc.right - rc.left, rc.bottom - rc.top) * 0.22f;
    float th = 14;
    auto ring = segGeometry(cx, cy, r - th, r, 0, 360);
    brush_->SetColor(Rgb(kPanel));
    rt_->FillGeometry(ring.Get(), brush_.Get());
    double elapsed = Now() - d.scanStart;
    brush_->SetColor(Rgb(0x43C59E));
    if (double frac = d.fraction(); frac >= 0) {
        if (frac > 0.001) rt_->FillGeometry(segGeometry(cx, cy, r - th, r, 0, 360 * frac).Get(), brush_.Get());
        wchar_t buf[16];
        swprintf(buf, 16, L"%d%%", (int)(frac * 100));
        drawText(buf, fBig_.Get(), {cx - r, cy - 30, cx + r, cy}, kText, DWRITE_TEXT_ALIGNMENT_CENTER);
    } else {
        double a = fmod(elapsed * 360.0, 360.0);
        rt_->FillGeometry(segGeometry(cx, cy, r - th, r, a, a + 70).Get(), brush_.Get());
    }
    wchar_t t[32];
    swprintf(t, 32, L"%.1f %s", elapsed, S().sec);
    drawText(t, fUi_.Get(), {cx - r, cy, cx + r, cy + 22}, kTextDim, DWRITE_TEXT_ALIGNMENT_CENTER);

    std::wstring line1 = std::wstring(S().scanning) + L"  " + (d.tree ? d.tree->pathOf(d.scanNode) : d.root);
    std::wstring line2 = FormatCount(d.prog->files) + L" " + S().files + L"  ·  " + FormatCount(d.prog->dirs) +
                         L" " + S().folders + L"  ·  " + FormatSize(d.prog->bytes);
    drawText(line1, fName_.Get(), {rc.left + 20, cy + r + 20, rc.right - 20, cy + r + 44}, kText,
             DWRITE_TEXT_ALIGNMENT_CENTER);
    drawText(line2, fUi_.Get(), {rc.left + 20, cy + r + 46, rc.right - 20, cy + r + 68}, kTextDim,
             DWRITE_TEXT_ALIGNMENT_CENTER);
}

void App::drawChart(const D2D1_RECT_F& rc) {
    chartRc_ = rc;
    float w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w < 50 || h < 50) return;
    if (cur_.drive >= 0 && drives_[cur_.drive]->state != Drive::Ready) {
        Drive& d = *drives_[cur_.drive];
        if (d.state == Drive::Scanning) drawProgress(rc, d);
        else drawText(S().clickToScan, fName_.Get(), rc, kTextDim, DWRITE_TEXT_ALIGNMENT_CENTER);
        segs_.clear();
        R_ = 0;
        return;
    }
    R_ = std::min(w, h) / 2 - 12;
    r0_ = std::max(60.f, R_ * 0.2f);
    ringW_ = (R_ - r0_) / maxDepth_;
    cx_ = rc.left + w / 2;
    cy_ = rc.top + h / 2;

    if (cacheDirty_ || cacheW_ != w || cacheH_ != h || !cacheRt_) rebuildCache(w, h);
    ComPtr<ID2D1Bitmap> bmp;
    cacheRt_->GetBitmap(bmp.GetAddressOf());
    rt_->DrawBitmap(bmp.Get(), rc);

    if (hoverSeg_ >= 0 && hoverSeg_ < (int)segs_.size()) {
        const Seg& s = segs_[hoverSeg_];
        auto g = segGeometry(cx_, cy_, ringInner(s.depth), ringOuter(s.depth), s.a0, s.a1);
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.22f));
        rt_->FillGeometry(g.Get(), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.95f));
        rt_->DrawGeometry(g.Get(), brush_.Get(), 1.6f);
        // Shade the sector that holds the hovered folder's contents.
        if ((s.kind == SK_NODE || s.kind == SK_DRIVE) && s.depth < maxDepth_) {
            brush_->SetColor(D2D1::ColorF(1, 1, 1, 0.07f));
            rt_->FillGeometry(segGeometry(cx_, cy_, ringOuter(s.depth), R_, s.a0, s.a1).Get(), brush_.Get());
        }
    }
    drawCenter();
}

void App::paint() {
    if (!createDevice()) return;
    buttons_.clear();
    D2D1_SIZE_F sz = rt_->GetSize();
    rt_->BeginDraw();
    rt_->Clear(Rgb(kBg));
    const float side = 190, top = 46, status = 28;
    drawSidebar({0, 0, side, sz.height});
    drawToolbar({side, 0, sz.width, top});
    drawChart({side, top, sz.width, sz.height - status});
    drawStatus({side, sz.height - status, sz.width, sz.height});
    if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) discardDevice();
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

int App::hitButton(float x, float y) const {
    for (const auto& b : buttons_)
        if (x >= b.rc.left && x < b.rc.right && y >= b.rc.top && y < b.rc.bottom) return b.id;
    return B_NONE;
}

int App::hitSeg(float x, float y) const {
    if (R_ <= 0) return -1;
    float dx = x - cx_, dy = y - cy_;
    float r = sqrtf(dx * dx + dy * dy);
    if (r < r0_ || r > R_) return -1;
    int depth = (int)((r - r0_) / ringW_) + 1;
    double a = atan2(dx, -dy) * 180.0 / kPi;
    if (a < 0) a += 360;
    for (size_t i = 0; i < segs_.size(); ++i) {
        const Seg& s = segs_[i];
        if (s.depth == depth && a >= s.a0 && a < s.a1) return (int)i;
    }
    return -1;
}

void App::onMouseMove(float x, float y) {
    int b = hitButton(x, y);
    int s = b == B_NONE ? hitSeg(x, y) : -1;
    float dx = x - cx_, dy = y - cy_;
    bool center = R_ > 0 && b == B_NONE && dx * dx + dy * dy < r0_ * r0_;
    if (b != hoverBtn_ || s != hoverSeg_ || center != centerHover_) {
        hoverBtn_ = b;
        hoverSeg_ = s;
        centerHover_ = center;
        invalidate();
    }
    bool hand = (b != B_NONE) || center;
    if (s >= 0) {
        const Seg& sg = segs_[s];
        hand = sg.kind == SK_DRIVE || (sg.kind == SK_NODE && drives_[sg.drive]->tree->at(sg.node).isDir());
    }
    SetCursor(LoadCursorW(nullptr, hand ? IDC_HAND : IDC_ARROW));
}

void App::driveClick(int di) {
    Drive& d = *drives_[di];
    if (d.state == Drive::Idle) {
        startScan(di, 0);
        navigate({di, 0});
    } else if (d.state == Drive::Ready && cur_ == View{di, 0}) {
        startScan(di, 0);  // clicking the selected drive again rescans it
    } else {
        navigate({di, 0});
    }
}

void App::onClick(float x, float y) {
    int b = hitButton(x, y);
    if (b != B_NONE) {
        for (auto& bt : buttons_)
            if (bt.id == b && !bt.enabled) return;
        switch (b) {
            case B_BACK: goBack(); break;
            case B_UP: goUp(); break;
            case B_RESCAN:
                if (cur_.drive >= 0) startScan(cur_.drive, cur_.node);
                break;
            case B_EMPTY: emptyRecycleBin(); break;
            case B_PROGRAMS: ShellExecuteW(hwnd_, L"open", L"ms-settings:appsfeatures", nullptr, nullptr, SW_SHOW); break;
            case B_DEPTH_DEC: setDepth(maxDepth_ - 1); break;
            case B_DEPTH_INC: setDepth(maxDepth_ + 1); break;
            case B_SUMMARY: navigate({-1, 0}); break;
            default:
                if (b >= B_DRIVE) driveClick(b - B_DRIVE);
        }
        return;
    }
    int s = hitSeg(x, y);
    if (s >= 0) {
        const Seg& sg = segs_[s];
        if (sg.kind == SK_DRIVE || sg.kind == SK_FREE) {
            if (drives_[sg.drive]->state == Drive::Idle) startScan(sg.drive, 0);
            navigate({sg.drive, 0});
        } else if (sg.kind == SK_NODE && drives_[sg.drive]->tree->at(sg.node).isDir()) {
            navigate({sg.drive, sg.node});
        }
        return;
    }
    float dx = x - cx_, dy = y - cy_;
    if (R_ > 0 && dx * dx + dy * dy < r0_ * r0_) goUp();
}

void App::onRightClick(float x, float y, POINT screen) {
    int b = hitButton(x, y);
    if (b >= B_DRIVE) {
        driveMenu(b - B_DRIVE, screen);
        return;
    }
    int s = hitSeg(x, y);
    if (s >= 0) {
        const Seg& sg = segs_[s];
        if (sg.kind == SK_NODE) nodeMenu(sg.drive, sg.node, screen);
        else if (sg.kind == SK_DRIVE || sg.kind == SK_FREE) driveMenu(sg.drive, screen);
        return;
    }
    float dx = x - cx_, dy = y - cy_;
    if (R_ > 0 && cur_.drive >= 0 && dx * dx + dy * dy < r0_ * r0_) nodeMenu(cur_.drive, cur_.node, screen);
}

void App::nodeMenu(int di, uint32_t node, POINT screen) {
    Drive& d = *drives_[di];
    if (d.state != Drive::Ready) return;
    ModalScope modal(modal_);  // `node` must keep meaning the same node until we're done
    const Tree* tree = d.tree.get();
    const Node& n = d.tree->at(node);
    HMENU m = CreatePopupMenu();
    if (n.isDir()) {
        AppendMenuW(m, MF_STRING, M_ZOOM, S().zoom);
        AppendMenuW(m, MF_STRING, M_TOGGLE, (n.flags & NF_COLLAPSED) ? S().show : S().hide);
        AppendMenuW(m, MF_STRING, M_RESCAN, S().rescan);
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    }
    AppendMenuW(m, MF_STRING, M_OPEN, S().open);
    AppendMenuW(m, MF_STRING, M_EXPLORER, S().showInExplorer);
    AppendMenuW(m, MF_STRING, M_COPY, S().copyPath);
    if (node != 0) {
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, M_RECYCLE, S().recycle);
        AppendMenuW(m, MF_STRING, M_REMOVE, S().remove);
    }
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, 0, hwnd_, nullptr);
    DestroyMenu(m);
    // Belt and braces: never act on an index of a tree that is no longer shown.
    if (d.tree.get() != tree || d.state != Drive::Ready || node >= d.tree->count()) return;
    std::wstring path = pathOf(di, node);
    switch (cmd) {
        case M_ZOOM: navigate({di, node}); break;
        case M_TOGGLE:
            d.tree->at(node).flags ^= NF_COLLAPSED;
            invalidate(true);
            break;
        case M_RESCAN: startScan(di, node); break;
        case M_OPEN: ShellExecuteW(hwnd_, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        case M_EXPLORER: {
            std::wstring args = L"/select,\"" + path + L"\"";
            ShellExecuteW(hwnd_, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
            break;
        }
        case M_COPY:
            if (OpenClipboard(hwnd_)) {
                EmptyClipboard();
                size_t bytes = (path.size() + 1) * sizeof(wchar_t);
                HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);
                memcpy(GlobalLock(h), path.c_str(), bytes);
                GlobalUnlock(h);
                SetClipboardData(CF_UNICODETEXT, h);
                CloseClipboard();
            }
            break;
        case M_RECYCLE: fileOp(di, node, true); break;
        case M_REMOVE: fileOp(di, node, false); break;
    }
}

void App::driveMenu(int di, POINT screen) {
    Drive& d = *drives_[di];
    ModalScope modal(modal_);
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, M_ZOOM, S().zoom);
    AppendMenuW(m, MF_STRING | (d.state == Drive::Scanning ? MF_GRAYED : 0), M_RESCAN, S().rescan);
    if (!d.isFolder)
        AppendMenuW(m, MF_STRING | (d.state == Drive::Scanning ? MF_GRAYED : 0), M_FULLRESCAN, S().fullRescan);
    AppendMenuW(m, MF_STRING, M_OPEN, S().open);
    if (!d.isFolder) {
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING | (d.inSummary ? MF_CHECKED : 0), M_SUMMARY, S().includeInSummary);
        AppendMenuW(m, MF_STRING | (allowMft_ ? MF_CHECKED : 0), M_MFT, S().mftToggle);
    }
    int cmd = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, 0, hwnd_, nullptr);
    DestroyMenu(m);
    switch (cmd) {
        case M_ZOOM:
            if (d.state == Drive::Idle) startScan(di, 0);
            navigate({di, 0});
            break;
        case M_RESCAN: startScan(di, 0); break;
        case M_OPEN: ShellExecuteW(hwnd_, L"open", d.root.c_str(), nullptr, nullptr, SW_SHOWNORMAL); break;
        case M_FULLRESCAN: startScan(di, 0, true); break;
        case M_MFT:  // applies to every later scan; rescan this drive right away
            allowMft_ = !allowMft_;
            if (!allowMft_) {
                // No live updates without fast mode; release the kept MFT states
                // (~150 MB for C:). A drive still scanning drops it when done.
                for (auto& dr : drives_) {
                    dr->live = false;
                    if (dr->state == Drive::Scanning) continue;
                    stopWorker(*dr);
                    dr->mft.reset();
                }
            }
            startScan(di, 0);
            break;
        case M_SUMMARY:
            d.inSummary = !d.inSummary;
            if (d.inSummary && d.state == Drive::Idle) startScan(di, 0);
            invalidate(true);
            break;
    }
}

void App::fileOp(int di, uint32_t node, bool recycle) {
    Drive& d = *drives_[di];
    ModalScope modal(modal_);  // message box / shell progress dialog: keep `node` valid
    const Tree* tree = d.tree.get();
    std::wstring path = pathOf(di, node);
    if (!recycle) {
        std::wstring msg(S().confirmRemove);
        size_t p = msg.find(L"%s");
        msg.replace(p, 2, path);
        if (MessageBoxW(hwnd_, msg.c_str(), S().appTitle, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
            return;
    }
    std::wstring from = path;
    from.push_back(L'\0');  // double null terminated
    SHFILEOPSTRUCTW op{};
    op.hwnd = hwnd_;
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = recycle ? FOF_ALLOWUNDO : (FOF_NOCONFIRMATION);
    SHFileOperationW(&op);
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES && d.tree.get() == tree) {
        d.tree->removeNode(node);
        if (d.updating) d.dropUpdate = true;
        d.refreshSpace();
        validateViews();
        updateTitle();
        invalidate(true);
    }
}

void App::emptyRecycleBin() {
    ModalScope modal(modal_);
    SHEmptyRecycleBinW(hwnd_, nullptr, 0);
    for (size_t i = 0; i < drives_.size(); ++i) {
        Drive& d = *drives_[i];
        d.refreshSpace();
        if (d.state != Drive::Ready || d.isFolder) continue;
        const Node& r = d.tree->at(0);
        for (uint32_t k = 0; k < r.childCount; ++k)
            if (d.tree->at(r.firstChild + k).flags & NF_RECYCLE) {
                startScan((int)i, r.firstChild + k);
                break;
            }
    }
    invalidate(true);
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------

LRESULT CALLBACK App::WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_app && g_app->hwnd_ == h) return g_app->handle(msg, wp, lp);
    if (msg == WM_NCCREATE && g_app) g_app->hwnd_ = h;
    return DefWindowProcW(h, msg, wp, lp);
}

LRESULT App::handle(UINT msg, WPARAM wp, LPARAM lp) {
    float k = 96.f / dpi_;
    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps;
            BeginPaint(hwnd_, &ps);
            paint();
            EndPaint(hwnd_, &ps);
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_SIZE:
            if (rt_) rt_->Resize(D2D1::SizeU(LOWORD(lp), HIWORD(lp)));
            hoverSeg_ = -1;
            invalidate(true);
            return 0;
        case WM_DPICHANGED: {
            dpi_ = (float)HIWORD(wp);
            discardDevice();
            RECT* r = (RECT*)lp;
            SetWindowPos(hwnd_, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            invalidate(true);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* mm = (MINMAXINFO*)lp;
            mm->ptMinTrackSize = {MulDiv(760, (int)dpi_, 96), MulDiv(520, (int)dpi_, 96)};
            return 0;
        }
        case WM_TIMER:
            if (wp == 2) liveTick();
            else pollScans();
            return 0;
        case WM_MOUSEMOVE:
            if (!tracking_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                TrackMouseEvent(&tme);
                tracking_ = true;
            }
            onMouseMove(GET_X_LPARAM(lp) * k, GET_Y_LPARAM(lp) * k);
            return 0;
        case WM_MOUSELEAVE:
            tracking_ = false;
            hoverSeg_ = -1;
            hoverBtn_ = B_NONE;
            centerHover_ = false;
            invalidate();
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) return TRUE;  // set in WM_MOUSEMOVE
            break;
        case WM_LBUTTONUP: onClick(GET_X_LPARAM(lp) * k, GET_Y_LPARAM(lp) * k); return 0;
        case WM_XBUTTONUP:
            if (GET_XBUTTON_WPARAM(wp) == XBUTTON1) goBack();
            return TRUE;
        case WM_RBUTTONUP: {
            POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            POINT scr = pt;
            ClientToScreen(hwnd_, &scr);
            onRightClick(pt.x * k, pt.y * k, scr);
            return 0;
        }
        case WM_MOUSEWHEEL: setDepth(maxDepth_ + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1 : -1)); return 0;
        case WM_KEYDOWN:
            switch (wp) {
                case VK_BACK: goBack(); break;
                case VK_ESCAPE:
                    for (auto& d : drives_)
                        if (d->state == Drive::Scanning) d->prog->cancel = true;
                    break;
                case VK_F5:  // Shift+F5: full rescan of the whole drive, ignoring the journal
                    if (cur_.drive >= 0) {
                        if (GetKeyState(VK_SHIFT) < 0) startScan(cur_.drive, 0, true);
                        else startScan(cur_.drive, cur_.node);
                    }
                    break;
                case VK_ADD:
                case VK_OEM_PLUS: setDepth(maxDepth_ + 1); break;
                case VK_SUBTRACT:
                case VK_OEM_MINUS: setDepth(maxDepth_ - 1); break;
            }
            return 0;
        case WM_SYSKEYDOWN:
            if (wp == VK_UP) {
                goUp();
                return 0;
            }
            if (wp == VK_LEFT) {
                goBack();
                return 0;
            }
            break;
        case WM_QUERYENDSESSION: return TRUE;
        case WM_ENDSESSION:
            if (!wp) return 0;
            [[fallthrough]];  // logoff / shutdown: stop and join like WM_CLOSE (no torn temp files)
        case WM_CLOSE:
            for (auto& d : drives_) {
                if (d->state == Drive::Scanning) d->prog->cancel = true;
                if (d->updating) d->upProg->cancel = true;
            }
            for (auto& d : drives_)
                if (d->th.joinable()) d->th.join();
            DestroyWindow(hwnd_);
            return 0;
        case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd_, msg, wp, lp);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    static App app;
    if (!app.init(inst, show)) return 1;
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}
