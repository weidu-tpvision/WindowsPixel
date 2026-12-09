package com.winpixel.app

import android.Manifest
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.IBinder
import androidx.core.content.ContextCompat
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File

enum class VmPhase {
    IDLE,
    UNPACKING,
    STARTING,
    RUNNING,
    STOPPING
}

data class VmServiceState(
    val phase: VmPhase = VmPhase.IDLE,
    val unpackPermille: Int = 0,
    val errorMsg: String? = null,
    val fsVersion: Int = 0
)

class VmForegroundService : Service() {

    private val serviceScope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private var vmJob: Job? = null
    private var stopJob: Job? = null
    private var stopRequested = false
    private var currentSoundEnabled = false

    override fun onCreate() {
        super.onCreate()
        activeInstance = this
        createNotificationChannel()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        when (intent?.action) {
            ACTION_START_VM -> handleStartVm(intent)
            ACTION_STOP_VM -> requestStop()
            else -> {
                if (!WinVmBridge.nativeIsRunning() && _state.value.phase == VmPhase.IDLE) {
                    stopSelf()
                }
            }
        }
        return START_NOT_STICKY
    }

    private fun handleStartVm(intent: Intent) {
        val codePath = intent.getStringExtra(EXTRA_CODE_PATH) ?: return
        val varsPath = intent.getStringExtra(EXTRA_VARS_PATH) ?: return
        val rawDiskPath = intent.getStringExtra(EXTRA_RAW_DISK_PATH) ?: return
        val sparseDiskPath = intent.getStringExtra(EXTRA_SPARSE_DISK_PATH)
        val deleteSparse = intent.getBooleanExtra(EXTRA_DELETE_SPARSE, false)
        val disk1Path = intent.getStringExtra(EXTRA_DISK1_PATH)
        val shareDir = intent.getStringExtra(EXTRA_SHARE_DIR)
        val shareSock = intent.getStringExtra(EXTRA_SHARE_SOCK)
        val cpus = intent.getIntExtra(EXTRA_CPUS, 4)
        val ramMb = intent.getIntExtra(EXTRA_RAM_MB, 4096)
        val soundEnabled = intent.getBooleanExtra(EXTRA_SOUND, true)
        val deferFlush = intent.getBooleanExtra(EXTRA_DEFER_FLUSH, false)

        // Immediately promote to foreground while the Activity is still visible,
        // before any unpacking or native boot work begins.
        currentSoundEnabled = soundEnabled
        promoteToForeground(soundEnabled, "Starting Windows 11 ARM64...")

        if (_state.value.phase != VmPhase.IDLE) {
            return
        }

        stopRequested = false
        vmJob = serviceScope.launch {
            val rawDiskFile = File(rawDiskPath)
            val hasRawDisk = rawDiskFile.exists() && rawDiskFile.length() >= (64L shl 20)
            if (!hasRawDisk && !sparseDiskPath.isNullOrEmpty() && File(sparseDiskPath).exists()) {
                _state.update {
                    it.copy(phase = VmPhase.UNPACKING, unpackPermille = 0, errorMsg = null)
                }
                updateNotification("Unpacking NVMe disk image...")
                val pollJob = launch {
                    while (true) {
                        val p = WinVmBridge.nativeUnpackProgress()
                        if (p >= 0) {
                            _state.update { it.copy(unpackPermille = p) }
                        }
                        delay(200)
                    }
                }
                val unpackErr = withContext(Dispatchers.IO) {
                    WinVmBridge.nativeUnpackSparse(sparseDiskPath, rawDiskPath, deleteSparse)
                }
                pollJob.cancel()
                _state.update { it.copy(fsVersion = it.fsVersion + 1) }
                if (unpackErr != null) {
                    _state.update { it.copy(phase = VmPhase.IDLE, errorMsg = unpackErr) }
                    stopForegroundAndSelf()
                    return@launch
                }
                if (stopRequested) {
                    return@launch
                }
            }

            _state.update { it.copy(phase = VmPhase.STARTING, errorMsg = null) }
            updateNotification("Booting Windows 11 ARM64...")

            val startErr = withContext(Dispatchers.IO) {
                WinVmBridge.nativeStartVm(
                    codePath,
                    varsPath,
                    rawDiskPath,
                    disk1Path,
                    shareDir,
                    shareSock,
                    cpus,
                    ramMb,
                    soundEnabled,
                    false,
                    deferFlush
                )
            }

            if (stopRequested) {
                return@launch
            }

            if (startErr != null) {
                _state.update { it.copy(phase = VmPhase.IDLE, errorMsg = startErr) }
                stopForegroundAndSelf()
                return@launch
            }

            _state.update { it.copy(phase = VmPhase.RUNNING, errorMsg = null) }
            updateNotification("Windows 11 ARM64 active (tap to return)")

            // Service owns guest-exit observation and teardown even when MainActivity is gone.
            while (!stopRequested && WinVmBridge.nativeIsRunning()) {
                delay(250)
            }

            if (!stopRequested) {
                _state.update { it.copy(phase = VmPhase.STOPPING) }
                updateNotification("Cleaning up Windows 11 ARM64...")
                withContext(Dispatchers.IO) {
                    WinVmBridge.nativeStopVm()
                }
                _state.update { it.copy(phase = VmPhase.IDLE) }
                stopForegroundAndSelf()
            }
        }
    }

    private fun requestStop() {
        val phase = _state.value.phase
        if (phase == VmPhase.STOPPING) return
        if (phase == VmPhase.IDLE && !WinVmBridge.nativeIsRunning()) {
            stopForegroundAndSelf()
            return
        }
        stopRequested = true
        _state.update { it.copy(phase = VmPhase.STOPPING) }
        updateNotification("Stopping Windows 11 ARM64...")
        stopJob = serviceScope.launch {
            withContext(Dispatchers.IO) {
                WinVmBridge.nativeStopVm()
            }
            vmJob?.join()
            _state.update { it.copy(phase = VmPhase.IDLE) }
            stopForegroundAndSelf()
        }
    }

    private fun buildNotification(contentText: String): Notification {
        val launchIntent = Intent(this, MainActivity::class.java).apply {
            this.flags = Intent.FLAG_ACTIVITY_SINGLE_TOP
        }
        val pi = PendingIntent.getActivity(
            this, 0, launchIntent,
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        return Notification.Builder(this, CHANNEL_ID)
            .setContentTitle("WindowsPixel VM")
            .setContentText(contentText)
            .setSmallIcon(android.R.drawable.ic_media_play)
            .setContentIntent(pi)
            .setOngoing(true)
            .build()
    }

    private fun promoteToForeground(soundEnabled: Boolean, contentText: String) {
        val notification = buildNotification(contentText)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            val hasMic = soundEnabled && ContextCompat.checkSelfPermission(
                this,
                Manifest.permission.RECORD_AUDIO
            ) == PackageManager.PERMISSION_GRANTED
            val fgType = if (hasMic) {
                ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE or ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE
            } else {
                ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE
            }
            startForeground(NOTIF_ID, notification, fgType)
        } else {
            startForeground(NOTIF_ID, notification)
        }
    }

    private fun updateNotification(contentText: String) {
        val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        nm.notify(NOTIF_ID, buildNotification(contentText))
    }

    private fun stopForegroundAndSelf() {
        stopForeground(STOP_FOREGROUND_REMOVE)
        stopSelf()
    }

    override fun onDestroy() {
        if (activeInstance === this) activeInstance = null
        serviceScope.cancel()
        if (WinVmBridge.nativeIsRunning() || _state.value.phase != VmPhase.IDLE) {
            Thread {
                WinVmBridge.nativeStopVm()
                _state.update { it.copy(phase = VmPhase.IDLE) }
            }.start()
        }
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    private fun createNotificationChannel() {
        val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        val ch = NotificationChannel(
            CHANNEL_ID,
            "WindowsPixel VM",
            NotificationManager.IMPORTANCE_LOW
        )
        nm.createNotificationChannel(ch)
    }

    companion object {
        private const val CHANNEL_ID = "winpixel_vm_channel"
        private const val NOTIF_ID = 1001

        private const val ACTION_START_VM = "com.winpixel.app.ACTION_START_VM"
        private const val ACTION_STOP_VM = "com.winpixel.app.ACTION_STOP_VM"

        private const val EXTRA_CODE_PATH = "code_path"
        private const val EXTRA_VARS_PATH = "vars_path"
        private const val EXTRA_RAW_DISK_PATH = "raw_disk_path"
        private const val EXTRA_SPARSE_DISK_PATH = "sparse_disk_path"
        private const val EXTRA_DELETE_SPARSE = "delete_sparse"
        private const val EXTRA_DISK1_PATH = "disk1_path"
        private const val EXTRA_SHARE_DIR = "share_dir"
        private const val EXTRA_SHARE_SOCK = "share_sock"
        private const val EXTRA_CPUS = "cpus"
        private const val EXTRA_RAM_MB = "ram_mb"
        private const val EXTRA_SOUND = "sound"
        private const val EXTRA_DEFER_FLUSH = "defer_flush"

        @Volatile
        private var activeInstance: VmForegroundService? = null

        private val _state = MutableStateFlow(
            VmServiceState(
                phase = if (WinVmBridge.nativeIsRunning()) VmPhase.RUNNING else VmPhase.IDLE
            )
        )
        val state: StateFlow<VmServiceState> = _state.asStateFlow()

        fun startVm(
            context: Context,
            codePath: String,
            varsPath: String,
            rawDiskPath: String,
            sparseDiskPath: String?,
            deleteSparseAfterUnpack: Boolean,
            disk1Path: String?,
            shareDir: String?,
            shareSock: String?,
            cpus: Int,
            ramMb: Int,
            soundEnabled: Boolean,
            deferFlush: Boolean
        ) {
            _state.update { it.copy(errorMsg = null) }
            val intent = Intent(context, VmForegroundService::class.java).apply {
                action = ACTION_START_VM
                putExtra(EXTRA_CODE_PATH, codePath)
                putExtra(EXTRA_VARS_PATH, varsPath)
                putExtra(EXTRA_RAW_DISK_PATH, rawDiskPath)
                putExtra(EXTRA_SPARSE_DISK_PATH, sparseDiskPath)
                putExtra(EXTRA_DELETE_SPARSE, deleteSparseAfterUnpack)
                putExtra(EXTRA_DISK1_PATH, disk1Path)
                putExtra(EXTRA_SHARE_DIR, shareDir)
                putExtra(EXTRA_SHARE_SOCK, shareSock)
                putExtra(EXTRA_CPUS, cpus)
                putExtra(EXTRA_RAM_MB, ramMb)
                putExtra(EXTRA_SOUND, soundEnabled)
                putExtra(EXTRA_DEFER_FLUSH, deferFlush)
            }
            ContextCompat.startForegroundService(context, intent)
        }

        fun stopVm(context: Context) {
            if (activeInstance != null) {
                val intent = Intent(context, VmForegroundService::class.java).apply {
                    action = ACTION_STOP_VM
                }
                context.startService(intent)
            } else if (WinVmBridge.nativeIsRunning()) {
                _state.update { it.copy(phase = VmPhase.STOPPING) }
                Thread {
                    WinVmBridge.nativeStopVm()
                    _state.update { it.copy(phase = VmPhase.IDLE) }
                }.start()
            }
        }
    }
}
