// SPDX-License-Identifier: Apache-2.0
package org.mojito.privacy;

/** Operations are checked at the resource's actual execution boundary. */
public enum Operation {
    READ, WRITE, OBSERVE, DISCOVER, CONNECT, CALL, USE, RUN, SEND, EXPORT, DELEGATE, ENUMERATE, CREATE, DELETE, RENAME, LINK;

    public static final Operation[] ALL = values();
}
