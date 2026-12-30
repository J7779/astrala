#include "support.hpp"

#if ASTRALA_WINDOWS
#include "astrala/proc/guardian.hpp"
#include "astrala/proc/process.hpp"
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <array>
#include <fstream>
#include <mutex>
#include <sstream>

#include "test.hpp"

#if !ASTRALA_WINDOWS
extern char** environ;
#endif

namespace astrala::tls::testing {
namespace {

#if ASTRALA_WINDOWS
// Windows: openssl.exe next to the test program (the MSYS2 CLANG64 build; copied there with the DLLs).
std::string openssl_program() {
    auto exe = astrala::proc::current_executable();
    if (!exe) return "openssl.exe";
    const auto u8 = (exe->parent_path() / "openssl.exe").u8string();
    return std::string(u8.begin(), u8.end());
}
const std::string kOpenssl = openssl_program();
#else
constexpr const char* kOpenssl = "/usr/bin/openssl";
#endif

void write_text(const stdfs::path& p, std::string_view text) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
}

void ossl(const std::vector<std::string>& args) {
    std::vector<std::string> argv{kOpenssl};
    argv.insert(argv.end(), args.begin(), args.end());
    const auto r = run(argv, std::chrono::seconds(60));
    if (r.exit_code != 0) std::fputs(std::format("openssl failed: {}\n", r.output).c_str(), stderr);
    REQUIRE(r.exit_code == 0);
}

}   // namespace

#if ASTRALA_WINDOWS
// Windows: the proc library (CreateProcessW, no shell), stdout and stderr merged, killed after `timeout`.
RunResult run(const std::vector<std::string>& argv, std::chrono::milliseconds timeout, const std::string& input) {
    RunResult out;
    astrala::proc::SpawnOptions o;
    o.argv = argv;
    o.env = astrala::proc::Environment::scrubbed_parent();
    astrala::proc::CaptureLimits limits;
    limits.timeout = timeout;
    limits.head_bytes = 64u << 20;
    limits.tail_bytes = 0;
    limits.stdin_data = input;
    auto r = astrala::proc::run_capture(std::move(o), limits);
    if (!r) {
        out.output = "spawn failed: " + r.error().message;
        return out;
    }
    out.output = r->head + r->tail;
    out.exit_code = r->timed_out || !r->status.exited ? -1 : r->status.code;
    return out;
}
#else
RunResult run(const std::vector<std::string>& argv, std::chrono::milliseconds timeout, const std::string& input) {
    RunResult out;
    std::array<int, 2> outp{-1, -1}, inp{-1, -1};
    if (pipe(outp.data()) != 0 || pipe(inp.data()) != 0) return out;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, inp[0], 0);
    posix_spawn_file_actions_adddup2(&fa, outp[1], 1);
    posix_spawn_file_actions_adddup2(&fa, outp[1], 2);
    posix_spawn_file_actions_addclose(&fa, inp[1]);
    posix_spawn_file_actions_addclose(&fa, outp[0]);
    std::vector<std::string> args = argv;
    std::vector<char*> cargs;
    for (auto& a : args) cargs.push_back(a.data());
    cargs.push_back(nullptr);
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, cargs[0], &fa, nullptr, cargs.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    close(inp[0]);
    close(outp[1]);
    if (rc != 0) {
        close(inp[1]);
        close(outp[0]);
        out.output = "spawn failed";
        return out;
    }
    if (!input.empty()) (void)!write(inp[1], input.data(), input.size());
    close(inp[1]);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    bool killed = false;
    while (true) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) {
            kill(pid, SIGKILL);
            killed = true;
            break;
        }
        pollfd p{outp[0], POLLIN, 0};
        if (poll(&p, 1, static_cast<int>(std::min<long long>(left.count(), 200))) <= 0) continue;
        std::array<char, 4096> buf{};
        const auto n = read(outp[0], buf.data(), buf.size());
        if (n <= 0) break;
        out.output.append(buf.data(), static_cast<std::size_t>(n));
    }
    close(outp[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    out.exit_code = killed ? -1 : (WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return out;
}
#endif

const stdfs::path& scratch() {
    static const stdfs::path dir = [] {
        stdfs::path d(ASTRALA_TLS_SCRATCH);
        stdfs::create_directories(d);
        return d;
    }();
    return dir;
}

std::string read_text(const stdfs::path& p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void ensure_certs() {
    static std::once_flag once;
    static bool ok = false;
    std::call_once(once, [] {
        const auto d = scratch();
        auto p = [&](const char* n) { return (d / n).string(); };
        write_text(d / "leaf.ext", "basicConstraints=CA:FALSE\nkeyUsage=digitalSignature,keyEncipherment\n"
                                   "extendedKeyUsage=serverAuth\nsubjectAltName=DNS:localhost,IP:127.0.0.1\n");
        write_text(d / "ca.ext", "basicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign,cRLSign\n");
        // root CA (P-256, self-signed)
        ossl({"ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", p("ca_sec1.key")});
        ossl({"req", "-new", "-x509", "-sha256", "-key", p("ca_sec1.key"), "-out", p("ca.crt"), "-days", "3", "-subj", "/CN=Astrala Test Root",
              "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign"});
        // intermediate CA
        ossl({"ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", p("inter_sec1.key")});
        ossl({"req", "-new", "-key", p("inter_sec1.key"), "-out", p("inter.csr"), "-subj", "/CN=Astrala Test Intermediate"});
        ossl({"x509", "-req", "-sha256", "-in", p("inter.csr"), "-CA", p("ca.crt"), "-CAkey", p("ca_sec1.key"), "-CAserial", p("ca.srl"), "-CAcreateserial",
              "-out", p("inter.crt"), "-days", "3", "-extfile", p("ca.ext")});
        // RSA leaf issued by the root
        ossl({"genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", p("rsa.key")});
        ossl({"rsa", "-in", p("rsa.key"), "-out", p("rsa_trad.key")});
        ossl({"req", "-new", "-key", p("rsa.key"), "-out", p("rsa.csr"), "-subj", "/CN=localhost"});
        ossl({"x509", "-req", "-sha256", "-in", p("rsa.csr"), "-CA", p("ca.crt"), "-CAkey", p("ca_sec1.key"), "-CAserial", p("ca.srl"), "-CAcreateserial",
              "-out", p("rsa.crt"), "-days", "3", "-extfile", p("leaf.ext")});
        // EC leaf issued by the intermediate
        ossl({"ecparam", "-name", "prime256v1", "-genkey", "-noout", "-out", p("ec_sec1.key")});
        ossl({"pkcs8", "-topk8", "-nocrypt", "-in", p("ec_sec1.key"), "-out", p("ec.key")});
        ossl({"req", "-new", "-key", p("ec_sec1.key"), "-out", p("ec.csr"), "-subj", "/CN=localhost"});
        ossl({"x509", "-req", "-sha256", "-in", p("ec.csr"), "-CA", p("inter.crt"), "-CAkey", p("inter_sec1.key"), "-CAserial", p("inter.srl"), "-CAcreateserial",
              "-out", p("ec.crt"), "-days", "3", "-extfile", p("leaf.ext")});
        write_text(d / "ec_chain.crt", read_text(d / "ec.crt") + read_text(d / "inter.crt"));
        write_text(d / "ec_chain_reversed.crt", read_text(d / "inter.crt") + read_text(d / "ec.crt"));
        // encrypted and unrelated keys
        ossl({"pkcs8", "-topk8", "-v2", "aes-256-cbc", "-in", p("rsa.key"), "-out", p("rsa_enc_pkcs8.key"), "-passout", "pass:testpass"});
        ossl({"rsa", "-aes256", "-in", p("rsa.key"), "-out", p("rsa_enc_trad.key"), "-passout", "pass:testpass"});
        ossl({"genpkey", "-algorithm", "RSA", "-pkeyopt", "rsa_keygen_bits:2048", "-out", p("other.key")});
        ok = true;
    });
    REQUIRE(ok);
}

#if ASTRALA_WINDOWS
// Windows: next to the test program (the build path is not a Windows path when the tests run elsewhere).
std::string client_program() {
    auto exe = astrala::proc::current_executable();
    if (!exe) return ASTRALA_TLS_CLIENT;
    const auto u8 = (exe->parent_path() / "astrala-tls-test-client.exe").u8string();
    return std::string(u8.begin(), u8.end());
}
#else
std::string client_program() { return ASTRALA_TLS_CLIENT; }
#endif

}   // namespace astrala::tls::testing
