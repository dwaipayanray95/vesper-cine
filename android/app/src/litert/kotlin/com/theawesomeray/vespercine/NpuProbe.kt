package com.theawesomeray.vespercine

import android.content.Context
import android.os.Build
import android.util.Log
import com.google.ai.edge.litert.Accelerator
import com.google.ai.edge.litert.CompiledModel
import com.google.ai.edge.litert.Environment
import com.google.ai.edge.litert.LiteRtException
import java.io.File
import java.util.Locale
import kotlin.math.max
import kotlin.math.min

/**
 * LiteRT 2.3.0 Kotlin CompiledModel probe (runs on a dedicated background thread).
 *
 * Note: com.google.ai.edge.litert:litert:2.3.0 and litert-api:2.3.0 do NOT ship
 * Prefab packages or C/C++ headers in their Maven AARs (only classes.jar +
 * libLiteRt.so / liblitert_jni.so). This probe therefore uses the real Kotlin
 * CompiledModel API directly.
 */
object NpuProbe {
    private const val TAG = "Vesper_NPU"

    private fun percentile(sorted: List<Double>, p: Double): Double {
        if (sorted.isEmpty()) return 0.0
        val idx = (p.coerceIn(0.0, 1.0) * (sorted.size - 1)).toInt()
        return sorted[idx]
    }

    private fun runOneAccelerator(
        context: Context,
        assetPath: String?,
        filePath: String?,
        accel: Accelerator,
        runs: Int,
    ): Map<String, Any> {
        val label = accel.name
        val initT0 = System.nanoTime()
        var env: Environment? = null
        var model: CompiledModel? = null
        return try {
            env = Environment.create(context)
            val opts = CompiledModel.Options(accel)
            model = when {
                filePath != null -> CompiledModel.create(filePath, opts, env)
                assetPath != null -> CompiledModel.create(context.assets, assetPath, opts, env)
                else -> throw IllegalArgumentException("No model file or asset provided")
            }
            val initMs = (System.nanoTime() - initT0) / 1e6

            val inputs = model.createInputBuffers(0)
            val outputs = model.createOutputBuffers(0)
            val inType = try { model.getInputTensorType("args_0", "serving_default") } catch (_: Throwable) {
                try { model.getInputTensorType("0", "serving_default") } catch (_: Throwable) { null }
            }
            val outType = try { model.getOutputTensorType("output_0", "serving_default") } catch (_: Throwable) {
                try { model.getOutputTensorType("0", "serving_default") } catch (_: Throwable) { null }
            }

            // Warm-up run
            model.run(inputs, outputs, 0)

            val n = max(1, runs)
            val times = ArrayList<Double>(n)
            for (i in 0 until n) {
                val t0 = System.nanoTime()
                model.run(inputs, outputs, 0)
                times.add((System.nanoTime() - t0) / 1e6)
            }
            inputs.forEach { try { it.close() } catch (_: Throwable) {} }
            outputs.forEach { try { it.close() } catch (_: Throwable) {} }
            times.sort()
            val medianMs = percentile(times, 0.50)
            val p95Ms = percentile(times, 0.95)
            val ioDesc = "${inType?.toString() ?: "unknown"} -> ${outType?.toString() ?: "unknown"}"
            Log.i(
                TAG,
                String.format(
                    Locale.US,
                    "LiteRT probe [%s]: init=%.2f ms, median=%.2f ms, p95=%.2f ms, runs=%d, io=%s",
                    label, initMs, medianMs, p95Ms, n, ioDesc,
                ),
            )
            mapOf(
                "ok" to true,
                "accelerator" to label,
                "initMs" to initMs,
                "medianMs" to medianMs,
                "p95Ms" to p95Ms,
                "runs" to n,
                "io" to ioDesc,
                "error" to "",
            )
        } catch (e: LiteRtException) {
            Log.w(TAG, "LiteRT probe [$label] failed: ${e.message}")
            mapOf("ok" to false, "accelerator" to label, "error" to (e.message ?: "LiteRtException"))
        } catch (t: Throwable) {
            Log.w(TAG, "LiteRT probe [$label] error: ${t.message}")
            mapOf("ok" to false, "accelerator" to label, "error" to (t.message ?: t.javaClass.simpleName))
        } finally {
            try {
                model?.close()
            } catch (_: Throwable) {
            }
            try {
                env?.close()
            } catch (_: Throwable) {
            }
        }
    }

    fun runProbe(
        context: Context,
        modelPath: String,
        runs: Int,
        cropMode: Int,
        npuSdkEnabled: Boolean,
        callback: (Map<String, Any>) -> Unit,
    ) {
        Thread({
            val soc = if (Build.VERSION.SDK_INT >= 31) Build.SOC_MODEL else Build.HARDWARE
            val cropName = if (cropMode == 1) "4x3" else "16x9"
            val defaultName = "probe_$cropName.tflite"

            var filePath: String? = null
            var assetPath: String? = null
            var modelLabel = ""

            if (modelPath.isNotBlank() && File(modelPath).isFile) {
                filePath = modelPath
                modelLabel = modelPath
            } else {
                val appFile = File(File(context.filesDir, "npu"), defaultName)
                if (appFile.isFile) {
                    filePath = appFile.absolutePath
                    modelLabel = appFile.absolutePath
                } else {
                    val candidateAsset = "flutter_assets/assets/npu/$defaultName"
                    val altAsset = "npu/$defaultName"
                    assetPath = try {
                        context.assets.open(candidateAsset).use { candidateAsset }
                    } catch (_: Throwable) {
                        try {
                            context.assets.open(altAsset).use { altAsset }
                        } catch (_: Throwable) {
                            null
                        }
                    }
                    if (assetPath != null) modelLabel = assetPath
                }
            }

            if (filePath == null && assetPath == null) {
                val msg = "No probe model found ($defaultName). Generate it with tools/npu/make_probe_model.py and place it in assets/npu/ or filesDir/npu/."
                Log.w(TAG, msg)
                callback(
                    mapOf(
                        "ok" to false,
                        "litertEnabled" to true,
                        "chip" to soc,
                        "model" to "",
                        "results" to emptyList<Map<String, Any>>(),
                        "npuStatus" to if (npuSdkEnabled) "not run (missing model)" else "needs Tensor SDK access",
                        "error" to msg,
                    ),
                )
                return@Thread
            }

            val results = mutableListOf<Map<String, Any>>()
            results.add(runOneAccelerator(context, assetPath, filePath, Accelerator.CPU, min(runs, 100)))
            results.add(runOneAccelerator(context, assetPath, filePath, Accelerator.GPU, min(runs, 100)))
            val npuStatus = if (npuSdkEnabled) {
                val npuRes = runOneAccelerator(context, assetPath, filePath, Accelerator.NPU, min(runs, 100))
                results.add(npuRes)
                if (npuRes["ok"] == true) "ran" else "failed: ${npuRes["error"]}"
            } else {
                "needs Tensor SDK access"
            }

            callback(
                mapOf(
                    "ok" to results.any { it["ok"] == true },
                    "litertEnabled" to true,
                    "chip" to soc,
                    "model" to modelLabel,
                    "results" to results,
                    "npuStatus" to npuStatus,
                    "error" to "",
                ),
            )
        }, "VesperNpuProbe").start()
    }
}
