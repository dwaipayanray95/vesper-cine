package com.theawesomeray.vespercine

import android.content.Context
import android.os.Build

/**
 * Stub used when LiteRT is disabled (e.g. default release builds, to avoid
 * adding APK size and R8 risk until the Tensor SDK model ships).
 */
object NpuProbe {
    fun runProbe(
        context: Context,
        modelPath: String,
        runs: Int,
        cropMode: Int,
        npuSdkEnabled: Boolean,
        callback: (Map<String, Any>) -> Unit,
    ) {
        val soc = if (Build.VERSION.SDK_INT >= 31) Build.SOC_MODEL else Build.HARDWARE
        callback(
            mapOf(
                "ok" to false,
                "litertEnabled" to false,
                "chip" to soc,
                "model" to "",
                "results" to emptyList<Map<String, Any>>(),
                "npuStatus" to "needs Tensor SDK access",
                "error" to "LiteRT is not enabled in this build (default on for profile builds; pass -PenableLiteRt=true).",
            ),
        )
    }
}
