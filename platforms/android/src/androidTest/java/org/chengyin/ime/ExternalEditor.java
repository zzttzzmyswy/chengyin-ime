package org.chengyin.ime;

import android.app.Activity;
import android.os.Bundle;
import android.text.InputType;
import android.view.inputmethod.EditorInfo;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.TextView;

/** Runs as the test APK's own application, across a real InputConnection. */
public class ExternalEditor extends Activity {
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        LinearLayout layout = new LinearLayout(this);
        layout.setOrientation(LinearLayout.VERTICAL);
        setContentView(layout);
        EditText first = field(layout, "external first", InputType.TYPE_CLASS_TEXT);
        EditText second = field(layout, "external second", InputType.TYPE_CLASS_TEXT);
        EditText password = field(layout, "password", InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_PASSWORD);
        field(layout, "number", InputType.TYPE_CLASS_NUMBER);
        EditText multiline = field(layout, "multiline", InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE);
        multiline.setSingleLine(false);
        multiline.setImeOptions(EditorInfo.IME_ACTION_NONE);
        first.setText("甲乙丙丁");
        first.requestFocus();
        first.setSelection(1, 3);
        first.setImeOptions(EditorInfo.IME_ACTION_NEXT);
        first.setNextFocusForwardId(second.getId());
        second.setImeOptions(EditorInfo.IME_ACTION_DONE);
        TextView status = new TextView(this);
        layout.addView(status);
        int[] nextActions = {0};
        status.setText("next 0");
        first.setOnEditorActionListener((v, action, event) -> {
            if (action == EditorInfo.IME_ACTION_NEXT) {
                status.setText("next " + ++nextActions[0]);
            }
            return false;
        });
        password.addTextChangedListener(new android.text.TextWatcher() {
            public void beforeTextChanged(CharSequence s, int start, int count, int after) {}
            public void onTextChanged(CharSequence s, int start, int before, int count) {
                status.setText("password length " + s.length());
            }
            public void afterTextChanged(android.text.Editable s) {}
        });
        second.setOnEditorActionListener((v, action, event) -> {
            status.setText("action " + action);
            return true;
        });
    }

    private EditText field(LinearLayout layout, String name, int type) {
        EditText field = new EditText(this);
        field.setId(android.view.View.generateViewId());
        field.setContentDescription(name);
        field.setSingleLine();
        field.setInputType(type);
        layout.addView(field);
        return field;
    }
}
