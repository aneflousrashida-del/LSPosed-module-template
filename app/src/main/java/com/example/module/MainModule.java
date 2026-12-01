package com.example.module;

import android.util.Log;
import androidx.annotation.NonNull;
import io.github.libxposed.api.XposedModule;
import io.github.libxposed.api.XposedModuleInterface;

public class MainModule extends XposedModule {

    private static final String TAG = "Speedhack";
    private static boolean isNativeLoaded = false;

    public static native void initNativeHooks();

    // استدعاء لـ API 101 (في حال اعتبرها ShizuPosed وحدة 101)
    @Override
    public void onPackageLoaded(@NonNull XposedModuleInterface.PackageLoadedParam param) {
        super.onPackageLoaded(param);
        activateSpeedhack(param.getPackageName());
    }

    // استدعاء لـ API 102 (الإصدار الحديث)
    @Override
    public void onPackageReady(@NonNull XposedModuleInterface.PackageReadyParam param) {
        super.onPackageReady(param);
        activateSpeedhack(param.getPackageName());
    }

    private void activateSpeedhack(String packageName) {
        if (isNativeLoaded) return;
        try {
            // في بيئة libxposed، يتم ربط مكتبات الوحدة تلقائياً بـ ClassLoader
            System.loadLibrary("shadowhook");
            System.loadLibrary("speedhack");

            initNativeHooks();
            isNativeLoaded = true;
            log(Log.INFO, TAG, "SUCCESS! Speedhack 2.0x active in: " + packageName);
        } catch (Throwable t) {
            // محاولة بديلة عبر المسار المباشر إذا فشل التحميل الافتراضي
            try {
                String dir = getModuleApplicationInfo().nativeLibraryDir;
                System.load(dir + "/libshadowhook.so");
                System.load(dir + "/libspeedhack.so");
                initNativeHooks();
                isNativeLoaded = true;
                log(Log.INFO, TAG, "SUCCESS (Fallback)! Speedhack 2.0x active in: " + packageName);
            } catch (Throwable t2) {
                log(Log.ERROR, TAG, "CRITICAL: Failed to load native libs in " + packageName, t2);
            }
        }
    }
}
