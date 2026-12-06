#include "tencentcloud_credentials.hpp"
#include <iostream>
#include <stdexcept>

using namespace duckdb;

static const string ROLE_URL = "http://metadata.tencentyun.com/latest/meta-data/cam/security-credentials/";

static TencentCredentials Resolve(const string &role, const string &response) {
	return ReadTencentInstanceRole([&](const string &url) {
		if (url == ROLE_URL) {
			return role;
		}
		if (url != ROLE_URL + "test-role") {
			throw std::runtime_error("Unexpected metadata URL");
		}
		return response;
	});
}

static void ExpectError(const string &role, const string &response, const string &expected) {
	try {
		Resolve(role, response);
	} catch (const std::exception &e) {
		string message = e.what();
		if (message.find(expected) != string::npos && message.find("fixture-private") == string::npos) {
			return;
		}
	}
	throw std::runtime_error("Missing or incorrect credential error");
}

void TestTencentSTS();

int main() {
	TestTencentSTS();
	const string success =
	    R"({"Code":"Success","TmpSecretId":"id","TmpSecretKey":"fixture-private","Token":"token","ExpiredTime":4102444800})";
	auto result = Resolve("test-role\n", success);
	if (result.id != "id" || result.key != "fixture-private" || result.token != "token" ||
	    result.expiration != 4102444800LL) {
		return 1;
	}
	ExpectError("../other", success, "valid instance role");
	ExpectError("test-role", "{fixture-private", "credential JSON");
	ExpectError("test-role", R"({"Code":"Failed"})", "invalid or expired");
	ExpectError("test-role", R"({"Code":"Success","Token":"fixture-private","ExpiredTime":1})", "invalid or expired");
	ExpectError("test-role", R"({"Code":"Success","ExpiredTime":4102444800})", "invalid or expired");
	std::cout << "CVM role metadata tests passed\n";
}
