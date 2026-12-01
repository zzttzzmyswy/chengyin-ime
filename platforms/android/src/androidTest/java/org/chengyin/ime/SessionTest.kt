package org.chengyin.ime

import android.test.InstrumentationTestCase

class SessionTest : InstrumentationTestCase() {
    fun testSessionOwnsDictionaryAndReturnsChinese() {
        val dictionary = Native.dictionary(instrumentation.targetContext.assets)
        assertTrue(dictionary != 0L)
        val session = Native.session(dictionary)
        Native.freeDictionary(dictionary)
        assertTrue(session != 0L)
        try {
            "nihao".forEach { Native.key(session, it.code) }
            val candidates = (0 until Native.count(session)).map { Native.string(session, 2, it) }
            val index = candidates.indexOf("你好")
            assertTrue(index >= 0)
            Native.key(session, 0x110010 + index)
            assertEquals("你好", Native.string(session, 1))
        } finally {
            Native.freeSession(session)
        }
    }
}
