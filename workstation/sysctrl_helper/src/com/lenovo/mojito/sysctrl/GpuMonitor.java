// SPDX-License-Identifier: Apache-2.0
package com.lenovo.mojito.sysctrl;

import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.system.Os;
import android.util.Log;

import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.concurrent.Semaphore;

/** A bounded, connection-scoped KGSL profiling switch for the Linux desktop. */
public final class GpuMonitor {
    private static final String TAG = "MojitoGpuMonitor";
    private static final String SOCKET = "/mnt/linux_ipc/gpu-monitor.sock";
    private static final Path SWITCH = Path.of("/sys/class/kgsl/kgsl-3d0/perfcounter");
    private final Semaphore slots = new Semaphore(4);
    private int users;
    private boolean changed;

    private void write(boolean enabled) throws IOException {
        try (FileOutputStream stream = new FileOutputStream(SWITCH.toFile())) {
            stream.write(enabled ? '1' : '0');
        }
    }

    private synchronized void acquire() throws IOException {
        if (users == 0 && Files.readString(SWITCH).trim().equals("0")) {
            write(true);
            changed = true;
        }
        users++;
    }

    private synchronized void release() {
        if (--users == 0) restore();
    }

    private synchronized void restore() {
        if (!changed) return;
        try {
            write(false);
            changed = false;
        } catch (IOException e) {
            Log.e(TAG, "Could not restore KGSL counters", e);
        }
    }

    private void handle(LocalSocket client) {
        boolean acquired = false;
        try (client) {
            int uid = client.getPeerCredentials().getUid();
            if (uid != 1000 && uid != 0) return;
            client.setSoTimeout(10000);
            while (client.getInputStream().read() == 'G') {
                if (!acquired) {
                    acquire();
                    acquired = true;
                }
            }
        } catch (IOException e) {
            if (!acquired) Log.w(TAG, "Counter session unavailable", e);
        } finally {
            if (acquired) release();
            slots.release();
        }
    }

    private void listen() {
        try (LocalSocket bound = new LocalSocket(LocalSocket.SOCKET_STREAM)) {
            Files.deleteIfExists(Path.of(SOCKET));
            bound.bind(new LocalSocketAddress(SOCKET, LocalSocketAddress.Namespace.FILESYSTEM));
            // Linux droid's primary group is users (100). No unrestricted RPCs.
            Os.chown(SOCKET, 0, 100);
            Os.chmod(SOCKET, 0660);
            LocalServerSocket server = new LocalServerSocket(bound.getFileDescriptor());
            while (true) {
                LocalSocket client = server.accept();
                if (slots.tryAcquire()) {
                    new Thread(() -> handle(client), "kgsl-monitor").start();
                } else {
                    client.close();
                }
            }
        } catch (Exception e) {
            Log.w(TAG, "GPU telemetry unavailable", e);
        }
    }

    static void start() {
        GpuMonitor service = new GpuMonitor();
        Runtime.getRuntime().addShutdownHook(new Thread(service::restore, "kgsl-restore"));
        new Thread(service::listen, "kgsl-listen").start();
    }
}
