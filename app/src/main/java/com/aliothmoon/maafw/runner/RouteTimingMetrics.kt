package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextJoin
import com.aliothmoon.maafw.i18n.uiTextOf

internal val routeTimingPhases = listOf(
    "fishing", "cast", "navigation", "fish_search", "bite_wait", "reel",
    "camera_turn", "capture", "inference", "retry", "stall",
)

internal val routeTimingCounterKeys: Set<String> = buildSet {
    for (phase in routeTimingPhases) {
        for (suffix in listOf("_ms", "_max_ms", "_count", "_unsuccessful")) add(phase + suffix)
    }
    add("movement_unknown_count")
}

internal fun ParsedMetricPayload.toRouteTimingSnapshot(): Map<String, Double> = counters.filter { (key, value) ->
    key in routeTimingCounterKeys && value.isFinite() && value >= 0 &&
        value <= (if (key.endsWith("_ms")) 86_400_000_000_000.0 else 1_000_000.0) &&
        value == kotlin.math.floor(value)
}

internal fun routeTimingSummary(counters: Map<String, Double>): UiText {
    val labels = listOf(
        R.string.route_timing_fishing, R.string.route_timing_cast,
        R.string.route_timing_navigation, R.string.route_timing_fish_search,
        R.string.route_timing_bite_wait, R.string.route_timing_reel,
        R.string.route_timing_camera_turn, R.string.route_timing_capture,
        R.string.route_timing_inference, R.string.route_timing_retry, R.string.route_timing_stall,
    )
    val phases = routeTimingPhases.zip(labels).mapNotNull { (phase, label) ->
        val ms = counters["${phase}_ms"] ?: return@mapNotNull null
        uiTextOf(
            R.string.route_timing_item, uiTextOf(label), ms.toLong(),
            counters["${phase}_count"]?.toLong() ?: 0L,
            counters["${phase}_max_ms"]?.toLong() ?: 0L,
        )
    }
    return if (phases.isEmpty()) UiText.Empty else
        uiTextOf(R.string.route_timing_summary, uiTextJoin(*phases.toTypedArray(), separator = " · "))
}
