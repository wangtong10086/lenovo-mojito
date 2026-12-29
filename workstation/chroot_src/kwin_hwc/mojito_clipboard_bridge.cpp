#include "mojito_clipboard_bridge.h"

#include "mojito_hwc_backend.h"
#include "mojito_clipboard_pipe.h"

#include "wayland/abstract_data_source.h"
#include "wayland/display.h"
#include "wayland/seat.h"

#include <QCryptographicHash>
#include <QSocketNotifier>
#include <QTimer>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <unistd.h>

namespace mojito_hwc {

namespace {

QByteArray sha256Of(const QByteArray &data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256);
}

QString pickTextMimeType(const QStringList &mimes)
{
    static const QStringList kPreferred = {
        QStringLiteral("text/plain;charset=utf-8"),
        QStringLiteral("text/plain;charset=UTF-8"),
        QStringLiteral("UTF8_STRING"),
        QStringLiteral("text/plain"),
        QStringLiteral("TEXT"),
    };
    for (const QString &pref : kPreferred) {
        if (mimes.contains(pref)) {
            return pref;
        }
    }
    return QString();
}

} // namespace

class MojitoClipboardDataSource : public KWin::AbstractDataSource
{
public:
    explicit MojitoClipboardDataSource(QByteArray utf8Data, QObject *parent = nullptr)
        : KWin::AbstractDataSource(parent)
        , m_data(std::move(utf8Data))
        , m_mimes{
              QStringLiteral("text/plain;charset=utf-8"),
              QStringLiteral("text/plain"),
              QStringLiteral("UTF8_STRING"),
              QStringLiteral("TEXT"),
          }
    {
    }

    ~MojitoClipboardDataSource() override
    {
        Q_EMIT aboutToBeDestroyed();
    }

    QStringList mimeTypes() const override
    {
        return m_mimes;
    }

    void requestData(const QString &mimeType, qint32 fd) override
    {
        if (fd < 0) {
            return;
        }

        if (!m_mimes.contains(mimeType)) {
            ::close(fd);
            return;
        }
        // A paste already requested must survive a later selection change.
        ClipboardPipe::writeOffer(fd, m_data, parent());
    }

    void cancel() override
    {
    }

private:
    QByteArray m_data;
    QStringList m_mimes;
};

MojitoClipboardBridge::MojitoClipboardBridge(KWin::SeatInterface *seat, MojitoHwcBackend *backend, QObject *parent)
    : QObject(parent)
    , m_seat(seat)
    , m_backend(backend)
{
    connect(m_seat, &KWin::SeatInterface::selectionChanged, this, &MojitoClipboardBridge::onWaylandSelectionChanged);
    connect(m_backend, &MojitoHwcBackend::clipboardDisconnected, this, [this] {
        ++m_generation;
        m_lastSyncedHash.clear();
        if (m_pending) m_pending->cancel();
    });
    connect(m_backend, &MojitoHwcBackend::clipboardSetRequested, this, &MojitoClipboardBridge::setClipboardFromAndroid);
}

MojitoClipboardBridge::~MojitoClipboardBridge()
{
    if (m_seat && m_seat->selection() == m_localSource.get()) {
        m_seat->setSelection(nullptr, m_seat->display()->nextSerial());
    }
}

void MojitoClipboardBridge::setClipboardFromAndroid(const QByteArray &utf8Text)
{
    if (!m_seat || !m_seat->display()) {
        return;
    }

    if (utf8Text.size() > kMaxClipboardBytes || !utf8Text.isValidUtf8()) return;
    const QByteArray newHash = sha256Of(utf8Text);
    if (m_localSource && m_seat->selection() == m_localSource.get() && newHash == m_lastSyncedHash)
        return;
    m_lastSyncedHash = newHash;

    auto prevSource = std::move(m_localSource);
    auto nextSource = std::make_unique<MojitoClipboardDataSource>(utf8Text, this);
    const quint32 serial = m_seat->display()->nextSerial();
    m_localSource = std::move(nextSource);
    m_seat->setSelection(m_localSource.get(), serial);
    if (prevSource) {
        prevSource.release()->deleteLater();
    }
}

void MojitoClipboardBridge::onWaylandSelectionChanged(KWin::AbstractDataSource *source)
{
    const auto generation = ++m_generation;
    if (m_pending) {
        m_pending->cancel();
        m_pending.clear();
    }
    if (!source || source == m_localSource.get()) {
        return;
    }

    const QString mime = pickTextMimeType(source->mimeTypes());
    if (mime.isEmpty()) {
        return;
    }

    int pipeFds[2]{-1, -1};
    if (::pipe2(pipeFds, O_CLOEXEC) != 0) {
        qWarning("MojitoClipboardBridge: pipe2 failed: %s", std::strerror(errno));
        return;
    }

    m_pending = ClipboardPipe::readOffer(pipeFds[0], [this, generation](QByteArray payload) {
        if (generation != m_generation) return;
        m_pending.clear();
        const auto hash = sha256Of(payload);
        if (hash != m_lastSyncedHash && m_backend->sendClipboardNotify(payload))
            m_lastSyncedHash = hash;
    }, this);
    source->requestData(mime, pipeFds[1]);
}

} // namespace mojito_hwc
