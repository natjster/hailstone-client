#pragma once

#ifdef __ANDROID__

#include <jni.h>
#include <string>
#include <string_view>

namespace hailstone::platform::android_jni {

// Attaches the current thread to the JVM if needed and detaches it on scope exit when attached here.
class ScopedJniEnv {
public:
    ScopedJniEnv();
    ~ScopedJniEnv();
    ScopedJniEnv(const ScopedJniEnv&) = delete;
    ScopedJniEnv& operator=(const ScopedJniEnv&) = delete;

    JNIEnv* get() const { return env_; }
    explicit operator bool() const { return env_ != nullptr; }

private:
    JNIEnv* env_ = nullptr;
    bool attached_ = false;
};

// Pushes a JNI local reference frame and pops it on scope exit to guarantee zero local ref leaks.
class ScopedLocalFrame {
public:
    ScopedLocalFrame(JNIEnv* env, jint capacity = 32);
    ~ScopedLocalFrame();
    ScopedLocalFrame(const ScopedLocalFrame&) = delete;
    ScopedLocalFrame& operator=(const ScopedLocalFrame&) = delete;

    bool ok() const { return pushed_; }

private:
    JNIEnv* env_ = nullptr;
    bool pushed_ = false;
};

struct HttpClasses {
    jclass session_cls = nullptr;
    jmethodID session_ctor = nullptr;
    jmethodID session_open = nullptr;
    jmethodID session_read = nullptr;
    jmethodID session_cancel = nullptr;
    jmethodID session_close = nullptr;
    jmethodID session_status = nullptr;
    jmethodID session_final_url = nullptr;
    jmethodID session_content_length = nullptr;
    jmethodID session_error = nullptr;
};

struct CredentialsClasses {
    jclass cls = nullptr;
    jmethodID is_available = nullptr;
    jmethodID load = nullptr;
    jmethodID save = nullptr;
    jmethodID erase = nullptr;
};

struct ActivityClasses {
    jclass cls = nullptr;
    jmethodID open_folder_picker = nullptr;
    jmethodID acquire_patch_wake_lock = nullptr;
    jmethodID release_patch_wake_lock = nullptr;
};

// Cached global class/method handles populated in JNI_OnLoad (on the app ClassLoader thread).
const HttpClasses& http_classes();
const CredentialsClasses& credentials_classes();
const ActivityClasses& activity_classes();

bool http_ready();
bool credentials_ready();
bool folder_picker_ready();

// Returns a local reference to the Android Context/Activity (caller deletes or uses ScopedLocalFrame).
jobject get_android_activity(JNIEnv* env);

// Helpers for UTF-8 conversion and Java exception clearing.
jstring utf8_to_jstring(JNIEnv* env, std::string_view text);
std::string jstring_to_utf8(JNIEnv* env, jstring value);
jbyteArray bytes_to_jbytearray(JNIEnv* env, std::string_view bytes);
std::string jbytearray_to_bytes(JNIEnv* env, jbyteArray array);
std::string take_java_exception(JNIEnv* env);

} // namespace hailstone::platform::android_jni

#endif
