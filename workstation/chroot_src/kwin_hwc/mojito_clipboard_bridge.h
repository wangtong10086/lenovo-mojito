#pragma once

#include <QByteArray>
#include <QPointer>
#include <QObject>

#include <memory>

namespace KWin
{

class AbstractDataSource;
class SeatInterface;

} // namespace KWin

namespace mojito_hwc
{

class ClipboardPipe;
class MojitoClipboardDataSource;
class MojitoHwcBackend;

class MojitoClipboardBridge : public QObject
{
    Q_OBJECT

public:
    MojitoClipboardBridge(KWin::SeatInterface *seat, MojitoHwcBackend *backend, QObject *parent = nullptr);
    ~MojitoClipboardBridge() override;

public Q_SLOTS:
    void setClipboardFromAndroid(const QByteArray &utf8Text);

private:
    void onWaylandSelectionChanged(KWin::AbstractDataSource *source);

    KWin::SeatInterface *const m_seat;
    MojitoHwcBackend *const m_backend;

    std::unique_ptr<MojitoClipboardDataSource> m_localSource;
    QPointer<ClipboardPipe> m_pending;
    quint64 m_generation = 0;
    QByteArray m_lastSyncedHash;
};

} // namespace mojito_hwc
