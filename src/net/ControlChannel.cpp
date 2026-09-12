#include "net/ControlChannel.h"

#include <QAbstractSocket>
#include <QUdpSocket>

#include <cstring>

namespace {

void put16(QByteArray& d, int off, uint16_t v) {
    d[off] = static_cast<char>(v & 0xFF);
    d[off + 1] = static_cast<char>((v >> 8) & 0xFF);
}
void put32(QByteArray& d, int off, uint32_t v) {
    d[off] = static_cast<char>(v & 0xFF);
    d[off + 1] = static_cast<char>((v >> 8) & 0xFF);
    d[off + 2] = static_cast<char>((v >> 16) & 0xFF);
    d[off + 3] = static_cast<char>((v >> 24) & 0xFF);
}
uint16_t get16(const char* p) {
    return static_cast<uint16_t>(static_cast<uint8_t>(p[0]) |
                                 (uint16_t(static_cast<uint8_t>(p[1])) << 8));
}
uint32_t get32(const char* p) {
    return uint32_t(static_cast<uint8_t>(p[0])) | (uint32_t(static_cast<uint8_t>(p[1])) << 8) |
           (uint32_t(static_cast<uint8_t>(p[2])) << 16) |
           (uint32_t(static_cast<uint8_t>(p[3])) << 24);
}

} // namespace

// ---------------------------------------------------------------- ControlServer

ControlServer::~ControlServer() { close(); }

bool ControlServer::init(quint16 port, QString* err) {
    close();
    sock_ = new QUdpSocket();
    if (!sock_->bind(QHostAddress::AnyIPv4, port,
                     QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        if (err) *err = "control bind failed: " + sock_->errorString();
        delete sock_;
        sock_ = nullptr;
        return false;
    }
    return true;
}

void ControlServer::close() {
    if (sock_) {
        delete sock_;
        sock_ = nullptr;
    }
}

void ControlServer::poll() {
    if (!sock_) return;
    while (sock_->hasPendingDatagrams()) {
        QByteArray dg;
        dg.resize(static_cast<int>(sock_->pendingDatagramSize()));
        qint64 n = sock_->readDatagram(dg.data(), dg.size());
        if (n < ctrl::kMsgSize) continue;
        const char* p = dg.constData();
        if (get16(p) != ctrl::kMagic) continue;
        const uint8_t type = static_cast<uint8_t>(p[2]);
        const uint32_t value = get32(p + 4);
        if (type == ctrl::RequestKeyframe) {
            keyframeRequest_.store(true);
        } else if (type == ctrl::ReportLoss) {
            lossPermille_.store(static_cast<int>(value > 1000 ? 1000 : value));
        }
    }
}

bool ControlServer::takeKeyframeRequest() {
    return keyframeRequest_.exchange(false);
}

// ---------------------------------------------------------------- ControlClient

ControlClient::~ControlClient() {
    if (sock_) delete sock_;
}

void ControlClient::send(const QHostAddress& host, quint16 port, ctrl::Type type, uint32_t value) {
    if (!sock_) sock_ = new QUdpSocket();
    QByteArray dg(ctrl::kMsgSize, Qt::Uninitialized);
    put16(dg, 0, ctrl::kMagic);
    dg[2] = static_cast<char>(type);
    dg[3] = 0;
    put32(dg, 4, value);
    sock_->writeDatagram(dg, host, port);
}
