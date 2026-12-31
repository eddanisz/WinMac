#include "notify.h"
#ifdef Q_OS_LINUX
#include <QDBusConnection>
#include <QDBusMessage>
#include <QVariantMap>
void notifySystem(const QString &title, const QString &text)
{
    auto m = QDBusMessage::createMethodCall("org.freedesktop.Notifications", "/org/freedesktop/Notifications", "org.freedesktop.Notifications", "Notify");
    const QString appId = "io.github.paell0.Pontella";
    m.setArguments({"Pontella", 0u, appId, title, text.toHtmlEscaped(), QStringList(), QVariantMap{{"desktop-entry", appId}, {"suppress-sound", true}}, -1});
    QDBusConnection::sessionBus().call(m, QDBus::NoBlock);
}
#else
#include <QApplication>
#include <QFileIconProvider>
#include <QFileInfo>
#include <QSystemTrayIcon>
#include <QTimer>
#include "tray.h"
void notifySystem(const QString &title, const QString &text)
{
    if (auto *t = Tray::instance()) { t->notify(title, text); return; }
    // On Windows it comes from a tray icon: only shown while the notification lasts
    static QSystemTrayIcon *icon = nullptr;
    static QTimer *timer = nullptr;
    if (!icon) {
        icon = new QSystemTrayIcon(QFileIconProvider().icon(QFileInfo(QCoreApplication::applicationFilePath())), qApp);
        icon->setToolTip("Pontella");
        timer = new QTimer(icon);
        timer->setSingleShot(true);
        timer->setInterval(12000);
        QObject::connect(timer, &QTimer::timeout, icon, &QSystemTrayIcon::hide);
    }
    icon->show();
    icon->showMessage(title, text, icon->icon(), 10000);
    timer->start();
}
#endif
