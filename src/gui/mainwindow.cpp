#include "mainwindow.h"

#include "core/livestate.h"
#include "core/modestatus.h"
#include "core/probes.h"
#include "notify.h"
#include "profilesidebar.h"
#include "servicepanel.h"
#include "tuningpanel.h"
#include "widgets.h"

#include <QCloseEvent>
#include <QColorDialog>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QStackedWidget>
#include <QThread>
#include <QToolButton>
#include <QVBoxLayout>

namespace citadel::gui {

namespace {

constexpr int kConvergenceMs = 10000;  // after an apply, how long the switches stay as set
constexpr int kSettleMs = 3000;

QString bar(int pct)
{
    const int filled = qBound(0, pct / 10, 10);
    return QString(filled, QChar(0x25B0)) + QString(10 - filled, QChar(0x25B1));
}

// Name + colour for a new profile; empty name = cancelled
QPair<QString, QString> askNewProfile(QWidget* parent)
{
    QDialog dlg(parent);
    dlg.setWindowTitle(QStringLiteral("Save Custom Profile"));
    auto* form = new QFormLayout(&dlg);
    form->setContentsMargins(16, 16, 16, 16);
    form->setSpacing(10);
    auto* name = new QLineEdit(&dlg);
    name->setPlaceholderText(QStringLiteral("My Custom Profile"));
    form->addRow(makeLabel(QStringLiteral("Profile name:"), "dialog-label"), name);

    QColor chosen(QStringLiteral("#4fc3f7"));
    auto* colorBtn = new QPushButton(&dlg);
    auto paint = [colorBtn, &chosen] {
        colorBtn->setText(chosen.name());
        colorBtn->setStyleSheet(QStringLiteral("QPushButton { border-left: 18px solid %1; }").arg(chosen.name()));
    };
    paint();
    QObject::connect(colorBtn, &QPushButton::clicked, &dlg, [&] {
        QColor c = QColorDialog::getColor(chosen, &dlg, QStringLiteral("Accent color"));
        if (c.isValid()) {
            chosen = c;
            paint();
        }
    });
    form->addRow(makeLabel(QStringLiteral("Accent color:"), "dialog-label"), colorBtn);

    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Save, &dlg);
    form->addRow(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    QObject::connect(name, &QLineEdit::returnPressed, &dlg, &QDialog::accept);

    if (dlg.exec() != QDialog::Accepted)
        return {};
    return {name->text().trimmed(), chosen.name()};
}

}  // namespace

MainWindow::MainWindow(const Config& config, QWidget* parent) : QMainWindow(parent), m_config(config)
{
    setWindowTitle(QStringLiteral("Obsidian Citadel"));
    setWindowIcon(QIcon(QStringLiteral(":/icon.png")));
    resize(1280, 800);

    auto* central = new QWidget(this);
    setRole(central, "main-container");
    central->setAttribute(Qt::WA_StyledBackground);
    auto* v = new QVBoxLayout(central);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(0);
    v->addWidget(buildHeader());
    m_alert = makeLabel(QString(), "mode-alert");
    m_alert->setTextFormat(Qt::PlainText);
    m_alert->setWordWrap(true);
    m_alert->hide();
    v->addWidget(m_alert);

    // ┌──────────┬──────────────┬─────────────┐
    // │ sidebar  │   panel      │  telemetry  │
    // │          ├──────────────┤             │
    // │          │  bottom bar  │             │
    // └──────────┴──────────────┴─────────────┘
    auto* grid = new QGridLayout;
    grid->setContentsMargins(0, 0, 0, 0);
    grid->setSpacing(0);
    m_sidebar = new ProfileSidebar(m_config.profiles, central);
    m_panel = new ServicePanel(m_config, central);
    grid->addWidget(m_sidebar, 0, 0, 2, 1);
    grid->addWidget(buildCenter(), 0, 1);
    grid->addWidget(buildBottomBar(), 1, 1);
    grid->addWidget(buildTelemetry(), 0, 2, 2, 1);
    grid->setColumnStretch(1, 1);
    v->addLayout(grid, 1);
    setCentralWidget(central);

    connect(m_sidebar, &ProfileSidebar::profileSelected, this, &MainWindow::selectProfile);
    connect(m_sidebar, &ProfileSidebar::profileDeleteRequested, this, &MainWindow::deleteProfile);
    connect(m_sidebar, &ProfileSidebar::saveRequested, this, &MainWindow::saveProfile);
    connect(&m_telemetry, &TelemetryStream::pulse, this, &MainWindow::onPulse);
    connect(&m_telemetry, &TelemetryStream::connectedChanged, this, &MainWindow::onHubConnected);

    m_autoRefresh.setInterval(30000);  // status dots and the mode banner
    connect(&m_autoRefresh, &QTimer::timeout, m_panel, &ServicePanel::refreshStatus);
    connect(&m_autoRefresh, &QTimer::timeout, this, &MainWindow::syncAppliedProfile);
    m_settle.setSingleShot(true);
    m_settle.setInterval(kSettleMs);
    connect(&m_settle, &QTimer::timeout, this, &MainWindow::syncAppliedProfile);

    setupShortcuts();
    m_panel->refreshSwitches([this] { detectActiveProfile(); });
    syncAppliedProfile();
}

void MainWindow::syncAppliedProfile()
{
    const int seq = ++m_syncSeq;
    hubRequest(this, QStringLiteral("get_state"), {{QStringLiteral("include_services"), false}}, 15000,
               [this, seq](bool ok, const QJsonObject& result, const QString&) {
                   if (!ok || seq != m_syncSeq)
                       return;
                   const proto::SystemState s = proto::SystemState::fromJson(result);
                   showHubState(s);
                   emit hubStateFetched(s);
               });
}

// The banner is the hub's word, not a guess from which services happen to run
void MainWindow::showHubState(const proto::SystemState& s)
{
    using Level = ModeStatus::Level;
    const ProfileConfig* prof = m_config.profiles.find(s.profileName());
    const ModeStatus m = describeMode(s, prof && prof->tweaks.stealthMode);
    m_tuning->setProfile(prof);

    QString style;
    if (m.level == Level::Ok) {
        QColor c(prof ? prof->color : QString());
        style = QStringLiteral("QLabel { border-color: %1; color: #f1f5f9; }").arg((c.isValid() ? c : color::cyan).name());
    } else if (m.level == Level::Failed || m.exposed) {
        style = QStringLiteral("QLabel { background-color: %1; border-color: %1; color: #ffffff; }").arg(color::rose.name());
    } else if (m.level != Level::None) {
        style = QStringLiteral("QLabel { border-color: %1; color: %1; }").arg(color::amber.name());
    }
    m_modeBanner->setText(prof ? prof->icon + QStringLiteral("  ") + m.headline : m.headline);
    m_modeBanner->setStyleSheet(style);
    m_alert->setText(QStringLiteral("⚠  ") + m.detail);
    const bool alert = m.level == Level::Failed || m.exposed;
    m_alert->setVisible(alert);
    m_ramCpuLabel->setVisible(!alert);  // makes room for the longer banner; the side panel shows the same

    if ((m.level == Level::Busy || s.apply.retrying) && isVisible())
        m_settle.start();
    else
        m_settle.stop();
}

// ── Building ────────────────────────────────────────────────────────────────

QWidget* MainWindow::buildHeader()
{
    auto* header = new QWidget;
    header->setObjectName(QStringLiteral("header"));
    header->setAttribute(Qt::WA_StyledBackground);
    auto* h = new QHBoxLayout(header);
    h->setContentsMargins(18, 8, 18, 8);
    h->setSpacing(20);

    auto* titles = new QVBoxLayout;
    titles->setSpacing(0);
    titles->addWidget(makeLabel(QStringLiteral("OBSIDIAN CITADEL"), "citadel-title", 3));
    titles->addWidget(makeLabel(QStringLiteral("SYSTEM ANALYTICS & MODE CONTROL"), "citadel-subtitle", 2));
    h->addLayout(titles);
    h->addStretch(1);

    m_hubStatus = makeLabel(QStringLiteral("🔴 HUB OFFLINE"), "citadel-stat", 0.5);
    m_modeBanner = makeLabel(QStringLiteral("NO MODE ACTIVE"), "mode-banner", 2);
    m_gpuLabel = makeLabel(QString(), "citadel-stat", 0.5);
    m_ramCpuLabel = makeLabel(QString(), "citadel-stat", 0.5);
    for (QLabel* l : {m_hubStatus, m_modeBanner, m_gpuLabel, m_ramCpuLabel})
        h->addWidget(l);

    auto* refresh = new QToolButton;
    refresh->setIcon(QIcon::fromTheme(QStringLiteral("view-refresh-symbolic"), QIcon::fromTheme(QStringLiteral("view-refresh"))));
    if (refresh->icon().isNull())
        refresh->setText(QStringLiteral("⟳"));
    refresh->setToolTip(QStringLiteral("Refresh"));
    refresh->setObjectName(QStringLiteral("headerButton"));
    connect(refresh, &QToolButton::clicked, this, &MainWindow::fullRefresh);
    h->addWidget(refresh);
    return header;
}

QWidget* MainWindow::buildCenter()
{
    auto* box = new QWidget;
    auto* v = new QVBoxLayout(box);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(0);

    auto* tabs = new QWidget;
    tabs->setObjectName(QStringLiteral("centerTabs"));
    tabs->setAttribute(Qt::WA_StyledBackground);
    auto* h = new QHBoxLayout(tabs);
    h->setContentsMargins(16, 10, 16, 0);
    h->setSpacing(4);
    m_centerStack = new QStackedWidget;
    m_tuning = new TuningPanel;
    auto* scroll = new QScrollArea;
    scroll->setWidget(m_tuning);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    m_centerStack->addWidget(scroll);
    m_centerStack->addWidget(m_panel);

    QList<QPushButton*> buttons;
    for (const QString& label : {QStringLiteral("TUNING  ·  LIVE KERNEL"), QStringLiteral("SERVICES")}) {
        auto* b = new QPushButton(label);
        b->setObjectName(QStringLiteral("centerTab"));
        b->setCheckable(true);
        b->setCursor(Qt::PointingHandCursor);
        h->addWidget(b);
        buttons << b;
    }
    h->addStretch(1);
    for (int i = 0; i < buttons.size(); ++i)
        connect(buttons[i], &QPushButton::clicked, this, [this, buttons, i] {
            m_centerStack->setCurrentIndex(i);
            for (int j = 0; j < buttons.size(); ++j)
                buttons[j]->setChecked(j == i);
        });
    buttons[0]->setChecked(true);

    v->addWidget(tabs);
    v->addWidget(m_centerStack, 1);
    return box;
}

QWidget* MainWindow::buildTelemetry()
{
    auto* box = new QWidget;
    setRole(box, "panel-bg");
    box->setAttribute(Qt::WA_StyledBackground);
    box->setFixedWidth(330);
    auto* v = new QVBoxLayout(box);
    v->setContentsMargins(20, 20, 20, 20);
    v->setSpacing(6);

    v->addWidget(makeLabel(QStringLiteral("SYSTEM"), "section-label", 2));
    m_pulseCpu = makeLabel(QStringLiteral("CPU   0%"), "mono-meter", 1);
    m_pulseMem = makeLabel(QStringLiteral("RAM   0%"), "mono-meter", 1);
    m_pulseNet = makeLabel(QStringLiteral("NET   0.0 KB/s"), "mono-meter", 1);
    m_heavyLoad = makeLabel(QString(), "heavy-load", 0.5);
    for (QLabel* l : {m_pulseCpu, m_pulseMem, m_pulseNet, m_heavyLoad})
        v->addWidget(l);

    v->addSpacing(20);
    v->addWidget(makeLabel(QStringLiteral("CORES  ·  MHz  ·  LOAD"), "section-label", 2));
    m_cores = new CoreMeter(box);
    v->addWidget(m_cores);

    v->addSpacing(20);
    v->addWidget(makeLabel(QStringLiteral("DISK I/O PRESSURE"), "section-label", 2));
    m_diskBar = new QProgressBar;
    m_diskBar->setRange(0, 100);
    m_diskBar->setTextVisible(false);
    m_diskBar->setObjectName(QStringLiteral("diskBar"));
    v->addWidget(m_diskBar);
    v->addStretch(1);
    return box;
}

QWidget* MainWindow::buildBottomBar()
{
    auto* bottom = new QWidget;
    bottom->setObjectName(QStringLiteral("bottomBar"));
    bottom->setAttribute(Qt::WA_StyledBackground);
    auto* v = new QVBoxLayout(bottom);
    v->setContentsMargins(10, 10, 10, 10);
    v->setSpacing(6);

    m_progress = new QProgressBar;
    m_progress->setRange(0, 100);
    m_progress->setTextVisible(false);
    m_progress->setObjectName(QStringLiteral("applyProgress"));
    m_progress->hide();
    v->addWidget(m_progress);

    m_logView = new QPlainTextEdit;
    m_logView->setReadOnly(true);
    m_logView->setObjectName(QStringLiteral("logView"));
    m_logView->setFixedHeight(110);
    m_logView->setMaximumBlockCount(2000);
    m_logView->hide();

    auto* row = new QHBoxLayout;
    row->setSpacing(10);
    m_logToggle = new QToolButton;
    m_logToggle->setObjectName(QStringLiteral("logToggle"));
    m_logToggle->setCheckable(true);
    m_logToggle->setText(QStringLiteral("▸ LOG CONSOLE"));
    connect(m_logToggle, &QToolButton::toggled, this, [this](bool on) {
        m_logView->setVisible(on);
        m_logToggle->setText(on ? QStringLiteral("▾ LOG CONSOLE") : QStringLiteral("▸ LOG CONSOLE"));
    });
    row->addWidget(m_logToggle);
    row->addStretch(1);
    row->addWidget(makeLabel(QStringLiteral("Switch Profiles: Ctrl+1..9"), "citadel-subtitle", 2));
    m_applyBtn = new QPushButton(QStringLiteral("Apply Changes  (Ctrl+Enter)"));
    m_applyBtn->setObjectName(QStringLiteral("applyButton"));
    m_applyBtn->setCursor(Qt::PointingHandCursor);
    QFont f = m_applyBtn->font();
    f.setLetterSpacing(QFont::AbsoluteSpacing, 2);
    m_applyBtn->setFont(f);
    connect(m_applyBtn, &QPushButton::clicked, this, &MainWindow::onApply);
    row->addWidget(m_applyBtn);
    v->addLayout(row);
    v->addWidget(m_logView);
    return bottom;
}

void MainWindow::setupShortcuts()
{
    // Resolved at press time, so profiles saved later get a shortcut too
    for (int i = 0; i < 9; ++i) {
        auto* sc = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key(Qt::Key_1 + i)), this);
        connect(sc, &QShortcut::activated, this, [this, i] {
            const QStringList names = m_config.profiles.names();
            if (i < names.size())
                selectProfile(names[i]);
        });
    }
    for (Qt::Key k : {Qt::Key_Return, Qt::Key_Enter})
        connect(new QShortcut(QKeySequence(Qt::CTRL | k), this), &QShortcut::activated, this, &MainWindow::onApply);
}

// ── Visibility: no telemetry or polling while nobody looks ─────────────────

void MainWindow::updateActivity()
{
    const bool visible = isVisible() && !isMinimized();
    if (visible) {
        m_telemetry.start(1000);
        if (!m_autoRefresh.isActive())
            m_autoRefresh.start();
    } else {
        m_telemetry.stop();
        m_autoRefresh.stop();
    }
}

void MainWindow::showEvent(QShowEvent* e)
{
    QMainWindow::showEvent(e);
    updateActivity();
}

void MainWindow::hideEvent(QHideEvent* e)
{
    QMainWindow::hideEvent(e);
    updateActivity();
}

void MainWindow::changeEvent(QEvent* e)
{
    QMainWindow::changeEvent(e);
    if (e->type() == QEvent::WindowStateChange)
        updateActivity();
}

void MainWindow::closeEvent(QCloseEvent* e)
{
    if (m_hideOnClose) {
        hide();
        e->ignore();
        return;
    }
    QMainWindow::closeEvent(e);
}

// ── Profiles ────────────────────────────────────────────────────────────────

void MainWindow::selectProfile(const QString& name)
{
    const ProfileConfig* prof = m_config.profiles.find(name);
    if (!prof)
        return;
    // Keep refreshSwitches from clobbering the desired state
    m_panel->applyGuard = true;
    m_panel->applyProfile(*prof);
    m_activeProfile = name;
    m_sidebar->setActiveProfile(name);
    log(QStringLiteral("Profile '%1' selected — click Apply to activate.").arg(name));
}

void MainWindow::deleteProfile(const QString& name)
{
    const ProfileConfig* prof = m_config.profiles.find(name);
    if (!prof || prof->builtin)
        return;
    if (QMessageBox::warning(this, QStringLiteral("Delete profile"),
                             QStringLiteral("Delete profile '%1'?\n\nThis cannot be undone.").arg(name),
                             QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Cancel)
        != QMessageBox::Ok)
        return;
    m_config.profiles.remove(name);
    m_sidebar->removeProfileCard(name);
    QString err;
    if (!saveConfig(m_config, &err))
        log(QStringLiteral("Could not save %1: %2").arg(m_config.configPath, err));
    if (m_activeProfile == name) {
        m_activeProfile.clear();
        m_sidebar->setActiveProfile(QString());
    }
    log(QStringLiteral("Profile '%1' deleted.").arg(name));
}

void MainWindow::saveProfile()
{
    const auto [name, colorName] = askNewProfile(this);
    if (name.isEmpty())
        return;
    if (m_config.profiles.find(name)
        && QMessageBox::question(this, QStringLiteral("Replace profile"),
                                 QStringLiteral("A profile named '%1' exists. Replace it?").arg(name))
               != QMessageBox::Yes)
        return;
    const DesiredState d = m_panel->collectDesiredState();
    ProfileConfig p;
    p.name = name;
    p.description = QStringLiteral("Custom profile: %1").arg(name);
    p.color = colorName;
    p.services = d.services;
    p.processes = d.processes;
    p.tweaks.swappiness = d.swappiness;
    p.tweaks.compositorUnredirect = d.unredirect;
    p.tweaks.gpuPerformance = d.gpuPerf;
    p.tweaks.cpuGovernor = d.cpuGov.isEmpty() ? QStringLiteral("performance") : d.cpuGov;
    p.tweaks.gpuPowerLimit = d.gpuPowerLimit;
    p.tweaks.thpMode = d.thp.isEmpty() ? QStringLiteral("madvise") : d.thp;
    m_config.profiles.insert(p);
    QString err;
    if (!saveConfig(m_config, &err))
        log(QStringLiteral("Could not save %1: %2").arg(m_config.configPath, err));
    m_sidebar->addProfileCard(p);
    m_activeProfile = name;
    m_sidebar->setActiveProfile(name);
    log(QStringLiteral("Profile '%1' saved.").arg(name));
}

void MainWindow::detectActiveProfile()
{
    for (const auto& prof : m_config.profiles.all()) {
        bool match = true;
        for (const auto& [svc, want] : prof.services.items()) {
            bool found = false;
            if (m_panel->switchState(svc, &found) != want && found) {
                match = false;
                break;
            }
        }
        for (const auto& [id, want] : prof.processes.items()) {
            if (!match)
                break;
            bool found = false;
            if (m_panel->processSwitchState(id, &found) != want && found)
                match = false;
        }
        if (match && (prof.services.isEmpty() && prof.processes.isEmpty()))
            continue;  // touches no services, so it "matches" any state
        if (match) {
            m_activeProfile = prof.name;
            m_sidebar->setActiveProfile(prof.name);
            log(QStringLiteral("Services match profile: %1").arg(prof.name));
            return;
        }
    }
    log(QStringLiteral("No profile matches current state."));
}

// ── Apply ───────────────────────────────────────────────────────────────────

void MainWindow::onApply()
{
    if (m_applying)
        return;
    if (m_activeProfile.isEmpty()) {
        log(QStringLiteral("No profile selected."));
        return;
    }
    QMessageBox box(QMessageBox::Question, QStringLiteral("Apply changes"), QStringLiteral("Apply 1 change(s)?"),
                    QMessageBox::Ok | QMessageBox::Cancel, this);
    box.setInformativeText(QStringLiteral("Deploy %1 profile via Hub?").arg(m_activeProfile));
    if (box.exec() != QMessageBox::Ok)
        return;

    m_applying = true;
    m_applyBtn->setEnabled(false);
    m_applyBtn->setText(QStringLiteral("Applying via Citadel Hub..."));
    m_progress->setValue(50);
    m_progress->show();

    // What gets applied is the switches as they are now
    const DesiredState d = m_panel->collectDesiredState();
    proto::Overrides ov;
    ov.services = d.services;
    ov.processes = d.processes;
    ov.swappiness = d.swappiness;
    ov.compositorUnredirect = d.unredirect;
    ov.gpuPerformance = d.gpuPerf;
    if (!d.cpuGov.isEmpty())
        ov.cpuGovernor = d.cpuGov;
    if (!d.thp.isEmpty())
        ov.thpMode = d.thp;
    if (d.gpuPowerLimit)
        ov.gpuPowerLimit = *d.gpuPowerLimit;

    const QJsonObject params{{QStringLiteral("profile_name"), m_activeProfile},
                             {QStringLiteral("overrides"), ov.toJson()}};
    // The hub replies only after the apply script has finished
    hubRequest(this, QStringLiteral("set_profile"), params, 180000,
               [this, d](bool ok, const QJsonObject& result, const QString& error) {
                   bool success = false;
                   std::optional<proto::ProfileResponse> failed;
                   if (ok) {
                       const proto::ProfileResponse r = proto::ProfileResponse::fromJson(result);
                       log(QStringLiteral("Hub Response: ") + r.message);
                       if (!r.success)
                           failed = r;
                       if (!r.success && !r.output.isEmpty())
                           log(r.output);
                       success = r.success;
                   } else {
                       log(QStringLiteral("Hub Error: ") + error);
                   }
                   if (success) {
                       // Session-level settings the root hub can't reach (the user's gsettings/display)
                       QString err;
                       if (!setCompositorUnredirect(d.unredirect, &err) && !err.isEmpty())
                           log(QStringLiteral("Compositor unredirect not set: ") + err);
                       if (gpuVendor() == GpuVendor::Nvidia)
                           setNvidiaGpuMode(d.gpuPerf, nullptr);
                   }
                   finishApply(success, failed);
               });
    QTimer::singleShot(300, this, &MainWindow::syncAppliedProfile);  // show it as applying meanwhile
}

void MainWindow::finishApply(bool ok, const std::optional<proto::ProfileResponse>& failure)
{
    m_applying = false;
    m_applyBtn->setEnabled(true);
    m_applyBtn->setText(QStringLiteral("Apply Changes  (Ctrl+Enter)"));
    m_progress->setValue(ok ? 100 : 0);
    QTimer::singleShot(2000, m_progress, &QWidget::hide);

    if (ok) {
        m_applyBtn->setProperty("flash", true);
        repolish(m_applyBtn);
        QTimer::singleShot(1500, m_applyBtn, [this] {
            m_applyBtn->setProperty("flash", false);
            repolish(m_applyBtn);
        });
        // Give slow units a moment, then show real status dots while keeping the switches as set
        m_panel->applyGuard = true;
        QTimer::singleShot(3000, m_panel, &ServicePanel::refreshStatus);
        QTimer::singleShot(kConvergenceMs, this, [this] {
            m_panel->applyGuard = false;
            m_panel->refreshSwitches([this] { detectActiveProfile(); });
        });
    } else {
        m_panel->applyGuard = false;
        m_panel->refreshSwitches([this] { detectActiveProfile(); });
    }

    syncAppliedProfile();
    const ProfileConfig* prof = m_config.profiles.find(m_activeProfile);
    QString title = QStringLiteral("Obsidian Citadel"), body, msg;
    if (ok && prof) {
        title = QStringLiteral("%1 %2 MODE").arg(prof->icon, prof->name.toUpper());
        QStringList lines = describeProfile(*prof, m_config);
        lines.removeIf([](const QString& l) { return l.startsWith(QStringLiteral("Leaves alone")); });
        body = QStringLiteral("• ") + lines.join(QStringLiteral("\n• "));
        msg = QStringLiteral("✅ %1 %2 mode activated successfully.").arg(prof->icon, prof->name);
    } else if (ok) {
        body = QStringLiteral("Profile applied successfully.");
        msg = QStringLiteral("Done! Profile applied.");
    } else if (prof && failure) {
        const ModeStatus m = describeFailure(*prof, *failure);
        title = prof->icon + u' ' + m.headline;
        body = m.detail;
        msg = QStringLiteral("⚠️ ") + m.detail;
        if (!m_logToggle->isChecked())
            m_logToggle->setChecked(true);
    } else {
        body = QStringLiteral("Failed to apply profile. Check the log console.");
        msg = QStringLiteral("❌ Failed to apply profile.");
        if (!m_logToggle->isChecked())
            m_logToggle->setChecked(true);
    }
    log(msg);
    notify(title, body);
}

// ── Telemetry ───────────────────────────────────────────────────────────────

void MainWindow::onHubConnected(bool connected)
{
    m_hubStatus->setText(connected ? QStringLiteral("🟢 HUB CONNECTED") : QStringLiteral("🔴 HUB OFFLINE"));
    if (connected)  // it may have restarted, or the window was hidden for a while
        syncAppliedProfile();
}

void MainWindow::onPulse(const proto::TelemetryPulse& p)
{
    const int cpu = qBound(0, static_cast<int>(p.cpuTotal()), 100);
    const int mem = p.ramTotalBytes ? qBound(0, static_cast<int>(100.0 * p.ramUsedBytes / p.ramTotalBytes), 100) : 0;
    const double gib = 1024.0 * 1024 * 1024;
    m_pulseCpu->setText(QStringLiteral("CPU   %1  %2%").arg(bar(cpu)).arg(cpu));
    m_pulseMem->setText(QStringLiteral("RAM   %1  %2%").arg(bar(mem)).arg(mem));
    m_pulseNet->setText(QStringLiteral("NET   %1 KB/s").arg(p.netBytesPerSec / 1024, 0, 'f', 1));
    m_ramCpuLabel->setText(QStringLiteral("CPU: %1%  |  RAM: %2/%3 GB")
                               .arg(cpu)
                               .arg(p.ramUsedBytes / gib, 0, 'f', 1)
                               .arg(p.ramTotalBytes / gib, 0, 'f', 1));
    m_gpuLabel->setText(QStringLiteral("GPU: %1°C  |  %2% Util  |  %3% Fan  |  VRAM: %4/%5 GB  |  %6W")
                            .arg(static_cast<int>(p.gpuTemperature))
                            .arg(static_cast<int>(p.gpuUtilization))
                            .arg(static_cast<int>(p.gpuFanPercent))
                            .arg(p.vramUsedBytes / gib, 0, 'f', 1)
                            .arg(p.vramTotalBytes / gib, 0, 'f', 1)
                            .arg(static_cast<int>(p.gpuPowerWatts)));
    m_heavyLoad->setText(!p.topProcess.isEmpty() && cpu > 15 ? QStringLiteral("TOP   ") + p.topProcess
                                                             : QString());
    m_cores->setLoads(p.coreUsage);
    m_diskBar->setValue(qBound(0, static_cast<int>(p.diskPressure), 100));
}

void MainWindow::fullRefresh()
{
    m_panel->refreshSwitches([this] { detectActiveProfile(); });
    syncAppliedProfile();
    log(QStringLiteral("Status refreshed."));
}

void MainWindow::log(const QString& message)
{
    m_logView->appendPlainText(QStringLiteral("[%1] %2").arg(QTime::currentTime().toString(QStringLiteral("HH:mm:ss")), message));
    m_logView->verticalScrollBar()->setValue(m_logView->verticalScrollBar()->maximum());
}

}  // namespace citadel::gui
