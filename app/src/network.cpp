#include "network.h"
#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

static constexpr int MaxPendingHellos = 8, MaxDiscovered = 64;

bool Network::isLocal(const QHostAddress &a)
{
    bool v4 = false;
    const QHostAddress d(a.toIPv4Address(&v4));
    if (!v4) return false;
    // Private, loopback, link-local and shared (RFC 6598) addresses, used by VPNs like Tailscale
    static const auto privateNets = [] { QList<QPair<QHostAddress, int>> l; for (const char *r : {"10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16", "127.0.0.0/8", "169.254.0.0/16", "100.64.0.0/10"}) l << QHostAddress::parseSubnet(r); return l; }();
    for (const auto &r : privateNets) if (d.isInSubnet(r)) return true;
    // Some local networks use public addresses
    static QList<QPair<QHostAddress, int>> localNets;
    static QDeadlineTimer until(0);
    if (until.hasExpired()) {
        localNets.clear();
        for (const auto &i : QNetworkInterface::allInterfaces()) for (const auto &e : i.addressEntries()) if (e.ip().protocol() == QAbstractSocket::IPv4Protocol && e.prefixLength() > 0) localNets << qMakePair(e.ip(), e.prefixLength());
        until.setRemainingTime(10000);
    }
    for (const auto &r : localNets) if (d.isInSubnet(r)) return true;
    return false;
}

void Server::incomingConnection(qintptr s)
{
    sockaddr_in from{};
    socklen_t n = sizeof from;
    if (!getpeername(s, reinterpret_cast<sockaddr *>(&from), &n) && from.sin_family == AF_INET && Network::isLocal(QHostAddress(ntohl(from.sin_addr.s_addr)))) { QSslServer::incomingConnection(s); return; }
#ifdef Q_OS_WIN
    closesocket(s);
#else
    ::close(int(s));
#endif
}

Network::Network(Identity *self, QObject *parent) : QObject(parent), m_self(self)
{
    connect(&m_server, &QSslServer::pendingConnectionAvailable, this, &Network::onIncoming);
    connect(&m_udp, &QUdpSocket::readyRead, this, &Network::onUdpRead);
    m_announce.setInterval(2000);
    connect(&m_announce, &QTimer::timeout, this, &Network::broadcast);
}

Network::~Network() { if (m_link) { m_link->disconnect(this); m_link->close(); } }

bool Network::listen(quint16 port, bool loopbackOnly)
{
    m_server.setSslConfiguration(Link::tlsConfig(*m_self));
    m_server.setHandshakeTimeout(4000);
    return m_server.listen(loopbackOnly ? QHostAddress(QHostAddress::LocalHost) : QHostAddress(QHostAddress::AnyIPv4), port);
}

void Network::onIncoming()
{
    while (auto *s = qobject_cast<QSslSocket *>(m_server.nextPendingConnection())) {
        if (m_pendingHellos >= MaxPendingHellos) { s->abort(); s->deleteLater(); continue; }
        auto *l = new Link(m_self, s, port(), this);
        ++m_pendingHellos;
        auto *guard = new QObject(l);
        connect(guard, &QObject::destroyed, this, [this] { --m_pendingHellos; });
        connect(l, &Link::closed, l, &QObject::deleteLater);
        connect(l, &Link::introduced, this, [this, l, guard] {
            delete guard;
            // An already-paired peer takes priority over a stranger just asking to pair
            if (m_link && !m_busy && l->isSession() && m_link->incoming() && !m_link->isSession() && !m_link->confirmed()) m_link->close(Link::CloseReason::Busy);
            if (m_link || m_busy || (!l->isSession() && !m_pairBackoff.hasExpired())) { l->close(Link::CloseReason::Busy); return; }
            if (l->isSession() && !canDo(l->role())) { l->close(Link::CloseReason::Unsupported); return; }
            if (l->isSession() && l->peer().fingerprint == m_droppedPeer && l->role() == m_droppedRole && m_droppedAt.elapsed() < 60000) l->skipPrompt();
            adopt(l);
        });
        connect(l, &Link::channelRequested, this, [this, l](const QString &type, int n) {
            if (!m_link || !m_link->incoming() || m_link->phase() != Link::Phase::Open || m_link->peer().fingerprint != l->peer().fingerprint) return;
            auto *c = new Channel(l->releaseSocket(), type, n, this);
            l->deleteLater();
            Q_EMIT channel(c);
        });
        l->start();
    }
}

Channel *Network::openChannel(const QString &type, int n)
{
    const auto &p = m_link->peer();
    return new Channel(m_self, p.address, p.port, p.fingerprint, type, n, this);
}

void Network::adopt(Link *l)
{
    m_link = l;
    m_outgoing = !l->incoming();
    connect(l, &Link::code, this, &Network::code);
    connect(l, &Link::requested, this, &Network::requested);
    connect(l, &Link::opened, this, &Network::opened);
    connect(l, &Link::latency, this, &Network::latency);
    connect(l, &Link::paired, this, [this, l] { m_failedPairs = 0; m_link = nullptr; l->deleteLater(); Q_EMIT paired(l->peer().name); });
    connect(l, &Link::closed, this, [this, l](Link::CloseReason r) {
        if (l->incoming() && !l->isSession()) m_pairBackoff.setRemainingTime(std::min(5000 << std::min(m_failedPairs++, 6), 300000));
        m_droppedPeer = r == Link::CloseReason::Dropped && l->wasEverOpen() ? l->peer().fingerprint : QByteArray();
        m_droppedRole = l->role();
        m_droppedAt.start();
        m_link = nullptr; l->deleteLater(); Q_EMIT closed(r); });
}

void Network::dial(Link *l)
{
    adopt(l);
    l->start();
}

void Network::pair(const QString &address, quint16 port)
{
    if (!m_link) dial(new Link(m_self, address, port, {}, Role::Use, Mode::Extend, this->port(), this));
}

void Network::connectTo(const QByteArray &fingerprint, Role role, Mode mode)
{
    const auto *p = m_self->peer(fingerprint);
    if (m_link || !p) return;
    const auto *d = findDiscovered(fingerprint);
    dial(new Link(m_self, d ? d->address : p->address, d ? d->port : p->port, fingerprint, role, mode, port(), this));
}

void Network::closeLink() { if (m_link) m_link->close(); }

const Discovered *Network::findDiscovered(const QByteArray &fingerprint) const
{
    const auto i = m_discovered.constFind(idOf(fingerprint));
    return i == m_discovered.cend() ? nullptr : &*i;
}

// Announcements: every two seconds, broadcast name and port on the local network
void Network::announce(bool on)
{
    if (!on) { m_announce.stop(); m_udp.close(); m_discovered.clear(); Q_EMIT discoveredChanged(); return; }
    if (m_announce.isActive()) return;
    if (!m_udp.bind(QHostAddress::AnyIPv4, Port, QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) qWarning("cannot listen for network announcements: %s", qPrintable(m_udp.errorString()));
    m_announce.start();
    broadcast();
}

QByteArray Network::beacon(bool reply) const
{
    QJsonObject o{{"pontella", Link::Version}, {"id", idOf(m_self->fingerprint())}, {"nombre", m_self->name()}, {"sistema", Identity::system()}, {"puerto", port()}};
    if (reply) o["respuesta"] = true;
    return QJsonDocument(o).toJson(QJsonDocument::Compact);
}

void Network::broadcast()
{
    const QByteArray d = beacon(false);
    for (const auto &i : QNetworkInterface::allInterfaces()) {
        if (!(i.flags() & QNetworkInterface::IsUp) || !(i.flags() & QNetworkInterface::CanBroadcast) || (i.flags() & QNetworkInterface::IsLoopBack)) continue;
        for (const auto &a : i.addressEntries()) if (!a.broadcast().isNull()) m_udp.writeDatagram(d, a.broadcast(), Port);
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_discovered.removeIf([now](QHash<QString, Discovered>::iterator i) { return now - i->seenAt > 7000; })) Q_EMIT discoveredChanged();
}

void Network::onUdpRead()
{
    while (m_udp.hasPendingDatagrams()) {
        const auto d = m_udp.receiveDatagram(2048);
        // Reply only to whoever announced: a firewall blocking incoming broadcasts often allows replies to its own
        if (isLocal(d.senderAddress()) && record(d.data(), d.senderAddress())) m_udp.writeDatagram(beacon(true), d.senderAddress(), quint16(d.senderPort()));
    }
}

bool Network::record(const QByteArray &d, const QHostAddress &from)
{
    const auto o = QJsonDocument::fromJson(d).object();
    const int p = o["puerto"].toInt();
    Discovered v{o["id"].toString(), Identity::sanitize(o["nombre"].toString()), Identity::knownSystem(o["sistema"].toString()), QHostAddress(from.toIPv4Address()).toString(), quint16(p), QDateTime::currentMSecsSinceEpoch()};
    if (o["pontella"].toInt() < 1 || p < 1 || p > 65535 || v.id.size() != 16 || v.name.isEmpty() || v.id == idOf(m_self->fingerprint())) return false;
    const auto i = m_discovered.constFind(v.id);
    if (i == m_discovered.cend() && m_discovered.size() >= MaxDiscovered) return false;
    const bool changed = i == m_discovered.cend() || i->name != v.name || i->address != v.address || i->port != v.port;
    m_discovered.insert(v.id, v);
    if (changed) Q_EMIT discoveredChanged();
    return !o["respuesta"].toBool();
}
