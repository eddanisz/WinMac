#include "language.h"
#include "notify.h"
#include "tray.h"
#include "window.h"
#ifdef Q_OS_WIN
#include "virtual_displays_win.h"
#endif
#ifdef Q_OS_MACOS
#include "mac_util.h"
#endif
#include <QApplication>
#include <QCommandLineParser>
#include <QCryptographicHash>
#include <QDir>
#include <QLocalServer>
#include <QLocalSocket>
#include <QMessageBox>
#include <QProcess>
#include <QTextStream>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>

struct Strings { Q_DECLARE_TR_FUNCTIONS(Strings) };

static int runPontella(QApplication &a)
{
    QApplication::setApplicationName("Pontella");
    QGuiApplication::setDesktopFileName("io.github.paell0.Pontella");
    QApplication::setApplicationVersion(PONTELLA_VERSION);
    // Language goes first: help text is translated too
    const auto args = QCoreApplication::arguments();
    QString lang;
    for (int i = 1; i < args.size(); ++i) for (const QString o : {"--lang", "--idioma"}) {
        if (args[i] == o) lang = args.value(i + 1);
        else if (args[i].startsWith(o + '=')) lang = args[i].mid(o.size() + 1);
    }
    Language::apply(lang);
    QCommandLineParser p;
    p.addHelpOption();
    p.addVersionOption();
    const QCommandLineOption dirOpt({"dir", "carpeta"}, Strings::tr("Testing: where to keep the identity and the computers."), Strings::tr("path"));
    const QCommandLineOption portOpt({"port", "puerto"}, Strings::tr("Testing: port to listen on."), "n", QString::number(Network::Port));
    const QCommandLineOption hiddenOpt({"hidden", "oculto"}, Strings::tr("Testing: keep windows out of sight and leave the keyboard and mouse alone."));
    const QCommandLineOption checkOpt({"check", "comprobar"}, Strings::tr("Says what this computer can do and exits."));
    const QCommandLineOption backgroundOpt({"background", "segundo-plano"}, Strings::tr("Start with only the icon, without opening the window."));
    const QCommandLineOption langOpt({"lang", "idioma"}, Strings::tr("Application language, instead of the system's: en, es, pt_BR, zh_CN, zh_TW, ja, de, fr or ru."), "lang");
    p.addOptions({dirOpt, portOpt, hiddenOpt, checkOpt, backgroundOpt, langOpt});
    p.process(a);

    Identity self(p.value(dirOpt));
    if (p.isSet(checkOpt)) {
        if (QSslSocket::activeBackend() != "openssl") QSslSocket::setActiveBackend("openssl");
        QTextStream out(stdout);
        out << Strings::tr("encryption: ") << (QSslSocket::supportsSsl() ? QSslSocket::activeBackend() + ", " + QSslSocket::sslLibraryVersionString() : Strings::tr("no")) << "\n" << Strings::tr("lend monitors: ") << (Capture::available() ? Strings::tr("yes") : Strings::tr("no"));
        const bool canUse = Target::available();
        out << "\n" << Strings::tr("use another one's: ") << (!canUse ? Strings::tr("no") : Target::create(self.dir())->hasPermission() ? Strings::tr("yes") : Strings::tr("system permission missing: it has to be installed, not just opened")) << Qt::endl;
#ifdef Q_OS_WIN
        out << Strings::tr("create new displays: ") << (VirtualDisplays::available() ? Strings::tr("yes") : Strings::tr("no, the service is missing; mirror only")) << Qt::endl;
#endif
        return 0;
    }
    QString error;
    if (!self.prepare(&error)) { QMessageBox::critical(nullptr, "Pontella", error); return 1; }
    if (lang.isEmpty() && !self.language().isEmpty()) Language::apply(self.language());
    // With a tray icon the window may be closed while Pontella runs: opening it again shows that one
    const bool withTray = !p.isSet(hiddenOpt) && Tray::wanted();
    const QString instanceName = "Pontella-" + QCryptographicHash::hash((QDir(self.dir()).absolutePath() + '|' + p.value(portOpt)).toUtf8(), QCryptographicHash::Sha256).toHex().left(16);
    if (withTray) {
        QLocalSocket other;
        other.connectToServer(instanceName);
        if (other.waitForConnected(1000)) {
            if (!p.isSet(backgroundOpt)) { other.write("show"); other.waitForBytesWritten(1000); }
            other.disconnectFromServer();
            return 0;
        }
    }
    Network net(&self);
    if (!net.listen(p.value(portOpt).toUShort())) {
        QMessageBox::critical(nullptr, "Pontella", Strings::tr("Pontella is already open, or another program is using port %1.").arg(p.value(portOpt)));
        return 1;
    }
    net.setCapabilities(Capture::available(), Target::available());
    net.announce(true);
    Session::Parts parts;
    parts.target = [&self] { return Target::create(self.dir()); };
    parts.hidden = p.isSet(hiddenOpt);
    if (!parts.hidden) {
        parts.speakers = &AudioOutput::create;
        parts.microphone = &AudioInput::create;
        parts.camera = [&self] { return Camera::create(self.camera()); };
        parts.virtualAudio = [&self] { return VirtualAudio::create(self.dir()); };
        parts.virtualCamera = [&self] { return VirtualCamera::create(self.dir()); };
        parts.localInput = &LocalInput::create;
        parts.clipboard = parts.fastWifi = true;
        parts.notify = &notifySystem;
    }
    if (parts.hidden) parts.capture = [] { return std::make_unique<NullCapture>(); };
    // Builds of this copy don't offer the original's releases: installing one would replace it
    Updater updater(parts.hidden || QStringLiteral(PONTELLA_RELEASES_URL).isEmpty() ? QString() : Updater::installedPackage());
    std::unique_ptr<Tray> tray;
    QLocalServer instance;
    if (withTray) {
        tray = std::make_unique<Tray>(&net);
        a.setQuitOnLastWindowClosed(false);
        QLocalServer::removeServer(instanceName);
        instance.listen(instanceName);
        QObject::connect(&instance, &QLocalServer::newConnection, &instance, [&] {
            while (auto *c = instance.nextPendingConnection()) {
                QObject::connect(c, &QLocalSocket::disconnected, c, &QObject::deleteLater);
                QObject::connect(c, &QLocalSocket::readyRead, c, [&tray, c] { if (c->readAll().contains("show")) tray->showWindow(); });
            }
        });
    }
    // Changing the language replaces the window: its texts are set when it is built
    std::unique_ptr<Window> w;
    std::function<void()> open = [&] {
        auto next = std::make_unique<Window>(&self, &net, parts, &updater);
        QObject::connect(next.get(), &Window::languageChosen, &a, [&] { Language::apply(self.language()); open(); }, Qt::QueuedConnection);
        if (tray) tray->setWindow(next.get());
        if (w) next->restoreGeometry(w->saveGeometry());
        if (w || !tray || !p.isSet(backgroundOpt)) next->show();
        w = std::move(next);
    };
    open();
#ifdef Q_OS_MACOS
    if (tray && !w->isVisible()) mac::showInDock(false); // started with only the icon
#endif
    updater.setEnabled(self.checkUpdates());
    return a.exec();
}

int main(int argc, char **argv)
{
    QApplication a(argc, argv);
    const QString exe = QCoreApplication::applicationFilePath(); // beforehand: when updating, the running executable has already been replaced
    const int r = runPontella(a);
    if (r == Updater::RestartExitCode) QProcess::startDetached(exe, QCoreApplication::arguments().mid(1));
#ifdef PONTELLA_KDE
    // Everything of ours is already closed. KGuiAddons (6.33) hangs while destroying its clipboard: skip cleanup
    fflush(nullptr);
    _Exit(r);
#endif
    return r;
}
