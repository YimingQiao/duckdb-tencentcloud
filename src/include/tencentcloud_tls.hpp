#pragma once

#include <curl/curl.h>
#include <cstdlib>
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
