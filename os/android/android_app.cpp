// LAF OS Library
// Copyright (C) 2026  Igara Studio S.A.
//
// This file is released under the terms of the MIT license.
// Read LICENSE.txt for more information.

#ifdef HAVE_CONFIG_H
  #include "config.h"
#endif

#include "os/android/android_app.h"

#include "base/string.h"

#include "base/launcher.h"
#include "os/android/system.h"
#include "os/android/window.h"
#include "os/event.h"
#include "os/event_queue.h"
#include "os/mobile.h"

#include <android/configuration.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>
#include <jni.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <unistd.h>
#include <mutex>

#define LOG_TAG "aseprite"
#define ALOG(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace os {

namespace {

std::atomic<android_app*> g_app(nullptr);
ANativeWindow* g_nativeWindow = nullptr;
std::atomic<bool> g_destroyRequested(false);
int g_dpi = 160;

std::mutex g_pendingFilesMutex;
std::vector<std::string> g_pendingFiles;

std::mutex g_pickerMutex;
bool g_pickerPending = false;
bool g_pickerReady = false;
std::vector<std::string> g_pickerPaths;

std::string from_java_string(JNIEnv* env, jstring text)
{
  if (!text)
    return {};
  const jchar* chars = env->GetStringChars(text, nullptr);
  if (!chars)
    return {};
  std::string result;
  const jsize size = env->GetStringLength(text);
  for (jsize i = 0; i < size; ++i) {
    uint32_t cp = chars[i];
    if (cp >= 0xd800 && cp <= 0xdbff && i + 1 < size &&
        chars[i + 1] >= 0xdc00 && chars[i + 1] <= 0xdfff) {
      cp = 0x10000 + ((cp - 0xd800) << 10) + (chars[++i] - 0xdc00);
    }
    else if (cp >= 0xd800 && cp <= 0xdfff) {
      cp = 0xfffd;
    }
    result += base::codepoint_to_utf8(cp);
  }
  env->ReleaseStringChars(text, chars);
  return result;
}

jstring to_java_string(JNIEnv* env, const std::string& text)
{
  std::vector<jchar> chars;
  for (uint32_t cp : base::from_utf8(text)) {
    if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
      cp = 0xfffd;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      chars.push_back(jchar(0xd800 + (cp >> 10)));
      chars.push_back(jchar(0xdc00 + (cp & 0x3ff)));
    }
    else {
      chars.push_back(jchar(cp));
    }
  }
  return env->NewString(chars.data(), jsize(chars.size()));
}


void update_configuration(android_app* app)
{
  if (app->config) {
    const int density = AConfiguration_getDensity(app->config);
    if (density > 0 && density != ACONFIGURATION_DENSITY_NONE &&
        density != ACONFIGURATION_DENSITY_ANY) {
      g_dpi = density;
    }
  }
}

void queue_simple_event(Event::Type type)
{
  Event ev;
  ev.setType(type);
  if (WindowAndroid* window = WindowAndroid::instance())
    window->queueEvent(ev);
  else
    EventQueue::instance()->queueEvent(ev);
}

void handle_cmd(android_app* app, int32_t cmd)
{
  WindowAndroid* window = WindowAndroid::instance();
  switch (cmd) {
    case APP_CMD_INIT_WINDOW:
      g_nativeWindow = app->window;
      if (window)
        window->onNativeWindowChanged(g_nativeWindow);
      break;

    case APP_CMD_TERM_WINDOW:
      g_nativeWindow = nullptr;
      if (window)
        window->onNativeWindowChanged(nullptr);
      break;

    case APP_CMD_WINDOW_RESIZED:
    case APP_CMD_CONTENT_RECT_CHANGED:
      if (window)
        window->checkSize();
      break;

    case APP_CMD_CONFIG_CHANGED:
      update_configuration(app);
      if (window)
        window->checkSize();
      break;

    case APP_CMD_WINDOW_REDRAW_NEEDED:
      if (window)
        window->redrawAll();
      break;

    case APP_CMD_GAINED_FOCUS: queue_simple_event(Event::WindowEnter); break;

    case APP_CMD_LOST_FOCUS:
      if (window)
        window->releaseAllKeys();
      queue_simple_event(Event::WindowLeave);
      break;

    case APP_CMD_PAUSE:
      if (window)
        window->releaseAllKeys();
      call_app_pause_handler();
      break;

    case APP_CMD_DESTROY:
      call_app_pause_handler();
      g_destroyRequested = true;
      break;
  }
}

int32_t handle_input(android_app* app, AInputEvent* event)
{
  if (WindowAndroid* window = WindowAndroid::instance())
    return window->handleInputEvent(event);
  return 0;
}

jobject activity_object()
{
  android_app* app = g_app.load();
  return (app && app->activity ? app->activity->clazz : nullptr);
}

class JniScope {
public:
  explicit JniScope(JavaVM* vm) : m_vm(vm)
  {
    const jint state = vm->GetEnv(reinterpret_cast<void**>(&m_env), JNI_VERSION_1_6);
    m_detached = state == JNI_EDETACHED;
    if (state != JNI_OK && !m_detached)
      return;
    if (m_detached && vm->AttachCurrentThread(&m_env, nullptr) != JNI_OK) {
      m_env = nullptr;
      return;
    }
    m_attached = m_detached;
    if (m_env && m_env->PushLocalFrame(32) == JNI_OK)
      m_frame = true;
    else if (m_env)
      m_env->ExceptionClear();
  }

  ~JniScope()
  {
    if (m_frame)
      m_env->PopLocalFrame(nullptr);
    if (m_attached)
      m_vm->DetachCurrentThread();
  }

  JNIEnv* env() const { return m_frame ? m_env : nullptr; }

private:
  JavaVM* m_vm;
  JNIEnv* m_env = nullptr;
  bool m_detached = false;
  bool m_attached = false;
  bool m_frame = false;
};

// Calls a method of the Java AsepriteActivity instance
template<typename Func>
bool with_activity_method(const char* name, const char* sig, Func&& func)
{
  android_app* app = g_app.load();
  if (!app || !activity_object())
    return false;

  JniScope scope(app->activity->vm);
  JNIEnv* env = scope.env();
  if (!env)
    return false;

  bool success = false;
  jclass cls = env->GetObjectClass(activity_object());
  if (cls) {
    jmethodID method = env->GetMethodID(cls, name, sig);
    if (method) {
      func(env, activity_object(), method);
      success = true;
    }
    env->DeleteLocalRef(cls);
  }
  if (env->ExceptionCheck()) {
    env->ExceptionDescribe();
    env->ExceptionClear();
    success = false;
  }
  return success;
}

void flush_pending_files()
{
  WindowAndroid* window = WindowAndroid::instance();
  if (!window)
    return;

  std::vector<std::string> files;
  {
    std::lock_guard lock(g_pendingFilesMutex);
    if (g_pendingFiles.empty())
      return;
    files.swap(g_pendingFiles);
  }

  Event ev;
  ev.setType(Event::DropFiles);
  ev.setFiles(base::paths(files.begin(), files.end()));
  window->queueEvent(ev);
}

} // anonymous namespace

android_app* android_get_app()
{
  return g_app.load();
}

void android_set_app(android_app* app)
{
  g_app = app;
  app->onAppCmd = handle_cmd;
  app->onInputEvent = handle_input;

  update_configuration(app);

  base::launcher::set_open_file_handler(
    [](const std::string& file) -> bool { return android_open_url(file); });
}

ANativeWindow* android_native_window()
{
  return g_nativeWindow;
}

void android_process_events(int timeoutMs)
{
  android_app* app = g_app.load();
  if (!app)
    return;

  int timeout = timeoutMs;
  while (true) {
    int events = 0;
    android_poll_source* source = nullptr;
    const int id = ALooper_pollOnce(timeout, nullptr, &events, (void**)&source);
    if (id == ALOOPER_POLL_TIMEOUT || id == ALOOPER_POLL_ERROR || id == ALOOPER_POLL_WAKE)
      break;
    if (id >= 0 && source)
      source->process(app, source);

    // Don't wait for more events after receiving the first one
    timeout = 0;

    if (app->destroyRequested)
      g_destroyRequested = true;
  }

  // The activity is being destroyed (e.g. the system is closing the
  // app), we cannot restart the app state in the same process.
  if (g_destroyRequested && g_nativeWindow == nullptr && WindowAndroid::instance()) {
    __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "Activity destroyed, exiting");
    // Don't call static destructors (some objects could be in use
    // by background threads)
    _exit(0);
  }

  flush_pending_files();
}

bool android_is_destroy_requested()
{
  android_app* app = g_app.load();
  return g_destroyRequested || (app && app->destroyRequested);
}

int android_screen_dpi()
{
  return g_dpi;
}

int default_screen_scale()
{
  int scale = std::clamp((g_dpi + 80) / 160, 1, 4);
  if (g_nativeWindow) {
    const int w = ANativeWindow_getWidth(g_nativeWindow);
    const int h = ANativeWindow_getHeight(g_nativeWindow);
    const int minSide = std::min(w, h);
    // Keep at least 400 pixels of UI space in the smallest side
    while (scale > 1 && minSide / scale < 400)
      --scale;
  }
  return scale;
}

void show_soft_keyboard(bool state)
{
  with_activity_method("showSoftKeyboard", "(Z)V", [state](JNIEnv* env, jobject obj, jmethodID m) {
    env->CallVoidMethod(obj, m, (jboolean)state);
  });
}

int android_get_unicode_char(int keyCode, int metaState)
{
  int result = 0;
  with_activity_method("getUnicodeChar", "(II)I", [&](JNIEnv* env, jobject obj, jmethodID m) {
    result = env->CallIntMethod(obj, m, (jint)keyCode, (jint)metaState);
  });
  return result;
}

void android_haptic_feedback()
{
  with_activity_method("hapticFeedback", "()V", [](JNIEnv* env, jobject obj, jmethodID m) {
    env->CallVoidMethod(obj, m);
  });
}

bool android_open_url(const std::string& url)
{
  bool result = false;
  with_activity_method("openUrl", "(Ljava/lang/String;)Z", [&](JNIEnv* env, jobject obj, jmethodID m) {
    jstring jurl = to_java_string(env, url);
    result = env->CallBooleanMethod(obj, m, jurl);
    env->DeleteLocalRef(jurl);
  });
  return result;
}

bool set_clipboard_text(const std::string& text)
{
  bool result = false;
  with_activity_method("setClipboardText",
                       "(Ljava/lang/String;)Z",
                       [&](JNIEnv* env, jobject obj, jmethodID m) {
                         jstring jtext = to_java_string(env, text);
                         result = env->CallBooleanMethod(obj, m, jtext);
                         env->DeleteLocalRef(jtext);
                       });
  return result;
}

bool get_clipboard_text(std::string& text)
{
  bool result = false;
  with_activity_method("getClipboardText",
                       "()Ljava/lang/String;",
                       [&](JNIEnv* env, jobject obj, jmethodID m) {
                         auto jtext = (jstring)env->CallObjectMethod(obj, m);
                         if (jtext) {
                           text = from_java_string(env, jtext);
                           result = true;
                           env->DeleteLocalRef(jtext);
                         }
                       });
  return result;
}

bool android_show_document_picker(int type,
                                  const std::string& suggestedName,
                                  const std::string& mimeType,
                                  std::vector<std::string>& paths)
{
  {
    std::lock_guard lock(g_pickerMutex);
    if (g_pickerPending)
      return false;
    g_pickerPending = true;
    g_pickerReady = false;
    g_pickerPaths.clear();
  }
  const bool shown = with_activity_method(
    "showDocumentPicker", "(ILjava/lang/String;Ljava/lang/String;)V",
    [&](JNIEnv* env, jobject obj, jmethodID method) {
      jstring name = to_java_string(env, suggestedName);
      jstring mime = to_java_string(env, mimeType);
      env->CallVoidMethod(obj, method, jint(type), name, mime);
      env->DeleteLocalRef(name);
      env->DeleteLocalRef(mime);
    });
  if (!shown) {
    std::lock_guard lock(g_pickerMutex);
    g_pickerPending = false;
    return false;
  }

  while (!android_is_destroy_requested()) {
    {
      std::lock_guard lock(g_pickerMutex);
      if (g_pickerReady) {
        paths.swap(g_pickerPaths);
        g_pickerPending = false;
        g_pickerReady = false;
        return true;
      }
    }
    // The document UI pauses NativeActivity; continue acknowledging its commands.
    android_process_events(50);
  }
  std::lock_guard lock(g_pickerMutex);
  g_pickerPending = false;
  return false;
}

bool android_commit_document(const std::string& path)
{
  bool result = false;
  const bool called = with_activity_method(
    "commitDocument", "(Ljava/lang/String;)Z",
    [&](JNIEnv* env, jobject obj, jmethodID method) {
      jstring name = to_java_string(env, path);
      result = env->CallBooleanMethod(obj, method, name);
      env->DeleteLocalRef(name);
    });
  return called && result;
}

std::string android_document_error()
{
  std::string result;
  with_activity_method("getDocumentError", "()Ljava/lang/String;",
                       [&](JNIEnv* env, jobject obj, jmethodID method) {
                         jstring error = jstring(env->CallObjectMethod(obj, method));
                         result = from_java_string(env, error);
                         if (error)
                           env->DeleteLocalRef(error);
                       });
  return result;
}

bool android_share_file(const std::string& path)
{
  bool result = false;
  const bool called = with_activity_method(
    "shareFile", "(Ljava/lang/String;)Z", [&](JNIEnv* env, jobject obj, jmethodID method) {
      jstring name = to_java_string(env, path);
      result = env->CallBooleanMethod(obj, method, name);
      env->DeleteLocalRef(name);
    });
  return called && result;
}

bool android_set_clipboard_image(const std::string& path)
{
  bool result = false;
  const bool called = with_activity_method(
    "setClipboardImage", "(Ljava/lang/String;)Z", [&](JNIEnv* env, jobject obj, jmethodID method) {
      jstring name = to_java_string(env, path);
      result = env->CallBooleanMethod(obj, method, name);
      env->DeleteLocalRef(name);
    });
  return called && result;
}

std::string android_get_clipboard_image()
{
  std::string path;
  with_activity_method("getClipboardImage", "()Ljava/lang/String;",
                       [&](JNIEnv* env, jobject obj, jmethodID method) {
                         jstring name = jstring(env->CallObjectMethod(obj, method));
                         path = from_java_string(env, name);
                         if (name)
                           env->DeleteLocalRef(name);
                       });
  return path;
}

bool android_has_clipboard_image()
{
  bool result = false;
  const bool called = with_activity_method("hasClipboardImage", "()Z",
                                           [&](JNIEnv* env, jobject obj, jmethodID method) {
                                             result = env->CallBooleanMethod(obj, method);
                                           });
  return called && result;
}

bool android_is_own_clipboard_image()
{
  bool result = false;
  const bool called = with_activity_method("isOwnClipboardImage", "()Z",
                                           [&](JNIEnv* env, jobject obj, jmethodID method) {
                                             result = env->CallBooleanMethod(obj, method);
                                           });
  return called && result;
}

std::vector<std::string> android_take_pending_files()
{
  std::lock_guard lock(g_pendingFilesMutex);
  std::vector<std::string> files;
  files.swap(g_pendingFiles);
  return files;
}

} // namespace os

//////////////////////////////////////////////////////////////////////
// Native methods called from AsepriteActivity.java (UI thread)

extern "C" {

JNIEXPORT void JNICALL Java_org_aseprite_android_AsepriteActivity_nativeOnTextInput(JNIEnv* env,
                                                                                     jclass,
                                                                                     jstring text)
{
  if (!text)
    return;
  const std::string str = os::from_java_string(env, text);

  // Queue a callback to process the text in the native thread
  os::Event ev;
  ev.setType(os::Event::Callback);
  ev.setCallback([str] {
    if (os::WindowAndroid* window = os::WindowAndroid::instance())
      window->queueTextInput(str);
  });
  os::EventQueue::instance()->queueEvent(ev);
}

JNIEXPORT void JNICALL Java_org_aseprite_android_AsepriteActivity_nativeOnBackPressed(JNIEnv*, jclass)
{
  // The Android back button/gesture works as the Esc key
  os::Event ev;
  ev.setType(os::Event::Callback);
  ev.setCallback([] {
    os::WindowAndroid* window = os::WindowAndroid::instance();
    if (!window)
      return;
    os::Event key;
    key.setScancode(os::kKeyEsc);
    key.setModifiers(os::kKeyNoneModifier);
    key.setUnicodeChar(0);
    key.setType(os::Event::KeyDown);
    window->queueEvent(key);
    key.setType(os::Event::KeyUp);
    window->queueEvent(key);
  });
  os::EventQueue::instance()->queueEvent(ev);
}

JNIEXPORT void JNICALL Java_org_aseprite_android_AsepriteActivity_nativeOnImeKey(JNIEnv*,
                                                                               jclass,
                                                                               jint keyCode,
                                                                               jint action,
                                                                               jint metaState)
{
  os::Event ev;
  ev.setType(os::Event::Callback);
  ev.setCallback([keyCode, action, metaState] {
    if (os::WindowAndroid* window = os::WindowAndroid::instance())
      window->queueKeyInput(keyCode, action, metaState);
  });
  os::EventQueue::instance()->queueEvent(ev);
}

JNIEXPORT void JNICALL Java_org_aseprite_android_AsepriteActivity_nativeOnDeleteSurroundingText(
  JNIEnv*, jclass, jint beforeLength, jint afterLength, jboolean codePoints)
{
  if (beforeLength < 0 || afterLength < 0)
    return;
  os::Event ev;
  ev.setType(os::Event::Callback);
  ev.setCallback([beforeLength, afterLength, codePoints] {
    if (os::WindowAndroid* window = os::WindowAndroid::instance()) {
      os::Event deletion;
      deletion.setType(os::Event::DeleteSurroundingText);
      deletion.setTextDeletion(beforeLength, afterLength, codePoints);
      window->queueEvent(deletion);
    }
  });
  os::EventQueue::instance()->queueEvent(ev);
}

JNIEXPORT void JNICALL Java_org_aseprite_android_AsepriteActivity_nativeOnDocumentPickerResult(
  JNIEnv* env, jclass, jobjectArray paths)
{
  std::vector<std::string> result;
  if (paths) {
    const jsize count = env->GetArrayLength(paths);
    for (jsize i = 0; i < count; ++i) {
      jstring path = jstring(env->GetObjectArrayElement(paths, i));
      if (path) {
        result.push_back(os::from_java_string(env, path));
        env->DeleteLocalRef(path);
      }
    }
  }
  {
    std::lock_guard lock(os::g_pickerMutex);
    if (!os::g_pickerPending)
      return;
    os::g_pickerPaths = std::move(result);
    os::g_pickerReady = true;
  }
  if (android_app* app = os::android_get_app()) {
    if (app->looper)
      ALooper_wake(app->looper);
  }
}

JNIEXPORT void JNICALL Java_org_aseprite_android_AsepriteActivity_nativeOnOpenFile(JNIEnv* env,
                                                                                   jclass,
                                                                                   jstring path)
{
  if (!path)
    return;
  const std::string utf8 = os::from_java_string(env, path);
  {
    std::lock_guard lock(os::g_pendingFilesMutex);
    os::g_pendingFiles.push_back(utf8);
  }

  if (android_app* app = os::android_get_app()) {
    if (app->looper)
      ALooper_wake(app->looper);
  }
}

} // extern "C"
