// The auth data check (crosscheck.zsh): reads the data folder Python made (golden fixtures/python_data.*, made once
// on 2026-12-10 by server.py --create-admin and the removed crosscheck.py), then writes one with the same storage.
//   auth_crosscheck verify-python <astrala.db> <python_data.json>   (clock: the golden's made_at + 60 s)
//   auth_crosscheck write-cpp     <astrala.db> <cpp.json>
//   auth_crosscheck verify-cpp    <astrala.db> <cpp.json>           (what crosscheck.py's `verify` asserted)
//   auth_crosscheck render        <repository root> <out dir>      (login.html, error.html)
// Production scrypt cost: exactly what a real server reads and writes.
#include <cstdio>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>

#include "astrala/crypto/totp.hpp"
#include "astrala/db/database.hpp"
#include "astrala/feat_auth/auth.hpp"
#include "pages.hpp"

namespace {
using astrala::Json;
using astrala::feat_auth::AuthCore;

int fail(const std::string& what) {
    std::fprintf(stderr, "crosscheck: %s\n", what.c_str());
    return 1;
}
#define EXPECT(cond)                         \
    do {                                     \
        if (!(cond)) return fail(#cond);     \
    } while (false)

astrala::app::Config server() {
    astrala::app::Config c;
    c.mode = "server";
    c.server.public_url = "http://localhost";
    return c;
}

int verify_python(AuthCore& core, const Json& in) {
    auto& users = core.users();
    auto admin = users.row_by_email("admin@example.com");
    EXPECT(admin && *admin && (*admin)->text_or("id", "") == "owner" && (*admin)->text_or("role", "") == "admin");
    EXPECT((*admin)->text_or("password_hash", "").starts_with("scrypt$n=32768,r=8,p=3$"));
    EXPECT(users.check_password(*admin, in["admin_password"].str()));
    EXPECT(!users.check_password(*admin, in["admin_password"].str() + "x"));
    EXPECT(core.owner_claimed());
    auto sess = core.sessions().get(in["session"].str());
    EXPECT(sess && *sess && (*sess)->user_id == "owner" && (*sess)->csrf == in["csrf"].str());
    EXPECT((*sess)->ip == "203.0.113.9" && (*sess)->user_agent == "python");
    auto p = core.principal_for_session(in["session"].str(), false);
    EXPECT(p && *p && (*p)->role == astrala::app::Role::admin && (*p)->via == astrala::app::Via::session);
    EXPECT(core.csrf_of(**p) == in["csrf"].str());
    auto revoked = core.sessions().get(in["revoked"].str());
    EXPECT(revoked && !*revoked);
    auto key = users.find_api_key(in["api_key"].str());
    EXPECT(key && *key && (*key)->first["id"].str() == in["api_key_id"].str() && (*key)->first["rpm"].int_or(0) == 7);
    EXPECT((*key)->first["models"].dump() == R"(["ollama::*"])" && (*key)->first["surfaces"].dump() == R"(["openai"])");
    EXPECT((*key)->second.text_or("id", "") == in["user_id"].str());
    // TOTP secret written by Python: the right password alone is not enough; with the current code it is.
    auto no_code = core.password_login(Json("py@example.com"), Json("a perfectly fine passphrase"), Json(nullptr), "10.8.8.8");
    EXPECT(!no_code && no_code.error().code == "totp_required");
    auto code = astrala::crypto::totp_code_at(in["totp_secret"].str(), core.now());
    EXPECT(code.has_value());
    auto ok = core.password_login(Json("py@example.com"), Json("a perfectly fine passphrase"), Json(*code), "10.8.8.8");
    EXPECT(ok && ok->text_or("id", "") == in["user_id"].str());
    std::puts("C++ accepted the Python data");
    return 0;
}

int write_cpp(AuthCore& core, const std::string& out_path) {
    auto& users = core.users();
    const std::string pw = "a c++ written passphrase";
    astrala::feat_auth::Users::CreateOptions o;
    o.name = "From C++";
    o.role = Json("user");
    o.password = pw;
    o.email_verified = true;
    auto user = users.create(Json("cpp@example.com"), o);
    EXPECT(user.has_value());
    const std::string id = (*user)["id"].str();
    auto session = core.sessions().create(id, "198.51.100.1", "c++");
    auto dead = core.sessions().create(id, "", "");
    EXPECT(session && dead && core.sessions().revoke(dead->raw));
    auto key = users.create_api_key(id, Json("c++ key"), Json(10), Json::object({{"rpm", Json(5)}, {"models", Json("mlx::*")}, {"surfaces", Json(Json::Array{Json("anthropic")})}}));
    EXPECT(key.has_value());
    auto secret = astrala::crypto::totp_new_secret();
    EXPECT(secret && users.set_totp(id, *secret).has_value());
    EXPECT(users.put_settings(id, Json::object({{"theme", Json("dark")}, {"n", Json(Json::Array{Json(1), Json(2.5)})}}), false).has_value());
    auto invite = users.create_invitation(Json("invitee@example.com"), Json("builder"), "owner", Json(24));
    EXPECT(invite.has_value());
    const std::string admin_pw = "admin passphrase from c++ 2";
    EXPECT(core.create_admin("admin@example.com", admin_pw).has_value());   // existing owner: new password
    Json out = Json::object({{"password", Json(pw)}, {"session", Json(session->raw)}, {"csrf", Json(session->csrf)}, {"revoked", Json(dead->raw)},
                             {"api_key", Json(key->first)}, {"totp_secret", Json(*secret)}, {"invite", Json(invite->first)},
                             {"admin_password", Json(admin_pw)}});
    std::ofstream f(out_path);
    f << out.dump();
    EXPECT(f.good());
    std::puts("C++ wrote its data");
    return 0;
}

// The assertions the Python reference made on the C++-written data (crosscheck.py verify), through the C++ API.
int verify_cpp(AuthCore& core, const Json& data) {
    auto& users = core.users();
    const std::string pw = data["password"].str();
    auto row = users.row_by_email("cpp@example.com");
    EXPECT(row && *row && (*row)->text_or("password_hash", "").starts_with("scrypt$n=32768,r=8,p=3$"));
    EXPECT(users.check_password(*row, pw) && !users.check_password(*row, pw + "x"));
    const std::string id = std::string((*row)->text_or("id", ""));
    auto sess = core.sessions().get(data["session"].str());
    EXPECT(sess && *sess && (*sess)->user_id == id && (*sess)->csrf == data["csrf"].str());
    auto revoked = core.sessions().get(data["revoked"].str());
    EXPECT(revoked && !*revoked);
    const std::string key_text = data["api_key"].str();
    auto key = users.find_api_key(key_text);
    EXPECT(key && *key && (*key)->second.text_or("id", "") == id && (*key)->first["rpm"].int_or(0) == 5);
    EXPECT((*key)->first["surfaces"].dump() == R"(["anthropic"])" && (*key)->first["models"].dump() == R"(["mlx::*"])");
    std::string other = key_text;
    other.back() = other.back() != 'A' ? 'A' : 'B';
    auto wrong = users.find_api_key(other);
    EXPECT(wrong && !*wrong);
    auto no_code = core.password_login(Json("cpp@example.com"), Json(pw), Json(nullptr), "10.9.9.9");
    EXPECT(!no_code && no_code.error().code == "totp_required");
    auto code = astrala::crypto::totp_code_at(data["totp_secret"].str(), core.now());
    EXPECT(code.has_value());
    auto ok = core.password_login(Json("cpp@example.com"), Json(pw), Json(*code), "10.9.9.9");
    EXPECT(ok && ok->text_or("id", "") == id);
    auto admin = users.row_by_email("admin@example.com");
    EXPECT(admin && *admin && users.check_password(*admin, data["admin_password"].str()));
    std::puts("the C++ data passes the checks Python made");
    return 0;
}

std::optional<Json> read_json(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    auto in = Json::parse(ss.str());
    if (!in) return std::nullopt;
    return std::move(*in);
}
}   // namespace

int main(int argc, char** argv) {
    if (argc != 4) return fail("usage: auth_crosscheck verify-python|write-cpp|verify-cpp <astrala.db> <json> | render <root> <dir>");
    const std::string mode = argv[1], db_path = argv[2], json_path = argv[3];
    if (mode == "render") {   // argv[2] = repository root, argv[3] = output folder: login.html, error.html
        auto t = astrala::feat_auth::pages::load(db_path);
        if (!t) return fail("templates: " + t.error().message);
        astrala::app::BrandingConfig b;
        b.app_name = "Acme <AI>";
        b.accent = "#3366cc";
        astrala::feat_auth::pages::LoginView v;
        v.providers = {{"corp", "Corp & Co", "okta"}};
        v.registration_open = true;
        v.error = "Incorrect email or password.";
        v.notice = "You were signed out because nothing happened for a while. Sign in to continue.";
        v.email = "\"><script>x</script>@example.com";
        v.need_totp = true;
        v.next = "/chat?x=1&y=\u00fc";
        v.form_token = "tok-123_abc";
        auto login = astrala::feat_auth::pages::render_login(*t, b, "NONCE", v);
        auto error = astrala::feat_auth::pages::render_error(*t, {}, "NONCE", 429);
        if (!login || !error) return fail("render failed");
        std::ofstream(json_path + "/login.html", std::ios::binary) << *login;
        std::ofstream(json_path + "/error.html", std::ios::binary) << *error;
        return 0;
    }
    auto db = astrala::db::Database::open(db_path);
    if (!db) return fail("cannot open the database");
    const astrala::app::Config cfg = server();
    AuthCore::Options options;
    std::optional<Json> in;
    if (mode == "verify-python" || mode == "verify-cpp") {
        in = read_json(json_path);
        if (!in) return fail("bad input json");
    }
    if (mode == "verify-python") {   // the golden's sessions and keys are checked at the time they were made
        const double at = (*in)["made_at"].double_or(0) + 60;
        if (at <= 60) return fail("python_data.json has no made_at");
        options.clock = [at] { return at; };
    }
    auto core = AuthCore::create(cfg, *db, std::move(options));
    if (!core) return fail("cannot start the auth service: " + core.error().message);
    if (mode == "verify-python") return verify_python(**core, *in);
    if (mode == "verify-cpp") return verify_cpp(**core, *in);
    if (mode == "write-cpp") return write_cpp(**core, json_path);
    return fail("unknown mode");
}
