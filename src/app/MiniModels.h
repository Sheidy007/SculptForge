// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#ifdef SF_MINI
#include <SDL3/SDL_system.h>
#include <jni.h>
#include <string>

namespace sf::mini {
inline bool panelOpen = false; // Single Android window, render thread only.
inline std::string weights(int op) {
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    if (!env || env->PushLocalFrame(8)<0) return "Android unavailable";
    auto a = static_cast<jobject>(SDL_GetAndroidActivity());
    auto cls = a ? env->GetObjectClass(a) : nullptr;
    auto method = cls ? env->GetMethodID(cls,"miniWeights","(I)Ljava/lang/String;") : nullptr;
    auto result = method ? static_cast<jstring>(env->CallObjectMethod(a,method,jint(op))) : nullptr;
    std::string status="Cannot check model files";
    if (!env->ExceptionCheck() && result) {
        auto p=env->GetStringUTFChars(result,nullptr);
        if(p){status=p;env->ReleaseStringUTFChars(result,p);}
    }
    if(env->ExceptionCheck())env->ExceptionClear();
    env->PopLocalFrame(nullptr);
    return status;
}
}
#endif
