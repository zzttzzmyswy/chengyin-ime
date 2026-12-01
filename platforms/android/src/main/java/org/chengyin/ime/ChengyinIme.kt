package org.chengyin.ime

import android.inputmethodservice.InputMethodService
import android.os.Handler
import android.os.Looper
import android.text.InputType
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

    private enum class Mode { CHINESE, ENGLISH, SYMBOLS }
    private var mode = Mode.CHINESE
    private var shifted = false
    private lateinit var enter: Button
    private var numeric = false
    private lateinit var keys: LinearLayout
    private lateinit var pages: LinearLayout
    private lateinit var previous: Button
    private lateinit var next: Button
    private lateinit var pageNumber: TextView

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
        numeric = attribute.inputType and InputType.TYPE_MASK_CLASS in setOf(
            InputType.TYPE_CLASS_NUMBER, InputType.TYPE_CLASS_PHONE, InputType.TYPE_CLASS_DATETIME)
        shifted = false
        mode = when {
            numeric -> Mode.SYMBOLS
            composingAllowed -> Mode.CHINESE
            else -> Mode.ENGLISH
        }
        startSession()
        if (::keys.isInitialized) buildKeys()
        render()
    }

    private fun startSession() {
        if (mode == Mode.CHINESE && composingAllowed && dictionary != 0L && session == 0L) session = Native.session(dictionary)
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
        pages = LinearLayout(this)
        previous = button(pages, "上一页") { type(PAGE_UP) }
        pageNumber = TextView(this).apply { gravity = android.view.Gravity.CENTER }
        pages.addView(pageNumber, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        next = button(pages, "下一页") { type(PAGE_DOWN) }
        panel.addView(pages)
        keys = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        panel.addView(keys)
        buildKeys()
        render()
        return panel
    }

    private fun switchMode(target: Mode) {
        // Preedit lives in the keyboard. Discard it without touching the editor selection.
        closeSession()
        shifted = false
        mode = target
        startSession()
        buildKeys()
        render()
    }

    private fun buildKeys() {
        keys.removeAllViews()
        val rows = when {
            numeric -> listOf("123", "456", "789", "+0.-")
            mode == Mode.SYMBOLS -> listOf("1234567890", "，。！？、：；", "@#%&()-", ".,!?:;")
            else -> listOf("qwertyuiop", "asdfghjkl", "zxcvbnm")
        }
        for (letters in rows) {
            val row = LinearLayout(this)
            val englishBottomRow = mode == Mode.ENGLISH && letters == "zxcvbnm"
            if (englishBottomRow) button(row, "Shift") {
                shifted = !shifted
                buildKeys()
            }
            for (letter in letters) {
                val character = if (shifted) letter.uppercaseChar() else letter
                button(row, character.toString()) {
                    type(character.code)
                    if (shifted) {
                        shifted = false
                        buildKeys()
                    }
                }
            }
            if (englishBottomRow) button(row, ".") { type('.'.code) }
            keys.addView(row)
        }
        val actions = LinearLayout(this)
        if (!numeric) {
            if (mode != Mode.CHINESE && composingAllowed) button(actions, "中文") { switchMode(Mode.CHINESE) }
            if (mode != Mode.ENGLISH) button(actions, "英文") { switchMode(Mode.ENGLISH) }
            if (mode != Mode.SYMBOLS) button(actions, "符号") { switchMode(Mode.SYMBOLS) }
            if (mode == Mode.CHINESE) button(actions, "取消") { type(ESCAPE) }
            button(actions, "空格") { type(SPACE) }
        }
        button(actions, "删除") { type(BACKSPACE) }
        enter = button(actions, editorActionLabel()) { type(ENTER) }
        keys.addView(actions)
    }

    private fun editorActionLabel(): String {
        val info = currentInputEditorInfo
        val action = info?.imeOptions ?: EditorInfo.IME_ACTION_NONE
        return if (action and EditorInfo.IME_FLAG_NO_ENTER_ACTION != 0) "回车" else
            when (action and EditorInfo.IME_MASK_ACTION) {
                EditorInfo.IME_ACTION_NEXT -> "下一项"
                EditorInfo.IME_ACTION_DONE -> "完成"
                EditorInfo.IME_ACTION_SEARCH -> "搜索"
                EditorInfo.IME_ACTION_SEND -> "发送"
                EditorInfo.IME_ACTION_GO -> "前往"
                EditorInfo.IME_ACTION_PREVIOUS -> "上一项"
                else -> "回车"
            }
    }

    private fun button(row: LinearLayout, label: String, action: () -> Unit): Button {
        val key = Button(this).apply {
            text = label
            isAllCaps = false
            setPadding(0, 0, 0, 0)
            setOnClickListener { action() }
        }
        row.addView(key, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        return key
    }

    private fun type(code: Int) {
        val connection = currentInputConnection ?: return
        if (mode == Mode.CHINESE && session == 0L) return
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
            ENTER -> {
                if (!sendDefaultEditorAction(true)) sendDownUpKeyEvents(KeyEvent.KEYCODE_ENTER)
            }
            in 0..0xffff -> connection.commitText(code.toChar().toString(), 1)
        }
        render()
    }

    private fun render() {
        if (!::preedit.isInitialized) return
        preedit.text = when {
            session != 0L -> Native.string(session, 0)
            mode == Mode.CHINESE && composingAllowed && loadFailed -> "无法加载词库"
            mode == Mode.CHINESE && composingAllowed -> "正在加载词库…"
            else -> ""
        }
        enter.text = if (session != 0L && preedit.text.isNotEmpty()) "上屏拼音" else editorActionLabel()
        val count = if (session == 0L) 0 else Native.count(session)
        candidates.visibility = if (mode == Mode.CHINESE) View.VISIBLE else View.GONE
        pages.visibility = candidates.visibility
        previous.isEnabled = count > 0 && Native.page(session) > 0
        next.isEnabled = count > 0 && Native.hasNext(session)
        pageNumber.text = if (count > 0) "第 ${Native.page(session) + 1} 页" else ""
        for (index in 0 until candidates.childCount) {
            val button = candidates.getChildAt(index) as Button
            button.text = if (index < count) Native.string(session, 2, index) else ""
            button.contentDescription = "候选 ${index + 1}，${button.text}"
            button.visibility = if (index < count) View.VISIBLE else View.INVISIBLE
        }
    }

    private companion object {
        const val SPACE = 0x110000
        const val BACKSPACE = SPACE + 1
        const val ESCAPE = SPACE + 2
        const val ENTER = SPACE + 3
        const val PAGE_UP = SPACE + 11
        const val PAGE_DOWN = SPACE + 12
        const val SELECT_FIRST = 0x110010
    }
}
