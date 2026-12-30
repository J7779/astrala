// TLS through the pinned connection: the client connects to the checked address but presents the real host name
// (SNI) and Host header and verifies the certificate for that name (netguard.safe_fetch's sni_hostname). A throwaway
// CA and leaf certificate are made with the system's /usr/bin/openssl in the scratch folder; the server is
// tls_server.cpp (the project's TLS listener) on 127.0.0.1.
#include <fstream>
#include <string>

#include "support.hpp"
#include "test.hpp"

using namespace nt;

namespace {

constexpr std::uint16_t kTlsPort = 18170;

bool make_certs(const std::filesystem::path& dir) {
    {
        std::ofstream cnf(dir / "ca.cnf");
        cnf << "[req]\ndistinguished_name=dn\n[dn]\n[ca]\nbasicConstraints=critical,CA:TRUE\n"
               "keyUsage=critical,keyCertSign,cRLSign\n[leaf]\nbasicConstraints=critical,CA:FALSE\n"
               "keyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\n"
               "subjectAltName=DNS:example.com\n";
    }
    const std::string d = dir.string();
#if ASTRALA_WINDOWS
    const std::string ssl = beside_test("openssl.exe");   // the MSYS2 CLANG64 openssl.exe, copied next to the tests
#else
    const std::string ssl = "/usr/bin/openssl";
#endif
    return run_program({ssl, "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", d + "/ca.key", "-out", d + "/ca.pem",
                        "-days", "2", "-subj", "/CN=Astrala Test CA", "-config", d + "/ca.cnf", "-extensions", "ca"})
                   .status == 0 &&
           run_program({ssl, "req", "-newkey", "rsa:2048", "-nodes", "-keyout", d + "/leaf.key", "-out", d + "/leaf.csr", "-subj",
                        "/CN=example.com", "-config", d + "/ca.cnf"})
                   .status == 0 &&
           run_program({ssl, "x509", "-req", "-in", d + "/leaf.csr", "-CA", d + "/ca.pem", "-CAkey", d + "/ca.key",
                        "-CAserial", d + "/ca.srl", "-CAcreateserial", "-out", d + "/leaf.pem", "-days", "2", "-extfile", d + "/ca.cnf", "-extensions", "leaf"})
                   .status == 0;
}

}   // namespace

TEST(tls_keeps_sni_and_host_while_pinned) {
    const auto dir = scratch("tls");
    REQUIRE(make_certs(dir));
    REQUIRE(!tls_server_program().empty());   // built with the tls library (tls_server.cpp)
    Child server({tls_server_program(), std::to_string(kTlsPort), (dir / "leaf.pem").string(),
                  (dir / "leaf.key").string()});
    REQUIRE(server.ok());
    REQUIRE(wait_port(kTlsPort));
    const auto info = curl_info();
    std::fputs(std::format("  libcurl {} TLS {} HTTP/2 {}\n", info.version, info.ssl_backend, info.http2).c_str(), stderr);

    auto dns = std::make_shared<FakeResolver>();
    dns->set("example.com", {kPublicV4});
    dns->set("other.example", {kPublicV4});
    ClientOptions o;
    o.resolver = dns;
    o.test = Seam{kTlsPort}.seam();
    o.test.ca_file = (dir / "ca.pem").string();
    const Client client(Policy::public_only(), o);
    Request req;
    req.url = "https://example.com/";
    auto r = client.fetch(req, Limits{});
    if (!r) std::fputs(std::format("  https error: {}\n", r.error().message).c_str(), stderr);
    REQUIRE(r.has_value());
    CHECK_EQ(r->body, std::string("sni=example.com;host=example.com"));
    CHECK_EQ(r->peer, std::string(kPublicV4));

    // The certificate is for example.com: another name on the same address fails verification.
    req.url = "https://other.example/";
    auto wrong = client.fetch(req, Limits{});
    REQUIRE(!wrong.has_value());
    CHECK_EQ(wrong.error().code, std::string("io"));

    // Without the test trust anchor the private CA is not trusted: verification is never off.
    ClientOptions plain = o;
    plain.test.ca_file.clear();
    req.url = "https://example.com/";
    auto untrusted = Client(Policy::public_only(), plain).fetch(req, Limits{});
    REQUIRE(!untrusted.has_value());
    CHECK_EQ(untrusted.error().code, std::string("io"));
}
