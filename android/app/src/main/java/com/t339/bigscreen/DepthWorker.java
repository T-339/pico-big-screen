package com.t339.bigscreen;

import android.content.Context;
import android.content.res.AssetFileDescriptor;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;

import org.tensorflow.lite.DataType;
import org.tensorflow.lite.Delegate;
import org.tensorflow.lite.Interpreter;
import org.tensorflow.lite.Tensor;
import org.tensorflow.lite.gpu.GpuDelegate;
import org.tensorflow.lite.nnapi.NnApiDelegate;

import com.qualcomm.qti.QnnDelegate;

import java.io.FileInputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.nio.MappedByteBuffer;
import java.nio.channels.FileChannel;
import java.util.ArrayList;
import java.util.List;

/**
 * AI 2D-to-3D: runs the MiDaS depth model on a small copy of the picture whenever the
 * "AI 3D" mode is on, and hands the depth map back to the native renderer, which shifts
 * the picture differently for each eye.
 *
 * v0.4: the model no longer runs on the GPU (it was slowing the headset's own drawing down).
 * At start it tries the Snapdragon's AI processors (through NNAPI) and the CPU, with the
 * normal and the 8-bit version of the model, and keeps whichever is fastest.
 */
final class DepthWorker implements Runnable {
    private static final String TAG = "BigScreenDepth";
    static final int SIZE = 256;   // the model's input and output size

    static native boolean nativeDepthWanted();
    static native boolean nativeGetSmallFrame(byte[] rgb);   // SIZE*SIZE*3, sRGB, top-down
    static native void nativeSetDepth(float[] depth, float ms, String info);
    static native String[] nativeNnapiDevices();   // "name|type" for each NNAPI device

    private final Context context;
    private volatile boolean running;
    private Thread thread;

    DepthWorker(Context context) { this.context = context; }

    synchronized void start() {
        if (running) return;
        running = true;
        thread = new Thread(this, "depth");
        thread.start();
    }

    synchronized void stop() {
        running = false;
        if (thread != null) {
            try { thread.join(3000); } catch (InterruptedException ignored) {}
            thread = null;
        }
    }

    private MappedByteBuffer loadModel(String name) {
        try {
            AssetFileDescriptor fd = context.getAssets().openFd(name);
            try (FileInputStream in = new FileInputStream(fd.getFileDescriptor())) {
                return in.getChannel().map(FileChannel.MapMode.READ_ONLY, fd.getStartOffset(), fd.getDeclaredLength());
            }
        } catch (Exception e) {
            return null;   // the 8-bit model is optional
        }
    }

    /** One way of running the model: an interpreter plus its delegate and buffers. */
    private static final class Engine {
        final String name;
        final Interpreter tfl;
        final Delegate delegate;
        final ByteBuffer input, output;
        final Tensor inT, outT;
        final boolean channelsFirst;
        float ms;

        Engine(String name, MappedByteBuffer model, Delegate delegate, int threads) {
            this.name = name;
            this.delegate = delegate;
            Interpreter.Options o = new Interpreter.Options();
            if (delegate != null) o.addDelegate(delegate);
            o.setNumThreads(threads);
            tfl = new Interpreter(model, o);
            inT = tfl.getInputTensor(0);
            outT = tfl.getOutputTensor(0);
            int[] s = inT.shape();
            channelsFirst = s.length == 4 && s[1] == 3;
            input = ByteBuffer.allocateDirect(inT.numBytes()).order(ByteOrder.nativeOrder());
            output = ByteBuffer.allocateDirect(outT.numBytes()).order(ByteOrder.nativeOrder());
        }

        void close() {
            try { tfl.close(); } catch (Throwable ignored) {}
            if (delegate instanceof NnApiDelegate) ((NnApiDelegate) delegate).close();
            if (delegate instanceof GpuDelegate) ((GpuDelegate) delegate).close();
            if (delegate instanceof QnnDelegate) ((QnnDelegate) delegate).close();
        }

        /** Fills the input from an sRGB byte picture, whatever the model's input type is. */
        void fill(byte[] rgb) {
            int n = SIZE * SIZE;
            input.rewind();
            DataType t = inT.dataType();
            if (t == DataType.FLOAT32) {
                FloatBuffer f = input.asFloatBuffer();
                if (channelsFirst) {
                    for (int c = 0; c < 3; c++) for (int i = 0; i < n; i++) f.put((rgb[i * 3 + c] & 0xff) / 255f);
                } else {
                    for (int i = 0; i < n * 3; i++) f.put((rgb[i] & 0xff) / 255f);
                }
            } else {
                float scale = inT.quantizationParams().getScale();
                int zero = inT.quantizationParams().getZeroPoint();
                if (scale <= 0) { scale = 1f / 255f; zero = t == DataType.INT8 ? -128 : 0; }
                boolean signed = t == DataType.INT8;
                for (int k = 0; k < n * 3; k++) {
                    int i = channelsFirst ? (k % n) : k / 3, c = channelsFirst ? k / n : k % 3;
                    float x = (rgb[i * 3 + c] & 0xff) / 255f;
                    int q = Math.round(x / scale) + zero;
                    q = signed ? Math.max(-128, Math.min(127, q)) : Math.max(0, Math.min(255, q));
                    input.put((byte) q);
                }
            }
            input.rewind();
        }

        void run() {
            input.rewind();
            output.rewind();
            tfl.run(input, output);
            output.rewind();
        }

        /** Copies the output into depth[] as floats (bigger = nearer). */
        void read(float[] depth) {
            int m = Math.min(outT.numElements(), depth.length);
            DataType t = outT.dataType();
            if (t == DataType.FLOAT32) {
                FloatBuffer o = output.asFloatBuffer();
                for (int i = 0; i < m; i++) depth[i] = o.get(i);
            } else {
                float scale = outT.quantizationParams().getScale();
                int zero = outT.quantizationParams().getZeroPoint();
                if (scale <= 0) scale = 1;
                boolean signed = t == DataType.INT8;
                for (int i = 0; i < m; i++) {
                    int v = signed ? output.get(i) : (output.get(i) & 0xff);
                    depth[i] = (v - zero) * scale;
                }
            }
        }
    }

    private String lastError = "";

    private Engine tryEngine(String name, MappedByteBuffer model, Delegate delegate, int threads, byte[] testPicture) {
        lastError = "";
        if (model == null) { lastError = "no model"; return null; }
        Engine e = null;
        try {
            e = new Engine(name, model, delegate, threads);
            e.fill(testPicture);
            e.run();                           // first run includes set-up time
            long t0 = SystemClock.elapsedRealtimeNanos();
            for (int i = 0; i < 3; i++) e.run();
            e.ms = (SystemClock.elapsedRealtimeNanos() - t0) / 3e6f;
            Log.i(TAG, "Engine " + name + ": " + e.ms + " ms");
            return e;
        } catch (Throwable t) {
            Log.w(TAG, "Engine " + name + " unavailable: " + t);
            String m = t.getMessage() == null ? t.getClass().getSimpleName() : t.getMessage();
            m = m.replace('\n', ' ');
            lastError = m.length() > 70 ? m.substring(0, 70) + "..." : m;
            if (e != null) e.close();
            else if (delegate instanceof NnApiDelegate) ((NnApiDelegate) delegate).close();
            else if (delegate instanceof GpuDelegate) ((GpuDelegate) delegate).close();
            else if (delegate instanceof QnnDelegate) ((QnnDelegate) delegate).close();
            return null;
        }
    }

    private static NnApiDelegate nnapi(String accelerator, boolean fp16) {
        NnApiDelegate.Options o = new NnApiDelegate.Options();
        o.setExecutionPreference(NnApiDelegate.Options.EXECUTION_PREFERENCE_SUSTAINED_SPEED);
        o.setAllowFp16(fp16);
        o.setUseNnapiCpu(false);
        if (accelerator != null) o.setAcceleratorName(accelerator);
        return new NnApiDelegate(o);
    }

    /** Tries every non-GPU way of running the model and keeps the fastest. */
    private Engine pickEngine(StringBuilder report) {
        MappedByteBuffer fp = loadModel("midas.tflite"), q8 = loadModel("midas_q.tflite");
        byte[] test = new byte[SIZE * SIZE * 3];
        for (int i = 0; i < test.length; i++) test[i] = (byte) ((i * 37) & 0xff);
        List<Engine> found = new ArrayList<>();
        // Every NNAPI device the headset reports, except the GPU (that slows the headset's drawing).
        List<String[]> plan = new ArrayList<>();
        StringBuilder devs = new StringBuilder();
        String[] list = new String[0];
        try { list = nativeNnapiDevices(); } catch (Throwable ignored) {}
        for (String d : list) {
            String[] nt = d.split("\\|");
            devs.append(nt[0]).append(' ');
            if (nt.length > 1 && (nt[1].equals("3") || nt[1].equals("2"))) continue;   // GPU / NNAPI's own CPU
            plan.add(new String[]{"8-bit on " + nt[0], "q", nt[0]});
            plan.add(new String[]{"float on " + nt[0], "f", nt[0]});
        }
        report.append("NNAPI devices: ").append(devs.length() == 0 ? "none" : devs.toString().trim()).append("; ");
        // Qualcomm's own runtime on the Hexagon DSP (the XR2's AI processor), 8-bit model only.
        // First a tiny one-layer model: tells whether the DSP can be used at all, separately from MiDaS.
        if (!new java.io.File(context.getFilesDir(), "qnn_trying").exists()) report.append(probeDsp()).append("; ");
        // If trying it ever crashes the app, a marker file left behind makes the next start skip it.
        java.io.File marker = new java.io.File(context.getFilesDir(), "qnn_trying");
        boolean crashedBefore = marker.exists();
        if (crashedBefore) report.append("AI chip via Qualcomm: skipped (it crashed the app last time); ");
        String[][] qnn = {{"AI chip via Qualcomm (unsigned)", "UNSIGNED"}, {"AI chip via Qualcomm (adaptive)", "ADAPTIVE"}};
        if (!crashedBefore) try { marker.createNewFile(); } catch (Exception ignored) {}
        for (String[] qv : qnn) {
            if (!running || q8 == null || crashedBefore) break;
            Engine e = null;
            QnnDelegate d = null;
            try {
                d = qnnDsp(qv[1].equals("UNSIGNED"));
                e = tryEngine(qv[0], q8, d, 2, test);
            } catch (Throwable t) {
                String m = t.getMessage() == null ? t.getClass().getSimpleName() : t.getMessage();
                lastError = m.length() > 70 ? m.substring(0, 70) + "..." : m;
                if (d != null) try { d.close(); } catch (Throwable ignored) {}
            }
            if (e != null) found.add(e);
            report.append(qv[0]).append(": ").append(e == null ? "n/a (" + lastError + ")" : String.format("%.0f ms", e.ms)).append("; ");
            if (e != null) break;   // one working DSP session is enough
        }
        if (!crashedBefore) marker.delete();
        saveDiagnostics(report.toString());
        plan.add(new String[]{"8-bit on CPU", "q", "cpu"});
        plan.add(new String[]{"CPU", "f", "cpu"});
        for (String[] p : plan) {
            if (!running) break;
            MappedByteBuffer m = p[1].equals("q") ? q8 : fp;
            Engine e = null;
            if (p[2].equals("cpu")) e = tryEngine(p[0], m, null, 2, test);
            else if (m != null) {
                NnApiDelegate d = safeNnapi(p[2], p[1].equals("f"));
                if (d != null) e = tryEngine(p[0], m, d, 2, test);
                else lastError = "delegate failed to start";
            } else lastError = "no model";
            if (e != null) found.add(e);
            report.append(p[0]).append(": ").append(e == null ? "n/a (" + lastError + ")" : String.format("%.0f ms", e.ms)).append("; ");
        }
        Engine best = null;
        for (Engine e : found) if (best == null || e.ms < best.ms) best = e;
        for (Engine e : found) if (e != best) e.close();
        if (best == null) {
            // Last resort: the GPU (old behaviour, slows the headset down).
            Engine g = null;
            try { g = tryEngine("GPU", fp, new GpuDelegate(), 1, test); } catch (Throwable ignored) {}
            best = g;
        }
        return best;
    }

    private QnnDelegate qnnDsp(boolean unsigned) {
        QnnDelegate.Options o = new QnnDelegate.Options();
        o.setBackendType(QnnDelegate.Options.BackendType.DSP_BACKEND);
        o.setSkelLibraryDir(context.getApplicationInfo().nativeLibraryDir);
        o.setDspOptions(QnnDelegate.Options.DspPerformanceMode.DSP_PERFORMANCE_SUSTAINED_HIGH_PERFORMANCE,
                unsigned ? QnnDelegate.Options.DspPdSession.DSP_PD_SESSION_UNSIGNED
                         : QnnDelegate.Options.DspPdSession.DSP_PD_SESSION_ADAPTIVE);
        o.setLogLevel(QnnDelegate.Options.LogLevel.LOG_LEVEL_INFO);
        return new QnnDelegate(o);
    }

    /** Runs the tiny test model on the DSP. */
    private String probeDsp() {
        MappedByteBuffer m = loadModel("dsp_probe.tflite");
        if (m == null) return "DSP test model: missing";
        java.io.File marker = new java.io.File(context.getFilesDir(), "qnn_trying");
        try { marker.createNewFile(); } catch (Exception ignored) {}
        QnnDelegate d = null;
        Interpreter tfl = null;
        try {
            d = qnnDsp(true);
            Interpreter.Options o = new Interpreter.Options();
            o.addDelegate(d);
            tfl = new Interpreter(m, o);
            ByteBuffer in = ByteBuffer.allocateDirect(tfl.getInputTensor(0).numBytes()).order(ByteOrder.nativeOrder());
            ByteBuffer out = ByteBuffer.allocateDirect(tfl.getOutputTensor(0).numBytes()).order(ByteOrder.nativeOrder());
            tfl.run(in, out);
            long t0 = SystemClock.elapsedRealtimeNanos();
            for (int i = 0; i < 5; i++) { in.rewind(); out.rewind(); tfl.run(in, out); }
            return String.format("DSP test model: WORKS (%.1f ms)", (SystemClock.elapsedRealtimeNanos() - t0) / 5e6);
        } catch (Throwable t) {
            String msg = t.getMessage() == null ? t.getClass().getSimpleName() : t.getMessage().replace('\n', ' ');
            return "DSP test model: failed (" + (msg.length() > 70 ? msg.substring(0, 70) + "..." : msg) + ")";
        } finally {
            if (tfl != null) tfl.close();
            if (d != null) try { d.close(); } catch (Throwable ignored) {}
            marker.delete();
        }
    }

    /**
     * Saves the engine test results plus this app's own log lines about Qualcomm/DSP to
     * /sdcard/Android/data/com.t339.bigscreen/files/ai3d_test.txt, where Pico Bridge can read them.
     */
    private void saveDiagnostics(String report) {
        try {
            java.io.File dir = context.getExternalFilesDir(null);
            if (dir == null) return;
            StringBuilder sb = new StringBuilder("Engines: ").append(report.replace("; ", "\n  ")).append("\n\nLog:\n");
            java.lang.Process p = Runtime.getRuntime().exec(new String[]{"logcat", "-d", "-v", "time",
                    "--pid=" + android.os.Process.myPid()});
            java.io.BufferedReader r = new java.io.BufferedReader(new java.io.InputStreamReader(p.getInputStream()));
            java.util.ArrayDeque<String> keep = new java.util.ArrayDeque<>();
            java.util.regex.Pattern want = java.util.regex.Pattern.compile("(?i)qnn|dsp|rpc|skel|stub|delegate|tflite|BigScreenDepth|hexagon|libcdsp");
            for (String line; (line = r.readLine()) != null; ) {
                if (want.matcher(line).find()) { keep.add(line); if (keep.size() > 300) keep.removeFirst(); }
            }
            p.destroy();
            for (String l : keep) sb.append(l).append('\n');
            try (java.io.FileWriter w = new java.io.FileWriter(new java.io.File(dir, "ai3d_test.txt"))) { w.write(sb.toString()); }
        } catch (Throwable t) {
            Log.w(TAG, "couldn't save diagnostics", t);
        }
    }

    private static NnApiDelegate safeNnapi(String acc, boolean fp16) {
        try { return nnapi(acc, fp16); } catch (Throwable t) { return null; }
    }

    @Override
    public void run() {
        // Below the drawing thread, so depth never holds up the picture.
        Process.setThreadPriority(Process.THREAD_PRIORITY_BACKGROUND + Process.THREAD_PRIORITY_MORE_FAVORABLE * 4);

        // Wait until AI 3D is actually switched on before testing the engines.
        while (running && !nativeDepthWanted()) SystemClock.sleep(200);
        if (!running) return;
        nativeSetDepth(null, 0, "choosing the fastest way to run the depth model...");
        StringBuilder report = new StringBuilder();
        Engine eng = pickEngine(report);
        Log.i(TAG, "Depth engines: " + report);
        if (eng == null) {
            nativeSetDepth(null, 0, "depth model failed to load (" + report + ")");
            return;
        }
        String info = eng.name + "\n   tested: " + report.toString().replaceAll("; $", "");

        int n = SIZE * SIZE;
        byte[] rgb = new byte[n * 3];
        float[] depth = new float[n];
        float[] smooth = new float[n];
        int[] hist = new int[256];
        boolean haveSmooth = false;
        float lo = 0, hi = 1;

        while (running) {
            if (!nativeDepthWanted() || !nativeGetSmallFrame(rgb)) {
                SystemClock.sleep(haveSmooth ? 3 : 50);
                continue;
            }
            long t0 = SystemClock.elapsedRealtimeNanos();
            try {
                eng.fill(rgb);
                eng.run();
                eng.read(depth);
            } catch (Throwable t) {
                Log.e(TAG, "Depth inference failed", t);
                nativeSetDepth(null, 0, "inference failed: " + t.getMessage());
                SystemClock.sleep(1000);
                continue;
            }
            // MiDaS gives relative inverse depth (bigger = nearer). Normalise to 0..1 using the 2nd and 98th
            // percentiles (so a few odd pixels don't stretch everything), changing the range slowly so the
            // depth doesn't pump, and never stretching a nearly flat scene into full 3D.
            float fmin = Float.MAX_VALUE, fmax = -Float.MAX_VALUE;
            for (int i = 0; i < n; i++) { fmin = Math.min(fmin, depth[i]); fmax = Math.max(fmax, depth[i]); }
            float span = Math.max(1e-6f, fmax - fmin);
            java.util.Arrays.fill(hist, 0);
            for (int i = 0; i < n; i++) hist[Math.min(255, (int) ((depth[i] - fmin) / span * 255f))]++;
            int acc = 0, pLo = 0, pHi = 255;
            for (int b = 0; b < 256; b++) { acc += hist[b]; if (acc >= n * 0.02f) { pLo = b; break; } }
            acc = 0;
            for (int b = 255; b >= 0; b--) { acc += hist[b]; if (acc >= n * 0.02f) { pHi = b; break; } }
            float flo = fmin + span * pLo / 255f, fhi = fmin + span * (pHi + 1) / 255f;
            if (!haveSmooth) { lo = flo; hi = fhi; }
            else { lo += (flo - lo) * 0.1f; hi += (fhi - hi) * 0.1f; }
            float range = Math.max(1e-6f, hi - lo);
            for (int i = 0; i < n; i++) {
                float d = Math.max(0f, Math.min(1f, (depth[i] - lo) / range));
                // Mostly the new map (less lag); keep a little of the old one to calm flicker,
                // but follow big changes (something moved) straight away.
                if (haveSmooth && Math.abs(d - smooth[i]) < 0.15f) d = smooth[i] * 0.3f + d * 0.7f;
                smooth[i] = d;
            }
            haveSmooth = true;
            float ms = (SystemClock.elapsedRealtimeNanos() - t0) / 1e6f;
            nativeSetDepth(smooth, ms, info);
        }
        eng.close();
    }
}
