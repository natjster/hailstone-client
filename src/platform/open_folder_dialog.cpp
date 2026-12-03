#include "platform/open_folder_dialog.h"

#if defined(_WIN32) || defined(__ANDROID__)
#include <SDL3/SDL_error.h>
#endif
#ifdef __ANDROID__
#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

#include "platform/android_jni.h"
#endif
#ifdef _WIN32
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_video.h>

#include <memory>
#include <string>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>
#endif

namespace hailstone::platform {

#ifdef _WIN32
namespace {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string narrow(const wchar_t* w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

// What became of the dialog: shown (the callback was called), or not made at all (the caller falls back to SDL).
enum class Outcome { Answered, NotMade };

Outcome run_dialog(SDL_DialogFileCallback callback, void* userdata, HWND owner, const std::wstring& start) {
    IFileOpenDialog* dialog = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(FileOpenDialog), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog))))
        return Outcome::NotMade;
    FILEOPENDIALOGOPTIONS options = 0;
    if (FAILED(dialog->GetOptions(&options)) ||
        FAILED(dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST))) {
        dialog->Release();
        return Outcome::NotMade;
    }
    if (!start.empty()) {
        IShellItem* folder = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            dialog->SetFolder(folder);
            folder->Release();
        }
    }
    const HRESULT shown = dialog->Show(owner);
    if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
        dialog->Release();
        const char* none[] = {nullptr};
        callback(userdata, none, -1);
        return Outcome::Answered;
    }
    std::string chosen;
    IShellItem* item = nullptr;
    if (SUCCEEDED(shown) && SUCCEEDED(dialog->GetResult(&item))) {
        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
            chosen = narrow(path);
            CoTaskMemFree(path);
        }
        item->Release();
    }
    dialog->Release();
    if (chosen.empty()) {
        SDL_SetError("the folder dialog failed (0x%08lx)", static_cast<unsigned long>(shown));
        callback(userdata, nullptr, -1);
        return Outcome::Answered;
    }
    const char* list[] = {chosen.c_str(), nullptr};
    callback(userdata, list, -1);
    return Outcome::Answered;
}

// SDL's own dialog, for when the shell's cannot be made: SDL_ShowOpenFolderDialog must be called on the main thread,
// so the worker hands it there (SDL_RunOnMainThread runs it during event processing). The window is looked up again
// by id, as it may be gone by then.
struct Fallback {
    SDL_DialogFileCallback callback;
    void* userdata;
    SDL_WindowID window;
    std::string start;
};

void SDLCALL show_sdl_dialog(void* data) {
    std::unique_ptr<Fallback> f(static_cast<Fallback*>(data));
    SDL_Window* window = f->window ? SDL_GetWindowFromID(f->window) : nullptr;
    SDL_ShowOpenFolderDialog(f->callback, f->userdata, window, f->start.empty() ? nullptr : f->start.c_str(), false);
}

} // namespace
#elif defined(__ANDROID__)
namespace {

struct PendingAndroidDialog {
    SDL_DialogFileCallback callback = nullptr;
    void* userdata = nullptr;
};

std::mutex g_android_dialog_mutex;
std::unordered_map<std::uint64_t, PendingAndroidDialog> g_android_dialogs;
std::atomic<std::uint64_t> g_next_android_dialog_id{1};

bool take_pending_dialog(std::uint64_t id, PendingAndroidDialog& out) {
    std::lock_guard lock(g_android_dialog_mutex);
    auto it = g_android_dialogs.find(id);
    if (it == g_android_dialogs.end()) return false;
    out = it->second;
    g_android_dialogs.erase(it);
    return true;
}

} // namespace
#endif

void show_open_folder_dialog(SDL_DialogFileCallback callback, void* userdata, SDL_Window* window, const char* start) {
#ifdef _WIN32
    HWND owner = nullptr;
    if (window)
        owner = static_cast<HWND>(
            SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    auto fallback = std::make_unique<Fallback>(
        Fallback{callback, userdata, window ? SDL_GetWindowID(window) : 0, start ? start : ""});
    // Its own thread, as SDL does: the dialog is modal and runs its own message loop, and COM wants a
    // single-threaded apartment for it, which the main thread need not be. The callback is called exactly once, on
    // that thread or (after the fallback) wherever SDL calls it; `userdata` is the caller's to keep alive until then
    // (both callers hand over a shared_ptr of their own, so the thread may outlive the window that opened it).
    std::thread([owner, f = std::move(fallback)]() mutable {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const Outcome outcome = run_dialog(f->callback, f->userdata, owner, widen(f->start));
        if (SUCCEEDED(com)) CoUninitialize();
        if (outcome == Outcome::Answered) return;
        if (!SDL_RunOnMainThread(&show_sdl_dialog, f.get(), false)) {
            f->callback(f->userdata, nullptr, -1); // SDL_RunOnMainThread set the error
            return;
        }
        static_cast<void>(f.release()); // show_sdl_dialog owns it now
    }).detach();
#elif defined(__ANDROID__)
    (void)window;
    if (!android_jni::folder_picker_ready()) {
        SDL_SetError("Android folder picker JNI helper is unavailable");
        callback(userdata, nullptr, -1);
        return;
    }
    android_jni::ScopedJniEnv jni;
    if (!jni) {
        SDL_SetError("Android JNI environment is unavailable");
        callback(userdata, nullptr, -1);
        return;
    }
    JNIEnv* env = jni.get();
    android_jni::ScopedLocalFrame frame(env, 16);
    if (!frame.ok()) {
        SDL_SetError("Android JNI local frame allocation failed");
        callback(userdata, nullptr, -1);
        return;
    }
    const std::uint64_t id = g_next_android_dialog_id.fetch_add(1, std::memory_order_relaxed);
    {
        std::lock_guard lock(g_android_dialog_mutex);
        g_android_dialogs.emplace(id, PendingAndroidDialog{callback, userdata});
    }
    jstring j_start = (start && *start) ? android_jni::utf8_to_jstring(env, start) : nullptr;
    const auto& ac = android_jni::activity_classes();
    const jboolean started = env->CallStaticBooleanMethod(ac.cls, ac.open_folder_picker, static_cast<jlong>(id), j_start);
    if (env->ExceptionCheck()) {
        const std::string ex = android_jni::take_java_exception(env);
        PendingAndroidDialog pending;
        if (take_pending_dialog(id, pending)) {
            SDL_SetError("%s", ex.c_str());
            pending.callback(pending.userdata, nullptr, -1);
        }
        return;
    }
    if (started != JNI_TRUE) {
        PendingAndroidDialog pending;
        if (take_pending_dialog(id, pending)) {
            SDL_SetError("Could not launch Android folder picker activity");
            pending.callback(pending.userdata, nullptr, -1);
        }
    }
#else
    SDL_ShowOpenFolderDialog(callback, userdata, window, start, false);
#endif
}

} // namespace hailstone::platform

#ifdef __ANDROID__
extern "C" JNIEXPORT __attribute__((visibility("default"), used)) void JNICALL
Java_org_projecthailstone_hailstone_MainActivity_nativeOnFolderDialogResult(JNIEnv* env, jclass, jlong request_id,
                                                                            jstring path, jstring error) {
    hailstone::platform::PendingAndroidDialog pending;
    if (!hailstone::platform::take_pending_dialog(static_cast<std::uint64_t>(request_id), pending) || !pending.callback) {
        return;
    }
    if (path) {
        const std::string chosen = hailstone::platform::android_jni::jstring_to_utf8(env, path);
        const char* list[] = {chosen.c_str(), nullptr};
        pending.callback(pending.userdata, list, -1);
    } else if (error) {
        const std::string msg = hailstone::platform::android_jni::jstring_to_utf8(env, error);
        SDL_SetError("%s", msg.c_str());
        pending.callback(pending.userdata, nullptr, -1);
    } else {
        const char* none[] = {nullptr};
        pending.callback(pending.userdata, none, -1);
    }
}
#endif
