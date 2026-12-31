package com.vibekey.f3.accessibility

import android.accessibilityservice.AccessibilityService
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.os.Build
import android.os.Bundle
import android.util.Log
import android.view.accessibility.AccessibilityNodeInfo

sealed interface InjectionOutcome {
    data class Inserted(val appendedTo: String?, val usedPasteFallback: Boolean = false) : InjectionOutcome
    data class CopiedFallback(val message: String) : InjectionOutcome
    data class Failed(val message: String) : InjectionOutcome
}

class AccessibilityTextInjector(private val service: AccessibilityService) {
    private class Candidate(val score: Int, val node: AccessibilityNodeInfo)

    fun injectOrCopy(text: String): InjectionOutcome {
        val node = findEditableFocus()
        if (node == null) {
            return copyFallback(text, NO_INPUT_MESSAGE)
        }
        return writeToNode(node, text)
    }

    /** Any editable input currently reachable (focused first, then the rest of the window tree). */
    fun findEditableNode(): AccessibilityNodeInfo? = findEditableFocus()

    /**
     * Writes [text] into [node]. With [clickFirst] the input is clicked/focused first, used after
     * the comment panel was opened for the user.
     */
    fun injectIntoNode(node: AccessibilityNodeInfo, text: String, clickFirst: Boolean): InjectionOutcome {
        var target = node
        if (clickFirst) {
            try {
                node.performAction(AccessibilityNodeInfo.ACTION_CLICK)
            } catch (_: Throwable) {
            }
            findFocusedEditable()?.let { target = it }
        }
        return writeToNode(target, text)
    }

    private fun writeToNode(node: AccessibilityNodeInfo, text: String): InjectionOutcome {
        val existing = editableText(node)
        val merged = mergeText(existing, text)
        val args = Bundle().apply {
            putCharSequence(AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE, merged)
        }
        val setOk = try {
            node.performAction(AccessibilityNodeInfo.ACTION_SET_TEXT, args)
        } catch (_: Throwable) {
            false
        }
        if (setOk) return InjectionOutcome.Inserted(appendedTo = existing.takeIf { it.isNotBlank() })

        // Some custom inputs reject ACTION_SET_TEXT but accept a paste command.
        if (setClipboard(text)) {
            val pasteOk = try {
                node.performAction(AccessibilityNodeInfo.ACTION_PASTE)
            } catch (_: Throwable) {
                false
            }
            if (pasteOk) return InjectionOutcome.Inserted(appendedTo = existing.takeIf { it.isNotBlank() }, usedPasteFallback = true)
        }
        return copyFallback(text, "输入框不接受自动写入，已复制，请手动粘贴")
    }

    fun copyOnly(text: String, message: String): InjectionOutcome =
        if (setClipboard(text)) InjectionOutcome.CopiedFallback(message) else InjectionOutcome.Failed("系统剪贴板不可用")

    // ---- Foreground detection / Douyin comment panel ----

    fun activePackageName(): String? {
        try {
            service.rootInActiveWindow?.packageName?.toString()?.let { return it }
        } catch (_: Throwable) {
        }
        return try {
            service.windows.asReversed().firstNotNullOfOrNull { w -> w.root?.packageName?.toString() }
        } catch (_: Throwable) {
            null
        }
    }

    fun isDouyinForeground(): Boolean = activePackageName() == AccessibilityHeuristics.DOUYIN_PACKAGE

    /**
     * On the Douyin video feed there is no input box until the comment panel is opened. Look for
     * the comment entry (bottom-bar comment icon or the "留下你的友善评论" bar) and click it.
     */
    fun clickDouyinCommentEntry(): Boolean {
        val roots = douyinRoots()
        if (roots.isEmpty()) return false
        val best = arrayOfNulls<Candidate>(1)
        for (root in roots) collectCommentEntries(root, 0, best)
        val candidate = best[0] ?: return false
        val ok = try {
            candidate.node.performAction(AccessibilityNodeInfo.ACTION_CLICK)
        } catch (_: Throwable) {
            false
        }
        Log.i(TAG, "click Douyin comment entry score=${candidate.score} ok=$ok")
        return ok
    }

    private fun douyinRoots(): List<AccessibilityNodeInfo> {
        val out = ArrayList<AccessibilityNodeInfo>()
        try {
            service.rootInActiveWindow?.let { r ->
                if (r.packageName?.toString() == AccessibilityHeuristics.DOUYIN_PACKAGE) out.add(r)
            }
        } catch (_: Throwable) {
        }
        if (out.isEmpty()) {
            try {
                for (w in service.windows.asReversed()) {
                    val r = w.root ?: continue
                    if (r.packageName?.toString() == AccessibilityHeuristics.DOUYIN_PACKAGE) out.add(r)
                }
            } catch (_: Throwable) {
            }
        }
        return out
    }

    private fun collectCommentEntries(node: AccessibilityNodeInfo, depth: Int, best: Array<Candidate?>) {
        if (depth > 18) return
        val textScore = AccessibilityHeuristics.commentEntryScore(node.text?.toString().orEmpty())
        val descRaw = AccessibilityHeuristics.commentEntryScore(node.contentDescription?.toString().orEmpty())
        // Icons carry their label in contentDescription, so give it a small edge over plain text.
        val score = maxOf(textScore, if (descRaw > 0) descRaw + 5 else 0)
        if (score > 0) {
            val clickable = clickableSelfOrAncestor(node)
            if (clickable != null && clickable.isEnabled && clickable.isVisibleToUser) {
                val cur = best[0]
                if (cur == null || score > cur.score) best[0] = Candidate(score, clickable)
            }
        }
        for (i in 0 until node.childCount) {
            val child = try {
                node.getChild(i)
            } catch (_: Throwable) {
                null
            } ?: continue
            collectCommentEntries(child, depth + 1, best)
        }
    }

    // ---- Enter / send ----

    /**
     * Submits the focused input: prefers the editor's IME action ("发送"/"搜索" ...), and falls
     * back to clicking a visible "发送/发布" button. Returns false when nothing could be done.
     */
    fun sendEnter(): Boolean {
        val editable = findEditableFocus()
        if (editable != null) {
            try {
                if (!editable.isFocused) {
                    editable.performAction(AccessibilityNodeInfo.ACTION_FOCUS)
                    editable.refresh()
                }
            } catch (_: Throwable) {
            }
            val imeOk = try {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    editable.performAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_IME_ENTER.id)
                } else {
                    false
                }
            } catch (_: Throwable) {
                false
            }
            Log.i(TAG, "sendEnter IME action ok=$imeOk")
            if (imeOk) return true
        }
        return clickSendButton()
    }

    private fun clickSendButton(): Boolean {
        val roots = ArrayList<AccessibilityNodeInfo>()
        try {
            service.rootInActiveWindow?.let { roots.add(it) }
        } catch (_: Throwable) {
        }
        if (roots.isEmpty()) {
            try {
                for (w in service.windows.asReversed()) {
                    w.root?.let { roots.add(it) }
                }
            } catch (_: Throwable) {
            }
        }
        for (root in roots) {
            val button = findSendButton(root, 0) ?: continue
            val ok = try {
                button.performAction(AccessibilityNodeInfo.ACTION_CLICK)
            } catch (_: Throwable) {
                false
            }
            Log.i(TAG, "sendEnter fallback send-button click ok=$ok")
            if (ok) return true
        }
        return false
    }

    private fun findSendButton(node: AccessibilityNodeInfo, depth: Int): AccessibilityNodeInfo? {
        if (depth > 18) return null
        val textLabel = node.text?.toString().orEmpty()
        val descLabel = node.contentDescription?.toString().orEmpty()
        if (AccessibilityHeuristics.isSendLabel(textLabel) || AccessibilityHeuristics.isSendLabel(descLabel)) {
            val clickable = clickableSelfOrAncestor(node)
            if (clickable != null && clickable.isEnabled && clickable.isVisibleToUser) return clickable
        }
        for (i in 0 until node.childCount) {
            val child = try {
                node.getChild(i)
            } catch (_: Throwable) {
                null
            } ?: continue
            findSendButton(child, depth + 1)?.let { return it }
        }
        return null
    }

    private fun clickableSelfOrAncestor(node: AccessibilityNodeInfo): AccessibilityNodeInfo? {
        var cur: AccessibilityNodeInfo? = node
        var level = 0
        while (cur != null && level < 5) {
            if (cur.isClickable) return cur
            cur = try {
                cur.parent
            } catch (_: Throwable) {
                null
            }
            level++
        }
        return null
    }

    // ---- Editable node search ----

    /**
     * Real text currently inside the field. Android exposes an EditText's hint through
     * [AccessibilityNodeInfo.getText] when the field is empty; treating it as existing text
     * would prepend the placeholder (e.g. Douyin's "留下你的友善评论吧") to the transcript.
     */
    private fun editableText(node: AccessibilityNodeInfo): String {
        val raw = node.text?.toString().orEmpty()
        if (raw.isEmpty()) return ""
        val showingHint = try {
            Build.VERSION.SDK_INT >= Build.VERSION_CODES.O && node.isShowingHintText
        } catch (_: Throwable) {
            false
        }
        if (showingHint) return ""
        val hint = try {
            node.hintText?.toString()
        } catch (_: Throwable) {
            null
        }
        if (!hint.isNullOrEmpty() && raw == hint) return ""
        return raw
    }

    private fun findFocusedEditable(): AccessibilityNodeInfo? {
        try {
            val focused = service.rootInActiveWindow?.findFocus(AccessibilityNodeInfo.FOCUS_INPUT)
            if (focused != null && focused.isEditable) return focused
        } catch (_: Throwable) {
        }
        try {
            for (w in service.windows.asReversed()) {
                val focused = w.root?.findFocus(AccessibilityNodeInfo.FOCUS_INPUT)
                if (focused != null && focused.isEditable) return focused
            }
        } catch (_: Throwable) {
        }
        return null
    }

    private fun findEditableFocus(): AccessibilityNodeInfo? {
        val root = try {
            service.rootInActiveWindow
        } catch (_: Throwable) {
            null
        }
        if (root != null) {
            val focused = try {
                root.findFocus(AccessibilityNodeInfo.FOCUS_INPUT)
            } catch (_: Throwable) {
                null
            }
            if (focused != null && focused.isEditable) return focused
            findEditable(root, depth = 0)?.let { return it }
        }
        val windows = try {
            service.windows
        } catch (_: Throwable) {
            null
        }
        if (windows != null) {
            for (w in windows.asReversed()) {
                val r = w.root ?: continue
                val focused = try {
                    r.findFocus(AccessibilityNodeInfo.FOCUS_INPUT)
                } catch (_: Throwable) {
                    null
                }
                if (focused != null && focused.isEditable) return focused
                findEditable(r, depth = 0)?.let { return it }
            }
        }
        return null
    }

    private fun findEditable(node: AccessibilityNodeInfo, depth: Int): AccessibilityNodeInfo? {
        if (depth > 8) return null
        if (node.isEditable && node.isEnabled) return node
        for (i in 0 until node.childCount) {
            val child = try {
                node.getChild(i)
            } catch (_: Throwable) {
                null
            } ?: continue
            findEditable(child, depth + 1)?.let { return it }
        }
        return null
    }

    private fun setClipboard(text: String): Boolean {
        val cm = service.getSystemService(Context.CLIPBOARD_SERVICE) as? ClipboardManager ?: return false
        return try {
            cm.setPrimaryClip(ClipData.newPlainText("VibeKey 识别结果", text))
            true
        } catch (_: Throwable) {
            false
        }
    }

    private fun copyFallback(text: String, message: String): InjectionOutcome =
        if (setClipboard(text)) {
            InjectionOutcome.CopiedFallback(message)
        } else {
            InjectionOutcome.Failed("输入框不可写，且复制到剪贴板失败")
        }

    private fun mergeText(existing: String, recognized: String): String {
        if (existing.isBlank()) return recognized
        val needsSpace = existing.last().isLetterOrDigit() && recognized.firstOrNull()?.isLetterOrDigit() == true &&
            existing.last().code < 128 && recognized.first().code < 128
        return if (needsSpace) "$existing $recognized" else existing + recognized
    }

    companion object {
        private const val TAG = "VibeKeyA11y"
        const val NO_INPUT_MESSAGE = "未找到可编辑输入框，已复制，请长按输入框粘贴"
    }
}
