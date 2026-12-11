#include "tencentcloud_sts.hpp"
#include <algorithm>
#include <iostream>
#include <stdexcept>

using namespace duckdb;

static constexpr int64_t NOW = 1700000000;
static const string RESPONSE = R"({"Response":{"Credentials":{"TmpSecretId":"temporary-id","TmpSecretKey":"fixture-private","Token":"fixture-token"},"ExpiredTime":1700001800,"RequestId":"fixture"}})";

static void Check(bool condition, const char *message) {
	if (!condition) {
		throw std::runtime_error(message);
	}
}

static bool HasHeader(const TencentSTSRequest &request, const string &header) {
	return std::find(request.headers.begin(), request.headers.end(), header) != request.headers.end();
}

void TestTencentSTS() {
	TencentCredentials source;
	source.id = "fixture-access-id";
	source.key = "fixture-signing-key";
	source.token = "fixture-source-token";
	TencentSTSOptions options;
	options.role_arn = "qcs::cam::uin/12345678:roleName/TestRole";
	options.region = "ap-guangzhou";
	options.session_name = "fixture-session";
	options.external_id = "fixture-external";
	auto request = BuildTencentSTSRequest(source, options, NOW);
	Check(request.body == R"({"RoleArn":"qcs::cam::uin/12345678:roleName/TestRole","RoleSessionName":"fixture-session","DurationSeconds":1800,"ExternalId":"fixture-external"})",
	      "Incorrect STS request payload");
	Check(HasHeader(request, "X-TC-Region: ap-guangzhou"), "Missing region");
	Check(HasHeader(request, "X-TC-Token: fixture-source-token"), "Missing source token");
	Check(HasHeader(request, "Authorization: TC3-HMAC-SHA256 Credential=fixture-access-id/2023-11-14/sts/tc3_request, SignedHeaders=content-type;host;x-tc-action, Signature=818e214c534c89ce105e3ec1d50640bae301cdf3b19c700964c4afa242d7550a"),
	      "Incorrect STS signature");
	source.token.clear();
	request = BuildTencentSTSRequest(source, options, NOW);
	Check(!HasHeader(request, "X-TC-Token: fixture-source-token"), "Unexpected token header");

	const string policy = R"({"version":"2.0","statement":[]})";
	auto federation = BuildTencentFederationRequest(source, options.region, policy, 900, NOW);
	Check(HasHeader(federation, "X-TC-Action: GetFederationToken"), "Missing federation action");
	Check(federation.body == R"({"Name":"duckdb","Policy":"%7B%22version%22%3A%222.0%22%2C%22statement%22%3A%5B%5D%7D","DurationSeconds":900})",
	      "Incorrect federation policy encoding");
	auto federated = GetTencentFederationToken(source, options.region, policy, 900,
	    [&](const TencentSTSRequest &) { return RESPONSE; }, NOW);
	Check(federated.token == "fixture-token" && federated.expiration == 1700001800,
	      "Incorrect federation credentials");

	int calls = 0;
	auto transport = [&](const TencentSTSRequest &) {
		++calls;
		if (calls == 1) {
			return RESPONSE;
		}
		return string(R"({"Response":{"Credentials":{"TmpSecretId":"replacement-id","TmpSecretKey":"replacement-key","Token":"replacement-token"},"ExpiredTime":1700003600}})");
	};
	auto credentials = AssumeTencentRole(source, options, transport, NOW);
	Check(credentials.id == "temporary-id" && credentials.key == "fixture-private" &&
	          credentials.token == "fixture-token" && credentials.expiration == 1700001800,
	      "Incorrect temporary credentials");
	credentials = AssumeTencentRole(source, options, transport, NOW + 1801);
	Check(calls == 2 && credentials.id == "replacement-id" && credentials.token == "replacement-token" &&
	          credentials.expiration == 1700003600,
	      "Role could not be assumed again with the same source");

	for (const auto &invalid : {string("{broken"),
	                            string(R"({"Response":{"Error":{"Code":"AuthFailure","Message":"fixture-private"}}})"),
	                            string(R"({"Response":{"Credentials":{"TmpSecretId":"id","TmpSecretKey":"fixture-private"},"ExpiredTime":1700001800}})"),
	                            string(R"({"Response":{"Credentials":{"TmpSecretId":"id","TmpSecretKey":"fixture-private","Token":"token"},"ExpiredTime":1}})"),
	                            string(R"({"Response":{"Credentials":{"TmpSecretId":"id","TmpSecretKey":"fixture-private","Token":"token"},"ExpiredTime":"1700001800"}})")}) {
		bool rejected = false;
		try {
			AssumeTencentRole(source, options, [&](const TencentSTSRequest &) { return invalid; }, NOW);
		} catch (const std::exception &e) {
			rejected = true;
			Check(string(e.what()).find("fixture-private") == string::npos, "Error leaked credentials");
		}
		Check(rejected, "Invalid STS response was accepted");
	}
	auto web_credentials = AssumeTencentWebIdentity(options, "fixture-provider", "fixture.jwt.token",
	    [&](const TencentSTSRequest &web_request) {
		    Check(HasHeader(web_request, "Authorization: SKIP"), "Missing OIDC API authentication mode");
		    Check(HasHeader(web_request, "X-TC-Action: AssumeRoleWithWebIdentity"), "Incorrect OIDC action");
		    Check(web_request.body.find("\"ProviderId\":\"fixture-provider\"") != string::npos,
		          "Missing OIDC provider");
		    Check(web_request.body.find("\"WebIdentityToken\":\"fixture.jwt.token\"") != string::npos,
		          "Missing OIDC token");
		    return RESPONSE;
	    }, NOW);
	Check(web_credentials.token == "fixture-token", "OIDC credentials did not resolve");
	std::cout << "STS signing and response tests passed\n";
}
