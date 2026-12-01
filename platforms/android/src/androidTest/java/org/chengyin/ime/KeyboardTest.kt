package org.chengyin.ime

import android.accessibilityservice.AccessibilityServiceInfo
import android.content.Intent
import android.graphics.Bitmap
import android.os.SystemClock
import android.test.InstrumentationTestCase
import android.view.accessibility.AccessibilityNodeInfo
import java.io.File

class KeyboardTest : InstrumentationTestCase() {
    private val ui get() = instrumentation.uiAutomation

    private fun findNode(node: AccessibilityNodeInfo, match: (AccessibilityNodeInfo) -> Boolean): AccessibilityNodeInfo? {
        if (match(node)) return node
        for (i in 0 until node.childCount) {
            val child = node.getChild(i) ?: continue
            findNode(child, match)?.let { return it }
        }
        return null
    }

    private fun awaitNode(match: (AccessibilityNodeInfo) -> Boolean): AccessibilityNodeInfo {
        val until = SystemClock.uptimeMillis() + 10000
        while (SystemClock.uptimeMillis() < until) {
            for (window in ui.windows) {
                val root = window.root ?: continue
                findNode(root, match)?.let { return it }
            }
            SystemClock.sleep(80)
        }
        throw AssertionError("Timed out waiting for editor or keyboard node")
    }

    private fun press(label: String) {
        val key = awaitNode { it.className == "android.widget.Button" && it.text?.toString() == label }
        assertTrue(key.performAction(AccessibilityNodeInfo.ACTION_CLICK))
        instrumentation.waitForIdleSync()
    }

    private fun editor(name: String, value: String) = awaitNode {
        it.contentDescription?.toString() == name && it.text?.toString().orEmpty() == value
    }

    private fun composition(value: String) = awaitNode {
        it.contentDescription == "拼音" && it.text?.toString().orEmpty() == value
    }

    private fun screenshot(name: String) {
        val image = requireNotNull(ui.takeScreenshot())
        File(instrumentation.targetContext.filesDir, "$name.png").outputStream().use {
            assertTrue(image.compress(Bitmap.CompressFormat.PNG, 100, it))
        }
        image.recycle()
    }

    fun testSelectDeleteCancelAndChangeEditor() {
        val service = ui.serviceInfo
        service.flags = service.flags or AccessibilityServiceInfo.FLAG_RETRIEVE_INTERACTIVE_WINDOWS
        ui.serviceInfo = service
        val context = instrumentation.targetContext
        context.startActivity(Intent(context, EditorFixture::class.java).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK))
        val first = editor("first", "")
        first.performAction(AccessibilityNodeInfo.ACTION_CLICK)
        awaitNode { it.text?.toString() == "n" }
        // The first opening also loads the production r5 asset.
        composition("")
        "nihao".forEach { press(it.toString()) }
        awaitNode { it.text?.toString() == "你好" }
        screenshot("candidate")
        press("你好")
        editor("first", "你好")
        press("n")
        press("删除")
        composition("")
        editor("first", "你好")
        press("h")
        press("取消")
        composition("")
        press("n")
        assertTrue(editor("second", "").performAction(AccessibilityNodeInfo.ACTION_CLICK))
        awaitNode { it.contentDescription == "second" && it.isFocused }
        "hao".forEach { press(it.toString()) }
        press("好")
        editor("first", "你好")
        editor("second", "好")
        screenshot("editors")
    }
}
