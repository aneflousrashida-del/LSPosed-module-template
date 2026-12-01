package com.example.module;

import android.util.Log;
import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.FileReader;
import java.io.InputStream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import de.robv.android.xposed.IXposedHookLoadPackage;
import de.robv.android.xposed.callbacks.XC_LoadPackage;

public class MainModule implements IXposedHookLoadPackage {

    private static final String TAG = "Speedhack";
    private static boolean isNativeLoaded = false;

    public static native void initNativeHooks();

    @Override
    public void handleLoadPackage(XC_LoadPackage.LoadPackageParam lpparam) throws Throwable {
        if (!lpparam.packageName.equals("jp.konami.pesam") || isNativeLoaded) {
            return;
        }

        // الخطة الاحتياطية: نسخ المكتبات إلى مجلد الكاش الداخلي للعبة لتجاوز قيود أندرويد 15
        try {
            File cacheDir = new File(lpparam.appInfo.dataDir, "cache");
            if (!cacheDir.exists()) cacheDir.mkdirs();

            String moduleApkPath = findModuleApkPath();
            if (moduleApkPath != null) {
                File outShadow = new File(cacheDir, "libshadowhook.so");
                File outSpeed = new File(cacheDir, "libspeedhack.so");

                extractLib(moduleApkPath, "lib/arm64-v8a/libshadowhook.so", outShadow);
                extractLib(moduleApkPath, "lib/arm64-v8a/libspeedhack.so", outSpeed);

                System.load(outShadow.getAbsolutePath());
                System.load(outSpeed.getAbsolutePath());
                initNativeHooks();
                isNativeLoaded = true;
                Log.i(TAG, "SUCCESS (Cache Method)! Speedhack 2.0x active!");
                return;
            }
        } catch (Throwable t) {
            Log.e(TAG, "Cache method failed: " + t.getMessage());
        }

        // المحاولة القياسية كخيار ثانٍ
        try {
            System.loadLibrary("shadowhook");
            System.loadLibrary("speedhack");
            initNativeHooks();
            isNativeLoaded = true;
            Log.i(TAG, "SUCCESS (Direct Method)! Speedhack 2.0x active!");
        } catch (Throwable t) {
            Log.e(TAG, "Direct method failed: " + t.getMessage());
        }
    }

    private String findModuleApkPath() {
        try (BufferedReader reader = new BufferedReader(new FileReader("/proc/self/maps"))) {
            String line;
            while ((line = reader.readLine()) != null) {
                if (line.contains("com.example.module") && line.contains(".apk")) {
                    int idx = line.indexOf('/');
                    if (idx != -1) {
                        return line.substring(idx).trim();
                    }
                }
            }
        } catch (Throwable ignored) {}
        return null;
    }

    private void extractLib(String apkPath, String entryName, File destFile) throws Exception {
        try (ZipFile zip = new ZipFile(apkPath)) {
            ZipEntry entry = zip.getEntry(entryName);
            if (entry == null) return;
            try (InputStream in = zip.getInputStream(entry);
                 FileOutputStream out = new FileOutputStream(destFile)) {
                in.transferTo(out);
            }
            destFile.setReadable(true, false);
            destFile.setExecutable(true, false);
        }
    }
}
