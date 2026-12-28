// The real Windows implementation of Os, plus the app list and the meters.
#pragma once

#include "core.h"

#include <windows.h>
#include <pdh.h>

namespace citadel {

struct AppInfo {
    std::wstring exe, name;
    uint64_t bytes = 0;
};

class WindowsOs : public Os {
public:
    std::wstring activePlan() override;
    bool setPlan(const std::wstring& guid) override;
    std::vector<ClosedApp> findApps(const std::vector<std::wstring>& exes) override;
    std::vector<CloseResult> closeApps(const std::vector<std::wstring>& exes) override;
    bool openApp(const ClosedApp& app) override;
    bool serviceRunning(const std::wstring& id) override;
    HelperResult changeServices(bool start, const std::vector<std::wstring>& ids) override;

    DWORD graceMs = 6000;  // how long an app gets to close by itself
};

std::vector<AppInfo> listApps();  // the user's programs, biggest first
bool serviceExists(const std::wstring& id);
int runServiceHelper(bool start, const std::wstring& commaList);  // the elevated half of changeServices()

struct Sample {
    int cpu = -1, gpu = -1;  // percent, -1 when unknown
    uint64_t ram = 0, ramTotal = 0;
    uint64_t commit = 0, commitLimit = 0;
    uint64_t vram = 0, vramTotal = 0, vramShared = 0;
    bool vramFound = false;  // Windows has numbers for this card
    bool vramKnown = false;  // ... and the card has memory of its own
};

class Meters {
public:
    // softwareOnly picks Windows' software renderer: test machines have no real card, but it has the same counters
    explicit Meters(bool softwareOnly = false);
    ~Meters();
    Sample sample(bool withGpuLoad);
    const std::wstring& gpuName() const { return m_gpuName; }

private:
    void findGpu(bool softwareOnly);
    PDH_HQUERY m_memQuery = nullptr, m_loadQuery = nullptr;
    PDH_HCOUNTER m_dedicated = nullptr, m_shared = nullptr, m_engines = nullptr;
    std::wstring m_gpuName, m_luid;
    uint64_t m_vramTotal = 0;
    uint64_t m_idle = 0, m_busy = 0;
};

std::wstring cpuName();

}  // namespace citadel
