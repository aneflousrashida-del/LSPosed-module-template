package com.example.module;

import android.util.Log;
import androidx.annotation.NonNull;
import io.github.libxposed.api.XposedModule;
import io.github.libxposed.api.XposedModuleInterface;

public class MainModule extends XposedModule {

    private static final String TAG = "Speedhack";
    private static boolean isNativeLoaded = false;

    public static native void initNativeHooks();

    // هذا البلوك يُنفذ تلقائياً بمجرد أن يقوم ShizuPosed بتحميل الكلاس في ذاكرة اللعبة!
    static {
        try {
            System.loadLibrary("shadowhook");
            System.loadLibrary("speedhack");
            initNativeHooks();
            isNativeLoaded = true;
            Log.i(TAG, "SUCCESS (Static Init)! Speedhack 2.0x active in RAM!");
        } catch (Throwable t) {
            Log.e(TAG, "Static loadLibrary failed, will retry in constructor/methods: " + t.getMessage());
        }
    }

    // دالة البناء الافتراضية التي يستدعيها محرك Xposed / ShizuPosed عند إنشاء الوحدة
    public MainModule() {
        super();
        activateSpeedhack("Constructor");
    }

    @Override
    public void onPackageLoaded(@NonNull XposedModuleInterface.PackageLoadedParam param) {
        super.onPackageLoaded(param);
        activateSpeedhack(param.getPackageName());
    }

    @Override
    public void onPackageReady(@NonNull XposedModuleInterface.PackageReadyParam param) {
        super.onPackageReady(param);
        activateSpeedhack(param.getPackageName());
    }

    private void activateSpeedhack(String source) {
        if (isNativeLoaded) return;
        try {
            System.loadLibrary("shadowhook");
            System.loadLibrary("speedhack");
            initNativeHooks();
            isNativeLoaded = true;
            Log.i(TAG, "SUCCESS! Speedhack 2.0x active via: " + source);
        } catch (Throwable t) {
            try {
                String dir = getModuleApplicationInfo().nativeLibraryDir;
                System.load(dir + "/libshadowhook.so");
                System.load(dir + "/libspeedhack.so");
                initNativeHooks();
                isNativeLoaded = true;
                Log.i(TAG, "SUCCESS (Fallback)! Speedhack 2.0x active via: " + source);
            } catch (Throwable t2) {
                Log.e(TAG, "CRITICAL: Failed to load native libs via " + source, t2);
            }
        }
    }
}
