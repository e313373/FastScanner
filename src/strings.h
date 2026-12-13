#pragma once
#include <windows.h>

struct Strings {
    const wchar_t* appTitle;
    const wchar_t* scanning;
    const wchar_t* summary;
    const wchar_t* back;
    const wchar_t* parent;
    const wchar_t* rescanFolder;
    const wchar_t* emptyRecycle;
    const wchar_t* programs;
    const wchar_t* depth;
    const wchar_t* recycleBin;
    const wchar_t* usedOn;
    const wchar_t* freeOn;
    const wchar_t* of;
    const wchar_t* files;
    const wchar_t* folders;
    const wchar_t* objects;
    const wchar_t* smallObjects;
    const wchar_t* zoom;
    const wchar_t* show;
    const wchar_t* hide;
    const wchar_t* rescan;
    const wchar_t* open;
    const wchar_t* showInExplorer;
    const wchar_t* copyPath;
    const wchar_t* recycle;
    const wchar_t* remove;
    const wchar_t* includeInSummary;
    const wchar_t* confirmRemove;
    const wchar_t* scannedIn;
    const wchar_t* notScanned;
    const wchar_t* clickToScan;
    const wchar_t* errors;
    const wchar_t* cancelled;
    const wchar_t* noDrivesInSummary;
    const wchar_t* unknownSpace;
    const wchar_t* hint;
    const wchar_t* sec;
    const wchar_t* modeMft;
    const wchar_t* modeWalk;
    const wchar_t* modeJournal;
    const wchar_t* fullRescan;
    const wchar_t* mftToggle;
    const wchar_t* units[5];
};

inline const Strings kEn = {
    L"Fast Scanner",
    L"Scanning...",
    L"Summary",
    L"Back",
    L"Up",
    L"Rescan",
    L"Empty Recycle Bin",
    L"Programs",
    L"Depth",
    L"Recycle Bin",
    L"Used on",
    L"Free on",
    L"of",
    L"files",
    L"folders",
    L"objects",
    L"small objects",
    L"Zoom",
    L"Show contents",
    L"Hide contents",
    L"Rescan",
    L"Open",
    L"Show in Explorer",
    L"Copy path",
    L"Move to Recycle Bin",
    L"Delete permanently",
    L"Include in summary",
    L"Delete permanently?\n\n%s\n\nThis cannot be undone.",
    L"scanned in",
    L"not scanned",
    L"Click to scan",
    L"access denied",
    L"cancelled",
    L"No drives in summary",
    L"System files and inaccessible",
    L"Left click: zoom · Right click: menu · Center: up · Backspace: back · Wheel: depth",
    L"s",
    L"MFT read",
    L"folder walk",
    L"journal update",
    L"Full rescan (ignore journal)\tShift+F5",
    L"Fast mode: read the MFT directly (NTFS, requires administrator)",
    {L"B", L"KB", L"MB", L"GB", L"TB"},
};

inline const Strings& S() {
    return kEn;
}
