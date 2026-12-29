package com.lenovo.mojito.extdisplay.helper;

import android.app.ActivityTaskManager;
import android.app.IActivityTaskManager;
import android.hardware.display.DisplayTopology;
import android.hardware.display.IDisplayManager;
import android.util.Log;
import android.view.Display;

import java.util.Map;
import java.util.concurrent.ScheduledExecutorService;
import java.util.concurrent.ScheduledFuture;
import java.util.concurrent.TimeUnit;

/**
 * Controls Android 16 DisplayTopology primary display selection in Extend mode,
 * keeping display relative positions intact and aligning top focus so newly launched
 * apps and pointer/shade follow the chosen primary display.
 */
public final class PrimaryDisplayController {
    private static final String TAG = "MojitoExtPrimary";

    interface PrimaryAppliedListener {
        void onPrimaryApplied(int livePrimaryDisplayId);
    }

    private final ScheduledExecutorService mScheduler;
    private ScheduledFuture<?> mPendingFocusRetry;
    private ScheduledFuture<?> mPendingTopologyRetry;
    private PrimaryAppliedListener mAppliedListener;

    public PrimaryDisplayController(ScheduledExecutorService scheduler) {
        mScheduler = scheduler;
    }

    public synchronized void setPrimaryAppliedListener(PrimaryAppliedListener listener) {
        mAppliedListener = listener;
    }

    public static int computeDesiredPrimary(
            String primaryPref, String mode, int extId, boolean connected) {
        if (connected && extId > 0
                && ("external_only".equals(mode)
                || ("extend".equals(mode) && "external".equals(primaryPref)))) {
            return extId;
        }
        return Display.DEFAULT_DISPLAY;
    }

    public synchronized int getLivePrimaryDisplayId(IDisplayManager dm) {
        if (dm == null) {
            return Display.DEFAULT_DISPLAY;
        }
        try {
            DisplayTopology topo = dm.getDisplayTopology();
            if (topo != null && !topo.isEmpty()) {
                int pid = topo.getPrimaryDisplayId();
                if (pid >= 0) {
                    return pid;
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "Failed reading DisplayTopology", t);
        }
        return Display.DEFAULT_DISPLAY;
    }

    /**
     * Applies desired primary display preference.
     *
     * @param dm          IDisplayManager binder
     * @param primaryPref "internal" or "external"
     * @param mode        "extend" | "mirror" | "external_only" | "disabled"
     * @param extId       Logical external display ID (or <= 0 if disconnected)
     * @param connected   Whether external display is currently connected
     * @param moveFocus   Whether to align WM focus to the target primary display
     * @return Live DisplayTopology mPrimaryDisplayId after applying
     */
    public synchronized int applyPrimary(
            IDisplayManager dm,
            String primaryPref,
            String mode,
            int extId,
            boolean connected,
            boolean moveFocus) {
        return applyPrimaryInternal(dm, primaryPref, mode, extId, connected, moveFocus, 0);
    }

    private synchronized int applyPrimaryInternal(
            IDisplayManager dm,
            String primaryPref,
            String mode,
            int extId,
            boolean connected,
            boolean moveFocus,
            int retryAttempt) {
        cancelPendingFocusRetryLocked();
        cancelPendingTopologyRetryLocked();

        if (dm == null) {
            return Display.DEFAULT_DISPLAY;
        }

        // Target external display as primary in external_only (Display 0 is OFF) and in extend
        // when the user explicitly selected external as primary.
        int desiredTargetId = computeDesiredPrimary(primaryPref, mode, extId, connected);
        int targetId = desiredTargetId;

        try {
            DisplayTopology topo = dm.getDisplayTopology();
            if (topo == null || topo.isEmpty() || topo.getRoot() == null) {
                Log.i(TAG, "DisplayTopology empty; primary remains " + Display.DEFAULT_DISPLAY);
                if (desiredTargetId > Display.DEFAULT_DISPLAY && retryAttempt < 6) {
                    scheduleTopologyRetryLocked(dm, primaryPref, mode, extId, connected, moveFocus,
                            retryAttempt + 1);
                }
                return Display.DEFAULT_DISPLAY;
            }

            Map<Integer, DisplayTopology.TreeNode> nodes = topo.allNodesIdMap();
            if (!nodes.containsKey(targetId)) {
                Log.w(TAG, "Target primary display " + targetId + " not in topology nodes "
                        + nodes.keySet() + " (attempt=" + retryAttempt + "); retrying/fallback");
                if (desiredTargetId > Display.DEFAULT_DISPLAY && retryAttempt < 6) {
                    scheduleTopologyRetryLocked(dm, primaryPref, mode, extId, connected, moveFocus,
                            retryAttempt + 1);
                }
                targetId = nodes.containsKey(Display.DEFAULT_DISPLAY)
                        ? Display.DEFAULT_DISPLAY
                        : topo.getPrimaryDisplayId();
            }

            if (topo.getPrimaryDisplayId() != targetId) {
                DisplayTopology.TreeNode rootCopy = topo.getRoot().copy();
                DisplayTopology updated = new DisplayTopology(rootCopy, targetId);
                dm.setDisplayTopology(updated);
                Log.i(TAG, "Updated DisplayTopology mPrimaryDisplayId: "
                        + topo.getPrimaryDisplayId() + " -> " + targetId
                        + " (pref=" + primaryPref + ", mode=" + mode + ")");
            }

            int livePrimary = getLivePrimaryDisplayId(dm);
            if (moveFocus && connected && livePrimary == targetId
                    && ("extend".equals(mode) || "external_only".equals(mode))) {
                focusDisplaySafe(targetId);
                // Re-apply once after 250ms in case a tap release on the switcher UI (on the
                // other display) momentarily reclaimed top focus right after writing cmd.
                final int retryTarget = targetId;
                mPendingFocusRetry = mScheduler.schedule(() -> {
                    try {
                        if (getLivePrimaryDisplayId(dm) == retryTarget) {
                            focusDisplaySafe(retryTarget);
                        }
                    } catch (Throwable ignored) {
                    }
                }, 250L, TimeUnit.MILLISECONDS);
            }
            return livePrimary;
        } catch (Throwable t) {
            Log.e(TAG, "Failed setting DisplayTopology primary=" + targetId, t);
            return getLivePrimaryDisplayId(dm);
        }
    }

    private void scheduleTopologyRetryLocked(
            IDisplayManager dm,
            String primaryPref,
            String mode,
            int extId,
            boolean connected,
            boolean moveFocus,
            int nextAttempt) {
        mPendingTopologyRetry = mScheduler.schedule(() -> {
            int live = applyPrimaryInternal(
                    dm, primaryPref, mode, extId, connected, moveFocus, nextAttempt);
            PrimaryAppliedListener listener;
            synchronized (this) {
                listener = mAppliedListener;
            }
            if (listener != null) {
                listener.onPrimaryApplied(live);
            }
        }, 200L, TimeUnit.MILLISECONDS);
    }

    public synchronized void resetToDefault(IDisplayManager dm) {
        cancelPendingFocusRetryLocked();
        cancelPendingTopologyRetryLocked();
        if (dm == null) {
            return;
        }
        try {
            DisplayTopology topo = dm.getDisplayTopology();
            if (topo == null || topo.isEmpty() || topo.getRoot() == null) {
                return;
            }
            if (topo.getPrimaryDisplayId() != Display.DEFAULT_DISPLAY
                    && topo.allNodesIdMap().containsKey(Display.DEFAULT_DISPLAY)) {
                DisplayTopology updated = new DisplayTopology(
                        topo.getRoot().copy(), Display.DEFAULT_DISPLAY);
                dm.setDisplayTopology(updated);
                Log.i(TAG, "Reset DisplayTopology mPrimaryDisplayId -> 0");
            }
        } catch (Throwable t) {
            Log.w(TAG, "Failed resetting DisplayTopology primary to 0", t);
        }
    }

    private void cancelPendingFocusRetryLocked() {
        if (mPendingFocusRetry != null) {
            mPendingFocusRetry.cancel(false);
            mPendingFocusRetry = null;
        }
    }

    private void cancelPendingTopologyRetryLocked() {
        if (mPendingTopologyRetry != null) {
            mPendingTopologyRetry.cancel(false);
            mPendingTopologyRetry = null;
        }
    }

    private static void focusDisplaySafe(int displayId) {
        try {
            IActivityTaskManager atm = ActivityTaskManager.getService();
            if (atm != null) {
                atm.focusTopTask(displayId);
                Log.i(TAG, "Aligned WM focusTopTask(" + displayId + ")");
            }
        } catch (Throwable t) {
            Log.w(TAG, "focusTopTask(" + displayId + ") failed", t);
        }
    }
}
