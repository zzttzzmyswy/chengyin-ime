package org.chengyin.ime

import android.app.Activity
import android.os.Bundle
import android.widget.EditText
import android.widget.LinearLayout

class EditorFixture : Activity() {
    override fun onCreate(state: Bundle?) {
        super.onCreate(state)
        setContentView(LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            for (name in listOf("first", "second")) addView(EditText(context).apply {
                contentDescription = name
                setSingleLine()
            })
        })
    }
}
