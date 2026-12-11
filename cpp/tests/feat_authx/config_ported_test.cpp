// Port of the assertions of tests/unit/test_config.py test_oidc_secret_from_env_and_file_and_never_in_repr that
// oidc_unit_test.cpp client_secret_from_env_and_file does not make, builder port-u3, see cpp/tests/PORTED_UNIT_UI.md (ledger of port-u3):
// a client_secret_file that cannot be read is an error ("cannot read"), and the secret's value and the variable's
// name never appear in the error texts. Python's repr()/str() of Config have no C++ counterpart (no printable form).
#include <cstdio>
#include <filesystem>
#include <string>

#include "rig.hpp"
#include "test.hpp"

using namespace axtest;
namespace ax = astrala::feat_authx;

TEST(config_ported_oidc_secret_file_unreadable_and_never_in_errors) {
    const std::string secret = "s3cr3t-value-for-test";
    ax::OIDC::Options o;
    o.getenv = [secret](std::string_view n) -> std::optional<std::string> {
        if (n == "ASTRALA_TEST_SECRET") return secret;
        return std::nullopt;
    };
    const std::string dir = scratch("config-ported-secret");
    const std::string file = dir + "/secret.txt";
    {
        std::FILE* f = std::fopen(file.c_str(), "w");
        REQUIRE(f != nullptr);
        std::fputs((secret + "\n").c_str(), f);
        std::fclose(f);
    }
    Rig rig(auth_with(mock_provider()), std::move(o));
    astrala::app::OidcProvider p;
    p.id = "sso";
    p.client_secret_env = "ASTRALA_TEST_SECRET";
    CHECK_EQ(rig.oidc->client_secret(p).value_or("ERR"), secret);
    p.client_secret_env.clear();
    p.client_secret_file = file;
    CHECK_EQ(rig.oidc->client_secret(p).value_or("ERR"), secret);
    std::filesystem::remove(file);
    auto gone = rig.oidc->client_secret(p);
    REQUIRE(!gone.has_value());
    CHECK(gone.error().message.find("cannot read") != std::string::npos);
    CHECK(gone.error().message.find(secret) == std::string::npos);
    p.client_secret_file.clear();
    p.client_secret_env = "ASTRALA_TEST_SECRET_MISSING";
    auto unset = rig.oidc->client_secret(p);
    REQUIRE(!unset.has_value());
    CHECK(unset.error().message.find("not set") != std::string::npos);
    CHECK(unset.error().message.find(secret) == std::string::npos);
}
