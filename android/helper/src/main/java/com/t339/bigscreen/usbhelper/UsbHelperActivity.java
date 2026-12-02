package com.t339.bigscreen.usbhelper;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.graphics.Color;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.os.Bundle;
import android.os.SystemClock;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

/** Gets USB access to the capture card for Big Screen (shared user ID), then starts the VR screen. */
public class UsbHelperActivity extends Activity {
    private static final String ACTION = "com.t339.bigscreen.usbhelper.USB_PERMISSION";

    private UsbManager usb;
    private TextView text;
    private Button allow;
    private long askedAt;

    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override public void onReceive(Context c, Intent i) {
            if (ACTION.equals(i.getAction())) {
                long ms = SystemClock.uptimeMillis() - askedAt;
                if (i.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) {
                    show("Access granted. Starting Big Screen...");
                    startBigScreen();
                } else {
                    show("Refused after " + ms + " ms" + (ms < 400 ? " (no pop-up was shown)" : "") + ".");
                    allow.setVisibility(View.VISIBLE);
                }
            } else if (UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(i.getAction())) {
                check();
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
        text.setGravity(Gravity.CENTER);
        text.setPadding(60, 60, 60, 30);

        allow = new Button(this);
        allow.setText("Allow USB access");
        allow.setTextSize(24);
        allow.setOnClickListener(v -> ask());

        Button start = new Button(this);
        start.setText("Start Big Screen");
        start.setTextSize(20);
        start.setOnClickListener(v -> startBigScreen());

        LinearLayout col = new LinearLayout(this);
        col.setOrientation(LinearLayout.VERTICAL);
        col.setGravity(Gravity.CENTER);
        col.setBackgroundColor(Color.rgb(10, 16, 40));
        col.addView(text);
        col.addView(allow);
        col.addView(start);
        setContentView(col);

        IntentFilter f = new IntentFilter(ACTION);
        f.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
        registerReceiver(receiver, f);
    }

    @Override
    protected void onResume() {
        super.onResume();
        check();
    }

    @Override
    protected void onDestroy() {
        try { unregisterReceiver(receiver); } catch (Exception ignored) {}
        super.onDestroy();
    }

    private void show(String s) { text.setText("Big Screen USB Helper\n\n" + s); }

    private UsbDevice findCard() {
        for (UsbDevice d : usb.getDeviceList().values()) {
            if (d.getDeviceClass() == 14) return d;
            for (int i = 0; i < d.getInterfaceCount(); i++) {
                if (d.getInterface(i).getInterfaceClass() == 14) return d;
            }
        }
        return null;
    }

    private void check() {
        UsbDevice card = findCard();
        if (card == null) {
            show("No capture card found. Plug it into the headset.");
            allow.setVisibility(View.GONE);
        } else if (usb.hasPermission(card)) {
            show(card.getProductName() + ": access OK.\n\nPress Start Big Screen.");
            allow.setVisibility(View.GONE);
        } else {
            show(card.getProductName() + " found.\n\nPress the button and allow access (tick \"always\" if offered).");
            allow.setVisibility(View.VISIBLE);
        }
    }

    private void ask() {
        UsbDevice card = findCard();
        if (card == null) { check(); return; }
        if (usb.hasPermission(card)) { check(); return; }
        askedAt = SystemClock.uptimeMillis();
        show("Asking for access...");
        int flags = Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0;
        Intent i = new Intent(ACTION).setPackage(getPackageName());
        usb.requestPermission(card, PendingIntent.getBroadcast(this, 0, i, flags));
    }

    private void startBigScreen() {
        try {
            Intent vr = new Intent();
            vr.setComponent(new ComponentName("com.t339.bigscreen", "com.t339.bigscreen.MainActivity"));
            vr.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK);
            startActivity(vr);
            finish();
        } catch (Exception e) {
            show("Couldn't start Big Screen: is it installed?\n" + e.getMessage());
        }
    }
}
