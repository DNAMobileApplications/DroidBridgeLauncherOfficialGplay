/*
 * Copyright (c) 2026 DNA Mobile Applications.
 * All rights reserved.
 */
package ca.dnamobile.droidbridgelauncher.recording;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.graphics.RectF;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.PowerManager;
import android.os.Process;
import android.os.SystemClock;
import android.view.Surface;

import androidx.annotation.NonNull;
import androidx.annotation.Nullable;

import java.util.concurrent.Executor;
import java.util.concurrent.atomic.AtomicBoolean;

import ca.dnamobile.droidbridgelauncher.feature.log.Logging;
import ca.dnamobile.droidbridgelauncher.logs.LauncherLogManager;
import ca.dnamobile.droidbridgelauncher.runtime.MinecraftGLSurface;

/**
 * Paints only Minecraft's render surface into the primary recording encoder.
 *
 * <p>v2: everything heavy now runs on a dedicated "DroidBridgeRecordingPump" thread. v1 did the
 * frame copy, the bitmap upload and the encoder post on GameActivity's main thread 60 times a
 * second. On the TextureView path the main thread is also what puts each game frame on screen
 * and what delivers touch/controller input, so once the device warmed up and those copies got
 * slower the game became unplayable even though Minecraft itself still rendered at full speed.
 *
 * <p>The pump also lowers its own capture rate while Android reports thermal pressure, so the
 * recording gets smoother-than-nothing video instead of the game getting the lag.
 */
public final class PrimaryRecordingFramePump {
    private static final String TAG = "PrimaryRecordingFramePump";
    private static final String LOG_PREFIX = "DroidBridgeRecordingPump: ";
    private static final long STATS_INTERVAL_MS = 30_000L;
    private static final long MODERATE_THERMAL_INTERVAL_MS = 33L; // ~30 fps
    private static final long SEVERE_THERMAL_INTERVAL_MS = 42L;   // ~24 fps
    private static final long SLOW_COPY_NS = 200_000_000L;
    private static final int STALL_STOP_COPIES = 10;

    /**
     * Where the game's frames come from: the Java engine's {@link MinecraftGLSurface}, or the
     * Rust engine's own window. Either way it must hold only the game picture, never DroidBridge's
     * touch controls or other overlays.
     */
    public interface FrameSource {
        boolean isRecordingFrameCaptureReady();

        int getRecordingFrameWidth();

        int getRecordingFrameHeight();

        /**
         * Copies the latest game frame into {@code bitmap} (scaled to the bitmap's size) and calls
         * {@code callback} on {@code callbackHandler}. Returns false when the copy could not even
         * be started.
         */
        boolean requestRecordingFrame(
                @NonNull Bitmap bitmap,
                @NonNull Handler callbackHandler,
                @NonNull MinecraftGLSurface.RecordingFrameCallback callback
        );

        /**
         * True when {@link #requestRecordingFrame} may be called from the pump thread. Sources
         * that touch views or windows directly keep the default and are asked from the main
         * thread; only that cheap request is made there, never the bitmap work.
         */
        default boolean canRequestFrameOffMainThread() {
            return false;
        }
    }

    @NonNull private final FrameSource source;
    @NonNull private final Surface encoderSurface;
    @Nullable private final Context appContext;
    private final int targetWidth;
    private final int targetHeight;
    private final long baseFrameIntervalMs;
    @NonNull private final Handler mainHandler = new Handler(Looper.getMainLooper());
    @NonNull private final Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG | Paint.DITHER_FLAG);
    @NonNull private final AtomicBoolean stopped = new AtomicBoolean(false);
    @NonNull private final AtomicBoolean encoderSurfaceReleased = new AtomicBoolean(false);

    private volatile boolean running;
    private volatile long frameIntervalMs;
    private volatile int thermalStatus = -1;

    @Nullable private HandlerThread pumpThread;
    @Nullable private volatile Handler pumpHandler;
    @Nullable private PowerManager powerManager;
    @Nullable private Object thermalListener;

    // Pump-thread state.
    @NonNull private final Rect sourceRect = new Rect();
    @NonNull private final RectF targetRect = new RectF();
    @Nullable private Bitmap frameBitmap;
    private boolean copyInFlight;
    private long activeRequestToken;
    private long requestSerial;
    private long copyStartedNs;
    private long nextFrameUptimeMs;
    private int consecutiveFailures;

    // Pump-thread statistics, reset every STATS_INTERVAL_MS.
    private long statsWindowStartMs;
    private int statsFramesDrawn;
    private int statsCopyFailures;
    private long statsCopyNsTotal;
    private long statsDrawNsTotal;
    private long statsDrawNsMax;
    private long totalFramesDrawn;
    private int slowCopiesInRow;
    private long lastSlowCopyLogMs;

    private final Runnable frameRunnable = this::requestNextFrame;

    public PrimaryRecordingFramePump(
            @NonNull MinecraftGLSurface source,
            @NonNull Surface encoderSurface,
            int targetWidth,
            int targetHeight,
            int fps
    ) {
        this(new FrameSource() {
            @Override
            public boolean isRecordingFrameCaptureReady() {
                return source.isRecordingFrameCaptureReady();
            }

            @Override
            public int getRecordingFrameWidth() {
                return source.getRecordingFrameWidth();
            }

            @Override
            public int getRecordingFrameHeight() {
                return source.getRecordingFrameHeight();
            }

            @Override
            public boolean requestRecordingFrame(
                    @NonNull Bitmap bitmap,
                    @NonNull Handler callbackHandler,
                    @NonNull MinecraftGLSurface.RecordingFrameCallback callback
            ) {
                return source.requestRecordingFrame(bitmap, callbackHandler, callback);
            }

            @Override
            public boolean canRequestFrameOffMainThread() {
                // MinecraftGLSurface copies through PixelCopy and hops to the main thread on its
                // own for the rare TextureView.getBitmap fallback.
                return true;
            }
        }, encoderSurface, targetWidth, targetHeight, fps, source.getContext());
    }

    public PrimaryRecordingFramePump(
            @NonNull FrameSource source,
            @NonNull Surface encoderSurface,
            int targetWidth,
            int targetHeight,
            int fps
    ) {
        this(source, encoderSurface, targetWidth, targetHeight, fps, null);
    }

    public PrimaryRecordingFramePump(
            @NonNull FrameSource source,
            @NonNull Surface encoderSurface,
            int targetWidth,
            int targetHeight,
            int fps,
            @Nullable Context context
    ) {
        this.source = source;
        this.encoderSurface = encoderSurface;
        this.appContext = context == null ? null : context.getApplicationContext();
        this.targetWidth = Math.max(2, targetWidth);
        this.targetHeight = Math.max(2, targetHeight);
        this.baseFrameIntervalMs = Math.max(8L, Math.round(1000f / Math.max(1, Math.min(120, fps))));
        this.frameIntervalMs = baseFrameIntervalMs;
    }

    /**
     * Starts only when the render surface is actually capture-capable. This lets the recording
     * service fall back to ordinary MediaProjection rather than ever producing a black video.
     * Call from the main thread.
     */
    public boolean start() {
        if (running) return true;
        if (stopped.get()) return false;
        if (!encoderSurface.isValid() || !source.isRecordingFrameCaptureReady()) {
            return false;
        }
        int sourceWidth = source.getRecordingFrameWidth();
        int sourceHeight = source.getRecordingFrameHeight();
        if (sourceWidth <= 1 || sourceHeight <= 1) return false;

        int[] copySize = copySizeFor(sourceWidth, sourceHeight);
        try {
            frameBitmap = Bitmap.createBitmap(copySize[0], copySize[1], Bitmap.Config.ARGB_8888);
        } catch (Throwable throwable) {
            Logging.e(TAG, "Unable to allocate clean recording frame buffer", throwable);
            return false;
        }

        HandlerThread thread = new HandlerThread("DroidBridgeRecordingPump",
                Process.THREAD_PRIORITY_DEFAULT);
        try {
            thread.start();
        } catch (Throwable throwable) {
            Logging.e(TAG, "Unable to start clean recording pump thread", throwable);
            frameBitmap = null;
            return false;
        }
        pumpThread = thread;
        Handler handler = new Handler(thread.getLooper());
        pumpHandler = handler;

        running = true;
        registerThermalListener();
        handler.post(() -> {
            statsWindowStartMs = SystemClock.uptimeMillis();
            nextFrameUptimeMs = statsWindowStartMs;
            requestNextFrame();
        });
        log("started v2 source=" + sourceWidth + "x" + sourceHeight
                + " copy=" + copySize[0] + "x" + copySize[1]
                + " encoder=" + targetWidth + "x" + targetHeight
                + " intervalMs=" + baseFrameIntervalMs
                + " offMainThreadRequests=" + source.canRequestFrameOffMainThread()
                + " thermal=" + thermalLabel(thermalStatus));
        return true;
    }

    /** Safe to call from any thread, any number of times. */
    public void stop() {
        if (!stopped.compareAndSet(false, true)) return;
        running = false;
        unregisterThermalListener();

        Handler handler = pumpHandler;
        HandlerThread thread = pumpThread;
        pumpHandler = null;
        pumpThread = null;

        boolean posted = false;
        if (handler != null) {
            handler.removeCallbacksAndMessages(null);
            posted = handler.post(this::releaseOnPumpThread);
        }
        if (!posted) {
            releaseOnPumpThread();
        }
        if (thread != null) {
            thread.quitSafely();
        }
    }

    private void releaseOnPumpThread() {
        Bitmap bitmap = frameBitmap;
        frameBitmap = null;
        // A PixelCopy may still be writing into it; let the GC free it instead of recycling it
        // underneath the copy.
        if (bitmap != null && !copyInFlight && !bitmap.isRecycled()) {
            bitmap.recycle();
        }
        copyInFlight = false;
        activeRequestToken = 0L;
        if (encoderSurfaceReleased.compareAndSet(false, true)) {
            try {
                encoderSurface.release();
            } catch (Throwable ignored) {
            }
        }
        log("stopped framesDrawn=" + totalFramesDrawn);
    }

    // ---------------------------------------------------------------------------------------
    // Pump thread
    // ---------------------------------------------------------------------------------------

    private void requestNextFrame() {
        Handler handler = pumpHandler;
        if (!running || handler == null || copyInFlight
                || encoderSurfaceReleased.get() || !encoderSurface.isValid()) {
            return;
        }

        int sourceWidth = source.getRecordingFrameWidth();
        int sourceHeight = source.getRecordingFrameHeight();
        if (sourceWidth <= 1 || sourceHeight <= 1) {
            scheduleNextFrame();
            return;
        }

        int[] copySize = copySizeFor(sourceWidth, sourceHeight);
        Bitmap bitmap = frameBitmap;
        if (bitmap == null || bitmap.isRecycled()
                || bitmap.getWidth() != copySize[0] || bitmap.getHeight() != copySize[1]) {
            if (bitmap != null && !bitmap.isRecycled()) bitmap.recycle();
            try {
                bitmap = Bitmap.createBitmap(copySize[0], copySize[1], Bitmap.Config.ARGB_8888);
                frameBitmap = bitmap;
            } catch (Throwable throwable) {
                Logging.e(TAG, "Unable to resize clean recording frame buffer", throwable);
                mainHandler.post(this::stop);
                return;
            }
        }

        final long token = ++requestSerial;
        final Bitmap captureTarget = bitmap;
        activeRequestToken = token;
        copyInFlight = true;
        copyStartedNs = System.nanoTime();

        final MinecraftGLSurface.RecordingFrameCallback callback =
                success -> deliverOnPumpThread(() -> onCopyDone(token, captureTarget, success));

        if (source.canRequestFrameOffMainThread()) {
            boolean accepted;
            try {
                accepted = source.requestRecordingFrame(captureTarget, handler, callback);
            } catch (Throwable throwable) {
                accepted = false;
            }
            if (!accepted) onCopyDone(token, captureTarget, false);
        } else {
            mainHandler.post(() -> {
                Handler current = pumpHandler;
                if (!running || current == null) return;
                boolean accepted;
                try {
                    accepted = source.requestRecordingFrame(captureTarget, current, callback);
                } catch (Throwable throwable) {
                    accepted = false;
                }
                if (!accepted) {
                    deliverOnPumpThread(() -> onCopyDone(token, captureTarget, false));
                }
            });
        }
    }

    private void deliverOnPumpThread(@NonNull Runnable runnable) {
        Handler handler = pumpHandler;
        if (handler == null) return;
        if (Looper.myLooper() == handler.getLooper()) {
            runnable.run();
        } else {
            handler.post(runnable);
        }
    }

    /** Runs on the pump thread. Late or duplicate callbacks for an old request are ignored. */
    private void onCopyDone(long token, @NonNull Bitmap captureTarget, boolean success) {
        if (token != activeRequestToken) return;
        activeRequestToken = 0L;
        copyInFlight = false;
        if (!running) return;

        long copyNs = Math.max(0L, System.nanoTime() - copyStartedNs);
        statsCopyNsTotal += copyNs;
        if (copyNs >= SLOW_COPY_NS) {
            slowCopiesInRow++;
            long now = SystemClock.uptimeMillis();
            if (now - lastSlowCopyLogMs >= 5_000L) {
                lastSlowCopyLogMs = now;
                log(String.format(java.util.Locale.US,
                        "slow copy ms=%.1f inRow=%d success=%b framesDrawn=%d thermal=%s",
                        copyNs / 1_000_000.0, slowCopiesInRow, success, totalFramesDrawn,
                        thermalLabel(thermalStatus)));
            }
            if (slowCopiesInRow == STALL_STOP_COPIES) {
                // The app's RenderThread is jammed (normally because the video encoder stopped
                // taking frames). Every further copy waits behind it, and that same thread
                // draws the game's TextureView, so stop capturing instead of lagging the game.
                log("frame copies stalled for " + slowCopiesInRow
                        + " frames in a row; stopping clean capture to protect the game");
                mainHandler.post(this::stop);
            }
        } else {
            slowCopiesInRow = 0;
        }
        if (success && captureTarget == frameBitmap && !captureTarget.isRecycled()) {
            consecutiveFailures = 0;
            drawFrame(captureTarget);
        } else {
            consecutiveFailures++;
            statsCopyFailures++;
            if (consecutiveFailures == 1 || consecutiveFailures % 30 == 0) {
                Logging.i(TAG, "Minecraft frame copy failed count=" + consecutiveFailures);
            }
        }
        maybeLogStats();
        scheduleNextFrame();
    }

    private void drawFrame(@NonNull Bitmap bitmap) {
        if (encoderSurfaceReleased.get() || !encoderSurface.isValid()) return;
        long drawStartNs = System.nanoTime();
        Canvas canvas = null;
        boolean posted = false;
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
                try {
                    canvas = encoderSurface.lockHardwareCanvas();
                } catch (Throwable ignored) {
                    canvas = null;
                }
            }
            if (canvas == null) canvas = encoderSurface.lockCanvas(null);
            if (canvas == null) return;

            canvas.drawColor(Color.BLACK);
            int bw = bitmap.getWidth();
            int bh = bitmap.getHeight();
            sourceRect.set(0, 0, bw, bh);

            float scale = Math.min(targetWidth / (float) bw, targetHeight / (float) bh);
            float drawWidth = bw * scale;
            float drawHeight = bh * scale;
            float left = (targetWidth - drawWidth) * 0.5f;
            float top = (targetHeight - drawHeight) * 0.5f;
            targetRect.set(left, top, left + drawWidth, top + drawHeight);
            canvas.drawBitmap(bitmap, sourceRect, targetRect, paint);
        } catch (Throwable throwable) {
            consecutiveFailures++;
            if (consecutiveFailures == 1 || consecutiveFailures % 30 == 0) {
                Logging.e(TAG, "Unable to draw clean recording frame", throwable);
            }
        } finally {
            if (canvas != null) {
                try {
                    encoderSurface.unlockCanvasAndPost(canvas);
                    posted = true;
                } catch (Throwable throwable) {
                    Logging.i(TAG, "Unable to queue clean recording frame: " + throwable.getMessage());
                }
            }
        }
        if (posted) {
            long drawNs = Math.max(0L, System.nanoTime() - drawStartNs);
            statsDrawNsTotal += drawNs;
            statsDrawNsMax = Math.max(statsDrawNsMax, drawNs);
            statsFramesDrawn++;
            totalFramesDrawn++;
        }
    }

    private void scheduleNextFrame() {
        Handler handler = pumpHandler;
        if (!running || handler == null) return;
        long now = SystemClock.uptimeMillis();
        nextFrameUptimeMs = Math.max(nextFrameUptimeMs + frameIntervalMs, now + 1L);
        handler.removeCallbacks(frameRunnable);
        handler.postAtTime(frameRunnable, nextFrameUptimeMs);
    }

    private void maybeLogStats() {
        long now = SystemClock.uptimeMillis();
        long elapsed = now - statsWindowStartMs;
        if (elapsed < STATS_INTERVAL_MS) return;
        int attempts = Math.max(1, statsFramesDrawn + statsCopyFailures);
        log(String.format(java.util.Locale.US,
                "stats fps=%.1f drawn=%d copyFails=%d copyMsAvg=%.2f drawMsAvg=%.2f drawMsMax=%.2f"
                        + " intervalMs=%d thermal=%s",
                statsFramesDrawn * 1000f / Math.max(1L, elapsed),
                statsFramesDrawn,
                statsCopyFailures,
                statsCopyNsTotal / 1_000_000.0 / attempts,
                statsDrawNsTotal / 1_000_000.0 / Math.max(1, statsFramesDrawn),
                statsDrawNsMax / 1_000_000.0,
                frameIntervalMs,
                thermalLabel(thermalStatus)));
        statsWindowStartMs = now;
        statsFramesDrawn = 0;
        statsCopyFailures = 0;
        statsCopyNsTotal = 0L;
        statsDrawNsTotal = 0L;
        statsDrawNsMax = 0L;
    }

    // ---------------------------------------------------------------------------------------
    // Sizing and thermal policy
    // ---------------------------------------------------------------------------------------

    /** The game picture fitted inside the encoder size, never upscaled. */
    @NonNull
    private int[] copySizeFor(int sourceWidth, int sourceHeight) {
        float scale = Math.min(1f, Math.min(targetWidth / (float) sourceWidth,
                targetHeight / (float) sourceHeight));
        int width = Math.max(2, Math.round(sourceWidth * scale));
        int height = Math.max(2, Math.round(sourceHeight * scale));
        return new int[]{width, height};
    }

    private void registerThermalListener() {
        if (appContext == null || Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return;
        try {
            PowerManager manager = appContext.getSystemService(PowerManager.class);
            if (manager == null) return;
            powerManager = manager;
            applyThermalStatus(manager.getCurrentThermalStatus());
            Executor executor = command -> {
                Handler handler = pumpHandler;
                if (handler != null) handler.post(command);
            };
            PowerManager.OnThermalStatusChangedListener listener = this::applyThermalStatus;
            manager.addThermalStatusListener(executor, listener);
            thermalListener = listener;
        } catch (Throwable throwable) {
            Logging.i(TAG, "Thermal status unavailable: " + throwable.getMessage());
        }
    }

    private void unregisterThermalListener() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return;
        PowerManager manager = powerManager;
        Object listener = thermalListener;
        powerManager = null;
        thermalListener = null;
        if (manager == null || listener == null) return;
        try {
            manager.removeThermalStatusListener(
                    (PowerManager.OnThermalStatusChangedListener) listener);
        } catch (Throwable ignored) {
        }
    }

    private void applyThermalStatus(int status) {
        int previous = thermalStatus;
        thermalStatus = status;
        long interval = baseFrameIntervalMs;
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            if (status >= PowerManager.THERMAL_STATUS_SEVERE) {
                interval = Math.max(interval, SEVERE_THERMAL_INTERVAL_MS);
            } else if (status >= PowerManager.THERMAL_STATUS_MODERATE) {
                interval = Math.max(interval, MODERATE_THERMAL_INTERVAL_MS);
            }
        }
        long previousInterval = frameIntervalMs;
        frameIntervalMs = interval;
        if (previous != -1 && (previous != status || previousInterval != interval)) {
            log("thermal " + thermalLabel(previous) + " -> " + thermalLabel(status)
                    + " captureIntervalMs " + previousInterval + " -> " + interval);
        }
    }

    @NonNull
    private static String thermalLabel(int status) {
        switch (status) {
            case 0: return "none";
            case 1: return "light";
            case 2: return "moderate";
            case 3: return "severe";
            case 4: return "critical";
            case 5: return "emergency";
            case 6: return "shutdown";
            default: return "unknown";
        }
    }

    private static void log(@NonNull String message) {
        Logging.i(TAG, message);
        try {
            LauncherLogManager.append(LOG_PREFIX + message);
        } catch (Throwable ignored) {
        }
    }
}
