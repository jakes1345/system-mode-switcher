#include "profilesidebar.h"

#include "widgets.h"

#include <QContextMenuEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>

namespace citadel::gui {

namespace {

// A colour from the user's config goes into a style sheet: only accept #rgb/#rrggbb
QString safeColor(const QString& c)
{
    QColor parsed(c);
    return parsed.isValid() ? parsed.name() : QStringLiteral("#4fc3f7");
}

}  // namespace

ProfileCard::ProfileCard(const ProfileConfig& profile, bool deletable, QWidget* parent)
    : QFrame(parent), name(profile.name), m_color(safeColor(profile.color)), m_deletable(deletable)
{
    setObjectName(QStringLiteral("profileCard"));
    setCursor(Qt::PointingHandCursor);
    auto* v = new QVBoxLayout(this);
    v->setContentsMargins(14, 12, 14, 12);
    v->setSpacing(2);

    auto* nameRow = new QHBoxLayout;
    nameRow->setSpacing(6);
    nameRow->addWidget(makeLabel(profile.icon, "profile-card-icon"));
    nameRow->addWidget(makeLabel(profile.name, "profile-card-name"), 1);
    v->addLayout(nameRow);

    if (!profile.description.isEmpty()) {
        auto* desc = makeLabel(profile.description, "profile-card-desc");
        desc->setWordWrap(true);
        v->addWidget(desc);
    }

    QStringList stats{QStringLiteral("%1/%2 services").arg(profile.services.countTrue()).arg(profile.services.size())};
    if (int procs = profile.processes.countTrue(); procs > 0)
        stats << QStringLiteral("%1 processes").arg(procs);
    v->addWidget(makeLabel(stats.join(QStringLiteral(" · ")), "profile-card-stats", 0.5));
    restyle();
}

void ProfileCard::restyle()
{
    // Per-card colour: thin stripe normally, thick stripe + tint when active
    QColor tint(m_color);
    tint.setAlphaF(0.15);
    const QString bg = m_active ? QStringLiteral("rgba(%1,%2,%3,%4)")
                                      .arg(tint.red())
                                      .arg(tint.green())
                                      .arg(tint.blue())
                                      .arg(tint.alphaF(), 0, 'f', 2)
                                : QStringLiteral("#111827");
    setStyleSheet(QStringLiteral("#profileCard { background: %1; border: 1px solid %2; border-left: %3px solid %4;"
                                 " border-radius: 12px; }"
                                 "#profileCard:hover { border-color: #00d4ff; border-left-color: %4; }")
                      .arg(bg, m_active ? QStringLiteral("#00d4ff") : QStringLiteral("rgba(255,255,255,0.08)"),
                           m_active ? QStringLiteral("4") : QStringLiteral("3"), m_color));
}

void ProfileCard::setActive(bool active)
{
    if (active == m_active)
        return;
    m_active = active;
    restyle();
}

void ProfileCard::mousePressEvent(QMouseEvent* e)
{
    if (e->button() == Qt::LeftButton)
        emit selected(name);
    QFrame::mousePressEvent(e);
}

void ProfileCard::contextMenuEvent(QContextMenuEvent* e)
{
    if (!m_deletable)
        return;
    QMenu menu(this);
    QAction* del = menu.addAction(QStringLiteral("Delete '%1'").arg(name));
    if (menu.exec(e->globalPos()) == del)
        emit deleteRequested(name);
}

ProfileSidebar::ProfileSidebar(const ProfileMap& profiles, QWidget* parent) : QWidget(parent)
{
    setRole(this, "sidebar");
    setAttribute(Qt::WA_StyledBackground);
    setFixedWidth(240);
    auto* v = new QVBoxLayout(this);
    v->setContentsMargins(0, 0, 0, 0);
    v->setSpacing(0);

    auto* header = makeLabel(QStringLiteral("PROFILES"), "sidebar-title", 3);
    header->setContentsMargins(16, 16, 16, 8);
    v->addWidget(header);

    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* holder = new QWidget;
    setRole(holder, "sidebar");
    m_cards = new QVBoxLayout(holder);
    m_cards->setContentsMargins(12, 4, 12, 4);
    m_cards->setSpacing(10);
    m_cards->addStretch(1);
    scroll->setWidget(holder);
    v->addWidget(scroll, 1);

    for (const auto& p : profiles.all())
        addProfileCard(p);

    auto* save = new QPushButton(QStringLiteral("+ Save Current as Profile"), this);
    save->setObjectName(QStringLiteral("saveProfileButton"));
    save->setCursor(Qt::PointingHandCursor);
    auto* saveBox = new QHBoxLayout;
    saveBox->setContentsMargins(10, 8, 10, 12);
    saveBox->addWidget(save);
    v->addLayout(saveBox);
    connect(save, &QPushButton::clicked, this, &ProfileSidebar::saveRequested);
}

void ProfileSidebar::addProfileCard(const ProfileConfig& profile)
{
    auto* card = new ProfileCard(profile, !profile.builtin);
    connect(card, &ProfileCard::selected, this, &ProfileSidebar::profileSelected);
    connect(card, &ProfileCard::deleteRequested, this, &ProfileSidebar::profileDeleteRequested);
    if (ProfileCard* old = m_cardByName.value(profile.name)) {
        m_cards->replaceWidget(old, card);
        old->deleteLater();
    } else {
        m_cards->insertWidget(m_cards->count() - 1, card);  // before the stretch
    }
    m_cardByName.insert(profile.name, card);
}

void ProfileSidebar::removeProfileCard(const QString& name)
{
    if (ProfileCard* card = m_cardByName.take(name)) {
        m_cards->removeWidget(card);
        card->deleteLater();
    }
}

void ProfileSidebar::setActiveProfile(const QString& name)
{
    for (auto it = m_cardByName.cbegin(); it != m_cardByName.cend(); ++it)
        it.value()->setActive(it.key() == name);
}

}  // namespace citadel::gui
