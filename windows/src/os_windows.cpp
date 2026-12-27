#include "os_windows.h"

#include <appmodel.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <pdhmsg.h>
#include <powrprof.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cwchar>
#include <iterator>
#include <map>
#include <mutex>

namespace citadel {

namespace {

struct Handle {
    HANDLE h = nullptr;
    Handle() = default;
    explicit Handle(HANDLE v) : h(v == INVALID_HANDLE_VALUE ? nullptr : v) {}
    Handle(Handle&& o) noexcept : h(o.h) { o.h = nullptr; }
    Handle& operator=(Handle&& o) noexcept { std::swap(h, o.h); return *this; }
    ~Handle() { if (h) CloseHandle(h); }
    explicit operator bool() const { return h != nullptr; }
};

struct Proc {
    DWORD pid;
    std::wstring path, exe;
};

std::wstring processPath(HANDLE h)
{
    std::wstring buf(1024, L'\0');
    DWORD n = DWORD(buf.size());
    if (!QueryFullProcessImageNameW(h, 0, buf.data(), &n)) return {};
    buf.resize(n);
    return buf;
}

const std::wstring& windowsFolder()
{
    static const std::wstring dir = [] {
        wchar_t b[MAX_PATH] = {};
        GetWindowsDirectoryW(b, MAX_PATH);
        return lower(b) + L"\\";
    }();
    return dir;
}

// Programs in this login session that aren't part of Windows and aren't protected.
// Services live in session 0, so they never show up here.
std::vector<Proc> userProcesses()
{
    std::vector<Proc> out;
    DWORD mySession = 0;
    const DWORD me = GetCurrentProcessId();
    ProcessIdToSessionId(me, &mySession);
    Handle snap(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snap) return out;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof e;
    for (BOOL ok = Process32FirstW(snap.h, &e); ok; ok = Process32NextW(snap.h, &e)) {
        DWORD session = 0;
        if (e.th32ProcessID == me || !ProcessIdToSessionId(e.th32ProcessID, &session) || session != mySession) continue;
        Handle p(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, e.th32ProcessID));
        if (!p) continue;
        std::wstring path = processPath(p.h);
        const std::wstring where = lower(path);
        // Defender and AMD Adrenalin run several helpers, under names that change: go by folder
        if (where.empty() || where.compare(0, windowsFolder().size(), windowsFolder()) == 0 ||
            where.find(L"\\windows defender") != std::wstring::npos || where.find(L"\\amd\\cnext\\") != std::wstring::npos)
            continue;
        std::wstring exe = lower(fileName(path));
        if (isProtectedApp(exe)) continue;
        out.push_back({e.th32ProcessID, std::move(path), std::move(exe)});
    }
    return out;
}

// "Discord" rather than "discord.exe", from the file's version information
std::wstring displayName(const std::wstring& path)
{
    static std::mutex lock;
    static std::map<std::wstring, std::wstring> cache;
    std::lock_guard<std::mutex> g(lock);
    if (auto it = cache.find(path); it != cache.end()) return it->second;

    std::wstring name;
    DWORD ignored = 0;
    if (const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored)) {
        std::vector<BYTE> data(size);
        struct Lang { WORD lang, code; } *langs = nullptr;
        UINT len = 0;
        if (GetFileVersionInfoW(path.c_str(), 0, size, data.data()) &&
            VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&langs), &len) &&
            len >= sizeof(Lang)) {
            wchar_t key[64];
            swprintf(key, std::size(key), L"\\StringFileInfo\\%04x%04x\\FileDescription", langs[0].lang, langs[0].code);
            wchar_t* text = nullptr;
            if (VerQueryValueW(data.data(), key, reinterpret_cast<void**>(&text), &len) && text && len > 1)
                name.assign(text, wcsnlen(text, len));
        }
    }
    while (!name.empty() && iswspace(name.back())) name.pop_back();
    if (name.empty()) {
        name = fileName(path);
        if (const size_t dot = name.rfind(L'.'); dot != std::wstring::npos) name.resize(dot);
    }
    return cache[path] = name;
}

// The same figure Task Manager shows where Windows offers it (10 22H2 and later)
uint64_t processMemory(HANDLE h)
{
    struct CountersEx2 {
        PROCESS_MEMORY_COUNTERS_EX base;
        SIZE_T privateWorkingSet;
        ULONG64 sharedCommit;
    } c{};
    auto* raw = reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&c);
    if (GetProcessMemoryInfo(h, raw, sizeof c) && c.privateWorkingSet) return c.privateWorkingSet;
    if (GetProcessMemoryInfo(h, raw, sizeof c.base)) return c.base.PrivateUsage ? c.base.PrivateUsage : c.base.WorkingSetSize;
    return 0;
}

std::wstring storeAppId(HANDLE h)
{
    using Fn = LONG(WINAPI*)(HANDLE, UINT32*, PWSTR);
    static const Fn fn = reinterpret_cast<Fn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetApplicationUserModelId")));
    wchar_t id[512];
    UINT32 n = UINT32(std::size(id));
    return fn && fn(h, &n, id) == ERROR_SUCCESS ? std::wstring(id) : std::wstring();
}

bool elevated()
{
    HANDLE t = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t)) return false;
    Handle token(t);
    TOKEN_ELEVATION e{};
    DWORD n = 0;
    return GetTokenInformation(t, TokenElevation, &e, sizeof e, &n) && e.TokenIsElevated;
}

struct Window {
    HWND hwnd;
    DWORD pid;
};

// Windows a person can actually see and click, not tray helpers or hidden message windows
std::vector<Window> realWindows()
{
    std::vector<Window> out;
    EnumWindows(
        [](HWND w, LPARAM p) -> BOOL {
            RECT r{};
            int cloaked = 0;
            if (!IsWindowVisible(w) || (GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) return TRUE;
            if (!IsIconic(w) && (!GetWindowRect(w, &r) || r.right <= r.left || r.bottom <= r.top)) return TRUE;
            DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
            if (cloaked) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            reinterpret_cast<std::vector<Window>*>(p)->push_back({w, pid});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&out));
    return out;
}

}  // namespace

// ── Power plan ──────────────────────────────────────────────────────────────

std::wstring WindowsOs::activePlan()
{
    GUID* g = nullptr;
    if (PowerGetActiveScheme(nullptr, &g) != ERROR_SUCCESS || !g) return {};
    wchar_t text[64] = {};
    StringFromGUID2(*g, text, int(std::size(text)));
    LocalFree(g);
    return text;
}

bool WindowsOs::setPlan(const std::wstring& guid)
{
    GUID g{};
    return SUCCEEDED(CLSIDFromString(guid.c_str(), &g)) && PowerSetActiveScheme(nullptr, &g) == ERROR_SUCCESS;
}

// ── Apps ────────────────────────────────────────────────────────────────────

std::vector<AppInfo> listApps()
{
#ifdef CITADEL_DEMO
    const uint64_t mb = 1048576;
    return {{L"game.exe", L"Some Game", 11800 * mb}, {L"chrome.exe", L"Google Chrome", 3150 * mb},
            {L"discord.exe", L"Discord", 642 * mb}, {L"spotify.exe", L"Spotify", 418 * mb},
            {L"steam.exe", L"Steam", 377 * mb}, {L"lghub.exe", L"Logitech G HUB", 291 * mb},
            {L"onedrive.exe", L"Microsoft OneDrive", 164 * mb}};
#else
    std::vector<AppInfo> out;
    for (const Proc& p : userProcesses()) {
        Handle h(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid));
        const uint64_t bytes = h ? processMemory(h.h) : 0;
        auto it = std::find_if(out.begin(), out.end(), [&](const AppInfo& a) { return a.exe == p.exe; });
        if (it == out.end()) out.push_back({p.exe, displayName(p.path), bytes});
        else it->bytes += bytes;
    }
    std::sort(out.begin(), out.end(), [](const AppInfo& a, const AppInfo& b) { return a.bytes > b.bytes; });
    return out;
#endif
}

std::vector<ClosedApp> WindowsOs::findApps(const std::vector<std::wstring>& exes)
{
    std::vector<ClosedApp> out;
    const std::vector<Proc> procs = userProcesses();
    for (const auto& exe : exes) {
        auto it = std::find_if(procs.begin(), procs.end(), [&](const Proc& p) { return p.exe == exe; });
        if (it == procs.end()) continue;
        Handle h(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, it->pid));
        out.push_back({exe, displayName(it->path), it->path, h ? storeAppId(h.h) : std::wstring()});
    }
    return out;
}

// Ask first, like clicking the X. An app that still shows a window afterwards probably wants to
// save something, so it is left alone. One that only lives on in the tray is ended.
std::vector<CloseResult> WindowsOs::closeApps(const std::vector<std::wstring>& exes)
{
    struct Target {
        std::vector<DWORD> pids;
        std::vector<Handle> handles;
        bool asked = false, denied = false;
        bool gone() const
        {
            return std::all_of(handles.begin(), handles.end(),
                               [](const Handle& h) { return WaitForSingleObject(h.h, 0) == WAIT_OBJECT_0; });
        }
        bool owns(DWORD pid) const { return std::find(pids.begin(), pids.end(), pid) != pids.end(); }
    };
    std::vector<Target> targets(exes.size());
    for (const Proc& p : userProcesses()) {
        const auto it = std::find(exes.begin(), exes.end(), p.exe);
        if (it == exes.end()) continue;
        Target& t = targets[it - exes.begin()];
        Handle h(OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid));
        if (!h) {
            if (GetLastError() == ERROR_ACCESS_DENIED) t.denied = true;
            continue;
        }
        if (processPath(h.h) != p.path) continue;  // the process id was reused in the meantime
        t.pids.push_back(p.pid);
        t.handles.push_back(std::move(h));
    }

    for (const Window& w : realWindows())
        for (Target& t : targets)
            if (!t.denied && t.owns(w.pid) && !GetWindow(w.hwnd, GW_OWNER)) {
                PostMessageW(w.hwnd, WM_CLOSE, 0, 0);
                t.asked = true;
            }

    const ULONGLONG deadline = GetTickCount64() + graceMs;
    while (GetTickCount64() < deadline &&
           std::any_of(targets.begin(), targets.end(), [](const Target& t) { return t.asked && !t.gone(); }))
        Sleep(100);

    const std::vector<Window> left = realWindows();
    std::vector<CloseResult> out(exes.size(), CloseResult::Closed);
    for (size_t i = 0; i < targets.size(); ++i) {
        Target& t = targets[i];
        if (t.denied) { out[i] = CloseResult::Denied; continue; }
        if (t.pids.empty()) { out[i] = CloseResult::NotRunning; continue; }
        if (t.gone()) continue;
        if (std::any_of(left.begin(), left.end(), [&](const Window& w) { return t.owns(w.pid); })) {
            out[i] = CloseResult::StillOpen;
            continue;
        }
        for (Handle& h : t.handles) TerminateProcess(h.h, 0);
        for (Handle& h : t.handles) WaitForSingleObject(h.h, 2000);
        if (!t.gone()) out[i] = CloseResult::StillOpen;
    }
    return out;
}

bool WindowsOs::openApp(const ClosedApp& app)
{
    std::wstring file = app.path, args, dir = app.path.substr(0, app.path.find_last_of(L"\\/"));
    if (!app.aumid.empty()) {
        file = L"shell:AppsFolder\\" + app.aumid;
        dir.clear();
    } else if (GetFileAttributesW(app.path.c_str()) == INVALID_FILE_ATTRIBUTES)
        return false;
    else if (elevated()) {
        // Going through Explorer keeps the app from inheriting our admin rights
        args = L"\"" + app.path + L"\"";
        file = windowsFolder() + L"explorer.exe";
    }
    SHELLEXECUTEINFOW s{};
    s.cbSize = sizeof s;
    s.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    s.lpFile = file.c_str();
    s.lpParameters = args.empty() ? nullptr : args.c_str();
    s.lpDirectory = dir.empty() ? nullptr : dir.c_str();
    s.nShow = SW_SHOWMINNOACTIVE;
    return ShellExecuteExW(&s);
}

// ── Services ────────────────────────────────────────────────────────────────

namespace {

struct Sc {
    SC_HANDLE h;
    explicit Sc(SC_HANDLE v) : h(v) {}
    Sc(const Sc&) = delete;
    ~Sc() { if (h) CloseServiceHandle(h); }
};

DWORD serviceState(const std::wstring& id)  // 0 when it doesn't exist
{
    Sc m(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!m.h) return 0;
    Sc s(OpenServiceW(m.h, id.c_str(), SERVICE_QUERY_STATUS));
    SERVICE_STATUS st{};
    return s.h && QueryServiceStatus(s.h, &st) ? st.dwCurrentState : 0;
}

}  // namespace

bool serviceExists(const std::wstring& id) { return serviceState(id) != 0; }
bool WindowsOs::serviceRunning(const std::wstring& id) { return serviceState(id) == SERVICE_RUNNING; }

// Runs elevated. Only touches the services in knownServices(), whatever it is asked for, and never
// changes how they start, so a restart always brings them back.
int runServiceHelper(bool start, const std::wstring& commaList)
{
    Sc m(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!m.h) return 1;
    int failed = 0;
    size_t pos = 0;
    while (pos <= commaList.size()) {
        size_t end = commaList.find(L',', pos);
        if (end == std::wstring::npos) end = commaList.size();
        const std::wstring id = commaList.substr(pos, end - pos);
        pos = end + 1;
        if (!isKnownService(id)) { ++failed; continue; }
        Sc s(OpenServiceW(m.h, id.c_str(), SERVICE_QUERY_STATUS | SERVICE_START | SERVICE_STOP));
        SERVICE_STATUS st{};
        const DWORD want = start ? SERVICE_RUNNING : SERVICE_STOPPED;
        if (!s.h) { ++failed; continue; }
        if (start) StartServiceW(s.h, 0, nullptr);
        else ControlService(s.h, SERVICE_CONTROL_STOP, &st);
        const ULONGLONG deadline = GetTickCount64() + 15000;
        while (QueryServiceStatus(s.h, &st) && st.dwCurrentState != want && GetTickCount64() < deadline &&
               (st.dwCurrentState == SERVICE_STOP_PENDING || st.dwCurrentState == SERVICE_START_PENDING))
            Sleep(150);
        if (st.dwCurrentState != want) ++failed;
    }
    return failed ? 2 : 0;
}

HelperResult WindowsOs::changeServices(bool start, const std::vector<std::wstring>& ids)
{
    std::wstring list;
    for (const auto& id : ids) list += (list.empty() ? L"" : L",") + id;
    if (elevated()) return runServiceHelper(start, list) == 0 ? HelperResult::Done : HelperResult::Failed;

    wchar_t self[MAX_PATH * 4] = {};
    GetModuleFileNameW(nullptr, self, DWORD(std::size(self)) - 1);
    const std::wstring args = std::wstring(L"--services ") + (start ? L"start " : L"stop ") + list;
    SHELLEXECUTEINFOW s{};
    s.cbSize = sizeof s;
    s.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    s.lpVerb = L"runas";
    s.lpFile = self;
    s.lpParameters = args.c_str();
    s.nShow = SW_HIDE;
    if (!ShellExecuteExW(&s) || !s.hProcess)
        return GetLastError() == ERROR_CANCELLED ? HelperResult::Cancelled : HelperResult::Failed;
    Handle p(s.hProcess);
    DWORD code = 1;
    if (WaitForSingleObject(p.h, 90000) != WAIT_OBJECT_0 || !GetExitCodeProcess(p.h, &code)) return HelperResult::Failed;
    return code == 0 ? HelperResult::Done : HelperResult::Failed;
}

// ── Meters ──────────────────────────────────────────────────────────────────

std::wstring cpuName()
{
    wchar_t b[128] = {};
    DWORD n = sizeof b - sizeof(wchar_t);
    RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString",
                 RRF_RT_REG_SZ, nullptr, b, &n);
    std::wstring s = b;
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    return s;
}

// The card with the most memory of its own: a Ryzen's built-in graphics would otherwise win on some boards
void Meters::findGpu(bool softwareOnly)
{
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) return;
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; factory->EnumAdapters1(i, &a) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d{};
        if (SUCCEEDED(a->GetDesc1(&d)) && bool(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == softwareOnly &&
            (m_gpuName.empty() || d.DedicatedVideoMemory > m_vramTotal)) {
            m_gpuName = d.Description;
            m_vramTotal = d.DedicatedVideoMemory;
            wchar_t b[64];
            swprintf(b, std::size(b), L"luid_0x%08lx_0x%08lx", static_cast<unsigned long>(d.AdapterLuid.HighPart),
                     static_cast<unsigned long>(d.AdapterLuid.LowPart));
            m_luid = b;
        }
        a->Release();
    }
    factory->Release();
}

Meters::Meters(bool softwareOnly)
{
    findGpu(softwareOnly);
    if (PdhOpenQueryW(nullptr, 0, &m_memQuery) == ERROR_SUCCESS) {
        PdhAddEnglishCounterW(m_memQuery, L"\\GPU Adapter Memory(*)\\Dedicated Usage", 0, &m_dedicated);
        PdhAddEnglishCounterW(m_memQuery, L"\\GPU Adapter Memory(*)\\Shared Usage", 0, &m_shared);
    }
    if (PdhOpenQueryW(nullptr, 0, &m_loadQuery) == ERROR_SUCCESS)
        PdhAddEnglishCounterW(m_loadQuery, L"\\GPU Engine(*)\\Utilization Percentage", 0, &m_engines);
}

Meters::~Meters()
{
    if (m_memQuery) PdhCloseQuery(m_memQuery);
    if (m_loadQuery) PdhCloseQuery(m_loadQuery);
}

namespace {

// Calls fn(instance name, value) for every instance of a wildcard counter; false when there is no data
template <typename Fn>
bool eachInstance(PDH_HCOUNTER c, Fn fn)
{
    if (!c) return false;
    DWORD bytes = 0, count = 0;
    if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &bytes, &count, nullptr) != static_cast<LONG>(PDH_MORE_DATA)) return false;
    std::vector<BYTE> buf(bytes);
    auto* items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buf.data());
    if (PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &bytes, &count, items) != ERROR_SUCCESS) return false;
    for (DWORD i = 0; i < count; ++i)
        if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA)
            fn(lower(items[i].szName), items[i].FmtValue.doubleValue);
    return count > 0;
}

}  // namespace

Sample Meters::sample(bool withGpuLoad)
{
    Sample s;
#ifdef CITADEL_DEMO
    (void)withGpuLoad;
    const uint64_t mb = 1048576;
    m_gpuName = L"AMD Radeon RX 9060 XT";
    s.cpu = 46; s.gpu = 97;
    s.ram = 19400 * mb; s.ramTotal = 64700 * mb;
    s.commit = 30000 * mb; s.commitLimit = 74000 * mb;
    s.vram = 7930 * mb; s.vramTotal = 8176 * mb; s.vramShared = 2300 * mb;
    s.vramKnown = true;
    return s;
#endif
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    if (GlobalMemoryStatusEx(&m)) {
        s.ramTotal = m.ullTotalPhys;
        s.ram = m.ullTotalPhys - m.ullAvailPhys;
        s.commitLimit = m.ullTotalPageFile;
        s.commit = m.ullTotalPageFile - m.ullAvailPageFile;
    }

    FILETIME fi, fk, fu;
    if (GetSystemTimes(&fi, &fk, &fu)) {
        auto n = [](const FILETIME& f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
        const uint64_t idle = n(fi), total = n(fk) + n(fu);  // kernel time includes idle time
        if (m_busy && total > m_busy)
            s.cpu = std::clamp(int(100.0 * (1.0 - double(idle - m_idle) / double(total - m_busy)) + 0.5), 0, 100);
        m_idle = idle;
        m_busy = total;
    }

    s.vramTotal = m_vramTotal;
    if (m_memQuery && PdhCollectQueryData(m_memQuery) == ERROR_SUCCESS) {
        double dedicated = 0, shared = 0;
        bool found = false;
        eachInstance(m_dedicated, [&](const std::wstring& name, double v) {
            if (name.compare(0, m_luid.size(), m_luid) == 0) { dedicated += v; found = true; }
        });
        eachInstance(m_shared, [&](const std::wstring& name, double v) {
            if (name.compare(0, m_luid.size(), m_luid) == 0) shared += v;
        });
        s.vram = uint64_t(dedicated);
        s.vramShared = uint64_t(shared);
        s.vramFound = found;
        s.vramKnown = found && m_vramTotal > 0;
    }

    // Like Task Manager: add up every process per engine, then show the busiest engine
    if (withGpuLoad && m_loadQuery && PdhCollectQueryData(m_loadQuery) == ERROR_SUCCESS) {
        std::map<std::wstring, double> engines;
        eachInstance(m_engines, [&](const std::wstring& name, double v) {
            const size_t at = name.find(L"luid_");
            if (at != std::wstring::npos && name.compare(at, m_luid.size(), m_luid) == 0) engines[name.substr(at)] += v;
        });
        double top = -1;
        for (const auto& e : engines) top = std::max(top, e.second);
        if (top >= 0) s.gpu = std::clamp(int(top + 0.5), 0, 100);
    }
    return s;
}

}  // namespace citadel
