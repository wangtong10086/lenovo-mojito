// SPDX-License-Identifier: Apache-2.0
package com.lenovo.mojito.sysctrl;

import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** One atomic completion record from start-mojito-gui.sh. */
final class LifecycleDoneMarker {
    private static final Pattern RECORD = Pattern.compile(
            "seq=([0-9]+)\naction=([a-z-]+)\nrc=([0-9]+)(?:\nstage=(setup|session))?");
    private static final LifecycleDoneMarker EMPTY = new LifecycleDoneMarker(0L, "", -1, false);

    final long seq;
    final String action;
    final int rc;
    final boolean setupFailure;

    private LifecycleDoneMarker(long seq, String action, int rc, boolean setupFailure) {
        this.seq = seq;
        this.action = action;
        this.rc = rc;
        this.setupFailure = setupFailure;
    }

    static LifecycleDoneMarker parse(String raw) {
        Matcher fields = RECORD.matcher(raw.trim());
        if (!fields.matches()) return EMPTY;
        try {
            long seq = Long.parseLong(fields.group(1));
            String action = fields.group(2);
            int rc = Integer.parseInt(fields.group(3));
            if (seq < 1 || rc > 255) return EMPTY;
            // Old records have no stage. An application or session returning
            // the same status as the installer must not produce a storage alert.
            boolean setup = "setup".equals(fields.group(4));
            if (setup && (rc == 0 || !"start".equals(action))) {
                return EMPTY;
            }
            return new LifecycleDoneMarker(seq, action, rc, setup);
        } catch (NumberFormatException e) {
            return EMPTY;
        }
    }
}
