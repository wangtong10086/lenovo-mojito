// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

import java.util.Objects;

/** Created from PackageManager signing lineage, never from an app's claimed identity. */
public record Identity(int userId, String packageName, String signerAnchor) {
    public Identity {
        if (userId < 0 || packageName == null || !packageName.matches("[A-Za-z0-9_]+(?:\\.[A-Za-z0-9_]+)*")
                || packageName.length() > 255 || signerAnchor == null || !signerAnchor.matches("[0-9a-f]{64}")) {
            throw new IllegalArgumentException("Invalid package identity");
        }
    }

    public boolean matchesInstalled(int installedUser, String installedPackage, java.util.Set<String> verifiedLineage) {
        return userId == installedUser && Objects.equals(packageName, installedPackage)
                && verifiedLineage.contains(signerAnchor);
    }
}
