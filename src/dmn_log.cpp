/*
 * Copyright 2026 Turing Software LLC
 * SPDX-License-Identifier: MIT
 */

#include "dmn_log.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include <directx-native/dxn_log.h>

namespace {

std::atomic<int> g_level{-1};
void (*g_sink)(dmn_log_level, const char*, void*) = nullptr;
void* g_sink_ctx = nullptr;
std::mutex g_sink_mutex;

int resolve_level() {
    int lv = g_level.load(std::memory_order_relaxed);
    if (lv >= 0)
        return lv;
    lv = DMN_LOG_WARN;
    if (const char* env = getenv("DMN_LOG")) {
        if (!strcasecmp(env, "error")) lv = DMN_LOG_ERROR;
        else if (!strcasecmp(env, "warn"))  lv = DMN_LOG_WARN;
        else if (!strcasecmp(env, "info"))  lv = DMN_LOG_INFO;
        else if (!strcasecmp(env, "debug")) lv = DMN_LOG_DEBUG;
        else if (!strcasecmp(env, "trace")) lv = DMN_LOG_TRACE;
        else if (!strcasecmp(env, "quiet")) lv = -2; /* below error */
    }
    g_level.store(lv, std::memory_order_relaxed);
    return lv;
}

const char* level_tag(dmn_log_level level) {
    switch (level) {
    case DMN_LOG_ERROR: return "err";
    case DMN_LOG_WARN:  return "warn";
    case DMN_LOG_INFO:  return "info";
    case DMN_LOG_DEBUG: return "dbg";
    case DMN_LOG_TRACE: return "trace";
    }
    return "?";
}

/* directx-native's diagnostics (events, shm) go through the same threshold
 * and sink; its levels are a prefix of ours. Installed at load, before any
 * dxn call can run. */
void dxn_log_forward(dxn_log_level level, const char* message, void*) {
    dmn_log_impl((dmn_log_level)level, "%s", message);
}

[[maybe_unused]] const bool g_dxn_log_installed = (dxn_set_log_callback(dxn_log_forward, nullptr), true);

} // namespace

extern "C" bool dmn_log_enabled(dmn_log_level level) {
    return (int)level <= resolve_level();
}

extern "C" void dmn_log_set_sink(void (*cb)(dmn_log_level, const char*, void*),
                                 void* ctx) {
    std::lock_guard<std::mutex> lock(g_sink_mutex);
    g_sink = cb;
    g_sink_ctx = ctx;
}

extern "C" void dmn_log_impl(dmn_log_level level, const char* fmt, ...) {
    if (!dmn_log_enabled(level))
        return;

    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int length = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    /* dyld errors may include every attempted path. Preserve the full
     * diagnostic without allocating for ordinary log messages. */
    char* extended = nullptr;
    if (length >= (int)sizeof(buf)) {
        va_start(ap, fmt);
        if (vasprintf(&extended, fmt, ap) < 0)
            extended = nullptr;
        va_end(ap);
    }
    const char* message = extended ? extended : buf;
    std::lock_guard<std::mutex> lock(g_sink_mutex);
    if (g_sink) {
        g_sink(level, message, g_sink_ctx);
    } else {
        fprintf(stderr, "d3dmetal-native:%s: %s\n", level_tag(level), message);
        fflush(stderr);
    }
    std::free(extended);
}
