// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <KConfigGroup>
#include <KConfigWatcher>
#include <KSharedConfig>
#include <KStandardShortcut>
#include <KStandardShortcutWatcher>
#include <QFile>
#include <QKeySequence>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTimer>

namespace mojito_hwc
{
// Private, session-scoped snapshot for AppKit. Selectors are stable across
// translations. The host retains all ownership of the global shortcuts.
inline int cocoaCharacter(Qt::Key key)
{
    if (key >= Qt::Key_F1 && key <= Qt::Key_F35) return 0xf704 + key - Qt::Key_F1;
    if (key >= Qt::Key_A && key <= Qt::Key_Z) return 'a' + key - Qt::Key_A;
    switch (key) {
    case Qt::Key_Tab:
    case Qt::Key_Backtab: return 9;
    case Qt::Key_Backspace: return 8;
    case Qt::Key_Return: return 13;
    case Qt::Key_Escape: return 27;
    case Qt::Key_Up: return 0xf700;
    case Qt::Key_Down: return 0xf701;
    case Qt::Key_Left: return 0xf702;
    case Qt::Key_Right: return 0xf703;
    case Qt::Key_Delete: return 0xf728;
    case Qt::Key_Home: return 0xf729;
    case Qt::Key_End: return 0xf72b;
    case Qt::Key_PageUp: return 0xf72c;
    case Qt::Key_PageDown: return 0xf72d;
    default: return key >= 32 && key < 0xd800 ? int(key) : 0;
    }
}

inline void publishShortcuts()
{
    using namespace KStandardShortcut;
    const auto dir = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
    if (dir.isEmpty()) return;
    QSaveFile output(dir + QStringLiteral("/mojito-shortcuts"));
    if (!output.open(QIODevice::WriteOnly)) return;
    output.setPermissions(QFile::ReadOwner | QFile::WriteOwner);
    auto append = [&](const char *action, const QKeySequence &seq) {
        int code = 0;
        int mask = 0;
        if (seq.count() == 1) {
            const auto chord = seq[0];
            const auto mods = chord.keyboardModifiers();
            code = cocoaCharacter(chord.key());
            mask = ((mods & Qt::SHIFT || chord.key() == Qt::Key_Backtab) ? 1 : 0)
                | ((mods & Qt::CTRL) ? 2 : 0) | ((mods & Qt::ALT) ? 4 : 0) | ((mods & Qt::META) ? 8 : 0);
        }
        output.write(QByteArray(action) + ' ' + QByteArray::number(mask) + ' ' + QByteArray::number(code) + '\n');
    };
    static const struct { const char *selector; StandardShortcut id; } actions[] = {
        {"copy:", Copy}, {"cut:", Cut}, {"paste:", Paste}, {"selectAll:", SelectAll},
        {"undo:", Undo}, {"redo:", Redo}, {"newDocument:", New}, {"openDocument:", Open},
        {"saveDocument:", Save}, {"saveDocumentAs:", SaveAs}, {"performClose:", Close},
        {"print:", Print}, {"printDocument:", Print}, {"terminate:", Quit},
        {"find:", Find}, {"findNext:", FindNext}, {"findPrevious:", FindPrev},
        {"toggleFullScreen:", FullScreen}, {"selectNextTab:", TabNext}, {"selectPreviousTab:", TabPrev}
    };
    for (const auto &action : actions) append(action.selector, shortcut(action.id).value(0));
    const auto globals = KSharedConfig::openConfig(QStringLiteral("kglobalshortcutsrc"), KConfig::SimpleConfig);
    globals->reparseConfiguration();
    for (const auto &group : globals->groupList()) {
        if (group.startsWith(QStringLiteral("darling"), Qt::CaseInsensitive)) continue;
        const auto entries = globals->group(group).entryMap();
        for (const auto &value : entries) {
            if (!value.contains(QLatin1Char(','))) continue;
            for (const auto &key : value.section(',', 0, 0).split('\t')) {
                const auto seq = QKeySequence::fromString(key);
                if (seq.count() == 1 && cocoaCharacter(seq[0].key())) append("-", seq);
            }
        }
    }
    if (!output.commit()) qWarning("Could not publish desktop shortcut bindings");
}

inline void watchShortcuts(QObject *app)
{
    auto *timer = new QTimer(app);
    timer->setSingleShot(true);
    timer->setInterval(150);
    QObject::connect(timer, &QTimer::timeout, app, &publishShortcuts);
    QObject::connect(KStandardShortcut::shortcutWatcher(), &KStandardShortcut::StandardShortcutWatcher::shortcutChanged,
                     timer, [timer] { timer->start(); });
    const auto watcher = KConfigWatcher::create(KSharedConfig::openConfig(QStringLiteral("kglobalshortcutsrc"), KConfig::SimpleConfig));
    QObject::connect(watcher.data(), &KConfigWatcher::configChanged, timer, [timer] { timer->start(); });
    QObject::connect(app, &QObject::destroyed, [watcher] {});
    timer->start();
}
} // namespace mojito_hwc
