// Rough benchmark (not a ctest): http_bench <port>. Requests/s for GET /json over keep-alive connections, and time to
// the first SSE byte of GET /sse, against a running http_interop_server.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <format>
#include <string>
#include <thread>
#include <vector>

#include "client.hpp"

using namespace testclient;

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    const auto port = static_cast<std::uint16_t>(std::stoi(argv[1]));
    for (int threads : {1, 4, 16}) {
        std::atomic<long> done{0};
        std::atomic<bool> stop{false};
        {
            std::vector<std::jthread> ts;
            for (int t = 0; t < threads; ++t) {
                ts.emplace_back([&] {
                    Fd fd = connect_to(port);
                    std::string buf;
                    const std::string req = get("/json");
                    while (!stop) {
                        if (!send_all(fd, req)) return;
                        // blocking reads until one whole response (head + Content-Length body) is in
                        for (;;) {
                            const auto end = buf.find("\r\n\r\n");
                            if (end != std::string::npos) {
                                const auto cl = buf.find("Content-Length: ");
                                const std::size_t n = cl == std::string::npos ? 0 : std::stoul(buf.substr(cl + 16));
                                if (buf.size() >= end + 4 + n) {
                                    if (!buf.starts_with("HTTP/1.1 200")) return;
                                    buf.erase(0, end + 4 + n);
                                    break;
                                }
                            }
                            std::array<char, 4096> b{};
                            const auto got = tsock::recv(fd.get(), b.data(), b.size(), 0);
                            if (got <= 0) {   // the server ends a connection after 10000 requests: reconnect
                                fd = connect_to(port);
                                buf.clear();
                                if (!send_all(fd, req)) return;
                                continue;
                            }
                            buf.append(b.data(), static_cast<std::size_t>(got));
                        }
                        ++done;
                    }
                });
            }
            std::this_thread::sleep_for(std::chrono::seconds(3));
            stop = true;
        }
        std::printf("%s\n", std::format("GET /json keep-alive, {:2} connections: {:.0f} requests/s", threads, static_cast<double>(done.load()) / 3.0).c_str());
    }
    std::vector<double> ttfb;
    for (int i = 0; i < 50; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        Fd fd = connect_to(port);
        send_all(fd, get("/sse", "Connection: close\r\n"));
        std::string got;
        while (got.find("data: ") == std::string::npos) {
            auto more = read_some(fd, std::chrono::milliseconds(1));
            got += more;
        }
        ttfb.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    std::sort(ttfb.begin(), ttfb.end());
    std::printf("%s\n", std::format("SSE time to first event (connect + request): median {:.3f} ms, max {:.3f} ms", ttfb[25], ttfb.back()).c_str());
    return 0;
}
