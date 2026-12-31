#pragma once
// Pontella keeps running with its window closed: an icon in the Windows notification area or the macOS menu bar
// opens it again, ends the session or quits. So the other computer can still find and call this one.
#include <QMenu>
#include <QObject>
#include <QPointer>
#include <QSystemTrayIcon>
class Network;
class Window;

class Tray : public QObject
{
    Q_OBJECT
public:
    explicit Tray(Network *net, QObject *parent = nullptr);
    ~Tray() override;
    static bool wanted(); // Windows and macOS, when the system shows such icons
    static Tray *instance() { return s_instance; } // the one there is, if any
    void setWindow(Window *w);
    void showWindow();
    void notify(const QString &title, const QString &text);
private:
    void refresh();

    static inline Tray *s_instance = nullptr;
    Network *m_net;
    QPointer<Window> m_window;
    QSystemTrayIcon m_icon;
    QMenu m_menu;
    QAction *m_disconnect = nullptr;
};
