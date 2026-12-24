/**
 * @file bench/bench_tls.cpp
 * @brief `bench_tls [uring]`: TLS for clients. The server is OpenSSL as it is, in a thread of its own.
 *
 * Allocations are those of the client, OpenSSL's included.
 */
#include "bench_loop.hpp"

#include <qbuem/core/dispatcher.hpp>
#include <qbuem/http/fetch.hpp>
#include <qbuem/transport/plain_transport.hpp>
#include <qbuem/transport/tls_transport.hpp>

#include <openssl/pem.h>
#include <openssl/x509v3.h>

#include <csignal>
#include <cstdlib>
#include <netinet/in.h>
#include <netinet/tcp.h>

using namespace qbuem;

namespace {

thread_local bool t_is_server = false;

/// A certificate for "localhost" that signs itself.
struct Certificate {
  EVP_PKEY *key = EVP_EC_gen("P-256");
  X509 *x509 = X509_new();
  Certificate() {
    X509_set_version(x509, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x509), 1);
    X509_gmtime_adj(X509_getm_notBefore(x509), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x509), 86400);
    X509_set_pubkey(x509, key);
    X509_NAME *name = X509_NAME_new();
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("bench"), -1, -1, 0);
    X509_set_subject_name(x509, name);
    X509_set_issuer_name(x509, name);
    X509_NAME_free(name);
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, x509, x509, nullptr, nullptr, 0);
    X509_EXTENSION *e = X509V3_EXT_conf_nid(nullptr, &ctx, NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1");
    X509_add_ext(x509, e, -1);
    X509_EXTENSION_free(e);
    X509_sign(x509, key, EVP_sha256());
  }
  Certificate(const Certificate &) = delete;
  Certificate &operator=(const Certificate &) = delete;
  ~Certificate() {
    X509_free(x509);
    EVP_PKEY_free(key);
  }
};

/// Answers each piece it reads: with the same, or with a response of HTTP.
class Server {
public:
  Server(const Certificate *cert, bool http, int cpu) : ctx_(SSL_CTX_new(TLS_server_method())) {
    SSL_CTX_use_certificate(ctx_, cert->x509);
    SSL_CTX_use_PrivateKey(ctx_, cert->key);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t n = sizeof a;
    if (bind(listener_, reinterpret_cast<sockaddr *>(&a), n) != 0 || listen(listener_, 64) != 0) std::abort();
    getsockname(listener_, reinterpret_cast<sockaddr *>(&a), &n);
    port = ntohs(a.sin_port);
    thread_ = std::thread([this, http, cpu] {
      t_is_server = true;
      if (cpu >= 0) (void)pin_thread_to_cpu(cpu);
      for (int fd = 0; (fd = accept(listener_, nullptr, nullptr)) >= 0; close(fd)) serve(fd, http);
    });
  }
  ~Server() {
    shutdown(listener_, SHUT_RDWR);
    close(listener_);
    thread_.join();
    SSL_CTX_free(ctx_);
  }
  Server(const Server &) = delete;
  Server &operator=(const Server &) = delete;
  uint16_t port = 0;

private:
  void serve(int fd, bool http) {
    const int on = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
    SSL *ssl = SSL_new(ctx_);
    SSL_set_fd(ssl, fd);
    static constexpr std::string_view kAnswer = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 5\r\n\r\nhello";
    if (SSL_accept(ssl) == 1)
      for (int n = 0; (n = SSL_read(ssl, buffer_.data(), static_cast<int>(buffer_.size()))) > 0;)
        if (SSL_write(ssl, http ? kAnswer.data() : buffer_.data(), http ? static_cast<int>(kAnswer.size()) : n) <= 0) break;
    ERR_clear_error();
    SSL_free(ssl);
  }

  SSL_CTX *ctx_;
  int listener_ = socket(AF_INET, SOCK_STREAM, 0);
  std::array<char, 65536> buffer_{};
  std::thread thread_;
};

template <typename F>
Task<void> measure(const char *name, size_t rounds, F round) {
  for (size_t i = 0; i < rounds / 10; ++i) // not counted
    if (!co_await round()) co_return std::println("  {}: failed", name);
  std::vector<uint64_t> ns;
  ns.reserve(rounds);
  const uint64_t before = g_allocations;
  for (size_t i = 0; i < rounds; ++i) {
    const uint64_t t = bench::now_ns();
    if (!co_await round()) co_return std::println("  {}: failed", name);
    ns.push_back(bench::now_ns() - t);
  }
  report(name, ns, g_allocations - before);
}

Task<bool> echo(ITransport &t, std::span<std::byte> data, std::span<std::byte> in) {
  for (size_t sent = 0; sent < data.size();) {
    const auto n = co_await t.write(data.subspan(sent));
    if (!n) co_return false;
    sent += *n;
  }
  for (size_t got = 0; got < data.size();) {
    const auto n = co_await t.read(in);
    if (!n || *n == 0) co_return false;
    got += *n;
  }
  co_return true;
}

Task<void> all(TlsContext tls, TlsContext fresh, uint16_t echoes, uint16_t http) {
  std::vector<std::byte> data(65536);
  std::vector<std::byte> in(65536);
  auto t = co_await TlsTransport::connect(tls, "localhost", echoes);
  if (!t) co_return std::println("  no connection: {}", t.error().message());
  std::println("  {}", (*t)->version());
  co_await measure("64 bytes there and back", 50'000, [&] { return echo(**t, std::span(data).first(64), in); });
  co_await measure("4 KiB there and back", 20'000, [&] { return echo(**t, std::span(data).first(4096), in); });
  co_await measure("64 KiB there and back", 3000, [&] { return echo(**t, data, in); });
  (void)co_await (*t)->close();
  for (const bool resume : {true, false})
    co_await measure(resume ? "connect, continue a session, 64 bytes, close" : "connect, a new session, 64 bytes, close", 2000,
                     [&]() -> Task<bool> {
                       auto c = co_await TlsTransport::connect(resume ? tls : fresh, "localhost", echoes);
                       co_return c && (*c)->is_resumed() == resume && co_await echo(**c, std::span(data).first(64), in);
                     });
  FetchClient client;
  client.set_tls(tls_connector(tls));
  const std::string url = "https://localhost:" + std::to_string(http) + "/";
  co_await measure("FetchClient, https, a kept connection", 20'000, [&]() -> Task<bool> {
    const auto r = co_await client.request(url).send();
    co_return r && r->body() == "hello";
  });
}

} // namespace

int main(int argc, char **argv) {
  CRYPTO_set_mem_functions(
      [](size_t n, const char *, int) {
        if (!t_is_server) g_allocations.fetch_add(1, std::memory_order_relaxed);
        return std::malloc(n); // NOLINT(cppcoreguidelines-no-malloc)
      },
      [](void *p, size_t n, const char *, int) {
        if (!t_is_server) g_allocations.fetch_add(1, std::memory_order_relaxed);
        return std::realloc(p, n); // NOLINT(cppcoreguidelines-no-malloc)
      },
      [](void *p, const char *, int) { std::free(p); }); // NOLINT(cppcoreguidelines-no-malloc)
  std::signal(SIGPIPE, SIG_IGN);
  if (argc > 1 && std::string_view(argv[1]) == "uring") g_kind = ReactorKind::IoUring;
  bench::section("TLS for clients, OpenSSL on the other side");
  const Certificate cert;
  const std::string file = "/tmp/bench_tls_" + std::to_string(getpid()) + ".pem";
  FILE *f = std::fopen(file.c_str(), "w");
  PEM_write_X509(f, cert.x509);
  std::fclose(f);
  auto tls = TlsContext::client({.ca_file = file, .cert_file = {}, .key_file = {}});
  auto fresh = TlsContext::client({.ca_file = file, .cert_file = {}, .key_file = {}, .resume = false});
  std::remove(file.c_str());
  if (!tls || !fresh) return 1;
  const int cpu = next_cpu();
  Server echoes(&cert, false, cpu);
  Server http(&cert, true, cpu);
  for (const auto busy : {std::chrono::nanoseconds(0), std::chrono::nanoseconds(2'000'000)}) {
    std::println("  {}", busy.count() == 0 ? "the client sleeps while it waits:" : "the client with set_busy_poll(2 ms):");
    Loop loop(1, busy);
    run_on(loop.dispatcher, all(*tls, *fresh, echoes.port, http.port));
    (void)next_cpu(); // the one of the servers
  }
}
