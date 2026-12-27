#include "core.h"

#include <windows.h>

#include <algorithm>
#include <cwchar>
#include <iterator>

namespace citadel {

const wchar_t* const kHighPerformance = L"{8C5E7FDA-E8BF-4A96-9A85-A6E23A8C635C}";

// ── Text ────────────────────────────────────────────────────────────────────

std::wstring lower(std::wstring s)
{
    if (!s.empty())
        CharLowerBuffW(s.data(), static_cast<DWORD>(s.size()));
    return s;
}

std::wstring fileName(const std::wstring& path)
{
    const size_t i = path.find_last_of(L"\\/");
    return i == std::wstring::npos ? path : path.substr(i + 1);
}

std::wstring formatBytes(uint64_t bytes)
{
    wchar_t buf[32];
    const double mb = bytes / 1048576.0;
    if (mb >= 1000)
        swprintf(buf, std::size(buf), L"%.1f GB", mb / 1024);
    else
        swprintf(buf, std::size(buf), L"%.0f MB", mb);
    return buf;
}

namespace {

std::string toUtf8(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring fromUtf8(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

// Files are "key=field<TAB>field" lines, so a field can't hold tabs or line breaks
std::string line(const char* key, std::initializer_list<std::wstring> fields)
{
    std::string out = std::string(key) + "=";
    bool first = true;
    for (std::wstring f : fields) {
        std::replace_if(f.begin(), f.end(), [](wchar_t c) { return c < 32; }, L' ');
        if (!first) out += '\t';
        out += toUtf8(f);
        first = false;
    }
    return out + "\n";
}

template <typename Fn>
void eachLine(const std::string& text, Fn fn)
{
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        std::string l = text.substr(pos, end - pos);
        pos = end + 1;
        if (!l.empty() && l.back() == '\r') l.pop_back();
        const size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::vector<std::wstring> fields;
        size_t from = eq + 1;
        for (;;) {
            const size_t tab = l.find('\t', from);
            fields.push_back(fromUtf8(l.substr(from, tab == std::string::npos ? tab : tab - from)));
            if (tab == std::string::npos) break;
            from = tab + 1;
        }
        fn(l.substr(0, eq), fields);
    }
}

std::wstring joinNames(const std::vector<std::wstring>& v)
{
    std::wstring out;
    for (size_t i = 0; i < v.size(); ++i)
        out += (i == 0 ? L"" : i + 1 == v.size() ? L" and " : L", ") + v[i];
    return out;
}

std::wstring serviceName(const std::wstring& id)
{
    for (const auto& s : knownServices())
        if (id == s.id) return s.name;
    return id;
}

}  // namespace

// ── Config and state ────────────────────────────────────────────────────────

bool Config::hasApp(const std::wstring& exe) const
{
    return std::any_of(apps.begin(), apps.end(), [&](const AppChoice& a) { return a.exe == exe; });
}

void Config::setApp(const std::wstring& exe, const std::wstring& name, bool on)
{
    apps.erase(std::remove_if(apps.begin(), apps.end(), [&](const AppChoice& a) { return a.exe == exe; }), apps.end());
    if (on) apps.push_back({exe, name});
}

bool Config::hasService(const std::wstring& id) const
{
    return std::find(services.begin(), services.end(), id) != services.end();
}

void Config::setService(const std::wstring& id, bool on)
{
    services.erase(std::remove(services.begin(), services.end(), id), services.end());
    if (on) services.push_back(id);
}

std::string serialize(const Config& c)
{
    std::string out;
    out += line("power_plan", {c.powerPlan ? L"1" : L"0"});
    out += line("reopen", {c.reopen ? L"1" : L"0"});
    for (const auto& a : c.apps) out += line("app", {a.exe, a.name});
    for (const auto& s : c.services) out += line("service", {s});
    return out;
}

Config parseConfig(const std::string& text)
{
    Config c;
    eachLine(text, [&](const std::string& key, const std::vector<std::wstring>& f) {
        if (key == "power_plan") c.powerPlan = f[0] == L"1";
        else if (key == "reopen") c.reopen = f[0] == L"1";
        else if (key == "app") {
            // The file can be edited by hand, so the never-close rule applies here too
            const std::wstring exe = lower(fileName(f[0]));
            if (!exe.empty() && !isProtectedApp(exe))
                c.setApp(exe, f.size() > 1 && !f[1].empty() ? f[1] : exe, true);
        }
        else if (key == "service" && isKnownService(f[0])) c.setService(f[0], true);
    });
    return c;
}

std::string serialize(const State& s)
{
    std::string out = "gaming=1\n";
    if (!s.previousPlan.empty()) out += line("previous_plan", {s.previousPlan});
    for (const auto& a : s.closed) out += line("closed", {a.exe, a.name, a.path, a.aumid});
    for (const auto& id : s.stopped) out += line("stopped", {id});
    return out;
}

State parseState(const std::string& text)
{
    State s;
    eachLine(text, [&](const std::string& key, const std::vector<std::wstring>& f) {
        if (key == "previous_plan") s.previousPlan = f[0];
        else if (key == "closed" && f.size() == 4) s.closed.push_back({f[0], f[1], f[2], f[3]});
        else if (key == "stopped" && isKnownService(f[0])) s.stopped.push_back(f[0]);
    });
    return s;
}

bool writeFileAtomic(const std::wstring& path, const std::string& data)
{
    const std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = WriteFile(h, data.data(), DWORD(data.size()), &written, nullptr) && written == data.size() &&
                    FlushFileBuffers(h);
    CloseHandle(h);
    if (ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
    DeleteFileW(tmp.c_str());
    return false;
}

bool readFile(const std::wstring& path, std::string* out)
{
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    out->clear();
    char buf[4096];
    DWORD n = 0;
    bool ok = true;
    while ((ok = ReadFile(h, buf, sizeof buf, &n, nullptr)) && n > 0 && out->size() < 1024 * 1024)
        out->append(buf, n);
    CloseHandle(h);
    return ok;
}

// ── Rules ───────────────────────────────────────────────────────────────────

const std::vector<ServiceInfo>& knownServices()
{
    static const std::vector<ServiceInfo> list{
        {L"WSearch", L"Pause Windows Search indexing", L"asks for admin"},
        {L"SysMain", L"Pause SysMain (app preloading)", L"asks for admin"},
        {L"DiagTrack", L"Pause Windows diagnostics", L"asks for admin"},
        {L"Spooler", L"Pause printing", L"asks for admin"},
    };
    return list;
}

bool isKnownService(const std::wstring& id)
{
    for (const auto& s : knownServices())
        if (id == s.id) return true;
    return false;
}

namespace {
template <size_t N>
bool startsWithAny(const std::wstring& exe, const wchar_t* const (&list)[N])
{
    for (const wchar_t* p : list)
        if (exe.compare(0, wcslen(p), p) == 0) return true;
    return false;
}
}  // namespace

// Prefixes of lower-case file names. Programs under C:\Windows are already left out by path.
bool isProtectedApp(const std::wstring& exe)
{
    static const wchar_t* const list[] = {
        L"citadel", L"explorer.exe",
        // Graphics drivers and their control panels
        L"radeonsoftware", L"amdrs", L"amdow", L"cncmd", L"atie", L"amdnoisesuppression", L"nvcontainer", L"nvidia",
        // Anti-cheat: Vanguard needs a reboot once its tray app is closed
        L"vgtray", L"vgc", L"easyanticheat", L"beservice", L"beclient", L"faceit",
        // Security and audio
        L"msmpeng", L"securityhealth", L"rtkaud", L"ravbg", L"nahimic",
        // Parts of other programs: closing one breaks its owner
        L"msedgewebview2", L"steamwebhelper", L"steamservice", L"gameoverlayui", L"gamebar",
    };
    return startsWithAny(exe, list);
}

std::wstring appNote(const std::wstring& exe)
{
    static const wchar_t* const launchers[] = {
        L"steam.exe", L"epicgameslauncher", L"epicwebhelper", L"battle.net", L"agent.exe", L"riotclient",
        L"eadesktop", L"eabackground", L"ealauncher", L"origin.exe", L"upc.exe", L"ubisoftconnect",
        L"galaxyclient", L"xboxpcapp", L"xboxapp", L"rockstar", L"socialclub", L"minecraftlauncher",
    };
    static const wchar_t* const gear[] = {
        L"lghub", L"razer", L"icue", L"corsair", L"steelseries", L"armourycrate", L"synapse", L"ngenuity", L"wootility",
    };
    static const wchar_t* const voice[] = {L"discord", L"ts3client", L"teamspeak", L"ms-teams", L"skype"};
    if (startsWithAny(exe, launchers)) return L"games may need it";
    if (startsWithAny(exe, gear)) return L"mouse settings";
    if (startsWithAny(exe, voice)) return L"ends voice chat";
    return {};
}

// ── Engine ──────────────────────────────────────────────────────────────────

Engine::Engine(Os& os, std::wstring folder)
    : m_os(os), m_config(folder + L"\\config.ini"), m_state(folder + L"\\gaming-state.ini")
{
}

bool Engine::gaming() const { return GetFileAttributesW(m_state.c_str()) != INVALID_FILE_ATTRIBUTES; }

Config Engine::loadConfig() const
{
    std::string text;
    return readFile(m_config, &text) ? parseConfig(text) : Config{};
}

bool Engine::saveConfig(const Config& cfg) const { return writeFileAtomic(m_config, serialize(cfg)); }
bool Engine::saveState(const State& s) const { return writeFileAtomic(m_state, serialize(s)); }

State Engine::loadState() const
{
    std::string text;
    return readFile(m_state, &text) ? parseState(text) : State{};
}

// Each change is written to the state file before it is made, so a crash halfway can still be undone.
Report Engine::start(const Config& cfg)
{
    Report r;
    if (gaming()) return {{Step::Info, L"Gaming mode is already on."}};

    State s;
    if (!saveState(s))
        return {{Step::Problem, L"Couldn't save the undo information, so nothing was changed."}};

    if (cfg.powerPlan) {
        const std::wstring before = m_os.activePlan();
        if (before.empty())
            r.push_back({Step::Problem, L"Couldn't read the power plan, so it was left alone."});
        else if (before == kHighPerformance)
            r.push_back({Step::Info, L"The High performance power plan was already on."});
        else {
            s.previousPlan = before;
            if (saveState(s) && m_os.setPlan(kHighPerformance) && m_os.activePlan() == kHighPerformance)
                r.push_back({Step::Ok, L"Switched to the High performance power plan."});
            else {
                s.previousPlan.clear();
                saveState(s);
                r.push_back({Step::Problem, L"This PC has no High performance power plan. Left it as it was."});
            }
        }
    }

    std::vector<std::wstring> wanted;
    for (const auto& a : cfg.apps)
        if (!isProtectedApp(a.exe)) wanted.push_back(a.exe);
    const std::vector<ClosedApp> running = m_os.findApps(wanted);
    if (!running.empty()) {
        s.closed = running;
        if (!saveState(s)) {
            s.closed.clear();
            r.push_back({Step::Problem, L"Couldn't save the undo information, so no apps were closed."});
        } else {
            std::vector<std::wstring> exes, closed;
            for (const auto& a : running) exes.push_back(a.exe);
            const std::vector<CloseResult> results = m_os.closeApps(exes);
            s.closed.clear();
            for (size_t i = 0; i < running.size(); ++i) {
                const CloseResult res = i < results.size() ? results[i] : CloseResult::StillOpen;
                if (res == CloseResult::Closed) {
                    s.closed.push_back(running[i]);
                    closed.push_back(running[i].name);
                } else if (res == CloseResult::StillOpen)
                    r.push_back({Step::Problem, running[i].name + L" is still open. It may be asking you to save something."});
                else if (res == CloseResult::Denied)
                    r.push_back({Step::Problem, running[i].name + L" runs as administrator, so it was left open."});
            }
            saveState(s);
            if (!closed.empty()) r.push_back({Step::Ok, L"Closed " + joinNames(closed) + L"."});
        }
    }

    std::vector<std::wstring> stop;
    for (const auto& id : cfg.services)
        if (isKnownService(id) && m_os.serviceRunning(id)) stop.push_back(id);
    if (!stop.empty()) {
        s.stopped = stop;
        if (saveState(s)) {
            const HelperResult res = m_os.changeServices(false, stop);
            s.stopped.clear();
            for (const auto& id : stop) {
                if (!m_os.serviceRunning(id)) {
                    s.stopped.push_back(id);
                    r.push_back({Step::Ok, serviceName(id) + L": done."});
                } else if (res != HelperResult::Cancelled)
                    r.push_back({Step::Problem, serviceName(id) + L": Windows refused."});
            }
            if (res == HelperResult::Cancelled)
                r.push_back({Step::Info, L"No admin permission, so Windows services were left running."});
            saveState(s);
        }
    }

    if (r.empty()) r.push_back({Step::Info, L"Nothing needed changing."});
    return r;
}

void Engine::restorePlan(const State& s, Report& r)
{
    if (s.previousPlan.empty()) return;
    if (m_os.activePlan() != kHighPerformance)
        r.push_back({Step::Info, L"The power plan was changed since, so it was left alone."});
    else if (m_os.setPlan(s.previousPlan) && m_os.activePlan() == s.previousPlan)
        r.push_back({Step::Ok, L"Power plan is back to what it was."});
    else
        r.push_back({Step::Problem, L"Couldn't restore the power plan. Change it in Windows' power settings."});
}

Report Engine::stop(const Config& cfg)
{
    if (!gaming()) return {{Step::Info, L"Gaming mode is already off."}};
    Report r;
    const State s = loadState();
    restorePlan(s, r);

    std::vector<std::wstring> start;
    for (const auto& id : s.stopped)
        if (!m_os.serviceRunning(id)) start.push_back(id);
    if (!start.empty()) {
        m_os.changeServices(true, start);
        bool all = true;
        for (const auto& id : start) all = all && m_os.serviceRunning(id);
        if (all) r.push_back({Step::Ok, L"Windows services are running again."});
        else r.push_back({Step::Problem, L"Some Windows services are still paused. Restarting the PC brings them back."});
    }

    if (cfg.reopen && !s.closed.empty()) {
        std::vector<std::wstring> exes, opened;
        for (const auto& a : s.closed) exes.push_back(a.exe);
        const std::vector<ClosedApp> already = m_os.findApps(exes);
        for (const auto& a : s.closed) {
            if (std::any_of(already.begin(), already.end(), [&](const ClosedApp& b) { return b.exe == a.exe; })) continue;
            if (m_os.openApp(a)) opened.push_back(a.name);
            else r.push_back({Step::Problem, L"Couldn't reopen " + a.name + L"."});
        }
        if (!opened.empty()) r.push_back({Step::Ok, L"Reopened " + joinNames(opened) + L"."});
    }

    if (!DeleteFileW(m_state.c_str()))
        r.push_back({Step::Problem, L"Couldn't clear the Gaming mode marker, so it may still show as on."});
    if (r.empty()) r.push_back({Step::Info, L"Nothing needed putting back."});
    return r;
}

// Paused services and closed apps don't survive a restart; the power plan does.
void Engine::shutdown()
{
    if (!gaming()) return;
    Report r;
    restorePlan(loadState(), r);
    DeleteFileW(m_state.c_str());
}

// ── Diagnosis ───────────────────────────────────────────────────────────────

Verdict diagnose(const MemoryPeaks& p)
{
    auto over = [](uint64_t used, uint64_t total, double share) { return total > 0 && used >= total * share; };
    const std::wstring vram = formatBytes(p.vram) + L" of " + formatBytes(p.vramTotal);
    const std::wstring ram = formatBytes(p.ram) + L" of " + formatBytes(p.ramTotal);

    if (over(p.ram, p.ramTotal, 0.92)) {
        std::wstring t = L"RAM nearly filled up (" + ram + L").";
        if (!p.biggestApp.empty())
            t += L" Biggest: " + p.biggestApp + L", " + formatBytes(p.biggestAppBytes) + L".";
        return {true, t};
    }
    if (over(p.vram, p.vramTotal, 0.90) && p.vramShared >= (1ull << 30))
        return {true, L"Video memory filled up (" + vram + L") and " + formatBytes(p.vramShared) +
                          L" spilled into RAM. Lower texture quality in the game."};
    if (over(p.vram, p.vramTotal, 0.93))
        return {true, L"Video memory got nearly full (" + vram + L"). If a game stutters, lower texture quality first."};
    if (over(p.commit, p.commitLimit, 0.92))
        return {true, L"Windows ran low on total memory. Set the page file to \"System managed\" in Windows."};
    return {false, L"Nothing has run out so far. Play for a while, then check back here."};
}

}  // namespace citadel
