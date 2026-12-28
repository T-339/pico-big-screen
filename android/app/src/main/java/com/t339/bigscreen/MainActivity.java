package com.t339.bigscreen;

import android.Manifest;
import android.app.NativeActivity;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbInterface;
import android.hardware.usb.UsbManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;

/**
 * Thin Java shell around the native OpenXR renderer.
 * Its only jobs: get USB access to the capture card (hands the file descriptor to native code)
 * and run the audio passthrough.
 */
public class MainActivity extends NativeActivity {
    private static final String TAG = "BigScreen";
    private static final String ACTION_USB_PERMISSION = "com.t339.bigscreen.USB_PERMISSION";

    static { System.loadLibrary("bigscreen"); }

    private static native void nativeUsbOpened(int fd, int vendorId, int productId);
    private static native void nativeUsbClosed();
    private static native void nativeSetStatusText(String text);

    private UsbManager usbManager;
    private UsbDevice currentDevice;
    private UsbDeviceConnection connection;
    private final AudioPassthrough audio = new AudioPassthrough(this);
    private final DepthWorker depth = new DepthWorker(this);
    private final NetCast cast = new NetCast(this);
    private boolean permissionPending;
    private long permissionAskedAt;
    private String usbState = "waiting for a capture card";
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Runnable tick = new Runnable() {
        @Override public void run() {
            // Permission pop-ups can be invisible in VR: re-ask every 15 s and keep the status fresh.
            if (permissionPending && SystemClock.uptimeMillis() - permissionAskedAt > 15000) permissionPending = false;
            scanDevices();
            updateStatus();
            handler.postDelayed(this, 2000);
        }
    };

    private final BroadcastReceiver usbReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            String action = intent.getAction();
            UsbDevice device = intent.getParcelableExtra(UsbManager.EXTRA_DEVICE);
            if (ACTION_USB_PERMISSION.equals(action)) {
                permissionPending = false;
                if (device != null && intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) {
                    tryOpen(device);
                } else {
                    usbState = "USB permission was DENIED (replug the card to be asked again)";
                    updateStatus();
                }
            } else if (UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(action)) {
                if (device != null) tryOpen(device);
            } else if (UsbManager.ACTION_USB_DEVICE_DETACHED.equals(action)) {
                if (device != null && currentDevice != null
                        && device.getDeviceName().equals(currentDevice.getDeviceName())) {
                    closeDevice();
                }
            }
        }
    };

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        CastLog.init(this);
        usbManager = (UsbManager) getSystemService(Context.USB_SERVICE);

        IntentFilter filter = new IntentFilter();
        filter.addAction(ACTION_USB_PERMISSION);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        registerReceiver(usbReceiver, filter);

        handleIntent(getIntent());
        scanDevices();
        handler.post(tick);
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        handleIntent(intent);
    }

    @Override
    protected void onResume() {
        super.onResume();
        depth.start();
        cast.start();
        scanDevices();
        if (currentDevice != null) audio.start();
    }

    @Override
    protected void onPause() {
        audio.stop();
        depth.stop();
        cast.stop();
        super.onPause();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(requestCode, permissions, results);
        if (currentDevice != null) audio.start();
    }

    @Override
    protected void onDestroy() {
        handler.removeCallbacks(tick);
        try { unregisterReceiver(usbReceiver); } catch (Exception ignored) {}
        closeDevice();
        super.onDestroy();
    }

    private void handleIntent(Intent intent) {
        if (intent != null && UsbManager.ACTION_USB_DEVICE_ATTACHED.equals(intent.getAction())) {
            UsbDevice device = intent.getParcelableExtra(UsbManager.EXTRA_DEVICE);
            if (device != null) tryOpen(device);
        }
    }

    private void scanDevices() {
        if (currentDevice != null || usbManager == null) return;
        for (UsbDevice d : usbManager.getDeviceList().values()) {
            if (isVideoDevice(d)) { tryOpen(d); return; }
        }
    }

    private static boolean isVideoDevice(UsbDevice d) {
        if (d.getDeviceClass() == 14) return true;
        for (int i = 0; i < d.getInterfaceCount(); i++) {
            UsbInterface intf = d.getInterface(i);
            if (intf.getInterfaceClass() == 14) return true;
        }
        return false;
    }

    private synchronized void tryOpen(UsbDevice device) {
        if (currentDevice != null || !isVideoDevice(device)) return;
        if (!usbManager.hasPermission(device)
                || checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            // Permission pop-ups are invisible in VR: hop to the 2D setup window to ask.
            if (permissionPending) return;
            permissionPending = true;
            permissionAskedAt = SystemClock.uptimeMillis();
            usbState = "no USB permission yet: opening the setup window to ask";
            updateStatus();
            Intent setup = new Intent(this, SetupActivity.class);
            setup.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
            startActivity(setup);
            finish();
            return;
        }
        UsbDeviceConnection conn = usbManager.openDevice(device);
        if (conn == null) { usbState = "openDevice failed for " + describe(device); updateStatus(); return; }
        connection = conn;
        currentDevice = device;
        Log.i(TAG, "Opened " + device.getProductName() + " fd=" + conn.getFileDescriptor());
        usbState = "opened " + describe(device);
        updateStatus();
        nativeUsbOpened(conn.getFileDescriptor(), device.getVendorId(), device.getProductId());
        audio.start();
    }

    private synchronized void closeDevice() {
        audio.stop();
        if (currentDevice == null) return;
        nativeUsbClosed();
        if (connection != null) connection.close();
        connection = null;
        currentDevice = null;
        usbState = "capture card unplugged";
        updateStatus();
    }

    private static String describe(UsbDevice d) {
        String name = d.getProductName();
        return String.format("%04x:%04x %s", d.getVendorId(), d.getProductId(), name == null ? "" : name);
    }

    private void updateStatus() {
        StringBuilder sb = new StringBuilder();
        String version = "?";
        try { version = getPackageManager().getPackageInfo(getPackageName(), 0).versionName; } catch (Exception ignored) {}
        sb.append("Version ").append(version).append('\n');
        sb.append("Camera permission: ")
          .append(checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED ? "yes" : "NO")
          .append('\n');
        sb.append("Audio permission: ")
          .append(checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED ? "yes" : "NO")
          .append('\n');
        java.util.Collection<UsbDevice> devices = usbManager == null ? java.util.Collections.<UsbDevice>emptyList()
                : usbManager.getDeviceList().values();
        sb.append("USB devices seen: ").append(devices.size()).append('\n');
        for (UsbDevice d : devices) {
            StringBuilder classes = new StringBuilder();
            for (int i = 0; i < d.getInterfaceCount(); i++) classes.append(d.getInterface(i).getInterfaceClass()).append(' ');
            sb.append("  ").append(describe(d))
              .append(" | video: ").append(isVideoDevice(d) ? "yes" : "no")
              .append(" | permission: ").append(usbManager.hasPermission(d) ? "yes" : "no")
              .append(" | classes: ").append(classes.toString().trim()).append('\n');
        }
        sb.append("USB: ").append(usbState).append('\n');
        sb.append("Sound: ").append(AudioPassthrough.status).append('\n');
        nativeSetStatusText(sb.toString());
    }
}
