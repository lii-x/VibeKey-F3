package com.vibekey.f3.ui

/**
 * Geometry of the VibeKey-F3 render (319x875) shared by the keycap hotspots and the
 * card-to-device connector arrows. Fractions mirror the Studio / web Summary board.
 */
object KeyBoardGeometry {
    // C1 / C2 / C3 keycap overlay rectangles (fractions of the device image)
    const val KEYCAP_LEFT = 0.1433f
    const val KEYCAP_WIDTH = 0.7073f
    const val KEYCAP_HEIGHT = 0.2490f
    const val KEYCAP_RIGHT = KEYCAP_LEFT + KEYCAP_WIDTH
    val KEYCAP_TOPS = floatArrayOf(0.0775f, 0.3592f, 0.6350f)

    // Connector anchors on the device image
    fun keycapAnchorY(index: Int): Float = KEYCAP_TOPS[index] + KEYCAP_HEIGHT / 2f
    const val EC_RIGHT = 0.9969f
    const val EC_Y = 0.2023f
    val LEFT_NUB_Y = floatArrayOf(0.1383f, 0.2880f, 0.4543f)
}
