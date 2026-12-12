package com.deepline.cli_anything;

import android.app.Activity;
import android.app.Application;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Rect;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.accessibility.AccessibilityNodeProvider;
import android.webkit.ValueCallback;
import android.webkit.WebView;
import android.widget.Checkable;
import android.widget.EditText;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.InputStreamReader;
import java.io.OutputStreamWriter;
import java.io.PrintWriter;
import java.lang.ref.WeakReference;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationHandler;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.lang.reflect.Proxy;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

import android.os.Build;

public class CliAnythingEngine {
    private static final String TAG = "CliAnything";
    private static final String VERSION = "3.2.0";
    private static final String BACKEND = "zygisk-inmemory-dex";

    private static final AtomicBoolean sArmed = new AtomicBoolean(false);
    private static volatile CliAnythingEngine sInstance;

    private volatile Application mApp;
    private volatile WeakReference<Activity> mTopActivity = new WeakReference<>(null);
    private volatile String mPkgName = "";
    private volatile long mStartMs = System.currentTimeMillis();
    private volatile List<WeakReference<View>> mLastViewRefs = new ArrayList<>();
    private volatile List<VirtualRef> mLastSemRefs = new ArrayList<>();

    private static final class VirtualRef {
        final WeakReference<View> hostView;
        final int virtualId;
        final String text;
        final String desc;
        final String hint;
        final boolean clickable;
        final boolean editable;
        final int[] bounds;

        VirtualRef(View host, int vid, String text, String desc, String hint, boolean clickable, boolean editable, int[] bounds) {
            this.hostView = new WeakReference<>(host);
            this.virtualId = vid;
            this.text = text;
            this.desc = desc;
            this.hint = hint;
            this.clickable = clickable;
            this.editable = editable;
            this.bounds = bounds;
        }
    }

    private CliAnythingEngine(String pkgName) {
        this.mPkgName = pkgName;
        this.mStartMs = System.currentTimeMillis();
    }

    /**
     * Entry point called via JNI from Zygisk postAppSpecialize() after loading engine.dex
     * through InMemoryDexClassLoader. Spawns a pure-Java daemon thread so the native .so
     * can immediately self-dlclose with zero memory footprint.
     */
    public static void arm(final String pkgName) {
        if (pkgName == null || pkgName.isEmpty()) return;
        if (!sArmed.compareAndSet(false, true)) return;
        final CliAnythingEngine engine = new CliAnythingEngine(pkgName);
        sInstance = engine;

        Thread watcher = new Thread(() -> engine.waitAndAttach(), "Binder:io_init");
        watcher.setDaemon(true);
        watcher.start();
    }

    private void waitAndAttach() {
        try {
            Class<?> atClass = Class.forName("android.app.ActivityThread");
            Method currentApp = atClass.getDeclaredMethod("currentApplication");
            currentApp.setAccessible(true);

            Application app = null;
            for (int i = 0; i < 600; i++) {
                Object obj = currentApp.invoke(null);
                if (obj instanceof Application) {
                    app = (Application) obj;
                    break;
                }
                Thread.sleep(25);
            }
            if (app == null) {
                Log.w(TAG, "Timed out waiting for Application in " + mPkgName);
                return;
            }
            attachToApplication(app);
        } catch (Throwable t) {
            Log.e(TAG, "waitAndAttach failed for " + mPkgName, t);
        }
    }

    private static String safeProcessName() {
        try {
            if (Build.VERSION.SDK_INT >= 28) {
                return Application.getProcessName();
            }
            Class<?> atClass = Class.forName("android.app.ActivityThread");
            Method m = atClass.getDeclaredMethod("currentProcessName");
            m.setAccessible(true);
            Object r = m.invoke(null);
            return r != null ? r.toString() : null;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private Activity probeActivityThread() {
        try {
            Class<?> atClass = Class.forName("android.app.ActivityThread");
            Method curAt = atClass.getDeclaredMethod("currentActivityThread");
            curAt.setAccessible(true);
            Object at = curAt.invoke(null);
            if (at == null) return null;
            Field fActs = atClass.getDeclaredField("mActivities");
            fActs.setAccessible(true);
            Object mapObj = fActs.get(at);
            if (!(mapObj instanceof Map)) return null;
            Activity fallback = null;
            for (Object rec : ((Map<?, ?>) mapObj).values()) {
                if (rec == null) continue;
                Field fAct = rec.getClass().getDeclaredField("activity");
                fAct.setAccessible(true);
                Object actObj = fAct.get(rec);
                if (!(actObj instanceof Activity)) continue;
                Activity act = (Activity) actObj;
                if (act.isFinishing() || act.isDestroyed()) continue;
                boolean paused = false;
                try {
                    Field fPaused = rec.getClass().getDeclaredField("paused");
                    fPaused.setAccessible(true);
                    paused = fPaused.getBoolean(rec);
                } catch (Throwable ignored) {}
                if (!paused) {
                    mTopActivity = new WeakReference<>(act);
                    return act;
                }
                fallback = act;
            }
            if (fallback != null) {
                mTopActivity = new WeakReference<>(fallback);
            }
            return fallback;
        } catch (Throwable ignored) {
            return null;
        }
    }

    private Activity resolveTopActivity() {
        Activity a = mTopActivity.get();
        if (a != null && !a.isFinishing() && !a.isDestroyed()) {
            return a;
        }
        return probeActivityThread();
    }

    private void attachToApplication(Application app) {
        String procName = safeProcessName();
        if (procName != null && !procName.equals(mPkgName)) {
            Log.i(TAG, "Skip non-main process: " + procName);
            return;
        }
        mApp = app;
        probeActivityThread();
        app.registerActivityLifecycleCallbacks(new Application.ActivityLifecycleCallbacks() {
            @Override public void onActivityCreated(Activity a, Bundle b) { mTopActivity = new WeakReference<>(a); }
            @Override public void onActivityStarted(Activity a) { mTopActivity = new WeakReference<>(a); }
            @Override public void onActivityResumed(Activity a) { mTopActivity = new WeakReference<>(a); }
            @Override public void onActivityPaused(Activity a) {}
            @Override public void onActivityStopped(Activity a) {}
            @Override public void onActivitySaveInstanceState(Activity a, Bundle b) {}
            @Override public void onActivityDestroyed(Activity a) {
                Activity cur = mTopActivity.get();
                if (cur == a) mTopActivity = new WeakReference<>(null);
            }
        });
        startBridgeServer(mPkgName);
    }

    private void startBridgeServer(String pkg) {
        String sockName = "cli_anything." + pkg;
        Thread t = new Thread(() -> {
            LocalServerSocket server = null;
            try {
                server = new LocalServerSocket(sockName);
                Log.i(TAG, "Bridge v" + VERSION + " listening on @" + sockName + " (pid=" + Process.myPid() + ")");
                while (!Thread.currentThread().isInterrupted()) {
                    LocalSocket client = server.accept();
                    handleClient(client);
                }
            } catch (Throwable e) {
                Log.e(TAG, "Bridge server stopped on @" + sockName, e);
            } finally {
                if (server != null) {
                    try { server.close(); } catch (Throwable ignored) {}
                }
            }
        }, "AsyncTask #io");
        t.setDaemon(true);
        t.start();
    }

    private void handleClient(LocalSocket client) {
        try (LocalSocket s = client;
             BufferedReader br = new BufferedReader(new InputStreamReader(s.getInputStream(), StandardCharsets.UTF_8));
             PrintWriter pw = new PrintWriter(new OutputStreamWriter(s.getOutputStream(), StandardCharsets.UTF_8), true)) {
            String line = br.readLine();
            if (line == null || line.trim().isEmpty()) return;
            long t0 = System.nanoTime();
            JSONObject resp;
            try {
                JSONObject req = new JSONObject(line);
                resp = dispatch(req);
            } catch (Throwable e) {
                resp = new JSONObject();
                resp.put("ok", false);
                resp.put("error", e.getClass().getSimpleName() + ": " + e.getMessage());
            }
            resp.put("execMs", Math.round((System.nanoTime() - t0) / 100000.0) / 10.0);
            pw.println(resp.toString());
        } catch (Throwable e) {
            Log.w(TAG, "Client error: " + e.getMessage());
        }
    }

    private interface UiTask<T> {
        T run() throws Exception;
    }

    private <T> T runOnUi(UiTask<T> task) throws Exception {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            return task.run();
        }
        CountDownLatch latch = new CountDownLatch(1);
        AtomicReference<T> result = new AtomicReference<>();
        AtomicReference<Throwable> err = new AtomicReference<>();
        new Handler(Looper.getMainLooper()).post(() -> {
            try {
                result.set(task.run());
            } catch (Throwable t) {
                err.set(t);
            } finally {
                latch.countDown();
            }
        });
        if (!latch.await(6, TimeUnit.SECONDS)) {
            throw new RuntimeException("UI thread dispatch timed out (6s)");
        }
        if (err.get() != null) {
            Throwable th = err.get();
            if (th instanceof Exception) throw (Exception) th;
            throw new RuntimeException(th);
        }
        return result.get();
    }

    private JSONObject dispatch(JSONObject req) throws Exception {
        String cmd = req.optString("cmd", "status");
        switch (cmd) {
            case "ping":
            case "status":
                return cmdStatus();
            case "tree":
                return cmdTree(req.optBoolean("all", false), req.optString("filter", ""));
            case "semantics":
                return cmdSemantics(req.optString("filter", ""), req.optBoolean("wake", true));
            case "click":
                return cmdClick(req);
            case "long-click":
                return cmdLongClick(req);
            case "type":
                return cmdType(req);
            case "scroll":
                return cmdScroll(req);
            case "swipe":
                return cmdSwipe(req);
            case "web-list":
                return cmdWebList();
            case "web-eval":
                return cmdWebEval(req.optInt("index", 0), req.optString("js", ""));
            case "web-dom":
                return cmdWebDom(req.optInt("index", 0), req.optString("filter", ""));
            case "web-click":
                return cmdWebClick(req.optInt("index", 0), req.optString("selector", ""), req.optString("text", ""));
            case "web-type":
                return cmdWebType(req.optInt("index", 0), req.optString("selector", ""), req.optString("placeholder", ""), req.optString("value", ""), req.optBoolean("clear", true));
            case "prefs":
                return cmdPrefs(req);
            case "reflect":
                return cmdReflect(req);
            case "activity":
                return cmdActivity(req);
            case "back":
                return cmdBack();
            case "clip":
                return cmdClip(req);
            default:
                JSONObject r = new JSONObject();
                r.put("ok", false);
                r.put("error", "Unknown cmd: " + cmd);
                return r;
        }
    }

    private JSONObject cmdStatus() throws Exception {
        JSONObject r = new JSONObject();
        r.put("ok", true);
        r.put("version", VERSION);
        r.put("backend", BACKEND);
        r.put("pkg", mPkgName);
        r.put("pid", Process.myPid());
        r.put("socket", "@cli_anything." + mPkgName);
        r.put("uptimeMs", System.currentTimeMillis() - mStartMs);
        Runtime rt = Runtime.getRuntime();
        r.put("heapUsedMB", Math.round((rt.totalMemory() - rt.freeMemory()) / 104857.6) / 10.0);
        r.put("heapMaxMB", Math.round(rt.maxMemory() / 104857.6) / 10.0);
        Activity a = resolveTopActivity();
        if (a != null && !a.isFinishing() && !a.isDestroyed()) {
            r.put("activity", a.getClass().getName());
            CharSequence title = a.getTitle();
            r.put("title", title != null ? title.toString() : "");
            JSONObject engines = runOnUi(() -> {
                List<View> roots = getAllRootViews(a);
                JSONObject eng = detectEngines(roots);
                eng.put("windows", roots.size());
                return eng;
            });
            r.put("engines", engines);
        } else {
            r.put("activity", JSONObject.NULL);
        }
        return r;
    }

    /**
     * Collect all visible top-level windows in this process (Dialogs, BottomSheets, PopupWindows,
     * floating menus + Activity DecorView) via WindowManagerGlobal.mViews in reverse Z-order
     * (topmost popup window first!).
     */
    private List<View> getAllRootViews(Activity fallback) {
        List<View> roots = new ArrayList<>();
        Set<Integer> seen = new HashSet<>();
        try {
            Class<?> wmgClass = Class.forName("android.view.WindowManagerGlobal");
            Method getInst = wmgClass.getDeclaredMethod("getInstance");
            getInst.setAccessible(true);
            Object wmg = getInst.invoke(null);
            if (wmg != null) {
                Field fViews = wmgClass.getDeclaredField("mViews");
                fViews.setAccessible(true);
                Object viewsObj = fViews.get(wmg);
                if (viewsObj instanceof List) {
                    List<?> list = (List<?>) viewsObj;
                    // Reverse Z-order so topmost Dialog/PopupWindow is scanned first
                    for (int i = list.size() - 1; i >= 0; i--) {
                        Object item = list.get(i);
                        if (item instanceof View) {
                            View v = (View) item;
                            if (v.getVisibility() == View.VISIBLE && v.isAttachedToWindow()) {
                                if (seen.add(System.identityHashCode(v))) {
                                    roots.add(v);
                                }
                            }
                        }
                    }
                }
            }
        } catch (Throwable ignored) {}
        if (fallback != null && fallback.getWindow() != null) {
            View dv = fallback.getWindow().getDecorView();
            if (dv != null && seen.add(System.identityHashCode(dv))) {
                roots.add(dv);
            }
        }
        return roots;
    }

    private JSONObject detectEngines(List<View> roots) throws Exception {
        int[] counts = new int[3]; // [flutter, compose, webview]
        for (View r : roots) scanEngines(r, counts);
        JSONObject o = new JSONObject();
        o.put("nativeView", true);
        o.put("flutterViews", counts[0]);
        o.put("composeViews", counts[1]);
        o.put("webViews", counts[2]);
        return o;
    }

    private void scanEngines(View v, int[] counts) {
        if (v == null || v.getVisibility() != View.VISIBLE) return;
        String cn = v.getClass().getName();
        if (cn.contains("FlutterView")) counts[0]++;
        if (cn.contains("AndroidComposeView")) counts[1]++;
        if (isWebViewLike(v)) counts[2]++;
        if (v instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) v;
            for (int i = 0; i < vg.getChildCount(); i++) scanEngines(vg.getChildAt(i), counts);
        }
    }

    private Activity requireActivity() {
        Activity a = resolveTopActivity();
        if (a == null || a.isFinishing() || a.isDestroyed()) {
            throw new IllegalStateException("No active resumed Activity in " + mPkgName);
        }
        return a;
    }

    private String viewIdName(View v) {
        int id = v.getId();
        if (id == View.NO_ID || id == 0) return "";
        try {
            return v.getResources().getResourceEntryName(id);
        } catch (Throwable ignored) {
            return "0x" + Integer.toHexString(id);
        }
    }

    // =========================================================================
    // ENGINE 1: Native Android View Hierarchy
    // =========================================================================
    private JSONObject cmdTree(boolean includeAll, String filter) throws Exception {
        Activity a = requireActivity();
        String flt = filter == null ? "" : filter.toLowerCase();
        return runOnUi(() -> {
            List<View> roots = getAllRootViews(a);
            List<WeakReference<View>> refs = new ArrayList<>();
            JSONArray nodes = new JSONArray();
            boolean multiWin = roots.size() > 1;
            for (int w = 0; w < roots.size(); w++) {
                int before = nodes.length();
                walkView(roots.get(w), includeAll, flt, refs, nodes);
                if (multiWin) {
                    for (int j = before; j < nodes.length(); j++) {
                        nodes.getJSONObject(j).put("win", w);
                    }
                }
            }
            mLastViewRefs = refs;
            JSONObject r = new JSONObject();
            r.put("ok", true);
            r.put("activity", a.getClass().getName());
            r.put("windows", roots.size());
            r.put("count", nodes.length());
            r.put("nodes", nodes);
            return r;
        });
    }

    private void walkView(View v, boolean includeAll, String flt, List<WeakReference<View>> refs, JSONArray out) throws Exception {
        if (v == null || v.getVisibility() != View.VISIBLE) return;
        String text = "";
        String hint = "";
        if (v instanceof TextView) {
            CharSequence cs = ((TextView) v).getText();
            if (cs != null) text = cs.toString().trim();
            CharSequence hs = ((TextView) v).getHint();
            if (hs != null) hint = hs.toString().trim();
        }
        CharSequence dcs = v.getContentDescription();
        String desc = dcs != null ? dcs.toString().trim() : "";
        String idName = viewIdName(v);
        boolean clickable = v.isClickable();
        boolean editable = v instanceof EditText;
        boolean interesting = includeAll || editable || !text.isEmpty() || !hint.isEmpty() || !desc.isEmpty() || (clickable && !idName.isEmpty());

        if (interesting) {
            String hay = (idName + " " + text + " " + hint + " " + desc + " " + v.getClass().getSimpleName()).toLowerCase();
            if (flt.isEmpty() || hay.contains(flt)) {
                int[] loc = new int[2];
                v.getLocationOnScreen(loc);
                int w = v.getWidth();
                int h = v.getHeight();
                if (w > 0 && h > 0) {
                    int idx = refs.size() + 1;
                    refs.add(new WeakReference<>(v));
                    JSONObject o = new JSONObject();
                    o.put("ref", "@v" + idx);
                    o.put("cls", v.getClass().getSimpleName());
                    if (!idName.isEmpty()) o.put("id", idName);
                    if (!text.isEmpty()) o.put("text", text.length() > 140 ? text.substring(0, 140) : text);
                    if (!hint.isEmpty()) o.put("hint", hint);
                    if (!desc.isEmpty()) o.put("desc", desc.length() > 140 ? desc.substring(0, 140) : desc);
                    if (clickable) o.put("clickable", true);
                    if (editable) o.put("editable", true);
                    if (v instanceof Checkable) o.put("checked", ((Checkable) v).isChecked());
                    o.put("bounds", new JSONArray(new int[]{loc[0], loc[1], loc[0] + w, loc[1] + h}));
                    out.put(o);
                }
            }
        }
        if (v instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) v;
            for (int i = 0; i < vg.getChildCount(); i++) {
                walkView(vg.getChildAt(i), includeAll, flt, refs, out);
            }
        }
    }

    // =========================================================================
    // ENGINE 2: Virtual Semantics Tree (Flutter + Jetpack Compose, ZERO Portal!)
    // =========================================================================
    private void collectVirtualHosts(View v, List<View> hosts) {
        if (v == null || v.getVisibility() != View.VISIBLE) return;
        String cn = v.getClass().getName();
        if (v.getAccessibilityNodeProvider() != null || cn.contains("FlutterView") || cn.contains("AndroidComposeView")) {
            hosts.add(v);
        }
        if (v instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) v;
            for (int i = 0; i < vg.getChildCount(); i++) {
                collectVirtualHosts(vg.getChildAt(i), hosts);
            }
        }
    }

    /**
     * Wake Flutter Dart-side Semantics engine strictly in-process (NO system AccessibilityService required!).
     */
    private boolean wakeFlutterSemantics(View flutterView) {
        boolean woke = false;
        try {
            // 1. Try FlutterView -> flutterEngine -> renderer.setSemanticsEnabled(true) & accessibilityChannel.onAndroidAccessibilityEnabled()
            Class<?> cur = flutterView.getClass();
            Object bridge = flutterView.getAccessibilityNodeProvider();
            Object engine = null;
            int depth = 0;
            while (cur != null && cur != Object.class && depth < 4) {
                for (Field f : cur.getDeclaredFields()) {
                    f.setAccessible(true);
                    Object val = f.get(flutterView);
                    if (val == null) continue;
                    String tn = val.getClass().getName();
                    if (tn.contains("FlutterEngine")) engine = val;
                    if (bridge == null && tn.contains("AccessibilityBridge")) bridge = val;
                }
                cur = cur.getSuperclass();
                depth++;
            }

            if (engine != null) {
                // Enable Semantics on FlutterRenderer / FlutterJNI / AccessibilityChannel
                for (Method m : engine.getClass().getMethods()) {
                    if (m.getParameterTypes().length == 0) {
                        String mn = m.getName();
                        if ("getRenderer".equals(mn)) {
                            Object renderer = m.invoke(engine);
                            woke |= invokeBoolMethod(renderer, "setSemanticsEnabled", true);
                        } else if ("getAccessibilityChannel".equals(mn)) {
                            Object ch = m.invoke(engine);
                            woke |= invokeNoArgMethod(ch, "onAndroidAccessibilityEnabled");
                        }
                    }
                }
                // Also inspect flutterJNI field directly on engine
                woke |= wakeObjectSemanticsFields(engine);
            }

            if (bridge != null) {
                woke |= wakeObjectSemanticsFields(bridge);
                woke |= invokeNoArgMethod(bridge, "sendLatestAccessibilityFlagsToFlutter");
                // R8-proof wake-up: invoke Android framework AccessibilityStateChangeListener.onAccessibilityStateChanged(true)
                // and traverse up to depth 3 to find non-obfuscable io.flutter.embedding.engine.FlutterJNI.setSemanticsEnabled(true)!
                woke |= wakeObfuscatedFlutterTree(bridge, 0, new HashSet<>());
            }
            woke |= wakeObfuscatedFlutterTree(flutterView, 0, new HashSet<>());
        } catch (Throwable e) {
            Log.w(TAG, "wakeFlutterSemantics err: " + e.getMessage());
        }
        return woke;
    }

    private boolean wakeObfuscatedFlutterTree(Object obj, int depth, Set<Integer> seen) {
        if (obj == null || depth > 3) return false;
        int id = System.identityHashCode(obj);
        if (!seen.add(id)) return false;
        boolean woke = false;
        Class<?> cls = obj.getClass();
        String cn = cls.getName();

        if ("io.flutter.embedding.engine.FlutterJNI".equals(cn)) {
            woke |= invokeBoolMethod(obj, "setSemanticsEnabled", true);
            woke |= invokeIntMethod(obj, "setAccessibilityFeatures", 1);
            return woke;
        }
        if (obj instanceof android.view.accessibility.AccessibilityManager.AccessibilityStateChangeListener) {
            try {
                ((android.view.accessibility.AccessibilityManager.AccessibilityStateChangeListener) obj)
                        .onAccessibilityStateChanged(true);
                woke = true;
            } catch (Throwable ignored) {}
        }

        // Only traverse into app/flutter/obfuscated objects, skip JDK/Android system graphs
        if (depth > 0 && (cn.startsWith("java.") || cn.startsWith("android.") || cn.startsWith("androidx."))) {
            return woke;
        }
        Class<?> cur = cls;
        int superDepth = 0;
        while (cur != null && cur != Object.class && superDepth < 3) {
            for (Field f : cur.getDeclaredFields()) {
                if (Modifier.isStatic(f.getModifiers())) continue;
                Class<?> ft = f.getType();
                if (ft.isPrimitive() || ft.isArray() || ft == String.class) continue;
                try {
                    f.setAccessible(true);
                    Object val = f.get(obj);
                    if (val != null) {
                        woke |= wakeObfuscatedFlutterTree(val, depth + 1, seen);
                    }
                } catch (Throwable ignored) {}
            }
            cur = cur.getSuperclass();
            superDepth++;
        }
        return woke;
    }

    private boolean wakeObjectSemanticsFields(Object obj) {
        boolean woke = false;
        if (obj == null) return false;
        Class<?> cur = obj.getClass();
        int depth = 0;
        while (cur != null && cur != Object.class && depth < 3) {
            for (Field f : cur.getDeclaredFields()) {
                try {
                    f.setAccessible(true);
                    Object val = f.get(obj);
                    if (val == null) continue;
                    String tn = val.getClass().getName();
                    if (tn.contains("AccessibilityChannel")) {
                        woke |= invokeNoArgMethod(val, "onAndroidAccessibilityEnabled");
                    } else if (tn.contains("FlutterJNI")) {
                        woke |= invokeBoolMethod(val, "setSemanticsEnabled", true);
                        woke |= invokeIntMethod(val, "setAccessibilityFeatures", 1);
                    }
                } catch (Throwable ignored) {}
            }
            cur = cur.getSuperclass();
            depth++;
        }
        return woke;
    }

    private boolean invokeNoArgMethod(Object obj, String name) {
        if (obj == null) return false;
        Class<?> c = obj.getClass();
        while (c != null && c != Object.class) {
            try {
                Method m = c.getDeclaredMethod(name);
                m.setAccessible(true);
                m.invoke(obj);
                return true;
            } catch (Throwable ignored) {}
            c = c.getSuperclass();
        }
        return false;
    }

    private boolean invokeBoolMethod(Object obj, String name, boolean arg) {
        if (obj == null) return false;
        Class<?> c = obj.getClass();
        while (c != null && c != Object.class) {
            try {
                Method m = c.getDeclaredMethod(name, boolean.class);
                m.setAccessible(true);
                m.invoke(obj, arg);
                return true;
            } catch (Throwable ignored) {}
            c = c.getSuperclass();
        }
        return false;
    }

    private boolean invokeIntMethod(Object obj, String name, int arg) {
        if (obj == null) return false;
        Class<?> c = obj.getClass();
        while (c != null && c != Object.class) {
            try {
                Method m = c.getDeclaredMethod(name, int.class);
                m.setAccessible(true);
                m.invoke(obj, arg);
                return true;
            } catch (Throwable ignored) {}
            c = c.getSuperclass();
        }
        return false;
    }

    private JSONObject cmdSemantics(String filter, boolean wake) throws Exception {
        Activity a = requireActivity();
        String flt = filter == null ? "" : filter.toLowerCase();

        // First pass: check if Flutter needs wake-up across all windows
        boolean wokeFlutter = runOnUi(() -> {
            List<View> hosts = new ArrayList<>();
            for (View rv : getAllRootViews(a)) collectVirtualHosts(rv, hosts);
            boolean didWake = false;
            for (View h : hosts) {
                if (wake) {
                    // Check if flutterSemanticsTree is already populated
                    AccessibilityNodeProvider p = h.getAccessibilityNodeProvider();
                    if (p != null && countFlutterTreeNodes(p) <= 1) {
                        didWake |= wakeFlutterSemantics(h);
                    }
                }
            }
            return didWake;
        });

        if (wokeFlutter) {
            // Give Dart engine one frame (~250ms) to stream the Semantics update back to Android AccessibilityBridge
            Thread.sleep(280);
        }

        return runOnUi(() -> {
            List<View> hosts = new ArrayList<>();
            for (View rv : getAllRootViews(a)) collectVirtualHosts(rv, hosts);
            List<VirtualRef> refs = new ArrayList<>();
            JSONArray out = new JSONArray();
            JSONArray hostInfo = new JSONArray();

            for (View h : hosts) {
                AccessibilityNodeProvider provider = h.getAccessibilityNodeProvider();
                JSONObject hi = new JSONObject();
                hi.put("hostClass", h.getClass().getSimpleName());
                hi.put("hasProvider", provider != null);
                int before = out.length();
                int extracted = 0;

                if (provider != null) {
                    // Path A: Direct Flutter SemanticsNode tree (100% R8-proof & Hidden-API-free!)
                    extracted = extractFlutterSemanticsTree(h, provider, flt, refs, out);
                    if (extracted > 0) {
                        hi.put("method", "flutterSemanticsTree");
                    }
                    // Path B: Direct Jetpack Compose SemanticsOwner traversal (100% Hidden-API-free!)
                    if (extracted == 0) {
                        extracted = extractComposeSemanticsTree(h, flt, refs, out);
                        if (extracted > 0) {
                            hi.put("method", "composeSemanticsOwner");
                        }
                    }
                    // Path C: Universal AccessibilityNodeProvider traversal fallback
                    if (extracted == 0) {
                        Set<Integer> visited = new HashSet<>();
                        walkProviderNode(h, provider, AccessibilityNodeProvider.HOST_VIEW_ID, flt, refs, out, visited, 0);
                        if (out.length() == before) {
                            walkProviderNode(h, provider, 0, flt, refs, out, visited, 0);
                        }
                        hi.put("method", "AccessibilityNodeProvider");
                    }
                } else {
                    extracted = extractComposeSemanticsTree(h, flt, refs, out);
                    if (extracted > 0) {
                        hi.put("method", "composeSemanticsOwner");
                    }
                }
                hi.put("nodesFound", out.length() - before);
                hostInfo.put(hi);
            }

            mLastSemRefs = refs;
            JSONObject r = new JSONObject();
            r.put("ok", true);
            r.put("activity", a.getClass().getName());
            r.put("wokeFlutter", wokeFlutter);
            r.put("hosts", hostInfo);
            r.put("count", out.length());
            r.put("nodes", out);
            return r;
        });
    }

    private int countFlutterTreeNodes(Object bridge) {
        try {
            Map<?, ?> tree = findFlutterSemanticsMap(bridge);
            return tree != null ? tree.size() : 0;
        } catch (Throwable ignored) {
            return 0;
        }
    }

    private Map<?, ?> findFlutterSemanticsMap(Object bridge) {
        Map<?, ?> best = null;
        int bestSize = -1;
        Class<?> cur = bridge.getClass();
        int depth = 0;
        while (cur != null && cur != Object.class && depth < 3) {
            for (Field f : cur.getDeclaredFields()) {
                try {
                    if (!Map.class.isAssignableFrom(f.getType())) continue;
                    f.setAccessible(true);
                    Object v = f.get(bridge);
                    if (!(v instanceof Map)) continue;
                    Map<?, ?> mp = (Map<?, ?>) v;
                    if (mp.isEmpty()) continue;
                    Object sampleK = mp.keySet().iterator().next();
                    Object sampleV = mp.values().iterator().next();
                    if (!(sampleK instanceof Integer) || sampleV == null) continue;
                    if (sampleV instanceof Number || sampleV instanceof CharSequence || sampleV instanceof Boolean) continue;
                    // R8-proof match: Flutter's flutterSemanticsTree always contains root virtual ID 0
                    if (mp.containsKey(0) || sampleV.getClass().getName().contains("SemanticsNode")) {
                        if (mp.size() > bestSize) {
                            best = mp;
                            bestSize = mp.size();
                        }
                    }
                } catch (Throwable ignored) {}
            }
            cur = cur.getSuperclass();
            depth++;
        }
        return best;
    }

    private int extractFlutterSemanticsTree(View host, AccessibilityNodeProvider provider, String flt, List<VirtualRef> refs, JSONArray out) throws Exception {
        Map<?, ?> tree = findFlutterSemanticsMap(provider);
        if (tree == null || tree.isEmpty()) return 0;

        int added = 0;
        // Sort by integer virtual ID for stable ordering
        List<Integer> ids = new ArrayList<>();
        for (Object k : tree.keySet()) {
            if (k instanceof Integer) ids.add((Integer) k);
        }
        ids.sort(Integer::compareTo);

        for (int vid : ids) {
            if (vid < 0) continue;
            // Use official public SDK createAccessibilityNodeInfo(vid) to get clean decoded label/hint/bounds/actions!
            AccessibilityNodeInfo info = null;
            try {
                info = provider.createAccessibilityNodeInfo(vid);
            } catch (Throwable ignored) {}
            if (info == null) continue;
            try {
                if (addVirtualNodeInfo(host, vid, info, flt, refs, out)) {
                    added++;
                }
            } finally {
                try { info.recycle(); } catch (Throwable ignored) {}
            }
        }
        return added;
    }

    /**
     * Zero-Hidden-API Jetpack Compose SemanticsOwner direct traversal.
     * Works on Android 14-17 without Xposed by reading SemanticsOwner -> root SemanticsNode -> children.
     */
    private int extractComposeSemanticsTree(View host, String flt, List<VirtualRef> refs, JSONArray out) {
        try {
            Object owner = null;
            try {
                Method m = host.getClass().getMethod("getSemanticsOwner");
                owner = m.invoke(host);
            } catch (Throwable ignored) {}
            if (owner == null) {
                Class<?> cur = host.getClass();
                int d = 0;
                while (cur != null && cur != Object.class && d < 4 && owner == null) {
                    for (Field f : cur.getDeclaredFields()) {
                        if (f.getType().getName().contains("SemanticsOwner")) {
                            f.setAccessible(true);
                            owner = f.get(host);
                            break;
                        }
                    }
                    cur = cur.getSuperclass();
                    d++;
                }
            }
            if (owner == null) return 0;

            Object rootNode = null;
            for (String mname : new String[]{"getUnmergedRootSemanticsNode", "getRootSemanticsNode"}) {
                try {
                    Method m = owner.getClass().getMethod(mname);
                    rootNode = m.invoke(owner);
                    if (rootNode != null) break;
                } catch (Throwable ignored) {}
            }
            if (rootNode == null) return 0;

            int[] added = new int[]{0};
            Set<Integer> visited = new HashSet<>();
            walkComposeNode(host, rootNode, flt, refs, out, visited, added, 0);
            return added[0];
        } catch (Throwable ignored) {
            return 0;
        }
    }

    private void walkComposeNode(View host, Object node, String flt, List<VirtualRef> refs, JSONArray out,
                                 Set<Integer> visited, int[] added, int depth) {
        if (node == null || depth > 40) return;
        try {
            int vid = -1;
            try {
                Object idObj = node.getClass().getMethod("getId").invoke(node);
                if (idObj instanceof Integer) vid = (Integer) idObj;
            } catch (Throwable ignored) {}
            if (vid < 0 || !visited.add(vid)) return;

            String text = "";
            String desc = "";
            String hint = "";
            boolean clickable = false;
            boolean editable = false;
            boolean scrollable = false;

            Object cfg = null;
            try { cfg = node.getClass().getMethod("getConfig").invoke(node); } catch (Throwable ignored) {}
            if (cfg instanceof Iterable) {
                for (Object entry : (Iterable<?>) cfg) {
                    if (!(entry instanceof Map.Entry)) continue;
                    Object k = ((Map.Entry<?, ?>) entry).getKey();
                    Object v = ((Map.Entry<?, ?>) entry).getValue();
                    String kname = k != null ? k.toString() : "";
                    if (k != null) {
                        try {
                            Object n = k.getClass().getMethod("getName").invoke(k);
                            if (n != null) kname = n.toString();
                        } catch (Throwable ignored) {}
                    }
                    if ("Text".equals(kname) && v instanceof List) {
                        StringBuilder sb = new StringBuilder();
                        for (Object item : (List<?>) v) {
                            if (sb.length() > 0) sb.append(" ");
                            sb.append(String.valueOf(item));
                        }
                        text = sb.toString().trim();
                    } else if ("ContentDescription".equals(kname) && v instanceof List) {
                        StringBuilder sb = new StringBuilder();
                        for (Object item : (List<?>) v) {
                            if (sb.length() > 0) sb.append(" ");
                            sb.append(String.valueOf(item));
                        }
                        desc = sb.toString().trim();
                    } else if ("EditableText".equals(kname) && v != null) {
                        editable = true;
                        if (text.isEmpty()) text = String.valueOf(v).trim();
                    } else if ("StateDescription".equals(kname) && v != null) {
                        hint = String.valueOf(v).trim();
                    } else if ("OnClick".equals(kname)) {
                        clickable = true;
                    } else if ("SetText".equals(kname)) {
                        editable = true;
                    } else if ("ScrollBy".equals(kname) || "VerticalScrollAxisRange".equals(kname) || "HorizontalScrollAxisRange".equals(kname)) {
                        scrollable = true;
                    }
                }
            }

            int[] b = new int[]{0, 0, 0, 0};
            try {
                Object rectObj = node.getClass().getMethod("getBoundsInWindow").invoke(node);
                if (rectObj != null) {
                    float l = ((Number) rectObj.getClass().getMethod("getLeft").invoke(rectObj)).floatValue();
                    float t = ((Number) rectObj.getClass().getMethod("getTop").invoke(rectObj)).floatValue();
                    float r = ((Number) rectObj.getClass().getMethod("getRight").invoke(rectObj)).floatValue();
                    float bt = ((Number) rectObj.getClass().getMethod("getBottom").invoke(rectObj)).floatValue();
                    b = new int[]{Math.round(l), Math.round(t), Math.round(r), Math.round(bt)};
                }
            } catch (Throwable ignored) {}

            boolean interesting = !text.isEmpty() || !desc.isEmpty() || !hint.isEmpty() || editable || clickable;
            if (interesting && (b[2] > b[0] && b[3] > b[1])) {
                String hay = (text + " " + desc + " " + hint).toLowerCase();
                if (flt.isEmpty() || hay.contains(flt)) {
                    int idx = refs.size() + 1;
                    refs.add(new VirtualRef(host, vid, text, desc, hint, clickable, editable, b));
                    JSONObject o = new JSONObject();
                    o.put("ref", "@s" + idx);
                    o.put("vid", vid);
                    o.put("cls", "ComposeNode");
                    if (!text.isEmpty()) o.put("text", text.length() > 160 ? text.substring(0, 160) : text);
                    if (!desc.isEmpty()) o.put("desc", desc.length() > 160 ? desc.substring(0, 160) : desc);
                    if (!hint.isEmpty()) o.put("hint", hint);
                    if (clickable) o.put("clickable", true);
                    if (editable) o.put("editable", true);
                    if (scrollable) o.put("scrollable", true);
                    o.put("bounds", new JSONArray(b));
                    out.put(o);
                    added[0]++;
                }
            }

            Object childrenObj = null;
            for (String cm : new String[]{"getChildren", "getReplacedChildren$ui_release"}) {
                try {
                    childrenObj = node.getClass().getMethod(cm).invoke(node);
                    if (childrenObj instanceof List) break;
                } catch (Throwable ignored) {}
            }
            if (childrenObj instanceof List) {
                for (Object ch : (List<?>) childrenObj) {
                    walkComposeNode(host, ch, flt, refs, out, visited, added, depth + 1);
                }
            }
        } catch (Throwable ignored) {}
    }

    private void walkProviderNode(View host, AccessibilityNodeProvider provider, int vid, String flt,
                                  List<VirtualRef> refs, JSONArray out, Set<Integer> visited, int depth) throws Exception {
        if (depth > 32 || !visited.add(vid)) return;
        AccessibilityNodeInfo info = null;
        try {
            info = provider.createAccessibilityNodeInfo(vid);
        } catch (Throwable ignored) {}
        if (info == null) return;

        List<Integer> childVids = new ArrayList<>();
        try {
            if (vid != AccessibilityNodeProvider.HOST_VIEW_ID) {
                addVirtualNodeInfo(host, vid, info, flt, refs, out);
            }
            int childCount = info.getChildCount();
            if (childCount > 0) {
                extractChildVirtualIds(info, childCount, childVids);
            }
        } finally {
            try { info.recycle(); } catch (Throwable ignored) {}
        }

        for (int cvid : childVids) {
            walkProviderNode(host, provider, cvid, flt, refs, out, visited, depth + 1);
        }
    }

    private void extractChildVirtualIds(AccessibilityNodeInfo info, int childCount, List<Integer> out) {
        // Method 1: Reflection on getChildId(int) -> unpack virtual descendant ID
        try {
            Method getChildId = AccessibilityNodeInfo.class.getMethod("getChildId", int.class);
            Method getVirt = null;
            try {
                getVirt = AccessibilityNodeInfo.class.getMethod("getVirtualDescendantId", long.class);
            } catch (Throwable ignored) {}

            for (int i = 0; i < childCount; i++) {
                long packed = (Long) getChildId.invoke(info, i);
                int vid = getVirt != null ? (Integer) getVirt.invoke(null, packed) : (int) (packed >> 32);
                if (vid != -1 && vid != Integer.MAX_VALUE) out.add(vid);
            }
            if (!out.isEmpty()) return;
        } catch (Throwable ignored) {}

        // Method 2: Direct reflection on mChildNodeIds (android.util.LongArray)
        try {
            Field f = AccessibilityNodeInfo.class.getDeclaredField("mChildNodeIds");
            f.setAccessible(true);
            Object arr = f.get(info);
            if (arr != null) {
                Method sizeM = arr.getClass().getMethod("size");
                Method getM = arr.getClass().getMethod("get", int.class);
                int n = (Integer) sizeM.invoke(arr);
                for (int i = 0; i < n; i++) {
                    long packed = (Long) getM.invoke(arr, i);
                    int vid = (int) (packed >> 32);
                    if (vid != -1 && vid != Integer.MAX_VALUE) out.add(vid);
                }
            }
        } catch (Throwable ignored) {}
    }

    private boolean addVirtualNodeInfo(View host, int vid, AccessibilityNodeInfo info, String flt,
                                       List<VirtualRef> refs, JSONArray out) throws Exception {
        String text = info.getText() != null ? info.getText().toString().trim() : "";
        String desc = info.getContentDescription() != null ? info.getContentDescription().toString().trim() : "";
        String hint = info.getHintText() != null ? info.getHintText().toString().trim() : "";
        String cls = info.getClassName() != null ? info.getClassName().toString() : "";
        int dot = cls.lastIndexOf('.');
        if (dot >= 0) cls = cls.substring(dot + 1);

        boolean clickable = info.isClickable();
        boolean editable = info.isEditable();
        boolean checkable = info.isCheckable();
        boolean checked = info.isChecked();
        boolean scrollable = info.isScrollable();

        if (text.isEmpty() && desc.isEmpty() && hint.isEmpty() && !editable && !clickable) {
            return false;
        }

        Rect rect = new Rect();
        info.getBoundsInScreen(rect);
        if (rect.width() <= 0 || rect.height() <= 0) return false;

        String hay = (text + " " + desc + " " + hint + " " + cls).toLowerCase();
        if (!flt.isEmpty() && !hay.contains(flt)) return false;

        int idx = refs.size() + 1;
        int[] b = new int[]{rect.left, rect.top, rect.right, rect.bottom};
        refs.add(new VirtualRef(host, vid, text, desc, hint, clickable, editable, b));

        JSONObject o = new JSONObject();
        o.put("ref", "@s" + idx);
        o.put("vid", vid);
        if (!cls.isEmpty()) o.put("cls", cls);
        if (!text.isEmpty()) o.put("text", text.length() > 160 ? text.substring(0, 160) : text);
        if (!desc.isEmpty()) o.put("desc", desc.length() > 160 ? desc.substring(0, 160) : desc);
        if (!hint.isEmpty()) o.put("hint", hint);
        if (clickable) o.put("clickable", true);
        if (editable) o.put("editable", true);
        if (checkable) o.put("checked", checked);
        if (scrollable) o.put("scrollable", true);
        o.put("bounds", new JSONArray(b));
        out.put(o);
        return true;
    }

    // =========================================================================
    // Unified Click / Type / Scroll (Supports BOTH @vN Native Views AND @sN Virtual Semantics!)
    // =========================================================================
    private VirtualRef resolveVirtualRef(JSONObject req) {
        String ref = req.optString("ref", "").trim();
        if (ref.startsWith("@s") || ref.startsWith("s")) {
            String num = ref.startsWith("@s") ? ref.substring(2) : ref.substring(1);
            int idx = Integer.parseInt(num) - 1;
            List<VirtualRef> refs = mLastSemRefs;
            if (idx >= 0 && idx < refs.size()) return refs.get(idx);
            throw new IllegalArgumentException("Virtual ref out of range: " + ref + " (run `semantics` first)");
        }
        String textQ = req.optString("text", "").trim().toLowerCase();
        String descQ = req.optString("desc", "").trim().toLowerCase();
        String hintQ = req.optString("hint", "").trim().toLowerCase();
        boolean wantEdit = req.optBoolean("editableOnly", false);
        for (VirtualRef vr : mLastSemRefs) {
            if (wantEdit && !vr.editable) continue;
            if (!textQ.isEmpty() && !vr.text.toLowerCase().contains(textQ) && !vr.desc.toLowerCase().contains(textQ)) continue;
            if (!descQ.isEmpty() && !vr.desc.toLowerCase().contains(descQ)) continue;
            if (!hintQ.isEmpty() && !vr.hint.toLowerCase().contains(hintQ)) continue;
            if (!textQ.isEmpty() || !descQ.isEmpty() || !hintQ.isEmpty() || wantEdit) return vr;
        }
        return null;
    }

    private View resolveTargetView(Activity a, JSONObject req) {
        String ref = req.optString("ref", "").trim();
        if (!ref.isEmpty()) {
            String numStr = ref.startsWith("@v") ? ref.substring(2) : (ref.startsWith("v") ? ref.substring(1) : ref);
            int idx = Integer.parseInt(numStr) - 1;
            List<WeakReference<View>> refs = mLastViewRefs;
            if (idx >= 0 && idx < refs.size()) {
                View v = refs.get(idx).get();
                if (v != null && v.isAttachedToWindow()) return v;
            }
            throw new IllegalArgumentException("Ref expired or out of range: " + ref + " (run `tree` first)");
        }
        String idQ = req.optString("id", "").trim();
        String textQ = req.optString("text", "").trim();
        String hintQ = req.optString("hint", "").trim();
        String descQ = req.optString("desc", "").trim();
        boolean wantEditable = req.optBoolean("editableOnly", false);
        for (View rv : getAllRootViews(a)) {
            View hit = findViewRecursive(rv, idQ, textQ, hintQ, descQ, wantEditable);
            if (hit != null) return hit;
        }
        return null;
    }

    private View findViewRecursive(View v, String idQ, String textQ, String hintQ, String descQ, boolean wantEditable) {
        if (v == null || v.getVisibility() != View.VISIBLE) return null;
        boolean ok = !wantEditable || (v instanceof EditText);
        if (ok && !idQ.isEmpty()) ok = viewIdName(v).equalsIgnoreCase(idQ);
        if (ok && !textQ.isEmpty()) {
            String t = (v instanceof TextView && ((TextView) v).getText() != null) ? ((TextView) v).getText().toString() : "";
            ok = t.toLowerCase().contains(textQ.toLowerCase());
        }
        if (ok && !hintQ.isEmpty()) {
            String h = (v instanceof TextView && ((TextView) v).getHint() != null) ? ((TextView) v).getHint().toString() : "";
            ok = h.toLowerCase().contains(hintQ.toLowerCase());
        }
        if (ok && !descQ.isEmpty()) {
            String d = v.getContentDescription() != null ? v.getContentDescription().toString() : "";
            ok = d.toLowerCase().contains(descQ.toLowerCase());
        }
        if (ok && (!idQ.isEmpty() || !textQ.isEmpty() || !hintQ.isEmpty() || !descQ.isEmpty() || wantEditable)) {
            return v;
        }
        if (v instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) v;
            for (int i = 0; i < vg.getChildCount(); i++) {
                View hit = findViewRecursive(vg.getChildAt(i), idQ, textQ, hintQ, descQ, wantEditable);
                if (hit != null) return hit;
            }
        }
        return null;
    }

    private JSONObject cmdClick(JSONObject req) throws Exception {
        Activity a = requireActivity();
        String ref = req.optString("ref", "").trim();
        // If explicit @sN ref, go straight to Virtual Semantics!
        if (ref.startsWith("@s") || ref.startsWith("s")) {
            return performVirtualClick(resolveVirtualRef(req));
        }

        final AtomicReference<View> fallbackRootRef = new AtomicReference<>();
        final float[] fallbackXY = new float[2];
        final int[] fallbackScreenXY = new int[2];
        final String[] fallbackMeta = new String[3]; // matchedClass, clickedClass, clickedId

        JSONObject firstPass = runOnUi(() -> {
            View v = resolveTargetView(a, req);
            if (v != null) {
                View target = v;
                while (target != null && !target.isClickable() && target.getParent() instanceof View) {
                    target = (View) target.getParent();
                }
                if (target == null || !target.isClickable()) target = v;
                boolean performed = target.performClick();
                if (performed) {
                    JSONObject r = new JSONObject();
                    r.put("ok", true);
                    r.put("engine", "nativeView");
                    r.put("performed", true);
                    r.put("matchedClass", v.getClass().getSimpleName());
                    r.put("clickedClass", target.getClass().getSimpleName());
                    r.put("clickedId", viewIdName(target));
                    return r;
                }
                // Custom onTouchEvent view (e.g. QQ sticker grid): stage in-process DOWN->UP touch fallback!
                int[] vloc = new int[2];
                v.getLocationOnScreen(vloc);
                int cx = vloc[0] + v.getWidth() / 2;
                int cy = vloc[1] + v.getHeight() / 2;
                View root = v.getRootView();
                if (root == null) root = a.getWindow().getDecorView();
                int[] rloc = new int[2];
                root.getLocationOnScreen(rloc);
                fallbackRootRef.set(root);
                fallbackXY[0] = cx - rloc[0];
                fallbackXY[1] = cy - rloc[1];
                fallbackScreenXY[0] = cx;
                fallbackScreenXY[1] = cy;
                fallbackMeta[0] = v.getClass().getSimpleName();
                fallbackMeta[1] = target.getClass().getSimpleName();
                fallbackMeta[2] = viewIdName(target);
                return null;
            }
            // Fallback seamlessly to last Virtual Semantics refs (Flutter / Compose)!
            VirtualRef vr = resolveVirtualRef(req);
            if (vr != null) {
                return performVirtualClickOnUi(vr);
            }
            throw new IllegalArgumentException("No matching visible View or Virtual Semantics node found");
        });

        if (firstPass != null) return firstPass;

        // Dispatch genuine async ACTION_DOWN -> 25ms -> ACTION_UP without blocking the main Looper
        final View root = fallbackRootRef.get();
        final long downTime = SystemClock.uptimeMillis();
        runOnUi(() -> {
            MotionEvent down = MotionEvent.obtain(downTime, downTime, MotionEvent.ACTION_DOWN, fallbackXY[0], fallbackXY[1], 0);
            root.dispatchTouchEvent(down);
            down.recycle();
            return null;
        });
        Thread.sleep(25);
        final long upTime = SystemClock.uptimeMillis();
        boolean handled = runOnUi(() -> {
            MotionEvent up = MotionEvent.obtain(downTime, upTime, MotionEvent.ACTION_UP, fallbackXY[0], fallbackXY[1], 0);
            boolean ok = root.dispatchTouchEvent(up);
            up.recycle();
            return ok;
        });

        JSONObject r = new JSONObject();
        r.put("ok", true);
        r.put("engine", "nativeTouchFallback");
        r.put("performed", handled);
        r.put("matchedClass", fallbackMeta[0]);
        r.put("clickedClass", fallbackMeta[1]);
        r.put("clickedId", fallbackMeta[2]);
        r.put("tapXY", new JSONArray(fallbackScreenXY));
        return r;
    }

    private JSONObject performVirtualClick(VirtualRef vr) throws Exception {
        return runOnUi(() -> performVirtualClickOnUi(vr));
    }

    private JSONObject performVirtualClickOnUi(VirtualRef vr) throws Exception {
        View host = vr.hostView.get();
        if (host == null || !host.isAttachedToWindow()) {
            throw new IllegalStateException("Virtual host view detached (re-run `semantics`)");
        }
        AccessibilityNodeProvider p = host.getAccessibilityNodeProvider();
        if (p == null) throw new IllegalStateException("Host view has no AccessibilityNodeProvider");
        boolean performed = p.performAction(vr.virtualId, AccessibilityNodeInfo.ACTION_CLICK, null);
        JSONObject r = new JSONObject();
        r.put("ok", true);
        r.put("engine", "virtualSemantics");
        r.put("performed", performed);
        r.put("vid", vr.virtualId);
        r.put("label", !vr.desc.isEmpty() ? vr.desc : vr.text);
        return r;
    }

    private JSONObject cmdLongClick(JSONObject req) throws Exception {
        Activity a = requireActivity();
        String ref = req.optString("ref", "").trim();
        if (ref.startsWith("@s") || ref.startsWith("s")) {
            VirtualRef vr = resolveVirtualRef(req);
            return runOnUi(() -> performVirtualLongClickOnUi(vr));
        }
        return runOnUi(() -> {
            View v = resolveTargetView(a, req);
            if (v != null) {
                View target = v;
                while (target != null && !target.isLongClickable() && target.getParent() instanceof View) {
                    target = (View) target.getParent();
                }
                if (target == null || !target.isLongClickable()) target = v;
                boolean performed = target.performLongClick();
                JSONObject r = new JSONObject();
                r.put("ok", true);
                r.put("engine", "nativeView");
                r.put("performed", performed);
                r.put("clickedClass", target.getClass().getSimpleName());
                r.put("clickedId", viewIdName(target));
                return r;
            }
            VirtualRef vr = resolveVirtualRef(req);
            if (vr != null) return performVirtualLongClickOnUi(vr);
            throw new IllegalArgumentException("No matching visible View or Virtual Semantics node found");
        });
    }

    private JSONObject performVirtualLongClickOnUi(VirtualRef vr) throws Exception {
        View host = vr.hostView.get();
        if (host == null || !host.isAttachedToWindow()) {
            throw new IllegalStateException("Virtual host view detached (re-run `semantics`)");
        }
        AccessibilityNodeProvider p = host.getAccessibilityNodeProvider();
        if (p == null) throw new IllegalStateException("Host view has no AccessibilityNodeProvider");
        boolean performed = p.performAction(vr.virtualId, AccessibilityNodeInfo.ACTION_LONG_CLICK, null);
        JSONObject r = new JSONObject();
        r.put("ok", true);
        r.put("engine", "virtualSemantics");
        r.put("performed", performed);
        r.put("vid", vr.virtualId);
        r.put("label", !vr.desc.isEmpty() ? vr.desc : vr.text);
        return r;
    }

    /**
     * In-process synthetic touch gesture (DOWN -> interpolated MOVE -> UP) dispatched directly
     * into the topmost window DecorView. Useful for sliders, carousels, and pull-to-refresh.
     */
    private JSONObject cmdSwipe(JSONObject req) throws Exception {
        Activity a = requireActivity();
        float x1 = (float) req.optDouble("x1", 500);
        float y1 = (float) req.optDouble("y1", 1500);
        float x2 = (float) req.optDouble("x2", 500);
        float y2 = (float) req.optDouble("y2", 500);
        int steps = Math.max(2, Math.min(40, req.optInt("steps", 12)));
        int durationMs = Math.max(40, Math.min(2000, req.optInt("durationMs", 220)));

        final View targetRoot = runOnUi(() -> {
            List<View> roots = getAllRootViews(a);
            return roots.isEmpty() ? a.getWindow().getDecorView() : roots.get(0);
        });
        final int[] loc = new int[2];
        runOnUi(() -> { targetRoot.getLocationOnScreen(loc); return null; });
        final float rx1 = x1 - loc[0];
        final float ry1 = y1 - loc[1];
        final float rx2 = x2 - loc[0];
        final float ry2 = y2 - loc[1];

        long downTime = SystemClock.uptimeMillis();
        runOnUi(() -> {
            MotionEvent ev = MotionEvent.obtain(downTime, downTime, MotionEvent.ACTION_DOWN, rx1, ry1, 0);
            targetRoot.dispatchTouchEvent(ev);
            ev.recycle();
            return null;
        });

        long stepSleep = Math.max(5L, durationMs / steps);
        for (int i = 1; i <= steps; i++) {
            Thread.sleep(stepSleep);
            final float frac = (float) i / (float) steps;
            final float cx = rx1 + (rx2 - rx1) * frac;
            final float cy = ry1 + (ry2 - ry1) * frac;
            final long now = SystemClock.uptimeMillis();
            runOnUi(() -> {
                MotionEvent ev = MotionEvent.obtain(downTime, now, MotionEvent.ACTION_MOVE, cx, cy, 0);
                targetRoot.dispatchTouchEvent(ev);
                ev.recycle();
                return null;
            });
        }

        final long upTime = SystemClock.uptimeMillis();
        runOnUi(() -> {
            MotionEvent ev = MotionEvent.obtain(downTime, upTime, MotionEvent.ACTION_UP, rx2, ry2, 0);
            targetRoot.dispatchTouchEvent(ev);
            ev.recycle();
            return null;
        });

        JSONObject r = new JSONObject();
        r.put("ok", true);
        r.put("engine", "touchDispatch");
        r.put("from", new JSONArray(new int[]{Math.round(x1), Math.round(y1)}));
        r.put("to", new JSONArray(new int[]{Math.round(x2), Math.round(y2)}));
        r.put("steps", steps);
        return r;
    }

    private JSONObject cmdType(JSONObject req) throws Exception {
        Activity a = requireActivity();
        String value = req.optString("value", "");
        boolean clear = req.optBoolean("clear", true);
        String ref = req.optString("ref", "").trim();
        req.put("editableOnly", true);

        if (ref.startsWith("@s") || ref.startsWith("s")) {
            VirtualRef vr = resolveVirtualRef(req);
            return runOnUi(() -> performVirtualTypeOnUi(vr, value));
        }

        return runOnUi(() -> {
            View v = resolveTargetView(a, req);
            if (v instanceof EditText) {
                EditText et = (EditText) v;
                et.requestFocus();
                String finalText = clear ? value : (et.getText().toString() + value);
                et.setText(finalText);
                et.setSelection(finalText.length());
                JSONObject r = new JSONObject();
                r.put("ok", true);
                r.put("engine", "nativeView");
                r.put("id", viewIdName(et));
                r.put("textNow", et.getText().toString());
                return r;
            }
            VirtualRef vr = resolveVirtualRef(req);
            if (vr != null) {
                return performVirtualTypeOnUi(vr, value);
            }
            throw new IllegalArgumentException("No matching EditText or editable Virtual Semantics node found");
        });
    }

    private JSONObject performVirtualTypeOnUi(VirtualRef vr, String value) throws Exception {
        View host = vr.hostView.get();
        if (host == null || !host.isAttachedToWindow()) throw new IllegalStateException("Host detached");
        AccessibilityNodeProvider p = host.getAccessibilityNodeProvider();
        if (p == null) throw new IllegalStateException("No provider");
        p.performAction(vr.virtualId, AccessibilityNodeInfo.ACTION_FOCUS, null);
        Bundle b = new Bundle();
        b.putCharSequence(AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE, value);
        boolean ok = p.performAction(vr.virtualId, AccessibilityNodeInfo.ACTION_SET_TEXT, b);
        JSONObject r = new JSONObject();
        r.put("ok", true);
        r.put("engine", "virtualSemantics");
        r.put("performed", ok);
        r.put("vid", vr.virtualId);
        r.put("value", value);
        return r;
    }

    private JSONObject cmdScroll(JSONObject req) throws Exception {
        Activity a = requireActivity();
        String dir = req.optString("direction", "forward").toLowerCase();
        int action = ("backward".equals(dir) || "up".equals(dir) || "left".equals(dir))
                ? AccessibilityNodeInfo.ACTION_SCROLL_BACKWARD
                : AccessibilityNodeInfo.ACTION_SCROLL_FORWARD;
        String ref = req.optString("ref", "").trim();
        return runOnUi(() -> {
            if (ref.startsWith("@s") || ref.startsWith("s")) {
                VirtualRef vr = resolveVirtualRef(req);
                View host = vr.hostView.get();
                boolean ok = host != null && host.getAccessibilityNodeProvider() != null
                        && host.getAccessibilityNodeProvider().performAction(vr.virtualId, action, null);
                JSONObject r = new JSONObject();
                r.put("ok", true);
                r.put("engine", "virtualSemantics");
                r.put("performed", ok);
                r.put("direction", dir);
                return r;
            }
            // Scroll first scrollable native View across all visible windows (topmost popup first)
            View sc = null;
            for (View rv : getAllRootViews(a)) {
                sc = findScrollableView(rv);
                if (sc != null) break;
            }
            if (sc != null) {
                int dy = (action == AccessibilityNodeInfo.ACTION_SCROLL_FORWARD) ? 700 : -700;
                sc.scrollBy(0, dy);
                JSONObject r = new JSONObject();
                r.put("ok", true);
                r.put("engine", "nativeView");
                r.put("scrolledClass", sc.getClass().getSimpleName());
                return r;
            }
            throw new IllegalArgumentException("No scrollable View found (pass --ref @sN for Flutter/Compose)");
        });
    }

    private View findScrollableView(View v) {
        if (v == null || v.getVisibility() != View.VISIBLE) return null;
        if (v.canScrollVertically(1) || v.canScrollVertically(-1)) return v;
        if (v instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) v;
            for (int i = 0; i < vg.getChildCount(); i++) {
                View hit = findScrollableView(vg.getChildAt(i));
                if (hit != null) return hit;
            }
        }
        return null;
    }

    // =========================================================================
    // ENGINE 3: Universal WebView JS Bridge (System WebView + Tencent X5 / UC + Shadow DOM / iframe!)
    // =========================================================================
    private Method findEvalJsMethod(Class<?> cls) {
        for (Method m : cls.getMethods()) {
            if (!"evaluateJavascript".equals(m.getName())) continue;
            Class<?>[] pts = m.getParameterTypes();
            if (pts.length == 2 && pts[0] == String.class && pts[1].isInterface()) {
                return m;
            }
        }
        return null;
    }

    private boolean isWebViewLike(View v) {
        if (v instanceof WebView) return true;
        return findEvalJsMethod(v.getClass()) != null;
    }

    private void collectWebViews(View v, List<View> out) {
        if (v == null || v.getVisibility() != View.VISIBLE) return;
        if (isWebViewLike(v)) out.add(v);
        if (v instanceof ViewGroup) {
            ViewGroup vg = (ViewGroup) v;
            for (int i = 0; i < vg.getChildCount(); i++) collectWebViews(vg.getChildAt(i), out);
        }
    }

    private JSONObject cmdWebList() throws Exception {
        Activity a = requireActivity();
        return runOnUi(() -> {
            List<View> wvs = new ArrayList<>();
            for (View rv : getAllRootViews(a)) collectWebViews(rv, wvs);
            JSONArray arr = new JSONArray();
            for (int i = 0; i < wvs.size(); i++) {
                View wv = wvs.get(i);
                JSONObject o = new JSONObject();
                o.put("index", i);
                o.put("cls", wv.getClass().getName());
                o.put("engine", (wv instanceof WebView) ? "androidWebView"
                        : (wv.getClass().getName().contains("smtt") ? "tencentX5" : "customWebView"));
                o.put("id", viewIdName(wv));
                int[] loc = new int[2];
                wv.getLocationOnScreen(loc);
                o.put("bounds", new JSONArray(new int[]{loc[0], loc[1], loc[0] + wv.getWidth(), loc[1] + wv.getHeight()}));
                if (wv instanceof WebView) {
                    WebView std = (WebView) wv;
                    o.put("url", std.getUrl() != null ? std.getUrl() : "");
                    o.put("title", std.getTitle() != null ? std.getTitle() : "");
                    o.put("progress", std.getProgress());
                } else {
                    try { o.put("url", String.valueOf(wv.getClass().getMethod("getUrl").invoke(wv))); } catch (Throwable ignored) {}
                    try { o.put("title", String.valueOf(wv.getClass().getMethod("getTitle").invoke(wv))); } catch (Throwable ignored) {}
                }
                arr.put(o);
            }
            JSONObject r = new JSONObject();
            r.put("ok", true);
            r.put("count", arr.length());
            r.put("webviews", arr);
            return r;
        });
    }

    private String evalJsOnWebView(int index, String js) throws Exception {
        Activity a = requireActivity();
        CountDownLatch latch = new CountDownLatch(1);
        AtomicReference<String> resRef = new AtomicReference<>();
        AtomicReference<Throwable> errRef = new AtomicReference<>();

        new Handler(Looper.getMainLooper()).post(() -> {
            try {
                List<View> wvs = new ArrayList<>();
                for (View rv : getAllRootViews(a)) collectWebViews(rv, wvs);
                if (index < 0 || index >= wvs.size()) {
                    throw new IllegalArgumentException("WebView index " + index + " not found (total=" + wvs.size() + ")");
                }
                View wv = wvs.get(index);
                if (wv instanceof WebView) {
                    ((WebView) wv).evaluateJavascript(js, val -> {
                        resRef.set(val);
                        latch.countDown();
                    });
                } else {
                    Method evalM = findEvalJsMethod(wv.getClass());
                    if (evalM == null) {
                        throw new NoSuchMethodException("No evaluateJavascript(String, Callback) on " + wv.getClass().getName());
                    }
                    Class<?> cbIface = evalM.getParameterTypes()[1];
                    Object cbObj;
                    if (cbIface == ValueCallback.class) {
                        cbObj = (ValueCallback<String>) val -> {
                            resRef.set(val);
                            latch.countDown();
                        };
                    } else {
                        // Dynamic Proxy seamlessly adapts Tencent X5 (com.tencent.smtt.sdk.ValueCallback), UC, etc.!
                        cbObj = Proxy.newProxyInstance(
                                cbIface.getClassLoader(),
                                new Class<?>[]{cbIface},
                                new InvocationHandler() {
                                    @Override
                                    public Object invoke(Object proxy, Method method, Object[] args) {
                                        if ("onReceiveValue".equals(method.getName()) && args != null && args.length > 0) {
                                            resRef.set(args[0] != null ? String.valueOf(args[0]) : null);
                                            latch.countDown();
                                        }
                                        return null;
                                    }
                                }
                        );
                    }
                    evalM.invoke(wv, js, cbObj);
                }
            } catch (Throwable t) {
                errRef.set(t);
                latch.countDown();
            }
        });

        if (!latch.await(6, TimeUnit.SECONDS)) {
            throw new RuntimeException("WebView evaluateJavascript timed out (6s)");
        }
        if (errRef.get() != null) {
            Throwable th = errRef.get();
            if (th instanceof Exception) throw (Exception) th;
            throw new RuntimeException(th);
        }
        return resRef.get();
    }

    private JSONObject cmdWebEval(int index, String js) throws Exception {
        String raw = evalJsOnWebView(index, js);
        JSONObject r = new JSONObject();
        r.put("ok", true);
        r.put("raw", raw != null ? raw : JSONObject.NULL);
        // Try parsing JSON-encoded JS result cleanly
        if (raw != null && !raw.equals("null")) {
            try {
                Object parsed = new org.json.JSONTokener(raw).nextValue();
                if (parsed instanceof String) {
                    String s = (String) parsed;
                    if ((s.startsWith("{") && s.endsWith("}")) || (s.startsWith("[") && s.endsWith("]"))) {
                        r.put("result", new org.json.JSONTokener(s).nextValue());
                    } else {
                        r.put("result", s);
                    }
                } else {
                    r.put("result", parsed);
                }
            } catch (Throwable ignored) {
                r.put("result", raw);
            }
        }
        return r;
    }

    private static final String JS_DEEP_ROOTS_HELPER =
            "function __roots(r,d){"
            + "var out=[r]; if(d>4) return out;"
            + "try{"
            + "  var all=r.querySelectorAll('*');"
            + "  for(var i=0;i<all.length;i++){"
            + "    var el=all[i];"
            + "    if(el.shadowRoot) out=out.concat(__roots(el.shadowRoot,d+1));"
            + "    if(el.tagName==='IFRAME'){try{if(el.contentDocument) out=out.concat(__roots(el.contentDocument,d+1));}catch(e){}}"
            + "  }"
            + "}catch(e){}"
            + "return out;}"
            + "function __qsa(s){var rs=__roots(document,0),res=[];for(var i=0;i<rs.length;i++){try{res=res.concat(Array.from(rs[i].querySelectorAll(s)));}catch(e){}}return res;}"
            + "function __qs(s){var rs=__roots(document,0);for(var i=0;i<rs.length;i++){try{var f=rs[i].querySelector(s);if(f)return f;}catch(e){}}return null;}";

    private JSONObject cmdWebDom(int index, String filter) throws Exception {
        String fltJson = JSONObject.quote(filter == null ? "" : filter.toLowerCase());
        String js = "(function(){"
                + JS_DEEP_ROOTS_HELPER
                + "var flt=" + fltJson + ";"
                + "var els=__qsa('a,button,input,textarea,select,[role=\"button\"],[role=\"link\"],[role=\"textbox\"],[contenteditable=\"true\"]');"
                + "var out=[]; var n=0;"
                + "function sel(el){"
                + "  if(el.id) return '#'+CSS.escape(el.id);"
                + "  if(el.name) return el.tagName.toLowerCase()+'[name=\"'+el.name.replace(/\"/g,'\\\\\"')+'\"]';"
                + "  var p=[]; var cur=el;"
                + "  while(cur && cur.nodeType===1 && p.length<4){"
                + "    var tag=cur.tagName.toLowerCase();"
                + "    var sibs=cur.parentNode?Array.from(cur.parentNode.children).filter(function(x){return x.tagName===cur.tagName;}):[];"
                + "    if(sibs.length>1) tag+=':nth-of-type('+(sibs.indexOf(cur)+1)+')';"
                + "    p.unshift(tag); cur=cur.parentNode;"
                + "  }"
                + "  return p.join('>');"
                + "}"
                + "for(var i=0;i<els.length && out.length<80;i++){"
                + "  var e=els[i]; var r=e.getBoundingClientRect();"
                + "  if(r.width<=0||r.height<=0) continue;"
                + "  var txt=(e.innerText||e.textContent||'').trim().replace(/\\s+/g,' ').slice(0,100);"
                + "  var ph=(e.getAttribute('placeholder')||'').trim();"
                + "  var ar=(e.getAttribute('aria-label')||'').trim();"
                + "  var val=(e.value!==undefined && e.type!=='password')?String(e.value).slice(0,60):'';"
                + "  var hay=(txt+' '+ph+' '+ar+' '+(e.id||'')+' '+(e.name||'')+' '+e.tagName).toLowerCase();"
                + "  if(flt && hay.indexOf(flt)<0) continue;"
                + "  n++;"
                + "  var o={ref:'@w'+n,tag:e.tagName.toLowerCase(),selector:sel(e)};"
                + "  if(e.type) o.type=e.type;"
                + "  if(e.id) o.id=e.id;"
                + "  if(e.name) o.name=e.name;"
                + "  if(txt) o.text=txt;"
                + "  if(ph) o.placeholder=ph;"
                + "  if(ar) o.aria=ar;"
                + "  if(val) o.value=val;"
                + "  out.push(o);"
                + "}"
                + "return JSON.stringify({url:location.href,title:document.title,count:out.length,elements:out});"
                + "})()";
        return cmdWebEval(index, js);
    }

    private JSONObject cmdWebClick(int index, String selector, String text) throws Exception {
        String selQ = JSONObject.quote(selector == null ? "" : selector);
        String txtQ = JSONObject.quote(text == null ? "" : text.toLowerCase());
        String js = "(function(){"
                + JS_DEEP_ROOTS_HELPER
                + "var el=null; var sel=" + selQ + "; var txt=" + txtQ + ";"
                + "if(sel) el=__qs(sel);"
                + "if(!el && txt){"
                + "  var all=__qsa('a,button,input,span,div,[role=\"button\"]');"
                + "  for(var i=0;i<all.length;i++){"
                + "    var r=all[i].getBoundingClientRect(); if(r.width<=0||r.height<=0) continue;"
                + "    var t=(all[i].innerText||all[i].getAttribute('aria-label')||'').trim().toLowerCase();"
                + "    if(t && t.indexOf(txt)>=0){ el=all[i]; break; }"
                + "  }"
                + "}"
                + "if(!el) return JSON.stringify({clicked:false,error:'not found'});"
                + "el.scrollIntoView({block:'center'}); el.click();"
                + "return JSON.stringify({clicked:true,tag:el.tagName.toLowerCase(),text:(el.innerText||'').trim().slice(0,80)});"
                + "})()";
        return cmdWebEval(index, js);
    }

    private JSONObject cmdWebType(int index, String selector, String placeholder, String value, boolean clear) throws Exception {
        String selQ = JSONObject.quote(selector == null ? "" : selector);
        String phQ = JSONObject.quote(placeholder == null ? "" : placeholder.toLowerCase());
        String valQ = JSONObject.quote(value == null ? "" : value);
        String js = "(function(){"
                + JS_DEEP_ROOTS_HELPER
                + "var el=null; var sel=" + selQ + "; var ph=" + phQ + "; var val=" + valQ + ";"
                + "if(sel) el=__qs(sel);"
                + "if(!el && ph){"
                + "  var ins=__qsa('input,textarea');"
                + "  for(var i=0;i<ins.length;i++){"
                + "    var p=((ins[i].placeholder||'')+' '+(ins[i].getAttribute('aria-label')||'')+' '+(ins[i].name||'')).toLowerCase();"
                + "    if(p.indexOf(ph)>=0){ el=ins[i]; break; }"
                + "  }"
                + "}"
                + "if(!el) return JSON.stringify({typed:false,error:'input not found'});"
                + "el.focus();"
                + "var proto=el.tagName==='TEXTAREA'?HTMLTextAreaElement.prototype:HTMLInputElement.prototype;"
                + "var setter=Object.getOwnPropertyDescriptor(proto,'value').set;"
                + "var nv=" + (clear ? "val" : "(el.value+val)") + ";"
                + "setter.call(el, nv);"
                + "el.dispatchEvent(new Event('input',{bubbles:true}));"
                + "el.dispatchEvent(new Event('change',{bubbles:true}));"
                + "return JSON.stringify({typed:true,name:el.name||el.id||'',valueNow:el.value});"
                + "})()";
        return cmdWebEval(index, js);
    }

    // =========================================================================
    // Prefs / Reflection / Activity / Back
    // =========================================================================
    private JSONObject cmdPrefs(JSONObject req) throws Exception {
        if (mApp == null) throw new IllegalStateException("Application not attached");
        String action = req.optString("action", "list");
        JSONObject r = new JSONObject();
        r.put("ok", true);
        if ("list".equals(action)) {
            File dir = new File(mApp.getApplicationInfo().dataDir, "shared_prefs");
            JSONArray names = new JSONArray();
            File[] files = dir.listFiles();
            if (files != null) {
                for (File f : files) {
                    String fn = f.getName();
                    if (fn.endsWith(".xml")) names.put(fn.substring(0, fn.length() - 4));
                }
            }
            r.put("prefs", names);
            return r;
        }
        String name = req.optString("name", "");
        SharedPreferences sp = mApp.getSharedPreferences(name, Context.MODE_PRIVATE);
        Map<String, ?> all = sp.getAll();
        JSONObject data = new JSONObject();
        for (Map.Entry<String, ?> e : all.entrySet()) {
            data.put(e.getKey(), String.valueOf(e.getValue()));
        }
        r.put("name", name);
        r.put("entries", data);
        return r;
    }

    private Object resolveReflectTarget(String target) throws Exception {
        if ("activity".equalsIgnoreCase(target)) return requireActivity();
        if ("app".equalsIgnoreCase(target) || "application".equalsIgnoreCase(target)) {
            if (mApp == null) throw new IllegalStateException("Application not attached");
            return mApp;
        }
        if (target.startsWith("@v")) {
            int idx = Integer.parseInt(target.substring(2)) - 1;
            List<WeakReference<View>> refs = mLastViewRefs;
            if (idx >= 0 && idx < refs.size()) {
                View v = refs.get(idx).get();
                if (v != null) return v;
            }
            throw new IllegalArgumentException("View ref expired or out of range: " + target);
        }
        ClassLoader cl = mApp != null ? mApp.getClassLoader() : getClass().getClassLoader();
        return Class.forName(target, false, cl);
    }

    private JSONObject cmdReflect(JSONObject req) throws Exception {
        String targetName = req.optString("target", "activity");
        String action = req.optString("action", "methods");
        String filter = req.optString("filter", "").toLowerCase();
        Object obj = resolveReflectTarget(targetName);
        Class<?> cls = (obj instanceof Class<?>) ? (Class<?>) obj : obj.getClass();
        Object instance = (obj instanceof Class<?>) ? null : obj;

        JSONObject r = new JSONObject();
        r.put("ok", true);
        r.put("class", cls.getName());

        if ("fields".equals(action)) {
            JSONArray arr = new JSONArray();
            Class<?> cur = cls;
            int depth = 0;
            while (cur != null && cur != Object.class && depth < 3) {
                for (Field f : cur.getDeclaredFields()) {
                    if (!filter.isEmpty() && !f.getName().toLowerCase().contains(filter)) continue;
                    f.setAccessible(true);
                    JSONObject fo = new JSONObject();
                    fo.put("name", f.getName());
                    fo.put("type", f.getType().getSimpleName());
                    fo.put("owner", cur.getSimpleName());
                    try {
                        Object val = Modifier.isStatic(f.getModifiers()) ? f.get(null) : (instance != null ? f.get(instance) : "<instance-required>");
                        String sv = String.valueOf(val);
                        fo.put("value", sv.length() > 140 ? sv.substring(0, 140) : sv);
                    } catch (Throwable e) {
                        fo.put("value", "<err:" + e.getClass().getSimpleName() + ">");
                    }
                    arr.put(fo);
                    if (arr.length() >= 80) break;
                }
                if (arr.length() >= 80) break;
                cur = cur.getSuperclass();
                depth++;
            }
            r.put("fields", arr);
            return r;
        }

        if ("methods".equals(action)) {
            JSONArray arr = new JSONArray();
            Class<?> cur = cls;
            int depth = 0;
            while (cur != null && cur != Object.class && depth < 3) {
                for (Method m : cur.getDeclaredMethods()) {
                    if (!filter.isEmpty() && !m.getName().toLowerCase().contains(filter)) continue;
                    StringBuilder sig = new StringBuilder();
                    sig.append(m.getReturnType().getSimpleName()).append(" ").append(m.getName()).append("(");
                    Class<?>[] pts = m.getParameterTypes();
                    for (int i = 0; i < pts.length; i++) {
                        if (i > 0) sig.append(", ");
                        sig.append(pts[i].getSimpleName());
                    }
                    sig.append(")");
                    arr.put(sig.toString());
                    if (arr.length() >= 100) break;
                }
                if (arr.length() >= 100) break;
                cur = cur.getSuperclass();
                depth++;
            }
            r.put("methods", arr);
            return r;
        }

        if ("call".equals(action)) {
            String member = req.optString("member", "");
            JSONArray jargs = req.optJSONArray("args");
            int argc = jargs != null ? jargs.length() : 0;
            Method matched = null;
            Class<?> cur = cls;
            while (cur != null && matched == null) {
                for (Method m : cur.getDeclaredMethods()) {
                    if (m.getName().equals(member) && m.getParameterTypes().length == argc) {
                        matched = m;
                        break;
                    }
                }
                cur = cur.getSuperclass();
            }
            if (matched == null) throw new NoSuchMethodException(cls.getName() + "." + member + "/" + argc);
            final Method fMethod = matched;
            fMethod.setAccessible(true);
            Object[] callArgs = new Object[argc];
            Class<?>[] pts = fMethod.getParameterTypes();
            for (int i = 0; i < argc; i++) {
                if (pts[i] == int.class || pts[i] == Integer.class) callArgs[i] = jargs.getInt(i);
                else if (pts[i] == boolean.class || pts[i] == Boolean.class) callArgs[i] = jargs.getBoolean(i);
                else if (pts[i] == long.class || pts[i] == Long.class) callArgs[i] = jargs.getLong(i);
                else callArgs[i] = jargs.getString(i);
            }
            Object ret = runOnUi(() -> fMethod.invoke(Modifier.isStatic(fMethod.getModifiers()) ? null : instance, callArgs));
            r.put("method", fMethod.getName());
            r.put("result", ret != null ? String.valueOf(ret) : JSONObject.NULL);
            return r;
        }

        throw new IllegalArgumentException("Unknown reflect action: " + action);
    }

    private JSONObject cmdActivity(JSONObject req) throws Exception {
        String action = req.optString("action", "start");
        if ("finish".equals(action)) {
            Activity a = requireActivity();
            return runOnUi(() -> {
                a.finish();
                JSONObject r = new JSONObject();
                r.put("ok", true);
                r.put("finished", a.getClass().getName());
                return r;
            });
        }
        if ("start".equals(action)) {
            if (mApp == null) throw new IllegalStateException("Application not attached");
            String className = req.optString("className", "");
            String actName = req.optString("intentAction", "");
            String uri = req.optString("uri", "");
            Intent intent = new Intent();
            if (!className.isEmpty()) intent.setClassName(mApp, className);
            if (!actName.isEmpty()) intent.setAction(actName);
            if (!uri.isEmpty()) intent.setData(Uri.parse(uri));
            intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            return runOnUi(() -> {
                mApp.startActivity(intent);
                JSONObject r = new JSONObject();
                r.put("ok", true);
                r.put("started", !className.isEmpty() ? className : actName);
                return r;
            });
        }
        throw new IllegalArgumentException("Unknown activity action: " + action);
    }

    private JSONObject cmdBack() throws Exception {
        Activity a = requireActivity();
        return runOnUi(() -> {
            a.onBackPressed();
            JSONObject r = new JSONObject();
            r.put("ok", true);
            r.put("backOn", a.getClass().getName());
            return r;
        });
    }

    private JSONObject cmdClip(JSONObject req) throws Exception {
        String action = req.optString("action", "get");
        String text = req.optString("text", "");
        Context ctx = mApp;
        if (ctx == null) {
            Activity a = requireActivity();
            if (a != null) ctx = a.getApplicationContext();
        }
        if (ctx == null) throw new IllegalStateException("No Context available for clipboard");
        final Context fctx = ctx;
        return runOnUi(() -> {
            android.content.ClipboardManager cm =
                    (android.content.ClipboardManager) fctx.getSystemService(Context.CLIPBOARD_SERVICE);
            JSONObject r = new JSONObject();
            if ("set".equals(action)) {
                cm.setPrimaryClip(android.content.ClipData.newPlainText("cli", text));
                r.put("ok", true);
                r.put("action", "set");
                r.put("text", text);
                return r;
            }
            String cur = "";
            android.content.ClipData cd = cm.getPrimaryClip();
            if (cd != null && cd.getItemCount() > 0) {
                CharSequence cs = cd.getItemAt(0).coerceToText(fctx);
                if (cs != null) cur = cs.toString();
            }
            r.put("ok", true);
            r.put("action", "get");
            r.put("text", cur);
            return r;
        });
    }

    // Standalone app_process helper for system clipboard access when no scoped app is in foreground
    public static void main(String[] args) {
        try {
            if (args.length < 2 || !"clip".equals(args[0])) {
                System.out.println("{\"ok\":false,\"error\":\"Usage: clip get|set\"}");
                return;
            }
            String action = args[1];
            Class<?> smCls = Class.forName("android.os.ServiceManager");
            android.os.IBinder binder = (android.os.IBinder) smCls.getMethod("getService", String.class).invoke(null, "clipboard");
            if (binder == null) {
                System.out.println("{\"ok\":false,\"error\":\"clipboard service unavailable\"}");
                return;
            }
            Class<?> stubCls = Class.forName("android.content.IClipboard$Stub");
            Object svc = stubCls.getMethod("asInterface", android.os.IBinder.class).invoke(null, binder);
            String callingPkg = "com.android.shell";

            if ("set".equals(action)) {
                java.io.ByteArrayOutputStream baos = new java.io.ByteArrayOutputStream();
                byte[] buf = new byte[4096];
                int n;
                while ((n = System.in.read(buf)) > 0) baos.write(buf, 0, n);
                String text = new String(baos.toByteArray(), StandardCharsets.UTF_8);
                android.content.ClipData cd = android.content.ClipData.newPlainText("cli", text);
                boolean invoked = false;
                for (Method m : svc.getClass().getMethods()) {
                    if (!"setPrimaryClip".equals(m.getName())) continue;
                    Class<?>[] pts = m.getParameterTypes();
                    Object[] callArgs = new Object[pts.length];
                    callArgs[0] = cd;
                    int strIdx = 0;
                    boolean okSig = true;
                    for (int i = 1; i < pts.length; i++) {
                        if (pts[i] == String.class) {
                            callArgs[i] = (strIdx++ == 0) ? callingPkg : null;
                        } else if (pts[i] == int.class) {
                            callArgs[i] = 0;
                        } else {
                            okSig = false;
                            break;
                        }
                    }
                    if (okSig) {
                        m.invoke(svc, callArgs);
                        invoked = true;
                        break;
                    }
                }
                JSONObject r = new JSONObject();
                r.put("ok", invoked);
                r.put("action", "set");
                r.put("text", text);
                if (!invoked) r.put("error", "setPrimaryClip overload not matched");
                System.out.println(r.toString());
            } else {
                android.content.ClipData cd = null;
                boolean invoked = false;
                for (Method m : svc.getClass().getMethods()) {
                    if (!"getPrimaryClip".equals(m.getName())) continue;
                    Class<?>[] pts = m.getParameterTypes();
                    Object[] callArgs = new Object[pts.length];
                    int strIdx = 0;
                    boolean okSig = true;
                    for (int i = 0; i < pts.length; i++) {
                        if (pts[i] == String.class) {
                            callArgs[i] = (strIdx++ == 0) ? callingPkg : null;
                        } else if (pts[i] == int.class) {
                            callArgs[i] = 0;
                        } else {
                            okSig = false;
                            break;
                        }
                    }
                    if (okSig) {
                        cd = (android.content.ClipData) m.invoke(svc, callArgs);
                        invoked = true;
                        break;
                    }
                }
                String text = "";
                if (cd != null && cd.getItemCount() > 0) {
                    CharSequence cs = cd.getItemAt(0).getText();
                    if (cs == null && cd.getItemAt(0).getHtmlText() != null) cs = cd.getItemAt(0).getHtmlText();
                    if (cs != null) text = cs.toString();
                }
                JSONObject r = new JSONObject();
                r.put("ok", invoked);
                r.put("action", "get");
                r.put("text", text);
                if (!invoked) r.put("error", "getPrimaryClip overload not matched");
                System.out.println(r.toString());
            }
        } catch (Throwable t) {
            Throwable c = (t.getCause() != null) ? t.getCause() : t;
            String msg = c.getClass().getSimpleName() + ": " + c.getMessage();
            System.out.println("{\"ok\":false,\"error\":\"" + msg.replace("\\", "\\\\").replace("\"", "\\\"").replace("\n", " ") + "\"}");
        }
    }
}
