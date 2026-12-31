// SPDX-License-Identifier: Apache-2.0
//
// The Java an Android app built with the Sonore SDK carries: what the C++ side
// cannot reach through JNI on framework classes alone, because the framework
// answers it through CALLBACKS -- objects implementing its interfaces, which
// only Java can make.
//
//  - MIDI. MidiManager hands a device over in onDeviceOpened, and says one was
//    plugged in or out through a DeviceCallback. Each opened device goes to
//    native code, which reads it with AMidi (android_midi.h).
//  - The plugin's page. A WebView's JavaScript reaches the app through an
//    object with @JavascriptInterface methods; navigation is refused by a
//    WebViewClient, which also hears that the page's process has gone, and
//    alert, confirm and prompt are asked by a WebChromeClient. The page
//    is in a window of its own -- over the activity, inside the system bars --
//    because NativeActivity takes the activity window's surface for native
//    drawing, and a view added to that window is never drawn
//    (webview_android.h). Not a PopupWindow: that one goes away for good at
//    Back, at Escape and at a touch beside it.
//
// Compiled by sonore_add_standalone into the APK's classes.dex. Everything is
// static and called from native code on the main thread, except the page's
// post(), which the WebView calls on its own thread.
package com.sonorie.sonore;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.DialogInterface;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.media.midi.MidiDevice;
import android.media.midi.MidiDeviceInfo;
import android.media.midi.MidiManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.ActionMode;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewTreeObserver;
import android.view.WindowManager;
import android.webkit.JavascriptInterface;
import android.webkit.JsPromptResult;
import android.webkit.JsResult;
import android.webkit.RenderProcessGoneDetail;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;

import java.io.ByteArrayInputStream;
import java.util.HashSet;
import java.util.Set;

public final class SonoreBridge {
    private SonoreBridge() {}

    // ── MIDI ────────────────────────────────────────────────────────────────

    /** A device opened: native code takes its output ports from here. */
    static native void midiDeviceOpened(Object device, String name, int id);
    /** A device unplugged. */
    static native void midiDeviceRemoved(int id);

    private static final Set<Integer> opened = new HashSet<>();

    /** Open every device that sends MIDI, now and whenever one is plugged in. */
    public static void startMidi(Activity activity) {
        final MidiManager manager = (MidiManager) activity.getSystemService(Context.MIDI_SERVICE);
        if (manager == null) return;
        final Handler handler = new Handler(Looper.getMainLooper());
        manager.registerDeviceCallback(new MidiManager.DeviceCallback() {
            @Override
            public void onDeviceAdded(MidiDeviceInfo info) {
                open(manager, info, handler);
            }

            @Override
            public void onDeviceRemoved(MidiDeviceInfo info) {
                synchronized (opened) {
                    opened.remove(info.getId());
                }
                midiDeviceRemoved(info.getId());
            }
        }, handler);
        for (MidiDeviceInfo info : manager.getDevices()) open(manager, info, handler);
    }

    private static void open(MidiManager manager, final MidiDeviceInfo info, Handler handler) {
        // An OUTPUT port is one the device sends on: what a keyboard has.
        if (info.getOutputPortCount() < 1) return;
        synchronized (opened) {
            if (!opened.add(info.getId())) return;
        }
        manager.openDevice(info, new MidiManager.OnDeviceOpenedListener() {
            @Override
            public void onDeviceOpened(MidiDevice device) {
                if (device != null) midiDeviceOpened(device, nameOf(info), info.getId());
            }
        }, handler);
    }

    private static String nameOf(MidiDeviceInfo info) {
        Bundle p = info.getProperties();
        String name = p != null ? p.getString(MidiDeviceInfo.PROPERTY_NAME) : null;
        return name != null ? name : "MIDI device";
    }

    // ── The plugin's page ───────────────────────────────────────────────────

    /** A message the page posted, as the JSON the bridge sends. */
    static native void pageMessage(long owner, String json);

    /** The page's process has gone, and its view with it. On the main thread. */
    static native void pageGone(long owner);

    /** What the page's bridge script calls: window.sonoreAndroid.post(json). */
    static final class PageChannel {
        private final long owner;

        PageChannel(long owner) {
            this.owner = owner;
        }

        @JavascriptInterface
        public void post(String json) {
            if (json != null) pageMessage(owner, json);
        }
    }

    /** A file of the page's folder (sonore/ui_assets.h) by its URL path, or
     *  null; and its MIME type. Asked on the WebView's own thread, of a table
     *  compiled into the plugin, which outlives every page. */
    static native byte[] folderFile(long folder, String path);
    static native String folderType(long folder, String path);

    /** The address the page is loaded at; requests under it are answered
     *  from the folder, never from the network. */
    static final String PAGE_HOST = "appassets.sonore.local";

    /** What alert(), confirm() and prompt() in the page ask. A WebView with no
     *  one to ask tells the page no at once. The page waits for the answer; the
     *  app and its sound do not. Not Android's own dialogs, which stay on the
     *  screen when the page they are from has gone. */
    static final class PageDialogs extends WebChromeClient {
        private final Activity activity;
        private AlertDialog open = null;
        private JsResult asked = null;

        PageDialogs(Activity activity) {
            this.activity = activity;
        }

        @Override
        public boolean onJsAlert(WebView v, String url, String message, JsResult result) {
            return ask(message, null, false, result);
        }

        @Override
        public boolean onJsConfirm(WebView v, String url, String message, JsResult result) {
            return ask(message, null, true, result);
        }

        @Override
        public boolean onJsPrompt(WebView v, String url, String message, String text, JsPromptResult result) {
            EditText field = new EditText(activity);
            field.setSingleLine();
            field.setText(text);
            field.selectAll();
            return ask(message, field, true, result);
        }

        // A page with a beforeunload handler that loads itself again.
        @Override
        public boolean onJsBeforeUnload(WebView v, String url, String message, JsResult result) {
            return ask(message, null, true, result);
        }

        private boolean ask(String message, final EditText field, boolean mayRefuse, final JsResult result) {
            close();
            if (activity.isFinishing() || activity.isDestroyed()) {
                result.cancel();
                return true;
            }
            AlertDialog.Builder dialog = new AlertDialog.Builder(activity).setMessage(message);
            dialog.setPositiveButton(android.R.string.ok, new DialogInterface.OnClickListener() {
                @Override
                public void onClick(DialogInterface d, int which) {
                    if (field != null) ((JsPromptResult) result).confirm(field.getText().toString());
                    else result.confirm();
                }
            });
            if (mayRefuse) dialog.setNegativeButton(android.R.string.cancel, null);
            if (field != null) {
                FrameLayout around = new FrameLayout(activity);
                int side = (int) (20 * activity.getResources().getDisplayMetrics().density);
                around.setPadding(side, 0, side, 0);
                around.addView(field);
                dialog.setView(around);
            }
            // However it goes, the page has an answer: one after OK's is ignored.
            dialog.setOnDismissListener(new DialogInterface.OnDismissListener() {
                @Override
                public void onDismiss(DialogInterface d) {
                    result.cancel();
                    if (asked == result) open = null;
                }
            });
            asked = result;
            open = dialog.show();
            return true;
        }

        /** The page goes, and what it asked with it. */
        void close() {
            if (open == null) return;
            asked.cancel();
            open.dismiss();
            open = null;
        }
    }

    /** The page's window: a panel on the activity's. It takes the keyboard, so a
     *  text field in the page gets the soft one, and leaves a touch beside it to
     *  the activity. Back does here what it does in the activity, which does not
     *  hear of it while this has the keyboard. */
    static final class PageWindow extends FrameLayout {
        private final Activity activity;
        private final WindowManager.LayoutParams place;
        private boolean shown = false, closed = false;
        private Object back = null;
        private View anchor = null;
        final PageDialogs dialogs;

        // Woken without a lock screen in between, Android gives the keyboard to
        // the activity's window and leaves it there: the page's text fields took
        // a tap and got no soft keyboard. A window that stops and starts taking
        // the keyboard is looked at again. The two have to reach Android apart.
        private final ViewTreeObserver.OnWindowFocusChangeListener activityFocus =
                new ViewTreeObserver.OnWindowFocusChangeListener() {
            @Override
            public void onWindowFocusChanged(boolean has) {
                if (!has || !shown || hasWindowFocus()) return;
                place.flags |= WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE;
                activity.getWindowManager().updateViewLayout(PageWindow.this, place);
                removeCallbacks(takeFocus);
                postDelayed(takeFocus, 50);
            }
        };
        private final Runnable takeFocus = new Runnable() {
            @Override
            public void run() {
                place.flags &= ~WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE;
                if (shown) activity.getWindowManager().updateViewLayout(PageWindow.this, place);
            }
        };

        PageWindow(Activity activity, int x, int y, int w, int h) {
            super(activity);
            this.activity = activity;
            dialogs = new PageDialogs(activity);
            place = new WindowManager.LayoutParams(w, h, x, y, WindowManager.LayoutParams.TYPE_APPLICATION_PANEL,
                    WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS
                            | WindowManager.LayoutParams.FLAG_SPLIT_TOUCH
                            | WindowManager.LayoutParams.FLAG_HARDWARE_ACCELERATED,
                    PixelFormat.TRANSLUCENT);
            place.gravity = Gravity.TOP | Gravity.LEFT;
            place.softInputMode = WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE;
        }

        /** Once the activity's window is attached, and has a token. */
        void show(View anchor) {
            if (shown || closed || activity.isFinishing() || anchor.getWindowToken() == null) return;
            place.token = anchor.getWindowToken();
            activity.getWindowManager().addView(this, place);
            shown = true;
            this.anchor = anchor;
            anchor.getViewTreeObserver().addOnWindowFocusChangeListener(activityFocus);
        }

        void moveTo(int x, int y, int w, int h) {
            place.x = x;
            place.y = y;
            place.width = w;
            place.height = h;
            if (shown) activity.getWindowManager().updateViewLayout(this, place);
        }

        void close() {
            closed = true;
            dialogs.close();
            removeCallbacks(takeFocus);
            if (anchor != null && anchor.getViewTreeObserver().isAlive())
                anchor.getViewTreeObserver().removeOnWindowFocusChangeListener(activityFocus);
            anchor = null;
            if (shown) activity.getWindowManager().removeViewImmediate(this);
            shown = false;
        }

        void leave() {
            activity.onBackPressed();
        }

        // The toolbar over selected text (Cut, Copy, Paste) is asked for upwards,
        // and it is an activity's window that has one. With no answer from here
        // the page dropped the selection too.
        @Override
        public ActionMode startActionModeForChild(View child, ActionMode.Callback callback, int type) {
            return ((ViewGroup) activity.getWindow().getDecorView()).startActionModeForChild(child, callback, type);
        }

        @Override
        public boolean dispatchKeyEvent(KeyEvent event) {
            if (super.dispatchKeyEvent(event)) return true;
            if (event.getKeyCode() == KeyEvent.KEYCODE_BACK) {
                // One pressed here: the end of a press that closed something
                // over the page comes here too, and is not for the app.
                KeyEvent.DispatcherState keys = getKeyDispatcherState();
                if (keys == null) return true;
                if (event.getAction() == KeyEvent.ACTION_DOWN) {
                    if (event.getRepeatCount() == 0) keys.startTracking(event, this);
                } else if (event.getAction() == KeyEvent.ACTION_UP) {
                    keys.handleUpEvent(event);
                    if (event.isTracking() && !event.isCanceled()) leave();
                }
                return true;
            }
            // Said to be used: some keyboards' maps turn an unused Escape into Back.
            return event.getKeyCode() == KeyEvent.KEYCODE_ESCAPE;
        }

        // Where Android does not send Back as a key any more (an app for Android
        // 16), it is asked for. At the default priority: the soft keyboard asks
        // later, so while it is up Back closes that first.
        @Override
        protected void onAttachedToWindow() {
            super.onAttachedToWindow();
            if (Build.VERSION.SDK_INT >= 33) back = BackCall.add(this);
        }

        @Override
        protected void onDetachedFromWindow() {
            if (Build.VERSION.SDK_INT >= 33 && back != null) BackCall.remove(this, back);
            back = null;
            super.onDetachedFromWindow();
        }
    }

    /** What Android 13 brought, in a class an older one never loads. */
    static final class BackCall implements OnBackInvokedCallback {
        private final PageWindow window;

        private BackCall(PageWindow window) {
            this.window = window;
        }

        @Override
        public void onBackInvoked() {
            window.leave();
        }

        static Object add(PageWindow window) {
            OnBackInvokedDispatcher dispatcher = window.findOnBackInvokedDispatcher();
            if (dispatcher == null) return null;
            BackCall call = new BackCall(window);
            dispatcher.registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT, call);
            return call;
        }

        static void remove(PageWindow window, Object call) {
            OnBackInvokedDispatcher dispatcher = window.findOnBackInvokedDispatcher();
            if (dispatcher != null) dispatcher.unregisterOnBackInvokedCallback((BackCall) call);
        }
    }

    /** The page, over the activity, at x, y, w x h device pixels. The folder
     *  is the plugin's compiled folder, or 0 for a page that is one string. */
    public static WebView createWebView(Activity activity, final long owner, final long folder, String html, int x,
                                        int y, int w, int h) {
        WebView view = new WebView(activity);
        WebSettings settings = view.getSettings();
        settings.setJavaScriptEnabled(true);
        settings.setDomStorageEnabled(true);
        settings.setMediaPlaybackRequiresUserGesture(false);
        // The page stays the page: no link leaves it, no window opens.
        view.setWebViewClient(new WebViewClient() {
            @Override
            public boolean shouldOverrideUrlLoading(WebView v, WebResourceRequest request) {
                return true;
            }

            // Not said to be handled, this ends the app with the page's process.
            // The view cannot be used again: native code makes another.
            @Override
            public boolean onRenderProcessGone(WebView v, RenderProcessGoneDetail detail) {
                destroyWebView(v);
                pageGone(owner);
                return true;
            }

            // The page's own address is the folder: a module, a fetch, an
            // image. A file it does not hold is a 404, never a lookup of a
            // host that does not exist.
            @Override
            public WebResourceResponse shouldInterceptRequest(WebView v, WebResourceRequest request) {
                Uri url = request.getUrl();
                if (url == null || !PAGE_HOST.equals(url.getHost())) return null;
                String path = url.getEncodedPath();
                byte[] body = folder != 0 && path != null ? folderFile(folder, path) : null;
                if (body == null)
                    return new WebResourceResponse("text/plain", "utf-8", 404, "Not Found", null,
                                                   new ByteArrayInputStream(new byte[0]));
                return new WebResourceResponse(folderType(folder, path), null, 200, "OK", null,
                                               new ByteArrayInputStream(body));
            }
        });
        view.setBackgroundColor(Color.BLACK);
        view.setOverScrollMode(View.OVER_SCROLL_NEVER);
        view.addJavascriptInterface(new PageChannel(owner), "sonoreAndroid");
        final PageWindow window = new PageWindow(activity, x, y, w, h);
        window.addView(view, new FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT,
                                                          FrameLayout.LayoutParams.MATCH_PARENT));
        view.setTag(window);
        view.setWebChromeClient(window.dialogs);
        final View anchor = activity.getWindow().getDecorView();
        // Posted, so the activity's window is attached and has a token.
        anchor.post(new Runnable() {
            @Override
            public void run() {
                window.show(anchor);
            }
        });
        view.loadDataWithBaseURL("https://" + PAGE_HOST + "/", html, "text/html", "utf-8", null);
        return view;
    }

    /** Move and size the page, in device pixels. */
    public static void placeWebView(WebView view, int x, int y, int w, int h) {
        Object tag = view.getTag();
        if (tag instanceof PageWindow) ((PageWindow) tag).moveTo(x, y, w, h);
    }

    public static void evaluate(WebView view, String script) {
        view.evaluateJavascript(script, null);
    }

    public static void setVisible(WebView view, boolean visible) {
        view.setVisibility(visible ? View.VISIBLE : View.GONE);
    }

    public static void destroyWebView(WebView view) {
        Object tag = view.getTag();
        if (tag instanceof PageWindow) {
            ((PageWindow) tag).close();
            ((PageWindow) tag).removeView(view);
        }
        view.removeJavascriptInterface("sonoreAndroid");
        view.destroy();
    }
}
