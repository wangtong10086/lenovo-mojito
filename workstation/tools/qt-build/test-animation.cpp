// SPDX-License-Identifier: Apache-2.0
// GUI animation and window lifecycle regression, run with Qt's threaded loop.
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QThread>
#include <QTimer>
#include <cstdio>
#include <cstdlib>
#include <memory>

[[noreturn]] static void fail(const char *where)
{
    std::fprintf(stderr, "FAIL %s\n", where);
    std::exit(2);
}

template <typename Predicate>
static void until(Predicate done, const char *where)
{
    QElapsedTimer clock;
    clock.start();
    do {
        QCoreApplication::processEvents();
        if (clock.elapsed() > 3000)
            fail(where);
        QThread::msleep(1);
    } while (!done());
}

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    const bool vulkan = app.arguments().contains("--vulkan");
    QQmlEngine engine;
    QQmlComponent component(&engine);
    component.setData(R"(
        import QtQuick
        Window {
            width: 360; height: 180; color: "#112032"
            Rectangle {
                id: bar; objectName: "bar"
                width: 120; height: 100; y: 40; color: "#38b7ac"
            }
            NumberAnimation {
                id: progress; target: bar; property: "x"
                from: 0; to: 200; duration: 300
            }
            function begin() { bar.x = 0; progress.restart() }
        }
    )", QUrl());
    auto create = [&] {
        std::unique_ptr<QQuickWindow> win(qobject_cast<QQuickWindow *>(component.create()));
        if (!win) {
            std::fprintf(stderr, "%s\n", qPrintable(component.errorString()));
            fail("component");
        }
        win->show();
        until([&] { return win->isExposed() && win->isSceneGraphInitialized(); }, "expose");
        if (vulkan && win->rendererInterface()->graphicsApi() != QSGRendererInterface::Vulkan)
            fail("Vulkan backend required");
        return win;
    };

    auto first = create();
    auto *bar = first->findChild<QQuickItem *>("bar");
    if (!bar) fail("bar");
    enum Action { Single, Hide, Close, Multiple, Restored };
    for (auto action : {Single, Hide, Close, Multiple, Restored}) {
        std::unique_ptr<QQuickWindow> other;
        if (action == Multiple)
            other = create();
        QElapsedTimer timer;
        timer.start();
        bool interrupted = false;
        qreal position = 0;
        int steps = 0;
        auto swaps = std::make_shared<int>(0);
        const auto swapped = QObject::connect(first.get(), &QQuickWindow::frameSwapped,
            first.get(), [swaps] { ++*swaps; }, Qt::QueuedConnection);
        const auto changed = QObject::connect(bar, &QQuickItem::xChanged, first.get(), [&] {
            const qreal x = bar->x();
            if (x < position || x < 0 || x > 200) fail("animation reversed");
            position = x;
            ++steps;
            if (!interrupted && x > 40 && (action == Hide || action == Close)) {
                interrupted = true;
                if (action == Hide)
                    first->hide();
                else
                    first->close();
                if (first->isVisible()) fail("did not hide");
                QTimer::singleShot(40, first.get(), &QQuickWindow::show);
            }
        });
        if (!QMetaObject::invokeMethod(first.get(), "begin")) fail("begin");
        until([&] { return position == 200 && first->isExposed(); }, "animation endpoint");
        const auto duration = timer.elapsed();
        if ((action == Hide || action == Close) && !interrupted) fail("lifecycle");
        if (duration < 165 || steps < 6 || *swaps < 3) fail("lost frames or extra ticks");
        QObject::disconnect(changed);
        QObject::disconnect(swapped);
        std::printf("PASS mode %d steps %d elapsed %lld ms swaps %d\n", int(action),
                    steps, static_cast<long long>(duration), *swaps);
    }
    return 0;
}
