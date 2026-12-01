package com.example.module;

import android.util.Log;
import de.robv.android.xposed.IXposedHookLoadPackage;
import de.robv.android.xposed.XposedBridge;
import de.robv.android.xposed.callbacks.XC_LoadPackage;

public class MainModule implements IXposedHookLoadPackage {

    private static final String TAG = "Speedhack";
    private static boolean isNativeLoaded = false;

    public static native void initNativeHooks();

    @Override
    public void handleLoadPackage(XC_LoadPackage.LoadPackageParam lpparam) throws Throwable {
        if (!lpparam.packageName.equals("jp.konami.pesam")) {
            return;
        }

        if (!isNativeLoaded) {
            try {
                System.loadLibrary("shadowhook");
                System.loadLibrary("speedhack");
                initNativeHooks();
                isNativeLoaded = true;
                XposedBridge.log("Speedhack 2.0x SUCCESSFULLY injected in: " + lpparam.packageName);
                Log.i(TAG, "Speedhack 2.0x SUCCESSFULLY injected in: " + lpparam.packageName);
            } catch (Throwable t) {
                XposedBridge.log("Speedhack FAILED to load native libs: " + t.getMessage());
                Log.e(TAG, "Speedhack FAILED to load native libs", t);
            }
        }
    }
}
