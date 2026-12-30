#include "link.h"
#include "messages.h"
#include <QCryptographicHash>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QSslConfiguration>
#include <iterator>

static constexpr quint32 MaxPacket = 16 * 1024; // control traffic only
static const char *const Reasons[] = {"usuario", "rechazado", "ocupado", "no-emparejado", "otro-equipo", "yo-mismo", "version", "caducado", "cortado", "protocolo", "no-puede"};

static QByteArray sha(std::initializer_list<QByteArray> l)
{
    QCryptographicHash h(QCryptographicHash::Sha256);
    for (const auto &d : l) h.addData(d); // all pieces have fixed length: no two lists produce the same result
    return h.result();
}

QSslConfiguration Link::tlsConfig(const Identity &self)
{
    auto c = QSslConfiguration::defaultConfiguration();
    c.setProtocol(QSsl::TlsV1_3OrLater);
    c.setCaCertificates({});
    c.setLocalCertificate(self.certificate());
    c.setPrivateKey(self.key());
    // Certificates are self-signed: TLS proves the peer holds the key and the fingerprint is checked in onEncrypted() and onGreeting()
    c.setPeerVerifyMode(QSslSocket::QueryPeer);
    return c;
}

Link::Link(Identity *self, QSslSocket *s, quint16 localPort, QObject *parent)
    : QObject(parent), m_self(self), m_sock(s), m_incoming(true), m_localPort(localPort)
{
    s->setParent(this);
    setup();
}

Link::Link(Identity *self, const QString &address, quint16 port, const QByteArray &expected, Role role, Mode mode, quint16 localPort, QObject *parent)
    : QObject(parent), m_self(self), m_sock(new QSslSocket(this)), m_incoming(false), m_session(!expected.isEmpty()), m_role(role), m_mode(mode), m_expected(expected), m_address(address), m_port(port), m_localPort(localPort)
{
    m_sock->setSslConfiguration(tlsConfig(*self));
    setup();
}

void Link::setup()
{
    m_timeout.setSingleShot(true);
    connect(&m_timeout, &QTimer::timeout, this, [this] { close(CloseReason::TimedOut); });
    m_heartbeat.setInterval(1000);
    connect(&m_heartbeat, &QTimer::timeout, this, [this] {
        if (m_heard.elapsed() > 5000) { close(CloseReason::Dropped); return; }
        QByteArray b(8, 0);
        qToLittleEndian<qint64>(m_pingClock.nsecsElapsed(), b.data());
        send('P', b);
    });
    connect(m_sock, &QSslSocket::readyRead, this, &Link::onReadyRead);
    connect(m_sock, &QSslSocket::disconnected, this, [this] { onReadyRead(); finish(CloseReason::Dropped); });
    connect(m_sock, &QSslSocket::errorOccurred, this, [this] { if (m_phase == Phase::Opening) finish(CloseReason::Dropped); });
    if (!m_incoming) connect(m_sock, &QSslSocket::encrypted, this, &Link::onEncrypted);
}

void Link::start()
{
    m_timeout.start(6000);
    if (m_incoming) onEncrypted();
    else m_sock->connectToHostEncrypted(m_address, m_port);
}

void Link::onEncrypted()
{
    const auto c = m_sock->peerCertificate();
    if (c.isNull()) { close(CloseReason::Protocol); return; }
    m_peer.fingerprint = c.digest(QCryptographicHash::Sha256);
    if (m_peer.fingerprint == m_self->fingerprint()) { close(CloseReason::Self); return; }
    // Before saying anything: verify it's the expected peer and not another host that took its address
    if (m_session && m_peer.fingerprint != m_expected) { close(CloseReason::WrongPeer); return; }
    m_sock->setSocketOption(QAbstractSocket::LowDelayOption, 1);
    m_peer.address = m_sock->peerAddress().toString();
    if (m_peer.address.startsWith("::ffff:")) m_peer.address.remove(0, 7);
    m_peer.port = m_port;
    m_phase = Phase::Greeting;
    if (!m_incoming) sendGreeting();
    onReadyRead();
}

void Link::send(char t, const QByteArray &d) { if (m_sock) messages::send(m_sock, t, d); }

void Link::sendGreeting()
{
    QJsonObject o{{"version", Version}, {"nombre", m_self->name()}, {"sistema", Identity::system()}, {"puerto", m_localPort}};
    if (!m_incoming) {
        o["quiere"] = m_session ? "sesion" : "emparejar";
        if (m_session) { o["papel"] = m_role == Role::Lend ? "prestar" : "usar"; o["modo"] = Monitor::toText(m_mode); }
    }
    send('H', QJsonDocument(o).toJson(QJsonDocument::Compact));
}

void Link::onReadyRead()
{
    char t;
    QByteArray d;
    while (m_sock && m_phase != Phase::Closed && m_phase != Phase::Opening) {
        const auto h = messages::read(m_sock, MaxPacket, &t, &d);
        if (h == messages::ReadStatus::None) return;
        if (h == messages::ReadStatus::TooLarge) { close(CloseReason::Protocol); return; }
        onMessage(t, d);
    }
}

void Link::onMessage(char t, const QByteArray &d)
{
    if (t == 'X') {
        CloseReason r = CloseReason::Dropped;
        for (int i = 0; i < int(std::size(Reasons)); ++i) if (d == Reasons[i]) r = CloseReason(i);
        finish(r);
        return;
    }
    switch (m_phase) {
    case Phase::Greeting:
        if (t == 'H') { onGreeting(QJsonDocument::fromJson(d).object()); return; }
        break;
    case Phase::Nonces:
        if (d.size() != 32) break;
        if (m_incoming && t == 'E' && m_commitment.isEmpty()) {
            m_commitment = d;
            send('N', m_nonce);
            return;
        }
        if (m_incoming && t == 'N' && !m_commitment.isEmpty()) {
            // If the nonce doesn't match the commitment, someone is trying to force matching codes
            if (sha({"pontella-compromiso", d}) != m_commitment) break;
            computeCode(d);
            return;
        }
        if (!m_incoming && t == 'N') {
            send('N', m_nonce);
            computeCode(d);
            return;
        }
        break;
    case Phase::Code:
        if (t == 'K' && !m_remoteOk) { m_remoteOk = true; maybePaired(); return; }
        break;
    case Phase::Request:
        if (t == 'R' && !m_incoming) { open(); return; }
        break;
    case Phase::Open:
        m_heard.restart();
        if (t == 'P' && d.size() == 8) { send('Q', d); return; }
        if (t == 'Q' && d.size() == 8) { Q_EMIT latency(double(m_pingClock.nsecsElapsed() - qFromLittleEndian<qint64>(d.constData())) / 1e6); return; }
        if (t >= 'a' && t <= 'z') Q_EMIT data(t, d);
        return; // a message from a newer version doesn't tear down the session
    default: break;
    }
    close(CloseReason::Protocol);
}

void Link::onGreeting(const QJsonObject &o)
{
    if (o["version"].toInt() != Version) { close(CloseReason::Version); return; }
    if (m_incoming && o["quiere"].toString() == "canal") {
        if (!m_self->peer(m_peer.fingerprint)) { close(CloseReason::Unpaired); return; }
        Q_EMIT channelRequested(o["tipo"].toString(), o["n"].toInt(-1));
        close(CloseReason::Rejected);
        return;
    }
    m_peer.name = Identity::sanitize(o["nombre"].toString());
    if (m_peer.name.isEmpty()) m_peer.name = tr("Unnamed computer");
    m_peer.system = Identity::knownSystem(o["sistema"].toString());
    if (const int p = o["puerto"].toInt(); m_incoming && p > 0 && p < 65536) m_peer.port = quint16(p);
    const Peer *known = m_self->peer(m_peer.fingerprint);
    if (m_incoming) {
        const auto want = o["quiere"].toString();
        if (want != "sesion" && want != "emparejar") { close(CloseReason::Protocol); return; }
        m_session = want == "sesion";
        if (m_session && !known) { close(CloseReason::Unpaired); return; }
        if (m_session) m_role = o["papel"].toString() == "prestar" ? Role::Use : Role::Lend;
        m_mode = Monitor::toMode(o["modo"].toString());
    }
    if (known) m_peer.autoAccept = known->autoAccept;
    m_phase = m_session ? Phase::Request : Phase::Nonces;
    m_timeout.start(m_session ? 60000 : 6000);
    if (m_incoming) {
        Q_EMIT introduced(); // rejected here if another connection is already active
        if (m_phase == Phase::Closed) return;
        sendGreeting();
    }
    if (m_session) {
        if (!m_incoming) return;
        if (m_skipPrompt || m_peer.autoAccept[int(m_role)]) open();
        else Q_EMIT requested();
        return;
    }
    m_nonce.resize(32);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(m_nonce.data()), 8);
    if (!m_incoming) send('E', sha({"pontella-compromiso", m_nonce}));
}

// Both sides compute the same code only if they see the same certificates. A MITM has a
// one-in-a-million chance per attempt: they commit to their nonce before seeing the other.
void Link::computeCode(const QByteArray &remoteNonce)
{
    const QByteArray selfFp = m_self->fingerprint(), peerFp = m_peer.fingerprint;
    const auto h = m_incoming ? sha({"pontella-codigo", peerFp, selfFp, remoteNonce, m_nonce}) : sha({"pontella-codigo", selfFp, peerFp, m_nonce, remoteNonce});
    m_phase = Phase::Code;
    m_timeout.start(120000);
    Q_EMIT code(QStringLiteral("%1").arg(qFromBigEndian<quint64>(h.constData()) % 1000000, 6, 10, QChar('0')));
}

void Link::confirmCode()
{
    if (m_phase != Phase::Code || m_localOk) return;
    m_localOk = true;
    send('K');
    maybePaired();
}

void Link::maybePaired()
{
    if (!m_localOk || !m_remoteOk) return;
    m_self->save(m_peer);
    m_phase = Phase::Closed; // the session opens afterwards, on another connection
    m_timeout.stop();
    dropSocket();
    Q_EMIT paired();
}

void Link::reply(bool accept)
{
    if (m_phase != Phase::Request || !m_incoming) return;
    if (accept) open();
    else close(CloseReason::Rejected);
}

void Link::open()
{
    // Check again: it could have been forgotten while waiting for confirmation
    const Peer *known = m_self->peer(m_peer.fingerprint);
    if (!known) { close(CloseReason::Unpaired); return; }
    m_peer.autoAccept = known->autoAccept;
    m_peer.mode = known->mode;
    m_peer.role = known->role;
    m_self->save(m_peer);
    if (m_incoming) send('R');
    m_phase = Phase::Open;
    m_timeout.stop();
    m_pingClock.start();
    m_heard.start();
    m_heartbeat.start();
    Q_EMIT opened();
}

void Link::close(CloseReason r)
{
    if (m_phase == Phase::Closed) return;
    if (m_sock && m_sock->isEncrypted()) send('X', Reasons[int(r)]);
    finish(r);
}

void Link::finish(CloseReason r)
{
    if (m_phase == Phase::Closed) return;
    m_phase = Phase::Closed;
    m_timeout.stop();
    m_heartbeat.stop();
    dropSocket();
    Q_EMIT closed(r);
}

void Link::dropSocket()
{
    auto *s = m_sock.data();
    m_sock = nullptr;
    if (s) messages::detach(s, this);
}

QSslSocket *Link::releaseSocket()
{
    auto *s = m_sock.data();
    m_sock = nullptr;
    m_phase = Phase::Closed;
    m_timeout.stop();
    s->disconnect(this);
    s->setParent(nullptr);
    return s;
}
