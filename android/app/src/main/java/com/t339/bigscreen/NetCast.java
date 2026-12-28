package com.t339.bigscreen;

import android.content.Context;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaFormat;
import android.net.nsd.NsdManager;
import android.net.nsd.NsdServiceInfo;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.util.Log;

import java.io.DataInputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.ByteBuffer;

/**
 * "Cast to Big Screen" receiver. Phone Bridge on the phone finds this headset on the Wi-Fi (as the
 * "_bigscreen._tcp" service), connects, and streams its screen as H.264 plus its sound as raw PCM.
 * Decoded frames go to the native renderer as planar YUV, the same way capture-card frames do,
 * so glow, curve and AI 3D all work on them.
 *
 * Stream: messages of [type u8][length u32][pts us i64][payload]. Types:
 *   1 video config: width i32, height i32, then SPS/PPS (Annex B)
 *   2 video frame (Annex B access unit)   3 audio: 48 kHz stereo 16-bit PCM   4 bye
 */
final class NetCast {
    private static final String TAG = "BigScreenCast";
    static final int PORT = 47900;

    static native void nativeNetFrame(ByteBuffer y, ByteBuffer u, ByteBuffer v, int width, int height,
                                      int yStride, int uvStride, int uvPixelStride, long ptsUs);
    static native void nativeNetStatus(String text, boolean connected);
    static native float nativeNetDelayMs();   // how far the picture is held back (the smoothing buffer)

    private final Context context;
    private volatile boolean running;
    private Thread acceptThread;
    private ServerSocket server;
    private volatile Socket client;
    private NsdManager.RegistrationListener nsdListener;
    private WifiManager.MulticastLock multicast;

    NetCast(Context context) { this.context = context; }

    // Counters for the cast log (reset per connection)
    private static volatile int statPackets, statFrames, statNoInput, statDecoded, statNullImage, statFrameErrors;

    synchronized void start() {
        if (running) return;
        running = true;
        CastLog.add("receiver starting");
        acceptThread = new Thread(this::acceptLoop, "cast-accept");
        acceptThread.start();
    }

    synchronized void stop() {
        if (running) CastLog.add("receiver stopping (Big Screen paused or closed)");
        running = false;
        closeQuietly(server);
        closeQuietly(client);
        if (nsdListener != null) {
            try { ((NsdManager) context.getSystemService(Context.NSD_SERVICE)).unregisterService(nsdListener); } catch (Exception ignored) {}
            nsdListener = null;
        }
        if (multicast != null && multicast.isHeld()) multicast.release();
        nativeNetStatus("off", false);
    }

    private String localIp() {
        try {
            WifiManager wifi = (WifiManager) context.getApplicationContext().getSystemService(Context.WIFI_SERVICE);
            int ip = wifi.getConnectionInfo().getIpAddress();
            return (ip & 0xff) + "." + ((ip >> 8) & 0xff) + "." + ((ip >> 16) & 0xff) + "." + ((ip >> 24) & 0xff)
                    + " (Wi-Fi '" + wifi.getConnectionInfo().getSSID() + "')";
        } catch (Exception e) { return "unknown"; }
    }

    private static void closeQuietly(java.io.Closeable c) {
        if (c != null) try { c.close(); } catch (Exception ignored) {}
    }

    private void advertise(int port) {
        try {
            WifiManager wifi = (WifiManager) context.getApplicationContext().getSystemService(Context.WIFI_SERVICE);
            multicast = wifi.createMulticastLock("bigscreen-cast");
            multicast.setReferenceCounted(false);
            multicast.acquire();
        } catch (Exception e) { CastLog.add("multicast lock failed", e); }
        NsdServiceInfo info = new NsdServiceInfo();
        info.setServiceName("Big Screen " + Build.MODEL);
        info.setServiceType("_bigscreen._tcp");
        info.setPort(port);
        nsdListener = new NsdManager.RegistrationListener() {
            @Override public void onServiceRegistered(NsdServiceInfo s) { CastLog.add("advertised on Wi-Fi as '" + s.getServiceName() + "'"); }
            @Override public void onRegistrationFailed(NsdServiceInfo s, int err) { CastLog.add("advertising on Wi-Fi FAILED, error " + err); }
            @Override public void onServiceUnregistered(NsdServiceInfo s) {}
            @Override public void onUnregistrationFailed(NsdServiceInfo s, int err) {}
        };
        try {
            ((NsdManager) context.getSystemService(Context.NSD_SERVICE))
                    .registerService(info, NsdManager.PROTOCOL_DNS_SD, nsdListener);
        } catch (Exception e) { CastLog.add("advertise failed", e); }
    }

    private void acceptLoop() {
        try {
            server = new ServerSocket();
            server.setReuseAddress(true);
            server.bind(new InetSocketAddress(PORT));
        } catch (IOException e) {
            nativeNetStatus("can't listen on port " + PORT + ": " + e.getMessage(), false);
            CastLog.add("can't listen on port " + PORT, e);
            return;
        }
        advertise(PORT);
        nativeNetStatus("waiting for a phone (port " + PORT + ")", false);
        CastLog.add("listening on port " + PORT + ", headset IP " + localIp());
        while (running) {
            try {
                Socket s = server.accept();
                CastLog.add("phone connected from " + s.getInetAddress().getHostAddress());
                closeQuietly(client);          // a new phone replaces the old one
                client = s;
                new Thread(() -> serve(s), "cast-client").start();
            } catch (IOException e) {
                if (!running) break;
                CastLog.add("accept failed", e);
            }
        }
    }

    private void serve(Socket s) {
        String who = s.getInetAddress().getHostAddress();
        MediaCodec decoder = null;
        SoundPlayer sound = null;
        Thread outThread = null;
        final boolean[] stopOut = {false};
        try {
            s.setTcpNoDelay(true);
            s.setReceiveBufferSize(1 << 20);
            DataInputStream in = new DataInputStream(new java.io.BufferedInputStream(s.getInputStream(), 1 << 16));
            nativeNetStatus("phone connected (" + who + ")", true);
            statPackets = statFrames = statNoInput = statDecoded = statNullImage = statFrameErrors = 0;
            long lastStat = System.currentTimeMillis();
            byte[] buf = new byte[1 << 20];
            while (running && client == s) {
                int type = in.readUnsignedByte();
                int len = in.readInt();
                long pts = in.readLong();
                if (len < 0 || len > (16 << 20)) throw new IOException("bad message length " + len);
                if (len > buf.length) buf = new byte[len];
                in.readFully(buf, 0, len);
                statPackets++;
                long now = System.currentTimeMillis();
                if (now - lastStat > 5000) {
                    CastLog.add("last 5 s: " + statPackets + " messages, " + statFrames + " video frames in, "
                            + statDecoded + " decoded, " + statNullImage + " unreadable, " + statNoInput
                            + " dropped (decoder busy), " + statFrameErrors + " errors");
                    statPackets = statFrames = statNoInput = statDecoded = statNullImage = statFrameErrors = 0;
                    lastStat = now;
                }
                if (type == 1) {
                    ByteBuffer cfg = ByteBuffer.wrap(buf, 0, len);
                    int w = cfg.getInt(), h = cfg.getInt();
                    byte[] csd = new byte[len - 8];
                    cfg.get(csd);
                    // New size (phone rotated) or first config: start a fresh decoder.
                    if (outThread != null) { stopOut[0] = true; outThread.join(500); }
                    if (decoder != null) { try { decoder.stop(); } catch (Exception ignored) {} decoder.release(); }
                    CastLog.add("video config " + w + "x" + h + ", " + csd.length + " bytes of SPS/PPS");
                    decoder = makeDecoder(w, h, csd);
                    CastLog.add("decoder ready: " + decoder.getName());
                    stopOut[0] = false;
                    final MediaCodec dec = decoder;
                    final boolean[] stop = stopOut;
                    outThread = new Thread(() -> drain(dec, stop), "cast-decode");
                    outThread.start();
                    nativeNetStatus("phone " + who + ": " + w + "x" + h, true);
                } else if (type == 2 && decoder != null) {
                    statFrames++;
                    int idx = decoder.dequeueInputBuffer(50_000);
                    if (idx < 0) statNoInput++;
                    if (idx >= 0) {
                        ByteBuffer ib = decoder.getInputBuffer(idx);
                        ib.clear();
                        if (len <= ib.capacity()) {
                            ib.put(buf, 0, len);
                            decoder.queueInputBuffer(idx, 0, len, pts, 0);
                        } else {
                            decoder.queueInputBuffer(idx, 0, 0, pts, 0);
                        }
                    }
                } else if (type == 3) {
                    if (sound == null) sound = new SoundPlayer();
                    sound.add(java.util.Arrays.copyOf(buf, len));
                } else if (type == 4) {
                    CastLog.add("phone stopped casting");
                    break;
                }
            }
        } catch (Exception e) {
            CastLog.add("cast ended", e);
        } finally {
            stopOut[0] = true;
            if (outThread != null) try { outThread.join(500); } catch (InterruptedException ignored) {}
            if (decoder != null) { try { decoder.stop(); } catch (Exception ignored) {} decoder.release(); }
            if (sound != null) sound.stop();
            closeQuietly(s);
            if (client == s) {
                client = null;
                nativeNetStatus("phone disconnected; waiting for a phone (port " + PORT + ")", false);
            }
        }
    }

    private static MediaCodec makeDecoder(int w, int h, byte[] csd) throws IOException {
        MediaFormat f = baseFormat(w, h, csd);
        f.setInteger(MediaFormat.KEY_PRIORITY, 0);
        f.setInteger("vendor.qti-ext-dec-low-latency.enable", 1);    // Snapdragon: output frames immediately
        f.setInteger("vendor.qti-ext-dec-picture-order.enable", 1);
        if (Build.VERSION.SDK_INT >= 30) f.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
        MediaCodec c = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
        try {
            c.configure(f, null, null, 0);
        } catch (Exception e) {
            // Some decoders reject vendor keys: try again with a plain format.
            CastLog.add("decoder rejected low-latency settings, retrying plain", e);
            c.release();
            f = baseFormat(w, h, csd);
            c = MediaCodec.createDecoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
            c.configure(f, null, null, 0);
        }
        c.start();
        return c;
    }

    /** The encoder sends SPS and PPS together; decoders want them as csd-0 and csd-1. */
    private static MediaFormat baseFormat(int w, int h, byte[] csd) {
        MediaFormat f = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, w, h);
        // Ask for plain YUV output we can read (not a vendor-only tiled format).
        f.setInteger(MediaFormat.KEY_COLOR_FORMAT, android.media.MediaCodecInfo.CodecCapabilities.COLOR_FormatYUV420Flexible);
        int pps = -1;
        for (int i = 0; i + 4 < csd.length; i++) {
            boolean sc4 = csd[i] == 0 && csd[i + 1] == 0 && csd[i + 2] == 0 && csd[i + 3] == 1;
            if (sc4 && i > 0 && (csd[i + 4] & 0x1f) == 8) { pps = i; break; }
        }
        if (pps > 0) {
            f.setByteBuffer("csd-0", ByteBuffer.wrap(csd, 0, pps));
            f.setByteBuffer("csd-1", ByteBuffer.wrap(csd, pps, csd.length - pps));
        } else {
            f.setByteBuffer("csd-0", ByteBuffer.wrap(csd));
        }
        return f;
    }

    /** Takes decoded pictures out of the decoder and hands them to the renderer. */
    private static void drain(MediaCodec dec, boolean[] stop) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        while (!stop[0]) {
            int idx;
            try { idx = dec.dequeueOutputBuffer(info, 20_000); } catch (Exception e) { CastLog.add("decoder output failed", e); return; }
            if (idx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                try { CastLog.add("decoder output format: " + dec.getOutputFormat()); } catch (Exception ignored) {}
                continue;
            }
            if (idx < 0) continue;
            try {
                Image img = dec.getOutputImage(idx);
                statDecoded++;
                if (img == null || img.getPlanes().length < 3) statNullImage++;
                if (statDecoded == 1 && img != null) {
                    CastLog.add("first decoded picture: format " + img.getFormat() + ", " + img.getPlanes().length
                            + " planes, crop " + img.getCropRect().toShortString());
                }
                if (img != null && img.getPlanes().length >= 3) {
                    Image.Plane[] p = img.getPlanes();
                    android.graphics.Rect crop = img.getCropRect();
                    nativeNetFrame(p[0].getBuffer(), p[1].getBuffer(), p[2].getBuffer(),
                            crop.width(), crop.height(), p[0].getRowStride(), p[1].getRowStride(), p[1].getPixelStride(),
                            info.presentationTimeUs);
                }
                if (img != null) img.close();
            } catch (Exception e) {
                statFrameErrors++;
                if (statFrameErrors <= 3) CastLog.add("frame handling failed", e);
            }
            try { dec.releaseOutputBuffer(idx, false); } catch (Exception e) { return; }
        }
    }

    /**
     * Plays the phone's sound from its own thread with a small buffer, so Wi-Fi bursts and gaps don't
     * stutter. The buffer is kept at about the picture's smoothing delay, so sound and picture stay in step.
     */
    private static final class SoundPlayer implements Runnable {
        private static final int BYTES_PER_MS = 48 * 4;   // 48 kHz, stereo, 16-bit
        private final java.util.ArrayDeque<byte[]> queue = new java.util.ArrayDeque<>();
        private int queuedBytes;
        private volatile boolean running = true;
        private final Thread thread = new Thread(this, "cast-sound");

        SoundPlayer() { thread.start(); }

        synchronized void add(byte[] chunk) {
            queue.add(chunk);
            queuedBytes += chunk.length;
            notifyAll();
        }

        void stop() {
            running = false;
            synchronized (this) { notifyAll(); }
            try { thread.join(500); } catch (InterruptedException ignored) {}
        }

        @Override public void run() {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_AUDIO);
            AudioTrack t;
            try {
                int min = AudioTrack.getMinBufferSize(48000, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT);
                t = new AudioTrack.Builder()
                        .setAudioAttributes(new AudioAttributes.Builder()
                                .setUsage(AudioAttributes.USAGE_MEDIA)
                                .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE).build())
                        .setAudioFormat(new AudioFormat.Builder().setSampleRate(48000)
                                .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                                .setEncoding(AudioFormat.ENCODING_PCM_16BIT).build())
                        .setBufferSizeInBytes(Math.max(min, 40 * BYTES_PER_MS))
                        .build();
                t.play();
            } catch (Exception e) {
                Log.w(TAG, "audio", e);
                return;
            }
            boolean buffering = true;
            try {
                while (running) {
                    byte[] chunk;
                    synchronized (this) {
                        // Hold back about as much as the picture is held back (minus the track's own ~40 ms).
                        int targetMs = (int) Math.max(30, nativeNetDelayMs() - 30);
                        int haveMs = queuedBytes / BYTES_PER_MS;
                        if (buffering && haveMs < targetMs) { wait(10); continue; }
                        buffering = false;
                        // Too far behind (e.g. after a Wi-Fi stall): skip ahead so sound doesn't lag the picture.
                        while (queuedBytes / BYTES_PER_MS > targetMs + 150 && queue.size() > 1) queuedBytes -= queue.poll().length;
                        chunk = queue.poll();
                        if (chunk == null) {   // ran dry: build the buffer back up before playing again
                            buffering = true;
                            wait(10);
                            continue;
                        }
                        queuedBytes -= chunk.length;
                    }
                    t.write(chunk, 0, chunk.length);   // blocks: plays in real time
                }
            } catch (InterruptedException ignored) {
            } finally {
                try { t.stop(); } catch (Exception ignored) {}
                t.release();
            }
        }
    }
}
