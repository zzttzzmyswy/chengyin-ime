// SPDX-License-Identifier: GPL-3.0-or-later
#include <jni.h>
#include <android/asset_manager_jni.h>
#include "chengyin_ime.h"
#define METHOD(name) Java_org_chengyin_ime_Native_##name
#define SESSION ((ChengyinSession *)(intptr_t)handle)

JNIEXPORT jlong JNICALL METHOD(dictionary)(JNIEnv *env, jobject self, jobject assets) {
    (void)self;
    AAssetManager *manager = AAssetManager_fromJava(env, assets);
    if (!manager) return 0;
    AAsset *asset = AAssetManager_open(manager, "daily.mswydict", AASSET_MODE_BUFFER);
    if (!asset) return 0;
    const uint8_t *bytes = AAsset_getBuffer(asset);
    ChengyinDictionary *dict = bytes
        ? chengyin_dictionary_new_binary(bytes, (size_t)AAsset_getLength(asset)) : NULL;
    AAsset_close(asset);
    return (jlong)(intptr_t)dict;
}
JNIEXPORT jlong JNICALL METHOD(session)(JNIEnv *env, jobject self, jlong dict) {
    (void)env; (void)self;
    ChengyinSession *session = chengyin_session_new_with_dictionary((void *)(intptr_t)dict);
    if (session) chengyin_session_configure(session, 5, 0);
    return (jlong)(intptr_t)session;
}
JNIEXPORT void JNICALL METHOD(freeDictionary)(JNIEnv *env, jobject self, jlong dict) {
    (void)env; (void)self;
    chengyin_dictionary_free((void *)(intptr_t)dict);
}
JNIEXPORT void JNICALL METHOD(freeSession)(JNIEnv *env, jobject self, jlong handle) {
    (void)env; (void)self;
    chengyin_session_free(SESSION);
}
JNIEXPORT jint JNICALL METHOD(key)(JNIEnv *env, jobject self, jlong handle, jint key) {
    (void)env; (void)self;
    return chengyin_session_process(SESSION, key, 0);
}
JNIEXPORT jint JNICALL METHOD(count)(JNIEnv *env, jobject self, jlong handle) {
    (void)env; (void)self;
    return chengyin_session_candidate_count(SESSION);
}
JNIEXPORT jbyteArray JNICALL METHOD(text)(JNIEnv *env, jobject self, jlong handle,
                                        jint field, jint index) {
    (void)self;
    uint8_t buf[320];
    int size = chengyin_session_text(SESSION, field, index, buf, sizeof(buf));
    if (size <= 0 || (size_t)size > sizeof(buf)) return NULL;
    jbyteArray result = (*env)->NewByteArray(env, size - 1);
    if (result) (*env)->SetByteArrayRegion(env, result, 0, size - 1, (const jbyte *)buf);
    return result;
}

JNIEXPORT jint JNICALL METHOD(page)(JNIEnv *env, jobject self, jlong handle) {
    (void)env; (void)self;
    return chengyin_session_page(SESSION);
}
JNIEXPORT jboolean JNICALL METHOD(hasNext)(JNIEnv *env, jobject self, jlong handle) {
    (void)env; (void)self;
    return chengyin_session_has_next_page(SESSION) > 0;
}
