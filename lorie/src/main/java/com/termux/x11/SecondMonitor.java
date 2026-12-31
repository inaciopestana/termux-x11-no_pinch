package com.termux.x11;

import android.annotation.SuppressLint;
import android.app.Activity;
import android.app.ActivityManager;
import android.app.ActivityOptions;
import android.app.Presentation;
import android.content.Context;
import android.content.Intent;
import android.content.res.Configuration;
import android.graphics.Color;
import android.graphics.Matrix;
import android.graphics.Point;
import android.graphics.Rect;
import android.hardware.display.DisplayManager;
import android.os.Build;
import android.os.Bundle;
import android.os.OutcomeReceiver;
import android.os.PowerManager;
import android.os.SystemClock;
import android.util.DisplayMetrics;
import android.util.Log;
import android.util.SparseArray;
import android.view.Display;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.PointerIcon;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;

import androidx.annotation.NonNull;
import androidx.lifecycle.Lifecycle;

import com.termux.x11.input.InputEventSender;
import com.termux.x11.input.InputStub;
import com.termux.x11.input.TouchInputHandler;

import java.util.Objects;

/**
 * Second monitor of the X screen, shown at the external display while the main window stays at the
 * built-in one. X server reports it as a separate RandR output located at the right of the main one,
 * so X applications see a regular extended desktop.
 */
public class SecondMonitor implements DisplayManager.DisplayListener {
    private static final String TAG = "SecondMonitor";
    /** The window is considered to be refused by the system if it was not shown by this time. */
    private static final long WINDOW_TIMEOUT_MS = 4000;
    /**
     * A display can refuse windows for some time after it was connected, i.e. while Samsung DeX is still starting there.
     * The next attempt is made after such a pause, or right after the main window gets focus.
     */
    private static final long[] RETRY_DELAYS_MS = { 1000, 2000, 4000, 8000, 15000, 30000 };
    /**
     * A display takes windows before its own desktop is ready. Samsung DeX puts its home screen above the window that is already
     * there, or closes it. The window is opened again when that happens in the first minute, or right after it was opened.
     */
    private static final long SETTLING_MS = 60000, OPENING_MS = 15000;
    private static final long[] REOPEN_DELAYS_MS = { 1500, 2500, 4000, 6000, 8000, 10000, 15000 };
    /** Window is being resized interactively, X clients should not be bothered with every step. */
    private static final long RESIZE_DELAY_MS = 250;
    /** Bigger displays are given half of their resolution, the picture is scaled by GPU. */
    private static final int MAX_PIXELS = 3440 * 1600;

    /** The controller windows at external display belong to. Only accessed from the main thread. */
    private static SecondMonitor current = null;

    private final MainActivity activity;
    private final DisplayManager displayManager;
    private final TouchInputHandler inputHandler;
    private int targetDisplayId = Display.INVALID_DISPLAY;
    private int dismissedDisplayId = Display.INVALID_DISPLAY;
    private MonitorActivity window;
    private Presentation presentation;
    private MonitorView view;
    private int sentWidth, sentHeight;
    private int failures = 0;
    private boolean retryPending = false;
    /** Sizes of known displays, and the time when they were connected or changed. */
    private final SparseArray<Point> displaySizes = new SparseArray<>();
    private final SparseArray<Long> displayTimes = new SparseArray<>();
    private Point openedSize = new Point();
    private long openedAt = 0;
    private int reopened = 0;
    /** There was input in the window, so it was seen. If it goes away now, the user wanted that. */
    private boolean used = false;
    private final Runnable checkWindow = this::checkWindow;
    private final Runnable windowTimeout = this::onWindowTimeout;
    private final Runnable retry = this::update;
    private final Runnable applySize = this::applySize;

    SecondMonitor(MainActivity activity) {
        this.activity = activity;
        displayManager = (DisplayManager) activity.getSystemService(Context.DISPLAY_SERVICE);
        inputHandler = TouchInputHandler.forSecondMonitor(activity, new InputEventSender(activity, new ShiftedInput()));
        for (Display d : displayManager.getDisplays())
            displaySizes.put(d.getDisplayId(), sizeOf(d));
        displayManager.registerDisplayListener(this, MainActivity.handler);
        current = this;
    }

    void destroy() {
        displayManager.unregisterDisplayListener(this);
        close();
        MainActivity.handler.removeCallbacks(retry);
        MainActivity.handler.removeCallbacks(checkWindow);
        inputHandler.onDestroy();
        if (current == this)
            current = null;
    }

    /** Shows or hides the monitor according to the preferences, connection state and available displays. */
    void update() {
        retryPending = false;
        inputHandler.reloadPreferences(activity.prefs);

        Display target = activity.prefs.secondMonitor.get() && activity.getLorieView().connected() && isAtBuiltInDisplay(activity) ? findDisplay() : null;
        int id = target == null ? Display.INVALID_DISPLAY : target.getDisplayId();

        if (!activity.prefs.secondMonitor.get() || dismissedDisplayId != id)
            dismissedDisplayId = Display.INVALID_DISPLAY; // switching the preference off and on brings it back

        // The monitor stays in the X screen while its window is being opened again
        if (target == null ? targetDisplayId != Display.INVALID_DISPLAY || sentWidth != 0 : id != targetDisplayId && targetDisplayId != Display.INVALID_DISPLAY)
            close();

        if (target == null)
            failures = 0;

        if (target != null && id == targetDisplayId && view != null && sentWidth != 0)
            applySize(); // the scale could be changed in the preferences

        if (target == null || id == targetDisplayId || id == dismissedDisplayId)
            return;

        MainActivity.handler.removeCallbacks(retry);
        targetDisplayId = id;
        used = false;
        openedSize = sizeOf(target);
        openedAt = SystemClock.uptimeMillis();
        Log.i(TAG, "attempt " + (failures + 1) + ", opened again " + reopened + " times, to show second monitor at " + target);
        // Android takes a presentation only at displays made for it, and activities are preferred even there
        boolean canPresent = (target.getFlags() & Display.FLAG_PRESENTATION) != 0;
        if (failures % 2 == 1 && canPresent ? !showPresentation(target) && !startActivity(target)
                : !startActivity(target) && !(canPresent && showPresentation(target)))
            onFailure();
    }

    /** The main window is in front again, it is allowed to start other ones now. */
    void onMainWindowFocused() {
        if (targetDisplayId == Display.INVALID_DISPLAY && failures > 0) {
            failures = 0;
            update();
        } else
            scheduleCheck();
    }

    private void onFailure() {
        targetDisplayId = Display.INVALID_DISPLAY;
        MainActivity.handler.removeCallbacks(retry);
        if (failures < RETRY_DELAYS_MS.length)
            retryPending = MainActivity.handler.postDelayed(retry, RETRY_DELAYS_MS[failures]);
        else
            applySize();
        failures++;
    }

    private static Point sizeOf(Display display) {
        DisplayMetrics metrics = new DisplayMetrics();
        display.getRealMetrics(metrics);
        return new Point(metrics.widthPixels, metrics.heightPixels);
    }

    /** The display was connected or changed a short time ago, its desktop can be still starting. */
    private boolean isSettling() {
        Long time = displayTimes.get(targetDisplayId);
        return time != null && SystemClock.uptimeMillis() - time < SETTLING_MS;
    }

    private void scheduleCheck() {
        if (window == null || used || reopened >= REOPEN_DELAYS_MS.length)
            return;
        MainActivity.handler.removeCallbacks(checkWindow);
        MainActivity.handler.postDelayed(checkWindow, REOPEN_DELAYS_MS[reopened]);
    }

    /** Opens the window again if the desktop of the display was started above it. */
    private void checkWindow() {
        Display display = targetDisplayId == Display.INVALID_DISPLAY ? null : displayManager.getDisplay(targetDisplayId);
        if (window == null || display == null || used || reopened >= REOPEN_DELAYS_MS.length)
            return;

        boolean settling = isSettling(), hidden = window.stopped, changed = settling && !openedSize.equals(sizeOf(display));
        Log.i(TAG, "check of the window: hidden " + hidden + ", display changed " + changed + ", settling " + settling);
        if (!changed && !(hidden && (settling || SystemClock.uptimeMillis() - openedAt < OPENING_MS)))
            return;

        // Only an application with a visible window can open another one. It is checked again when the main one gets focus.
        PowerManager power = (PowerManager) activity.getSystemService(Context.POWER_SERVICE);
        if (!power.isInteractive() || !activity.getLifecycle().getCurrentState().isAtLeast(Lifecycle.State.STARTED))
            return;

        MonitorActivity w = window;
        window = null;
        reopen(700);
        w.finishAndRemoveTask();
    }

    private void reopen(long delay) {
        Log.i(TAG, "the window will be opened again");
        reopened++;
        targetDisplayId = Display.INVALID_DISPLAY;
        MainActivity.handler.removeCallbacks(windowTimeout);
        MainActivity.handler.removeCallbacks(checkWindow);
        MainActivity.handler.removeCallbacks(retry);
        retryPending = MainActivity.handler.postDelayed(retry, delay);
    }

    /** The window was closed by somebody else. */
    private void onWindowDestroyed(boolean movedToBuiltIn) {
        window = null;
        boolean connected = displayManager.getDisplay(targetDisplayId) != null;
        Log.i(TAG, "the window was closed, display is " + (connected ? "connected" : "gone") + (movedToBuiltIn ? ", moved to the built-in one" : "") + (used ? ", was used" : ""));
        if (connected && (movedToBuiltIn || isSettling() && !used) && reopened < REOPEN_DELAYS_MS.length)
            reopen(REOPEN_DELAYS_MS[reopened]);
        else
            onWindowClosed(connected && !movedToBuiltIn);
    }

    /** The X server knows nothing about monitors after reconnecting. */
    void onConnected() {
        sentWidth = sentHeight = 0;
        update();
        applySize();
    }

    private static boolean isAtBuiltInDisplay(Activity activity) {
        Display display = activity.getWindowManager().getDefaultDisplay();
        return display == null || display.getDisplayId() == Display.DEFAULT_DISPLAY;
    }

    private Display findDisplay() {
        Display fallback = null;
        for (Display d : displayManager.getDisplays()) {
            boolean isPrivate = (d.getFlags() & Display.FLAG_PRIVATE) != 0;
            Log.d(TAG, "display " + d.getDisplayId() + " \"" + d.getName() + "\" flags 0x" + Integer.toHexString(d.getFlags()) + " state " + d.getState());
            if (d.getDisplayId() == Display.DEFAULT_DISPLAY || isPrivate || d.getState() == Display.STATE_OFF)
                continue;
            if ((d.getFlags() & Display.FLAG_PRESENTATION) != 0)
                return d;
            if (fallback == null)
                fallback = d;
        }
        return fallback;
    }

    private boolean startActivity(Display display) {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.O)
            return false;

        try {
            Intent intent = new Intent(activity, MonitorActivity.class)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK | Intent.FLAG_ACTIVITY_NO_ANIMATION);
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                ActivityManager am = (ActivityManager) activity.getSystemService(Context.ACTIVITY_SERVICE);
                if (!am.isActivityStartAllowedOnDisplay(activity, display.getDisplayId(), intent)) {
                    Log.i(TAG, "activities are not allowed at this display");
                    return false;
                }
            }
            ActivityOptions options = ActivityOptions.makeBasic();
            options.setLaunchDisplayId(display.getDisplayId());
            // Every other time it is a regular window, if the desktop of the display does not show a full screen one
            if ((reopened + failures) % 2 == 0) {
                // Desktops with freeform windows ignore the request for a full screen one, but take its size. For Samsung DeX it is an empty one.
                if ("samsung".equalsIgnoreCase(Build.MANUFACTURER))
                    options.setLaunchBounds(new Rect(0, 0, 0, 0));
                else
                    options.setLaunchBounds(new Rect(0, 0, openedSize.x, openedSize.y));
                MainActivity.setLaunchFullscreen(options);
            }
            activity.startActivity(intent, options.toBundle());
            MainActivity.handler.removeCallbacks(windowTimeout);
            MainActivity.handler.postDelayed(windowTimeout, WINDOW_TIMEOUT_MS);
            return true;
        } catch (Exception e) {
            Log.e(TAG, "Failed to start activity at external display", e);
            return false;
        }
    }

    private void onWindowTimeout() {
        if (window == null && presentation == null && targetDisplayId != Display.INVALID_DISPLAY) {
            Log.i(TAG, "the window was not shown at external display");
            onFailure();
        }
    }

    private boolean showPresentation(Display display) {
        try {
            Presentation p = new MonitorPresentation(activity, display);
            p.setOnDismissListener(dialog -> {
                if (presentation == dialog) {
                    presentation = null;
                    onWindowClosed(true);
                }
            });
            presentation = p;
            p.show();
            return true;
        } catch (Exception e) {
            Log.e(TAG, "Failed to show presentation at external display", e);
            presentation = null;
            return false;
        }
    }

    /** Closes the window at external display, the X screen shrinks back to the main monitor. */
    private void close() {
        MonitorActivity w = window;
        Presentation p = presentation;
        window = null;
        presentation = null;
        targetDisplayId = Display.INVALID_DISPLAY;
        MainActivity.handler.removeCallbacks(windowTimeout);
        MainActivity.handler.removeCallbacks(checkWindow);
        MainActivity.handler.removeCallbacks(retry);
        retryPending = false;
        reopened = 0;
        if (w != null)
            w.finishAndRemoveTask();
        if (p != null)
            p.dismiss();
        applySize();
    }

    /** The window is gone, either because of the user or because the system closed it. */
    private void onWindowClosed(boolean byUser) {
        if (byUser)
            dismissedDisplayId = targetDisplayId;
        targetDisplayId = Display.INVALID_DISPLAY;
        applySize();
    }

    private void attachView(MonitorView v) {
        view = v;
        MainActivity.handler.removeCallbacks(applySize);
        // There is nothing to wait for if the monitor is being plugged
        MainActivity.handler.postDelayed(applySize, sentWidth == 0 ? 0 : RESIZE_DELAY_MS);
    }

    private void detachView(MonitorView v) {
        if (view == v)
            view = null;
    }

    private void applySize() {
        MainActivity.handler.removeCallbacks(applySize);
        boolean shown = targetDisplayId != Display.INVALID_DISPLAY && view != null && view.width > 0 && view.height > 0;
        if (!shown && targetDisplayId != Display.INVALID_DISPLAY)
            return; // Its surface is being recreated, do not make X clients leave the monitor

        int width = shown ? view.width : 0, height = shown ? view.height : 0;
        if (width * height > MAX_PIXELS) {
            width /= 2;
            height /= 2;
        }
        if (shown) {
            float factor = LorieView.externalFactor(activity.prefs, width, height);
            width = Math.round(width * factor);
            height = Math.round(height * factor);
        }
        if (width != 1366 || height != 768)
            width -= width % 8; // Horizontal granularity of X server modes
        if (width != sentWidth || height != sentHeight) {
            Display display = shown ? view.getDisplay() : null;
            Log.i(TAG, "second monitor is " + width + "x" + height);
            activity.getLorieView().sendSecondMonitorChange(width, height,
                    display == null ? 60 : Math.round(display.getRefreshRate()), "external");
            sentWidth = width;
            sentHeight = height;
        }
        if (shown)
            updateInputTransform();
    }

    private void updateInputTransform() {
        if (sentWidth == 0 || view == null || view.width == 0)
            return;
        Matrix m = new Matrix();
        m.postScale((float) sentWidth / view.width, (float) sentHeight / view.height);
        inputHandler.handleInputTransformChanged(sentWidth, sentHeight, m);
    }

    /** Remembers the size of the display, returns true if it is a new one or the size is not the same any more. */
    private boolean noteDisplay(int displayId) {
        Display display = displayManager.getDisplay(displayId);
        Point size = display == null ? null : sizeOf(display);
        if (size == null || size.equals(displaySizes.get(displayId)))
            return false;
        Log.i(TAG, "display " + displayId + " is " + size.x + "x" + size.y);
        displaySizes.put(displayId, size);
        displayTimes.put(displayId, SystemClock.uptimeMillis());
        return true;
    }

    @Override public void onDisplayAdded(int displayId) {
        noteDisplay(displayId);
        update();
    }

    @Override public void onDisplayRemoved(int displayId) {
        Log.i(TAG, "display " + displayId + " is gone");
        displaySizes.remove(displayId);
        displayTimes.remove(displayId);
        if (displayId == dismissedDisplayId)
            dismissedDisplayId = Display.INVALID_DISPLAY;
        update();
    }

    @Override public void onDisplayChanged(int displayId) {
        if (displayId != Display.DEFAULT_DISPLAY && noteDisplay(displayId) && displayId == targetDisplayId)
            scheduleCheck();
        // Samsung DeX turns displays on some time after they were added. This is reported very often, so attempts are limited.
        if (displayId != Display.DEFAULT_DISPLAY && targetDisplayId == Display.INVALID_DISPLAY && !retryPending && failures < RETRY_DELAYS_MS.length)
            update();
    }

    /** Absolute coordinates of the second monitor are shifted by the width of the main one. */
    private class ShiftedInput implements InputStub {
        private final LorieView main = activity.getLorieView();

        @Override public void sendMouseEvent(float x, float y, int button, boolean down, boolean relative) {
            // Coordinates of button events are not used by X server
            main.sendMouseEvent(relative || button != BUTTON_UNDEFINED ? x : x + main.getScreenWidth(), y, button, down, relative);
        }

        @Override public void sendMouseWheelEvent(float deltaX, float deltaY) {
            main.sendMouseWheelEvent(deltaX, deltaY);
        }

        @Override public boolean sendKeyEvent(int scanCode, int keyCode, boolean keyDown) {
            return main.sendKeyEvent(scanCode, keyCode, keyDown);
        }

        @Override public void sendTextEvent(byte[] utf8Bytes) {
            main.sendTextEvent(utf8Bytes);
        }

        @Override public void sendTouchEvent(int action, int pointerId, int x, int y) {
            main.sendTouchEvent(action, pointerId, x + main.getScreenWidth(), y);
        }

        @Override public void sendStylusEvent(float x, float y, int pressure, int tiltX, int tiltY, int orientation, int buttons, boolean eraser, boolean mouseMode) {
            main.sendStylusEvent(x + main.getScreenWidth(), y, pressure, tiltX, tiltY, orientation, buttons, eraser, mouseMode);
        }

        @Override public void sendLockKeysState(int state) {
            main.sendLockKeysState(state);
        }
    }

    /** Surface the part of the X screen is drawn to. */
    @SuppressLint("ViewConstructor")
    private static class MonitorView extends SurfaceView implements SurfaceHolder.Callback {
        private final SecondMonitor owner;
        int width, height;

        MonitorView(Context context, SecondMonitor owner) {
            super(context);
            this.owner = owner;
            getHolder().addCallback(this);
            setFocusable(true);
            setFocusableInTouchMode(true);
            setPointerIcon(PointerIcon.getSystemIcon(context, PointerIcon.TYPE_NULL)); // X server draws its own
            setOnTouchListener((v, e) -> {
                if (e.getAction() == MotionEvent.ACTION_DOWN)
                    requestUnbufferedDispatch(e);
                return handle(e);
            });
            setOnHoverListener((v, e) -> handle(e));
            setOnGenericMotionListener((v, e) -> handle(e));
        }

        private boolean handle(MotionEvent e) {
            LorieView.markUserActivity();
            owner.used = true;
            return owner.inputHandler.handleTouchEvent(this, this, e);
        }

        @Override public void surfaceCreated(@NonNull SurfaceHolder holder) {}

        @Override public void surfaceChanged(@NonNull SurfaceHolder holder, int format, int w, int h) {
            width = w;
            height = h;
            owner.setSurface(holder.getSurface());
            owner.attachView(this);
        }

        @Override public void surfaceDestroyed(@NonNull SurfaceHolder holder) {
            if (owner.view == this || owner.view == null)
                owner.setSurface(null);
            owner.detachView(this);
        }
    }

    private void setSurface(Surface surface) {
        activity.getLorieView().setSecondSurface(surface);
    }

    private static void setUpWindow(Window window, View view) {
        window.setBackgroundDrawableResource(android.R.color.black);
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            WindowManager.LayoutParams attributes = window.getAttributes();
            attributes.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            window.setAttributes(attributes);
        }
        view.setBackgroundColor(Color.TRANSPARENT);
        view.requestFocus();
        hideSystemBars(window);
    }

    private static void hideSystemBars(Window window) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false);
            WindowInsetsController controller = window.getInsetsController();
            if (controller != null) {
                controller.hide(WindowInsets.Type.systemBars());
                controller.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            }
        } else
            window.getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
    }

    /** Window at the external display. */
    public static class MonitorActivity extends Activity {
        private SecondMonitor owner;
        private int fullscreenAttempts = 0;
        private boolean stopped = false;

        @Override
        protected void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            owner = current;
            if (owner == null || owner.targetDisplayId == Display.INVALID_DISPLAY || owner.presentation != null || isAtBuiltInDisplay(this)) {
                Log.i(TAG, "there is nothing to show in this window");
                owner = null;
                finishAndRemoveTask();
                return;
            }

            owner.window = this;
            owner.failures = 0;
            requestWindowFeature(Window.FEATURE_NO_TITLE);
            MonitorView view = new MonitorView(this, owner);
            setContentView(view);
            setUpWindow(getWindow(), view);
        }

        private void setStopped(boolean value) {
            stopped = value;
            if (owner == null || owner.window != this)
                return;
            Log.i(TAG, "the window is " + (value ? "hidden" : "shown") + (isInMultiWindowMode() ? ", not in full screen" : ""));
            if (!isFinishing())
                owner.scheduleCheck(); // also when it is shown: the display could change since the window was requested
        }

        @Override
        protected void onStart() {
            super.onStart();
            setStopped(false);
        }

        @Override
        protected void onStop() {
            super.onStop();
            setStopped(true);
        }

        @Override
        public void onWindowFocusChanged(boolean hasFocus) {
            super.onWindowFocusChanged(hasFocus);
            if (hasFocus) {
                hideSystemBars(getWindow());
                requestFullscreen();
            }
        }

        /** Samsung DeX and Android desktops open every activity as a window with a title bar. */
        private void requestFullscreen() {
            // Only once, the user can make a window of it later
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.UPSIDE_DOWN_CAKE || owner == null || fullscreenAttempts >= 3 || !isInMultiWindowMode())
                return;

            fullscreenAttempts++;
            requestFullscreenMode(FULLSCREEN_MODE_REQUEST_ENTER, new OutcomeReceiver<>() {
                @Override public void onResult(Void result) {
                    Log.i(TAG, "full screen is granted");
                    fullscreenAttempts = 3;
                }

                @Override public void onError(@NonNull Throwable e) {
                    Log.i(TAG, "full screen is refused: " + e);
                    MainActivity.handler.postDelayed(() -> {
                        if (hasWindowFocus() && !isDestroyed())
                            requestFullscreen();
                    }, 1500);
                }
            });
        }

        @Override
        public void onConfigurationChanged(@NonNull Configuration newConfig) {
            super.onConfigurationChanged(newConfig);
            // The system moves windows of a removed display to the built-in one
            if (isAtBuiltInDisplay(this))
                finishAndRemoveTask();
        }

        @Override
        public boolean dispatchKeyEvent(KeyEvent event) {
            return owner != null && owner.activity.handleKey(event) || super.dispatchKeyEvent(event);
        }

        @SuppressLint("MissingSuperCall")
        @Override
        public void onBackPressed() {}

        @Override
        protected void onDestroy() {
            super.onDestroy();
            if (owner != null && owner.window == this) {
                if (isChangingConfigurations())
                    owner.window = null; // The next one is being created now
                else
                    owner.onWindowDestroyed(isAtBuiltInDisplay(this));
            }
        }
    }

    /** Used when the system does not allow activities at the external display, i.e. when it mirrors the built-in one. */
    private class MonitorPresentation extends Presentation {
        MonitorPresentation(Context context, Display display) {
            super(context, display, android.R.style.Theme_Black_NoTitleBar_Fullscreen);
        }

        @Override
        protected void onCreate(Bundle savedInstanceState) {
            super.onCreate(savedInstanceState);
            MonitorView view = new MonitorView(getContext(), SecondMonitor.this);
            setContentView(view);
            setUpWindow(Objects.requireNonNull(getWindow()), view);
            setCancelable(false);
        }

        @Override
        public boolean dispatchKeyEvent(@NonNull KeyEvent event) {
            return activity.handleKey(event) || super.dispatchKeyEvent(event);
        }
    }
}
