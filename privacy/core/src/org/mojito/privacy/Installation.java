// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.Objects;
import java.util.UUID;

/** Instance is generated and persisted by PackageManager, never supplied by an app. */
public record Installation(Identity identity, String instance) {
    public Installation {
        Objects.requireNonNull(identity);
        if (!UUID.fromString(instance).toString().equals(instance))
            throw new IllegalArgumentException("Invalid installation identifier");
    }
}
