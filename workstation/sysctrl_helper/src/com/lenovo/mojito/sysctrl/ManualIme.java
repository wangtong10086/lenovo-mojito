// SPDX-License-Identifier: Apache-2.0
package com.lenovo.mojito.sysctrl;

import java.io.IOException;
import java.util.HashSet;
import java.util.Objects;
import java.util.Set;

/** Hold the hardware keyboard exception only for live, explicit requests. */
final class ManualIme {
    static final String SETTING = "show_ime_with_hard_keyboard";
    // The two keys are stored in the same per-user secure settings file.
    // Record the previous state first so a service or power loss is recoverable.
    static final String PREVIOUS = "mojito_linux_ime_restore";
    private static final String UNSET = "v1:unset", OFF = "v1:off";

    interface Store {
        String read(String key) throws IOException;
        void write(String key, String value) throws IOException;
    }

    private final Store store;
    private final Set<Object> holders = new HashSet<>();

    ManualIme(Store store) {
        this.store = store;
    }

    private void set(String key, String value) throws IOException {
        store.write(key, value);
        if (!Objects.equals(value, store.read(key))) {
            throw new IOException("Manual keyboard setting did not take effect");
        }
    }

    synchronized boolean recover() throws IOException {
        if (!holders.isEmpty()) return false;
        String saved = store.read(PREVIOUS);
        if (saved == null) return false;
        if (!OFF.equals(saved) && !UNSET.equals(saved)) {
            throw new IOException("Unexpected keyboard recovery state");
        }
        // Respect an explicit change made outside this session.
        boolean changed = "1".equals(store.read(SETTING));
        if (changed) set(SETTING, OFF.equals(saved) ? "0" : null);
        set(PREVIOUS, null);
        return changed;
    }

    synchronized boolean open(Object owner) throws IOException {
        Objects.requireNonNull(owner);
        if (holders.contains(owner)) return false;
        boolean changed = false;
        if (holders.isEmpty()) {
            recover();
            String current = store.read(SETTING);
            if (!"1".equals(current)) {
                if (current != null && !"0".equals(current)) {
                    throw new IOException("Unexpected hardware keyboard preference");
                }
                set(PREVIOUS, current == null ? UNSET : OFF);
                try {
                    // Never replace a concurrent enable with an owned change.
                    if (!Objects.equals(current, store.read(SETTING))) {
                        set(PREVIOUS, null);
                        throw new IOException("Keyboard preference changed");
                    }
                    set(SETTING, "1");
                    changed = true;
                } catch (IOException failure) {
                    recover();
                    throw failure;
                }
            }
        } else if (!"1".equals(store.read(SETTING))) {
            throw new IOException("Manual keyboard disabled during use");
        }
        holders.add(owner);
        return changed;
    }

    synchronized boolean close(Object owner) throws IOException {
        return holders.remove(owner) && recover();
    }
}
