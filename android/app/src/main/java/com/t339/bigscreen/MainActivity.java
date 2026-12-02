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

    private UsbManager usbManager;
    private UsbDevice currentDevice;
    private UsbDeviceConnection connection;
    private final AudioPassthrough audio = new AudioPassthrough(this);
    private boolean permissionPending;

    private final BroadcastReceiver usbReceiver = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            String action = intent.getAction();
            UsbDevice device = intent.getParcelableExtra(UsbManager.EXTRA_DEVICE);
            if (ACTION_USB_PERMISSION.equals(action)) {
                permissionPending = false;
                if (device != null && intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)) {
                    tryOpen(device);
                } else {
                    Log.w(TAG, "USB permission denied");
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
        usbManager = (UsbManager) getSystemService(Context.USB_SERVICE);

        IntentFilter filter = new IntentFilter();
        filter.addAction(ACTION_USB_PERMISSION);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
        filter.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
        registerReceiver(usbReceiver, filter);

        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{Manifest.permission.RECORD_AUDIO}, 1);
        }

        handleIntent(getIntent());
        scanDevices();
    }

    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        handleIntent(intent);
    }

    @Override
    protected void onResume() {
        super.onResume();
        scanDevices();
        if (currentDevice != null) audio.start();
    }

    @Override
    protected void onPause() {
        audio.stop();
        super.onPause();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(requestCode, permissions, results);
        if (currentDevice != null) audio.start();
    }

    @Override
    protected void onDestroy() {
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
        if (!usbManager.hasPermission(device)) {
            if (permissionPending) return;
            permissionPending = true;
            int flags = Build.VERSION.SDK_INT >= 31 ? PendingIntent.FLAG_MUTABLE : 0;
            Intent i = new Intent(ACTION_USB_PERMISSION).setPackage(getPackageName());
            usbManager.requestPermission(device, PendingIntent.getBroadcast(this, 0, i, flags));
            return;
        }
        UsbDeviceConnection conn = usbManager.openDevice(device);
        if (conn == null) { Log.e(TAG, "openDevice failed"); return; }
        connection = conn;
        currentDevice = device;
        Log.i(TAG, "Opened " + device.getProductName() + " fd=" + conn.getFileDescriptor());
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
    }
}
