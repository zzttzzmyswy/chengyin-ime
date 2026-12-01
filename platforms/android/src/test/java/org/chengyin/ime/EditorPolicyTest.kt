package org.chengyin.ime

import org.junit.Assert.*
import org.junit.Test

class EditorPolicyTest {
    @Test fun passwordsBypassComposition() {
        listOf(0x81, 0x91, 0xe1, 0x12).forEach { assertFalse(allowsComposition(it)) }
        assertTrue(allowsComposition(1))
    }
}
