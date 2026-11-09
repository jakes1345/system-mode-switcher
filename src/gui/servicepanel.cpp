#include "servicepanel.h"

#include "widgets.h"

#include <QComboBox>
#include <QCoreApplication>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMap>
#include <QPointer>
#include <QScrollArea>
#include <QSlider>
#include <QThreadPool>
#include <QVBoxLayout>

namespace citadel::gui {

// ── ServiceRow ──────────────────────────────────────────────────────────────

ServiceRow::ServiceRow(const QString& k, const QString& display, const QString& description, QWidget* parent)
    : QWidget(parent), key(k), m_baseDesc(description)
{
    setRole(this, "service-row");
    setAttribute(Qt::WA_StyledBackground);
    auto* h = new QHBoxLayout(this);
    h->setContentsMargins(18, 10, 18, 10);
    h->setSpacing(10);
    auto* v = new QVBoxLayout;
    v->setSpacing(1);
    m_name = makeLabel(display, "service-name");
    m_desc = makeLabel(description, "service-desc");
    v->addWidget(m_name);
    v->addWidget(m_desc);
    h->addLayout(v, 1);
    m_dot = new StatusDot(this);
    h->addWidget(m_dot, 0, Qt::AlignVCenter);
    toggle = new ToggleSwitch(this);
    h->addWidget(toggle, 0, Qt::AlignVCenter);
}

void ServiceRow::setInstalled(bool installed)
{
    m_desc->setText(installed ? m_baseDesc : m_baseDesc + QStringLiteral(" (Not Installed)"));
    toggle->setEnabled(installed);
    m_dot->setEnabled(installed);
}

void ServiceRow::setStatus(bool active) { m_dot->setOn(active); }

bool ServiceRow::matches(const QString& query) const
{
    if (query.isEmpty())
        return true;
    return m_name->text().contains(query, Qt::CaseInsensitive) || m_desc->text().contains(query, Qt::CaseInsensitive)
        || key.contains(query, Qt::CaseInsensitive);
}

// ── ServicePanel ────────────────────────────────────────────────────────────

namespace {

QFrame* separator()
{
    auto* f = new QFrame;
    f->setFrameShape(QFrame::HLine);
    setRole(f, "separator");
    f->setFixedHeight(1);
    return f;
}

}  // namespace

ServicePanel::ServicePanel(const Config& config, QWidget* parent) : QWidget(parent), m_config(config)
{
    setRole(this, "panel-bg");
    setAttribute(Qt::WA_StyledBackground);
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    m_search = new QLineEdit(this);
    m_search->setPlaceholderText(QStringLiteral("Search services..."));
    m_search->setClearButtonEnabled(true);
    setRole(m_search, "search-entry");
    auto* searchBox = new QHBoxLayout;
    searchBox->setContentsMargins(12, 12, 12, 4);
    searchBox->addWidget(m_search);
    outer->addLayout(searchBox);
    connect(m_search, &QLineEdit::textChanged, this, &ServicePanel::onSearch);

    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* inner = new QWidget;
    setRole(inner, "panel-bg");
    auto* box = new QVBoxLayout(inner);
    box->setContentsMargins(12, 8, 12, 8);
    box->setSpacing(2);

    // Services grouped by category, categories alphabetical
    QMap<QString, QList<ServiceConfig>> categories;
    for (const auto& s : config.services)
        categories[s.category].append(s);
    for (auto it = categories.cbegin(); it != categories.cend(); ++it) {
        auto* label = makeLabel(it.key().toUpper() + QStringLiteral(" SERVICES"), "section-label", 2);
        label->setContentsMargins(0, 8, 0, 4);
        box->addWidget(label);
        for (const auto& s : it.value()) {
            auto* row = new ServiceRow(s.name, s.display, s.description);
            m_serviceRows.insert(s.name, row);
            m_serviceOrder << s.name;
            box->addWidget(row);
        }
    }

    if (!config.processes.isEmpty()) {
        box->addSpacing(8);
        box->addWidget(separator());
        auto* label = makeLabel(QStringLiteral("PROCESSES"), "section-label", 2);
        label->setContentsMargins(0, 8, 0, 4);
        box->addWidget(label);
        for (const auto& p : config.processes) {
            auto* row = new ServiceRow(p.id, p.display, p.description);
            m_processRows.insert(p.id, row);
            m_processOrder << p.id;
            box->addWidget(row);
        }
    }

    // ── Hardware cockpit ──
    box->addSpacing(12);
    box->addWidget(separator());
    auto* hw = makeLabel(QStringLiteral("HARDWARE COCKPIT"), "section-label", 2);
    hw->setContentsMargins(0, 8, 0, 8);
    box->addWidget(hw);

    m_govCombo = addTweakCombo(box, QStringLiteral("CPU Frequency Governor"),
                               {{QStringLiteral("performance"), QStringLiteral("High Performance")},
                                {QStringLiteral("schedutil"), QStringLiteral("Balanced (schedutil)")},
                                {QStringLiteral("powersave"), QStringLiteral("Power Efficient")}},
                               QStringLiteral("performance"));

    const GpuVendor vendor = gpuVendor();
    if (vendor == GpuVendor::Nvidia || vendor == GpuVendor::Amd) {
        const auto [mn, mx, df] = gpuPowerLimits();
        m_plSlider = addTweakSlider(box, QStringLiteral("%1 Power Limit (W)").arg(gpuVendorName(vendor).toUpper()), mn,
                                    mx, df, nullptr);
    }

    m_thpCombo = addTweakCombo(box, QStringLiteral("Transparent Hugepages"),
                               {{QStringLiteral("always"), QStringLiteral("Always (AI Focus)")},
                                {QStringLiteral("madvise"), QStringLiteral("Madvise (Balanced)")},
                                {QStringLiteral("never"), QStringLiteral("Disabled")}},
                               QStringLiteral("madvise"));

    // ── System core tweaks ──
    box->addSpacing(12);
    box->addWidget(separator());
    auto* sw = makeLabel(QStringLiteral("SYSTEM CORE TWEAKS"), "section-label", 2);
    sw->setContentsMargins(0, 8, 0, 8);
    box->addWidget(sw);

    // Live values arrive asynchronously (refreshSwitches); these defaults render instantly
    m_swapSlider = addTweakSlider(box, QStringLiteral("Kernel Swappiness"), 0, 100, 60, nullptr);
    m_unredirect = addTweakSwitch(box, QStringLiteral("Unredirect Fullscreen (Low Latency)"));
    m_gpuPerf = addTweakSwitch(box, vendor == GpuVendor::Nvidia ? QStringLiteral("NVIDIA Adaptive Perf")
                                                                : QStringLiteral("AMD Performance Mode"));
    box->addSpacing(12);
    box->addWidget(separator());
    box->addStretch(1);

    scroll->setWidget(inner);
    outer->addWidget(scroll, 1);
}

QWidget* ServicePanel::addTweakRow(QVBoxLayout* box, const QString& label, QWidget* control)
{
    auto* row = new QWidget;
    setRole(row, "tweak-row");
    row->setAttribute(Qt::WA_StyledBackground);
    auto* h = new QHBoxLayout(row);
    h->setContentsMargins(4, 8, 4, 8);
    h->setSpacing(10);
    h->addWidget(makeLabel(label, "tweak-label"), 1);
    h->addWidget(control, 0, Qt::AlignVCenter);
    box->addWidget(row);
    return row;
}

ToggleSwitch* ServicePanel::addTweakSwitch(QVBoxLayout* box, const QString& label)
{
    auto* sw = new ToggleSwitch;
    addTweakRow(box, label, sw);
    return sw;
}

QSlider* ServicePanel::addTweakSlider(QVBoxLayout* box, const QString& label, int low, int high, int value,
                                      QLabel** valueLabel)
{
    auto* holder = new QWidget;
    auto* h = new QHBoxLayout(holder);
    h->setContentsMargins(0, 0, 0, 0);
    h->setSpacing(8);
    auto* s = new QSlider(Qt::Horizontal);
    s->setRange(low, high);
    s->setPageStep(5);
    s->setFixedWidth(150);
    s->setValue(value);
    auto* v = makeLabel(QString::number(value), "slider-value");
    v->setMinimumWidth(30);
    v->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    connect(s, &QSlider::valueChanged, v, [v](int n) { v->setText(QString::number(n)); });
    h->addWidget(v);
    h->addWidget(s);
    addTweakRow(box, label, holder);
    if (valueLabel)
        *valueLabel = v;
    return s;
}

QComboBox* ServicePanel::addTweakCombo(QVBoxLayout* box, const QString& label,
                                       const QList<QPair<QString, QString>>& options, const QString& active)
{
    auto* cb = new QComboBox;
    for (const auto& [id, text] : options)
        cb->addItem(text, id);
    cb->setCurrentIndex(qMax(0, cb->findData(active)));
    addTweakRow(box, label, cb);
    return cb;
}

void ServicePanel::runProbe(bool full, std::function<void(const Probe&)> apply)
{
    // systemctl/docker/gsettings happen off the UI thread so the window never stalls
    const QStringList services = m_serviceOrder;
    const QList<ProcessConfig> processes = m_config.processes;
    QPointer<ServicePanel> self(this);
    QThreadPool::globalInstance()->start([self, services, processes, full, apply] {
        Probe probe;
        probe.snapshot = takeSnapshot(services, processes);
        if (full) {
            probe.swappiness = readSwappiness();
            probe.unredirect = readCompositorUnredirect();
            probe.gpuPerf = readGpuPerformanceMode();
        }
        QMetaObject::invokeMethod(
            qApp, [self, probe, apply] {
                if (self)
                    apply(probe);
            },
            Qt::QueuedConnection);
    });
}

void ServicePanel::applySnapshot(const Snapshot& s, bool setSwitches)
{
    for (auto it = m_serviceRows.cbegin(); it != m_serviceRows.cend(); ++it) {
        const bool active = s.serviceActive(it.key());
        it.value()->setInstalled(s.serviceInstalled(it.key()));
        it.value()->setStatus(active);
        if (setSwitches)
            it.value()->toggle->setChecked(active);
    }
    for (auto it = m_processRows.cbegin(); it != m_processRows.cend(); ++it) {
        const bool running = s.processRunning.value(it.key());
        it.value()->setStatus(running);
        if (setSwitches)
            it.value()->toggle->setChecked(running);
    }
}

void ServicePanel::refreshStatus()
{
    runProbe(false, [this](const Probe& p) { applySnapshot(p.snapshot, false); });
}

void ServicePanel::refreshSwitches(std::function<void()> onDone)
{
    // Right after an apply the reconciler is still converging: dots only
    if (applyGuard) {
        refreshStatus();
        if (onDone)
            onDone();
        return;
    }
    runProbe(true, [this, onDone](const Probe& p) {
        applySnapshot(p.snapshot, true);
        m_swapSlider->setValue(p.swappiness);
        m_unredirect->setChecked(p.unredirect);
        if (p.gpuPerf)
            m_gpuPerf->setChecked(*p.gpuPerf);
        if (onDone)
            onDone();
    });
}

void ServicePanel::applyProfile(const ProfileConfig& profile)
{
    for (const auto& [name, on] : profile.services.items())
        if (ServiceRow* row = m_serviceRows.value(name)) {
            row->toggle->setChecked(on);
            row->setStatus(on);  // preview the target state so the view is coherent
        }
    for (const auto& [id, on] : profile.processes.items())
        if (ServiceRow* row = m_processRows.value(id)) {
            row->toggle->setChecked(on);
            row->setStatus(on);
        }
    const TweakConfig& t = profile.tweaks;
    m_swapSlider->setValue(t.swappiness);
    m_unredirect->setChecked(t.compositorUnredirect);
    m_gpuPerf->setChecked(t.gpuPerformance);
    if (int i = m_govCombo->findData(t.cpuGovernor); i >= 0)
        m_govCombo->setCurrentIndex(i);
    if (m_plSlider && t.gpuPowerLimit)
        m_plSlider->setValue(*t.gpuPowerLimit);
    if (int i = m_thpCombo->findData(t.thpMode); i >= 0)
        m_thpCombo->setCurrentIndex(i);
}

DesiredState ServicePanel::collectDesiredState() const
{
    DesiredState d;
    for (const QString& name : m_serviceOrder)
        d.services.set(name, m_serviceRows.value(name)->toggle->isChecked());
    for (const QString& id : m_processOrder)
        d.processes.set(id, m_processRows.value(id)->toggle->isChecked());
    d.swappiness = m_swapSlider->value();
    d.unredirect = m_unredirect->isChecked();
    d.gpuPerf = m_gpuPerf->isChecked();
    d.cpuGov = m_govCombo->currentData().toString();
    if (m_plSlider)
        d.gpuPowerLimit = m_plSlider->value();
    d.thp = m_thpCombo->currentData().toString();
    return d;
}

bool ServicePanel::switchState(const QString& service, bool* found) const
{
    ServiceRow* row = m_serviceRows.value(service);
    *found = row != nullptr;
    return row && row->toggle->isChecked();
}

bool ServicePanel::processSwitchState(const QString& id, bool* found) const
{
    ServiceRow* row = m_processRows.value(id);
    *found = row != nullptr;
    return row && row->toggle->isChecked();
}

void ServicePanel::onSearch(const QString& query)
{
    for (ServiceRow* row : std::as_const(m_serviceRows))
        row->setVisible(row->matches(query));
    for (ServiceRow* row : std::as_const(m_processRows))
        row->setVisible(row->matches(query));
}

}  // namespace citadel::gui
