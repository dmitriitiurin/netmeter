// NetMeter - minimal network speed indicator for Windows 11.
// Native Win32, no runtime dependencies, one tiny exe.
//
// Top line  : upload (outgoing) speed in Mbit/s
// Bottom line: download (incoming) speed in Mbit/s
//
// The readout is a small always-on-top panel anchored next to the taskbar
// clock (bottom-right corner by default). Windows 11 no longer supports real
// taskbar deskbands/toolbars, so this is the safe way to keep the numbers next
// to the clock without touching Explorer. A tray icon provides a second way to
// open the menu, which is needed when click-through mode is enabled or when
// the panel is temporarily hidden over a full-screen application.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <ws2ipdef.h>
#include <windows.h>
#include <shellapi.h>
#include <iphlpapi.h>
#include <dwmapi.h>
#include <stdio.h>
#include <wchar.h>

#ifndef IF_TYPE_SOFTWARE_LOOPBACK
#define IF_TYPE_SOFTWARE_LOOPBACK 24
#endif

#ifndef DWMWA_EXTENDED_FRAME_BOUNDS
#define DWMWA_EXTENDED_FRAME_BOUNDS 9
#endif

static const wchar_t* kClassName = L"NetMeterPanel";
static const wchar_t* kUnit = L" Мб/с";
static const wchar_t* kAutoStartValue = L"NetMeter";
static const wchar_t* kRunKey = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const wchar_t* kSettingsKey = L"Software\\NetMeter";
static const wchar_t* kClickThroughValue = L"ClickThrough";

static const UINT WM_TRAYICON = WM_APP + 1;
static const UINT_PTR kTimerId = 1;

enum {
    IDM_INFO         = 100,
    IDM_AUTOSTART    = 101,
    IDM_EXIT         = 102,
    IDM_CLICKTHROUGH = 103
};

static HWND     g_hwnd = nullptr;
static HFONT    g_fontNum = nullptr;
static HFONT    g_fontUnit = nullptr;
static HDC      g_memDC = nullptr;
static HBITMAP  g_memBmp = nullptr;
static HBITMAP  g_memBmpOld = nullptr;
static int      g_memW = 0, g_memH = 0;

static int      g_dpi = 96;
static int      g_width = 100, g_height = 44;
static int      g_numW = 40, g_unitW = 30, g_lineH = 16, g_gap = 2;
static int      g_padX = 10, g_padY = 5;

static ULONGLONG g_lastTick = 0;
static ULONG64   g_lastIn = 0, g_lastOut = 0;
static DWORD     g_ifIndex = 0;
static bool      g_haveSample = false;
static double    g_upMbps = 0.0, g_downMbps = 0.0;
static wchar_t   g_numUp[32] = L"   0.0";
static wchar_t   g_numDown[32] = L"   0.0";
static wchar_t   g_ifAlias[256] = L"";

static UINT g_taskbarCreatedMsg = 0;

static bool              g_hiddenByFullscreen = false;
static bool              g_clickThrough = false;
static NOTIFYICONDATAW   g_nid{};
static bool              g_trayAdded = false;
static int               g_tickCount = 0;

static int S(int v) { return MulDiv(v, g_dpi, 96); }

// ---------------------------------------------------------------- panel look

static void RebuildFonts()
{
    if (g_fontNum)  DeleteObject(g_fontNum);
    if (g_fontUnit) DeleteObject(g_fontUnit);

    int hNum  = -MulDiv(9, g_dpi, 72);
    int hUnit = -MulDiv(7, g_dpi, 72);

    g_fontNum = CreateFontW(hNum, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g_fontUnit = CreateFontW(hUnit, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
}

static void UpdateMetrics()
{
    HDC hdc = GetDC(g_hwnd);
    if (!hdc) return;

    HGDIOBJ old = SelectObject(hdc, g_fontNum);
    TEXTMETRICW tmNum{};
    GetTextMetricsW(hdc, &tmNum);
    SIZE szNum{};
    GetTextExtentPoint32W(hdc, L"9999.9", 6, &szNum);

    SelectObject(hdc, g_fontUnit);
    SIZE szUnit{};
    GetTextExtentPoint32W(hdc, kUnit, (int)wcslen(kUnit), &szUnit);

    SelectObject(hdc, old);
    ReleaseDC(g_hwnd, hdc);

    g_numW  = szNum.cx;
    g_unitW = szUnit.cx;
    g_lineH = tmNum.tmHeight + S(2);
    g_gap   = S(2);
    g_padX  = S(9);
    g_padY  = S(4);

    g_width  = g_padX * 2 + g_numW + g_unitW;
    g_height = g_padY * 2 + g_lineH * 2 + g_gap;
}

static void EnsureBackbuffer(HDC hdc)
{
    if (!g_memDC)
        g_memDC = CreateCompatibleDC(hdc);

    if (g_memW != g_width || g_memH != g_height) {
        if (g_memBmp) {
            SelectObject(g_memDC, g_memBmpOld);
            DeleteObject(g_memBmp);
            g_memBmp = nullptr;
        }
        g_memBmp = CreateCompatibleBitmap(hdc, g_width, g_height);
        g_memBmpOld = (HBITMAP)SelectObject(g_memDC, g_memBmp);
        g_memW = g_width;
        g_memH = g_height;
    }
}

static void DrawPanel(HDC dc)
{
    const int w = g_width;
    const int h = g_height;

    HBRUSH bgBrush = CreateSolidBrush(RGB(28, 28, 30));
    HPEN   border  = CreatePen(PS_SOLID, 1, RGB(62, 62, 66));
    HGDIOBJ oldBrush = SelectObject(dc, bgBrush);
    HGDIOBJ oldPen   = SelectObject(dc, border);

    RoundRect(dc, 0, 0, w, h, S(8), S(8));

    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(bgBrush);
    DeleteObject(border);

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(244, 244, 246));
    SelectObject(dc, g_fontNum);

    int y1 = g_padY;
    int y2 = y1 + g_lineH + g_gap;

    RECT rn1 = { g_padX, y1, g_padX + g_numW, y1 + g_lineH };
    RECT rn2 = { g_padX, y2, g_padX + g_numW, y2 + g_lineH };
    DrawTextW(dc, g_numUp,   -1, &rn1, DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    DrawTextW(dc, g_numDown, -1, &rn2, DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);

    SetTextColor(dc, RGB(154, 154, 160));
    SelectObject(dc, g_fontUnit);
    int ux = g_padX + g_numW;

    RECT ru1 = { ux, y1, w - g_padX, y1 + g_lineH };
    RECT ru2 = { ux, y2, w - g_padX, y2 + g_lineH };
    DrawTextW(dc, kUnit, -1, &ru1, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    DrawTextW(dc, kUnit, -1, &ru2, DT_LEFT | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
}

static void OnPaint()
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(g_hwnd, &ps);
    if (!hdc) return;

    EnsureBackbuffer(hdc);
    if (g_memDC && g_memBmp) {
        DrawPanel(g_memDC);
        BitBlt(hdc, 0, 0, g_width, g_height, g_memDC, 0, 0, SRCCOPY);
    }

    EndPaint(g_hwnd, &ps);
}

// -------------------------------------------------------------- positioning

// Position the panel next to the clock, following the actual taskbar edge
// (bottom, top, left or right). Returns false if the taskbar rectangle is not
// usable (for example, it is on another monitor or auto-hidden), so the caller
// can fall back to the work-area corner.
static bool TaskbarPanelPosition(int* outX, int* outY)
{
    APPBARDATA abd{};
    abd.cbSize = sizeof(abd);
    if (!SHAppBarMessage(ABM_GETTASKBARPOS, &abd))
        return false;

    RECT tb = abd.rc;
    int tw = tb.right - tb.left;
    int th = tb.bottom - tb.top;
    if (tw <= 0 || th <= 0)
        return false;

    POINT origin = { 0, 0 };
    HMONITOR primary = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!primary || !GetMonitorInfoW(primary, &mi))
        return false;
    RECT mon = mi.rcMonitor;

    // The panel lives on the primary monitor; ignore a taskbar elsewhere.
    if (tb.right <= mon.left || tb.left >= mon.right ||
        tb.bottom <= mon.top || tb.top >= mon.bottom)
        return false;

    const int gap = S(6);
    int x, y;

    if (abd.uEdge == ABE_BOTTOM || abd.uEdge == ABE_TOP) {
        // An auto-hidden taskbar reports only a thin sliver; use the fallback.
        if (th < S(24)) return false;
        x = tb.right - g_width - gap;
        y = (abd.uEdge == ABE_BOTTOM) ? tb.top - g_height - gap
                                      : tb.bottom + gap;
    } else {
        if (tw < S(24)) return false;
        x = (abd.uEdge == ABE_LEFT) ? tb.right + gap
                                    : tb.left - g_width - gap;
        y = tb.bottom - g_height - gap;
    }

    // Never let the panel leave the primary monitor.
    if (x < mon.left + gap) x = mon.left + gap;
    if (y < mon.top + gap)  y = mon.top + gap;
    if (x + g_width  > mon.right  - gap) x = mon.right  - gap - g_width;
    if (y + g_height > mon.bottom - gap) y = mon.bottom - gap - g_height;

    *outX = x;
    *outY = y;
    return true;
}

static void ApplyPlacement(bool force)
{
    int x = 0, y = 0;
    if (!TaskbarPanelPosition(&x, &y)) {
        RECT work{};
        if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0))
            return;
        x = work.right  - g_width  - S(6);
        y = work.bottom - g_height - S(6);
    }

    RECT cur{};
    GetWindowRect(g_hwnd, &cur);
    bool sizeChanged = (cur.right - cur.left != g_width) || (cur.bottom - cur.top != g_height);
    bool posChanged  = (cur.left != x) || (cur.top != y);

    if (force || sizeChanged || posChanged) {
        // Visibility is managed separately (full-screen hiding); do not force
        // the window visible here.
        SetWindowPos(g_hwnd, HWND_TOPMOST, x, y, g_width, g_height, SWP_NOACTIVATE);

        if (force || sizeChanged) {
            HRGN rgn = CreateRoundRectRgn(0, 0, g_width + 1, g_height + 1, S(8), S(8));
            SetWindowRgn(g_hwnd, rgn, TRUE);
        }
    }
}

// --------------------------------------------------------- full-screen check

static bool IsShellClass(const wchar_t* cls)
{
    return !lstrcmpiW(cls, L"Progman") ||
           !lstrcmpiW(cls, L"WorkerW") ||
           !lstrcmpiW(cls, L"Shell_TrayWnd") ||
           !lstrcmpiW(cls, L"Shell_SecondaryTrayWnd") ||
           !lstrcmpiW(cls, L"MultitaskingViewFrame") ||
           !lstrcmpiW(cls, L"XamlExplorerHostIslandWindow") ||
           !lstrcmpiW(cls, L"TopLevelWindowForOverflowXamlIsland") ||
           !lstrcmpiW(cls, L"Xaml_WindowedPopupClass") ||
           !lstrcmpiW(cls, L"Windows.UI.Core.CoreWindow");
}

// Shell UI lives in explorer.exe and a few companion processes. Their windows
// (Start, search, task view, flyouts, desktop) can cover the whole monitor but
// are not full-screen applications, so they must not hide the panel.
static bool IsShellProcess(DWORD pid)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h)
        return false;

    wchar_t path[1024];
    DWORD cch = (DWORD)(sizeof(path) / sizeof(path[0]));
    bool shell = false;
    if (QueryFullProcessImageNameW(h, 0, path, &cch)) {
        const wchar_t* base = path;
        for (const wchar_t* p = path; *p; ++p) {
            if (*p == L'\\' || *p == L'/')
                base = p + 1;
        }
        shell = !lstrcmpiW(base, L"explorer.exe") ||
                !lstrcmpiW(base, L"TextInputHost.exe") ||
                !lstrcmpiW(base, L"ShellHost.exe") ||
                !lstrcmpiW(base, L"ShellExperienceHost.exe") ||
                !lstrcmpiW(base, L"StartMenuExperienceHost.exe") ||
                !lstrcmpiW(base, L"SearchHost.exe") ||
                !lstrcmpiW(base, L"SearchApp.exe");
    }
    CloseHandle(h);
    return shell;
}

static bool IsForegroundFullscreen()
{
    HWND fg = GetForegroundWindow();
    if (!fg || fg == g_hwnd)
        return false;

    wchar_t cls[64] = L"";
    GetClassNameW(fg, cls, 64);
    if (IsShellClass(cls))
        return false;

    if (IsIconic(fg))
        return false;

    int cloaked = 0;
    if (DwmGetWindowAttribute(fg, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)) == S_OK && cloaked != 0)
        return false;

    RECT wr{};
    if (DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr)) != S_OK) {
        if (!GetWindowRect(fg, &wr))
            return false;
    }

    HMONITOR mon = MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!mon || !GetMonitorInfoW(mon, &mi))
        return false;
    if (!(mi.dwFlags & MONITORINFOF_PRIMARY))
        return false;

    bool covers = wr.left   <= mi.rcMonitor.left &&
                  wr.top    <= mi.rcMonitor.top &&
                  wr.right  >= mi.rcMonitor.right &&
                  wr.bottom >= mi.rcMonitor.bottom;
    if (!covers)
        return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid != 0 && IsShellProcess(pid))
        return false;

    return true;
}

static void UpdateFullscreenVisibility()
{
    bool hide = IsForegroundFullscreen();
    if (hide == g_hiddenByFullscreen)
        return;

    g_hiddenByFullscreen = hide;
    if (hide) {
        ShowWindow(g_hwnd, SW_HIDE);
    } else {
        g_tickCount = 0;
        ApplyPlacement(true);
        ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
        InvalidateRect(g_hwnd, nullptr, FALSE);
    }
}

// ---------------------------------------------------------------- counters

static bool SumAllInterfaces(ULONG64* in, ULONG64* out)
{
    PMIB_IF_TABLE2 table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR || !table)
        return false;

    bool found = false;
    for (int pass = 0; pass < 2 && !found; ++pass) {
        ULONG64 i = 0, o = 0;
        for (ULONG k = 0; k < table->NumEntries; ++k) {
            const MIB_IF_ROW2& row = table->Table[k];
            if (row.OperStatus != IfOperStatusUp) continue;
            if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK) continue;
            if (pass == 0 && !row.InterfaceAndOperStatusFlags.HardwareInterface) continue;
            i += row.InOctets;
            o += row.OutOctets;
            found = true;
        }
        if (found) { *in = i; *out = o; }
    }

    FreeMibTable(table);
    return found;
}

static bool QueryCounters(ULONG64* in, ULONG64* out, DWORD* ifIndex, wchar_t* alias, int cch)
{
    IPAddr dst = 0x08080808; // 8.8.8.8 in network byte order
    NET_IFINDEX idx = 0;
    *ifIndex = 0;

    if (GetBestInterface(dst, &idx) == NO_ERROR && idx != 0) {
        MIB_IF_ROW2 row{};
        row.InterfaceIndex = idx;
        if (GetIfEntry2(&row) == NO_ERROR && row.OperStatus == IfOperStatusUp) {
            *in = row.InOctets;
            *out = row.OutOctets;
            *ifIndex = idx;
            lstrcpynW(alias, row.Alias, cch);
            if (!alias[0]) lstrcpynW(alias, row.Description, cch);
            return true;
        }
    }

    if (SumAllInterfaces(in, out)) {
        lstrcpynW(alias, L"все сети", cch);
        return true;
    }

    lstrcpynW(alias, L"нет сети", cch);
    return false;
}

static bool SetDisplayedValues()
{
    double up = g_upMbps;
    double down = g_downMbps;
    if (up > 9999.9) up = 9999.9;
    if (down > 9999.9) down = 9999.9;
    if (up < 0.05) up = 0.0;
    if (down < 0.05) down = 0.0;

    wchar_t upText[32], downText[32];
    swprintf(upText,   32, L"%6.1f", up);
    swprintf(downText, 32, L"%6.1f", down);

    bool changed = wcscmp(upText, g_numUp) != 0 || wcscmp(downText, g_numDown) != 0;
    if (changed) {
        wcscpy(g_numUp, upText);
        wcscpy(g_numDown, downText);
    }
    return changed;
}

static bool SampleCounters(bool reset)
{
    ULONGLONG now = GetTickCount64();
    ULONG64 in = 0, out = 0;
    DWORD idx = 0;

    if (!QueryCounters(&in, &out, &idx, g_ifAlias, 256)) {
        g_haveSample = false;
        g_ifIndex = 0;
        g_upMbps = g_downMbps = 0.0;
        return SetDisplayedValues();
    }

    bool ifChanged = (idx != g_ifIndex);
    g_ifIndex = idx;

    if (reset || !g_haveSample || ifChanged) {
        g_lastIn = in;
        g_lastOut = out;
        g_lastTick = now;
        g_haveSample = true;
        if (reset || ifChanged) {
            g_upMbps = g_downMbps = 0.0;
            return SetDisplayedValues();
        }
        return false;
    }

    double dt = (double)(now - g_lastTick) / 1000.0;
    if (dt < 0.05 || dt > 60.0) dt = 1.0;

    double upInst = 0.0, downInst = 0.0;
    if (out >= g_lastOut)
        upInst = (double)(out - g_lastOut) * 8.0 / dt / 1000000.0;
    if (in >= g_lastIn)
        downInst = (double)(in - g_lastIn) * 8.0 / dt / 1000000.0;

    // Light smoothing so the numbers stay readable while remaining responsive.
    g_upMbps   = g_upMbps   * 0.40 + upInst   * 0.60;
    g_downMbps = g_downMbps * 0.40 + downInst * 0.60;
    if (g_upMbps   < 0.02) g_upMbps   = 0.0;
    if (g_downMbps < 0.02) g_downMbps = 0.0;

    g_lastIn = in;
    g_lastOut = out;
    g_lastTick = now;

    return SetDisplayedValues();
}

// ---------------------------------------------------------------- autostart

static bool GetCurrentExeQuoted(wchar_t* out, int cch)
{
    wchar_t path[32768];
    DWORD n = GetModuleFileNameW(nullptr, path, (DWORD)(sizeof(path) / sizeof(path[0])));
    if (n == 0 || n >= (DWORD)(sizeof(path) / sizeof(path[0])))
        return false;
    int len = swprintf(out, cch, L"\"%ls\"", path);
    return len > 0 && len < cch;
}

static bool IsAutoStartEnabled()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
        return false;

    LONG r = RegQueryValueExW(key, kAutoStartValue, nullptr, nullptr, nullptr, nullptr);
    RegCloseKey(key);
    return r == ERROR_SUCCESS;
}

// If autostart is enabled but the exe was moved, update the Run entry to the
// current path. Never creates the entry: autostart stays strictly opt-in.
static void EnsureAutoStartPath()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key) != ERROR_SUCCESS)
        return;

    DWORD type = 0, cb = 0;
    if (RegQueryValueExW(key, kAutoStartValue, nullptr, &type, nullptr, &cb) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ) && cb > 0 &&
        cb <= 32768 * sizeof(wchar_t)) {
        wchar_t existing[32768];
        existing[0] = L'\0';
        DWORD got = cb;
        if (RegQueryValueExW(key, kAutoStartValue, nullptr, &type, (BYTE*)existing, &got) == ERROR_SUCCESS) {
            existing[(sizeof(existing) / sizeof(existing[0])) - 1] = L'\0';

            wchar_t quoted[32772];
            if (GetCurrentExeQuoted(quoted, 32772) && lstrcmpiW(existing, quoted) != 0) {
                RegSetValueExW(key, kAutoStartValue, 0, REG_SZ, (const BYTE*)quoted,
                               (DWORD)((wcslen(quoted) + 1) * sizeof(wchar_t)));
            }
        }
    }

    RegCloseKey(key);
}

static void ToggleAutoStart()
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE | KEY_QUERY_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;

    if (IsAutoStartEnabled()) {
        RegDeleteValueW(key, kAutoStartValue);
    } else {
        wchar_t quoted[32772];
        if (GetCurrentExeQuoted(quoted, 32772)) {
            RegSetValueExW(key, kAutoStartValue, 0, REG_SZ,
                           (const BYTE*)quoted,
                           (DWORD)((wcslen(quoted) + 1) * sizeof(wchar_t)));
        }
    }

    RegCloseKey(key);
}

// ---------------------------------------------------------- click-through

static bool LoadClickThroughSetting()
{
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS)
        return false;

    DWORD val = 0, cb = sizeof(val), type = 0;
    LONG r = RegQueryValueExW(key, kClickThroughValue, nullptr, &type, (BYTE*)&val, &cb);
    RegCloseKey(key);
    return r == ERROR_SUCCESS && type == REG_DWORD && cb == sizeof(val) && val != 0;
}

static void SaveClickThroughSetting(bool on)
{
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;

    DWORD val = on ? 1 : 0;
    RegSetValueExW(key, kClickThroughValue, 0, REG_DWORD, (const BYTE*)&val, sizeof(val));
    RegCloseKey(key);
}

static void ApplyClickThrough()
{
    LONG_PTR ex = GetWindowLongPtrW(g_hwnd, GWL_EXSTYLE);
    if (g_clickThrough)
        ex |= (WS_EX_LAYERED | WS_EX_TRANSPARENT);
    else
        ex &= ~(LONG_PTR)(WS_EX_LAYERED | WS_EX_TRANSPARENT);
    SetWindowLongPtrW(g_hwnd, GWL_EXSTYLE, ex);
    SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    if (g_clickThrough) {
        // A WS_EX_LAYERED window without attributes is not displayed by DWM.
        // An explicit opaque alpha keeps the panel visible while it ignores
        // mouse input.
        SetLayeredWindowAttributes(g_hwnd, 0, 255, LWA_ALPHA);
    }
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

// -------------------------------------------------------------------- tray

static void AddTrayIcon()
{
    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    lstrcpynW(g_nid.szTip, L"NetMeter — скорость сети",
              (int)(sizeof(g_nid.szTip) / sizeof(g_nid.szTip[0])));

    g_trayAdded = Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE;
}

static void RemoveTrayIcon()
{
    if (g_trayAdded) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_trayAdded = false;
    }
}

// ------------------------------------------------------------------- menu

static void ShowContextMenu()
{
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    wchar_t net[300];
    swprintf(net, 300, L"Сеть: %ls", g_ifAlias[0] ? g_ifAlias : L"—");
    AppendMenuW(menu, MF_STRING | MF_DISABLED, IDM_INFO, net);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_clickThrough ? MF_CHECKED : 0), IDM_CLICKTHROUGH,
                L"Не перехватывать клики мыши");
    AppendMenuW(menu, MF_STRING | (IsAutoStartEnabled() ? MF_CHECKED : 0), IDM_AUTOSTART,
                L"Запускать при входе");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Выход");

    POINT pt{};
    GetCursorPos(&pt);

    SetForegroundWindow(g_hwnd);
    int cmd = (int)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                  pt.x, pt.y, 0, g_hwnd, nullptr);
    DestroyMenu(menu);

    if (cmd == IDM_CLICKTHROUGH) {
        g_clickThrough = !g_clickThrough;
        SaveClickThroughSetting(g_clickThrough);
        ApplyClickThrough();
    } else if (cmd == IDM_AUTOSTART) {
        ToggleAutoStart();
    } else if (cmd == IDM_EXIT) {
        DestroyWindow(g_hwnd);
    }

    PostMessageW(g_hwnd, WM_NULL, 0, 0);
}

// ------------------------------------------------------------------- window

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_CREATE:
        g_hwnd = hwnd;
        g_dpi = (int)GetDpiForWindow(hwnd);
        if (g_dpi == 0) g_dpi = 96;
        RebuildFonts();
        UpdateMetrics();
        SampleCounters(true);
        ApplyPlacement(true);
        // Coalescable timer (100 ms tolerance) lets Windows batch the wake-up
        // with other timers, which is friendlier to the battery.
        if (!SetCoalescableTimer(hwnd, kTimerId, 1000, nullptr, 100))
            SetTimer(hwnd, kTimerId, 1000, nullptr);
        return 0;

    case WM_TIMER:
        if (wParam == kTimerId) {
            UpdateFullscreenVisibility();

            bool changed = SampleCounters(false);
            if (!g_hiddenByFullscreen && ++g_tickCount >= 5) {
                g_tickCount = 0;
                ApplyPlacement(false);
            }
            if (changed && !g_hiddenByFullscreen)
                InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_TRAYICON: {
        UINT ev = LOWORD(lParam);
        if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU)
            ShowContextMenu();
        return 0;
    }

    case WM_PAINT:
        OnPaint();
        return 0;

    case WM_ERASEBKGND:
        return 1;

    case WM_RBUTTONUP:
        ShowContextMenu();
        return 0;

    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_DPICHANGED: {
        g_dpi = HIWORD(wParam);
        RebuildFonts();
        UpdateMetrics();
        ApplyPlacement(true);
        InvalidateRect(hwnd, nullptr, TRUE);
        return 0;
    }

    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:
        ApplyPlacement(true);
        return 0;

    case WM_POWERBROADCAST:
        if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
            g_haveSample = false;
            g_upMbps = g_downMbps = 0.0;
            SetDisplayedValues();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return TRUE;

    case WM_DESTROY:
        RemoveTrayIcon();
        KillTimer(hwnd, kTimerId);
        if (g_memDC) {
            if (g_memBmp) SelectObject(g_memDC, g_memBmpOld);
            if (g_memBmp) DeleteObject(g_memBmp);
            DeleteDC(g_memDC);
            g_memDC = nullptr;
            g_memBmp = nullptr;
        }
        if (g_fontNum)  { DeleteObject(g_fontNum);  g_fontNum = nullptr; }
        if (g_fontUnit) { DeleteObject(g_fontUnit); g_fontUnit = nullptr; }
        PostQuitMessage(0);
        return 0;
    }

    if (msg == g_taskbarCreatedMsg && g_taskbarCreatedMsg != 0) {
        // Explorer restarted: the tray icon must be re-added, and the panel
        // has to be shown again unless a full-screen app is in the foreground.
        AddTrayIcon();
        if (!g_hiddenByFullscreen) {
            ApplyPlacement(true);
            ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
        }
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int)
{
    // One instance is enough.
    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\NetMeter_SingleInstance");
    if (mutex && GetLastError() == ERROR_ALREADY_EXISTS)
        return 0;

    // Self-heal the autostart entry if the exe was moved (opt-in only).
    EnsureAutoStartPath();

    // Per-monitor DPI awareness. The manifest already declares it; this call is
    // a fallback and simply fails if the awareness was set at process start.
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);

    g_clickThrough = LoadClickThroughSetting();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInstance, MAKEINTRESOURCEW(1));
    wc.hIconSm = wc.hIcon;
    wc.lpszClassName = kClassName;
    if (!RegisterClassExW(&wc))
        return 1;

    g_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");

    // Always create a normal (non-layered) window first. Click-through is
    // applied below after the window has been painted once: a window created
    // with WS_EX_LAYERED but without layered attributes is not displayed.
    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kClassName, L"NetMeter", WS_POPUP,
        0, 0, g_width, g_height,
        nullptr, nullptr, hInstance, nullptr);
    if (!hwnd)
        return 1;

    // Ask DWM for a dark frame where supported; harmless on older builds.
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));

    AddTrayIcon();

    g_hiddenByFullscreen = IsForegroundFullscreen();
    if (!g_hiddenByFullscreen) {
        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        UpdateWindow(hwnd);
    }

    if (g_clickThrough)
        ApplyClickThrough();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    if (mutex) CloseHandle(mutex);
    return 0;
}
