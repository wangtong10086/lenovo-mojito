// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

/* Private ABI between the workstation libva-drm transport and Iris3.
 * A V4L2 file description belongs to a single codec for its whole lifetime.
 * Keep four formats and at most one extra concurrent stream of one format.
 * The transport owns the descriptions. Each active decoder takes one lease. */
#define MOJITO_VIDC_POOL_DISPLAY 0x61
#define MOJITO_VIDC_FORMATS 4
#define MOJITO_VIDC_SESSIONS (MOJITO_VIDC_FORMATS + 1)

struct vidc_session {
    int fd;
    uint32_t codec;
    bool busy;
    bool started;
};

struct vidc_pool {
    pthread_mutex_t lock;
    pid_t owner;
    dev_t dev;
    unsigned count;
    struct vidc_session sessions[MOJITO_VIDC_SESSIONS];
};
