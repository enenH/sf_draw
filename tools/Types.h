#pragma once

#include <android/log.h>

#include <cstdint>
#include <string>

struct InjectionResult {
    bool success = false;
    uintptr_t handle = 0;
    uintptr_t base = 0;
    std::string error;
};

#define INJECTOR_LOG_TAG "DfmSfInjector"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, INJECTOR_LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, INJECTOR_LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, INJECTOR_LOG_TAG, __VA_ARGS__)
