#pragma once

#include <cstdint>

typedef int32_t jint;
typedef int64_t jlong;
typedef uint8_t jboolean;
typedef int32_t jsize;
typedef signed char jbyte;
typedef void* jobject;
typedef void* jclass;
typedef void* jstring;
typedef void* jbyteArray;
typedef void* jlongArray;
typedef void* jfieldID;
typedef void* jmethodID;

struct JNIEnv {
    jclass FindClass(const char*) { return nullptr; }
    jfieldID GetStaticFieldID(jclass, const char*, const char*) { return nullptr; }
    jmethodID GetStaticMethodID(jclass, const char*, const char*) { return nullptr; }
    jobject GetStaticObjectField(jclass, jfieldID) { return nullptr; }
    jobject CallStaticObjectMethod(jclass, jmethodID, ...) { return nullptr; }
    bool ExceptionCheck() { return false; }
    void ExceptionClear() {}
};
