// SPDX-License-Identifier: Apache-2.0
// Exercise the actual QML and event delivery path. No private Qt headers.
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QGuiApplication>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QThread>
#include <QWheelEvent>
#include <cmath>
#include <cstdio>
#include <memory>

static void fail(const char *what)
{
    std::fprintf(stderr, "FAIL %s\n", what);
    std::exit(2);
}

static void advance(int ms)
{
    QElapsedTimer clock;
    clock.start();
    do {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    } while (clock.elapsed() < ms);
}

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    const bool standard = app.arguments().contains("--standard");
    QQmlEngine engine;
    QQmlComponent view(&engine);
    view.setData(R"(
        import QtQuick
        Window {
            width: 200; height: 160; visible: true
            Flickable {
                objectName: "outer"
                anchors.fill: parent
                contentWidth: width; contentHeight: 1200
                boundsBehavior: Flickable.StopAtBounds
                Flickable {
                    objectName: "inner"
                    width: 200; height: 160
                    contentHeight: height; contentWidth: 1200
                    boundsBehavior: Flickable.StopAtBounds
                    Rectangle { width: 1200; height: 160; color: "steelblue" }
                }
            }
            Flickable {
                objectName: "custom"
                width: 60; height: 60
                contentWidth: width; contentHeight: 400
                rebound: Transition {
                    NumberAnimation { properties: "x,y"; duration: 360 }
                }
            }
        })", QUrl());
    if (!view.isReady()) {
        std::fprintf(stderr, "%s\n", qPrintable(view.errorString()));
        fail("QML setup");
    }
    std::unique_ptr<QObject> root(view.create());
    auto window = qobject_cast<QQuickWindow *>(root.get());
    if (!window) fail("window");
    auto *outer = window->findChild<QQuickItem *>("outer");
    auto *inner = window->findChild<QQuickItem *>("inner");
    if (!inner || !outer) fail("content");
    advance(80);

    QPoint pos(100, 80);
    auto wheel = [&](ulong stamp, Qt::ScrollPhase phase, QPoint pixels, int ticks = 0) {
        auto source = ticks ? Qt::MouseEventNotSynthesized : Qt::MouseEventSynthesizedBySystem;
        QWheelEvent e(pos, window->mapToGlobal(pos), pixels,
                      ticks ? QPoint(0, 120*ticks) : pixels * 2, Qt::NoButton,
                      Qt::NoModifier, phase, false, source);
        e.setTimestamp(stamp);
        QGuiApplication::sendEvent(window, &e);
        return e.isAccepted();
    };
    auto check = [&](double x, double y, const char *step) {
        const double actualX = inner->property("contentX").toDouble();
        const double actualY = outer->property("contentY").toDouble();
        if (std::abs(actualX-x) > .001 || std::abs(actualY-y) > .001) {
            std::fprintf(stderr, "expected %g,%g got %g,%g\n", x, y, actualX, actualY);
            fail(step);
        }
    };

    check(0, 0, "initial");
    if (!standard) {
        wheel(1000, Qt::ScrollBegin, {});
        check(0, 0, "zero begin");
        wheel(1000, Qt::ScrollUpdate, {0,-4});
        check(0, 4, "first vertical update at begin timestamp");
        wheel(1000, Qt::ScrollUpdate, {0,-3});
        check(0, 7, "second packet in the same millisecond");
        wheel(1007, Qt::ScrollUpdate, {0,1});
        check(0, 6, "direction change");
        wheel(1014, Qt::ScrollEnd, {});
        wheel(1100, Qt::ScrollBegin, {});
        wheel(1100, Qt::ScrollUpdate, {0,-6});
        check(0, 12, "same delta as previous gesture");
        wheel(1114, Qt::ScrollEnd, {});
        wheel(1200, Qt::ScrollBegin, {});
        wheel(1200, Qt::ScrollUpdate, {-7,1});
        check(7, 12, "horizontal nested child");
        wheel(1207, Qt::ScrollUpdate, {-2,0});
        check(9, 12, "horizontal sum");
        wheel(1214, Qt::ScrollEnd, {});
        wheel(1300, Qt::ScrollBegin, {});
        wheel(1300, Qt::ScrollUpdate, {0,80});
        check(9, 0, "limit");
        wheel(1310, Qt::ScrollEnd, {});
        wheel(1400, Qt::ScrollBegin, {});
        wheel(1400, Qt::ScrollUpdate, {0,3});
        check(9, 0, "out of bounds");
        wheel(1410, Qt::ScrollEnd, {});
        if (outer->property("dragging").toBool() || inner->property("dragging").toBool())
            fail("scroll end");
        std::puts("PASS pixel deltas, same timestamp, reversal, nested axes, bounds and end");
    }
    wheel(2000, Qt::NoScrollPhase, {}, -1);
    advance(900);
    const double distance = outer->property("contentY").toDouble();
    if (!(distance > 0 && distance < 1040)) fail("traditional wheel");
    std::printf("mouse one detent %.3f\n", distance);
    wheel(3000, Qt::NoScrollPhase, {}, 1);
    advance(900);
    if (std::abs(outer->property("contentY").toDouble()) > .001) fail("wheel return");

    auto recoil = [](QQuickItem *item, const char *position, const char *overshoot,
                     double edge, double delta, bool expectEdge) {
        // Complete the initial geometry adjustment on both axes first.
        if (!QMetaObject::invokeMethod(item, "returnToBounds")) fail("initial bounds");
        advance(32);
        item->setProperty(position, edge + delta);
        if (std::abs(item->property(position).toDouble() - (edge + delta)) > .00001)
            fail("programmatic placement");
        if (!QMetaObject::invokeMethod(item, "returnToBounds")) fail("returnToBounds");
        advance(64);
        const double raw = std::abs(item->property(overshoot).toDouble());
        const double display = std::abs(item->property(position).toDouble() - edge);
        if (!(raw > 0 && raw < std::abs(delta)) || (display < .00001) != expectEdge) {
            std::fprintf(stderr, "%s delta %g raw %g display %g\n", position, delta, raw, display);
            fail("rebound precision");
        }
        advance(520);
        if (std::abs(item->property(position).toDouble() - edge) > .00001 ||
            std::abs(item->property(overshoot).toDouble()) > .00001 ||
            item->property("moving").toBool()) fail("rebound completion");
    };
    recoil(outer, "contentY", "verticalOvershoot", 0., -.01, !standard);
    recoil(inner, "contentX", "horizontalOvershoot", 1000., .01, !standard);
    recoil(outer, "contentY", "verticalOvershoot", 1040., 32., false);
    outer->setScale(16.);
    recoil(outer, "contentY", "verticalOvershoot", 0., -.01, false);
    auto *custom = window->findChild<QQuickItem *>("custom");
    if (!custom || !custom->setProperty("contentY", -.01) ||
        !QMetaObject::invokeMethod(custom, "returnToBounds")) fail("custom rebound");
    advance(80);
    if (!(custom->property("contentY").toDouble() < -.001)) fail("lost custom rebound");
    advance(520);
    if (std::abs(custom->property("contentY").toDouble()) > .00001) fail("custom endpoint");
    std::puts("PASS placement, visible, subpixel and custom rebound, scale and completion");
    window->close();
    advance(20);
    return 0;
}
