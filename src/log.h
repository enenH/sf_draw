#pragma once

#include <android/log.h>

#define SF_DRAW_LOG_TAG "sf_draw"
#ifndef NDEBUG
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, SF_DRAW_LOG_TAG, __VA_ARGS__)
#else
#define LOGD(...) ((void)0)
#endif
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, SF_DRAW_LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, SF_DRAW_LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, SF_DRAW_LOG_TAG, __VA_ARGS__)
