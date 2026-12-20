// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "core/ProjectFilm.h"
#include "ai/AiPolicy.h"
#ifdef __ANDROID__
#include <SDL3/SDL_system.h>
#include <jni.h>
#endif

namespace sf::film {
// One interactive window on Android. Never accept an input or output path from MCP.
inline Recording recording;

inline std::string gallery(int seconds, int fps, bool accepted = false, bool archive = false) {
#ifdef __ANDROID__
    auto* env=static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    if (!env || env->PushLocalFrame(8)<0) return "error: JNI unavailable";
    jobject activity=static_cast<jobject>(SDL_GetAndroidActivity());
    jclass cls=activity ? env->GetObjectClass(activity) : nullptr;
    jmethodID call =
        cls ? env->GetMethodID(cls, "projectFilm", "(Ljava/lang/String;IIIZZ)Ljava/lang/String;") : nullptr;
    jstring id=call ? env->NewStringUTF(recording.id.c_str()) : nullptr;
    auto value =
        id ? static_cast<jstring>(env->CallObjectMethod(activity, call, id, jint(recording.count), jint(seconds),
                                                        jint(fps), jboolean(accepted), jboolean(archive)))
           : nullptr;
    std::string answer="error: Android export unavailable";
    if (env->ExceptionCheck()) env->ExceptionClear();
    else if (value) {
        const char* utf=env->GetStringUTFChars(value,nullptr);
        if (utf) {
            answer=utf;
            env->ReleaseStringUTFChars(value,utf);
        }
    }
    env->PopLocalFrame(nullptr);
    return answer;
#else
    (void)seconds;
    (void)fps;
    (void)accepted;
    (void)archive;
    return "error: Requires Android";
#endif
}
} // namespace sf::film
