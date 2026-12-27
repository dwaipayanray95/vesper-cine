#pragma once
// Host stand-in for the NDK's <jni.h>: only what native_bridge.cpp uses.
// Types and member signatures copied from the standard JNI header (C++ JNIEnv_).
#include <cstdint>
typedef int jint; typedef void* jobject; struct JNIEnv_; typedef JNIEnv_ JNIEnv;
typedef int64_t jlong;
typedef float jfloat;
typedef double jdouble;
typedef uint8_t jboolean;
typedef jint jsize;
typedef jobject jstring;
typedef jobject jarray;
typedef jarray jlongArray;
#define JNI_FALSE 0
#define JNI_TRUE 1
#define JNIEXPORT __attribute__((visibility("default")))
#define JNICALL
struct JNIEnv_ {
    jsize GetArrayLength(jarray array);
    void SetLongArrayRegion(jlongArray array, jsize start, jsize len, const jlong* buf);
    jobject NewDirectByteBuffer(void* address, jlong capacity);
    const char* GetStringUTFChars(jstring string, jboolean* isCopy);
    void ReleaseStringUTFChars(jstring string, const char* utf);
};
