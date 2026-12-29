// SPDX-License-Identifier: MIT
#pragma once

#include <va/va_backend.h>
#include <va/va_drmcommon.h>

/* Private transport interface. Only the X11 loader supplies this object.
 * The driver synchronizes the VA source and renders into the loader-owned
 * BGRX surface. It never holds the codec lock while waiting on X11. */
#define MOJITO_VIDC_X11_DISPLAY 0x62
struct vidc_output {
    VAStatus (*render)(VADriverContextP ctx, VASurfaceID source, VARectangle crop,
                       VASurfaceID target, unsigned color);
};

/* A Wayland client can present a surface or a derived VA image. Keep
 * lookup, synchronization and fd duplication under one driver lock.
 * The transport talks to the compositor only after dropping that lock. */
#define MOJITO_VIDC_WAYLAND_DISPLAY 0x63
struct vidc_wayland_output {
    VAStatus (*export_prime)(VADriverContextP ctx, uint32_t id, int is_image,
                             VADRMPRIMESurfaceDescriptor *desc);
};
