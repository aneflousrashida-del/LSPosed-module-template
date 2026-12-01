package com.example.module;

import android.app.Activity;
import android.graphics.Color;
import android.os.Bundle;
import android.util.Log;
import android.view.Gravity;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import androidx.annotation.NonNull;

import java.lang.reflect.Method;

import io.github.libxposed.api.XposedInterface;
import io.github.libxposed.api.XposedModule;
import io.github.libxposed.api.XposedModuleInterface;
import io.github.libxposed.api.annotations.AfterInvocation;
import io.github.libxposed.api.annotations.XposedHooker;

public class MainModule extends XposedModule {

    private static final String TAG = "Speedhack";
    private static boolean isNativeLoaded = false;
    private static double currentSpeed = 1.0;

    public static native void initNativeHooks();
    public static native void setSpeed(double speed);

    public MainModule(@NonNull XposedInterface base, @NonNull XposedModuleInterface.ModuleLoadedParam param) {
        super(base, param);
    }

    @Override
    public void onPackageReady(@NonNull XposedModuleInterface.PackageReadyParam param) {
        super.onPackageReady(param);

        if (!isNativeLoaded) {
            try {
                // جلب مسار مجلد المكتبات الخاص بوحدة Xposed نفسها وليس اللعبة
                String nativeLibDir = getApplicationInfo().nativeLibraryDir;
                System.load(nativeLibDir + "/libshadowhook.so");
                System.load(nativeLibDir + "/libspeedhack.so");

                initNativeHooks();
                isNativeLoaded = true;
                log(Log.INFO, TAG, "Speedhack loaded successfully in: " + param.getPackageName());
            } catch (Throwable t) {
                log(Log.ERROR, TAG, "Failed to load native libraries from " + getApplicationInfo().nativeLibraryDir, t);
            }
        }

        // ربط دالة Activity.onCreate لإظهار لوحة التحكم داخل اللعبة
        try {
            Method onCreateMethod = Activity.class.getDeclaredMethod("onCreate", Bundle.class);
            hook(onCreateMethod, ActivityOnCreateHooker.class);
        } catch (Throwable t) {
            log(Log.ERROR, TAG, "Failed to hook Activity.onCreate", t);
        }
    }

    @XposedHooker
    public static class ActivityOnCreateHooker implements XposedInterface.Hooker {
        @AfterInvocation
        public static void after(@NonNull XposedInterface.AfterHookCallback callback) {
            if (!isNativeLoaded) return;
            Activity activity = (Activity) callback.getThisObject();
            if (activity != null) {
                addFloatingControl(activity);
            }
        }
    }

    private static void addFloatingControl(Activity activity) {
        FrameLayout rootLayout = activity.findViewById(android.R.id.content);
        if (rootLayout == null) return;

        // تجنب تكرار اللوحة إذا تم استدعاء onCreate أكثر من مرة
        if (rootLayout.findViewWithTag("speedhack_panel") != null) return;

        LinearLayout panel = new LinearLayout(activity);
        panel.setTag("speedhack_panel");
        panel.setOrientation(LinearLayout.HORIZONTAL);
        panel.setBackgroundColor(Color.parseColor("#B0000000"));
        panel.setPadding(12, 6, 12, 6);

        TextView speedText = new TextView(activity);
        speedText.setText(currentSpeed + "x");
        speedText.setTextColor(Color.WHITE);
        speedText.setPadding(16, 0, 16, 0);

        Button btnDown = new Button(activity);
        btnDown.setText("-");
        btnDown.setOnClickListener(v -> {
            currentSpeed = (currentSpeed <= 1.0) ? Math.max(0.1, currentSpeed - 0.2) : currentSpeed - 1.0;
            currentSpeed = Math.round(currentSpeed * 10.0) / 10.0;
            setSpeed(currentSpeed);
            speedText.setText(currentSpeed + "x");
        });

        Button btnUp = new Button(activity);
        btnUp.setText("+");
        btnUp.setOnClickListener(v -> {
            currentSpeed = (currentSpeed < 1.0) ? currentSpeed + 0.2 : currentSpeed + 1.0;
            currentSpeed = Math.round(currentSpeed * 10.0) / 10.0;
            setSpeed(currentSpeed);
            speedText.setText(currentSpeed + "x");
        });

        panel.addView(btnDown);
        panel.addView(speedText);
        panel.addView(btnUp);

        FrameLayout.LayoutParams params = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT
        );
        params.gravity = Gravity.TOP | Gravity.END;
        params.topMargin = 80;
        params.rightMargin = 20;

        rootLayout.addView(panel, params);
    }
}
