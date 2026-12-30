#include "harness.hpp"

#if ASTRALA_WINDOWS
#include <process.h>
#include <zlib.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <regex>
#include <thread>

#include "astrala/app/services.hpp"
#include "astrala/base/fs.hpp"
#include "astrala/db/database.hpp"
#include "astrala/db/schema.hpp"
#include "astrala/app/store_impl.hpp"
#include "first_cleanup.hpp"
#include "internal.hpp"   // feat_auth::detail
#include "routes.hpp"     // feat_auth::routes
#include "pages.hpp"
#if ASTRALA_WINDOWS
#include "astrala/proc/line_reader.hpp"
#include "astrala/proc/process.hpp"
#else
extern char** environ;
#endif

namespace astrala::app {
// config.from_dict (declared in the core's private src/app/internal.hpp, whose name clashes with feat_auth's).
[[nodiscard]] Result<Config> config_from_json(Json data, std::string path);
}   // namespace astrala::app

#if ASTRALA_AX_HAVE_LOCALMODELS
const astrala::app::Feature& astrala_feature_providers();
astrala::app::FeatureSet astrala_features_localmodels();
#endif

namespace axtest {

namespace stdfs = std::filesystem;
using namespace astrala;

namespace {
std::atomic<int> g_counter{0};
}   // namespace

std::string repo_root() { return ASTRALA_AX_ROOT; }

std::string scratch(std::string_view name) {
    const std::string dir = std::format("{}/{}-{}-{}", ASTRALA_AX_SCRATCH, name, ::getpid(), g_counter.fetch_add(1));
    std::error_code ec;
    stdfs::remove_all(dir, ec);
    stdfs::create_directories(dir, ec);
    return dir;
}

#if ASTRALA_WINDOWS
namespace {
// Windows has no /usr/bin/gunzip or /usr/bin/tar (and Wine none at all): the three commands the tests run are done
// in process with zlib, with the same output ("gunzip -c F", "tar -tzf F" = one name per line, "tar -xOzf F member").
std::optional<std::string> gunzip_file(const std::string& path) {
    gzFile g = ::gzopen_w(stdfs::path(path).c_str(), "rb");
    if (g == nullptr) return std::nullopt;
    std::string out;
    std::array<char, 65536> buf{};
    int n = 0;
    while ((n = ::gzread(g, buf.data(), static_cast<unsigned>(buf.size()))) > 0) out.append(buf.data(), static_cast<std::size_t>(n));
    const bool ok = n == 0;
    ::gzclose(g);
    if (!ok) return std::nullopt;
    return out;
}
// ustar members (name = prefix "/" name; GNU 'L' long names honoured), regular files and folders.
std::optional<std::vector<std::pair<std::string, std::string>>> untar(const std::string& tar) {
    std::vector<std::pair<std::string, std::string>> out;
    std::string long_name;
    std::size_t pos = 0;
    const auto field = [&](std::size_t off, std::size_t len) {
        std::string s = tar.substr(pos + off, len);
        return s.substr(0, s.find('\0'));
    };
    while (pos + 512 <= tar.size()) {
        if (tar.compare(pos, 512, std::string(512, '\0')) == 0) break;
        const std::string size_text = field(124, 12);
        std::uint64_t size = 0;
        for (char c : size_text) {
            if (c == ' ') continue;
            if (c < '0' || c > '7') return std::nullopt;
            size = size * 8 + static_cast<std::uint64_t>(c - '0');
        }
        const char type = tar[pos + 156];
        std::string name = field(0, 100);
        if (const std::string prefix = field(345, 155); !prefix.empty()) name = prefix + "/" + name;
        if (!long_name.empty()) {
            name = long_name;
            long_name.clear();
        }
        const std::size_t data = pos + 512;
        if (data + size > tar.size()) return std::nullopt;
        if (type == 'L') {
            long_name = tar.substr(data, static_cast<std::size_t>(size));
            long_name = long_name.substr(0, long_name.find('\0'));
        } else {
            out.emplace_back(name, type == '0' || type == '\0' ? tar.substr(data, static_cast<std::size_t>(size)) : std::string());
        }
        pos = data + static_cast<std::size_t>((size + 511) / 512 * 512);
    }
    return out;
}
}   // namespace

ProgramRun run_program(const std::vector<std::string>& args) {
    ProgramRun res;
    if (args.size() == 3 && args[0] == "/usr/bin/gunzip" && args[1] == "-c") {
        if (auto plain = gunzip_file(args[2])) {
            res.out = std::move(*plain);
            res.rc = 0;
        }
        return res;
    }
    if ((args.size() == 3 && args[0] == "/usr/bin/tar" && args[1] == "-tzf") ||
        (args.size() == 4 && args[0] == "/usr/bin/tar" && args[1] == "-xOzf")) {
        auto plain = gunzip_file(args[2]);
        auto members = plain ? untar(*plain) : std::nullopt;
        if (!members) return res;
        bool found = args.size() == 3;
        for (const auto& [name, content] : *members) {
            if (args.size() == 3) res.out += name + "\n";
            else if (name == args[3]) {
                res.out += content;
                found = true;
            }
        }
        res.rc = found ? 0 : 1;
        return res;
    }
    // Anything else: through proc (stdout captured, stderr discarded), as posix_spawn below.
    proc::SpawnOptions o;
    o.argv = args;
    o.env = proc::Environment::from_parent({"SystemRoot", "SystemDrive", "windir", "TEMP", "TMP"});
    proc::CaptureLimits lim;
    lim.timeout = std::chrono::minutes(5);
    lim.head_bytes = 64 * 1024 * 1024;
    lim.tail_bytes = 0;
    auto r = proc::run_capture(std::move(o), lim);
    if (!r || r->timed_out) return res;
    res.out = std::move(r->head);
    res.rc = r->status.exited ? r->status.code : -1;
    return res;
}
#else
ProgramRun run_program(const std::vector<std::string>& args) {
    ProgramRun res;
    if (args.empty()) return res;
    int out[2];
    if (::pipe(out) != 0) return res;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, out[1], 1);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&fa, out[0]);
    std::vector<std::string> copy = args;
    std::vector<char*> argv;
    for (auto& a : copy) argv.push_back(a.data());
    argv.push_back(nullptr);
    std::vector<std::string> env{"PATH=/usr/bin:/bin", "LANG=en_US.UTF-8"};
    std::vector<char*> envp;
    for (auto& e : env) envp.push_back(e.data());
    envp.push_back(nullptr);
    pid_t pid = -1;
    const int rc = posix_spawn(&pid, copy[0].c_str(), &fa, nullptr, argv.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    ::close(out[1]);
    if (rc != 0) {
        ::close(out[0]);
        return res;
    }
    std::array<char, 4096> buf{};
    for (;;) {
        const ssize_t n = ::read(out[0], buf.data(), buf.size());
        if (n <= 0) break;
        res.out.append(buf.data(), static_cast<std::size_t>(n));
    }
    ::close(out[0]);
    int status = 0;
    ::waitpid(pid, &status, 0);
    res.rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return res;
}
#endif

void install_fixture(std::string_view name, const std::string& dest) {
    std::error_code ec;
    stdfs::create_directories(dest, ec);
    stdfs::copy(stdfs::path(fixtures()) / name, dest, stdfs::copy_options::recursive | stdfs::copy_options::overwrite_existing, ec);
    for (const auto& e : stdfs::recursive_directory_iterator(dest, ec)) {
        const auto& p = e.path();
        if (p.extension() != ".gz") continue;
        auto plain = run_program({"/usr/bin/gunzip", "-c", p.string()});
        std::FILE* f = std::fopen(p.parent_path().append(p.stem().string()).string().c_str(), "wb");
        if (f) {
            std::fwrite(plain.out.data(), 1, plain.out.size(), f);
            std::fclose(f);
        }
        stdfs::remove(p, ec);
    }
}

Json upgraded_folder_checks(const std::string& folder) {
    Json out = Json::object();
    {
        auto db = db::Database::open(folder + "/astrala.db");
        if (!db) return out;
        auto applied = db::apply_core_schema(*db);   // what Python's DB() did on opening it
        out.set("user_version_ok", Json(applied.has_value() && applied->user_version == 3));
        bool chat_ok = false;
        if (auto row = db->one("SELECT user_id, transcript FROM sessions WHERE id='old-chat'"); row && *row) {
            auto t = Json::parse(std::string((**row).text_or("transcript", ""))).value_or(Json());
            chat_ok = (**row).text_or("user_id", "") == "owner" && t["messages"][0]["content"].str() == "hello from 2.x";
        }
        out.set("chat_ok", Json(chat_ok));
        auto replies = db->one("SELECT user_id FROM replies");
        out.set("replies_ok", Json(replies && *replies && (**replies).text_or("user_id", "") == "owner"));
        auto kb = db->one("SELECT COUNT(*) n FROM kb_sources");
        out.set("kb_ok", Json(kb && *kb && (**kb).int_or("n", -1) == 1));
    }
    std::vector<std::string> backups;
    std::error_code ec;
    for (const auto& e : stdfs::directory_iterator(folder + "/backups", ec))
        if (e.path().extension() == ".tgz") backups.push_back(e.path().string());
    std::ranges::sort(backups);
    out.set("backups", Json(static_cast<std::int64_t>(backups.size())));
    if (!backups.empty()) {
        const auto list = run_program({"/usr/bin/tar", "-tzf", backups[0]});
        std::vector<std::string> names;
        for (std::size_t pos = 0; pos < list.out.size();) {
            const auto nl = list.out.find('\n', pos);
            names.push_back(list.out.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
            pos = nl == std::string::npos ? list.out.size() : nl + 1;
        }
        auto has = [&](std::string_view n) { return std::ranges::find(names, n) != names.end(); };
        const bool agents = std::ranges::any_of(names, [](const std::string& n) { return n.starts_with("agents"); });
        out.set("backup_names_ok", Json(list.rc == 0 && has("orrery.db") && has("models.ini") && has("config.json") && agents));
        const auto head = run_program({"/usr/bin/tar", "-xOzf", backups[0], "orrery.db"});
        out.set("backup_db_ok", Json(head.out.size() >= 16 && head.out.compare(0, 16, std::string("SQLite format 3\0", 16)) == 0));
    }
    return out;
}

// ------------------------------------------------------------------------------------------------ Idp
Idp& Idp::get() {
    static Idp idp;
    return idp;
}

#if ASTRALA_WINDOWS
namespace {
struct WinIdp {   // Idp::process_ on Windows
    proc::Process process;
    proc::UniqueFd in;
};
}   // namespace

Idp::Idp() {
    proc::SpawnOptions o;
    const std::string program = std::string(ASTRALA_AX_FAKE_IDP) + ".exe";   // fake_idp.cpp
    o.argv = {program, std::to_string(kIdpPort)};
    o.env = proc::Environment::scrubbed_parent();
    o.env.inherit("ASTRALA_TEST_OIDC_SECRET");   // named explicitly: the scrubbed parent drops *SECRET*
    o.in = proc::Stdio::pipe();
    o.out = proc::Stdio::pipe();
    o.err = proc::Stdio::null();   // the provider's messages about cut connections
    auto p = proc::Process::spawn(o);
    if (!p) return;
    auto w = std::make_shared<WinIdp>(WinIdp{std::move(*p), {}});
    w->in = w->process.take_stdin();
    proc::UniqueFd out = w->process.take_stdout();
    std::string line;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    std::array<char, 1> c{};
    while (std::chrono::steady_clock::now() < until) {
        auto ready = proc::wait_readable(out.get(), std::chrono::milliseconds(200));
        if (!ready) break;
        if (!*ready) continue;
        auto n = proc::read_some(out.get(), c);
        if (!n || (*n && **n == 0)) break;
        if (!*n) continue;
        if (c[0] == '\n') break;
        line.push_back(c[0]);
    }
    if (line != "ready") return;   // ~WinIdp ends the process
    pid_ = static_cast<int>(w->process.pid());
    process_ = std::move(w);
}

Idp::~Idp() {
    if (!process_) return;
    auto* w = static_cast<WinIdp*>(process_.get());
    w->in = proc::UniqueFd();   // the provider stops when its stdin closes
    (void)w->process.wait_for(std::chrono::milliseconds(5000));
    (void)w->process.stop(std::chrono::milliseconds(0));
    process_.reset();
}
#else
Idp::Idp() {
    int in[2], out[2];
    if (::pipe(in) != 0 || ::pipe(out) != 0) return;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, in[0], 0);
    posix_spawn_file_actions_adddup2(&fa, out[1], 1);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);   // the provider's messages about cut connections
    posix_spawn_file_actions_addclose(&fa, in[1]);
    posix_spawn_file_actions_addclose(&fa, out[0]);
    const std::string program = ASTRALA_AX_FAKE_IDP;   // fake_idp.cpp
    const std::string port = std::to_string(kIdpPort);
    std::vector<std::string> args{program, port};
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    pid_t pid = -1;
    const int rc = posix_spawn(&pid, program.c_str(), &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    ::close(in[0]);
    ::close(out[1]);
    if (rc != 0) {
        ::close(in[1]);
        ::close(out[0]);
        return;
    }
    pid_ = pid;
    stdin_fd_ = in[1];
    std::string line;
    char c = 0;
    while (::read(out[0], &c, 1) == 1 && c != '\n') line.push_back(c);
    ::close(out[0]);
    if (line != "ready") {
        ::kill(pid_, SIGTERM);
        ::waitpid(pid_, nullptr, 0);
        pid_ = -1;
    }
}

Idp::~Idp() {
    if (pid_ <= 0) return;
    ::close(stdin_fd_);   // the provider stops when its stdin closes
    for (int i = 0; i < 50; ++i) {
        if (::waitpid(pid_, nullptr, WNOHANG) == pid_) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    ::kill(pid_, SIGKILL);
    ::waitpid(pid_, nullptr, 0);
}
#endif

std::string Idp::issuer() const { return std::format("http://127.0.0.1:{}", kIdpPort); }

void Idp::knobs(const Json& changes, bool reset) {
    Json body = changes.is_object() ? changes : Json::object();
    if (reset) body.set("reset", Json(true));
    (void)testing::http_request(kIdpPort, "POST", "/_knobs", body.dump());
}

Json Idp::stats() { return testing::http_request(kIdpPort, "GET", "/_stats").json(); }

// ------------------------------------------------------------------------------------------------ App
App::App(AppOptions options) {
    folder_ = options.folder.empty() ? scratch(options.name) : options.folder;
    Json server = Json::object({{"allow_insecure_http", Json(true)}, {"public_url", Json("http://localhost")}});
    for (const auto& [k, v] : options.server.members()) server.set(k, v);
    Json cfg = Json::object({{"mode", Json("server")}, {"server", server}, {"auth", options.auth}});
    auto config = app::config_from_json(std::move(cfg), "");
    if (!config) {
        error_ = config.error().message;
        return;
    }
    app::Paths paths = app::resolve_paths(repo_root());
    paths.data = folder_ + "/data";
    paths.workspace = folder_ + "/workspace";
    paths.models = folder_ + "/models";
    for (auto* p : {&paths.chats_legacy, &paths.uploads, &paths.agents, &paths.runtime, &paths.logs, &paths.lora, &paths.kb_files,
                    &paths.icons, &paths.backups}) {
        *p = paths.data + p->substr(p->rfind('/'));
    }
    paths.db_path = paths.data + "/astrala.db";
    paths.legacy_db_path = paths.data + "/orrery.db";
    paths.presets_path = paths.data + "/models.ini";
    paths.config_path = paths.data + "/config.json";
    app::ServerArgs args;
    args.host = "127.0.0.1";
    args.port = 0;
    // The sign-in feature as register.cpp installs it, with the low test scrypt cost and a log capture.
    auth_feature_ = std::make_unique<app::Feature>(astrala_feature_auth());
    auth_feature_->install = [this](app::Routes& routes, app::Services& svc) -> Status {
        auto templates = feat_auth::pages::load(svc.paths().root);
        if (!templates) return std::unexpected(templates.error());
        feat_auth::AuthCore::Options o;
        o.scrypt = crypto::ScryptParams{1U << 4, 8, 1};
        auto made = feat_auth::AuthCore::create(svc.config(), svc.db(), o);
        if (!made) return std::unexpected(made.error());
        core_ = std::move(*made);
        core_->set_logger([this](app::LogLevel, std::string_view m) {
            std::scoped_lock lock(log_mutex_);
            logs_.emplace_back(m);
        });
        core_->set_templates(std::make_shared<const textlib::Templates>(std::move(*templates)));
        core_->users().set_seat_check([svc = &svc](const Json& account) -> std::optional<feat_auth::AuthError> {
            if (auto r = svc->check_before_seat(account)) return feat_auth::AuthError{"license_seats", r->message, r->status, 0};
            return std::nullopt;
        });
        if (auto st = svc.provide<app::AuthService>(core_); !st) return st;
        if (auto st = svc.provide<feat_auth::AuthCore>(core_); !st) return st;
        return feat_auth::routes::install(routes, *core_);
    };
    std::vector<const app::Feature*> features{auth_feature_.get(), &astrala_feature_authx()};
#if ASTRALA_AX_HAVE_LOCALMODELS
    if (options.models) {
        features.push_back(&astrala_feature_providers());
        for (const auto* f : astrala_features_localmodels()) features.push_back(f);
    }
#endif
    auto created = app::Application::create(std::move(*config), paths, args, features);
    if (!created) {
        error_ = created.error().message;
        return;
    }
    app_ = std::move(*created);
    if (!app_->feature_report().errors.empty()) error_ = app_->feature_report().errors.front().first + ": " + app_->feature_report().errors.front().second;
    oidc().set_logger([this](app::LogLevel, std::string_view m) {
        std::scoped_lock lock(log_mutex_);
        logs_.emplace_back(m);
    });
    if (auto st = app_->listen(); !st) {
        error_ = st.error().message;
        app_.reset();
        return;
    }
    app_->startup();
    astrala::testing::wait_first_cleanup(*app_);
}

App::~App() {
    if (app_) app_->shutdown();
    app_.reset();
}

feat_authx::OIDC& App::oidc() { return *app_->services().find<feat_authx::OIDC>(); }

std::vector<std::string> App::log_lines() {
    std::scoped_lock lock(log_mutex_);
    return logs_;
}

std::string App::last_failure() {
    std::scoped_lock lock(log_mutex_);
    for (auto it = logs_.rbegin(); it != logs_.rend(); ++it) {
        const auto at = it->find("single sign-on failed (");
        if (at == std::string::npos) continue;
        const auto start = at + 23;
        return it->substr(start, it->find(')', start) - start);
    }
    return {};
}

std::string App::make_user(std::string_view email, std::string_view role, bool verified) {
    feat_auth::Users::CreateOptions o;
    o.role = Json(role);
    o.password = std::string(kPw);
    o.email_verified = verified;
    auto u = core_->users().create(Json(email), o);
    return u ? (*u)["id"].str() : std::string();
}

std::int64_t App::count(std::string_view sql) {
    auto r = core_->db().one(sql);
    if (!r || !*r) return -1;
    return (*r)->at(0).as_int().value_or(-1);
}

// ------------------------------------------------------------------------------------------------ Browser
HttpReply Browser::send(std::string_view method, std::string_view target, std::string_view body, std::string_view headers) {
    std::string head(headers);
    if (!cookies_.empty()) {
        std::string c;
        for (const auto& [k, v] : cookies_) c += (c.empty() ? "" : "; ") + k + "=" + v;
        head += "Cookie: " + c + "\r\n";
    }
    if (!csrf.empty() && method != "GET") head += "X-CSRF-Token: " + csrf + "\r\n";
    auto r = testing::http_request(app_->port(), method, target, body, head);
    absorb(r);
    return r;
}

void Browser::absorb(const HttpReply& r) {
    for (const auto& [k, v] : r.headers) {
        if (k != "set-cookie") continue;
        const auto eq = v.find('=');
        const auto semi = v.find(';');
        const std::string name = v.substr(0, eq);
        const std::string value = v.substr(eq + 1, semi == std::string::npos ? std::string::npos : semi - eq - 1);
        if (v.find("Max-Age=0") != std::string::npos || v.find("max-age=0") != std::string::npos) cookies_.erase(name);
        else cookies_[name] = value;
    }
}

HttpReply Browser::get(std::string_view target, std::string_view extra) { return send("GET", target, {}, extra); }
HttpReply Browser::post_json(std::string_view target, const Json& body, std::string_view extra) {
    return send("POST", target, body.dump(), std::string("Content-Type: application/json\r\n") + std::string(extra));
}
HttpReply Browser::post_form(std::string_view target, std::string_view body, std::string_view extra) {
    return send("POST", target, body, std::string("Content-Type: application/x-www-form-urlencoded\r\n") + std::string(extra));
}
HttpReply Browser::post_raw(std::string_view target, std::string_view body, std::string_view ctype, std::string_view extra) {
    return send("POST", target, body, std::format("Content-Type: {}\r\n{}", ctype, extra));
}
HttpReply Browser::del(std::string_view target, const Json& body, std::string_view extra) {
    if (body.is_null()) return send("DELETE", target, {}, extra);
    return send("DELETE", target, body.dump(), std::string("Content-Type: application/json\r\n") + std::string(extra));
}

bool Browser::sign_in(std::string_view email, std::string_view password) {
    auto r = post_json("/auth/login", Json::object({{"email", Json(email)}, {"password", Json(password)}}));
    if (r.status != 200) return false;
    csrf = r.jstr("csrf");
    return true;
}

std::optional<std::string> Browser::cookie(std::string_view name) const {
    auto it = cookies_.find(std::string(name));
    if (it == cookies_.end()) return std::nullopt;
    return it->second;
}

// ------------------------------------------------------------------------------------------------ helpers
HttpReply idp_get(std::string_view path_and_query) { return testing::http_request(kIdpPort, "GET", path_and_query); }

std::string path_of(std::string_view url, std::uint16_t* port) {
    auto s = url.find("://");
    if (s == std::string_view::npos) return std::string(url);
    const auto slash = url.find('/', s + 3);
    const std::string_view host = url.substr(s + 3, slash - s - 3);
    if (port) {
        const auto c = host.rfind(':');
        *port = c == std::string_view::npos ? 80 : static_cast<std::uint16_t>(std::stoi(std::string(host.substr(c + 1))));
    }
    return slash == std::string_view::npos ? std::string("/") : std::string(url.substr(slash));
}

std::string query_param(std::string_view url, std::string_view name) {
    const auto q = url.find('?');
    std::string_view rest = q == std::string_view::npos ? url : url.substr(q + 1);
    while (!rest.empty()) {
        const auto amp = rest.find('&');
        const std::string_view piece = rest.substr(0, amp);
        const auto eq = piece.find('=');
        if (piece.substr(0, eq) == name) {
            std::string out;
            const std::string_view v = eq == std::string_view::npos ? std::string_view() : piece.substr(eq + 1);
            for (std::size_t i = 0; i < v.size(); ++i) {
                if (v[i] == '+') out.push_back(' ');
                else if (v[i] == '%' && i + 2 < v.size()) {
                    out.push_back(static_cast<char>(std::stoi(std::string(v.substr(i + 1, 2)), nullptr, 16)));
                    i += 2;
                } else out.push_back(v[i]);
            }
            return out;
        }
        if (amp == std::string_view::npos) break;
        rest = rest.substr(amp + 1);
    }
    return {};
}

std::string urlenc(std::string_view s) { return feat_auth::detail::quote_all(s); }

std::string form_token_of(const std::string& html) {
    static const std::regex re(R"re(name="form_token" value="([^"]+)")re");
    std::smatch m;
    return std::regex_search(html, m, re) ? m[1].str() : std::string();
}

HttpReply sso(Browser& b, std::string_view provider, std::string_view next) {
    std::string target = std::format("/auth/oidc/{}/start", provider);
    if (!next.empty()) target += "?next=" + urlenc(next);
    auto start = b.get(target);
    if (start.status != 302) return start;
    auto auth = idp_get(path_of(start.header("location")));
    if (auth.status != 302) return auth;
    return b.get(path_of(auth.header("location")));
}

Json mock_provider(Json overrides) {
    Json p = Json::object({{"id", Json("mock")}, {"preset", Json("generic")}, {"name", Json("Mock IdP")},
                           {"issuer", Json(Idp::get().issuer())}, {"client_id", Json(kClientId)},
                           {"client_secret_env", Json("ASTRALA_TEST_OIDC_SECRET")}});
    for (const auto& [k, v] : overrides.members()) {
        if (v.is_null()) p.erase(k);
        else p.set(k, v);
    }
    return p;
}

Json auth_with(Json provider, Json extra) {
    Json a = Json::object({{"oidc", Json(Json::Array{std::move(provider)})}});
    for (const auto& [k, v] : extra.members()) a.set(k, v);
    return a;
}

}   // namespace axtest
