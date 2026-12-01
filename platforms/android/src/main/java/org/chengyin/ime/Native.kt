package org.chengyin.ime

internal object Native {
    init { System.loadLibrary("chengyin_jni") }
    external fun dictionary(assets: android.content.res.AssetManager): Long
    external fun freeDictionary(handle: Long)
    external fun session(dictionary: Long): Long
    external fun freeSession(handle: Long)
    external fun key(handle: Long, code: Int): Int
    external fun page(handle: Long): Int
    external fun hasNext(handle: Long): Boolean
    external fun count(handle: Long): Int
    external fun text(handle: Long, field: Int, index: Int): ByteArray?
    fun string(handle: Long, field: Int, index: Int = 0) =
        text(handle, field, index)?.toString(Charsets.UTF_8).orEmpty()
}
