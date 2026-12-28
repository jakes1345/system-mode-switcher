#include "os_windows.h"

#include <dxgi.h>
#include <pdhmsg.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdio>

using namespace citadel;

static int g_failed = 0, g_passed = 0;
#define CHECK(x) do { if (x) ++g_passed; else { ++g_failed; std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #x); } } while (0)

static const std::wstring kBalanced = L"{381B4222-F694-41F0-9685-FF5BB260DF2E}";
static std::wstring g_dir;

static bool says(const Report& r, const wchar_t* t)
{
    return std::any_of(r.begin(), r.end(), [&](const Step& s) { return s.text.find(t) != std::wstring::npos; });
}
static bool problem(const Report& r)
{
    return std::any_of(r.begin(), r.end(), [](const Step& s) { return s.kind == Step::Problem; });
}

struct FakeOs : Os {
    std::wstring plan = kBalanced;
    bool planWorks = true;
    std::vector<std::wstring> running{L"discord.exe", L"chrome.exe"}, services{L"WSearch"}, opened;
    CloseResult closeResult = CloseResult::Closed;
    HelperResult helper = HelperResult::Done;
    std::string stateSeenAtPlan, stateSeenAtClose, stateSeenAtServices;

    std::string state() { std::string s; readFile(g_dir + L"\\gaming-state.ini", &s); return s; }
    std::wstring activePlan() override { return plan; }
    bool setPlan(const std::wstring& g) override { stateSeenAtPlan = state(); if (planWorks) plan = g; return planWorks; }
    std::vector<ClosedApp> findApps(const std::vector<std::wstring>& e) override
    {
        std::vector<ClosedApp> out;
        for (const auto& x : e)
            if (std::find(running.begin(), running.end(), x) != running.end()) out.push_back({x, x, L"C:\\x\\" + x, L""});
        return out;
    }
    std::vector<CloseResult> closeApps(const std::vector<std::wstring>& e) override
    {
        stateSeenAtClose = state();
        if (closeResult == CloseResult::Closed)
            for (const auto& x : e) running.erase(std::remove(running.begin(), running.end(), x), running.end());
        return std::vector<CloseResult>(e.size(), closeResult);
    }
    bool openApp(const ClosedApp& a) override { opened.push_back(a.exe); running.push_back(a.exe); return true; }
    bool serviceRunning(const std::wstring& i) override { return std::find(services.begin(), services.end(), i) != services.end(); }
    HelperResult changeServices(bool start, const std::vector<std::wstring>& ids) override
    {
        stateSeenAtServices = state();
        if (helper != HelperResult::Done) return helper;
        for (const auto& i : ids)
            if (start) services.push_back(i);
            else services.erase(std::remove(services.begin(), services.end(), i), services.end());
        return helper;
    }
};

static Config sampleConfig()
{
    Config c;
    c.setApp(L"discord.exe", L"Discord", true);
    c.setApp(L"notrunning.exe", L"Not running", true);
    c.setService(L"WSearch", true);
    return c;
}

static void testFiles()
{
    Config c = sampleConfig();
    c.setApp(L"spo\u0142em.exe", L"Tab\there \u65e5\u672c", true);
    c.reopen = false;
    const Config d = parseConfig(serialize(c));
    CHECK(d.powerPlan && !d.reopen && d.apps.size() == 3 && d.services.size() == 1);
    CHECK(d.apps[2].exe == L"spo\u0142em.exe" && d.apps[2].name == L"Tab here \u65e5\u672c");
    // Hand-edited nonsense can't reach protected programs or other services
    const Config e = parseConfig("app=C:\\Program Files\\Riot Vanguard\\VGTRAY.exe\tx\nservice=WinDefend\napp=\nrubbish\napp=Chrome.exe\r\n");
    CHECK(e.apps.size() == 1 && e.apps[0].exe == L"chrome.exe" && e.services.empty());
    CHECK(parseConfig("").powerPlan && parseConfig("").reopen);
    State s{kBalanced, {{L"a.exe", L"A", L"C:\\Program Files\\a.exe", L""}, {L"b.exe", L"B", L"C:\\b.exe", L"Pub.App_x!App"}}, {L"SysMain"}};
    const State t = parseState(serialize(s));
    CHECK(t.previousPlan == kBalanced && t.closed.size() == 2 && t.closed[1].aumid == L"Pub.App_x!App" && t.closed[0].path == L"C:\\Program Files\\a.exe");
    CHECK(t.stopped.size() == 1);
}

static void testEngine()
{
    {
        FakeOs os;
        Engine e(os, g_dir);
        CHECK(!e.gaming());
        const Report r = e.start(sampleConfig());
        CHECK(e.gaming() && !problem(r));
        CHECK(os.plan == kHighPerformance && os.services.empty());
        CHECK(os.running == std::vector<std::wstring>{L"chrome.exe"});  // only the ticked app
        // The undo information is on disk before each change happens
        CHECK(os.stateSeenAtPlan.find("381B4222") != std::string::npos);
        CHECK(os.stateSeenAtClose.find("discord.exe") != std::string::npos);
        CHECK(os.stateSeenAtServices.find("WSearch") != std::string::npos);
        CHECK(says(e.start(sampleConfig()), L"already on"));
        // A new process (after a crash, say) can still undo everything
        Engine again(os, g_dir);
        CHECK(again.gaming());
        const Report b = again.stop(sampleConfig());
        CHECK(!problem(b) && !again.gaming());
        CHECK(os.plan == kBalanced && os.services.size() == 1 && os.opened == std::vector<std::wstring>{L"discord.exe"});
        CHECK(says(again.stop(sampleConfig()), L"already off"));
    }
    {   // No High performance plan, apps that refuse, admin prompt declined
        FakeOs os;
        os.planWorks = false;
        os.closeResult = CloseResult::StillOpen;
        os.helper = HelperResult::Cancelled;
        Engine e(os, g_dir);
        const Report r = e.start(sampleConfig());
        CHECK(says(r, L"no High performance") && says(r, L"still open") && says(r, L"No admin permission"));
        CHECK(os.plan == kBalanced && os.services.size() == 1);
        e.stop(sampleConfig());
        CHECK(os.opened.empty() && !e.gaming());
    }
    {   // The user picked another plan while gaming, and doesn't want apps reopened
        FakeOs os;
        Engine e(os, g_dir);
        Config c = sampleConfig();
        c.reopen = false;
        e.start(c);
        os.plan = L"{A1841308-3541-4FAB-BC81-F71556F20B4A}";
        CHECK(says(e.stop(c), L"left alone") && os.plan.find(L"A1841308") != std::wstring::npos && os.opened.empty());
    }
    {   // An app the user already started again isn't started twice
        FakeOs os;
        Engine e(os, g_dir);
        e.start(sampleConfig());
        os.running.push_back(L"discord.exe");
        e.stop(sampleConfig());
        CHECK(os.opened.empty());
    }
    {   // Services that can't be restarted are reported
        FakeOs os;
        Engine e(os, g_dir);
        e.start(sampleConfig());
        os.helper = HelperResult::Cancelled;
        CHECK(says(e.stop(sampleConfig()), L"Restarting the PC"));
    }
    {   // Windows shutting down restores the power plan
        FakeOs os;
        Engine e(os, g_dir);
        e.start(sampleConfig());
        e.shutdown();
        CHECK(os.plan == kBalanced && !e.gaming());
    }
    {   // No place to write the undo file: change nothing
        FakeOs os;
        Engine e(os, g_dir + L"\\missing\\folder");
        CHECK(problem(e.start(sampleConfig())) && os.plan == kBalanced && os.running.size() == 2);
    }
}

static void testRules()
{
    for (const wchar_t* p : {L"citadel.exe", L"explorer.exe", L"radeonsoftware.exe", L"vgtray.exe", L"msedgewebview2.exe", L"steamwebhelper.exe"})
        CHECK(isProtectedApp(p));
    for (const wchar_t* p : {L"discord.exe", L"chrome.exe", L"steam.exe", L"spotify.exe"}) CHECK(!isProtectedApp(p));
    CHECK(!appNote(L"steam.exe").empty() && appNote(L"chrome.exe").empty());
    CHECK(!isKnownService(L"WinDefend") && !isKnownService(L"wuauserv"));

    const uint64_t gb = 1ull << 30;
    MemoryPeaks p;
    CHECK(!diagnose(p).problem);
    p.ramTotal = 64 * gb; p.ram = 20 * gb; p.vramTotal = 8 * gb; p.vram = 5 * gb; p.commitLimit = 70 * gb; p.commit = 25 * gb;
    CHECK(!diagnose(p).problem);
    p.vram = 8 * gb * 95 / 100;
    CHECK(diagnose(p).problem && diagnose(p).text.find(L"Video memory got nearly full") == 0);
    p.vramShared = 3 * gb;
    CHECK(diagnose(p).text.find(L"spilled into RAM") != std::wstring::npos);
    p.ram = 62 * gb; p.biggestApp = L"Leaky"; p.biggestAppBytes = 40 * gb;
    CHECK(diagnose(p).text.find(L"RAM nearly") == 0 && diagnose(p).text.find(L"Leaky, 40.0 GB") != std::wstring::npos);
    p = MemoryPeaks{}; p.commitLimit = 20 * gb; p.commit = 19 * gb;
    CHECK(diagnose(p).text.find(L"page file") != std::wstring::npos);
    CHECK(formatBytes(642ull << 20) == L"642 MB" && formatBytes(8 * gb) == L"8.0 GB");
}

// Real processes and windows
static void testApps(const std::wstring& dummy)
{
    const std::vector<std::wstring> names{L"normal-app.exe", L"tray-app.exe", L"save-app.exe", L"hidden-app.exe"};
    for (const auto& n : names) {
        const std::wstring to = g_dir + L"\\" + n;
        CHECK(CopyFileW(dummy.c_str(), to.c_str(), FALSE));
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        CHECK(CreateProcessW(to.c_str(), nullptr, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi));
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    Sleep(3000);
    const auto list = listApps();
    for (const auto& n : names)
        CHECK(std::any_of(list.begin(), list.end(), [&](const AppInfo& a) { return a.exe == n && a.bytes > 0; }));

    WindowsOs os;
    os.graceMs = 2500;
    std::vector<std::wstring> ask = names;
    ask.push_back(L"nothere.exe");
    for (const auto& a : list) CHECK(!isProtectedApp(a.exe) && a.name.find(L"Defender") == std::wstring::npos);
    const auto found = os.findApps(ask);
    CHECK(found.size() == 4);
    const auto res = os.closeApps(ask);
    CHECK(res.size() == 5);
    CHECK(res[0] == CloseResult::Closed);      // closed by itself
    CHECK(res[1] == CloseResult::Closed);      // went to the tray, then ended
    CHECK(res[2] == CloseResult::StillOpen);   // still showing a window: never killed
    CHECK(res[3] == CloseResult::Closed);
    CHECK(res[4] == CloseResult::NotRunning);
    CHECK(os.findApps(names).size() == 1);

    CHECK(os.openApp(found[0]));
    Sleep(1500);
    CHECK(os.findApps({L"normal-app.exe"}).size() == 1);
    CHECK(!os.openApp({L"gone.exe", L"Gone", g_dir + L"\\gone.exe", L""}));
    os.closeApps({L"normal-app.exe"});
    system("taskkill /f /im save-app.exe >nul 2>&1");
}

static void testServices()
{
    WindowsOs os;
    CHECK(!serviceExists(L"NoSuchServiceAtAll"));
    const bool rpc = os.serviceRunning(L"RpcSs");
    CHECK(runServiceHelper(!rpc, L"RpcSs") == 2);  // not on the list: refused, whatever is asked
    CHECK(os.serviceRunning(L"RpcSs") == rpc);
    if (serviceExists(L"Spooler")) {
        os.changeServices(true, {L"Spooler"});
        CHECK(os.serviceRunning(L"Spooler"));
        CHECK(os.changeServices(false, {L"Spooler"}) == HelperResult::Done && !os.serviceRunning(L"Spooler"));
        CHECK(os.changeServices(true, {L"Spooler"}) == HelperResult::Done && os.serviceRunning(L"Spooler"));
    } else
        std::printf("skip: no Spooler service here\n");
}

static void testPowerPlan()
{
    WindowsOs os;
    const std::wstring before = os.activePlan();
    if (before.empty()) { std::printf("skip: no power plans here (Wine)\n"); return; }
    CHECK(before.size() == 38);
    CHECK(!os.setPlan(L"{00000000-1111-2222-3333-444444444444}") && os.activePlan() == before);
    if (os.setPlan(kHighPerformance)) CHECK(os.activePlan() == kHighPerformance);
    else std::printf("note: no High performance plan here\n");
    CHECK(os.setPlan(before) && os.activePlan() == before);
}

// What Windows itself says about graphics cards, to compare with what Meters makes of it
static bool showGpuSources()
{
    bool counters = false;
    IDXGIFactory1* f = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&f)))) {
        IDXGIAdapter1* a = nullptr;
        for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; ++i) {
            DXGI_ADAPTER_DESC1 d{};
            a->GetDesc1(&d);
            std::printf("dxgi: '%ls' luid %08lx:%08lx flags %u, %ls\n", d.Description, static_cast<unsigned long>(d.AdapterLuid.HighPart),
                        static_cast<unsigned long>(d.AdapterLuid.LowPart), d.Flags, formatBytes(d.DedicatedVideoMemory).c_str());
            a->Release();
        }
        f->Release();
    }
    for (const wchar_t* path : {L"\\GPU Adapter Memory(*)\\Dedicated Usage", L"\\GPU Engine(*)\\Utilization Percentage"}) {
        PDH_HQUERY q = nullptr;
        PDH_HCOUNTER c = nullptr;
        PdhOpenQueryW(nullptr, 0, &q);
        const auto add = static_cast<unsigned long>(PdhAddEnglishCounterW(q, path, 0, &c));
        const auto one = static_cast<unsigned long>(PdhCollectQueryData(q));
        Sleep(600);
        const auto two = static_cast<unsigned long>(PdhCollectQueryData(q));
        DWORD bytes = 0, n = 0;
        const auto size = static_cast<unsigned long>(PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &bytes, &n, nullptr));
        std::vector<BYTE> buf(bytes + 1);
        auto* it = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W*>(buf.data());
        const auto get = static_cast<unsigned long>(PdhGetFormattedCounterArrayW(c, PDH_FMT_DOUBLE, &bytes, &n, it));
        std::printf("pdh: %ls add %08lx collect %08lx %08lx size %08lx (%lu bytes) get %08lx, %lu items\n", path, add, one, two, size, bytes, get, n);
        for (DWORD i = 0; get == 0 && i < n && i < 3; ++i)
            std::printf("pdh:   '%ls' status %08lx value %f\n", it[i].szName, it[i].FmtValue.CStatus, it[i].FmtValue.doubleValue);
        counters = get == 0 && n > 0;
        PdhCloseQuery(q);
    }
    return counters;
}

static void testMeters()
{
    if (showGpuSources()) {
        Meters soft(true);
        soft.sample(true);
        Sleep(500);
        const Sample g = soft.sample(true);
        std::printf("meters: software renderer gpu %d%%, memory found %d\n", g.gpu, g.vramFound);
        CHECK(g.gpu >= 0 && g.vramFound);
    } else
        std::printf("skip: no GPU counters here\n");
    Meters m;
    m.sample(true);
    Sleep(500);
    const Sample s = m.sample(true);
    std::printf("meters: cpu %d%%, ram %ls of %ls, gpu '%ls' %d%%, vram known %d\n", s.cpu, formatBytes(s.ram).c_str(),
                formatBytes(s.ramTotal).c_str(), m.gpuName().c_str(), s.gpu, s.vramKnown);
    CHECK(s.cpu >= 0 && s.cpu <= 100 && s.ram > 0 && s.ram < s.ramTotal);
    std::printf("cpu: %ls\n", cpuName().c_str());
}

// tests.exe [logic|apps|services|power|meters]: the parts don't share anything, so they can run side by side
int wmain(int argc, wchar_t** argv)
{
    const std::wstring part = argc > 1 ? argv[1] : L"";
    auto wants = [&](const wchar_t* p) { return part.empty() || part == p; };
    wchar_t tmp[MAX_PATH] = {}, self[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp);
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    g_dir = std::wstring(tmp) + L"citadel-test-" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(g_dir.c_str(), nullptr);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::wstring dummy = self;
    dummy = dummy.substr(0, dummy.find_last_of(L'\\') + 1) + L"dummy.exe";
    if (wants(L"logic")) { testFiles(); testEngine(); testRules(); }
    if (wants(L"apps")) testApps(dummy);
    if (wants(L"services")) testServices();
    if (wants(L"power")) { testPowerPlan(); ++g_passed; }
    if (wants(L"meters")) testMeters();
    std::printf("%ls: %d passed, %d failed\n", part.empty() ? L"all" : part.c_str(), g_passed, g_failed);
    if (g_passed + g_failed == 0) return 1;
    return g_failed ? 1 : 0;
}
