/*---------------------------------------------------------------------------------------------
* Copyright (c) Bentley Systems, Incorporated. All rights reserved.
* See LICENSE.md in the repository root for full copyright notice.
*--------------------------------------------------------------------------------------------*/
#define _CRT_SECURE_NO_WARNINGS
#include "SQLite/sqlite3.h"
#include <curl/curl.h>
#if !defined(ANDROID) && !defined(__linux__)
#define ENABLE_PROXYRES
#endif // !ANDROID
#ifdef ENABLE_PROXYRES
#include <proxyres/proxyres.h>
#endif // ENABLE_PROXYRES
#include <cstdlib>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#ifndef ITWIN_DAEMON
#include <Bentley/Logging.h>
#endif // ITWIN_DAEMON
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif // __APPLE__

static std::string s_empty;

#ifndef ITWIN_DAEMON

void logTrace(Utf8CP fmt, ...) {
    va_list args;
    va_start(args, fmt);
    NativeLogging::Logging::LogMessageVa("CloudSQLiteCurlConfig", NativeLogging::LOG_TRACE, fmt, args);
    va_end(args);
}

#else // ITWIN_DAEMON

void logTrace(const char* /*fmt*/, ...) {
    // NativeLogging isn't available daemon mode
}

#endif // !ITWIN_DAEMON

#ifdef ENABLE_PROXYRES

static std::mutex s_envMutex;
static std::mutex s_proxyMapMutex;
static std::mutex s_initMutex;

static const std::string& getEnvProxy() {
    static bool envChecked = false;
    static std::string envProxy;

    std::lock_guard<std::mutex> lock(s_envMutex);
    if (!envChecked) {
        const char* httpsProxy = std::getenv("https_proxy");
        if (httpsProxy != nullptr) {
            envProxy = httpsProxy;
        } else {
            const char* httpProxy = std::getenv("http_proxy");
            if (httpProxy != nullptr) {
                envProxy = httpProxy;
            }
        }
        if (!envProxy.empty()) {
            logTrace("Using proxy from environment: <%s>\n", envProxy.c_str());
        }
        envChecked = true;
    }
    return envProxy;
}

typedef std::pair<std::time_t, std::string> TimeStringPair;

static const std::string& getProxyForUrl(const std::string& url) {
    static std::map<std::string, TimeStringPair> proxyMap;
    const std::string& envProxy = getEnvProxy();

    std::lock_guard<std::mutex> lock(s_proxyMapMutex);
    if (!envProxy.empty()) {
        return envProxy;
    }
    auto schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) {
        logTrace("\nCannot determine proxy: invalid URL: %s\n", url.c_str());
        return s_empty;
    }
    auto hostEnd = url.find('/', schemeEnd + 3);
    std::string key = url.substr(0, hostEnd);
    std::time_t now = std::time(nullptr);
    auto it = proxyMap.find(key);
    if (it != proxyMap.end()) {
        if (now - it->second.first > 3600) { // cache for 1 hour
            proxyMap.erase(it);
        } else {
            return it->second.second;
        }
    }
    void* pProxy = proxy_resolver_create();
    if (nullptr == pProxy) {
        return s_empty;
    }
    proxy_resolver_get_proxies_for_url(pProxy, url.c_str());
    proxy_resolver_wait(pProxy, -1);
    const char *list = proxy_resolver_get_list(pProxy);
    std::string proxy;
    if (list != nullptr) {
        proxy = list;
        auto commaSpot = proxy.find(',');
        if (commaSpot != std::string::npos) {
            proxy = proxy.substr(0, commaSpot);
        } else {
            proxy = list;
        }
        if (proxy == "direct://") {
            proxy = "";
        }
    }
    proxy_resolver_delete(&pProxy);
    if (!proxy.empty()) {
        logTrace("Resolved proxy for URL %s: <%s>\n", url.c_str(), proxy.c_str());
    }
    proxyMap[key] = std::make_pair(now, proxy);
    return proxyMap[key].second;
}

void setupCurlProxy(CURL * pCurl, const char * zUri) {
    static int s_initialized = 0;

    {
        std::lock_guard<std::mutex> lock(s_initMutex);
        if (!s_initialized) {
            proxy_resolver_global_init();
            proxy_config_global_init();
            // proxy_config_set_auto_config_url_override("http://localhost:3001/pac.js"); // for testing
            s_initialized = 1;
        }
    }
    const std::string& proxy = getProxyForUrl(zUri);
    if (!proxy.empty()) {
        curl_easy_setopt(pCurl, CURLOPT_PROXY, proxy.c_str());
    } else {
        curl_easy_setopt(pCurl, CURLOPT_PROXY, NULL);
    }
}

#endif // ENABLE_PROXYRES

#ifdef __cplusplus
extern "C" {
#endif

int besqlite_bcv_curl_handle_config(CURL * pCurl, int /*eMethod*/, const char * zUri) {
#ifdef ENABLE_PROXYRES
    setupCurlProxy(pCurl, zUri);
#endif // ENABLE_PROXYRES
    curl_easy_setopt(pCurl, CURLOPT_SSL_OPTIONS, CURLSSLOPT_REVOKE_BEST_EFFORT);
#ifdef __APPLE__
    curl_easy_setopt(pCurl, CURLOPT_SSL_OPTIONS, CURLSSLOPT_REVOKE_BEST_EFFORT | CURLSSLOPT_NATIVE_CA);
#endif // __APPLE__
    return SQLITE_OK;
}

#ifdef __cplusplus
} /* end of the extern "C" block */
#endif
