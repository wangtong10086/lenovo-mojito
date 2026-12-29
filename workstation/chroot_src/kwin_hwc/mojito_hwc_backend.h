#pragma once

#include "core/outputbackend.h"
#include "opengl/egldisplay.h"

#include <QByteArray>
#include <QList>
#include <QRect>
#include <QRegion>
#include <QSize>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>

class QFileSystemWatcher;
class QSocketNotifier;

namespace KWin
{

class DrmDevice;
class FileDescriptor;
class OutputConfiguration;

} // namespace KWin

namespace mojito_hwc
{

class MojitoHwcEglBackend;
class MojitoHwcInputBackend;
class MojitoHwcOutput;
struct ShwcCursorInit;
struct ShwcMsgHeader;
struct ShwcPresentLayers;
struct ShwcSwapchainInit;
struct ShwcTouchEvent;
struct ShwcUnlockedKeyMouse;

class UnixListener;

class MojitoHwcBackend : public KWin::OutputBackend
{
    Q_OBJECT

public:
    MojitoHwcBackend(const QSize &initialSize, qreal initialScale, int initialRefreshMhz, QObject *parent = nullptr);
    ~MojitoHwcBackend() override;

    bool initialize() override;
    bool applyOutputChanges(const KWin::OutputConfiguration &config) override;
    std::unique_ptr<KWin::InputBackend> createInputBackend() override;
    std::unique_ptr<KWin::OpenGLBackend> createOpenGLBackend() override;

    KWin::EglDisplay *sceneEglDisplayObject() const override;
    QList<KWin::CompositingType> supportedCompositors() const override;
    KWin::Outputs outputs() const override;

    KWin::DrmDevice *drmDevice() const;
    bool isVirtualDrmDevice() const;
    void clearDrmDevice();
    void notifyHardwareGpuReady();
    bool hasGpuTransport() const { return m_sentGpuCopyAvailable; }
    void setEglDisplay(std::unique_ptr<KWin::EglDisplay> &&display);

    MojitoHwcOutput *primaryOutput() const;
    void discardPendingOutputFrame();
    MojitoHwcEglBackend *eglBackend() const;
    void clearEglBackend(MojitoHwcEglBackend *backend);
    MojitoHwcInputBackend *inputBackend() const;
    void clearInputBackend(MojitoHwcInputBackend *backend);

    bool sendPresentFrame(uint32_t slotIndex, const QRegion &region, KWin::FileDescriptor &&renderFenceFd);
    void rejectGpuCopy();
    bool sendRegisterDirectBuf(uint32_t bufId, uint32_t width, uint32_t height, uint32_t drmFormat,
                               uint32_t strideBytes, uint32_t offsetBytes, uint64_t drmModifier, int dmabufFd);
    bool sendUnregisterDirectBuf(uint32_t bufId);
    bool sendPresentDirectBuf(uint32_t bufId, const QRect &damage);
    bool sendPresentLayers(const ShwcPresentLayers &layers);
    bool sendCursorUpdate(bool visible, int32_t x, int32_t y, uint32_t slotIndex,
                          bool hasNewBuffer, KWin::FileDescriptor &&renderFenceFd);
    bool sendSetNightLight(bool active, uint32_t temperature, float r, float g, float b);
    bool sendClipboardNotify(const QByteArray &utf8Text);
    void pingWakeSocket(char marker = 'W');
    void notifyUserActivity();

Q_SIGNALS:
    void clipboardDisconnected();
    void clipboardSetRequested(const QByteArray &utf8Text);

private:
    struct PendingTxMessage {
        QByteArray bytes;
        size_t bytesSent = 0;
        std::deque<int> fds;
        bool fdsSent = false;
    };

    bool startDisplaySocket();
    void checkDisplaySocket();
    void stopDisplaySocket();
    void acceptClient();
    void closeClient();
    void onClientReadable();
    void onClientWritable();
    void processRxBuffer();
    void dispatchMessage(const ShwcMsgHeader &hdr, const uint8_t *payload, size_t payloadLen, const int *fds, size_t fdCount);

    void handleSwapchainInit(const ShwcSwapchainInit &init, const int *fds, size_t fdCount);
    void handleReleaseSlot(uint32_t slotIndex, int releaseFenceFd);
    void handleDirectBufAck(uint32_t bufId, uint32_t status);
    void handleReleaseDirectBuf(uint32_t bufId, int releaseFenceFd);
    void handleCursorInit(const ShwcCursorInit &init, const int *fds, size_t fdCount);
    void handleCursorRelease(uint32_t slotIndex, int releaseFenceFd);
    void handleTouchEvent(const ShwcTouchEvent &ev);
    void handleUnlockedKeyMouse(const ShwcUnlockedKeyMouse &ev);

    bool queueMessage(uint16_t type, const void *payload, uint32_t len, const int *fds, size_t fdCount);
    bool queueMessageOwnedFd(uint16_t type, const void *payload, uint32_t len, int ownedFd);
    void purgeQueuedSwapchainPresents();
    void flushTxQueue();

    QSize m_initialSize;
    qreal m_initialScale;
    int m_initialRefreshMhz;

    bool m_isVirtualDrm = false;
    std::unique_ptr<KWin::DrmDevice> m_drmDevice;
    std::unique_ptr<KWin::EglDisplay> m_eglDisplay;

    MojitoHwcOutput *m_output = nullptr;
    QList<KWin::Output *> m_outputs;
    MojitoHwcEglBackend *m_eglBackend = nullptr;
    MojitoHwcInputBackend *m_inputBackend = nullptr;

    std::unique_ptr<UnixListener> m_listener;
    std::unique_ptr<QFileSystemWatcher> m_listenerWatch;
    int m_listenerRetryMs = 0;
    std::unique_ptr<QSocketNotifier> m_listenNotifier;

    int m_clientFd = -1;
    bool m_sentGpuCopyAvailable = false;
    std::unique_ptr<QSocketNotifier> m_clientReadNotifier;
    std::unique_ptr<QSocketNotifier> m_clientWriteNotifier;

    QByteArray m_rxBuffer;
    size_t m_rxOffset = 0;
    std::deque<int> m_rxFds;
    std::deque<PendingTxMessage> m_txQueue;
    int m_wakeSockFd = -1;
};

} // namespace mojito_hwc
