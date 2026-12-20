package com.theawesomeray.vespercine

import android.content.Context
import android.os.Build
import android.util.Log
import com.google.ai.edge.litert.Accelerator
import com.google.ai.edge.litert.BuiltinNpuAcceleratorProvider
import com.google.ai.edge.litert.CompiledModel
import com.google.ai.edge.litert.Environment
import com.google.ai.edge.litert.TensorBuffer
import java.io.File
import java.util.Locale
import kotlin.math.max
import kotlin.math.min
import kotlin.random.Random

/**
 * NPU Probe (developer tool): times the tiny probe model on CPU, GPU and the
 * NPU with the LiteRT Kotlin CompiledModel API, on its own thread.
 *
 * - CPU / GPU run the plain model `assets/npu/probe_<crop>.tflite`.
 * - The NPU runs `assets/npu/probe_<crop>_tensor_g5.tflite`, compiled ahead of
 *   time for the Pixel 10's Tensor G5 (tools/npu/compile_tensor.py; Tensor
 *   chips cannot compile on the phone). The Google Tensor dispatch library
 *   (Maven litert-npu-runtime-google-tensor) is packed into the APK and found
 *   in nativeLibraryDir by BuiltinNpuAcceleratorProvider, so a sideloaded APK
 *   can use the NPU: no Play AI Pack needed for this test.
 * - GPU and NPU run with auto CPU fallback disabled, and every line reports
 *   whether LiteRT says the whole model is accelerated, so a silent CPU
 *   fallback (LiteRT issue #11251) cannot pass as an NPU number.
 */
object NpuProbe {
    private const val TAG = "Vesper_NPU"
    private const val DISPATCH_LIB = "libLiteRtDispatch_GoogleTensor.so"

    /** Second NPU test (tools/npu/make_probe_variants.py): base / shrink-first (s2d) / small U-Net, float32 and 8-bit. */
    private val VARIANTS = listOf("base_f32", "base_i8", "s2d_f32", "s2d_i8", "unet_f32", "unet_i8")

    private fun percentile(sorted: List<Double>, p: Double): Double {
        if (sorted.isEmpty()) return 0.0
        val idx = (p.coerceIn(0.0, 1.0) * (sorted.size - 1)).toInt()
        return sorted[idx]
    }

    /** Copies a Flutter asset to app storage once (LiteRT maps model files; APK assets may be compressed). */
    private fun assetToFile(context: Context, name: String): File? {
        val dir = File(context.filesDir, "npu").apply { mkdirs() }
        val out = File(dir, name)
        for (path in listOf("flutter_assets/assets/npu/$name", "npu/$name")) {
            try {
                context.assets.open(path).use { input ->
                    val tmp = File(dir, "$name.part")
                    tmp.outputStream().use { input.copyTo(it) }
                    if (!tmp.renameTo(out)) { out.delete(); tmp.renameTo(out) }
                }
                return out
            } catch (_: Throwable) {
            }
        }
        return if (out.isFile) out else null
    }

    /** Lines for the in-app log (Settings › Developer › App log): Android's Log.i only reaches logcat. */
    private val appLog = java.util.Collections.synchronizedList(mutableListOf<String>())

    private fun log(msg: String, warn: Boolean = false) {
        if (warn) Log.w(TAG, msg) else Log.i(TAG, msg)
        appLog.add(msg)
    }

    /**
     * Two direct buffers shared by every run (input and output; the largest model needs 1504x2000x4
     * float32 = 48 MB). The probe used to make 4-5 fresh 36 MB copies per model, and the camera keeps
     * running meanwhile: Android killed the app for memory during the second test (0.33.1).
     */
    private var inBuf: java.nio.ByteBuffer? = null
    private var crashed: Set<String> = emptySet()
    private var outBuf: java.nio.ByteBuffer? = null

    private fun shared(old: java.nio.ByteBuffer?, bytes: Int): java.nio.ByteBuffer {
        val b = if (old != null && old.capacity() >= bytes) old
        else java.nio.ByteBuffer.allocateDirect(bytes).order(java.nio.ByteOrder.nativeOrder())
        b.clear()
        b.limit(bytes)
        return b
    }

    /** Bytes of one probe tensor: [1, H, 2000, 4], H from the model name, int8 if the name says so. */
    private fun tensorBytes(modelName: String): Int {
        val h = if (modelName.contains("4x3")) 1504 else 1128
        return h * 2000 * 4 * (if (modelName.contains("_i8")) 1 else 4)
    }

    /** Crash breadcrumb: written before each model, deleted when the probe ends. Survives the app being killed. */
    private fun stepFile(context: Context) = File(File(context.filesDir, "npu").apply { mkdirs() }, "probe_step.txt")
    private fun crashedFile(context: Context): File {
        val code = try { context.packageManager.getPackageInfo(context.packageName, 0).longVersionCode } catch (_: Throwable) { 0L }
        return File(File(context.filesDir, "npu"), "probe_crashed_$code.txt") // a new app version tries again
    }

    private fun runOne(context: Context, modelFile: File, accel: Accelerator, runs: Int): MutableMap<String, Any> {
        val label = accel.name
        val step = "$label ${modelFile.name}"
        if (crashed.contains(step)) {
            log("NPU Probe [$label] ${modelFile.name}: skipped, it closed the app last time", warn = true)
            return mutableMapOf("ok" to false, "accelerator" to label, "model" to modelFile.name,
                "error" to "skipped: this model closed the app last time")
        }
        try { stepFile(context).writeText(step) } catch (_: Throwable) {}
        val t0 = System.nanoTime()
        var env: Environment? = null
        var model: CompiledModel? = null
        return try {
            env = if (accel == Accelerator.NPU) {
                Environment.create(context, BuiltinNpuAcceleratorProvider(context))
            } else {
                Environment.create(context)
            }
            val opts = CompiledModel.Options(accel)
            if (accel != Accelerator.CPU) opts.disableAutoFallbackToCpu()
            model = CompiledModel.create(modelFile.absolutePath, opts, env)
            val initMs = (System.nanoTime() - t0) / 1e6
            val fully = try { model.isFullyAccelerated() } catch (_: Throwable) { null }
            val nonCpu = try { model.isNonCpuFullyAccelerated() } catch (_: Throwable) { null }

            val inputs = model.createInputBuffers()
            val outputs = model.createOutputBuffers()
            val bytes = tensorBytes(modelFile.name)
            val inType = listOf("input", "args_0").firstNotNullOfOrNull { name ->
                try { model.getInputTensorType(name, "serving_default").toString() } catch (_: Throwable) { null }
            } ?: "?"
            // Realistic, non-zero input (a camera frame is never all zeros).
            val rng = Random(7)
            val input = shared(inBuf, bytes).also { inBuf = it }
            if (modelFile.name.contains("_i8")) {
                while (input.hasRemaining()) input.put((rng.nextInt(200) - 100).toByte())
            } else {
                while (input.remaining() >= 4) input.putFloat(rng.nextFloat())
            }
            input.flip()
            inputs[0].write(input)
            model.run(inputs, outputs) // warm-up
            // GPU (and possibly NPU) runs return before the work is done: reading the output waits for it.
            // So each timed run includes reading the output into a reused buffer; that read alone is timed
            // separately (readMs) so the compute time can be told apart from the copy.
            val output = shared(outBuf, bytes).also { outBuf = it }
            fun syncRead() { output.clear(); output.limit(bytes); outputs[0].read(output) }
            syncRead()
            // At most `runs` runs or ~4 s per accelerator (the CPU needs ~0.5 s per run of this model), at least 3.
            val n = max(1, runs)
            val wall = ArrayList<Double>(n)
            val native = ArrayList<Double>(n)
            val budgetEnd = System.nanoTime() + 4_000_000_000L
            for (i in 0 until n) {
                if (i >= 3 && System.nanoTime() > budgetEnd) break
                val s = System.nanoTime()
                model.run(inputs, outputs)
                syncRead()
                wall.add((System.nanoTime() - s) / 1e6)
                val nat = try { model.lastNativeInferenceDurationNanoseconds } catch (_: Throwable) { 0L }
                if (nat > 0) native.add(nat / 1e6)
            }
            val readTimes = (0 until 3).map { val r = System.nanoTime(); syncRead(); (System.nanoTime() - r) / 1e6 }.sorted()
            val readMs = readTimes[1]
            // One end-to-end frame: write input, run, read output (what a frame costs without zero-copy).
            val e2eStart = System.nanoTime()
            input.rewind()
            inputs[0].write(input)
            model.run(inputs, outputs)
            syncRead()
            val e2eMs = (System.nanoTime() - e2eStart) / 1e6
            inputs.forEach { try { it.close() } catch (_: Throwable) {} }
            outputs.forEach { try { it.close() } catch (_: Throwable) {} }
            wall.sort()
            native.sort()
            val res = mutableMapOf<String, Any>(
                "ok" to true,
                "accelerator" to label,
                "initMs" to initMs,
                "medianMs" to percentile(wall, 0.5),
                "p95Ms" to percentile(wall, 0.95),
                "nativeMedianMs" to percentile(native, 0.5),
                "e2eMs" to e2eMs,
                "readMs" to readMs,
                "runs" to wall.size,
                "io" to inType,
                "fullyAccelerated" to (fully?.toString() ?: "?"),
                "nonCpuFullyAccelerated" to (nonCpu?.toString() ?: "?"),
                "model" to modelFile.name,
                "error" to "",
            )
            log(String.format(Locale.US,
                "NPU Probe [%s] %s: init %.1f ms, median %.2f ms (incl. output read %.2f ms), p95 %.2f ms, native %.2f ms, with copies %.2f ms, fully accelerated %s, non-CPU %s, io %s",
                label, modelFile.name, initMs, res["medianMs"], readMs, res["p95Ms"], res["nativeMedianMs"], e2eMs,
                res["fullyAccelerated"], res["nonCpuFullyAccelerated"], inType))
            res
        } catch (t: Throwable) {
            log("NPU Probe [$label] ${modelFile.name} failed: ${t.javaClass.simpleName}: ${t.message}", warn = true)
            mutableMapOf("ok" to false, "accelerator" to label, "model" to modelFile.name,
                "error" to "${t.javaClass.simpleName}: ${t.message ?: ""}".trim())
        } finally {
            try { model?.close() } catch (_: Throwable) {}
            try { env?.close() } catch (_: Throwable) {}
            try { stepFile(context).delete() } catch (_: Throwable) {} // this step finished (or failed cleanly)
        }
    }

    fun runProbe(
        context: Context,
        modelPath: String,
        runs: Int,
        cropMode: Int,
        @Suppress("UNUSED_PARAMETER") npuSdkEnabled: Boolean,
        callback: (Map<String, Any>) -> Unit,
    ) {
        Thread({
          appLog.clear()
          try {
            val sf = stepFile(context)
            if (sf.isFile) {
                val step = sf.readText().trim()
                log("NPU Probe: the app closed last time while running $step; that model is skipped from now on", warn = true)
                try { crashedFile(context).appendText(step + "\n") } catch (_: Throwable) {}
                sf.delete()
            }
            crashed = try { crashedFile(context).readLines().map { it.trim() }.filter { it.isNotEmpty() }.toSet() } catch (_: Throwable) { emptySet() }
            val soc = if (Build.VERSION.SDK_INT >= 31) Build.SOC_MODEL else Build.HARDWARE
            val crop = if (cropMode == 1) "4x3" else "16x9"
            val n = min(max(runs, 1), 100)
            val results = mutableListOf<Map<String, Any>>()

            val plain = if (modelPath.isNotBlank() && File(modelPath).isFile) File(modelPath)
            else assetToFile(context, "probe_$crop.tflite")
            if (plain == null) {
                callback(mapOf("ok" to false, "litertEnabled" to true, "chip" to soc, "model" to "",
                    "results" to results, "npuStatus" to "not run (no probe model in this build)",
                    "error" to "No probe model found (assets/npu/probe_$crop.tflite).", "log" to appLog.toList()))
                return@Thread
            }
            val cpu = runOne(context, plain, Accelerator.CPU, n)
            results.add(cpu)
            results.add(runOne(context, plain, Accelerator.GPU, n))

            val dispatchPresent = File(context.applicationInfo.nativeLibraryDir, DISPATCH_LIB).isFile
            val supported = try { BuiltinNpuAcceleratorProvider(context).isDeviceSupported() } catch (_: Throwable) { false }
            val npuModel = assetToFile(context, "probe_${crop}_tensor_g5.tflite")
            val npuStatus = when {
                !dispatchPresent -> "not in this build (Google Tensor runtime missing from the APK)"
                !supported -> "this phone's chip is not supported by the Google Tensor runtime ($soc)"
                npuModel == null -> "no Tensor G5 compiled probe model in this build (tools/npu/compile_tensor.py)"
                else -> {
                    val npu = runOne(context, npuModel, Accelerator.NPU, n)
                    val cpuMed = (cpu["medianMs"] as? Double) ?: 0.0
                    val npuMed = (npu["medianMs"] as? Double) ?: 0.0
                    // A "NPU" time close to the CPU time, or LiteRT saying parts run on the CPU, means it did not really use the NPU.
                    val nearCpu = npu["ok"] == true && cpuMed > 0 && npuMed > 0.7 * cpuMed
                    val partlyCpu = npu["nonCpuFullyAccelerated"] == "false"
                    npu["probablyCpu"] = nearCpu || partlyCpu
                    results.add(npu)
                    // Second test: the same work in other model shapes (16:9 only), each timed on the NPU.
                    for (v in VARIANTS) {
                        val f = assetToFile(context, "probe_16x9_${v}_tensor_g5.tflite") ?: continue
                        val r = runOne(context, f, Accelerator.NPU, n)
                        r["accelerator"] = "NPU $v"
                        r["probablyCpu"] = r["nonCpuFullyAccelerated"] == "false"
                        results.add(r)
                    }
                    if (npu["ok"] != true) "failed: ${npu["error"]}"
                    else if (nearCpu || partlyCpu) "ran, but PROBABLY ON THE CPU (${if (partlyCpu) "LiteRT: not fully on the NPU" else "time close to the CPU"})"
                    else "ran on the NPU"
                }
            }
            try { stepFile(context).delete() } catch (_: Throwable) {}
            inBuf = null
            outBuf = null
            log("NPU Probe: chip $soc, dispatch library ${if (dispatchPresent) "present" else "missing"}, device supported $supported, NPU: $npuStatus")
            callback(mapOf(
                "ok" to results.any { it["ok"] == true },
                "litertEnabled" to true,
                "chip" to soc,
                "model" to plain.name,
                "results" to results,
                "npuStatus" to npuStatus,
                "error" to "",
                "log" to appLog.toList(),
            ))
          } catch (t: Throwable) {
            // Never leave the app waiting: any failure (also a missing native library) still answers.
            log("NPU Probe crashed: ${t.javaClass.simpleName}: ${t.message}", warn = true)
            callback(mapOf("ok" to false, "litertEnabled" to true, "chip" to "", "model" to "",
                "results" to emptyList<Map<String, Any>>(), "npuStatus" to "not run (probe error)",
                "error" to "${t.javaClass.simpleName}: ${t.message ?: ""}", "log" to appLog.toList()))
          }
        }, "VesperNpuProbe").start()
    }
}
