package com.t339.bigscreen;

import android.content.Context;
import android.content.res.AssetFileDescriptor;
import android.os.SystemClock;
import android.util.Log;

import org.tensorflow.lite.DataType;
import org.tensorflow.lite.Interpreter;
import org.tensorflow.lite.Tensor;
import org.tensorflow.lite.gpu.GpuDelegate;

import java.io.FileInputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.nio.MappedByteBuffer;
import java.nio.channels.FileChannel;

/**
 * AI 2D-to-3D: runs the MiDaS depth model on a small copy of the picture whenever the
 * "AI 3D" mode is on, and hands the depth map back to the native renderer, which shifts
 * the picture differently for each eye.
 */
final class DepthWorker implements Runnable {
    private static final String TAG = "BigScreenDepth";
    static final int SIZE = 256;   // the model's input and output size

    static native boolean nativeDepthWanted();
    static native boolean nativeGetSmallFrame(byte[] rgb);   // SIZE*SIZE*3, sRGB, top-down
    static native void nativeSetDepth(float[] depth, float ms, String info);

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
            try { thread.join(2000); } catch (InterruptedException ignored) {}
            thread = null;
        }
    }

    private MappedByteBuffer loadModel() throws Exception {
        AssetFileDescriptor fd = context.getAssets().openFd("midas.tflite");
        try (FileInputStream in = new FileInputStream(fd.getFileDescriptor())) {
            return in.getChannel().map(FileChannel.MapMode.READ_ONLY, fd.getStartOffset(), fd.getDeclaredLength());
        }
    }

    @Override
    public void run() {
        Interpreter tfl = null;
        GpuDelegate gpu = null;
        String info;
        try {
            MappedByteBuffer model = loadModel();
            try {
                gpu = new GpuDelegate();
                tfl = new Interpreter(model, new Interpreter.Options().addDelegate(gpu));
                info = "GPU";
            } catch (Throwable t) {
                Log.w(TAG, "GPU delegate unavailable, using CPU", t);
                if (gpu != null) { gpu.close(); gpu = null; }
                tfl = new Interpreter(model, new Interpreter.Options().setNumThreads(4));
                info = "CPU";
            }
        } catch (Throwable t) {
            Log.e(TAG, "Couldn't load depth model", t);
            nativeSetDepth(null, 0, "model failed to load: " + t.getMessage());
            return;
        }

        Tensor inT = tfl.getInputTensor(0), outT = tfl.getOutputTensor(0);
        int[] inShape = inT.shape();
        // Layout: [1,256,256,3] (channels last) or [1,3,256,256] (channels first).
        boolean channelsFirst = inShape.length == 4 && inShape[1] == 3;
        boolean inFloat = inT.dataType() == DataType.FLOAT32;
        info += " in" + java.util.Arrays.toString(inShape) + (inFloat ? "f" : "q")
                + " out" + java.util.Arrays.toString(outT.shape());
        Log.i(TAG, "Depth model ready: " + info);

        int n = SIZE * SIZE;
        byte[] rgb = new byte[n * 3];
        ByteBuffer input = ByteBuffer.allocateDirect(n * 3 * (inFloat ? 4 : 1)).order(ByteOrder.nativeOrder());
        int outCount = outT.numElements();
        ByteBuffer output = ByteBuffer.allocateDirect(outT.numBytes()).order(ByteOrder.nativeOrder());
        float[] depth = new float[n];
        float[] smooth = new float[n];
        boolean haveSmooth = false;
        float lo = 0, hi = 1;

        while (running) {
            if (!nativeDepthWanted() || !nativeGetSmallFrame(rgb)) {
                SystemClock.sleep(haveSmooth ? 5 : 50);
                continue;
            }
            long t0 = SystemClock.elapsedRealtimeNanos();
            input.rewind();
            if (inFloat) {
                FloatBuffer f = input.asFloatBuffer();
                if (channelsFirst) {
                    for (int c = 0; c < 3; c++)
                        for (int i = 0; i < n; i++) f.put((rgb[i * 3 + c] & 0xff) / 255f);
                } else {
                    for (int i = 0; i < n * 3; i++) f.put((rgb[i] & 0xff) / 255f);
                }
            } else {
                if (channelsFirst) {
                    for (int c = 0; c < 3; c++)
                        for (int i = 0; i < n; i++) input.put(rgb[i * 3 + c]);
                } else {
                    input.put(rgb);
                }
            }
            input.rewind();
            output.rewind();
            try {
                tfl.run(input, output);
            } catch (Throwable t) {
                Log.e(TAG, "Depth inference failed", t);
                nativeSetDepth(null, 0, "inference failed: " + t.getMessage());
                SystemClock.sleep(1000);
                continue;
            }
            output.rewind();
            int m = Math.min(outCount, n);
            if (outT.dataType() == DataType.FLOAT32) {
                FloatBuffer o = output.asFloatBuffer();
                for (int i = 0; i < m; i++) depth[i] = o.get(i);
            } else {
                float scale = outT.quantizationParams().getScale();
                int zero = outT.quantizationParams().getZeroPoint();
                for (int i = 0; i < m; i++) depth[i] = ((output.get(i) & 0xff) - zero) * scale;
            }
            // MiDaS gives relative inverse depth (bigger = nearer). Normalise to 0..1 with a slowly
            // adapting range so brightness changes in the scene don't make the depth pump.
            float fmin = Float.MAX_VALUE, fmax = -Float.MAX_VALUE;
            for (int i = 0; i < m; i++) { fmin = Math.min(fmin, depth[i]); fmax = Math.max(fmax, depth[i]); }
            if (!haveSmooth) { lo = fmin; hi = fmax; } else { lo += (fmin - lo) * 0.2f; hi += (fmax - hi) * 0.2f; }
            float range = Math.max(1e-6f, hi - lo);
            for (int i = 0; i < m; i++) {
                float d = Math.max(0f, Math.min(1f, (depth[i] - lo) / range));
                smooth[i] = haveSmooth ? smooth[i] * 0.5f + d * 0.5f : d;
            }
            haveSmooth = true;
            float ms = (SystemClock.elapsedRealtimeNanos() - t0) / 1e6f;
            nativeSetDepth(smooth, ms, info);
        }
        tfl.close();
        if (gpu != null) gpu.close();
    }
}
