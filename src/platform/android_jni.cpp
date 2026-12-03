#include "platform/android_jni.h"

#ifdef __ANDROID__

#include <atomic>
#include <cstring>
#include <mutex>

#include <SDL3/SDL_system.h>
#include <android/log.h>

namespace hailstone::platform::android_jni {

namespace {

std::atomic<JavaVM*> g_vm{nullptr};
HttpClasses g_http{};
CredentialsClasses g_credentials{};
ActivityClasses g_activity{};
SelfUpdaterClasses g_self_updater{};
std::mutex g_self_update_cb_mu;
hailstone::platform::SelfUpdateInstallCallback g_self_update_cb = nullptr;

jclass find_global_class(JNIEnv* env, const char* name) {
    jclass local = env->FindClass(name);
    if (!local) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return nullptr;
    }
    jclass global = static_cast<jclass>(env->NewGlobalRef(local));
    env->DeleteLocalRef(local);
    return global;
}

jmethodID find_method(JNIEnv* env, jclass cls, const char* name, const char* sig, bool is_static) {
    if (!cls) return nullptr;
    jmethodID mid = is_static ? env->GetStaticMethodID(cls, name, sig) : env->GetMethodID(cls, name, sig);
    if (!mid && env->ExceptionCheck()) env->ExceptionClear();
    return mid;
}

void cache_classes(JNIEnv* env) {
    // AndroidHttp$Session
    if (jclass cls = find_global_class(env, "org/projecthailstone/hailstone/AndroidHttp$Session")) {
        g_http.session_cls = cls;
        g_http.session_ctor = find_method(env, cls, "<init>", "()V", false);
        g_http.session_open = find_method(env, cls, "open", "(Ljava/lang/String;Ljava/lang/String;II)Z", false);
        g_http.session_read = find_method(env, cls, "read", "([B)I", false);
        g_http.session_cancel = find_method(env, cls, "cancel", "()V", false);
        g_http.session_close = find_method(env, cls, "close", "()V", false);
        g_http.session_status = find_method(env, cls, "getStatus", "()I", false);
        g_http.session_final_url = find_method(env, cls, "getFinalUrl", "()Ljava/lang/String;", false);
        g_http.session_content_length = find_method(env, cls, "getContentLength", "()J", false);
        g_http.session_error = find_method(env, cls, "getError", "()Ljava/lang/String;", false);
    }

    // AndroidCredentials (optional until compiled into APK)
    if (jclass cls = find_global_class(env, "org/projecthailstone/hailstone/AndroidCredentials")) {
        g_credentials.cls = cls;
        g_credentials.is_available = find_method(env, cls, "isAvailable", "(Landroid/content/Context;)Z", true);
        g_credentials.load = find_method(env, cls, "load", "(Landroid/content/Context;[B[B)[Ljava/lang/Object;", true);
        g_credentials.save = find_method(env, cls, "save", "(Landroid/content/Context;[B[B[B)Ljava/lang/String;", true);
        g_credentials.erase = find_method(env, cls, "erase", "(Landroid/content/Context;[B[B)Ljava/lang/String;", true);
    }

    // MainActivity SAF folder picker & patch wakelock hooks (optional until compiled into APK)
    if (jclass cls = find_global_class(env, "org/projecthailstone/hailstone/MainActivity")) {
        g_activity.cls = cls;
        g_activity.open_folder_picker = find_method(env, cls, "openFolderPicker", "(JLjava/lang/String;)Z", true);
        g_activity.acquire_patch_wake_lock = find_method(env, cls, "acquirePatchWakeLock", "()V", true);
        g_activity.release_patch_wake_lock = find_method(env, cls, "releasePatchWakeLock", "()V", true);
    }

    // AndroidSelfUpdater (optional until compiled into APK)
    if (jclass cls = find_global_class(env, "org/projecthailstone/hailstone/AndroidSelfUpdater")) {
        g_self_updater.cls = cls;
        g_self_updater.get_installed_version_code =
            find_method(env, cls, "getInstalledVersionCode", "(Landroid/content/Context;)J", true);
        g_self_updater.get_installed_version_name =
            find_method(env, cls, "getInstalledVersionName", "(Landroid/content/Context;)Ljava/lang/String;", true);
        g_self_updater.get_default_update_repo =
            find_method(env, cls, "getDefaultUpdateRepo", "()Ljava/lang/String;", true);
        g_self_updater.get_update_cache_dir =
            find_method(env, cls, "getUpdateCacheDir", "(Landroid/content/Context;)Ljava/lang/String;", true);
        g_self_updater.cleanup_update_cache =
            find_method(env, cls, "cleanupUpdateCache", "(Landroid/content/Context;)V", true);
        g_self_updater.install_apk =
            find_method(env, cls, "installApk", "(Landroid/content/Context;Ljava/lang/String;)I", true);
    }

    __android_log_print(ANDROID_LOG_INFO, "HailstoneJNI",
                        "JNI_OnLoad cached: http=%d credentials=%d folder_picker=%d self_updater=%d",
                        http_ready() ? 1 : 0, credentials_ready() ? 1 : 0, folder_picker_ready() ? 1 : 0,
                        self_updater_ready() ? 1 : 0);
}

} // namespace

ScopedJniEnv::ScopedJniEnv() {
    JavaVM* vm = g_vm.load(std::memory_order_acquire);
    if (!vm) {
        if (auto* sdl_env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv())) {
            if (sdl_env->GetJavaVM(&vm) == JNI_OK && vm) {
                g_vm.store(vm, std::memory_order_release);
            }
        }
    }
    if (!vm) return;

    void* raw = nullptr;
    const jint rc = vm->GetEnv(&raw, JNI_VERSION_1_6);
    if (rc == JNI_OK) {
        env_ = static_cast<JNIEnv*>(raw);
    } else if (rc == JNI_EDETACHED) {
        JNIEnv* attached = nullptr;
        if (vm->AttachCurrentThread(&attached, nullptr) == JNI_OK && attached) {
            env_ = attached;
            attached_ = true;
        }
    }
}

ScopedJniEnv::~ScopedJniEnv() {
    if (attached_) {
        if (JavaVM* vm = g_vm.load(std::memory_order_acquire)) {
            vm->DetachCurrentThread();
        }
    }
}

ScopedLocalFrame::ScopedLocalFrame(JNIEnv* env, jint capacity) : env_(env) {
    if (env_ && env_->PushLocalFrame(capacity) == JNI_OK) {
        pushed_ = true;
    }
}

ScopedLocalFrame::~ScopedLocalFrame() {
    if (pushed_ && env_) {
        env_->PopLocalFrame(nullptr);
    }
}

const HttpClasses& http_classes() { return g_http; }
const CredentialsClasses& credentials_classes() { return g_credentials; }
const ActivityClasses& activity_classes() { return g_activity; }
const SelfUpdaterClasses& self_updater_classes() { return g_self_updater; }

bool http_ready() {
    return g_http.session_cls && g_http.session_ctor && g_http.session_open && g_http.session_read &&
           g_http.session_cancel && g_http.session_close && g_http.session_status && g_http.session_final_url &&
           g_http.session_content_length && g_http.session_error;
}

bool credentials_ready() {
    return g_credentials.cls && g_credentials.is_available && g_credentials.load && g_credentials.save &&
           g_credentials.erase;
}

bool folder_picker_ready() { return g_activity.cls && g_activity.open_folder_picker; }

bool self_updater_ready() {
    return g_self_updater.cls && g_self_updater.get_installed_version_code &&
           g_self_updater.get_installed_version_name && g_self_updater.get_default_update_repo &&
           g_self_updater.get_update_cache_dir && g_self_updater.cleanup_update_cache &&
           g_self_updater.install_apk;
}

jobject get_android_activity(JNIEnv* env) {
    if (!env) return nullptr;
    return static_cast<jobject>(SDL_GetAndroidActivity());
}

jstring utf8_to_jstring(JNIEnv* env, std::string_view text) {
    if (!env) return nullptr;
    std::string copy(text);
    return env->NewStringUTF(copy.c_str());
}

std::string jstring_to_utf8(JNIEnv* env, jstring value) {
    if (!env || !value) return {};
    const char* chars = env->GetStringUTFChars(value, nullptr);
    if (!chars) return {};
    std::string out(chars);
    env->ReleaseStringUTFChars(value, chars);
    return out;
}

jbyteArray bytes_to_jbytearray(JNIEnv* env, std::string_view bytes) {
    if (!env) return nullptr;
    const jsize len = static_cast<jsize>(bytes.size());
    jbyteArray arr = env->NewByteArray(len);
    if (!arr) return nullptr;
    if (len > 0) {
        env->SetByteArrayRegion(arr, 0, len, reinterpret_cast<const jbyte*>(bytes.data()));
    }
    return arr;
}

std::string jbytearray_to_bytes(JNIEnv* env, jbyteArray array) {
    if (!env || !array) return {};
    const jsize len = env->GetArrayLength(array);
    if (len <= 0) return {};
    std::string out(static_cast<std::size_t>(len), '\0');
    env->GetByteArrayRegion(array, 0, len, reinterpret_cast<jbyte*>(out.data()));
    return out;
}

std::string take_java_exception(JNIEnv* env) {
    if (!env || !env->ExceptionCheck()) return {};
    jthrowable ex = env->ExceptionOccurred();
    env->ExceptionClear();
    if (!ex) return "Java exception";
    std::string msg = "Java exception";
    if (jclass cls = env->GetObjectClass(ex)) {
        if (jmethodID to_str = env->GetMethodID(cls, "toString", "()Ljava/lang/String;")) {
            if (auto str = static_cast<jstring>(env->CallObjectMethod(ex, to_str))) {
                if (!env->ExceptionCheck()) {
                    msg = jstring_to_utf8(env, str);
                } else {
                    env->ExceptionClear();
                }
                env->DeleteLocalRef(str);
            }
        }
        env->DeleteLocalRef(cls);
    }
    env->DeleteLocalRef(ex);
    return msg;
}

} // namespace hailstone::platform::android_jni

namespace hailstone::platform {

void acquire_patch_wake_lock() {
    android_jni::ScopedJniEnv jni;
    const auto& act = android_jni::activity_classes();
    if (!jni || !act.cls || !act.acquire_patch_wake_lock) return;
    jni.get()->CallStaticVoidMethod(act.cls, act.acquire_patch_wake_lock);
    if (jni.get()->ExceptionCheck()) jni.get()->ExceptionClear();
}

void release_patch_wake_lock() {
    android_jni::ScopedJniEnv jni;
    const auto& act = android_jni::activity_classes();
    if (!jni || !act.cls || !act.release_patch_wake_lock) return;
    jni.get()->CallStaticVoidMethod(act.cls, act.release_patch_wake_lock);
    if (jni.get()->ExceptionCheck()) jni.get()->ExceptionClear();
}

void set_android_self_update_install_callback(SelfUpdateInstallCallback cb) {
    std::lock_guard<std::mutex> lock(android_jni::g_self_update_cb_mu);
    android_jni::g_self_update_cb = cb;
}

std::int64_t android_installed_version_code() {
    android_jni::ScopedJniEnv jni;
    const auto& su = android_jni::self_updater_classes();
    if (!jni || !su.cls || !su.get_installed_version_code) return 0;
    android_jni::ScopedLocalFrame frame(jni.get(), 8);
    jobject ctx = android_jni::get_android_activity(jni.get());
    if (!ctx) return 0;
    jlong code = jni.get()->CallStaticLongMethod(su.cls, su.get_installed_version_code, ctx);
    if (jni.get()->ExceptionCheck()) {
        jni.get()->ExceptionClear();
        return 0;
    }
    return static_cast<std::int64_t>(code);
}

std::string android_installed_version_name() {
    android_jni::ScopedJniEnv jni;
    const auto& su = android_jni::self_updater_classes();
    if (!jni || !su.cls || !su.get_installed_version_name) return {};
    android_jni::ScopedLocalFrame frame(jni.get(), 8);
    jobject ctx = android_jni::get_android_activity(jni.get());
    if (!ctx) return {};
    auto str = static_cast<jstring>(jni.get()->CallStaticObjectMethod(su.cls, su.get_installed_version_name, ctx));
    if (jni.get()->ExceptionCheck()) {
        jni.get()->ExceptionClear();
        return {};
    }
    return android_jni::jstring_to_utf8(jni.get(), str);
}

std::string android_default_update_repo() {
    android_jni::ScopedJniEnv jni;
    const auto& su = android_jni::self_updater_classes();
    if (!jni || !su.cls || !su.get_default_update_repo) return {};
    android_jni::ScopedLocalFrame frame(jni.get(), 8);
    auto str = static_cast<jstring>(jni.get()->CallStaticObjectMethod(su.cls, su.get_default_update_repo));
    if (jni.get()->ExceptionCheck()) {
        jni.get()->ExceptionClear();
        return {};
    }
    return android_jni::jstring_to_utf8(jni.get(), str);
}

std::string android_update_cache_dir() {
    android_jni::ScopedJniEnv jni;
    const auto& su = android_jni::self_updater_classes();
    if (!jni || !su.cls || !su.get_update_cache_dir) return {};
    android_jni::ScopedLocalFrame frame(jni.get(), 8);
    jobject ctx = android_jni::get_android_activity(jni.get());
    if (!ctx) return {};
    auto str = static_cast<jstring>(jni.get()->CallStaticObjectMethod(su.cls, su.get_update_cache_dir, ctx));
    if (jni.get()->ExceptionCheck()) {
        jni.get()->ExceptionClear();
        return {};
    }
    return android_jni::jstring_to_utf8(jni.get(), str);
}

void android_cleanup_update_cache() {
    android_jni::ScopedJniEnv jni;
    const auto& su = android_jni::self_updater_classes();
    if (!jni || !su.cls || !su.cleanup_update_cache) return;
    android_jni::ScopedLocalFrame frame(jni.get(), 8);
    jobject ctx = android_jni::get_android_activity(jni.get());
    if (!ctx) return;
    jni.get()->CallStaticVoidMethod(su.cls, su.cleanup_update_cache, ctx);
    if (jni.get()->ExceptionCheck()) jni.get()->ExceptionClear();
}

int android_install_apk(std::string_view apk_path) {
    android_jni::ScopedJniEnv jni;
    const auto& su = android_jni::self_updater_classes();
    if (!jni || !su.cls || !su.install_apk) return -1;
    android_jni::ScopedLocalFrame frame(jni.get(), 8);
    jobject ctx = android_jni::get_android_activity(jni.get());
    jstring jpath = android_jni::utf8_to_jstring(jni.get(), apk_path);
    if (!ctx || !jpath) return -1;
    jint rc = jni.get()->CallStaticIntMethod(su.cls, su.install_apk, ctx, jpath);
    if (jni.get()->ExceptionCheck()) {
        jni.get()->ExceptionClear();
        return -1;
    }
    return static_cast<int>(rc);
}

} // namespace hailstone::platform

extern "C" JNIEXPORT void JNICALL
Java_org_projecthailstone_hailstone_AndroidSelfUpdater_nativeOnSelfUpdateInstallResult(
    JNIEnv* env, jclass, jint status, jstring message) {
    std::string msg = hailstone::platform::android_jni::jstring_to_utf8(env, message);
    hailstone::platform::SelfUpdateInstallCallback cb = nullptr;
    {
        std::lock_guard<std::mutex> lock(hailstone::platform::android_jni::g_self_update_cb_mu);
        cb = hailstone::platform::android_jni::g_self_update_cb;
    }
    if (cb) {
        cb(static_cast<int>(status), msg);
    }
}

extern "C" JNIEXPORT __attribute__((visibility("default"))) jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    if (!vm) return JNI_ERR;
    hailstone::platform::android_jni::g_vm.store(vm, std::memory_order_release);
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        return JNI_ERR;
    }
    hailstone::platform::android_jni::cache_classes(env);
    return JNI_VERSION_1_6;
}

#endif
