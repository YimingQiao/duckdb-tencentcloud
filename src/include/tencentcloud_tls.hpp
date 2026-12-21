#pragma once

#include <curl/curl.h>
#include <cstdlib>
#include <memory>
#include <mutex>
#if defined(__linux__)
#include <sys/stat.h>
#include <initializer_list>
#endif

namespace duckdb {

#if defined(__linux__)
inline bool IsTencentCABundle(const char *path) {
	struct stat info;
	return path && stat(path, &info) == 0 && S_ISREG(info.st_mode);
}
#endif

// Retain a bounded number of idle transports, never a request or its
// authentication headers. Each borrower has exclusive access to one handle.
class TencentCurlPool {
	std::mutex mutex;
	CURL *idle[16] {};
	size_t count = 0;

public:
	~TencentCurlPool() {
		while (count) {
			curl_easy_cleanup(idle[--count]);
		}
	}
	static TencentCurlPool &Instance() {
		static TencentCurlPool pool;
		return pool;
	}
	CURL *Take() {
		{
			std::lock_guard<std::mutex> guard(mutex);
			if (count) {
				return idle[--count];
			}
		}
		return curl_easy_init();
	}
	static void Return(CURL *handle) {
		curl_easy_reset(handle);
		auto &pool = Instance();
		{
			std::lock_guard<std::mutex> guard(pool.mutex);
			if (pool.count < sizeof(pool.idle) / sizeof(pool.idle[0])) {
				pool.idle[pool.count++] = handle;
				return;
			}
		}
		curl_easy_cleanup(handle);
	}
};

using TencentCurl = std::unique_ptr<CURL, void (*)(CURL *)>;

inline TencentCurl AcquireTencentCurl() {
	if (std::getenv("SSL_CERT_FILE")) {
		return TencentCurl(curl_easy_init(), curl_easy_cleanup);
	}
	return TencentCurl(TencentCurlPool::Instance().Take(), TencentCurlPool::Return);
}

// Static libcurl builds may have a trust-bundle path from the build image.
// Preserve native trust stores and existing defaults; on Linux fall back to
// the operating system's CA bundle when that configured path does not exist.
inline const char *TencentCABundle(CURL *curl) {
	if (const auto *configured = std::getenv("SSL_CERT_FILE")) {
		if (*configured) {
			return configured;
		}
	}
#if defined(__linux__)
#if LIBCURL_VERSION_NUM >= 0x075400
	char *default_bundle = nullptr;
	if (curl && curl_easy_getinfo(curl, CURLINFO_CAINFO, &default_bundle) == CURLE_OK &&
	    IsTencentCABundle(default_bundle)) {
		return nullptr;
	}
#endif
	for (const auto *bundle : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/tls/certs/ca-bundle.crt",
	                           "/etc/ssl/cert.pem"}) {
		if (IsTencentCABundle(bundle)) {
			return bundle;
		}
	}
#endif
	return nullptr;
}

inline void ConfigureTencentTLS(CURL *curl) {
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
	curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
	if (auto bundle = TencentCABundle(curl)) {
		curl_easy_setopt(curl, CURLOPT_CAINFO, bundle);
	}
}

} // namespace duckdb
