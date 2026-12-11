// Ports the parallel cases of tests/security/test_auth.py (AUTH-1: lockout under concurrent attempts, atomic rate
// limiter, one TOTP code signs in once, bounded re-authentication) plus concurrent session use. Built into the TSan
// configuration as well (-DASTRALA_SANITIZE_THREAD=ON).
#include <algorithm>
#include <atomic>
#include <set>
#include <condition_variable>
#include <mutex>
#include <functional>
#include <thread>
#include <vector>

#include "astrala/crypto/password.hpp"
#include "astrala/crypto/totp.hpp"
#include "fakes.hpp"
#include "test.hpp"

using namespace authtest;
using astrala::Json;
namespace fa = astrala::feat_auth;

namespace {
// Runs fn(i) in n threads that start together.
template <class T>
std::vector<T> in_parallel(int n, const std::function<T(int)>& fn) {
    std::vector<T> out(static_cast<std::size_t>(n));
    // A start gate (mutex + condition variable: TSan reports libc++'s std::barrier internals as a race).
    std::mutex m;
    std::condition_variable cv;
    int waiting = 0;
    {
        std::vector<std::jthread> threads;
        for (int i = 0; i < n; ++i) {
            threads.emplace_back([&, i] {
                {
                    std::unique_lock lock(m);
                    if (++waiting == n) cv.notify_all();
                    cv.wait(lock, [&] { return waiting == n; });
                }
                out[static_cast<std::size_t>(i)] = fn(i);
            });
        }
    }
    return out;
}
astrala::app::Config attempts(int n, int lockout = 15) {
    auto c = server_cfg();
    c.auth.login_max_attempts = n;
    c.auth.lockout_minutes = lockout;
    return c;
}
}   // namespace

TEST(parallel_attempts_cannot_exceed_the_lockout) {
    Site site(attempts(3, 20));
    const Json user = site.add_user("alice@example.com");
    // The production cost (~100 ms a check): every attempt is in flight while the others run.
    auto slow = astrala::crypto::hash_password(kPw, astrala::crypto::kPasswordScrypt);
    REQUIRE(slow.has_value());
    (void)site.db.execute("UPDATE users SET password_hash=? WHERE id=?", {astrala::db::Value(*slow), astrala::db::Value(user["id"].str())});
    auto results = in_parallel<std::string>(24, [&](int i) {
        auto r = site.core->password_login(Json("alice@example.com"), Json(std::format("wrong guess number {}", i)), Json(nullptr),
                                           std::format("10.0.0.{}", i));
        return r ? std::string("ok") : r.error().code;
    });
    int checked = 0;
    std::set<std::string> codes;
    for (const std::string& r : results) {
        checked += r == "invalid_credentials" ? 1 : 0;
        codes.insert(r);
    }
    CHECK(checked <= 3);
    CHECK(codes == std::set<std::string>({"invalid_credentials", "rate_limited"}));
    auto locked = site.core->password_login(Json("alice@example.com"), Json(kPw), Json(nullptr), "10.0.0.99");
    CHECK(!locked && locked.error().code == "locked" && locked.error().status == 429);
}

TEST(a_successful_sign_in_gives_its_slot_back) {
    Site site(attempts(3));
    (void)site.add_user("alice@example.com");
    for (int i = 0; i < 10; ++i) {
        auto r = site.core->password_login(Json("alice@example.com"), Json(kPw), Json(nullptr), "10.0.0.1");
        CHECK(r && r->text_or("email", "") == "alice@example.com");
    }
    CHECK_EQ(site.count("SELECT COUNT(*) n FROM rate_events"), 0);
}

TEST(rate_limiter_is_atomic_and_releasable) {
    Site site;
    fa::RateLimiter limiter(site.db, site.clock.fn());
    auto results = in_parallel<int>(40, [&](int) { return limiter.hit("bucket", 5, 60).first ? 1 : 0; });
    int granted = 0;
    for (int r : results) granted += r;
    CHECK_EQ(granted, 5);
    // reserve/release in parallel: never more than the limit held at once
    std::atomic<int> held{0}, peak{0};
    (void)in_parallel<int>(16, [&](int) {
        for (int k = 0; k < 20; ++k) {
            auto slot = limiter.reserve("pool", 3, 60);
            if (slot && *slot) {
                const int now = ++held;
                int prev = peak.load();
                while (now > prev && !peak.compare_exchange_weak(prev, now)) {
                }
                --held;
                limiter.release(**slot);
            }
        }
        return 0;
    });
    CHECK(peak.load() <= 3 && peak.load() >= 1);
    CHECK_EQ(static_cast<long long>(*limiter.count("pool", 60)), 0);
}

TEST(one_authenticator_code_signs_in_once_even_in_parallel) {
    Site site(attempts(50));
    const Json user = site.add_user("alice@example.com");
    const std::string secret = *astrala::crypto::totp_new_secret();
    (void)site.core->users().set_totp(user["id"].str(), secret);
    const std::string code = *astrala::crypto::totp_code_at(secret, site.clock.t);
    auto results = in_parallel<std::string>(8, [&](int) {
        auto r = site.core->password_login(Json("alice@example.com"), Json(kPw), Json(code), "10.0.0.1");
        return r ? std::string("ok") : r.error().code;
    });
    CHECK_EQ(std::ranges::count(results, std::string("ok")), 1);
    for (const std::string& r : results) CHECK(r == "ok" || r == "invalid_totp");
}

TEST(reauthentication_attempts_are_bounded_in_parallel) {
    Site site(attempts(3));
    (void)site.add_user("alice@example.com");
    App app(site);
    Client c(app);
    REQUIRE(c.login("alice@example.com").status == 200);
    const auto h = c.csrf();
    const auto cookies = c.jar;
    auto results = in_parallel<int>(12, [&](int i) {
        Client mine(app);
        mine.jar = cookies;
        return mine.json("PUT", "/api/me/password", Json::object({{"current_password", Json(std::format("wrong {}", i))}, {"new_password", Json(std::string(kPw) + " 2")}}), h).status;
    });
    CHECK_EQ(std::ranges::count(results, 403), 3);
    CHECK_EQ(std::ranges::count(results, 429), 9);
    CHECK_EQ(c.json("PUT", "/api/me/password", Json::object({{"current_password", Json(kPw)}, {"new_password", Json(std::string(kPw) + " 2")}}), h).status, 429);
    CHECK(site.core->users().check_password(*site.core->users().row_by_email("alice@example.com"), kPw));
}

TEST(sessions_under_concurrent_use) {
    Site site;
    auto& sessions = site.core->sessions();
    std::vector<std::string> tokens;
    for (int i = 0; i < 8; ++i) tokens.push_back(sessions.create(std::format("u{}", i % 2))->raw);
    std::atomic<int> errors{0};
    (void)in_parallel<int>(8, [&](int i) {
        for (int k = 0; k < 50; ++k) {
            auto g = sessions.get(tokens[static_cast<std::size_t>((i + k) % 8)], k % 2 == 0);
            if (!g) ++errors;
            if (k % 10 == 0) {
                auto c = sessions.create(std::format("u{}", i % 2));
                if (!c) ++errors;
                else (void)sessions.revoke(c->raw);
            }
            if (k == 25 && i == 0) (void)sessions.revoke_all("u1");
            (void)sessions.list("u0");
        }
        return 0;
    });
    CHECK_EQ(errors.load(), 0);
    for (int i = 0; i < 8; i += 2) CHECK(sessions.get(tokens[static_cast<std::size_t>(i)])->has_value());
    for (int i = 1; i < 8; i += 2) CHECK(!sessions.get(tokens[static_cast<std::size_t>(i)])->has_value());
}

TEST(principal_lookup_under_concurrent_use) {
    Site site;
    (void)site.add_user("alice@example.com");
    App app(site);
    Client c(app);
    REQUIRE(c.login("alice@example.com").status == 200);
    const auto cookies = c.jar;
    auto results = in_parallel<int>(8, [&](int i) {
        int ok = 0;
        for (int k = 0; k < 20; ++k) {
            Client mine(app);
            mine.jar = cookies;
            ok += mine.get("/api/me", {{"X-Astrala-Idle", (i + k) % 2 ? "120" : "1"}}).status == 200 ? 1 : 0;
        }
        return ok;
    });
    for (int r : results) CHECK_EQ(r, 20);
}
