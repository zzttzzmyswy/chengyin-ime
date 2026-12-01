package org.chengyin.ime

import android.accessibilityservice.AccessibilityServiceInfo
import android.content.Intent
import android.graphics.Rect
import android.view.InputDevice
import android.view.MotionEvent
import android.graphics.Bitmap
import android.os.SystemClock
import android.test.InstrumentationTestCase
import android.view.accessibility.AccessibilityNodeInfo
import android.widget.EditText
import java.io.File

class KeyboardTest : InstrumentationTestCase() {
    private val ui get() = instrumentation.uiAutomation

    private fun findNode(node: AccessibilityNodeInfo, match: (AccessibilityNodeInfo) -> Boolean): AccessibilityNodeInfo? {
        if (!node.refresh()) return null
        if (match(node)) return node
        for (i in 0 until node.childCount) {
            val child = node.getChild(i) ?: continue
            findNode(child, match)?.let { return it }
        }
        return null
    }

    private fun awaitNode(match: (AccessibilityNodeInfo) -> Boolean): AccessibilityNodeInfo {
        val until = SystemClock.uptimeMillis() + 30000
        while (SystemClock.uptimeMillis() < until) {
            for (window in ui.windows) {
                val root = window.root ?: continue
                findNode(root, match)?.let { return it }
            }
            SystemClock.sleep(80)
        }
        // A timeout can occur while a sensitive editor has focus.
        throw AssertionError("Timed out waiting for editor or keyboard node")
    }

    private fun tap(node: AccessibilityNodeInfo) {
        val bounds = Rect()
        node.getBoundsInScreen(bounds)
        val down = SystemClock.uptimeMillis()
        for (action in listOf(MotionEvent.ACTION_DOWN, MotionEvent.ACTION_UP)) {
            val event = MotionEvent.obtain(down, SystemClock.uptimeMillis(), action,
                bounds.exactCenterX(), bounds.exactCenterY(), 0)
            event.source = InputDevice.SOURCE_TOUCHSCREEN
            assertTrue(ui.injectInputEvent(event, true))
            event.recycle()
        }
        instrumentation.waitForIdleSync()
    }

    private fun press(label: String) {
        ui.waitForIdle(250, 5000)
        val key = awaitNode { it.className == "android.widget.Button" && it.text?.toString() == label }
        tap(key)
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

    private fun openEditor(): EditorFixture {
        val service = ui.serviceInfo
        service.flags = service.flags or AccessibilityServiceInfo.FLAG_RETRIEVE_INTERACTIVE_WINDOWS
        ui.serviceInfo = service
        val context = instrumentation.targetContext
        val intent = Intent(context, EditorFixture::class.java).addFlags(
            Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TASK)
        val activity = instrumentation.startActivitySync(intent) as EditorFixture
        val first = editor("first", "")
        tap(first)
        awaitNode { it.text?.toString() == "n" }
        // The first opening also loads the production r5 asset.
        composition("")
        return activity
    }

    fun testPageSelectionAndMixedInput() {
        openEditor()
        fun ni() { press("n"); press("i") }
        fun row() = awaitNode { it.contentDescription?.toString()?.startsWith("候选 1，") == true }
        ni()
        val first = row().text.toString()
        val previous = awaitNode { it.text == "上一页" }
        assertFalse(previous.isEnabled)
        press("下一页")
        val second = row().text.toString()
        assertEquals("你", first)
        assertEquals("妳", second)
        screenshot("page2")
        File(instrumentation.targetContext.filesDir, "example.txt").writeText(
            "ni 首页首选=$first 第二页首选=$second 混输预期=${second}x ！\n")
        press("上一页")
        assertEquals(first, row().text.toString())
        press("下一页")
        tap(row())
        editor("first", second)
        composition("")
        ni()
        assertEquals(first, row().text.toString())
        "hao".forEach { press(it.toString()) }
        repeat(13) { press("下一页") }
        awaitNode { it.text == "第 14 页" }
        assertFalse(awaitNode { it.text == "下一页" }.isEnabled)
        press("英文")
        composition("")
        press("x")
        press("空格")
        screenshot("english")
        press("符号")
        press("！")
        val body = editor("first", second + "x ！")
        assertEquals(body.text.length, body.textSelectionEnd)
        screenshot("mixed")
        press("中文")
        press("n")
        tap(editor("second", ""))
        composition("")
        editor("first", second + "x ！")
    }

    private fun openExternalEditor() {
        openEditor()
        val context = instrumentation.context
        context.startActivity(Intent().setClassName(context.packageName, "org.chengyin.ime.ExternalEditor")
            .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_CLEAR_TASK))
        awaitNode { it.contentDescription == "external first" && it.isFocused && it.textSelectionStart == 1 }
    }

    fun testComposingEnterAndHostActions() {
        openExternalEditor()
        press("n")
        press("i")
        composition("ni")
        screenshot("composing-action")
        press("上屏拼音")
        val committed = editor("external first", "甲ni丁")
        assertTrue(committed.isFocused)
        assertEquals(3, committed.textSelectionEnd)
        awaitNode { it.text == "next 0" }
        composition("")
        screenshot("idle-action")
        press("下一项")
        awaitNode { it.text == "next 1" }
        assertTrue(editor("external second", "").isFocused)
        editor("external first", "甲ni丁")
        press("完成")
        awaitNode { it.text == "action 6" }
        tap(editor("multiline", ""))
        press("回车")
        assertEquals(1, editor("multiline", "\n").textSelectionEnd)
    }

    fun testEnglishCaseAndAsciiPunctuation() {
        openEditor()
        press("英文")
        press("Shift")
        screenshot("uppercase")
        press("H")
        press("i")
        press(".")
        assertEquals(3, editor("first", "Hi.").textSelectionEnd)
        tap(editor("second", ""))
        press("英文")
        press("a")
        press("符号")
        press("@")
        press("英文")
        press("b")
        press(".")
        press("c")
        assertEquals(5, editor("second", "a@b.c").textSelectionEnd)
        editor("first", "Hi.")
        screenshot("ascii")
    }

    fun testExternalEditorActionsAndDirectFields() {
        openExternalEditor()
        press("删除")
        val edited = editor("external first", "甲丁")
        assertEquals(1, edited.textSelectionEnd)
        press("下一项")
        awaitNode { it.contentDescription == "external second" && it.isFocused }
        press("英文")
        press("a")
        press("完成")
        awaitNode { it.text == "action 6" }
        editor("external second", "a")
        screenshot("external")
        tap(awaitNode { it.contentDescription == "password" })
        press("x")
        composition("")
        awaitNode { it.isPassword && it.textSelectionEnd == 1 }
        press("删除")
        awaitNode { it.text == "password length 0" }
        tap(awaitNode { it.contentDescription == "number" })
        press("7")
        editor("number", "7")
        composition("")
    }

    fun testDeleteEditorSelectionAndCodePoint() {
        val activity = openEditor()
        try {
            val field = activity.currentFocus as EditText
            fun select(text: String, start: Int, end: Int) {
                instrumentation.runOnMainSync {
                    field.setText(text)
                    field.setSelection(start, end)
                }
            }
            fun assertBody(expected: String) {
                var actual = ""
                instrumentation.runOnMainSync { actual = field.text.toString() }
                assertEquals(expected, actual)
            }

            select("甲乙丙丁", 1, 3)
            press("删除")
            assertBody("甲丁")
            editor("first", "甲丁")
            screenshot("selection")
            select("甲乙丙丁", 0, 4)
            press("删除")
            assertBody("")
            select("甲乙丙丁", 4, 4)
            press("删除")
            assertBody("甲乙丙")
            select("甲😀丁", 3, 3)
            press("删除")
            assertBody("甲丁")
            select("甲乙丙丁", 1, 3)
            press("n")
            composition("n")
            press("删除")
            composition("")
            assertBody("甲乙丙丁")
        } finally {
            instrumentation.runOnMainSync { activity.finish() }
        }
    }

    fun testSelectDeleteCancelAndChangeEditor() {
        openEditor()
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
        tap(editor("second", ""))
        awaitNode { it.contentDescription == "second" && it.isFocused }
        "hao".forEach { press(it.toString()) }
        press("好")
        editor("first", "你好")
        editor("second", "好")
        screenshot("editors")
    }
}
