package com.vibekey.f3.accessibility

/**
 * Pure text heuristics used to locate Douyin's comment entry and "send" buttons from the
 * accessibility tree. Kept free of Android types so they can be unit tested on the JVM.
 */
object AccessibilityHeuristics {
    const val DOUYIN_PACKAGE = "com.ss.android.ugc.aweme"

    /**
     * How likely [text] (a node's text or contentDescription) is a comment entry.
     * Returns 0 when it is not a comment entry.
     */
    fun commentEntryScore(text: String): Int {
        val t = text.trim()
        if (t.isEmpty()) return 0
        if (t.contains("回复") || t.contains("举报") || t.contains("删除")) return 0
        return when {
            t.contains("留下你的友善评论") || t.contains("善语结善缘") || t.contains("说点什么") -> 100
            t.startsWith("评论") -> 90
            Regex("(^|[\\s，,。:：])评论([\\s，,。:：]|\\d|$)").containsMatchIn(t) -> 75
            t.contains("条评论") -> 65
            t.contains("评论") -> 50
            else -> 0
        }
    }

    /** Whether [text] is a button label that submits the current input ("发送" / "发布" ...). */
    fun isSendLabel(text: String): Boolean {
        val t = text.trim()
        if (t.isEmpty() || t.length > 6) return false
        return t == "发送" || t == "发布" || t == "提交" || t == "Send"
    }
}
