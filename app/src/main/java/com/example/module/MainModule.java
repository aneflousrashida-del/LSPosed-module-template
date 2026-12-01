
package com.example.module;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.FileReader;
import java.io.FileWriter;
import java.io.InputStream;
import java.lang.reflect.Method;
import java.util.zip.ZipEntry;
import java.util.zip.ZipFile;
import de.robv.android.xposed.IXposedHookLoadPackage;
import de.robv.android.xposed.callbacks.XC_LoadPackage;

public class MainModule implements IXposedHookLoadPackage {

    private static boolean isNativeLoaded = false;

    public static native void initNativeHooks();

    @Override
    public void handleLoadPackage(XC_LoadPackage.LoadPackageParam lpparam) throws Throwable {
        if (!lpparam.packageName.equals("jp.konami.pesam") || isNativeLoaded) {
            return;
        }

        File cacheDir = new File(lpparam.appInfo.dataDir, "cache");
        if (!cacheDir.exists()) cacheDir.mkdirs();
        File logFile = new File(cacheDir, "speedhack_log.txt");

        writeLog(logFile, "1. handleLoadPackage triggered for: " + lpparam.packageName);
        xposedLog("Speedhack: handleLoadPackage triggered!");

        // المحاولة 1: استخراج المكتبات إلى كاش اللعبة وتشغيلها
        try {
            String moduleApkPath = findModuleApkPath();
            writeLog(logFile, "2. Module APK path: " + moduleApkPath);

            if (moduleApkPath != null) {
                File outShadow = new File(cacheDir, "libshadowhook.so");
                File outSpeed = new File(cacheDir, "libspeedhack.so");

                extractLib(moduleApkPath, "lib/arm64-v8a/libshadowhook.so", outShadow);
                extractLib(moduleApkPath, "lib/arm64-v8a/libspeedhack.so", outSpeed);

                System.load(outShadow.getAbsolutePath());
                System.load(outSpeed.getAbsolutePath());
                initNativeHooks();
                isNativeLoaded = true;
                writeLog(logFile, "3. SUCCESS! Speedhack 2.0x active via Cache!");
                xposedLog("Speedhack: SUCCESS 2.0x active via Cache!");
                return;
            }
        } catch (Throwable t) {
            writeLog(logFile, "Cache error: " + t.toString());
            xposedLog("Speedhack Cache error: " + t.getMessage());
        }

        // المحاولة 2: التحميل المباشر
        try {
            System.loadLibrary("shadowhook");
            System.loadLibrary("speedhack");
            initNativeHooks();
            isNativeLoaded = true;
            writeLog(logFile, "3. SUCCESS! Speedhack 2.0x active via Direct!");
            xposedLog("Speedhack: SUCCESS 2.0x active via Direct!");
        } catch (Throwable t) {
            writeLog(logFile, "Direct error: " + t.toString());
            xposedLog("Speedhack Direct error: " + t.getMessage());
        }
    }

    private void xposedLog(String msg) {
        try {
            Class<?> bridge = Class.forName("de.robv.android.xposed.XposedBridge");
            Method logMethod = bridge.getMethod("log", String.class);
            logMethod.invoke(null, msg);
        } catch (Throwable ignored) {}
    }

    private void writeLog(File file, String text) {
        try (FileWriter fw = new FileWriter(file, true)) {
            fw.write(text + "\n");
        } catch (Throwable ignored) {}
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
