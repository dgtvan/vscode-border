#include "window_discovery.h"
#include "dpi_util.h"
#include "logger.h"

#include <dwmapi.h>
#include <psapi.h>

#include <algorithm>

bool GetProcessImageName(HWND hwnd, std::wstring& outName) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0) return false;

    HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProcess) return false;

    wchar_t path[MAX_PATH] = {};
    DWORD size = MAX_PATH;
    bool ok = QueryFullProcessImageNameW(hProcess, 0, path, &size) != 0;
    CloseHandle(hProcess);
    if (!ok) return false;

    std::wstring full(path);
    size_t slash = full.find_last_of(L"\\/");
    outName = (slash == std::wstring::npos) ? full : full.substr(slash + 1);
    return true;
}

bool IsVSCodeExe(const std::wstring& name) {
    std::wstring lower = name;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
    return lower == L"code.exe" || lower == L"code - insiders.exe";
}

CandidateWindowKind CandidateWindowKindOf(HWND hwnd) {
    if (!IsWindowVisible(hwnd)) return CandidateWindowKind::None;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return CandidateWindowKind::None;

    LONG exStyle = GetWindowLongW(hwnd, GWL_EXSTYLE);
    if (exStyle & WS_EX_TOOLWINDOW) return CandidateWindowKind::None;

    wchar_t cls[256] = {};
    GetClassNameW(hwnd, cls, 256);
    CandidateWindowKind kind = CandidateWindowKind::None;
    if (wcscmp(cls, L"Chrome_WidgetWin_1") == 0) {
        kind = CandidateWindowKind::VSCode;
    } else if (wcscmp(cls, L"CASCADIA_HOSTING_WINDOW_CLASS") == 0 || wcscmp(cls, L"ConsoleWindowClass") == 0) {
        // Windows Terminal and the classic console host -- the two hosts an
        // AI CLI launch can land in (see ai_cli.h's terminal hosting).
        kind = CandidateWindowKind::Terminal;
    }
    if (kind == CandidateWindowKind::None) return kind;

    wchar_t title[512] = {};
    GetWindowTextW(hwnd, title, 512);
    if (title[0] == L'\0') return CandidateWindowKind::None;

    return kind;
}

bool IsCandidateTopLevelWindow(HWND hwnd) {
    return CandidateWindowKindOf(hwnd) != CandidateWindowKind::None;
}

namespace {

bool GetPhysicalWindowRect(HWND hwnd, RECT& out) {
    if (!PhysicalPixelsAvailable()) return false;
    PhysicalPixelsScope phys;
    return GetWindowRect(hwnd, &out) != 0;
}

LONG MapEdge(LONG v, LONG fromStart, LONG fromSize, LONG toStart, LONG toSize) {
    return toStart + MulDiv(v - fromStart, toSize, fromSize);
}

} // namespace

// GetWindowRect includes Windows' invisible resize hit-test margin, which
// is a few pixels larger than the window's actual visible edge -- using it
// would leave a visible gap between the window and the border. The DWM
// extended frame bounds give the true visible bounds instead.
bool GetVisibleWindowRect(HWND hwnd, RECT& out) {
    if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &out, sizeof(RECT)))) {
        // The frame bounds are always physical pixels, but this process is
        // DPI-unaware, so on a scaled monitor every other rect it uses
        // (including where it places the overlay) is DPI-virtualized. Map
        // the frame into that space through the window rect, which we can
        // read both ways; on a 100% monitor the two are identical.
        RECT appWin, physWin;
        if (GetWindowRect(hwnd, &appWin) && GetPhysicalWindowRect(hwnd, physWin) && !EqualRect(&appWin, &physWin)) {
            LONG physW = physWin.right - physWin.left, physH = physWin.bottom - physWin.top;
            LONG appW = appWin.right - appWin.left, appH = appWin.bottom - appWin.top;
            if (physW > 0 && physH > 0) {
                RECT phys = out;
                out.left = MapEdge(phys.left, physWin.left, physW, appWin.left, appW);
                out.right = MapEdge(phys.right, physWin.left, physW, appWin.left, appW);
                out.top = MapEdge(phys.top, physWin.top, physH, appWin.top, appH);
                out.bottom = MapEdge(phys.bottom, physWin.top, physH, appWin.top, appH);
            }
        }

        // Even the extended frame bounds still leave a 1-2px gap on Windows
        // 11: its rounded window corners and drop-shadow anti-aliasing eat
        // into the reported edge, so the window's actually-opaque pixels
        // start a couple px further in than DWMWA_EXTENDED_FRAME_BOUNDS
        // claims. Pull the rect in slightly so the border overlaps that
        // sliver instead of leaving a visible seam.
        const int kEdgeOverlap = 2;
        out.left += kEdgeOverlap;
        out.top += kEdgeOverlap;
        out.right -= kEdgeOverlap;
        out.bottom -= kEdgeOverlap;
        return true;
    }
    return GetWindowRect(hwnd, &out) != 0;
}
