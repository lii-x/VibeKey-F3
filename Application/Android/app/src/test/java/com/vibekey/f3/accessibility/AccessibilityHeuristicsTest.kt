package com.vibekey.f3.accessibility

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class AccessibilityHeuristicsTest {
    @Test
    fun commentEntry_recognisesIconAndPreviewBarLabels() {
        assertTrue(AccessibilityHeuristics.commentEntryScore("评论") >= 90)
        assertTrue(AccessibilityHeuristics.commentEntryScore("评论 1234") >= 90)
        assertTrue(AccessibilityHeuristics.commentEntryScore("留下你的友善评论吧") >= 100)
        assertTrue(AccessibilityHeuristics.commentEntryScore("善语结善缘，恶言伤人心") >= 100)
        assertTrue(AccessibilityHeuristics.commentEntryScore("共 2345 条评论") > 0)
    }

    @Test
    fun commentEntry_ignoresReplyDeleteAndUnrelatedText() {
        assertEquals(0, AccessibilityHeuristics.commentEntryScore("回复评论"))
        assertEquals(0, AccessibilityHeuristics.commentEntryScore("删除评论"))
        assertEquals(0, AccessibilityHeuristics.commentEntryScore("举报评论"))
        assertEquals(0, AccessibilityHeuristics.commentEntryScore("点赞"))
        assertEquals(0, AccessibilityHeuristics.commentEntryScore(""))
        assertEquals(0, AccessibilityHeuristics.commentEntryScore("  "))
        assertTrue(AccessibilityHeuristics.commentEntryScore("说点什么") > AccessibilityHeuristics.commentEntryScore("评论"))
    }

    @Test
    fun sendLabel_matchesSendButtonsOnly() {
        assertTrue(AccessibilityHeuristics.isSendLabel("发送"))
        assertTrue(AccessibilityHeuristics.isSendLabel(" 发布 "))
        assertTrue(AccessibilityHeuristics.isSendLabel("Send"))
        assertFalse(AccessibilityHeuristics.isSendLabel("发送给朋友"))
        assertFalse(AccessibilityHeuristics.isSendLabel("发送消息给好友"))
        assertFalse(AccessibilityHeuristics.isSendLabel("取消"))
        assertFalse(AccessibilityHeuristics.isSendLabel(""))
    }
}
