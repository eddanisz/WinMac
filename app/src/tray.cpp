#include "tray.h"
#include "network.h"
#include "window.h"
#include <QApplication>
#include <QFileIconProvider>
#include <QFileInfo>
#include <QPainter>
#include <QPainterPath>

#ifdef Q_OS_MACOS
// The menu bar wants a black drawing that macOS tints to match it: the bridge from the app icon, without its background
static QIcon menuBarIcon()
{
    QIcon icon;
    for (const int px : {18, 36}) {
        QPixmap p(px, px);
        p.fill(Qt::transparent);
        QPainter g(&p);
        g.setRenderHint(QPainter::Antialiasing);
        g.scale(px / 256.0, px / 256.0);
        g.setPen(QPen(Qt::black, 14));
        g.drawLine(104, 100, 104, 164);
        g.drawLine(136, 92, 136, 158);
        g.drawLine(168, 104, 168, 150);
        g.setPen(Qt::NoPen);
        g.setBrush(Qt::black);
        g.drawPolygon(QPolygonF({{0, 182}, {256, 128}, {256, 164}, {0, 218}}));
        QPainterPath arch(QPointF(40, 200));
        arch.cubicTo(76, 36, 188, 36, 224, 176);
        g.setBrush(Qt::NoBrush);
        g.setPen(QPen(Qt::black, 30, Qt::SolidLine, Qt::RoundCap));
        g.drawPath(arch);
        g.end();
        p.setDevicePixelRatio(px / 18.0);
        icon.addPixmap(p);
    }
    icon.setIsMask(true);
    return icon;
}
#endif

bool Tray::wanted()
{
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    return QSystemTrayIcon::isSystemTrayAvailable();
#else
    return false;
#endif
}

Tray::Tray(Network *net, QObject *parent) : QObject(parent), m_net(net)
{
    s_instance = this;
#ifdef Q_OS_MACOS
    m_icon.setIcon(menuBarIcon());
#else
    m_icon.setIcon(QFileIconProvider().icon(QFileInfo(QCoreApplication::applicationFilePath())));
#endif
    connect(m_menu.addAction(tr("Open Pontella")), &QAction::triggered, this, &Tray::showWindow);
    m_disconnect = m_menu.addAction(tr("Disconnect"));
    connect(m_disconnect, &QAction::triggered, this, [this] { m_net->closeLink(); });
    m_menu.addSeparator();
    connect(m_menu.addAction(tr("Quit Pontella")), &QAction::triggered, qApp, &QCoreApplication::quit, Qt::QueuedConnection);
    connect(&m_menu, &QMenu::aboutToShow, this, &Tray::refresh);
    m_icon.setContextMenu(&m_menu);
    // On Windows a click opens the window and the right button the menu. On macOS any click opens the menu
    connect(&m_icon, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
#ifndef Q_OS_MACOS
        if (r == QSystemTrayIcon::Trigger || r == QSystemTrayIcon::DoubleClick) showWindow();
#else
        Q_UNUSED(r)
#endif
    });
    connect(m_net, &Network::opened, this, &Tray::refresh);
    connect(m_net, &Network::closed, this, &Tray::refresh);
    refresh();
    m_icon.show();
}

Tray::~Tray()
{
    m_icon.hide();
    if (s_instance == this) s_instance = nullptr;
}

void Tray::setWindow(Window *w) { m_window = w; }

void Tray::showWindow()
{
    if (m_window) m_window->bringForward();
}

void Tray::notify(const QString &title, const QString &text)
{
    m_icon.showMessage(title, text, QSystemTrayIcon::Information, 10000);
}

void Tray::refresh()
{
    const auto *l = m_net->link();
    m_disconnect->setVisible(l);
    m_icon.setToolTip(l && !l->peer().name.isEmpty() ? tr("Pontella: connected to %1").arg(l->peer().name) : QStringLiteral("Pontella"));
}
