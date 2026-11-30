// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <limits>
#include <string>

#include <SDL3/SDL_system.h>
#include <httplib.h>
#include <jni.h>

namespace Libraries::Http {

inline bool VerifyPlatformHttpsPeer(httplib::tls::session_t session, const std::string& host) {
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    const auto* chain = static_cast<const mbedtls_x509_crt*>(httplib::tls::get_peer_cert(session));
    constexpr auto max_size = std::numeric_limits<jsize>::max();
    if (!env || !chain || host.empty() || host.find('\0') != std::string::npos ||
        host.size() > max_size) {
        return false;
    }

    if (env->PushLocalFrame(8) != JNI_OK) {
        env->ExceptionClear();
        return false;
    }
    const bool accepted = [&] {
        auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
        auto type = activity ? env->GetObjectClass(activity) : nullptr;
        auto verify = type ? env->GetStaticMethodID(type, "verifyHttpsPeer", "([B[[B)Z") : nullptr;
        auto bytes_type = verify ? env->FindClass("[B") : nullptr;
        if (!bytes_type) return false;

        jsize count = 0;
        for (auto* cert = chain; cert; cert = cert->next) {
            if (!cert->raw.p || !cert->raw.len || cert->raw.len > max_size || count == max_size) {
                return false;
            }
            ++count;
        }
        auto certs = env->NewObjectArray(count, bytes_type, nullptr);
        if (!certs) return false;
        jsize index = 0;
        for (auto* cert = chain; cert; cert = cert->next) {
            auto size = static_cast<jsize>(cert->raw.len);
            auto bytes = env->NewByteArray(size);
            if (!bytes) return false;
            env->SetByteArrayRegion(bytes, 0, size, reinterpret_cast<const jbyte*>(cert->raw.p));
            if (env->ExceptionCheck()) return false;
            env->SetObjectArrayElement(certs, index++, bytes);
            env->DeleteLocalRef(bytes);
            if (env->ExceptionCheck()) return false;
        }
        auto hostname = env->NewByteArray(static_cast<jsize>(host.size()));
        if (!hostname) return false;
        env->SetByteArrayRegion(hostname, 0, static_cast<jsize>(host.size()),
                                reinterpret_cast<const jbyte*>(host.data()));
        if (env->ExceptionCheck()) return false;
        return env->CallStaticBooleanMethod(type, verify, hostname, certs) == JNI_TRUE;
    }();
    const bool failed = env->ExceptionCheck();
    if (failed) env->ExceptionClear();
    env->PopLocalFrame(nullptr);
    return accepted && !failed;
}

} // namespace Libraries::Http
