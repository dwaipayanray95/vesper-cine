package com.theawesomeray.vespercine

import android.content.Context

/** Stub for builds without LiteRT (release): AI noise reduction is not available. */
object AiNr {
    fun status(): Map<String, Any> = mapOf("available" to false, "state" to "not in this build", "strength" to 0.0, "model" to "")

    fun set(context: Context, newStrength: Float): Map<String, Any> = status()

    fun stop() {}
}
