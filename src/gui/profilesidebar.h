// Left sidebar — profile cards with selection, delete menu and save button.
#pragma once

#include "core/config.h"

#include <QFrame>
#include <QHash>
#include <QWidget>

class QVBoxLayout;

namespace citadel::gui {

class ProfileCard : public QFrame {
    Q_OBJECT
public:
    ProfileCard(const ProfileConfig& profile, bool deletable, QWidget* parent = nullptr);
    void setActive(bool active);
    const QString name;

signals:
    void selected(const QString& name);
    void deleteRequested(const QString& name);

protected:
    void mousePressEvent(QMouseEvent* e) override;
    void contextMenuEvent(QContextMenuEvent* e) override;

private:
    void restyle();
    QString m_color;
    bool m_deletable;
    bool m_active = false;
};

class ProfileSidebar : public QWidget {
    Q_OBJECT
public:
    explicit ProfileSidebar(const ProfileMap& profiles, QWidget* parent = nullptr);
    void addProfileCard(const ProfileConfig& profile);  // replaces a card of the same name
    void removeProfileCard(const QString& name);
    void setActiveProfile(const QString& name);

signals:
    void profileSelected(const QString& name);
    void profileDeleteRequested(const QString& name);
    void saveRequested();

private:
    QVBoxLayout* m_cards;
    QHash<QString, ProfileCard*> m_cardByName;
};

}  // namespace citadel::gui
