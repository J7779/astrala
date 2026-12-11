// Test helpers for astrala_tls: scratch folder, throwaway certificates made with /usr/bin/openssl, child processes
// (argv only), and the TLS client program (astrala-tls-test-client, tests/tls/client_main.cpp).
#pragma once

#include "http/tsock.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace astrala::tls::testing {

namespace stdfs = std::filesystem;

// Ports for this library's tests (127.0.0.1 only).
inline constexpr std::uint16_t kPortBase = 18350;   // ..18399

// Flags for ::send on test sockets: MSG_NOSIGNAL where SO_NOSIGPIPE does not exist (Linux); the macOS tests set
// SO_NOSIGPIPE on the socket instead.
inline constexpr int kSendFlags = tsock::kNoSignal;

struct RunResult {
    int exit_code = -1;   // -1: did not finish in time (killed)
    std::string output;   // stdout + stderr
};

// Runs argv[0] with argv (no shell), feeding `input` to stdin; kills it after `timeout`.
RunResult run(const std::vector<std::string>& argv, std::chrono::milliseconds timeout = std::chrono::seconds(30),
              const std::string& input = {});

// The scratch folder for this build configuration (created).
const stdfs::path& scratch();

// Certificates (made once per process): an EC P-256 root CA, an EC intermediate CA, and leaves for localhost and
// 127.0.0.1. Paths under scratch():
//   ca.crt                      root (trust anchor for clients)
//   rsa.crt  rsa.key (PKCS#8)  rsa_trad.key (PKCS#1)      RSA-2048 leaf issued by the root
//   ec.crt   ec.key  (PKCS#8)  ec_sec1.key (SEC1)          P-256 leaf issued by the intermediate
//   ec_chain.crt  (ec.crt + inter.crt)  ec_chain_reversed.crt (inter.crt + ec.crt)
//   rsa_enc_pkcs8.key, rsa_enc_trad.key   encrypted keys; other.key  an unrelated RSA key
// Fails the calling test (REQUIRE) if openssl fails.
void ensure_certs();
std::string read_text(const stdfs::path& p);

// The TLS client program of this build (tests/tls/client_main.cpp; commands and outputs listed there).
std::string client_program();

}   // namespace astrala::tls::testing
