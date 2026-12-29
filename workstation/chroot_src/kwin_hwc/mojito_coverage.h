// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <QRegion>
#include <QtMath>

namespace mojito_hwc
{
inline QRect inward(const QRectF &r)
{
    const int x = qCeil(r.left()), y = qCeil(r.top());
    return QRect(x, y, qFloor(r.right()) - x, qFloor(r.bottom()) - y);
}

inline bool fullyCovered(const QRectF &target, const QRegion &opaque)
{
    return !target.isEmpty() && QRegion(target.toAlignedRect()).subtracted(opaque).isEmpty();
}
}
