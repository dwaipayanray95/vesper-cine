package com.theawesomeray.vespercine

import android.content.Context
import android.util.Log
import com.google.ai.edge.litert.Accelerator
import com.google.ai.edge.litert.BuiltinNpuAcceleratorProvider
import com.google.ai.edge.litert.CompiledModel
import com.google.ai.edge.litert.Environment
import org.json.JSONObject
import java.io.File
import java.nio.ByteBuffer
import java.util.Locale

/**
 * AI noise reduction (0.34.0, developer beta): runs the trained denoiser
 * (tools/npu/denoiser.py, compiled for the Tensor G5 NPU) on every camera frame.
 *
 * The Vulkan engine writes each frame's 8-bit model input into GPU memory the
 * NPU side can read (`nativeBuffer`), this thread runs the model and writes the
 * grain estimate back, and the engine subtracts it three frames later. A frame the
 * NPU doesn't finish in time just gets the normal noise reduction.
 *
 * Models: assets/npu/denoiser_<16x9|4x3>_tensor_g5.tflite + denoiser_meta.json
 * (quantisation of the 8-bit input/output), from the Colab training notebook.
 */
object AiNr {
    private const val TAG = "Vesper_AiNr"

    private external fun nativeQuadSize(): Long
    private external fun nativeConfigure(
        strength: Float, width: Int, height: Int, inScale: Float, inZeroPoint: Float, outScale: Float,
        outZeroPoint: Float, grainScale: Float, hpMax: Float, zMax: Float, ready: Boolean,
    )
    private external fun nativeNextJob(timeoutMs: Int, ids: LongArray): Int
    private external fun nativeBuffer(slot: Int, which: Int): ByteBuffer?
    private external fun nativeJobDone(slot: Int, frameId: Long, ms: Double, ok: Boolean)
    private external fun nativeLog(msg: String)

    private class Loaded(val crop: String, val w: Int, val h: Int, val meta: JSONObject, val file: File)

    @Volatile private var strength = 0f
    @Volatile private var running = false
    @Volatile private var state = "off"
    @Volatile private var loaded: Loaded? = null
    private var thread: Thread? = null

    private fun log(msg: String, warn: Boolean = false) {
        if (warn) Log.w(TAG, msg) else Log.i(TAG, msg)
        try { nativeLog(msg) } catch (_: Throwable) {}
    }

    fun status(): Map<String, Any> = mapOf("available" to true, "state" to state, "strength" to strength.toDouble(),
        "model" to (loaded?.file?.name ?: ""))

    /** Strength 0 = off. Starting loads the model on the worker thread (a few seconds). */
    @Synchronized
    fun set(context: Context, newStrength: Float): Map<String, Any> {
        strength = newStrength.coerceIn(0f, 1f)
        if (strength <= 0f) {
            stop()
            return status()
        }
        val l = loaded
        if (running && l != null) configure(l, true)
        if (!running) start(context.applicationContext)
        return status()
    }

    @Synchronized
    fun stop() {
        running = false
        thread?.join(3000)
        thread = null
        try { nativeConfigure(0f, 0, 0, 1f, 0f, 1f, 0f, 6f, 24f, 255f, false) } catch (_: Throwable) {}
        loaded = null
        state = "off"
    }

    private fun configure(l: Loaded, ready: Boolean) {
        val m = l.meta
        nativeConfigure(strength, l.w, l.h, m.getDouble("inputScale").toFloat(), m.getDouble("inputZeroPoint").toFloat(),
            m.getDouble("outputScale").toFloat(), m.getDouble("outputZeroPoint").toFloat(),
            m.optDouble("grainScale", 6.0).toFloat(), m.optDouble("hpMax", 24.0).toFloat(),
            m.optDouble("zMax", 255.0).toFloat(), ready)
    }

    private fun start(context: Context) {
        running = true
        state = "loading"
        thread = Thread({ workerLoop(context) }, "VesperAiNr").also {
            it.priority = Thread.MAX_PRIORITY
            it.start()
        }
    }

    private fun cropFor(w: Int, h: Int): String? {
        val r = w.toDouble() / h
        return when {
            kotlin.math.abs(r - 16.0 / 9) < 0.03 -> "16x9"
            kotlin.math.abs(r - 4.0 / 3) < 0.03 -> "4x3"
            else -> null
        }
    }

    /** Copies an asset to app storage (LiteRT maps model files; APK assets may be compressed). */
    private fun assetToFile(context: Context, name: String): File? {
        val dir = File(context.filesDir, "npu").apply { mkdirs() }
        val out = File(dir, name)
        try {
            context.assets.open("flutter_assets/assets/npu/$name").use { input ->
                val tmp = File(dir, "$name.part")
                tmp.outputStream().use { input.copyTo(it) }
                if (!tmp.renameTo(out)) { out.delete(); tmp.renameTo(out) }
            }
            return out
        } catch (_: Throwable) {
        }
        return if (out.isFile) out else null
    }

    private fun findModel(context: Context, w: Int, h: Int): Loaded? {
        val crop = cropFor(w, h) ?: run { state = "error: unsupported frame shape ${w}x$h"; return null }
        val names: List<String> = try { context.assets.list("flutter_assets/assets/npu")?.toList() ?: emptyList() } catch (_: Throwable) { emptyList() }
        val modelName = names.firstOrNull { it.startsWith("denoiser_$crop") && it.contains("tensor_g5") && it.endsWith(".tflite") }
            ?: run { state = "error: no compiled AI model for $crop in this build"; return null }
        val metaFile = assetToFile(context, "denoiser_meta.json")
            ?: run { state = "error: denoiser_meta.json missing"; return null }
        val meta = try {
            JSONObject(metaFile.readText()).getJSONObject("models").getJSONObject(crop)
        } catch (e: Throwable) {
            state = "error: bad denoiser_meta.json (${e.message})"
            return null
        }
        val shape = meta.optJSONArray("shape")
        if (shape == null || shape.length() != 4 || shape.getInt(1) != h || shape.getInt(2) != w || shape.getInt(3) != 4) {
            state = "error: model is for ${shape?.toString() ?: "?"}, camera gives ${w}x$h"
            return null
        }
        val file = assetToFile(context, modelName) ?: run { state = "error: could not copy $modelName"; return null }
        return Loaded(crop, w, h, meta, file)
    }

    private fun waitQuadSize(): Pair<Int, Int>? {
        for (i in 0 until 200) { // up to ~10 s for the first camera frame
            if (!running) return null
            val v = nativeQuadSize()
            if (v != 0L) return Pair((v ushr 32).toInt(), (v and 0xffffffffL).toInt())
            Thread.sleep(50)
        }
        return null
    }

    private fun workerLoop(context: Context) {
        while (running) {
            val size = waitQuadSize() ?: run {
                if (running) { state = "error: no camera frames"; log("AI NR: no camera frames", warn = true) }
                running = false
                return
            }
            val l = findModel(context, size.first, size.second) ?: run {
                log("AI NR: $state", warn = true)
                running = false
                return
            }
            if (!runModel(context, l)) {
                running = false
                break
            }
        }
        try { nativeConfigure(0f, 0, 0, 1f, 0f, 1f, 0f, 6f, 24f, 255f, false) } catch (_: Throwable) {}
        if (!state.startsWith("error")) state = "off"
    }

    /** Runs until stopped (true: stopped or the frame shape changed, load again) or a failure (false). */
    private fun runModel(context: Context, l: Loaded): Boolean {
        var env: Environment? = null
        var model: CompiledModel? = null
        val t0 = System.nanoTime()
        try {
            env = Environment.create(context, BuiltinNpuAcceleratorProvider(context))
            val opts = CompiledModel.Options(Accelerator.NPU)
            opts.disableAutoFallbackToCpu()
            model = CompiledModel.create(l.file.absolutePath, opts, env)
            val nonCpu = try { model.isNonCpuFullyAccelerated() } catch (_: Throwable) { null }
            val inputs = model.createInputBuffers()
            val outputs = model.createOutputBuffers()
            loaded = l
            configure(l, true)
            state = "running"
            log(String.format(Locale.US, "AI NR: %s loaded in %.0f ms (fully on the NPU: %s), %dx%d, strength %.2f",
                l.file.name, (System.nanoTime() - t0) / 1e6, nonCpu?.toString() ?: "?", l.w, l.h, strength))
            val ids = LongArray(2)
            var generation = -1L
            val ins = arrayOfNulls<ByteBuffer>(8)
            val outs = arrayOfNulls<ByteBuffer>(8)
            val bytes = l.w * l.h * 4
            var count = 0
            var sumMs = 0.0
            var maxMs = 0.0
            var lastLog = System.nanoTime()
            var lastSizeCheck = System.nanoTime()
            try {
                while (running) {
                    val now = System.nanoTime()
                    if (now - lastSizeCheck > 1_000_000_000L) {
                        lastSizeCheck = now
                        val v = nativeQuadSize()
                        if (v != 0L && ((v ushr 32).toInt() != l.w || (v and 0xffffffffL).toInt() != l.h)) {
                            log("AI NR: frame shape changed, loading the matching model")
                            return true
                        }
                    }
                    val slot = nativeNextJob(100, ids)
                    if (slot < 0) {
                        if (System.nanoTime() - now < 5_000_000L) Thread.sleep(10) // engine shut down: don't spin
                        continue
                    }
                    var ok = false
                    val start = System.nanoTime()
                    try {
                        if (ids[1] != generation || slot >= ins.size) {
                            generation = ids[1]
                            ins.fill(null)
                            outs.fill(null)
                        }
                        val inBuf = ins.getOrNull(slot) ?: nativeBuffer(slot, 0)?.also { if (slot < ins.size) ins[slot] = it }
                        val outBuf = outs.getOrNull(slot) ?: nativeBuffer(slot, 1)?.also { if (slot < outs.size) outs[slot] = it }
                        if (inBuf != null && outBuf != null && inBuf.capacity() >= bytes && outBuf.capacity() >= bytes) {
                            inBuf.clear(); inBuf.limit(bytes)
                            inputs[0].write(inBuf)
                            model.run(inputs, outputs)
                            outBuf.clear(); outBuf.limit(bytes)
                            outputs[0].read(outBuf)
                            ok = true
                        }
                    } catch (e: Throwable) {
                        log("AI NR: frame failed: ${e.message}", warn = true)
                    }
                    val ms = (System.nanoTime() - start) / 1e6
                    nativeJobDone(slot, ids[0], ms, ok)
                    if (ok) { count++; sumMs += ms; maxMs = maxOf(maxMs, ms) }
                    if (System.nanoTime() - lastLog > 10_000_000_000L && count > 0) {
                        log(String.format(Locale.US, "AI NR: %d frames in 10 s, NPU incl. copies avg %.1f ms, max %.1f ms",
                            count, sumMs / count, maxMs))
                        count = 0; sumMs = 0.0; maxMs = 0.0
                        lastLog = System.nanoTime()
                    }
                }
            } finally {
                inputs.forEach { try { it.close() } catch (_: Throwable) {} }
                outputs.forEach { try { it.close() } catch (_: Throwable) {} }
            }
            return true
        } catch (e: Throwable) {
            state = "error: the AI chip could not run the model (${e.message})"
            log("AI NR: ${state}", warn = true)
            return false
        } finally {
            try { nativeConfigure(0f, 0, 0, 1f, 0f, 1f, 0f, 6f, 24f, 255f, false) } catch (_: Throwable) {}
            loaded = null
            try { model?.close() } catch (_: Throwable) {}
            try { env?.close() } catch (_: Throwable) {}
        }
    }
}
