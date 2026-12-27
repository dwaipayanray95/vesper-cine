package com.theawesomeray.vespercine

import android.Manifest
import android.content.ContentResolver
import android.content.ContentUris
import android.content.ClipData
import android.content.ContentValues
import android.content.Intent
import android.content.pm.ActivityInfo
import android.content.pm.PackageManager
import android.hardware.display.DisplayManager
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.media.MediaCodecInfo.CodecProfileLevel
import android.net.Uri
import android.os.Build
import android.provider.MediaStore
import android.graphics.Color
import android.graphics.drawable.ColorDrawable
import android.os.Bundle
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import io.flutter.embedding.android.FlutterActivity
import io.flutter.embedding.android.RenderMode
import io.flutter.embedding.android.TransparencyMode
import io.flutter.embedding.engine.FlutterEngine
import io.flutter.plugin.common.MethodChannel
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

class MainActivity : FlutterActivity() {
    private val channelName = "com.theawesomeray.vespercine/native"

    // The viewfinder is a plain SurfaceView behind the (transparent) Flutter
    // UI: the GPU engine presents straight to the system compositor, so
    // preview frames never wait for a Flutter frame (that path showed up as
    // 85-100 ms gaps). Flutter reports where to put it (setViewfinderRect).
    private var vfView: SurfaceView? = null
    private var vfWanted = false // Dart created the viewfinder

    private val vfCallback = object : SurfaceHolder.Callback {
        override fun surfaceCreated(holder: SurfaceHolder) {
            if (vfWanted) nativeSetViewfinderSurface(holder.surface)
        }

        override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
            if (vfWanted) nativeSetViewfinderSurface(holder.surface)
        }

        override fun surfaceDestroyed(holder: SurfaceHolder) {
            nativeSetViewfinderSurface(null)
        }
    }

    // Flutter draws on its own surface above everything, transparently where
    // the viewfinder is; the window underneath is black.
    override fun getRenderMode(): RenderMode = RenderMode.surface
    override fun getTransparencyMode(): TransparencyMode = TransparencyMode.transparent

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.setBackgroundDrawable(ColorDrawable(Color.BLACK))
        // A camera never dims or locks while it's on screen (a lock mid-take or
        // mid-benchmark closes the camera). Only applies while the app is visible.
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        val view = SurfaceView(this)
        view.holder.addCallback(vfCallback)
        findViewById<ViewGroup>(android.R.id.content).addView(view, 0, FrameLayout.LayoutParams(1, 1))
        vfView = view
    }

    // Buffer size = the on-screen box in physical pixels once Flutter has
    // reported it (the GPU scales the frame with filtering). Letting the
    // compositor shrink a 1920x1080 buffer aliased fine noise into swirls.
    private var vfBoxW = 0
    private var vfBoxH = 0

    private fun attachViewfinder(width: Int, height: Int) {
        val holder = vfView?.holder ?: return
        vfWanted = true
        if (vfBoxW > 0 && vfBoxH > 0) holder.setFixedSize(vfBoxW, vfBoxH) else holder.setFixedSize(width, height)
        if (holder.surface?.isValid == true) nativeSetViewfinderSurface(holder.surface)
    }

    companion object {
        init {
            System.loadLibrary("vesper_engine")
        }
    }

    private external fun nativeSetViewfinderSurface(surface: Surface?): Int
    private external fun nativeSetDisplayRotation(degrees: Int)

    // The UI runs in both landscape orientations; the native pipeline needs to
    // know which one so the picture stays upright. A 180-degree flip between
    // the two landscapes is not a configuration change, so listen to the display.
    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayAdded(displayId: Int) {}
        override fun onDisplayRemoved(displayId: Int) {}
        override fun onDisplayChanged(displayId: Int) = reportRotation()
    }

    private fun reportRotation() {
        val degrees = when (display?.rotation) {
            Surface.ROTATION_270 -> 270
            else -> 90
        }
        nativeSetDisplayRotation(degrees)
    }

    override fun onResume() {
        super.onResume()
        (getSystemService(DISPLAY_SERVICE) as DisplayManager).registerDisplayListener(displayListener, null)
        reportRotation()
    }

    override fun onPause() {
        (getSystemService(DISPLAY_SERVICE) as DisplayManager).unregisterDisplayListener(displayListener)
        super.onPause()
    }

    // Camera/microphone permission is requested from Dart (requestPermissions)
    // and the camera is only opened after the user has answered; opening it
    // before the grant failed silently on first launch.
    private var permissionResult: MethodChannel.Result? = null

    private fun missingPermissions() = arrayOf(Manifest.permission.CAMERA, Manifest.permission.RECORD_AUDIO)
        .filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<out String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (requestCode != 1001) return
        val r = permissionResult ?: return
        permissionResult = null
        r.success(missingPermissions().isEmpty())
    }

    override fun configureFlutterEngine(flutterEngine: FlutterEngine) {
        super.configureFlutterEngine(flutterEngine)
        MethodChannel(flutterEngine.dartExecutor.binaryMessenger, channelName).setMethodCallHandler { call, result ->
            when (call.method) {
                "createTexture" -> {
                    attachViewfinder(call.argument<Int>("width") ?: 1920, call.argument<Int>("height") ?: 1080)
                    result.success(0)
                }
                "resizeTexture" -> {
                    attachViewfinder(call.argument<Int>("width") ?: 1920, call.argument<Int>("height") ?: 1080)
                    result.success(true)
                }
                "destroyTexture" -> {
                    releaseTexture()
                    result.success(true)
                }
                "setViewfinderRect" -> {
                    val w = call.argument<Int>("width") ?: 1
                    val h = call.argument<Int>("height") ?: 1
                    vfView?.layoutParams = FrameLayout.LayoutParams(maxOf(w, 1), maxOf(h, 1)).apply {
                        leftMargin = call.argument<Int>("left") ?: 0
                        topMargin = call.argument<Int>("top") ?: 0
                    }
                    if (w > 1 && h > 1 && (w != vfBoxW || h != vfBoxH)) {
                        vfBoxW = w
                        vfBoxH = h
                        if (vfWanted) vfView?.holder?.setFixedSize(w, h) // surfaceChanged re-attaches the engine
                    }
                    result.success(true)
                }
                "createRecordingFile" -> {
                    try {
                        result.success(createRecordingFile())
                    } catch (e: Exception) {
                        result.error("file", e.message, null)
                    }
                }
                "publishGyroflowFiles" -> {
                    // Copy on a background thread; the reply goes back on the main thread.
                    // The clip is already saved: a failure here only means no motion files.
                    val base = call.argument<String>("base") ?: ""
                    Thread {
                        try {
                            val dirs = publishGyroflowFiles(base)
                            runOnUiThread { result.success(dirs) }
                        } catch (e: Exception) {
                            runOnUiThread { result.error("file", e.message, null) }
                        }
                    }.start()
                }
                "recoverRecordings" -> {
                    try {
                        result.success(recoverPendingRecordings())
                    } catch (e: Exception) {
                        result.error("file", e.message, null)
                    }
                }
                "finalizeRecordingFile" -> {
                    val uri = Uri.parse(call.argument<String>("uri"))
                    val keep = call.argument<Boolean>("keep") ?: true
                    try {
                        if (keep) {
                            val values = ContentValues().apply { put(MediaStore.Video.Media.IS_PENDING, 0) }
                            contentResolver.update(uri, values, null, null)
                        } else {
                            contentResolver.delete(uri, null, null)
                        }
                        result.success(true)
                    } catch (e: Exception) {
                        result.error("file", e.message, null)
                    }
                }
                "requestPermissions" -> {
                    // Resolves true once camera AND microphone are granted (audio is part of every recording).
                    val missing = missingPermissions()
                    if (missing.isEmpty()) {
                        result.success(true)
                    } else if (permissionResult != null) {
                        result.error("busy", "permission request already in progress", null)
                    } else {
                        permissionResult = result
                        requestPermissions(missing.toTypedArray(), 1001)
                    }
                }
                "setScreenBrightness" -> {
                    // 0..1 for this window only (recording power saver); < 0 = back to the system setting.
                    val v = call.argument<Double>("value") ?: -1.0
                    window.attributes = window.attributes.apply {
                        screenBrightness = if (v < 0) WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE else v.toFloat()
                    }
                    result.success(true)
                }
                "lockRotation" -> {
                    // Freeze the current landscape while recording; free (both landscapes) otherwise.
                    requestedOrientation = if (call.argument<Boolean>("locked") == true)
                        ActivityInfo.SCREEN_ORIENTATION_LOCKED else ActivityInfo.SCREEN_ORIENTATION_SENSOR_LANDSCAPE
                    result.success(true)
                }
                "audioInputs" -> result.success(audioInputs())
                "routeAudioInput" -> result.success(routeAudioInput(call.argument<Int>("id") ?: 0))
                "npuProbe" -> {
                    val modelPath = call.argument<String>("modelPath") ?: ""
                    val runs = call.argument<Int>("runs") ?: 100
                    val cropMode = call.argument<Int>("cropMode") ?: 0
                    // NpuProbe itself checks for the Google Tensor runtime and the compiled model.
                    NpuProbe.runProbe(this, modelPath, runs, cropMode, true) { payload ->
                        runOnUiThread { result.success(payload) }
                    }
                }
                // AI noise reduction (0.34.0, developer beta): strength 0 = off.
                "aiNr" -> result.success(AiNr.set(this, (call.argument<Double>("strength") ?: 0.0).toFloat()))
                "aiNrStatus" -> result.success(AiNr.status())
                "encoderInfo" -> result.success(encoderInfo())
                "encoderCheck" -> result.success(encoderCheck(call.argument<List<Int>>("fps") ?: listOf(24, 30, 48, 60)))
                "deviceInfo" -> {
                    val dir = java.io.File(getExternalFilesDir(null), "calibration").apply { mkdirs() }
                    val pkg = packageManager.getPackageInfo(packageName, 0)
                    val socModel = if (Build.VERSION.SDK_INT >= 31) Build.SOC_MODEL else Build.HARDWARE
                    val socLower = "${socModel} ${Build.HARDWARE}".lowercase(Locale.US)
                    val npuAvailable = socLower.contains("tensor g5") || socLower.contains("tensor g6") ||
                        socLower.contains("laguna") || socLower.contains("malibu")
                    result.success(mapOf("model" to Build.MODEL, "device" to Build.DEVICE, "calibrationDir" to dir.absolutePath, "filesDir" to filesDir.absolutePath,
                        "version" to (pkg.versionName ?: ""), "build" to pkg.longVersionCode.toString(), "android" to Build.VERSION.RELEASE,
                        "sdk" to Build.VERSION.SDK_INT, "manufacturer" to Build.MANUFACTURER,
                        "socModel" to socModel, "hardware" to Build.HARDWARE, "npuAvailable" to npuAvailable))
                }
                "sendCalibration" -> {
                    result.success(
                        sendCalibration(
                            call.argument<String>("fileName") ?: "VesperCalibration.json",
                            call.argument<String>("json") ?: "",
                            call.argument<String>("to") ?: "",
                            call.argument<String>("subject") ?: "",
                            call.argument<String>("body") ?: "",
                        )
                    )
                }
                "publishCalibration" -> {
                    val base = call.argument<String>("base") ?: ""
                    try {
                        // Calibration frames: .raw10/.json/.dng; sensor sweeps: .json only.
                        for (ext in listOf(".raw10", ".json", ".dng")) {
                            val f = java.io.File(base + ext)
                            if (f.exists()) publishDownload(f)
                        }
                        result.success(true)
                    } catch (e: Exception) {
                        result.error("file", e.message, null)
                    }
                }
                else -> result.notImplemented()
            }
        }
    }

    // Calibration report (0.29.0): writes the JSON to cache/calibration and hands it to the
    // user's mail app (chooser limited to email apps through a mailto: selector); without an
    // email app the plain share sheet opens. Returns "email", "share" or "failed"; never throws.
    // Nothing is sent by the app itself: the user presses send in their own mail app.
    private fun sendCalibration(fileName: String, json: String, to: String, subject: String, body: String): String {
        try {
            val dir = File(cacheDir, "calibration").apply { mkdirs() }
            dir.listFiles()?.forEach { if (it.name.endsWith(".json")) it.delete() }
            val safe = fileName.replace(Regex("[^A-Za-z0-9._-]"), "_")
            val file = File(dir, safe)
            file.writeText(json)
            val uri = androidx.core.content.FileProvider.getUriForFile(this, "$packageName.fileprovider", file)
            val mailto = Intent(Intent.ACTION_SENDTO, Uri.parse("mailto:"))
            val hasMail = packageManager.queryIntentActivities(mailto, 0).isNotEmpty()
            fun sendIntent() = Intent(Intent.ACTION_SEND).apply {
                type = "application/json"
                putExtra(Intent.EXTRA_EMAIL, arrayOf(to))
                putExtra(Intent.EXTRA_SUBJECT, subject)
                putExtra(Intent.EXTRA_TEXT, body)
                putExtra(Intent.EXTRA_STREAM, uri)
                clipData = ClipData.newRawUri(safe, uri)
                addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
            }
            if (hasMail) {
                try {
                    val email = sendIntent().apply { selector = Intent(Intent.ACTION_SENDTO, Uri.parse("mailto:")) }
                    startActivity(email)
                    return "email"
                } catch (e: Exception) {
                    android.util.Log.w("Vesper_Calibration", "email intent failed, using share sheet", e)
                }
            }
            startActivity(Intent.createChooser(sendIntent(), "Send calibration").addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION))
            return "share"
        } catch (e: Throwable) {
            android.util.Log.w("Vesper_Calibration", "sendCalibration failed", e)
            return "failed"
        }
    }

    // Creates Movies/Vesper Cine/VESPER_<timestamp>.mp4 through MediaStore
    // (no storage permission needed) and hands the native recorder a raw fd.
    private fun createRecordingFile(): Map<String, Any> {
        val name = "VESPER_" + SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US).format(Date()) + ".mp4"
        val values = ContentValues().apply {
            put(MediaStore.Video.Media.DISPLAY_NAME, name)
            put(MediaStore.Video.Media.MIME_TYPE, "video/mp4")
            put(MediaStore.Video.Media.RELATIVE_PATH, "Movies/Vesper Cine")
            put(MediaStore.Video.Media.IS_PENDING, 1)
        }
        val collection = MediaStore.Video.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY)
        val uri = contentResolver.insert(collection, values) ?: throw IllegalStateException("MediaStore insert failed")
        val pfd = contentResolver.openFileDescriptor(uri, "rw") ?: throw IllegalStateException("open failed")
        return mapOf("fd" to pfd.detachFd(), "uri" to uri.toString(), "name" to name, "gyroBase" to gyroBaseFor(name))
    }

    // Gyroflow motion files (0.28.0) are written by the native IMU thread into
    // app storage (filesDir/gyroflow/<clip name>.gcsv and _lens.json) and copied
    // next to the clip when the take has finished. Returns the base path for
    // the clip; leftovers of killed takes (also ".part" files) older than 3 days are deleted.
    private fun gyroBaseFor(clipName: String): String {
        val dir = File(filesDir, "gyroflow")
        dir.mkdirs()
        val now = System.currentTimeMillis()
        dir.listFiles()?.forEach { if (now - it.lastModified() > 3L * 24 * 3600 * 1000) it.delete() }
        return File(dir, clipName.removeSuffix(".mp4")).path
    }

    // Copies <base>.gcsv and <base>_lens.json (final names only: the native logger
    // writes ".part" files and renames them when complete) to Download/Vesper Cine.
    // Android 11+ refuses non-media types under Movies/, so they can't sit next to
    // the mp4. Returns the folders used (empty: nothing to publish).
    private fun publishGyroflowFiles(base: String): List<String> {
        val used = mutableListOf<String>()
        val downloads = MediaStore.Downloads.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY)
        for ((suffix, mime) in listOf(".gcsv" to "text/plain", "_lens.json" to "application/json")) {
            val src = File(base + suffix)
            if (!src.exists()) continue
            if (src.length() == 0L) { src.delete(); continue }
            var uri: Uri? = null
            try {
                val values = ContentValues().apply {
                    put(MediaStore.MediaColumns.DISPLAY_NAME, File(base).name + suffix)
                    put(MediaStore.MediaColumns.MIME_TYPE, mime)
                    put(MediaStore.MediaColumns.RELATIVE_PATH, "Download/Vesper Cine")
                    put(MediaStore.MediaColumns.IS_PENDING, 1)
                }
                uri = contentResolver.insert(downloads, values) ?: continue
                contentResolver.openOutputStream(uri, "w")!!.use { out -> src.inputStream().use { it.copyTo(out) } }
                contentResolver.update(uri, ContentValues().apply { put(MediaStore.MediaColumns.IS_PENDING, 0) }, null, null)
                used.add("Download/Vesper Cine")
                src.delete()
            } catch (e: Exception) {
                try { if (uri != null) contentResolver.delete(uri, null, null) } catch (ignored: Exception) {}
            }
        }
        return used
    }

    // A take whose app was killed or crashed mid-recording stays a hidden
    // "pending" MediaStore entry (Android deletes those after about a week).
    // Called at launch, before any recording: finished files (MP4 index
    // present) are published as they are; cut-off ones as …_INCOMPLETE.mp4,
    // so they can be repaired (e.g. with untrunc) or deleted; empty ones go.
    private fun recoverPendingRecordings(): List<Map<String, Any>> {
        val collection = MediaStore.Video.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY)
        val args = Bundle().apply {
            putString(
                ContentResolver.QUERY_ARG_SQL_SELECTION,
                "${MediaStore.Video.Media.IS_PENDING} = 1 AND ${MediaStore.Video.Media.RELATIVE_PATH} LIKE ? " +
                    "AND ${MediaStore.Video.Media.DISPLAY_NAME} LIKE ?"
            )
            putStringArray(ContentResolver.QUERY_ARG_SQL_SELECTION_ARGS, arrayOf("Movies/Vesper Cine%", "VESPER_%"))
            putInt(MediaStore.QUERY_ARG_MATCH_PENDING, MediaStore.MATCH_INCLUDE)
        }
        val projection = arrayOf(MediaStore.Video.Media._ID, MediaStore.Video.Media.DISPLAY_NAME)
        val found = mutableListOf<Map<String, Any>>()
        contentResolver.query(collection, projection, args, null)?.use { c ->
            while (c.moveToNext()) {
                val uri = ContentUris.withAppendedId(collection, c.getLong(0))
                val name = c.getString(1)
                val size = contentResolver.openFileDescriptor(uri, "r")?.use { it.statSize } ?: 0L
                if (size <= 0L) {
                    contentResolver.delete(uri, null, null)
                    continue
                }
                val complete = hasMp4Index(uri)
                val newName = if (complete) name else name.removeSuffix(".mp4") + "_INCOMPLETE.mp4"
                val values = ContentValues().apply {
                    put(MediaStore.Video.Media.IS_PENDING, 0)
                    put(MediaStore.Video.Media.DISPLAY_NAME, newName)
                }
                contentResolver.update(uri, values, null, null)
                found.add(mapOf("name" to newName, "complete" to complete))
            }
        }
        return found
    }

    // True if the MP4 has its index ("moov" box): walks the top-level boxes.
    private fun hasMp4Index(uri: Uri): Boolean {
        val pfd = contentResolver.openFileDescriptor(uri, "r") ?: return false
        try {
            java.io.FileInputStream(pfd.fileDescriptor).channel.use { ch ->
                val size = ch.size()
                val hdr = java.nio.ByteBuffer.allocate(16)
                var pos = 0L
                while (pos + 8 <= size) {
                    hdr.clear()
                    if (ch.read(hdr, pos) < 8) return false
                    var boxSize = hdr.getInt(0).toLong() and 0xffffffffL
                    val type = String(ByteArray(4) { hdr.get(4 + it) }, Charsets.US_ASCII)
                    if (type == "moov") return true
                    if (boxSize == 1L) {
                        if (hdr.position() < 16) return false
                        boxSize = hdr.getLong(8)
                    }
                    if (boxSize < 8) return false // 0 = "to the end" (an unfinished mdat)
                    pos += boxSize
                }
            }
        } catch (e: Exception) {
            return false
        } finally {
            pfd.close()
        }
        return false
    }

    // What the hardware video encoders can do (logged once at start, for tuning
    // Recording Quality): bitrate modes, bitrate / quality ranges, 10-bit
    // profiles and optional features. The NDK has no capability queries.
    private fun encoderInfo(): List<String> {
        val out = mutableListOf<String>()
        val list = android.media.MediaCodecList(android.media.MediaCodecList.REGULAR_CODECS)
        for (info in list.codecInfos) {
            if (!info.isEncoder) continue
            for (type in info.supportedTypes) {
                // APV (Android 16 pro intra codec) is logged to see whether this phone has an encoder for it.
                if (type != "video/hevc" && type != "video/av01" && type != "video/apv") continue
                try {
                    val caps = info.getCapabilitiesForType(type)
                    val enc = caps.encoderCapabilities
                    val video = caps.videoCapabilities
                    val modes = listOf(0 to "CQ", 1 to "VBR", 2 to "CBR", 3 to "CBR_FD")
                        .filter { enc.isBitrateModeSupported(it.first) }.joinToString("/") { it.second }
                    val hw = if (Build.VERSION.SDK_INT >= 29) (if (info.isHardwareAccelerated) "hw" else "sw") else "?"
                    val features = mutableListOf<String>()
                    if (Build.VERSION.SDK_INT >= 31 && caps.isFeatureSupported("qp-bounds")) features.add("qp-bounds")
                    if (caps.isFeatureSupported("intra-refresh")) features.add("intra-refresh")
                    if (Build.VERSION.SDK_INT >= 33 && caps.isFeatureSupported("hdr-editing")) features.add("hdr-editing")
                    val profiles = caps.profileLevels.joinToString(",") { "${it.profile}:${it.level}" }
                    val fps1080 = try { video.getSupportedFrameRatesFor(1920, 1080).upper.toInt() } catch (e: Exception) { -1 }
                    val fps2160 = try { video.getSupportedFrameRatesFor(3840, 2160).upper.toInt() } catch (e: Exception) { -1 }
                    out.add("${info.name} [$type, $hw] modes $modes, bitrate ${video.bitrateRange.lower / 1000}..${video.bitrateRange.upper / 1000000} Mb/s, " +
                        "quality ${enc.qualityRange.lower}..${enc.qualityRange.upper}, complexity ${enc.complexityRange.lower}..${enc.complexityRange.upper}, " +
                        "1080p up to $fps1080 fps, 2160p up to $fps2160 fps, features [${features.joinToString(",")}], profile:level $profiles")
                } catch (e: Exception) {
                    out.add("${info.name} [$type]: ${e.message}")
                }
            }
        }
        return out
    }

    // Device check (0.27.0): one entry per HEVC / AV1 encoder with what the app needs from it:
    // hardware or software, a 10-bit (Main10) profile, and which of the given frame rates it
    // reports for 1920x1080. Android has no capability query in the NDK, so this is Kotlin.
    private fun encoderCheck(fpsList: List<Int>): List<Map<String, Any>> {
        val out = mutableListOf<Map<String, Any>>()
        val list = android.media.MediaCodecList(android.media.MediaCodecList.REGULAR_CODECS)
        for (info in list.codecInfos) {
            if (!info.isEncoder) continue
            for (type in info.supportedTypes) {
                if (type != "video/hevc" && type != "video/av01") continue
                try {
                    val caps = info.getCapabilitiesForType(type)
                    val tenBit = caps.profileLevels.any {
                        if (type == "video/hevc")
                            it.profile == CodecProfileLevel.HEVCProfileMain10 || it.profile == CodecProfileLevel.HEVCProfileMain10HDR10 || it.profile == CodecProfileLevel.HEVCProfileMain10HDR10Plus
                        else
                            it.profile == CodecProfileLevel.AV1ProfileMain10 || it.profile == CodecProfileLevel.AV1ProfileMain10HDR10 || it.profile == CodecProfileLevel.AV1ProfileMain10HDR10Plus
                    }
                    val video = caps.videoCapabilities
                    val fpsOk = fpsList.filter {
                        try { video.areSizeAndRateSupported(1920, 1080, it.toDouble()) } catch (e: Exception) { false }
                    }
                    out.add(mapOf("name" to info.name, "mime" to type, "hardware" to info.isHardwareAccelerated,
                        "main10" to tenBit, "fpsOk" to fpsOk))
                } catch (e: Exception) {
                    // A codec that cannot even describe itself is of no use to the app.
                }
            }
        }
        return out
    }

    // Copies an app-private calibration file to Downloads/Vesper Calibration so it
    // can be pulled off the phone without adb.
    private fun publishDownload(src: java.io.File) {
        val values = ContentValues().apply {
            put(MediaStore.Downloads.DISPLAY_NAME, src.name)
            put(MediaStore.Downloads.MIME_TYPE, when {
                src.name.endsWith(".json") -> "application/json"
                src.name.endsWith(".dng") -> "image/x-adobe-dng"
                else -> "application/octet-stream"
            })
            put(MediaStore.Downloads.RELATIVE_PATH, "Download/Vesper Calibration")
        }
        val uri = contentResolver.insert(MediaStore.Downloads.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY), values)
            ?: throw IllegalStateException("MediaStore insert failed")
        contentResolver.openOutputStream(uri)!!.use { out -> src.inputStream().use { it.copyTo(out) } }
    }

    private fun releaseTexture() {
        vfWanted = false
        nativeSetViewfinderSurface(null)
    }

    // --- Microphones (0.30.0) -------------------------------------------------
    // The recorder (AAudio) opens the chosen device by its id. Bluetooth mics only
    // deliver audio once they are the "communication device" (phone-call route,
    // 16 kHz mono on most headsets), so that route is set while one is chosen.
    private var btRouted = false

    private fun audioKind(t: Int): String? = when (t) {
        AudioDeviceInfo.TYPE_BUILTIN_MIC -> "builtin"
        AudioDeviceInfo.TYPE_WIRED_HEADSET, AudioDeviceInfo.TYPE_LINE_ANALOG, AudioDeviceInfo.TYPE_LINE_DIGITAL -> "wired"
        AudioDeviceInfo.TYPE_USB_DEVICE, AudioDeviceInfo.TYPE_USB_HEADSET, AudioDeviceInfo.TYPE_USB_ACCESSORY -> "usb"
        AudioDeviceInfo.TYPE_BLUETOOTH_SCO -> "bluetooth"
        else -> if (Build.VERSION.SDK_INT >= 31 && t == AudioDeviceInfo.TYPE_BLE_HEADSET) "bluetooth" else null
    }

    private fun audioInputs(): List<Map<String, Any>> {
        val am = getSystemService(AUDIO_SERVICE) as AudioManager
        val out = mutableListOf<Map<String, Any>>()
        for (d in am.getDevices(AudioManager.GET_DEVICES_INPUTS)) {
            val kind = audioKind(d.type) ?: continue
            if (kind == "bluetooth" && Build.VERSION.SDK_INT < 31) continue // no communication-device API
            val channels = d.channelCounts.maxOrNull() ?: 0
            out.add(mapOf("id" to d.id, "kind" to kind, "name" to (d.productName?.toString() ?: ""),
                "address" to (d.address ?: ""), "channels" to channels))
        }
        return out
    }

    // Returns true when the device is ready to be recorded from.
    private fun routeAudioInput(id: Int): Boolean {
        if (Build.VERSION.SDK_INT < 31) return true
        val am = getSystemService(AUDIO_SERVICE) as AudioManager
        val dev = am.getDevices(AudioManager.GET_DEVICES_INPUTS).firstOrNull { it.id == id }
        val bt = dev != null && audioKind(dev.type) == "bluetooth"
        if (!bt) {
            if (btRouted) { am.clearCommunicationDevice(); btRouted = false }
            return true
        }
        // The communication device is an OUTPUT; find the headset's output side by address.
        val target = am.availableCommunicationDevices.firstOrNull { it.address == dev!!.address }
            ?: am.availableCommunicationDevices.firstOrNull { audioKind(it.type) == "bluetooth" }
        btRouted = target != null && am.setCommunicationDevice(target)
        return btRouted
    }

    override fun onDestroy() {
        if (btRouted && Build.VERSION.SDK_INT >= 31) {
            (getSystemService(AUDIO_SERVICE) as AudioManager).clearCommunicationDevice()
            btRouted = false
        }
        releaseTexture()
        AiNr.stop()
        super.onDestroy()
    }
}
