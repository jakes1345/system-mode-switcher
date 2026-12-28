// Obsidian Citadel for Windows: the window, the tray icon and the background threads.
#include "os_windows.h"

#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <objidl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uxtheme.h>
#include <algorithm>
using std::max;
using std::min;
#include <gdiplus.h>

#include <atomic>
#include <cwchar>
#include <iterator>
#include <memory>
#include <thread>
#include <utility>

using namespace citadel;

namespace {

constexpr wchar_t kClass[] = L"ObsidianCitadelWindow";
constexpr wchar_t kTitle[] = L"Obsidian Citadel";
constexpr UINT WM_SNAPSHOT = WM_APP + 1, WM_SWITCHED = WM_APP + 2, WM_TRAY = WM_APP + 3;
enum { ID_GO = 100, ID_COPY, ID_APPS, ID_OPTIONS, ID_LOG, ID_LABEL_APPS, ID_LABEL_OPTIONS, ID_LABEL_LOG };
enum { CMD_OPEN = 1, CMD_TOGGLE, CMD_QUIT };

// Same palette as the Linux dashboard
constexpr COLORREF kVoid = RGB(6, 10, 16), kPanel = RGB(10, 15, 26), kSurface = RGB(17, 24, 39);
constexpr COLORREF kCyan = RGB(0, 212, 255), kRose = RGB(244, 63, 94), kAmber = RGB(245, 158, 11), kGreen = RGB(16, 185, 129);
constexpr COLORREF kText = RGB(241, 245, 249), kText2 = RGB(148, 163, 184), kMuted = RGB(110, 125, 148), kLine = RGB(38, 50, 70);

struct Snapshot {
    Sample sample;
    bool hasApps = false;
    std::vector<AppInfo> apps;
    std::wstring gpuName;
};

struct Row {
    std::wstring exe, name;
    uint64_t bytes = 0;
    bool running = false;
};

struct App {
    HWND wnd = nullptr, go = nullptr, copy = nullptr, apps = nullptr, options = nullptr, log = nullptr;
    HWND labelApps = nullptr, labelOptions = nullptr, labelLog = nullptr;
    HFONT fTitle = nullptr, fSmall = nullptr, fText = nullptr, fBig = nullptr, fButton = nullptr;
    HBRUSH bVoid = nullptr, bPanel = nullptr;
    HIMAGELIST checks = nullptr;
    int dpi = 96;
    UINT taskbarCreated = 0, showMe = 0;

    WindowsOs os;
    std::unique_ptr<Engine> engine;
    Config cfg;
    bool gaming = false, busy = false, filling = false, quitAfterSwitch = false, toldAboutTray = false;

    std::vector<Row> rows;
    std::vector<std::wstring> optionServices;
    Sample now;
    MemoryPeaks peaks;
    std::wstring gpuName;

    std::thread sampler;
    HANDLE wake = nullptr;
    std::atomic<bool> stopping{false};
    std::atomic<int> interval{1000};  // ms between samples, 0 = asleep
    std::atomic<bool> full{true};     // also read GPU load and the app list
} g;

int px(int v) { return MulDiv(v, g.dpi, 96); }

// ── Sampling thread ─────────────────────────────────────────────────────────

void samplerLoop()
{
    Meters meters;
    ULONGLONG lastApps = 0;
    while (!g.stopping) {
        const int every = g.interval;
        if (every > 0) {
            auto snap = std::make_unique<Snapshot>();
            const bool full = g.full;
            snap->sample = meters.sample(full);
            snap->gpuName = meters.gpuName();
            const bool tight = snap->sample.ramTotal && snap->sample.ram >= snap->sample.ramTotal * 0.9;
            const ULONGLONG t = GetTickCount64();
            // While tucked away the app list is only worth its cost when RAM is running out
            if ((full && t - lastApps >= 5000) || (tight && t - lastApps >= 15000) || lastApps == 0) {
                snap->apps = listApps();
                snap->hasApps = true;
                lastApps = t;
            }
            if (PostMessageW(g.wnd, WM_SNAPSHOT, 0, reinterpret_cast<LPARAM>(snap.get()))) snap.release();
        }
        WaitForSingleObject(g.wake, every > 0 ? DWORD(every) : INFINITE);
    }
}

// Fast while someone is looking, slow behind a game, nothing at all when hidden outside Gaming mode
void updateRate()
{
    const bool visible = IsWindowVisible(g.wnd) && !IsIconic(g.wnd);
    const bool front = GetForegroundWindow() == g.wnd;
    const int every = visible ? (front ? 1000 : 3000) : (g.gaming ? 3000 : 0);
    const bool full = visible;
    if (g.interval.exchange(every) != every || g.full.exchange(full) != full) SetEvent(g.wake);
}

// ── Drawing helpers ─────────────────────────────────────────────────────────

Gdiplus::Color gp(COLORREF c) { return Gdiplus::Color(255, GetRValue(c), GetGValue(c), GetBValue(c)); }

void roundRect(Gdiplus::Graphics& gr, const RECT& r, int radius, COLORREF fill, COLORREF border)
{
    const float d = float(radius * 2), x = float(r.left), y = float(r.top), w = float(r.right - r.left - 1), h = float(r.bottom - r.top - 1);
    Gdiplus::GraphicsPath p;
    p.AddArc(x, y, d, d, 180, 90);
    p.AddArc(x + w - d, y, d, d, 270, 90);
    p.AddArc(x + w - d, y + h - d, d, d, 0, 90);
    p.AddArc(x, y + h - d, d, d, 90, 90);
    p.CloseFigure();
    gr.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    Gdiplus::SolidBrush b(gp(fill));
    gr.FillPath(&b, &p);
    Gdiplus::Pen pen(gp(border), 1);
    gr.DrawPath(&pen, &p);
}

void text(HDC dc, const std::wstring& s, RECT r, HFONT f, COLORREF c, UINT flags = DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS)
{
    SelectObject(dc, f);
    SetTextColor(dc, c);
    SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, s.c_str(), int(s.size()), &r, flags | DT_NOPREFIX);
}

HFONT makeFont(int size, int weight)
{
    return CreateFontW(-MulDiv(size, g.dpi, 72), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
}

// Checkbox pictures for the two lists, drawn at the current scale
HIMAGELIST makeChecks()
{
    const int s = px(22);
    HIMAGELIST list = ImageList_Create(s, s, ILC_COLOR32, 2, 0);
    for (int on = 0; on < 2; ++on) {
        Gdiplus::Bitmap bmp(s, s, PixelFormat32bppARGB);
        {
            Gdiplus::Graphics gr(&bmp);
            gr.Clear(gp(kPanel));
            const int pad = px(3);
            roundRect(gr, {pad, pad, s - pad, s - pad}, px(3), on ? kCyan : kSurface, on ? kCyan : kMuted);
            if (on) {
                Gdiplus::Pen pen(gp(kVoid), float(px(2)));
                const float k = float(s);
                const Gdiplus::PointF pts[] = {{k * .29f, k * .51f}, {k * .44f, k * .66f}, {k * .71f, k * .35f}};
                gr.DrawLines(&pen, pts, 3);
            }
        }
        HBITMAP h = nullptr;
        bmp.GetHBITMAP(gp(kPanel), &h);
        ImageList_Add(list, h, nullptr);
        DeleteObject(h);
    }
    return list;
}

struct Layout {
    RECT header, tiles[4], verdict, list, side;
};

Layout layout()
{
    RECT c;
    GetClientRect(g.wnd, &c);
    Layout l{};
    const int pad = px(16), gap = px(10);
    l.header = {0, 0, c.right, px(54)};
    const int top = px(54) + px(74), h = px(92), w = (c.right - 2 * pad - 3 * gap) / 4;
    for (int i = 0; i < 4; ++i) {
        const int x = pad + i * (w + gap);
        l.tiles[i] = {x, top, i == 3 ? c.right - pad : x + w, top + h};
    }
    l.verdict = {pad, top + h + gap, c.right - pad, top + h + gap + px(40)};
    const int y = l.verdict.bottom + px(40), split = pad + (c.right - 2 * pad - gap) * 55 / 100;
    l.list = {pad, y, split, c.bottom - pad};
    l.side = {split + gap, y, c.right - pad, c.bottom - pad};
    return l;
}

void drawTile(HDC dc, Gdiplus::Graphics& gr, const RECT& r, const wchar_t* title, const std::wstring& value,
              const std::wstring& sub, double share)
{
    const COLORREF accent = share >= 0.92 ? kRose : share >= 0.8 ? kAmber : kCyan;
    roundRect(gr, r, px(8), kPanel, kLine);
    const int p = px(12);
    text(dc, title, {r.left + p, r.top + px(8), r.right - p, r.top + px(24)}, g.fSmall, kText2);
    text(dc, value, {r.left + p, r.top + px(24), r.right - p, r.top + px(54)}, g.fBig, share < 0 ? kMuted : kText);
    text(dc, sub, {r.left + p, r.top + px(54), r.right - p, r.top + px(72)}, g.fSmall, kText2);
    const RECT bar{r.left + p, r.bottom - px(13), r.right - p, r.bottom - px(9)};
    HBRUSH bg = CreateSolidBrush(kSurface), fg = CreateSolidBrush(accent);
    FillRect(dc, &bar, bg);
    if (share > 0) {
        RECT f = bar;
        f.right = f.left + int((bar.right - bar.left) * min(share, 1.0));
        FillRect(dc, &f, fg);
    }
    DeleteObject(bg);
    DeleteObject(fg);
}

std::wstring percent(int v) { return v < 0 ? L"n/a" : std::to_wstring(v) + L"%"; }

std::wstring summary()
{
    if (g.busy) return L"Give it a few seconds. Apps get a chance to close by themselves.";
    if (g.gaming) return L"Your background apps, power plan and services go back to how they were.";
    int count = 0;
    uint64_t bytes = 0;
    for (const Row& r : g.rows)
        if (r.running && g.cfg.hasApp(r.exe)) { ++count; bytes += r.bytes; }
    if (count == 0) return L"Tick the apps you want closed while you play, then start.";
    return L"Will close " + std::to_wstring(count) + (count == 1 ? L" app" : L" apps") + L" and free about " + formatBytes(bytes) + L" of RAM.";
}

COLORREF verdictFill() { return diagnose(g.peaks).problem ? RGB(34, 27, 16) : kPanel; }

void paint(HDC dc)
{
    RECT c;
    GetClientRect(g.wnd, &c);
    FillRect(dc, &c, g.bVoid);
    Gdiplus::Graphics gr(dc);
    const Layout l = layout();
    const int pad = px(16);

    HBRUSH head = CreateSolidBrush(kPanel), line = CreateSolidBrush(kLine);
    FillRect(dc, &l.header, head);
    const RECT under{0, l.header.bottom - 1, c.right, l.header.bottom};
    FillRect(dc, &under, line);
    DeleteObject(head);
    DeleteObject(line);
    text(dc, L"OBSIDIAN CITADEL", {pad, 0, c.right / 2, l.header.bottom}, g.fTitle, kCyan);
    const RECT chip{c.right - pad - px(150), px(13), c.right - pad, px(41)};
    const COLORREF mode = g.busy ? kAmber : g.gaming ? kRose : kGreen;
    roundRect(gr, chip, px(6), kSurface, mode);
    text(dc, g.busy ? L"SWITCHING" : g.gaming ? L"GAMING MODE" : L"NORMAL MODE", chip, g.fSmall, mode,
         DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    text(dc, summary(), {pad + px(220), px(54) + px(14), c.right - pad, px(54) + px(60)}, g.fText, kText2,
         DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    const Sample& s = g.now;
    auto share = [](uint64_t a, uint64_t b) { return b ? double(a) / double(b) : -1.0; };
    auto peak = [](uint64_t v, uint64_t total) { return L"of " + formatBytes(total) + L", peak " + formatBytes(v); };
    drawTile(dc, gr, l.tiles[0], L"PROCESSOR", percent(s.cpu), L"in use", s.cpu < 0 ? -1 : s.cpu / 100.0 * 0.79);
    drawTile(dc, gr, l.tiles[1], L"RAM", s.ramTotal ? formatBytes(s.ram) : L"n/a",
             s.ramTotal ? peak(g.peaks.ram, s.ramTotal) : L"", share(s.ram, s.ramTotal));
    drawTile(dc, gr, l.tiles[2], L"GRAPHICS CARD", percent(s.gpu), g.gpuName, s.gpu < 0 ? -1 : s.gpu / 100.0 * 0.79);
    drawTile(dc, gr, l.tiles[3], L"VIDEO MEMORY", s.vramKnown ? formatBytes(s.vram) : L"n/a",
             s.vramKnown ? peak(g.peaks.vram, s.vramTotal) : L"Windows doesn't report it", s.vramKnown ? share(s.vram, s.vramTotal) : -1);

    const Verdict v = diagnose(g.peaks);
    roundRect(gr, l.verdict, px(8), verdictFill(), v.problem ? kAmber : kLine);
    text(dc, v.text, {l.verdict.left + px(12), l.verdict.top, l.verdict.right - px(130), l.verdict.bottom}, g.fText, v.problem ? kAmber : kText2);

    // Frames around the child controls
    auto frame = [&](HWND h) {
        RECT r;
        GetWindowRect(h, &r);
        MapWindowPoints(nullptr, g.wnd, reinterpret_cast<POINT*>(&r), 2);
        InflateRect(&r, px(6), px(6));
        roundRect(gr, r, px(8), kPanel, kLine);
    };
    frame(g.apps);
    frame(g.options);
    frame(g.log);
}

void drawButton(const DRAWITEMSTRUCT& d)
{
    const bool main = d.CtlID == ID_GO, down = d.itemState & ODS_SELECTED, off = d.itemState & ODS_DISABLED;
    HBRUSH behind = CreateSolidBrush(main ? kVoid : verdictFill());
    FillRect(d.hDC, &d.rcItem, behind);
    DeleteObject(behind);
    Gdiplus::Graphics gr(d.hDC);
    wchar_t label[64] = {};
    GetWindowTextW(d.hwndItem, label, int(std::size(label)));
    const COLORREF fill = !main ? kSurface : off ? kLine : g.gaming ? kSurface : down ? RGB(0, 170, 205) : kCyan;
    const COLORREF border = main ? (off ? kLine : kCyan) : kLine;
    const COLORREF fg = main ? (off ? kText2 : g.gaming ? kCyan : kVoid) : kText;
    roundRect(gr, d.rcItem, px(8), down && fill == kSurface ? kLine : fill, border);
    if ((d.itemState & ODS_FOCUS) && !(d.itemState & ODS_NOFOCUSRECT)) {
        RECT r = d.rcItem;
        InflateRect(&r, -px(3), -px(3));
        Gdiplus::Pen pen(gp(fg), 1);
        gr.DrawRectangle(&pen, int(r.left), int(r.top), int(r.right - r.left - 1), int(r.bottom - r.top - 1));
    }
    text(d.hDC, label, d.rcItem, main ? g.fButton : g.fSmall, fg, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

// ── Lists ───────────────────────────────────────────────────────────────────

void addRow(HWND list, int row, const std::wstring& name, bool on)
{
    LVITEMW it{};
    it.mask = LVIF_TEXT;
    it.iItem = row;
    it.pszText = const_cast<wchar_t*>(name.c_str());
    ListView_InsertItem(list, &it);
    ListView_SetCheckState(list, row, on);
}

void fitColumns();
std::wstring memoryText(const Row& r) { return r.running ? formatBytes(r.bytes) : L"not running"; }

void rebuildAppList()
{
    g.filling = true;
    SendMessageW(g.apps, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(g.apps);
    for (size_t i = 0; i < g.rows.size(); ++i)
        addRow(g.apps, int(i), g.rows[i].name, g.cfg.hasApp(g.rows[i].exe));
    SendMessageW(g.apps, WM_SETREDRAW, TRUE, 0);
    fitColumns();
    InvalidateRect(g.apps, nullptr, TRUE);
    g.filling = false;
}

// New numbers go into the existing rows, so nothing jumps around under the mouse.
// The list is only sorted again after it was out of sight.
void mergeApps(const std::vector<AppInfo>& apps, bool resort)
{
    std::vector<Row> next;
    auto live = [&](const std::wstring& exe) {
        return std::find_if(apps.begin(), apps.end(), [&](const AppInfo& a) { return a.exe == exe; });
    };
    if (!resort)
        for (const Row& r : g.rows) {
            auto it = live(r.exe);
            if (it != apps.end()) next.push_back({r.exe, it->name, it->bytes, true});
            else if (g.cfg.hasApp(r.exe)) next.push_back({r.exe, r.name, 0, false});
        }
    auto known = [&](const std::wstring& exe) {
        return std::any_of(next.begin(), next.end(), [&](const Row& r) { return r.exe == exe; });
    };
    for (const AppInfo& a : apps)
        if (!known(a.exe)) next.push_back({a.exe, a.name, a.bytes, true});
    for (const AppChoice& a : g.cfg.apps)
        if (!known(a.exe)) next.push_back({a.exe, a.name, 0, false});

    const bool same = next.size() == g.rows.size() &&
                      std::equal(next.begin(), next.end(), g.rows.begin(), [](const Row& a, const Row& b) { return a.exe == b.exe; });
    const std::vector<Row> old = std::exchange(g.rows, std::move(next));
    if (!same) rebuildAppList();
    else
        for (size_t i = 0; i < g.rows.size(); ++i)
            if (memoryText(old[i]) != memoryText(g.rows[i])) ListView_RedrawItems(g.apps, int(i), int(i));
}

void fillOptions()
{
    g.filling = true;
    ListView_DeleteAllItems(g.options);
    addRow(g.options, 0, L"High performance power plan", g.cfg.powerPlan);
    addRow(g.options, 1, L"Reopen closed apps afterwards", g.cfg.reopen);
    g.optionServices.clear();
    for (const auto& s : knownServices())
        if (serviceExists(s.id)) {
            addRow(g.options, 2 + int(g.optionServices.size()), s.name, g.cfg.hasService(s.id));
            g.optionServices.push_back(s.id);
        }
    g.filling = false;
}

void onCheck(HWND list, int row)
{
    const bool on = ListView_GetCheckState(list, row);
    if (list == g.apps && row < int(g.rows.size())) g.cfg.setApp(g.rows[row].exe, g.rows[row].name, on);
    else if (list == g.options) {
        if (row == 0) g.cfg.powerPlan = on;
        else if (row == 1) g.cfg.reopen = on;
        else if (row - 2 < int(g.optionServices.size())) g.cfg.setService(g.optionServices[row - 2], on);
    }
    g.engine->saveConfig(g.cfg);
    InvalidateRect(g.wnd, nullptr, FALSE);
}

// The lists have a single real column, because Windows' dark theme draws lines between columns.
// Everything after the checkbox is painted here.
void drawRow(HWND list, HDC dc, int row, bool focus)
{
    RECT r{};
    wchar_t name[256] = {};
    ListView_GetItemRect(list, row, &r, LVIR_LABEL);
    ListView_GetItemText(list, row, 0, name, int(std::size(name)));
    HBRUSH bg = CreateSolidBrush(focus ? kSurface : kPanel);
    FillRect(dc, &r, bg);
    DeleteObject(bg);
    r.left += px(4);
    r.right -= px(6);
    if (list == g.options) {
        const bool admin = row >= 2;
        if (admin) text(dc, L"asks for admin", r, g.fText, kText2, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        text(dc, name, {r.left, r.top, r.right - (admin ? px(100) : 0), r.bottom}, g.fText, kText);
    } else if (row < int(g.rows.size())) {
        const Row& a = g.rows[row];
        const int note = r.right - px(120), memory = note - px(96);
        text(dc, appNote(a.exe), {note, r.top, r.right, r.bottom}, g.fText, kAmber);
        text(dc, memoryText(a), {memory, r.top, note - px(12), r.bottom}, g.fText, a.running ? kText2 : kMuted, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        text(dc, name, {r.left, r.top, memory, r.bottom}, g.fText, a.running ? kText : kMuted);
    }
}

LRESULT onListNotify(NMHDR* n)
{
    if (n->code == LVN_ITEMCHANGED && !g.filling) {
        auto* v = reinterpret_cast<NMLISTVIEW*>(n);
        if ((v->uChanged & LVIF_STATE) && ((v->uNewState ^ v->uOldState) & LVIS_STATEIMAGEMASK) && v->uOldState)
            onCheck(n->hwndFrom, v->iItem);
    } else if (n->code == NM_CLICK) {
        // Clicking the name works as well as clicking the box
        auto* a = reinterpret_cast<NMITEMACTIVATE*>(n);
        LVHITTESTINFO hit{};
        hit.pt = a->ptAction;
        ListView_SubItemHitTest(n->hwndFrom, &hit);
        if (hit.iItem >= 0 && !(hit.flags & LVHT_ONITEMSTATEICON & ~LVHT_ONITEMLABEL))
            ListView_SetCheckState(n->hwndFrom, hit.iItem, !ListView_GetCheckState(n->hwndFrom, hit.iItem));
    } else if (n->code == NM_CUSTOMDRAW) {
        auto* d = reinterpret_cast<NMLVCUSTOMDRAW*>(n);
        if (d->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
        if (d->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
            const bool focus = (d->nmcd.uItemState & CDIS_FOCUS) && GetFocus() == n->hwndFrom;
            d->nmcd.uItemState &= ~(CDIS_SELECTED | CDIS_FOCUS | CDIS_HOT);
            d->clrTextBk = focus ? kSurface : kPanel;
            d->clrText = kText;
            return CDRF_NOTIFYPOSTPAINT | CDRF_NEWFONT;
        }
        if (d->nmcd.dwDrawStage == CDDS_ITEMPOSTPAINT) {
            const int row = int(d->nmcd.dwItemSpec);
            drawRow(n->hwndFrom, d->nmcd.hdc, row, GetFocus() == n->hwndFrom && ListView_GetItemState(n->hwndFrom, row, LVIS_FOCUSED));
        }
    }
    return 0;
}

void fitColumns()
{
    for (HWND h : {g.apps, g.options}) {
        RECT c;
        GetClientRect(h, &c);  // already without the scrollbar, when there is one
        ListView_SetColumnWidth(h, 0, c.right);
    }
}

// A scrollbar only when the text needs one
void fitLog()
{
    RECT c;
    GetClientRect(g.log, &c);
    HDC dc = GetDC(g.log);
    HGDIOBJ old = SelectObject(dc, g.fText);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SelectObject(dc, old);
    ReleaseDC(g.log, dc);
    ShowScrollBar(g.log, SB_VERT, SendMessageW(g.log, EM_GETLINECOUNT, 0, 0) * tm.tmHeight > c.bottom);
}

void placeControls()
{
    const Layout l = layout();
    const int in = px(6), pad = px(16);
    MoveWindow(g.go, pad, px(54) + px(14), px(204), px(46), TRUE);
    MoveWindow(g.copy, l.verdict.right - px(118), l.verdict.top + px(6), px(112), px(28), TRUE);
    MoveWindow(g.labelApps, l.list.left, l.list.top - px(26), l.list.right - l.list.left, px(18), TRUE);
    MoveWindow(g.apps, l.list.left + in, l.list.top + in, l.list.right - l.list.left - 2 * in, l.list.bottom - l.list.top - 2 * in, TRUE);

    const int sideW = l.side.right - l.side.left;
    RECT row{};
    ListView_GetItemRect(g.options, 0, &row, LVIR_BOUNDS);
    const int optionsH = min(int(row.bottom - row.top) * (2 + int(g.optionServices.size())) + px(4), int(l.side.bottom - l.side.top) - px(110));
    MoveWindow(g.labelOptions, l.side.left, l.side.top - px(26), sideW, px(18), TRUE);
    MoveWindow(g.options, l.side.left + in, l.side.top + in, sideW - 2 * in, optionsH, TRUE);
    const int logTop = l.side.top + optionsH + 2 * in + px(34);
    MoveWindow(g.labelLog, l.side.left, logTop - px(26), sideW, px(18), TRUE);
    MoveWindow(g.log, l.side.left + in, logTop + in, sideW - 2 * in, l.side.bottom - logTop - 2 * in, TRUE);

    fitColumns();
    fitLog();
    InvalidateRect(g.wnd, nullptr, FALSE);
}

void makeResources()
{
    for (HFONT f : {g.fTitle, g.fSmall, g.fText, g.fBig, g.fButton})
        if (f) DeleteObject(f);
    g.fTitle = makeFont(12, FW_BOLD);
    g.fSmall = makeFont(8, FW_SEMIBOLD);
    g.fText = makeFont(10, FW_NORMAL);
    g.fBig = makeFont(17, FW_SEMIBOLD);
    g.fButton = makeFont(11, FW_BOLD);
    HIMAGELIST old = g.checks;
    g.checks = makeChecks();
    for (HWND h : {g.apps, g.options}) {
        SendMessageW(h, WM_SETFONT, WPARAM(g.fText), TRUE);
        ListView_SetImageList(h, g.checks, LVSIL_STATE);
    }
    if (old) ImageList_Destroy(old);
    SendMessageW(g.log, WM_SETFONT, WPARAM(g.fText), TRUE);
    for (HWND h : {g.labelApps, g.labelOptions, g.labelLog}) SendMessageW(h, WM_SETFONT, WPARAM(g.fSmall), TRUE);
}

HWND makeList(int id)
{
    HWND h = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | WS_TABSTOP | LVS_REPORT | LVS_NOCOLUMNHEADER | LVS_SINGLESEL,
                             0, 0, 10, 10, g.wnd, HMENU(INT_PTR(id)), nullptr, nullptr);
    ListView_SetExtendedListViewStyle(h, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    ListView_SetBkColor(h, kPanel);
    ListView_SetTextBkColor(h, kPanel);
    ListView_SetTextColor(h, kText);
    SetWindowTheme(h, L"DarkMode_Explorer", nullptr);
    LVCOLUMNW c{};
    c.mask = LVCF_WIDTH;
    c.cx = 50;
    ListView_InsertColumn(h, 0, &c);
    return h;
}

// ── Tray ────────────────────────────────────────────────────────────────────

void tray(DWORD op, const wchar_t* balloon = nullptr)
{
    NOTIFYICONDATAW n{};
    n.cbSize = sizeof n;
    n.hWnd = g.wnd;
    n.uID = 1;
    n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    n.uCallbackMessage = WM_TRAY;
    n.hIcon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON,
                                            GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wcsncpy(n.szTip, g.gaming ? L"Obsidian Citadel: Gaming mode" : L"Obsidian Citadel: Normal mode", std::size(n.szTip) - 1);
    if (balloon) {
        n.uFlags |= NIF_INFO;
        n.dwInfoFlags = NIIF_NONE;
        wcsncpy(n.szInfoTitle, kTitle, std::size(n.szInfoTitle) - 1);
        wcsncpy(n.szInfo, balloon, std::size(n.szInfo) - 1);
    }
    Shell_NotifyIconW(op, &n);
}

void showWindow()
{
    ShowWindow(g.wnd, IsIconic(g.wnd) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(g.wnd);
    updateRate();
}

void trayMenu()
{
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, CMD_OPEN, L"Open Citadel");
    AppendMenuW(m, MF_STRING | (g.gaming ? MF_CHECKED : 0) | (g.busy ? MF_GRAYED : 0), CMD_TOGGLE, L"Gaming mode");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, CMD_QUIT, L"Quit");
    SetMenuDefaultItem(m, CMD_OPEN, FALSE);
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(g.wnd);  // or the menu won't close when clicking elsewhere
    TrackPopupMenu(m, TPM_RIGHTBUTTON, p.x, p.y, 0, g.wnd, nullptr);
    DestroyMenu(m);
}

// ── Switching ───────────────────────────────────────────────────────────────

void refreshMode()
{
    SetWindowTextW(g.go, g.busy ? L"Switching..." : g.gaming ? L"Back to normal" : L"Start Gaming mode");
    EnableWindow(g.go, !g.busy);
    EnableWindow(g.apps, !g.busy);
    EnableWindow(g.options, !g.busy);
    tray(NIM_MODIFY);
    updateRate();
    InvalidateRect(g.wnd, nullptr, FALSE);
}

void showReport(const Report& r)
{
    std::wstring s;
    for (const Step& step : r)
        s += (s.empty() ? L"" : L"\r\n") + std::wstring(step.kind == Step::Problem ? L"!  " : L"\x2022  ") + step.text;
    SetWindowTextW(g.log, s.c_str());
    fitLog();
}

void toggleMode()
{
    if (g.busy) return;
    const bool start = !g.gaming;
    g.busy = true;
    if (start) g.peaks = MemoryPeaks{};  // peaks count from here
    refreshMode();
    std::thread([start, cfg = g.cfg] {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        auto r = std::make_unique<Report>(start ? g.engine->start(cfg) : g.engine->stop(cfg));
        if (SUCCEEDED(com)) CoUninitialize();
        if (PostMessageW(g.wnd, WM_SWITCHED, 0, reinterpret_cast<LPARAM>(r.get()))) r.release();
    }).detach();
}

void onSwitched(const Report& r)
{
    g.busy = false;
    g.gaming = g.engine->gaming();
    showReport(r);
    refreshMode();
    const bool trouble = std::any_of(r.begin(), r.end(), [](const Step& s) { return s.kind == Step::Problem; });
    if (g.quitAfterSwitch) DestroyWindow(g.wnd);
    else if (!IsWindowVisible(g.wnd))
        tray(NIM_MODIFY, trouble ? L"Switched, but something needs a look. Open Citadel for details."
                                 : g.gaming ? L"Gaming mode is on." : L"Back to normal.");
}

void quit()
{
    if (g.busy) return;
    if (g.gaming) {
        const int a = MessageBoxW(g.wnd, L"Gaming mode is still on. Put everything back to normal before quitting?", kTitle,
                                  MB_YESNOCANCEL | MB_ICONQUESTION);
        if (a == IDCANCEL) return;
        if (a == IDYES) {
            g.quitAfterSwitch = true;
            toggleMode();
            return;
        }
    }
    DestroyWindow(g.wnd);
}

// A plain-text summary to paste into a chat
void copyReport()
{
    ULONGLONG installedKb = 0;
    GetPhysicallyInstalledSystemMemory(&installedKb);
    std::wstring s = L"Obsidian Citadel report\r\n";
    s += L"CPU: " + cpuName() + L"\r\n";
    s += L"RAM: " + formatBytes(g.now.ramTotal) + L" usable, " + formatBytes(installedKb * 1024) + L" installed, peak " + formatBytes(g.peaks.ram) + L"\r\n";
    s += L"Graphics: " + g.gpuName + L", ";
    s += g.now.vramKnown ? formatBytes(g.now.vramTotal) + L" video memory, peak " + formatBytes(g.peaks.vram) + L", spilled into RAM " + formatBytes(g.peaks.vramShared) + L"\r\n"
                         : L"video memory use unknown\r\n";
    s += L"RAM plus page file: peak " + formatBytes(g.peaks.commit) + L" of " + formatBytes(g.now.commitLimit) + L"\r\n";
    s += L"Result: " + diagnose(g.peaks).text + L"\r\nBiggest apps now:\r\n";
    std::vector<Row> top = g.rows;
    std::sort(top.begin(), top.end(), [](const Row& a, const Row& b) { return a.bytes > b.bytes; });
    for (size_t i = 0; i < top.size() && i < 6 && top[i].running; ++i) s += L"  " + top[i].name + L": " + formatBytes(top[i].bytes) + L"\r\n";

    if (!OpenClipboard(g.wnd)) return;
    EmptyClipboard();
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (s.size() + 1) * sizeof(wchar_t));
    if (mem) {
        memcpy(GlobalLock(mem), s.c_str(), (s.size() + 1) * sizeof(wchar_t));
        GlobalUnlock(mem);
        if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
    }
    CloseClipboard();
    SetWindowTextW(g.copy, L"Copied");
    SetTimer(g.wnd, 1, 1500, nullptr);
}

void onSnapshot(Snapshot& s)
{
    static bool wasHidden = true;
    const bool visible = IsWindowVisible(g.wnd) && !IsIconic(g.wnd);
    if (!g.full && g.now.gpu >= 0) s.sample.gpu = g.now.gpu;
    g.now = s.sample;
    g.gpuName = s.gpuName;
    MemoryPeaks& p = g.peaks;
    p.ramTotal = s.sample.ramTotal;
    p.commitLimit = s.sample.commitLimit;
    p.vramTotal = s.sample.vramTotal;
    p.commit = max(p.commit, s.sample.commit);
    p.vram = max(p.vram, s.sample.vram);
    p.vramShared = max(p.vramShared, s.sample.vramShared);
    if (s.hasApps) {
        if (!s.apps.empty() && s.sample.ram >= p.ram) {
            p.biggestApp = s.apps[0].name;
            p.biggestAppBytes = s.apps[0].bytes;
        }
        mergeApps(s.apps, wasHidden);
        wasHidden = !visible;
    }
    p.ram = max(p.ram, s.sample.ram);
    if (visible) {
        InvalidateRect(g.wnd, nullptr, FALSE);
        InvalidateRect(g.copy, nullptr, FALSE);
    }
}

// ── Window procedure ────────────────────────────────────────────────────────

LRESULT CALLBACK wndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == g.taskbarCreated && msg) { tray(NIM_ADD); return 0; }
    if (msg == g.showMe && msg) { showWindow(); return 0; }
    switch (msg) {
    case WM_CREATE: {
        g.wnd = w;
        g.dpi = int(GetDpiForWindow(w));
        const BOOL dark = TRUE;
        DwmSetWindowAttribute(w, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
        auto label = [&](const wchar_t* t, int id) {
            return CreateWindowExW(0, L"STATIC", t, WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 0, 0, 10, 10, w, HMENU(INT_PTR(id)), nullptr, nullptr);
        };
        auto button = [&](const wchar_t* t, int id) {
            return CreateWindowExW(0, L"BUTTON", t, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, 0, 0, 10, 10, w, HMENU(INT_PTR(id)), nullptr, nullptr);
        };
        g.go = button(L"Start Gaming mode", ID_GO);
        g.copy = button(L"Copy report", ID_COPY);
        g.labelApps = label(L"CLOSE WHILE GAMING", ID_LABEL_APPS);
        g.apps = makeList(ID_APPS);
        g.labelOptions = label(L"ALSO DO THIS", ID_LABEL_OPTIONS);
        g.options = makeList(ID_OPTIONS);
        g.labelLog = label(L"LAST SWITCH", ID_LABEL_LOG);
        g.log = CreateWindowExW(0, L"EDIT", L"Nothing switched yet.", WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                0, 0, 10, 10, w, HMENU(INT_PTR(ID_LOG)), nullptr, nullptr);
        SetWindowTheme(g.log, L"DarkMode_Explorer", nullptr);
        makeResources();
        fillOptions();
        tray(NIM_ADD);
        if (g.gaming) SetWindowTextW(g.log, L"\x2022  Gaming mode is still on from last time.");
        refreshMode();
        return 0;
    }
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) placeControls();
        updateRate();
        return 0;
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE) SetFocus(g.go);
        PostMessageW(w, WM_TIMER, 2, 0);  // the foreground window only changes after this message
        return 0;
    case WM_SHOWWINDOW:
        PostMessageW(w, WM_TIMER, 2, 0);
        break;
    case WM_TIMER:
        if (wp == 1) { KillTimer(w, 1); SetWindowTextW(g.copy, L"Copy report"); }
        else updateRate();
        return 0;
    case WM_GETMINMAXINFO: {
        auto* m = reinterpret_cast<MINMAXINFO*>(lp);
        m->ptMinTrackSize = {px(820), px(620)};
        return 0;
    }
    case WM_DPICHANGED: {
        g.dpi = HIWORD(wp);
        const RECT* r = reinterpret_cast<RECT*>(lp);
        makeResources();
        SetWindowPos(w, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        placeControls();
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        RECT c;
        GetClientRect(w, &c);
        HDC mem = CreateCompatibleDC(dc);
        HBITMAP bmp = CreateCompatibleBitmap(dc, c.right, c.bottom);
        HGDIOBJ old = SelectObject(mem, bmp), oldFont = GetCurrentObject(mem, OBJ_FONT);
        paint(mem);
        BitBlt(dc, 0, 0, c.right, c.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldFont);
        SelectObject(mem, old);
        DeleteObject(bmp);
        DeleteDC(mem);
        EndPaint(w, &ps);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC dc = HDC(wp);
        const bool log = HWND(lp) == g.log;
        SetTextColor(dc, kText2);
        SetBkColor(dc, log ? kPanel : kVoid);
        return LRESULT(log ? g.bPanel : g.bVoid);
    }
    case WM_DRAWITEM:
        drawButton(*reinterpret_cast<DRAWITEMSTRUCT*>(lp));
        return TRUE;
    case WM_NOTIFY: {
        auto* n = reinterpret_cast<NMHDR*>(lp);
        if (n->idFrom == ID_APPS || n->idFrom == ID_OPTIONS) return onListNotify(n);
        break;
    }
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_GO: case CMD_TOGGLE: toggleMode(); return 0;
        case ID_COPY: copyReport(); return 0;
        case CMD_OPEN: showWindow(); return 0;
        case CMD_QUIT: quit(); return 0;
        }
        break;
    case WM_TRAY:
        if (lp == WM_LBUTTONUP) showWindow();
        else if (lp == WM_RBUTTONUP) trayMenu();
        return 0;
    case WM_SNAPSHOT: {
        std::unique_ptr<Snapshot> s(reinterpret_cast<Snapshot*>(lp));
        onSnapshot(*s);
        return 0;
    }
    case WM_SWITCHED: {
        std::unique_ptr<Report> r(reinterpret_cast<Report*>(lp));
        onSwitched(*r);
        return 0;
    }
    case WM_CLOSE:
        // While gaming it stays in the tray to keep the peaks; otherwise the X really closes it
        if (g.gaming || g.busy) {
            ShowWindow(w, SW_HIDE);
            updateRate();
            if (!g.toldAboutTray) tray(NIM_MODIFY, L"Still here in the tray. Click the icon to go back to normal.");
            g.toldAboutTray = true;
        } else
            DestroyWindow(w);
        return 0;
    case WM_ENDSESSION:
        if (wp) g.engine->shutdown();
        return 0;
    case WM_DESTROY:
        tray(NIM_DELETE);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

std::wstring dataFolder()
{
    wchar_t* p = nullptr;
    std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, KF_FLAG_CREATE, nullptr, &p))) dir = std::wstring(p) + L"\\ObsidianCitadel";
    CoTaskMemFree(p);
    if (!dir.empty()) CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int show)
{
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argc == 4 && !wcscmp(argv[1], L"--services")) return runServiceHelper(!wcscmp(argv[2], L"start"), argv[3]);
    LocalFree(argv);

    g.showMe = RegisterWindowMessageW(L"ObsidianCitadelShow");
    HANDLE once = CreateMutexW(nullptr, TRUE, L"Local\\ObsidianCitadelForWindows");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        AllowSetForegroundWindow(ASFW_ANY);
        PostMessageW(FindWindowW(kClass, nullptr), g.showMe, 0, 0);
        return 0;
    }

    const std::wstring folder = dataFolder();
    if (folder.empty()) {
        MessageBoxW(nullptr, L"Couldn't open the settings folder.", kTitle, MB_ICONERROR);
        return 1;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    ULONG_PTR gdip = 0;
    Gdiplus::GdiplusStartupInput in;
    Gdiplus::GdiplusStartup(&gdip, &in, nullptr);

    g.engine = std::make_unique<Engine>(g.os, folder);
    g.cfg = g.engine->loadConfig();
    g.gaming = g.engine->gaming();
    g.bVoid = CreateSolidBrush(kVoid);
    g.bPanel = CreateSolidBrush(kPanel);
    g.wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = wndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    const int dpi = int(GetDpiForSystem());
    RECT work{};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    const int width = min(MulDiv(940, dpi, 96), int(work.right - work.left)), height = min(MulDiv(700, dpi, 96), int(work.bottom - work.top));
    CreateWindowExW(0, kClass, kTitle, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, (work.left + work.right - width) / 2,
                    (work.top + work.bottom - height) / 2, width, height, nullptr, nullptr, inst, nullptr);
    if (!g.wnd) return 1;
    placeControls();
    ShowWindow(g.wnd, show);
    updateRate();
    g.sampler = std::thread(samplerLoop);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(g.wnd, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    g.stopping = true;
    SetEvent(g.wake);
    g.sampler.join();
    Gdiplus::GdiplusShutdown(gdip);
    CoUninitialize();
    ReleaseMutex(once);
    return 0;
}
