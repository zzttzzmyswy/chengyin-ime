package org.chengyin.ime

import android.inputmethodservice.InputMethodService
import android.os.Handler
import android.os.Looper
import android.view.KeyEvent
import android.view.View
import android.view.inputmethod.EditorInfo
import android.widget.Button
import android.widget.LinearLayout
import android.widget.TextView

class ChengyinIme : InputMethodService() {
    private var dictionary = 0L
    private var session = 0L
    private var composingAllowed = false
    private var loadFailed = false
    private var destroyed = false
    private lateinit var preedit: TextView
    private lateinit var candidates: LinearLayout

    override fun onCreate() {
        super.onCreate()
        val main = Handler(Looper.getMainLooper())
        Thread {
            val loaded = Native.dictionary(assets)
            main.post {
                if (destroyed) Native.freeDictionary(loaded)
                else {
                    dictionary = loaded
                    loadFailed = loaded == 0L
                    startSession()
                    render()
                }
            }
        }.start()
    }

    override fun onStartInput(attribute: EditorInfo, restarting: Boolean) {
        super.onStartInput(attribute, restarting)
        closeSession()
        composingAllowed = allowsComposition(attribute.inputType)
        startSession()
        render()
    }

    private fun startSession() {
        if (composingAllowed && dictionary != 0L && session == 0L) session = Native.session(dictionary)
    }

    private fun closeSession() {
        if (session != 0L) Native.freeSession(session)
        session = 0L
    }

    override fun onFinishInput() {
        composingAllowed = false
        closeSession()
        render()
        super.onFinishInput()
    }

    override fun onDestroy() {
        destroyed = true
        closeSession()
        if (dictionary != 0L) Native.freeDictionary(dictionary)
        super.onDestroy()
    }

    override fun onEvaluateFullscreenMode() = false

    override fun onCreateInputView(): View {
        val panel = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        preedit = TextView(this).apply { contentDescription = "拼音" }
        candidates = LinearLayout(this)
        for (index in 0 until 5) {
            button(candidates, "") { type(SELECT_FIRST + index) }
        }
        panel.addView(preedit)
        // Keep touch targets stationary when the first candidates arrive.
        panel.addView(candidates, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT, (48 * resources.displayMetrics.density).toInt()))
        for (letters in listOf("qwertyuiop", "asdfghjkl", "zxcvbnm")) {
            val row = LinearLayout(this)
            letters.forEach { letter -> button(row, letter.toString()) { type(letter.code) } }
            panel.addView(row)
        }
        val actions = LinearLayout(this)
        button(actions, "取消") { type(ESCAPE) }
        button(actions, "空格") { type(SPACE) }
        button(actions, "删除") { type(BACKSPACE) }
        panel.addView(actions)
        render()
        return panel
    }

    private fun button(row: LinearLayout, label: String, action: () -> Unit) {
        row.addView(Button(this).apply {
            text = label
            isAllCaps = false
            setPadding(0, 0, 0, 0)
            setOnClickListener { action() }
        }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
    }

    private fun type(code: Int) {
        val connection = currentInputConnection ?: return
        if (composingAllowed && session == 0L) return
        val result = if (session != 0L) Native.key(session, code) else 0
        if (result < 0) {
            closeSession()
            startSession()
            render()
            return
        }
        if (session != 0L) {
            val commit = Native.string(session, 1)
            if (commit.isNotEmpty()) connection.commitText(commit, 1)
        }
        if (result and 1 == 0) when (code) {
            BACKSPACE -> when {
                // Let password and other direct-input editors handle their own selection.
                !composingAllowed -> sendDownUpKeyEvents(KeyEvent.KEYCODE_DEL)
                !connection.getSelectedText(0).isNullOrEmpty() -> connection.commitText("", 1)
                else -> connection.deleteSurroundingTextInCodePoints(1, 0)
            }
            SPACE -> connection.commitText(" ", 1)
            in 'a'.code..'z'.code -> connection.commitText(code.toChar().toString(), 1)
        }
        render()
    }

    private fun render() {
        if (!::preedit.isInitialized) return
        preedit.text = when {
            session != 0L -> Native.string(session, 0)
            composingAllowed && loadFailed -> "无法加载词库"
            composingAllowed -> "正在加载词库…"
            else -> ""
        }
        val count = if (session == 0L) 0 else Native.count(session)
        for (index in 0 until candidates.childCount) {
            val button = candidates.getChildAt(index) as Button
            button.text = if (index < count) Native.string(session, 2, index) else ""
            button.visibility = if (index < count) View.VISIBLE else View.INVISIBLE
        }
    }

    private companion object {
        const val SPACE = 0x110000
        const val BACKSPACE = SPACE + 1
        const val ESCAPE = SPACE + 2
        const val SELECT_FIRST = 0x110010
    }
}
