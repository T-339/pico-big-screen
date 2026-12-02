package com.t339.bigscreen;

import android.Manifest;
import android.app.Activity;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.view.Gravity;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * Ordinary 2D window shown before the VR screen. Android's permission pop-ups (USB access,
 * microphone for the HDMI audio) don't appear inside VR apps on the Pico, so we ask here,
 * where they're visible, then hand over to the VR activity.
 */
public class SetupActivity extends Activity {
    private static final String ACTION_USB_PERMISSION = "com.t339.bigscreen.SETUP_USB_PERMISSION";

    private UsbManager usb;
    private TextView text;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private boolean asking;
    private boolean launched;
    private boolean askedRuntime;
    private Button allow;
    private long askedAt;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override public void onReceive(Context c, Intent i) {
            if (ACTION_USB_PERMISSION.equals(i.getAction())) {
                asking = false;
                boolean ok = i.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false);
                long ms = SystemClock.uptimeMillis() - askedAt;
                if (ok) step();
                else {
                    show("USB access was refused (" + ms + " ms after asking"
                            + (ms < 400 ? ", so no pop-up was shown" : "") + ").\n\nPress the button to try again.");
                    allow.setVisibility(android.view.View.VISIBLE);
                }
            } else if (UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(i.getAction())) {
                step();
            }
        }
    };

    @Override
    protected void onCreate(Bundle b) {
        super.onCreate(b);
        usb = (UsbManager) getSystemService(USB_SERVICE);
        text = new TextView(this);
        text.setTextSize(26);
        text.setTextColor(Color.WHITE);
        text.setBackgroundColor(Color.rgb(10, 16, 40));
        text.setGravity(Gravity.CENTER);
        text.setPadding(60, 60, 60, 30);

        allow = new Button(this);
        allow.setText("Allow USB access");
        allow.setTextSize(24);
        allow.setVisibility(android.view.View.GONE);
        allow.setOnClickListener(v -> askUsb());

        Button start = new Button(this);
        start.setText("Start screen anyway");
        start.setTextSize(20);
        start.setOnClickListener(v -> launchVr());

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setGravity(Gravity.CENTER);
        col.setBackgroundColor(Color.rgb(10, 16, 40));
        col.addView(text);
        col.addView(allow);
        col.addView(start);
        setContentView(col);

        IntentFilter f = new IntentFilter(ACTION_USB_PERMISSION);
        f.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
        registerReceiver(receiver, f);
    }

    @Override
    protected void onResume() {
        super.onResume();
        launched = false;
        step();
    }

    @Override
    protected void onDestroy() {
        try { unregisterReceiver(receiver); } catch (Exception ignored) {}
        super.onDestroy();
    }

    @Override
    public void onRequestPermissionsResult(int code, String[] p, int[] r) {
        super.onRequestPermissionsResult(code, p, r);
        step();
    }

    private void show(String s) { text.setText("Big Screen\n\n" + s); }

    private UsbDevice findCard() {
        for (UsbDevice d : usb.getDeviceList().values()) {
            if (d.getDeviceClass() == 14) return d;
            for (int i = 0; i < d.getInterfaceCount(); i++) {
                if (d.getInterface(i).getInterfaceClass() == 14) return d;
            }
        }
        return null;
    }

    /** Works through what's needed, then starts the VR screen. */
    private void step() {
        if (launched) return;
        // Camera: Android only lets apps with CAMERA open USB video devices (capture cards).
        // Microphone: the card's HDMI audio is a USB microphone.
        boolean cam = checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED;
        boolean mic = checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
        if ((!cam || !mic) && !askedRuntime) {
            askedRuntime = true;
            show("Allow camera access (needed to read the capture card)\nand microphone access (for the game's sound).");
            requestPermissions(new String[]{Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO}, 1);
            return;
        }
        if (!cam) {
            show("Camera permission is needed to read the capture card.\nAllow it in Settings > Apps > Big Screen > Permissions, then reopen.");
            return;
        }
        UsbDevice card = findCard();
        if (card == null) {
            show("No capture card found.\n\nPlug it into the headset. Starting the screen anyway...");
            handler.postDelayed(this::launchVr, 2500);
            return;
        }
        if (!usb.hasPermission(card)) {
            if (!asking) {
                show("Big Screen needs permission to use the capture card.\nPress the button, then allow it (tick \"always\" if offered).");
                allow.setVisibility(android.view.View.VISIBLE);
            }
            return;
        }
        show("Capture card ready. Starting...");
        launchVr();
    }

    private void askUsb() {
        UsbDevice card = findCard();
        if (card == null) { show("No capture card found. Plug it in."); return; }
        if (usb.hasPermission(card)) { step(); return; }
        asking = true;
        askedAt = SystemClock.uptimeMillis();
        show("Asking Android for access to " + card.getProductName() + "...");
        int flags = Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0;
        Intent i = new Intent(ACTION_USB_PERMISSION).setPackage(getPackageName());
        usb.requestPermission(card, PendingIntent.getBroadcast(this, 0, i, flags));
    }

    private void launchVr() {
        if (launched || isFinishing()) return;
        launched = true;
        handler.removeCallbacksAndMessages(null);
        Intent vr = new Intent(this, MainActivity.class);
        vr.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK);
        startActivity(vr);
        finish();
    }
}
