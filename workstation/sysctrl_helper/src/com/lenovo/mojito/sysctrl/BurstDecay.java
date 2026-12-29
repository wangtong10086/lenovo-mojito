// SPDX-License-Identifier: Apache-2.0
package com.lenovo.mojito.sysctrl;

import java.util.concurrent.RejectedExecutionException;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;
import java.util.function.LongSupplier;

/** One current deadline for a Linux foreground burst, under the performance lock. */
final class BurstDecay {
    private final Object lock;
    private final LongSupplier now;
    private final Runnable restore;
    private Alarm pending;
    private long deadline;

    BurstDecay(Object lock, LongSupplier now, Runnable restore) {
        this.lock = lock;
        this.now = now;
        this.restore = restore;
    }

    void cancel() {
        synchronized (lock) {
            if (pending == null) return;
            pending.future.cancel(false);
            pending = null;
        }
    }

    void arm(ScheduledExecutorService executor, long durationMs) {
        synchronized (lock) {
            deadline = now.getAsLong() + durationMs;
            // Continuous input extends the same burst. Let the earlier
            // alarm recheck once, without a new timer for every input ping.
            if (pending != null && pending.executor == executor && !executor.isShutdown()
                    && !pending.future.isDone() && pending.due <= deadline) return;
            cancel();
            schedule(executor, durationMs);
        }
    }

    private void schedule(ScheduledExecutorService executor, long delayMs) {
        if (executor != null && !executor.isShutdown()) {
            Alarm alarm = new Alarm(executor, deadline);
            try {
                alarm.future = executor.schedule(alarm, delayMs, TimeUnit.MILLISECONDS);
                pending = alarm;
                return;
            } catch (RejectedExecutionException ignored) {
                // Shutdown can race the check. Never strand a boosted profile.
            }
        }
        restore.run();
    }

    private final class Alarm implements Runnable {
        final ScheduledExecutorService executor;
        final long due;
        ScheduledFuture<?> future;

        Alarm(ScheduledExecutorService executor, long due) {
            this.executor = executor;
            this.due = due;
        }

        @Override public void run() {
            synchronized (lock) {
                // cancel(false) cannot stop an alarm already waiting here.
                if (pending != this) return;
                pending = null;
                long remaining = deadline - now.getAsLong();
                if (remaining > 0) schedule(executor, remaining);
                else restore.run();
            }
        }
    }
}
