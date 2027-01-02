package org.vita3k.emulator;

import android.Manifest;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.content.res.AssetFileDescriptor;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.hardware.input.InputManager;
import android.net.ConnectivityManager;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.RouteInfo;
import android.net.Uri;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.Log;
import android.view.KeyEvent;
import android.view.Surface;
import android.view.ViewGroup;
import android.view.View;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;
import android.widget.RelativeLayout;
import android.widget.Toast;

import androidx.annotation.Keep;
import androidx.compose.ui.platform.ComposeView;
import androidx.core.app.ActivityCompat;
import androidx.core.content.FileProvider;
import androidx.core.content.pm.ShortcutInfoCompat;
import androidx.core.content.pm.ShortcutManagerCompat;
import androidx.core.graphics.drawable.IconCompat;
import androidx.core.view.ViewCompat;
import androidx.core.view.WindowCompat;
import androidx.core.view.WindowInsetsCompat;
import androidx.core.view.WindowInsetsControllerCompat;
import androidx.lifecycle.Lifecycle;
import androidx.lifecycle.LifecycleOwner;
import androidx.lifecycle.LifecycleRegistry;
import androidx.lifecycle.ViewModelProvider;
import androidx.lifecycle.ViewModelStore;
import androidx.lifecycle.ViewModelStoreOwner;
import androidx.lifecycle.ViewTreeLifecycleOwner;
import androidx.savedstate.SavedStateRegistry;
import androidx.savedstate.SavedStateRegistryController;
import androidx.savedstate.SavedStateRegistryOwner;
import androidx.savedstate.ViewTreeSavedStateRegistryOwner;
import androidx.lifecycle.ViewTreeViewModelStoreOwner;

import java.io.File;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.util.Arrays;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.FutureTask;
import java.util.concurrent.atomic.AtomicBoolean;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLDummyEdit;
import org.libsdl.app.VitaTextEdit;
import org.libsdl.app.SDLSurface;
import org.vita3k.emulator.data.AppStorage;
import org.vita3k.emulator.data.NativeImeState;
import org.vita3k.emulator.overlay.InputOverlay;
import org.vita3k.emulator.overlay.OverlayLayout;
import org.vita3k.emulator.overlay.OverlayStore;
import org.vita3k.emulator.ui.screens.emulation.NativeImeOverlayHost;
import org.vita3k.emulator.ui.screens.emulation.EmulationPauseMenuHost;
import org.vita3k.emulator.ui.viewmodel.EmulationSessionViewModel;
import org.vita3k.emulator.ui.viewmodel.SettingsViewModel;

public class Emulator extends SDLActivity
        implements InputManager.InputDeviceListener, LifecycleOwner, SavedStateRegistryOwner, ViewModelStoreOwner
{
    private static final String TAG = "Vita3K";
    private static final long IME_RESTORE_DELAY_MS = 250L;
    public static final String EXTRA_TITLE_ID = "title_id";
    public static final String EXTRA_GAME_TITLE = "game_title";
    protected static final String APP_RESTART_PARAMETERS = "AppStartParameters";
    static final int FILE_DIALOG_CODE = 545;
    static final int FOLDER_DIALOG_CODE = 546;
    static final int FOLDER_ACCESS_SETTINGS_CODE = 547;
    static final int FOLDER_ACCESS_PERMISSION_CODE = 548;
    private static final int WIFI_SSID_PERMISSION_REQUEST_CODE = 549;
    public interface ImagePathResultCallback {
        void onResult(String path);
    }
    private final LifecycleRegistry lifecycleRegistry = new LifecycleRegistry(this);
    private final SavedStateRegistryController savedStateRegistryController =
            SavedStateRegistryController.create(this);
    private final ViewModelStore composeViewModelStore = new ViewModelStore();
    private final AtomicBoolean wifiSsidPermissionRequestStarted = new AtomicBoolean(false);
    private String currentGameId = "";
    private EmuSurface mSurface;
    private ComposeView imeOverlayView;
    private ComposeView pauseMenuView;
    private EmulationSessionViewModel sessionViewModel;
    private SettingsViewModel pauseSettingsViewModel;
    private SettingsViewModel pauseGlobalSettingsViewModel;
    private InputManager inputManager;
    private boolean nativeKeyboardRequested;
    private boolean imeDismissedByUser;
    private boolean imeVisible;
    private boolean imeWasVisibleSinceRequest;
    private boolean suppressImeHiddenHandler;
    // Posted even from the UI thread, so an IME state update never runs before one queued earlier
    private final Handler imeStateHandler = new Handler(Looper.getMainLooper());
    private boolean restoreImeAfterPauseMenu;
    private boolean imeRefreshPending;
    private long lastImeCompletionUptimeMs;
    private int imeRequestId;
    private RelativeLayout.LayoutParams lastTextInputLayoutParams;
    private int lastTextInputType;
    private boolean hasLastTextInputState;
    private ImagePathResultCallback pendingImagePathCallback;

    public static Intent createLaunchIntent(Context context, String titleId, String gameTitle) {
        Intent intent = new Intent(context, Emulator.class);
        if (titleId != null && !titleId.isEmpty()) {
            intent.putExtra(EXTRA_TITLE_ID, titleId);
        }
        if (gameTitle != null && !gameTitle.isEmpty()) {
            intent.putExtra(EXTRA_GAME_TITLE, gameTitle);
        }
        intent.addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP);
        return intent;
    }

    protected boolean isImGuiFrontend() {
        return false;
    }

    public InputOverlay getmOverlay() {
        return mSurface != null ? mSurface.getmOverlay() : null;
    }

    @Keep
    public void setCurrentGameId(String gameId){
        runOnUiThread(() -> {
            currentGameId = overlayGameId(gameId);
            refreshControllerOverlayScope();
            if (sessionViewModel != null) {
                String runningAppTitle = "";
                try {
                    runningAppTitle = NativeLib.INSTANCE.getRunningAppTitle();
                } catch (Throwable ignored) {
                }
                sessionViewModel.updateRunningApp(currentGameId, runningAppTitle);
            }
            releaseControllerOverlayInputs();
            refreshUiState(true);
        });
    }

    /**
     * This method is called by SDL before loading the native shared libraries.
     * It can be overridden to provide names of shared libraries to be loaded.
     * The default implementation returns the defaults. It never returns null.
     * An array returned by a new implementation must at least contain "SDL2".
     * Also keep in mind that the order the libraries are loaded may matter.
     *
     * @return names of shared libraries to be loaded (e.g. "SDL3", "main").
     */
    @Override
    protected String[] getLibraries() {
        return new String[] { "Vita3K" };
    }

    @Override
    protected SDLSurface createSDLSurface(Context context) {
        mSurface = new EmuSurface(context);
        mSurface.post(() -> {
            if (mSurface.getParent() instanceof ViewGroup) {
                InputOverlay overlay = getmOverlay();
                if (overlay != null && overlay.getParent() == null) {
                    ((ViewGroup) mSurface.getParent()).addView(overlay);
                }
                refreshControllerOverlayScope();
                if (!isImGuiFrontend())
                    refreshUiState(true);
            }
        });
        return mSurface;
    }

    @Override
    protected String[] getArguments() {
        Intent intent = getIntent();

        // Check for restart parameters first (used by in-process relaunches)
        String[] args = intent.getStringArrayExtra(APP_RESTART_PARAMETERS);
        if (args != null && args.length > 0)
            return args;

        // Check for title_id from MainActivity launch
        String titleId = intent.getStringExtra(EXTRA_TITLE_ID);
        if (titleId != null && !titleId.isEmpty())
            return new String[]{"-r", titleId};

        return new String[]{};
    }

    @Override
    protected void onNewIntent(Intent intent){
        super.onNewIntent(intent);
        final Intent currentIntent = getIntent();
        setIntent(intent);
        if (!hasLaunchRequest(intent))
            return;

        if (isSameLaunchRequest(currentIntent, intent) && NativeLib.INSTANCE.isAppRunning())
            return;

        requestRelaunchFromIntent(intent);
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (!ensureNativeSessionInitialized()) {
            finish();
            return;
        }
        savedStateRegistryController.performAttach();
        savedStateRegistryController.performRestore(savedInstanceState);
        lifecycleRegistry.handleLifecycleEvent(Lifecycle.Event.ON_CREATE);
        prepareComposeHostTree();
        setWindowStyle(true);
        applyImmersiveMode();
        refreshNativeDisplayRotation();

        currentGameId = overlayGameId(resolveCurrentTitleId(getIntent()));
        if (isImGuiFrontend())
            return;

        String gameTitle = getIntent().getStringExtra(EXTRA_GAME_TITLE);
        sessionViewModel = new EmulationSessionViewModel(getApplication());
        sessionViewModel.initialize(currentGameId, gameTitle);
        inputManager = (InputManager) getSystemService(Context.INPUT_SERVICE);
        if (inputManager != null) {
            inputManager.registerInputDeviceListener(this, null);
        }
        updateControllerConnectionState();
        refreshControllerOverlayScope();
        syncOverlayFromSession();
        installImeOverlay();
        installPauseMenu();
        installKeyboardVisibilityListener();
        refreshUiState(false);
    }

    @Override
    protected void onResume() {
        super.onResume();
        lifecycleRegistry.handleLifecycleEvent(Lifecycle.Event.ON_RESUME);
        refreshNativeDisplayRotation();
        if (!isImGuiFrontend()) {
            refreshUiState(false);
            updateControllerConnectionState();
        }
        resumeFromBackgroundIfNeeded();
    }

    @Keep
    public byte[] getConnectedWifiSsid() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M
                && ActivityCompat.checkSelfPermission(this, Manifest.permission.ACCESS_FINE_LOCATION) != PackageManager.PERMISSION_GRANTED) {
            requestWifiSsidLocationPermission();
            return null;
        }
        String ssid = null;
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                ConnectivityManager connectivityManager = (ConnectivityManager) getApplicationContext().getSystemService(Context.CONNECTIVITY_SERVICE);
                Network network = connectivityManager != null ? connectivityManager.getActiveNetwork() : null;
                NetworkCapabilities capabilities = network != null ? connectivityManager.getNetworkCapabilities(network) : null;
                if (capabilities != null && capabilities.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
                    && capabilities.getTransportInfo() instanceof WifiInfo) {
                    ssid = normalizeWifiSsid((WifiInfo) capabilities.getTransportInfo());
                }
            }
            if (ssid == null) {
                WifiManager wifiManager = (WifiManager) getApplicationContext().getSystemService(Context.WIFI_SERVICE);
                WifiInfo wifiInfo = wifiManager != null ? wifiManager.getConnectionInfo() : null;
                ssid = normalizeWifiSsid(wifiInfo);
            }
        } catch (SecurityException error) {
            Log.w(TAG, "Cannot read connected Wi-Fi SSID", error);
        }
        return ssid != null ? ssid.getBytes(StandardCharsets.UTF_8) : null;
    }

    private void requestWifiSsidLocationPermission() {
        if (!wifiSsidPermissionRequestStarted.compareAndSet(false, true))
            return;
        runOnUiThread(() -> {
            if (ActivityCompat.checkSelfPermission(this, Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED)
                return;
            ActivityCompat.requestPermissions(
                    this,
                    new String[] { Manifest.permission.ACCESS_COARSE_LOCATION, Manifest.permission.ACCESS_FINE_LOCATION },
                    WIFI_SSID_PERMISSION_REQUEST_CODE);
        });
    }

    @Keep
    public String[] getConnectedWifiNetworkConfig() {
        try {
            ConnectivityManager connectivityManager = (ConnectivityManager) getApplicationContext().getSystemService(Context.CONNECTIVITY_SERVICE);
            if (connectivityManager == null)
                return null;
            for (Network network : connectivityManager.getAllNetworks()) {
                NetworkCapabilities capabilities = connectivityManager.getNetworkCapabilities(network);
                if (capabilities == null || !capabilities.hasTransport(NetworkCapabilities.TRANSPORT_WIFI))
                    continue;
                LinkProperties linkProperties = connectivityManager.getLinkProperties(network);
                if (linkProperties == null || linkProperties.getInterfaceName() == null)
                    continue;
                String gateway = null;
                for (RouteInfo route : linkProperties.getRoutes()) {
                    InetAddress address = route.getGateway();
                    if (route.isDefaultRoute() && address instanceof Inet4Address && !address.isAnyLocalAddress()) {
                        gateway = address.getHostAddress();
                        break;
                    }
                }
                if (gateway == null)
                    continue;
                String[] dnsServers = new String[2];
                for (InetAddress address : linkProperties.getDnsServers()) {
                    if (address instanceof Inet4Address) {
                        if (dnsServers[0] == null)
                            dnsServers[0] = address.getHostAddress();
                        else if (dnsServers[1] == null)
                            dnsServers[1] = address.getHostAddress();
                    }
                }
                if (dnsServers[0] != null)
                    return new String[] { linkProperties.getInterfaceName(), gateway, dnsServers[0], dnsServers[1] };
            }
        } catch (SecurityException error) {
            Log.w(TAG, "Cannot read connected Wi-Fi network configuration", error);
        }
        return null;
    }

    private static String normalizeWifiSsid(WifiInfo wifiInfo) {
        if (wifiInfo == null)
            return null;
        String ssid = wifiInfo.getSSID();
        if (ssid == null || WifiManager.UNKNOWN_SSID.equals(ssid))
            return null;
        if (ssid.length() >= 2 && ssid.charAt(0) == '"' && ssid.charAt(ssid.length() - 1) == '"')
            ssid = ssid.substring(1, ssid.length() - 1);
        return ssid.isEmpty() ? null : ssid;
    }

    @Override
    public void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        refreshNativeDisplayRotation();
    }

    @Override
    protected void onStart() {
        super.onStart();
        lifecycleRegistry.handleLifecycleEvent(Lifecycle.Event.ON_START);
    }

    @Override
    protected void onPause() {
        suspendForBackgroundIfNeeded();
        lifecycleRegistry.handleLifecycleEvent(Lifecycle.Event.ON_PAUSE);
        super.onPause();
    }

    @Override
    protected void onStop() {
        lifecycleRegistry.handleLifecycleEvent(Lifecycle.Event.ON_STOP);
        super.onStop();
    }

    @Override
    protected void onDestroy() {
        if (inputManager != null) {
            inputManager.unregisterInputDeviceListener(this);
        }
        lifecycleRegistry.handleLifecycleEvent(Lifecycle.Event.ON_DESTROY);
        composeViewModelStore.clear();
        super.onDestroy();
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        savedStateRegistryController.performSave(outState);
        super.onSaveInstanceState(outState);
    }

    @Override
    public void onBackPressed() {
        if (sessionViewModel != null && sessionViewModel.handleBackPressed(this))
            return;

        super.onBackPressed();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            refreshUiState(false);
        }
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event) {
        if (isImGuiFrontend())
            return super.dispatchKeyEvent(event);

        if (event.getKeyCode() == KeyEvent.KEYCODE_BACK && nativeKeyboardRequested) {
            if (event.getAction() == KeyEvent.ACTION_UP && event.getRepeatCount() == 0) {
                dismissImeFromKeyboard(mTextEdit);
            }
            return true;
        }

        if (event.getKeyCode() == KeyEvent.KEYCODE_BACK) {
            if (event.getAction() == KeyEvent.ACTION_UP
                    && event.getRepeatCount() == 0
                    && sessionViewModel != null
                    && sessionViewModel.handleBackPressed(this)) {
                return true;
            }
            return true;
        }

        if (event.getKeyCode() == KeyEvent.KEYCODE_BUTTON_MODE
                && event.getAction() == KeyEvent.ACTION_DOWN
                && event.getRepeatCount() == 0) {
            openPauseMenuFromController();
            return true;
        }

        return super.dispatchKeyEvent(event);
    }

    @Keep
    public void restartApp(String app_path, String exec_path, String exec_args){
        final String[] guestArgs = exec_args != null && !exec_args.isEmpty()
                ? new String[]{exec_args}
                : new String[0];
        requestNativeRelaunch(app_path, exec_path, guestArgs, !exec_path.isEmpty());
    }

    @Keep
    public void setControllerOverlayState(int overlay_mask, boolean edit, boolean reset){
        InputOverlay overlay = getmOverlay();
        if (overlay == null)
            return;

        overlay.setState(overlay_mask);
        overlay.setIsInEditMode(edit);

        if(reset)
            overlay.resetButtonPlacement();
    }

    @Keep
    public void setControllerOverlayLayout(OverlayLayout layout) {
        InputOverlay overlay = getmOverlay();
        if (overlay != null && layout != null)
            overlay.setLayout(layout);
    }

    private int mSavedOverlayMask = 0;

    @Keep
    public void setKeyboardActive(boolean active) {
        runOnUiThread(() -> {
            ++imeRequestId;
            imeRefreshPending = false;
            nativeKeyboardRequested = active;
            imeDismissedByUser = false;
            restoreImeAfterPauseMenu = false;
            suppressImeHiddenHandler = false;
            imeWasVisibleSinceRequest = active && imeVisible;
            if (active) {
                lastImeCompletionUptimeMs = 0;
            }
            applyKeyboardOverlayState(active);
            if (active) {
                scheduleVitaTextEditSwap();
                ensureOverlayUiOrder();
            }
        });
    }

    public void updateNativeImeState(boolean sceImeActive,
            boolean dialogActive,
            String text,
            int preeditStart,
            int preeditLength,
            int caretIndex,
            boolean multiline,
            String enterLabel) {
        imeStateHandler.post(() -> {
            if (sessionViewModel == null) {
                return;
            }

            sessionViewModel.updateImeState(new NativeImeState(
                    sceImeActive,
                    dialogActive,
                    text != null ? text : "",
                    preeditStart,
                    preeditLength,
                    caretIndex,
                    multiline,
                    enterLabel != null ? enterLabel : ""));
        });
    }

    public void clearNativeImeState() {
        imeStateHandler.post(() -> {
            if (sessionViewModel != null) {
                sessionViewModel.updateImeState(null);
            }
        });
    }

    @Keep
    public void setControllerOverlayScale(float scale){
        InputOverlay overlay = getmOverlay();
        if (overlay != null)
            overlay.setScale(scale);
    }

    @Keep
    public void setControllerOverlayOpacity(int opacity){
        InputOverlay overlay = getmOverlay();
        if (overlay != null)
            overlay.setOpacity(opacity);
    }

    public void releaseControllerOverlayInputs() {
        InputOverlay overlay = getmOverlay();
        if (overlay != null)
            overlay.releaseAllInputs();
    }

    public OverlayLayout captureControllerOverlayLayout() {
        InputOverlay overlay = getmOverlay();
        if (overlay != null)
            return overlay.captureLayout();

        return OverlayStore.defaultLayout(this);
    }

    public void refreshControllerOverlayScope() {
        InputOverlay overlay = getmOverlay();
        if (overlay != null) {
            overlay.refreshOverlayScope(currentGameId);
        }
    }

    public void requestNativeQuit() {
        runOnUiThread(() -> {
            try {
                NativeLib.INSTANCE.requestAppQuit();
            } catch (Throwable ignored) {
            }
            if (!isFinishing()) {
                finish();
            }
        });
    }

    public void ensurePauseMenuOnTop() {
        ensureOverlayUiOrder();
    }

    public void ensureOverlayUiOrder() {
        if (imeOverlayView != null) {
            imeOverlayView.bringToFront();
        }
        if (pauseMenuView != null) {
            pauseMenuView.bringToFront();
        }
    }

    public void prepareImeForPauseMenu() {
        runOnUiThread(() -> {
            if (nativeKeyboardRequested && !imeDismissedByUser) {
                restoreImeAfterPauseMenu = true;
                suppressImeHiddenHandler = true;
            }
        });
    }

    public void restoreImeAfterPauseMenu() {
        runOnUiThread(() -> {
            if (!restoreImeAfterPauseMenu) {
                suppressImeHiddenHandler = false;
                return;
            }

            restoreImeAfterPauseMenu = false;
            suppressImeHiddenHandler = false;
            if (!nativeKeyboardRequested || imeDismissedByUser || isFinishing() || (imeVisible && !imeRefreshPending)) {
                return;
            }

            ensureOverlayUiOrder();
            View anchor = mSurface != null ? mSurface : getWindow().getDecorView();
            final int request = imeRequestId;
            anchor.postDelayed(() -> {
                if (request != imeRequestId || !nativeKeyboardRequested || imeDismissedByUser
                        || isFinishing() || restoreImeAfterPauseMenu || sessionViewModel == null
                        || sessionViewModel.getUiState().getShowMenu()
                        || sessionViewModel.getUiState().isEditingControls()) {
                    return;
                }

                // SDL may have shown the keyboard before we could replace or restart the editor.
                if (imeRefreshPending && mTextEdit != null && mTextEdit.getVisibility() == View.VISIBLE) {
                    refreshVitaTextEdit(request);
                } else if (imeRefreshPending || !imeVisible) {
                    imeRefreshPending = false;
                    restoreVitaTextInput();
                }
            }, 32L);
        });
    }

    private View hideImeAndRestoreFocus(View source) {
        View target = source != null ? source : (mSurface != null ? mSurface : getWindow().getDecorView());
        InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
        if (imm != null) {
            imm.hideSoftInputFromWindow(target.getWindowToken(), 0);
        }
        target.clearFocus();
        if (mTextEdit instanceof VitaTextEdit) {
            ((VitaTextEdit) mTextEdit).clearConnectionState();
        }
        if (mSurface != null) {
            mSurface.requestFocus();
        }
        return target;
    }

    public void completeImeFromKeyboard(View source) {
        runOnUiThread(() -> {
            if (!nativeKeyboardRequested || imeDismissedByUser) {
                return;
            }

            long now = SystemClock.uptimeMillis();
            if (now - lastImeCompletionUptimeMs < 150L) {
                return;
            }
            final int submitted;
            try {
                submitted = NativeLib.INSTANCE.submitIme();
                if (submitted == NativeLib.IME_SUBMIT_FAILED) {
                    return;
                }
            } catch (Throwable error) {
                Log.w(TAG, "Failed to submit IME input", error);
                return;
            }
            lastImeCompletionUptimeMs = now;

            // PRESS_ENTER can switch fields in the same sceIme session.
            // Only the guest knows when it is finished with the keyboard.
            if (submitted == NativeLib.IME_SUBMIT_REGULAR) {
                if (mTextEdit instanceof VitaTextEdit) {
                    ((VitaTextEdit) mTextEdit).clearConnectionState();
                }
                scheduleVitaTextEditSwap();
                return;
            }

            imeDismissedByUser = true;
            restoreImeAfterPauseMenu = false;
            suppressImeHiddenHandler = true;
            applyKeyboardOverlayState(false);

            hideImeAndRestoreFocus(source);
        });
    }

    public void dismissImeFromKeyboard(View source) {
        runOnUiThread(() -> {
            if (!nativeKeyboardRequested || isFinishing()) {
                return;
            }

            long now = SystemClock.uptimeMillis();
            if (now - lastImeCompletionUptimeMs < 150L) {
                return;
            }
            lastImeCompletionUptimeMs = now;

            View target = hideImeAndRestoreFocus(source);

            NativeImeState imeState = sessionViewModel != null ? sessionViewModel.getImeState() : null;
            boolean dialogActive = imeState != null && imeState.getDialogActive();

            boolean dismissedInNative = false;
            try {
                dismissedInNative = NativeLib.INSTANCE.dismissIme();
            } catch (Throwable ignored) {
            }

            restoreImeAfterPauseMenu = false;
            suppressImeHiddenHandler = true;

            if (dismissedInNative && dialogActive) {
                imeDismissedByUser = true;
                applyKeyboardOverlayState(false);
                return;
            }

            imeDismissedByUser = false;

            if (sessionViewModel != null
                    && (sessionViewModel.getUiState().getShowMenu()
                    || sessionViewModel.getUiState().isEditingControls())) {
                restoreImeAfterPauseMenu = true;
                return;
            }

            scheduleImeRestoreCheck(target);
        });
    }

    private void scheduleImeRestoreCheck(View anchor) {
        View target = anchor != null ? anchor : (mSurface != null ? mSurface : getWindow().getDecorView());
        ensureOverlayUiOrder();
        target.postDelayed(() -> {
            NativeImeState imeState = sessionViewModel != null ? sessionViewModel.getImeState() : null;
            boolean imeStillActive = imeState != null
                    && (imeState.getSceImeActive() || imeState.getDialogActive());

            if (!nativeKeyboardRequested
                    || !imeStillActive
                    || imeVisible
                    || isFinishing()
                    || (sessionViewModel != null
                    && (sessionViewModel.getUiState().getShowMenu()
                    || sessionViewModel.getUiState().isEditingControls()))) {
                return;
            }

            restoreVitaTextInput();
            ensureOverlayUiOrder();
        }, IME_RESTORE_DELAY_MS);
    }

    public void openPauseMenuFromController() {
        runOnUiThread(() -> {
            if (sessionViewModel == null || isFinishing() || sessionViewModel.getUiState().getShowMenu()
                    || sessionViewModel.getUiState().isEditingControls()) {
                return;
            }

            ensurePauseMenuOnTop();
            sessionViewModel.openMenu(this, true);
        });
    }

    @Keep
    public boolean requestInstallUpdate() {
        FutureTask<Boolean> request = new FutureTask<>(() -> {
            File externalFilesDir = getExternalFilesDir(null);
            File apkFile = new File(externalFilesDir != null ? externalFilesDir : getFilesDir(), "vita3k-latest.apk");

            if (!apkFile.isFile()) {
                Log.e(TAG, "Update APK not found at " + apkFile.getAbsolutePath());
                Toast.makeText(this, R.string.update_apk_not_found, Toast.LENGTH_LONG).show();
                return false;
            }

            try {
                Uri apkUri = FileProvider.getUriForFile(
                        this,
                        BuildConfig.APPLICATION_ID + ".fileprovider",
                        apkFile);
                Intent intent = new Intent(Intent.ACTION_INSTALL_PACKAGE);
                intent.setDataAndType(apkUri, "application/vnd.android.package-archive");
                intent.addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION);
                startActivity(intent);
                return true;
            } catch (android.content.ActivityNotFoundException | SecurityException | IllegalArgumentException e) {
                Log.e(TAG, "Failed to launch Android package installer.", e);
                Toast.makeText(this, R.string.update_installer_launch_failed, Toast.LENGTH_LONG).show();
                return false;
            }
        });
        runOnUiThread(request);
        try {
            return request.get();
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            Log.e(TAG, "Interrupted while requesting Android update installation.", e);
            return false;
        } catch (ExecutionException e) {
            Log.e(TAG, "Android update installation request failed.", e.getCause());
            return false;
        }
    }

    @Keep
    public static boolean createShortcut(Context context, String game_id, String game_name, File icon_file){
        if(context == null || game_id == null || game_id.isEmpty())
            return false;

        if(!ShortcutManagerCompat.isRequestPinShortcutSupported(context))
            return false;

        String shortcut_label = game_name != null && !game_name.isEmpty() ? game_name : game_id;

        // first look at the icon, its location should always be the same
        File src_icon = icon_file != null && icon_file.exists()
                ? icon_file
                : new File(context.getExternalFilesDir(null), "cache/icons/" + game_id + ".png");
        Bitmap icon;
        if(src_icon.exists())
            icon = BitmapFactory.decodeFile(src_icon.getPath());
        else
            icon = BitmapFactory.decodeResource(context.getResources(), R.mipmap.ic_launcher);
        if(icon == null)
            icon = BitmapFactory.decodeResource(context.getResources(), R.mipmap.ic_launcher);

        // intent to directly start the game
        Intent game_intent = createLaunchIntent(context, game_id, shortcut_label);
        game_intent.setAction("LAUNCH_" + game_id);

        // now create the pinned shortcut
        ShortcutInfoCompat shortcut = new ShortcutInfoCompat.Builder(context, game_id)
                .setShortLabel(shortcut_label)
                .setLongLabel(shortcut_label)
                .setIcon(IconCompat.createWithBitmap(icon))
                .setIntent(game_intent)
                .build();
        return ShortcutManagerCompat.requestPinShortcut(context, shortcut, null);
    }

    @Keep
    public boolean createShortcut(String game_id, String game_name){
        return createShortcut(getContext(), game_id, game_name, null);
    }

    @Keep
    public void showFileDialog() {
        if (!StorageAccess.hasStorageAccess(this)) {
            requestFolderAccess();
            return;
        }

        startActivityForResult(
                Intent.createChooser(
                        StorageAccess.createFilePickerIntent(new String[]{"*/*"}),
                        "Choose a file"),
                FILE_DIALOG_CODE);
    }

    @Keep
    public void showFolderDialog() {
        if (!StorageAccess.hasStorageAccess(this)) {
            requestFolderAccess();
            return;
        }

        startActivityForResult(
                Intent.createChooser(StorageAccess.createFolderPickerIntent(), "Choose a folder"),
                FOLDER_DIALOG_CODE);
    }

    public void requestImagePath(ImagePathResultCallback onResult) {
        pendingImagePathCallback = onResult;
        if (!StorageAccess.hasStorageAccess(this)) {
            requestFolderAccess();
            return;
        }

        launchImagePicker();
    }

    private void launchImagePicker() {
        startActivityForResult(
                Intent.createChooser(
                        StorageAccess.createFilePickerIntent(new String[]{"image/*"}),
                        "Choose an image"),
                FILE_DIALOG_CODE);
    }

    private void dispatchPendingImagePath(String path) {
        ImagePathResultCallback callback = pendingImagePathCallback;
        pendingImagePathCallback = null;
        if (callback != null) {
            callback.onResult(path);
        }
    }

    @Keep
    public int getNativeDisplayRotation() {
        // Returns the device's default display rotation (0, 90, 180, or 270 degrees)
        return getWindowManager().getDefaultDisplay().getRotation();
    }

    private void refreshNativeDisplayRotation() {
        try {
            setNativeDisplayRotation(getNativeDisplayRotation());
        } catch (Throwable ignored) {
        }
    }

    private native void setNativeDisplayRotation(int rotation);

    public native void filedialogReturn(String result_path);

    private void scheduleVitaTextEditSwap() {
        final int request = imeRequestId;
        final View anchor = mSurface != null ? mSurface : getWindow().getDecorView();
        anchor.post(() -> {
            if (mTextEdit == null) {
                anchor.post(() -> refreshVitaTextEdit(request));
            } else {
                refreshVitaTextEdit(request);
            }
        });
    }

    private void refreshVitaTextEdit(int request) {
        if (request != imeRequestId || !nativeKeyboardRequested || imeDismissedByUser
                || isFinishing()) {
            return;
        }
        if (restoreImeAfterPauseMenu || (sessionViewModel != null
                && (sessionViewModel.getUiState().getShowMenu()
                || sessionViewModel.getUiState().isEditingControls()))) {
            captureTextInputState(mTextEdit);
            imeRefreshPending = true;
            restoreImeAfterPauseMenu = true;
            return;
        }
        imeRefreshPending = false;
        if (!(mTextEdit instanceof VitaTextEdit)) {
            ensureVitaTextEdit();
            return;
        }

        // SDL reuses the editor across fields. A visible keyboard can still
        // be attached to the previous input connection.
        captureTextInputState(mTextEdit);
        if (mTextEdit.getVisibility() != View.VISIBLE || !mTextEdit.requestFocus()) {
            return;
        }
        InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
        if (imm != null) {
            imm.restartInput(mTextEdit);
            imm.showSoftInput(mTextEdit, 0);
        }
    }

    private void ensureVitaTextEdit() {
        if (!(mLayout instanceof RelativeLayout) || mTextEdit == null) {
            return;
        }

        captureTextInputState(mTextEdit);
        if (mTextEdit instanceof VitaTextEdit) {
            return;
        }

        final RelativeLayout.LayoutParams params =
                lastTextInputLayoutParams != null
                        ? new RelativeLayout.LayoutParams(lastTextInputLayoutParams)
                        : new RelativeLayout.LayoutParams(mTextEdit.getLayoutParams());
        final boolean visible = mTextEdit.getVisibility() == View.VISIBLE;
        final boolean focused = mTextEdit.hasFocus();

        mLayout.removeView(mTextEdit);
        final VitaTextEdit replacement = new VitaTextEdit(this);
        replacement.applyInputType(lastTextInputType);
        mTextEdit = replacement;
        mLayout.addView(mTextEdit, params);

        if (visible) {
            mTextEdit.setVisibility(View.VISIBLE);
            if (focused || nativeKeyboardRequested) {
                mTextEdit.requestFocus();
                showSoftKeyboard(mTextEdit);
            }
        }
    }

    private void captureTextInputState(SDLDummyEdit textEdit) {
        if (textEdit == null) {
            return;
        }

        if (textEdit.getLayoutParams() instanceof RelativeLayout.LayoutParams) {
            lastTextInputLayoutParams = new RelativeLayout.LayoutParams(
                    (RelativeLayout.LayoutParams) textEdit.getLayoutParams());
        }
        lastTextInputType = VitaTextEdit.getInputTypeValue(textEdit);
        hasLastTextInputState = true;
    }

    private void restoreVitaTextInput() {
        if (!hasLastTextInputState || !(mLayout instanceof RelativeLayout) || lastTextInputLayoutParams == null) {
            return;
        }

        if (mTextEdit == null) {
            final VitaTextEdit replacement = new VitaTextEdit(this);
            replacement.applyInputType(lastTextInputType);
            mTextEdit = replacement;
            mLayout.addView(mTextEdit, new RelativeLayout.LayoutParams(lastTextInputLayoutParams));
        } else {
            ensureVitaTextEdit();
            mTextEdit.setLayoutParams(new RelativeLayout.LayoutParams(lastTextInputLayoutParams));
            if (mTextEdit instanceof VitaTextEdit) {
                ((VitaTextEdit) mTextEdit).applyInputType(lastTextInputType);
            }
        }

        mTextEdit.setVisibility(View.VISIBLE);
        mTextEdit.requestFocus();
        showSoftKeyboard(mTextEdit);
    }

    private void showSoftKeyboard(View view) {
        final InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
        if (imm != null) {
            imm.showSoftInput(view, 0);
        }
        ensureOverlayUiOrder();
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);

        switch (requestCode) {
            case FOLDER_ACCESS_SETTINGS_CODE:
                if (StorageAccess.hasStorageAccess(this)) {
                    if (pendingImagePathCallback != null) {
                        launchImagePicker();
                    } else {
                        showFolderDialog();
                    }
                } else {
                    if (pendingImagePathCallback != null) {
                        dispatchPendingImagePath(null);
                    } else {
                        filedialogReturn("");
                    }
                }
                break;
            case FILE_DIALOG_CODE:
                if (pendingImagePathCallback != null) {
                    final String resolvedPath = resultCode == RESULT_OK && data != null && data.getData() != null
                            ? StorageAccess.resolveUriToPath(this, data.getData())
                            : null;
                    dispatchPendingImagePath(resolvedPath);
                    break;
                }
                if (resultCode != RESULT_OK || data == null || data.getData() == null) {
                    filedialogReturn("");
                    break;
                }
                {
                    final String resolvedPath = StorageAccess.resolveUriToPath(this, data.getData());
                    filedialogReturn(resolvedPath != null ? resolvedPath : "");
                }
                break;
            case FOLDER_DIALOG_CODE: {
                final String selectedPath = resultCode == RESULT_OK && data != null && data.getData() != null
                        ? StorageAccess.resolveTreeUriToPath(this, data.getData())
                        : null;
                filedialogReturn(selectedPath != null ? selectedPath : "");
                break;
            }
            default:
                break;
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);

        if (requestCode != FOLDER_ACCESS_PERMISSION_CODE) {
            if (requestCode == WIFI_SSID_PERMISSION_REQUEST_CODE
                    && ActivityCompat.checkSelfPermission(this, Manifest.permission.ACCESS_FINE_LOCATION) != PackageManager.PERMISSION_GRANTED) {
                Log.i(TAG, "Location access denied; Wi-Fi scan will use the Vita3K fallback SSID");
            }
            return;
        }

        if (StorageAccess.hasStorageAccess(this)) {
            if (pendingImagePathCallback != null) {
                launchImagePicker();
            } else {
                showFolderDialog();
            }
        } else {
            if (pendingImagePathCallback != null) {
                dispatchPendingImagePath(null);
            } else {
                filedialogReturn("");
            }
        }
    }

    private void requestFolderAccess() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            startActivityForResult(
                    StorageAccess.createManageAllFilesIntent(this),
                    FOLDER_ACCESS_SETTINGS_CODE);
            return;
        }

        ActivityCompat.requestPermissions(
                this,
                StorageAccess.missingStoragePermissions(this),
                FOLDER_ACCESS_PERMISSION_CODE);
    }

    private void applyImmersiveMode() {
        WindowCompat.setDecorFitsSystemWindows(getWindow(), false);
        WindowInsetsControllerCompat controller =
                ViewCompat.getWindowInsetsController(getWindow().getDecorView());
        if (controller != null) {
            controller.setSystemBarsBehavior(
                    WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            controller.hide(WindowInsetsCompat.Type.systemBars());
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
            WindowManager.LayoutParams attributes = getWindow().getAttributes();
            if (attributes.layoutInDisplayCutoutMode
                    != WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES) {
                attributes.layoutInDisplayCutoutMode =
                        WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
                getWindow().setAttributes(attributes);
            }
        }
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
    }

    private void installPauseMenu() {
        if (!(SDLActivity.getContentView() instanceof ViewGroup))
            return;

        ViewGroup contentView = (ViewGroup) SDLActivity.getContentView();
        prepareComposeHostView(contentView);
        pauseMenuView = new ComposeView(this);
        prepareComposeOverlayView(pauseMenuView);
        pauseMenuView.setLayoutParams(new ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT));
        pauseMenuView.setVisibility(View.GONE);
        contentView.addView(pauseMenuView);
        ensureOverlayUiOrder();
        EmulationPauseMenuHost.attach(
                this,
                pauseMenuView,
                sessionViewModel,
                getPauseSettingsViewModel(),
                getPauseGlobalSettingsViewModel());
    }

    private void installImeOverlay() {
        if (!(SDLActivity.getContentView() instanceof ViewGroup))
            return;

        ViewGroup contentView = (ViewGroup) SDLActivity.getContentView();
        prepareComposeHostView(contentView);
        imeOverlayView = new ComposeView(this);
        prepareComposeOverlayView(imeOverlayView);
        if (contentView instanceof RelativeLayout) {
            RelativeLayout.LayoutParams params = new RelativeLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT);
            params.addRule(RelativeLayout.ALIGN_PARENT_TOP);
            imeOverlayView.setLayoutParams(params);
        } else {
            imeOverlayView.setLayoutParams(new ViewGroup.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT));
        }
        imeOverlayView.setVisibility(View.GONE);
        contentView.addView(imeOverlayView);
        NativeImeOverlayHost.attach(imeOverlayView, sessionViewModel);
        ensureOverlayUiOrder();
    }

    private void installKeyboardVisibilityListener() {
        View root = getWindow().getDecorView();
        ViewCompat.setOnApplyWindowInsetsListener(root, (view, insets) -> {
            handleImeVisibilityChanged(insets.isVisible(WindowInsetsCompat.Type.ime()));
            return insets;
        });
        root.post(() -> {
            WindowInsetsCompat insets = ViewCompat.getRootWindowInsets(root);
            handleImeVisibilityChanged(insets != null && insets.isVisible(WindowInsetsCompat.Type.ime()));
        });
    }

    private void prepareComposeOverlayView(ComposeView composeView) {
        ViewTreeLifecycleOwner.set(composeView, this);
        ViewTreeSavedStateRegistryOwner.set(composeView, this);
        ViewTreeViewModelStoreOwner.set(composeView, this);
    }

    private void prepareComposeHostTree() {
        prepareComposeHostView(getWindow().getDecorView());
        View contentView = SDLActivity.getContentView();
        if (contentView != null) {
            prepareComposeHostView(contentView);
        }
    }

    private void prepareComposeHostView(View view) {
        if (view == null) {
            return;
        }
        ViewTreeLifecycleOwner.set(view, this);
        ViewTreeSavedStateRegistryOwner.set(view, this);
        ViewTreeViewModelStoreOwner.set(view, this);
    }

    private SettingsViewModel getPauseSettingsViewModel() {
        if (pauseSettingsViewModel == null) {
            ViewModelProvider provider = new ViewModelProvider(
                    this,
                    ViewModelProvider.AndroidViewModelFactory.getInstance(getApplication()));
            pauseSettingsViewModel = provider.get("pause-per-app-settings", SettingsViewModel.class);
        }
        return pauseSettingsViewModel;
    }

    private SettingsViewModel getPauseGlobalSettingsViewModel() {
        if (pauseGlobalSettingsViewModel == null) {
            ViewModelProvider provider = new ViewModelProvider(
                    this,
                    ViewModelProvider.AndroidViewModelFactory.getInstance(getApplication()));
            pauseGlobalSettingsViewModel = provider.get("pause-global-controller-settings", SettingsViewModel.class);
        }
        return pauseGlobalSettingsViewModel;
    }

    @Override
    public Lifecycle getLifecycle() {
        return lifecycleRegistry;
    }

    @Override
    public SavedStateRegistry getSavedStateRegistry() {
        return savedStateRegistryController.getSavedStateRegistry();
    }

    @Override
    public ViewModelStore getViewModelStore() {
        return composeViewModelStore;
    }

    private void handleImeVisibilityChanged(boolean visible) {
        if (imeVisible == visible) {
            return;
        }

        imeVisible = visible;
        if (visible) {
            imeWasVisibleSinceRequest = true;
            ensureOverlayUiOrder();
            return;
        }

        if (!nativeKeyboardRequested || imeDismissedByUser) {
            return;
        }

        if (suppressImeHiddenHandler) {
            suppressImeHiddenHandler = false;
            return;
        }

        if (sessionViewModel != null
                && (sessionViewModel.getUiState().getShowMenu()
                || sessionViewModel.getUiState().isEditingControls())) {
            restoreImeAfterPauseMenu = true;
            return;
        }

        if (imeWasVisibleSinceRequest) {
            dismissImeFromKeyboard(mTextEdit);
        }
    }

    private void applyKeyboardOverlayState(boolean active) {
        InputOverlay overlay = getmOverlay();
        if (overlay == null) {
            return;
        }

        if (active) {
            mSavedOverlayMask = overlay.getOverlayMask();
            setControllerOverlayState(0, false, false);
        } else {
            setControllerOverlayState(mSavedOverlayMask, false, false);
        }
    }

    private boolean ensureNativeSessionInitialized() {
        if (NativeLib.INSTANCE.isInitialized()) {
            return true;
        }

        final String storagePath = AppStorage.INSTANCE.storageRootPath(this);
        final boolean initialized = NativeLib.INSTANCE.init(storagePath);
        if (!initialized) {
            Log.e(TAG, "Failed to initialize native session for direct emulator launch");
            Toast.makeText(this, "Failed to initialize Vita3K.", Toast.LENGTH_LONG).show();
        }
        return initialized;
    }

    private void suspendForBackgroundIfNeeded() {
        if (isFinishing()) {
            return;
        }

        boolean running = false;
        try {
            running = NativeLib.INSTANCE.isAppRunning();
        } catch (Throwable ignored) {
        }
        if (!running) {
            return;
        }

        try {
            NativeLib.INSTANCE.setPauseReasonEnabled(NativeLib.PAUSE_REASON_BACKGROUND, true);
        } catch (Throwable ignored) {
        }
    }

    private void resumeFromBackgroundIfNeeded() {
        final View anchor = mSurface != null ? mSurface : getWindow().getDecorView();
        anchor.post(() -> {
            boolean running = false;
            try {
                running = NativeLib.INSTANCE.isAppRunning();
            } catch (Throwable ignored) {
            }
            if (!running) {
                return;
            }
            try {
                NativeLib.INSTANCE.setPauseReasonEnabled(NativeLib.PAUSE_REASON_BACKGROUND, false);
            } catch (Throwable ignored) {
            }
        });
    }

    private boolean hasLaunchRequest(Intent intent) {
        return intent != null
                && (hasRestartParameters(intent) || !resolveCurrentTitleId(intent).isEmpty());
    }

    private static String overlayGameId(String appPath) {
        if ("vs0:vsh/shell".equals(appPath))
            return "NPXS19999";
        return appPath != null ? appPath : "";
    }

    private boolean hasRestartParameters(Intent intent) {
        String[] args = intent != null ? intent.getStringArrayExtra(APP_RESTART_PARAMETERS) : null;
        return args != null && args.length > 0;
    }

    private boolean isSameLaunchRequest(Intent currentIntent, Intent intent) {
        final String[] currentArgs = currentIntent != null
                ? currentIntent.getStringArrayExtra(APP_RESTART_PARAMETERS)
                : null;
        final String[] incomingArgs = intent.getStringArrayExtra(APP_RESTART_PARAMETERS);
        if (!Arrays.equals(currentArgs, incomingArgs)) {
            return false;
        }

        return resolveCurrentTitleId(currentIntent).equals(resolveCurrentTitleId(intent));
    }

    private String resolveCurrentTitleId(Intent intent) {
        if (intent == null)
            return "";

        String titleId = intent.getStringExtra(EXTRA_TITLE_ID);
        if (titleId != null && !titleId.isEmpty())
            return titleId;

        String action = intent.getAction();
        if (action != null && action.startsWith("LAUNCH_"))
            return action.substring(7);

        String[] args = intent.getStringArrayExtra(APP_RESTART_PARAMETERS);
        if (args != null) {
            for (int i = 0; i + 1 < args.length; i++) {
                if ("-r".equals(args[i]))
                    return args[i + 1];
            }
        }

        return "";
    }

    private void requestRelaunchFromIntent(Intent intent) {
        final String[] args = intent != null ? intent.getStringArrayExtra(APP_RESTART_PARAMETERS) : null;
        if (args != null && args.length > 0) {
            final String titleId = resolveCurrentTitleId(intent);
            final String selfPath = extractSelfPath(args);
            requestNativeRelaunch(titleId, selfPath, extractGuestArgs(args), !selfPath.isEmpty());
            return;
        }

        final String titleId = resolveCurrentTitleId(intent);
        if (!titleId.isEmpty()) {
            requestNativeRelaunch(titleId, "", new String[0], false);
        }
    }

    private void requestNativeRelaunch(String titleId, String selfPath, String[] args, boolean loadExecReason) {
        try {
            NativeLib.INSTANCE.requestAppRelaunch(
                    titleId != null ? titleId : "",
                    selfPath != null ? selfPath : "",
                    args != null ? args : new String[0],
                    loadExecReason);
        } catch (Throwable error) {
            Log.e(TAG, "Failed to request native relaunch", error);
        }
    }

    private String extractSelfPath(String[] args) {
        if (args == null) {
            return "";
        }

        for (int i = 0; i + 1 < args.length; i++) {
            if ("--self".equals(args[i])) {
                return args[i + 1];
            }
        }

        return "";
    }

    private String[] extractGuestArgs(String[] args) {
        if (args == null) {
            return new String[0];
        }

        for (int i = 0; i + 1 < args.length; i++) {
            if ("--app-args".equals(args[i])) {
                return new String[]{args[i + 1]};
            }
        }

        return new String[0];
    }

    private void updateControllerConnectionState() {
        if (sessionViewModel != null) {
            sessionViewModel.setControllerConnected(this, InputDeviceUtils.hasPhysicalGamepadConnected());
        }
    }

    private void refreshUiState(boolean forceOverlayRebind) {
        if (isFinishing()) {
            return;
        }

        setWindowStyle(true);
        applyImmersiveMode();
        syncOverlayFromSession(forceOverlayRebind);
        ensureOverlayUiOrder();

        View decorView = getWindow().getDecorView();
        decorView.post(() -> {
            if (!isFinishing()) {
                applyImmersiveMode();
                ensureOverlayUiOrder();
            }
        });
    }

    private void syncOverlayFromSession() {
        syncOverlayFromSession(false);
    }

    private void syncOverlayFromSession(boolean forceOverlayRebind) {
        InputOverlay overlay = getmOverlay();
        if (sessionViewModel != null) {
            sessionViewModel.applyOverlayState(this);
        }
        if (nativeKeyboardRequested) {
            applyKeyboardOverlayState(true);
        }
        if (forceOverlayRebind && overlay != null) {
            overlay.rebindController();
        }
    }

    @Override
    public void onInputDeviceAdded(int deviceId) {
        updateControllerConnectionState();
    }

    @Override
    public void onInputDeviceRemoved(int deviceId) {
        updateControllerConnectionState();
    }

    @Override
    public void onInputDeviceChanged(int deviceId) {
        updateControllerConnectionState();
    }
}
