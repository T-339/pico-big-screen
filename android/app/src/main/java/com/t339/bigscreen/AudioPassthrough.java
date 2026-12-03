package com.t339.bigscreen;

import android.Manifest;
import android.content.Context;
import android.content.pm.PackageManager;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.media.AudioRecord;
import android.media.AudioTrack;
import android.media.MediaRecorder;
import android.util.Log;

/**
 * The capture card's HDMI audio shows up in Android as a USB microphone.
 * Read it and play it straight out of the headset speakers with small buffers.
 */
final class AudioPassthrough implements Runnable {
    private static final String TAG = "BigScreenAudio";
    private static final int RATE = 48000;

    private final Context context;
    private volatile boolean running;
    private Thread thread;
    /** Shown on the info screen. */
    static volatile String status = "not started";

    AudioPassthrough(Context context) { this.context = context; }

    synchronized void start() {
        if (running) return;
        if (context.checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            status = "no microphone permission";
            return;
        }
        running = true;
        thread = new Thread(this, "audio-passthrough");
        thread.setPriority(Thread.MAX_PRIORITY);
        thread.start();
    }

    synchronized void stop() {
        running = false;
        if (thread != null) {
            try { thread.join(1000); } catch (InterruptedException ignored) {}
            thread = null;
        }
    }

    private AudioDeviceInfo findUsbInput(AudioManager am) {
        for (AudioDeviceInfo d : am.getDevices(AudioManager.GET_DEVICES_INPUTS)) {
            int t = d.getType();
            if (t == AudioDeviceInfo.TYPE_USB_DEVICE || t == AudioDeviceInfo.TYPE_USB_HEADSET) return d;
        }
        return null;
    }

    @Override
    public void run() {
        AudioManager am = (AudioManager) context.getSystemService(Context.AUDIO_SERVICE);
        while (running) {
            AudioDeviceInfo usbIn = findUsbInput(am);
            if (usbIn == null) { status = "the capture card's sound input isn't showing up (try replugging it)"; sleep(500); continue; }

            AudioRecord rec = null;
            AudioTrack track = null;
            try {
                rec = makeRecorder(MediaRecorder.AudioSource.UNPROCESSED);
                if (rec == null) rec = makeRecorder(MediaRecorder.AudioSource.MIC);
                if (rec == null) throw new IllegalStateException("No usable audio recorder");
                rec.setPreferredDevice(usbIn);

                int outMin = AudioTrack.getMinBufferSize(RATE, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT);
                track = new AudioTrack.Builder()
                        .setAudioAttributes(new AudioAttributes.Builder()
                                .setUsage(AudioAttributes.USAGE_GAME)
                                .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE).build())
                        .setAudioFormat(new AudioFormat.Builder()
                                .setSampleRate(RATE)
                                .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                                .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO).build())
                        .setBufferSizeInBytes(outMin * 2)
                        .setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
                        .setTransferMode(AudioTrack.MODE_STREAM)
                        .build();

                rec.startRecording();
                track.play();
                Log.i(TAG, "Audio passthrough running from " + usbIn.getProductName());

                short[] buf = new short[480 * 2]; // 10 ms stereo
                String name = String.valueOf(usbIn.getProductName());
                int peak = 0, chunks = 0;
                status = "starting from " + name;
                while (running) {
                    int n = rec.read(buf, 0, buf.length);
                    if (n < 0) { status = "card sound stopped (read error " + n + ")"; break; }
                    if (n > 0) track.write(buf, 0, n);
                    for (int i = 0; i < n; i++) peak = Math.max(peak, Math.abs((int) buf[i]));
                    if (++chunks >= 100) {   // once a second: show how loud the incoming sound is
                        int pct = peak * 100 / 32768;
                        status = "playing from " + name + ", level " + pct + "%"
                                + (pct == 0 ? " (the card is sending silence: check the console's sound output / volume)" : "")
                                + (rec.getRoutedDevice() != null && rec.getRoutedDevice().getId() != usbIn.getId()
                                   ? " - WARNING: recording from " + rec.getRoutedDevice().getProductName() + " instead" : "");
                        peak = 0; chunks = 0;
                    }
                }
            } catch (Exception e) {
                Log.w(TAG, "Audio passthrough error, retrying", e);
                status = "error: " + e.getMessage() + " (retrying)";
                sleep(1000);
            } finally {
                if (rec != null) { try { rec.stop(); } catch (Exception ignored) {} rec.release(); }
                if (track != null) { try { track.stop(); } catch (Exception ignored) {} track.release(); }
            }
        }
    }

    private static AudioRecord makeRecorder(int source) {
        try {
            int inMin = AudioRecord.getMinBufferSize(RATE, AudioFormat.CHANNEL_IN_STEREO, AudioFormat.ENCODING_PCM_16BIT);
            AudioRecord r = new AudioRecord.Builder()
                    .setAudioSource(source)
                    .setAudioFormat(new AudioFormat.Builder()
                            .setSampleRate(RATE)
                            .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                            .setChannelMask(AudioFormat.CHANNEL_IN_STEREO).build())
                    .setBufferSizeInBytes(Math.max(inMin, 4096) * 2)
                    .build();
            if (r.getState() == AudioRecord.STATE_INITIALIZED) return r;
            r.release();
        } catch (Exception e) {
            Log.w(TAG, "Recorder source " + source + " unavailable", e);
        }
        return null;
    }

    private static void sleep(long ms) {
        try { Thread.sleep(ms); } catch (InterruptedException ignored) {}
    }
}
