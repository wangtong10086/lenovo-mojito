// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "effect/effecthandler.h"
#include "mojito_coverage.h"
#include "scene/surfaceitem.h"
#include "scene/windowitem.h"
#include "wayland/surface.h"
#include "window.h"
#include "workspace.h"
#include <QSet>
#include <QTimer>

namespace mojito_hwc
{
// Supplement WindowItem's native suspension (minimize, desktop, lock).
// Never hide/unmap a window: it must remain in the scene for exposure,
// capture, and the user's next activation.
class Occlusion final : public QObject
{
    using Window = KWin::Window;
    using Workspace = KWin::Workspace;
    using Surface = KWin::SurfaceInterface;
    Workspace *const ws;
    QTimer deferred;
    QSet<Window *> parked;

    void schedule()
    {
        if (!deferred.isActive())
            deferred.start();
    }

    void surface(Window *w)
    {
        if (auto *s = w->surface()) {
            connect(s, &Surface::opaqueChanged, this, &Occlusion::schedule, Qt::UniqueConnection);
            connect(s, &Surface::alphaMultiplierChanged, this, &Occlusion::schedule, Qt::UniqueConnection);
            connect(s, &Surface::sizeChanged, this, &Occlusion::schedule, Qt::UniqueConnection);
            connect(s, &Surface::mapped, this, &Occlusion::schedule, Qt::UniqueConnection);
            connect(s, &Surface::unmapped, this, &Occlusion::schedule, Qt::UniqueConnection);
        }
        schedule();
    }

    void watch(Window *w)
    {
        connect(w, &Window::surfaceChanged, this, [this, w] { surface(w); });
        connect(w, &Window::opacityChanged, this, &Occlusion::schedule);
        connect(w, &Window::frameGeometryChanged, this, &Occlusion::schedule);
        connect(w, &Window::visibleGeometryChanged, this, &Occlusion::schedule);
        connect(w, &Window::minimizedChanged, this, &Occlusion::schedule);
        connect(w, &Window::hiddenChanged, this, &Occlusion::schedule);
        connect(w, &Window::desktopsChanged, this, &Occlusion::schedule);
        connect(w, &Window::activitiesChanged, this, &Occlusion::schedule);
        connect(w, &Window::readyForPaintingChanged, this, &Occlusion::schedule);
        connect(w, &Window::offscreenRenderingChanged, this, &Occlusion::schedule);
        connect(w, &QObject::destroyed, this, [this, w] { parked.remove(w); schedule(); });
        surface(w);
    }

    void evaluate(bool release = false)
    {
        QRegion opaque;
        const auto windows = ws->stackingOrder();
        const bool preview = release || (KWin::effects && KWin::effects->hasActiveFullScreenEffect());
        for (auto it = windows.crbegin(); it != windows.crend(); ++it) {
            Window *w = *it;
            if (w->isDeleted())
                continue;
            const auto *item = w->windowItem();
            const auto *s = w->surfaceItem();
            if (!item || !item->isVisible()) {
                // KWin owns the state until this window is shown again.
                parked.remove(w);
                continue;
            }
            const bool eligible = !preview && s && s->isVisible() && w->surface()
                && w->readyForPainting() && w->isOnCurrentDesktop() && w->isOnCurrentActivity()
                && !w->isMinimized() && !w->isHidden() && !w->isHiddenByShowDesktop()
                && item->transform().isIdentity() && s->transform().isIdentity();
            if (eligible && w->isNormalWindow() && !w->isOffscreenRendering()
                && !opaque.isEmpty() && fullyCovered(s->mapToScene(s->boundingRect()), opaque)) {
                if (!w->isSuspended()) {
                    parked.insert(w);
                    w->setSuspended(true);
                }
            } else if (parked.remove(w) && w->isSuspended()) {
                w->setSuspended(false);
            }
            if (eligible && w->opacity() == 1 && item->opacity() == 1 && s->opacity() == 1) {
                // Round blockers inward, targets outward. A bounding rectangle
                // would incorrectly fill holes in translucent surfaces.
                for (const QRect &rect : s->opaque()) {
                    const QRectF mapped = s->mapToScene(QRectF(rect).intersected(s->rect()));
                    const QRect inner = inward(mapped);
                    if (!inner.isEmpty())
                        opaque += inner;
                }
            }
        }
    }

public:
    explicit Occlusion(Workspace *workspace, QObject *parent)
        : QObject(parent), ws(workspace)
    {
        deferred.setSingleShot(true);
        connect(&deferred, &QTimer::timeout, this, [this] { evaluate(); });
        connect(ws, &Workspace::windowAdded, this, &Occlusion::watch);
        connect(ws, &Workspace::windowRemoved, this, [this](Window *w) { parked.remove(w); schedule(); });
        connect(ws, &Workspace::stackingOrderChanged, this, &Occlusion::schedule);
        connect(ws, &Workspace::currentDesktopChanged, this, &Occlusion::schedule);
        connect(ws, &Workspace::outputsChanged, this, &Occlusion::schedule);
        connect(ws, &Workspace::showingDesktopChanged, this, &Occlusion::schedule);
        if (KWin::effects)
            connect(KWin::effects, &KWin::EffectsHandler::hasActiveFullScreenEffectChanged, this, &Occlusion::schedule);
        for (auto *w : ws->stackingOrder())
            watch(w);
    }
    void releaseWindows() { evaluate(true); }
};
}
