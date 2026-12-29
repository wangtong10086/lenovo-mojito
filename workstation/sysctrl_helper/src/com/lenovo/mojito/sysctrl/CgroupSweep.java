// SPDX-License-Identifier: Apache-2.0
package com.lenovo.mojito.sysctrl;

import java.io.FileInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;
import java.util.function.BiConsumer;

/** All calls are serialized by the performance lock, including the worker's recheck. */
final class CgroupSweep {
    // Leave the first frames clear. Run once before the earliest 200 ms
    // performance decay and coalesce input events until the job finishes.
    static final long DELAY_MS = 150;
    static final long INTERVAL_MS = 4000;
    private long lastMs;
    private ScheduledFuture<?> pending;

    void completed(long nowMs) {
        lastMs = nowMs;
    }

    boolean due(long nowMs) {
        return nowMs - lastMs >= INTERVAL_MS;
    }

    // Both foreground profiles use the same cpuset. Read the live values
    // on each transition so that another controller's changes are repaired
    // without submitting redundant writes on every burst and decay.
    static void reconcileCpuset(Path topMems, Path gui, String targetCpus,
            BiConsumer<Path, String> write) {
        TaskReader reader = new TaskReader();
        Path mems = gui.resolve("mems");
        Path cpus = gui.resolve("cpus");
        String targetNodes = reader.read(topMems);
        if (targetNodes.isEmpty()) targetNodes = "0";
        if (!targetNodes.equals(reader.read(mems))) write.accept(mems, targetNodes + "\n");
        String current = reader.read(cpus);
        if (targetCpus == null) {
            // Initialization outside a profile change preserves a valid
            // background mask. Empty groups must be populated before use.
            if (!current.isEmpty()) return;
            targetCpus = "0-7";
        }
        if (!targetCpus.equals(current)) write.accept(cpus, targetCpus + "\n");
    }

    // Small procfs records report a file size of zero. Reuse scratch
    // space for one sweep. Never cache a PID, a descriptor or its contents
    // between calls. A partial read must not qualify a process for a move.
    static final class TaskReader {
        private byte[] scratch = new byte[512];

        String read(Path path) {
            try (InputStream in = new FileInputStream(path.toFile())) {
                return complete(in);
            } catch (IOException | SecurityException ignored) {
                return ""; // A process may have exited during the scan.
            }
        }

        String complete(InputStream in) throws IOException {
            int used = 0;
            while (true) {
                if (used == scratch.length) {
                    if (used >= 64 * 1024) return "";
                    scratch = Arrays.copyOf(scratch, used * 2);
                }
                int n = in.read(scratch, used, scratch.length - used);
                if (n < 0) break;
                if (n == 0) return "";
                used += n;
            }
            return used == 0 || scratch[used - 1] != '\n' ? ""
                    : new String(scratch, 0, used, StandardCharsets.UTF_8).trim();
        }
    }

    void defer(long nowMs, ScheduledExecutorService executor, Runnable recheck) {
        if (!due(nowMs) || (pending != null && !pending.isDone())
                || executor == null || executor.isShutdown()) {
            return;
        }
        try {
            pending = executor.schedule(recheck, DELAY_MS, TimeUnit.MILLISECONDS);
        } catch (RejectedExecutionException ignored) {
            // Shutdown or a busy scheduler. The next input or watcher can retry.
        }
    }
}
