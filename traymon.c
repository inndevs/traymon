// TrayMon - tiny CPU / RAM / GPU tray monitor. No CRT, pure Win32.
// Tray icons: CPU % (blue), RAM % (purple), GPU % (green); turn red at >= 90%.
// GPU is the busiest engine of the busiest adapter, as in Task Manager.
// Hover for details, right-click for menu. Refreshes every 5 seconds.

#define WIN32_LEAN_AND_MEAN
#define UNICODE
#include <windows.h>
#include <shellapi.h>
#include <imm.h>
#include <intrin.h>
typedef LONG NTSTATUS;
#include <d3dkmthk.h>

#pragma function(memset)
void *memset(void *d, int c, size_t n) { __stosb((unsigned char *)d, (unsigned char)c, n); return d; }

#define WM_TRAY      (WM_APP + 1)
#define REFRESH_MS   5000
#define SLACK_MS     1000   // lets Windows batch our wakeup with others
#define ID_AUTOSTART 1
#define ID_EXIT      2
#define MAX_GPUS     4
#define MAX_NODES    64

static const WCHAR RUNKEY[]  = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static const WCHAR APPNAME[] = L"TrayMon";

static HWND      g_hwnd;
static UINT      g_taskbarCreated;
static int       g_shown[3] = { -1, -1, -1 };   // number each icon displays, -1 = none
static WCHAR     g_tip[512];     // current tooltip; Windows shows the first 127 characters
static UINT      g_tipOld;       // bit per icon whose tooltip is behind g_tip
static int       g_hover = -1;   // icon last hovered, and where
static POINT     g_hoverPt;
static ULONGLONG g_idle, g_total;

static ULONGLONG FT(FILETIME f) { return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime; }

typedef struct {
    LUID      luid;
    WCHAR     name[32];
    int       load;                 // percent
    ULONGLONG time;                 // time of last sample, 0 = none yet
    ULONG     probe;                // never-used engine checked last
    ULONGLONG running[MAX_NODES];   // busy time per engine at last sample
} GPU;

static GPU g_gpu[MAX_GPUS];
static int g_gpus;

static BOOL QueryAdapter(D3DKMT_HANDLE h, KMTQUERYADAPTERINFOTYPE type, void *data, UINT size)
{
    D3DKMT_QUERYADAPTERINFO q;
    memset(&q, 0, sizeof q);
    q.hAdapter = h;
    q.Type = type;
    q.pPrivateDriverData = data;
    q.PrivateDriverDataSize = size;
    return D3DKMTQueryAdapterInfo(&q) >= 0;
}

static void FindGpus(void)
{
    static D3DKMT_ADAPTERINFO list[MAX_ENUM_ADAPTERS];
    static D3DKMT_ADAPTERREGISTRYINFO reg;
    D3DKMT_ENUMADAPTERS2 e;
    memset(&e, 0, sizeof e);
    e.NumAdapters = MAX_ENUM_ADAPTERS;
    e.pAdapters = list;
    g_gpus = 0;
    if (D3DKMTEnumAdapters2(&e) < 0) return;

    for (ULONG i = 0; i < e.NumAdapters; i++) {
        D3DKMT_ADAPTERTYPE t;
        t.Value = 0;
        // Real GPUs only: skip the software renderer and virtual displays.
        if (g_gpus < MAX_GPUS && QueryAdapter(list[i].hAdapter, KMTQAITYPE_ADAPTERTYPE, &t, sizeof t)
            && t.RenderSupported && !t.SoftwareDevice && !t.IndirectDisplayDevice) {
            GPU *g = &g_gpu[g_gpus++];
            memset(g, 0, sizeof *g);
            g->luid = list[i].AdapterLuid;
            BOOL named = QueryAdapter(list[i].hAdapter, KMTQAITYPE_ADAPTERREGISTRYINFO, &reg, sizeof reg);
            lstrcpynW(g->name, named && reg.AdapterString[0] ? reg.AdapterString : L"GPU", ARRAYSIZE(g->name));
        }
        D3DKMT_CLOSEADAPTER c = { list[i].hAdapter };
        D3DKMTCloseAdapter(&c);
    }
}

// Returns FALSE if the adapter is gone (driver update or reset).
static BOOL SampleGpu(GPU *g)
{
    D3DKMT_QUERYSTATISTICS q;
    memset(&q, 0, sizeof q);
    q.Type = D3DKMT_QUERYSTATISTICS_ADAPTER;
    q.AdapterLuid = g->luid;
    if (D3DKMTQueryStatistics(&q) < 0) return FALSE;
    ULONG nodes = q.QueryResult.AdapterInformation.NodeCount;
    if (nodes > MAX_NODES) nodes = MAX_NODES;

    // Each query makes the driver read GPU clocks, which is slow (0.2 ms on NVIDIA).
    // So engines that were never used since boot take turns, one per refresh.
    ULONG probe = nodes;
    for (ULONG k = 1; k <= nodes && probe == nodes; k++)
        if (!g->running[(g->probe + k) % nodes]) probe = (g->probe + k) % nodes;

    ULONGLONG now, busiest = 0;
    QueryUnbiasedInterruptTime(&now);   // 100 ns units, excludes sleep
    for (ULONG n = 0; n < nodes; n++) {
        if (g->time && !g->running[n] && n != probe) continue;
        memset(&q, 0, sizeof q);
        q.Type = D3DKMT_QUERYSTATISTICS_NODE;
        q.AdapterLuid = g->luid;
        q.QueryNode.NodeId = n;
        if (D3DKMTQueryStatistics(&q) < 0) continue;
        ULONGLONG run = (ULONGLONG)q.QueryResult.NodeInformation.GlobalInformation.RunningTime.QuadPart;
        if (g->running[n] && run > g->running[n] && run - g->running[n] > busiest) busiest = run - g->running[n];
        g->running[n] = run;
    }
    ULONGLONG dt = now - g->time;
    ULONGLONG load = g->time && dt ? (busiest * 100 + dt / 2) / dt : 0;
    g->load = load > 100 ? 100 : (int)load;
    g->time = now;
    g->probe = probe;
    return TRUE;
}

static int SampleGpus(void)
{
    int max = 0;
    BOOL ok = g_gpus > 0;
    for (int i = 0; i < g_gpus; i++) {
        if (!SampleGpu(&g_gpu[i])) ok = FALSE;
        else if (g_gpu[i].load > max) max = g_gpu[i].load;
    }
    if (!ok) {   // first run or adapter lost: (re)scan and take a baseline
        FindGpus();
        for (int i = 0; i < g_gpus; i++) SampleGpu(&g_gpu[i]);
    }
    return max;
}

static HICON MakeIcon(int value, COLORREF bg)
{
    int sz = GetSystemMetrics(SM_CXSMICON), rad = sz / 4;
    HDC screen = GetDC(NULL), dc = CreateCompatibleDC(screen);
    HBITMAP color = CreateCompatibleBitmap(screen, sz, sz);
    HBITMAP mask  = CreateBitmap(sz, sz, 1, 1, NULL);
    ReleaseDC(NULL, screen);

    // Mask: white = transparent, black = opaque (rounded square).
    HGDIOBJ oldBmp = SelectObject(dc, mask);
    HGDIOBJ oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
    PatBlt(dc, 0, 0, sz, sz, WHITENESS);
    HGDIOBJ oldBr = SelectObject(dc, GetStockObject(BLACK_BRUSH));
    RoundRect(dc, 0, 0, sz + 1, sz + 1, rad, rad);

    // Color: black outside the shape, filled background inside.
    SelectObject(dc, color);
    PatBlt(dc, 0, 0, sz, sz, BLACKNESS);
    HBRUSH br = CreateSolidBrush(bg);
    SelectObject(dc, br);
    RoundRect(dc, 0, 0, sz + 1, sz + 1, rad, rad);
    SelectObject(dc, oldBr);
    SelectObject(dc, oldPen);
    DeleteObject(br);

    WCHAR txt[4];
    wsprintfW(txt, L"%d", value > 99 ? 99 : value);
    HFONT font = CreateFontW(-(sz * 13 / 16), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                             ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(255, 255, 255));
    // Drawing glyphs directly keeps Windows from loading its text layout DLL (300 KB).
    WORD glyph[4];
    SIZE ext;
    int len = lstrlenW(txt);
    GetGlyphIndicesW(dc, txt, len, glyph, 0);
    GetTextExtentPointI(dc, glyph, len, &ext);
    ExtTextOutW(dc, (sz - ext.cx) / 2, (sz - ext.cy) / 2, ETO_GLYPH_INDEX, NULL, (WCHAR *)glyph, len, NULL);
    SelectObject(dc, oldFont);
    DeleteObject(font);
    SelectObject(dc, oldBmp);
    DeleteDC(dc);

    ICONINFO ii = { TRUE, 0, 0, mask, color };
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

// Explorer copies the icon. A NULL icon updates only the tooltip.
static BOOL SetTray(int i, HICON icon, BOOL add)
{
    NOTIFYICONDATAW n;
    memset(&n, 0, sizeof n);
    n.cbSize = sizeof n;
    n.hWnd = g_hwnd;
    n.uID = i + 1;
    n.uFlags = NIF_TIP | (icon ? NIF_ICON | NIF_MESSAGE : 0);
    n.uCallbackMessage = WM_TRAY;
    n.hIcon = icon;
    lstrcpynW(n.szTip, g_tip, ARRAYSIZE(n.szTip));
    g_tipOld &= ~(1u << i);
    if (!add && Shell_NotifyIconW(NIM_MODIFY, &n)) return TRUE;
    return icon && Shell_NotifyIconW(NIM_ADD, &n);
}

static void Update(BOOL add)
{
    FILETIME fi, fk, fu;
    GetSystemTimes(&fi, &fk, &fu);
    ULONGLONG idle = FT(fi), total = FT(fk) + FT(fu);   // kernel time includes idle
    ULONGLONG di = idle - g_idle, dt = total - g_total;
    g_idle = idle;
    g_total = total;
    int cpu = dt ? (int)(((dt - di) * 100 + dt / 2) / dt) : 0;

    MEMORYSTATUSEX m;
    m.dwLength = sizeof m;
    GlobalMemoryStatusEx(&m);
    int ram = (int)m.dwMemoryLoad;
    int used = (int)(((m.ullTotalPhys - m.ullAvailPhys) * 10) >> 30);   // tenths of GB
    int tot  = (int)((m.ullTotalPhys * 10) >> 30);

    int gpu = SampleGpus();

    int len = wsprintfW(g_tip, L"CPU %d%%\nRAM %d%%  (%d.%d / %d.%d GB)", cpu, ram, used / 10, used % 10, tot / 10, tot % 10);
    for (int i = 0; i < g_gpus; i++)
        len += wsprintfW(g_tip + len, L"\n%s %d%%", g_gpu[i].name, g_gpu[i].load);

    int val[3] = { cpu, ram, gpu };
    COLORREF col[3] = { RGB(0, 103, 192), RGB(122, 46, 160), RGB(16, 124, 65) };
    POINT pt = { 0, 0 };
    GetCursorPos(&pt);
    g_tipOld = 7;

    // Every call below costs Explorer more CPU than it costs us, so only send what is visible:
    // icons whose number changed, and the tooltip under a resting mouse. Others update on hover.
    for (int i = 3; i-- > 0;) {   // last one first: Windows places newer icons to the left
        if (i == 2 && !g_gpus && g_shown[2] < 0) continue;   // no GPU found
        if (add || val[i] != g_shown[i]) {
            HICON icon = MakeIcon(val[i], val[i] >= 90 ? RGB(196, 43, 28) : col[i]);
            g_shown[i] = SetTray(i, icon, add) ? val[i] : -1;
            DestroyIcon(icon);
        } else if (i == g_hover && pt.x == g_hoverPt.x && pt.y == g_hoverPt.y) {
            SetTray(i, NULL, FALSE);
        }
    }
}

// The mouse moved over an icon: bring its tooltip up to date.
static void Hover(int i)
{
    g_hover = i;
    GetCursorPos(&g_hoverPt);
    if (g_tipOld & (1u << i)) SetTray(i, NULL, FALSE);
}

static BOOL AutostartEnabled(void)
{
    return RegGetValueW(HKEY_CURRENT_USER, RUNKEY, APPNAME, RRF_RT_REG_SZ, NULL, NULL, NULL) == ERROR_SUCCESS;
}

static void ToggleAutostart(void)
{
    if (AutostartEnabled()) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, RUNKEY, APPNAME);
    } else {
        WCHAR path[MAX_PATH + 3];
        path[0] = L'"';
        DWORD len = GetModuleFileNameW(NULL, path + 1, MAX_PATH);
        path[len + 1] = L'"';
        path[len + 2] = 0;
        RegSetKeyValueW(HKEY_CURRENT_USER, RUNKEY, APPNAME, REG_SZ, path, (len + 3) * sizeof(WCHAR));
    }
}

static void ShowMenu(void)
{
    POINT pt;
    GetCursorPos(&pt);
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, AutostartEnabled() ? MF_CHECKED : MF_UNCHECKED, ID_AUTOSTART, L"Start with Windows");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, ID_EXIT, L"Exit");
    SetForegroundWindow(g_hwnd);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_hwnd, NULL);
    PostMessageW(g_hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (cmd == ID_AUTOSTART) ToggleAutostart();
    else if (cmd == ID_EXIT) DestroyWindow(g_hwnd);
}

static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_TIMER:
        Update(FALSE);
        return 0;
    case WM_TRAY:
        if (lp == WM_MOUSEMOVE) Hover((int)wp - 1);
        else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) ShowMenu();
        return 0;
    case WM_DESTROY: {
        NOTIFYICONDATAW n;
        memset(&n, 0, sizeof n);
        n.cbSize = sizeof n;
        n.hWnd = h;
        for (n.uID = 1; n.uID <= 3; n.uID++) Shell_NotifyIconW(NIM_DELETE, &n);
        PostQuitMessage(0);
        return 0;
    }
    }
    if (msg == g_taskbarCreated && msg) {   // Explorer restarted: re-add icons
        Update(TRUE);
        return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void WinMainCRTStartup(void)
{
    CreateMutexW(NULL, TRUE, L"TrayMon.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) ExitProcess(0);

    SetProcessDPIAware();
    ImmDisableIME((DWORD)-1);   // no text input, so skip loading the input method DLL
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSW wc;
    memset(&wc, 0, sizeof wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = APPNAME;
    RegisterClassW(&wc);
    g_hwnd = CreateWindowW(APPNAME, APPNAME, 0, 0, 0, 0, 0, NULL, NULL, wc.hInstance, NULL);

    Update(TRUE);
    SetCoalescableTimer(g_hwnd, 1, REFRESH_MS, NULL, SLACK_MS);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) DispatchMessageW(&msg);
    ExitProcess((UINT)msg.wParam);
}
