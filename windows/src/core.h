// Mode switching logic: what to change, how to remember it, how to put it back.
// Everything that touches Windows goes through the Os interface so it can be faked in tests.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace citadel {

std::wstring lower(std::wstring s);
std::wstring fileName(const std::wstring& path);
std::wstring formatBytes(uint64_t bytes);

// ── What the user picked ──

struct AppChoice {
    std::wstring exe;   // lower-case file name; full paths change with every Discord/Chrome update
    std::wstring name;  // shown while the app isn't running
};

struct Config {
    bool powerPlan = true;
    bool reopen = true;
    std::vector<AppChoice> apps;
    std::vector<std::wstring> services;

    bool hasApp(const std::wstring& exe) const;
    void setApp(const std::wstring& exe, const std::wstring& name, bool on);
    bool hasService(const std::wstring& service) const;
    void setService(const std::wstring& service, bool on);
};

// ── What Gaming mode changed, saved to disk so it survives a crash ──

struct ClosedApp {
    std::wstring exe, name, path, aumid;  // aumid: set for Microsoft Store apps, which can't be started by path
};

struct State {
    std::wstring previousPlan;
    std::vector<ClosedApp> closed;
    std::vector<std::wstring> stopped;
};

std::string serialize(const Config& c);
std::string serialize(const State& s);
Config parseConfig(const std::string& text);
State parseState(const std::string& text);

// ── App and service rules ──

struct ServiceInfo {
    const wchar_t* id;
    const wchar_t* name;
    const wchar_t* note;
};
const std::vector<ServiceInfo>& knownServices();  // the only services Citadel will ever touch
bool isKnownService(const std::wstring& id);

bool isProtectedApp(const std::wstring& exe);     // never listed, never closed
std::wstring appNote(const std::wstring& exe);    // a warning for launchers and the like, or empty

// ── The Windows side ──

enum class CloseResult { Closed, StillOpen, Denied, NotRunning };
enum class HelperResult { Done, Cancelled, Failed };

struct Os {
    virtual ~Os() = default;
    virtual std::wstring activePlan() = 0;                     // GUID text, empty when unknown
    virtual bool setPlan(const std::wstring& guid) = 0;
    virtual std::vector<ClosedApp> findApps(const std::vector<std::wstring>& exes) = 0;  // the running ones
    virtual std::vector<CloseResult> closeApps(const std::vector<std::wstring>& exes) = 0;
    virtual bool openApp(const ClosedApp& app) = 0;
    virtual bool serviceRunning(const std::wstring& id) = 0;
    virtual HelperResult changeServices(bool start, const std::vector<std::wstring>& ids) = 0;
};

extern const wchar_t* const kHighPerformance;

struct Step {
    enum Kind { Ok, Info, Problem } kind;
    std::wstring text;
};
using Report = std::vector<Step>;

class Engine {
public:
    Engine(Os& os, std::wstring folder);
    bool gaming() const;
    Report start(const Config& cfg);
    Report stop(const Config& cfg);
    void shutdown();  // Windows is shutting down: undo the one thing that would outlive a reboot
    Config loadConfig() const;
    bool saveConfig(const Config& cfg) const;

private:
    bool saveState(const State& s) const;
    State loadState() const;
    void restorePlan(const State& s, Report& r);

    Os& m_os;
    std::wstring m_config, m_state;
};

// ── Memory diagnosis ──

struct MemoryPeaks {
    uint64_t ram = 0, ramTotal = 0;
    uint64_t commit = 0, commitLimit = 0;
    uint64_t vram = 0, vramTotal = 0;
    uint64_t vramShared = 0;  // graphics data that ended up in normal RAM
    std::wstring biggestApp;
    uint64_t biggestAppBytes = 0;
};

struct Verdict {
    bool problem = false;
    std::wstring text;
};
Verdict diagnose(const MemoryPeaks& p);

bool writeFileAtomic(const std::wstring& path, const std::string& data);
bool readFile(const std::wstring& path, std::string* out);

}  // namespace citadel
