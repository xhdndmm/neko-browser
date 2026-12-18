#include "neko/network/compression.h"
#include "neko/network/http.h"
#include "neko/network/http_client.h"
#include "neko/network/socket.h"
#include "neko/network/tls_socket.h"
#include "neko/url/url.h"

#include "system_trust_store.h"

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <memory>
#include <mutex>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509_vfy.h>
#include <openssl/x509v3.h>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <zlib.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace neko::network {
namespace {

// Standard base64 (with '=' padding); the mirror of the decoder under test, so
// the round-trip property can be checked over arbitrary byte strings.
std::string EncodeBase64(std::string_view data)
{
  static constexpr const char* kAlphabet =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((data.size() + 2) / 3) * 4);
  const auto* bytes = reinterpret_cast<const unsigned char*>(data.data());
  std::size_t i = 0;
  for (; i + 3 <= data.size(); i += 3) {
    const uint32_t group =
        (uint32_t(bytes[i]) << 16) | (uint32_t(bytes[i + 1]) << 8) | uint32_t(bytes[i + 2]);
    out.push_back(kAlphabet[(group >> 18) & 0x3f]);
    out.push_back(kAlphabet[(group >> 12) & 0x3f]);
    out.push_back(kAlphabet[(group >> 6) & 0x3f]);
    out.push_back(kAlphabet[group & 0x3f]);
  }
  const std::size_t rest = data.size() - i;
  if (rest == 1) {
    const uint32_t group = uint32_t(bytes[i]) << 16;
    out.push_back(kAlphabet[(group >> 18) & 0x3f]);
    out.push_back(kAlphabet[(group >> 12) & 0x3f]);
    out += "==";
  } else if (rest == 2) {
    const uint32_t group = (uint32_t(bytes[i]) << 16) | (uint32_t(bytes[i + 1]) << 8);
    out.push_back(kAlphabet[(group >> 18) & 0x3f]);
    out.push_back(kAlphabet[(group >> 12) & 0x3f]);
    out.push_back(kAlphabet[(group >> 6) & 0x3f]);
    out.push_back('=');
  }
  return out;
}

// Compresses |data| with a gzip wrapper (RFC 1952), for building test bodies.
std::string GzipCompress(std::string_view data)
{
  z_stream strm{};
  if (deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) !=
      Z_OK) {
    return {};
  }
  std::string out;
  out.resize(deflateBound(&strm, static_cast<uLong>(data.size())));
  strm.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
  strm.avail_in = static_cast<uInt>(data.size());
  strm.next_out = reinterpret_cast<Bytef*>(out.data());
  strm.avail_out = static_cast<uInt>(out.size());
  const int ret = deflate(&strm, Z_FINISH);
  deflateEnd(&strm);
  if (ret != Z_STREAM_END) {
    return {};
  }
  out.resize(out.size() - strm.avail_out);
  return out;
}

// Compresses |data| with a zlib (RFC 1950) wrapper.
std::string ZlibCompress(std::string_view data)
{
  z_stream strm{};
  if (deflateInit(&strm, Z_DEFAULT_COMPRESSION) != Z_OK) {
    return {};
  }
  std::string out;
  out.resize(deflateBound(&strm, static_cast<uLong>(data.size())));
  strm.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
  strm.avail_in = static_cast<uInt>(data.size());
  strm.next_out = reinterpret_cast<Bytef*>(out.data());
  strm.avail_out = static_cast<uInt>(out.size());
  const int ret = deflate(&strm, Z_FINISH);
  deflateEnd(&strm);
  if (ret != Z_STREAM_END) {
    return {};
  }
  out.resize(out.size() - strm.avail_out);
  return out;
}

// Compresses |data| with a raw deflate stream (no wrapper), which some
// servers emit for "Content-Encoding: deflate".
std::string RawDeflateCompress(std::string_view data)
{
  z_stream strm{};
  if (deflateInit2(&strm, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
    return {};
  }
  std::string out;
  out.resize(deflateBound(&strm, static_cast<uLong>(data.size())));
  strm.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
  strm.avail_in = static_cast<uInt>(data.size());
  strm.next_out = reinterpret_cast<Bytef*>(out.data());
  strm.avail_out = static_cast<uInt>(out.size());
  const int ret = deflate(&strm, Z_FINISH);
  deflateEnd(&strm);
  if (ret != Z_STREAM_END) {
    return {};
  }
  out.resize(out.size() - strm.avail_out);
  return out;
}

#ifndef _WIN32
class ScopedEnvironmentVariable
{
public:
  ScopedEnvironmentVariable(const char* name, std::string value) : name_(name)
  {
    const char* previous = std::getenv(name);
    if (previous != nullptr) {
      previous_ = previous;
    }
    ::setenv(name, value.c_str(), 1);
  }

  ~ScopedEnvironmentVariable()
  {
    if (previous_.has_value()) {
      ::setenv(name_.c_str(), previous_->c_str(), 1);
    } else {
      ::unsetenv(name_.c_str());
    }
  }

private:
  std::string name_;
  std::optional<std::string> previous_;
};

// A tiny single-purpose HTTP server for tests (POSIX only).
class TestHttpServer
{
public:
  explicit TestHttpServer(int max_connections = 8)
  {
    gzip_body_ = GzipCompress("Hello World");
    deflate_body_ = ZlibCompress("Hello World");
    raw_deflate_body_ = RawDeflateCompress("Hello World");
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      return;
    }
    int yes = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; // ephemeral
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 8) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this, max_connections] { Run(max_connections); });
  }

  ~TestHttpServer()
  {
    if (listen_fd_ >= 0) {
      // shutdown() unblocks a thread blocked in accept() on the same socket.
      ::shutdown(listen_fd_, SHUT_RDWR);
      ::close(listen_fd_);
    }
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  bool IsValid() const
  {
    return listen_fd_ >= 0;
  }
  uint16_t port() const
  {
    return port_;
  }

  // The raw request headers of every handled request, in order.
  std::vector<std::string> Requests()
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_;
  }

private:
  void Run(int max_connections)
  {
    int handled = 0;
    while (handled < max_connections) {
      sockaddr_in client{};
      socklen_t client_len = sizeof(client);
      const int fd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&client), &client_len);
      if (fd < 0) {
        return;
      }
      Handle(fd);
      ::close(fd);
      ++handled;
    }
  }

  void Handle(int fd)
  {
    std::string request;
    char buffer[4096];
    for (;;) {
      const ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
      if (n <= 0) {
        break;
      }
      request.append(buffer, static_cast<std::size_t>(n));
      if (request.find("\r\n\r\n") != std::string::npos) {
        break;
      }
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      requests_.push_back(request);
    }
    const std::size_t path_start = request.find(' ');
    const std::size_t path_end = request.find(' ', path_start + 1);
    // Copy into an owned string: the view would point at the (potentially
    // SSO) request buffer while crossing into SendResponse.
    const std::string path(request.substr(path_start + 1, path_end - path_start - 1));
    SendResponse(fd, path);
  }

  void SendResponse(int fd, const std::string& path)
  {
    std::string response;
    if (path == "/") {
      response = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 20\r\n"
                 "\r\n<h1>Hello World</h1>";
    } else if (path == "/redirect") {
      response = "HTTP/1.1 302 Found\r\nLocation: /\r\nContent-Length: 0\r\n\r\n";
    } else if (path == "/chunked") {
      response = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                 "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
    } else if (path == "/empty") {
      response = "HTTP/1.1 204 No Content\r\n\r\n";
    } else if (path == "/gzip") {
      response = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: " +
                 std::to_string(gzip_body_.size()) + "\r\n\r\n" + gzip_body_;
    } else if (path == "/deflate") {
      response = "HTTP/1.1 200 OK\r\nContent-Encoding: deflate\r\nContent-Length: " +
                 std::to_string(deflate_body_.size()) + "\r\n\r\n" + deflate_body_;
    } else if (path == "/raw-deflate") {
      response = "HTTP/1.1 200 OK\r\nContent-Encoding: deflate\r\nContent-Length: " +
                 std::to_string(raw_deflate_body_.size()) + "\r\n\r\n" + raw_deflate_body_;
    } else if (path == "/double-encoded") {
      // Codings are listed in application order (RFC 7231 §3.1.2.1): gzip
      // applied first, then deflate; the decoder undoes them in reverse.
      const std::string body = ZlibCompress(gzip_body_);
      response = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip, deflate\r\nContent-Length: " +
                 std::to_string(body.size()) + "\r\n\r\n" + body;
    } else if (path == "/bad-gzip") {
      response = "HTTP/1.1 200 OK\r\nContent-Encoding: gzip\r\nContent-Length: 4\r\n"
                 "\r\n\x1f\x8b\x08\x00";
    } else if (path == "/huge-cl") {
      // Content-Length above the 512 MiB body limit must be rejected by
      // ClassifyBody before any allocation.
      response = "HTTP/1.1 200 OK\r\nContent-Length: 1073741824\r\n\r\nx";
    } else if (path == "/unframed-oversized") {
      // Exercise the until-close body limit without constructing the entire
      // response in memory at once.
      response = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n";
      ::send(fd, response.data(), response.size(), 0);
      const std::string chunk(1024u * 1024u, 'x');
      // Send a little extra so the client reaches the cap even if the final
      // socket read observes close before consuming the last packet.
      std::size_t remaining = 512u * 1024u * 1024u + 1024u * 1024u;
      while (remaining != 0) {
        const std::size_t count = std::min(remaining, chunk.size());
        const ssize_t sent = ::send(fd, chunk.data(), count, MSG_NOSIGNAL);
        if (sent <= 0) {
          return;
        }
        remaining -= static_cast<std::size_t>(sent);
      }
      return;
    } else {
      response = "HTTP/1.1 404 Not Found\r\nContent-Length: 9\r\n\r\nnot found";
    }
    ::send(fd, response.data(), response.size(), 0);
  }

  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::thread thread_;
  std::mutex mutex_;
  std::vector<std::string> requests_;
  std::string gzip_body_;
  std::string deflate_body_;
  std::string raw_deflate_body_;
};
#endif

// ---------------------------------------------------------------------------
// Test certificates (portable; the TLS server below is POSIX only)
// ---------------------------------------------------------------------------

// Generates a self-signed certificate for CN=localhost with a SAN, returning
// its PEM form plus the OpenSSL objects (owned by the caller).
struct TestCert
{
  std::string cert_pem;
  X509* cert = nullptr;
  EVP_PKEY* key = nullptr;
};

TestCert GenerateLocalhostCert(const char* subject_alt_name = "DNS:localhost")
{
  TestCert out;
  out.key = EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", 2048);
  out.cert = X509_new();
  X509_set_version(out.cert, 2);
  ASN1_INTEGER_set(X509_get_serialNumber(out.cert), 1);
  X509_gmtime_adj(X509_getm_notBefore(out.cert), -60);
  X509_gmtime_adj(X509_getm_notAfter(out.cert), 60L * 60 * 24 * 365);
  X509_set_pubkey(out.cert, out.key);
  // OpenSSL 4 returns a const X509_NAME*; the entry-adding API still wants a
  // mutable name.  const_cast is safe here: `name` aliases this certificate's
  // own subject name, which we own and are deliberately editing.
  X509_NAME* name = const_cast<X509_NAME*>(X509_get_subject_name(out.cert));
  X509_NAME_add_entry_by_txt(
      name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("localhost"), -1, -1, 0);
  X509_set_issuer_name(out.cert, name);
  X509V3_CTX ctx;
  X509V3_set_ctx_nodb(&ctx);
  X509V3_set_ctx(&ctx, out.cert, out.cert, nullptr, nullptr, 0);
  X509_EXTENSION* ext = X509V3_EXT_conf_nid(nullptr, &ctx, NID_subject_alt_name, subject_alt_name);
  if (ext != nullptr) {
    X509_add_ext(out.cert, ext, -1);
    X509_EXTENSION_free(ext);
  }
  X509_sign(out.cert, out.key, EVP_sha256());

  BIO* bio = BIO_new(BIO_s_mem());
  PEM_write_bio_X509(bio, out.cert);
  char* data = nullptr;
  const long len = BIO_get_mem_data(bio, &data);
  out.cert_pem.assign(data, static_cast<std::size_t>(len));
  BIO_free(bio);
  return out;
}

// ---------------------------------------------------------------------------
// Local TLS test server (POSIX only)
// ---------------------------------------------------------------------------

#ifndef _WIN32
// Return a bare EOF during the handshake. Closing with unread ClientHello
// bytes can send a TCP reset instead, which exercises a different SSL error.
// Half-close first and drain until the client observes the EOF and hangs up.
void CloseDuringHandshake(int fd)
{
  const timeval timeout{2, 0};
  if (::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
      ::shutdown(fd, SHUT_WR) == 0) {
    char buffer[4096];
    while (::recv(fd, buffer, sizeof(buffer), 0) > 0) {
    }
  }
  ::close(fd);
}

// A minimal single-page TLS server (self-signed certificate) for tests.
class TestTlsServer
{
public:
  // |keep_alive| makes the server answer further requests on the same TLS
  // connection instead of closing after one; the default (false) preserves the
  // one-request-per-connection behaviour the other TLS tests rely on.
  // |abort_first| makes the server close the very first connection without a
  // TLS alert, like the server edges that reject an offered TLS 1.3.
  explicit TestTlsServer(bool keep_alive = false,
                         bool abort_first = false,
                         const char* subject_alt_name = "DNS:localhost")
      : cert_(GenerateLocalhostCert(subject_alt_name)), keep_alive_(keep_alive),
        abort_first_(abort_first)
  {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      return;
    }
    int yes = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 8) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    port_ = ntohs(addr.sin_port);

    ctx_ = SSL_CTX_new(TLS_server_method());
    if (ctx_ == nullptr || SSL_CTX_use_certificate(ctx_, cert_.cert) != 1 ||
        SSL_CTX_use_PrivateKey(ctx_, cert_.key) != 1) {
      SSL_CTX_free(ctx_);
      ctx_ = nullptr;
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    thread_ = std::thread([this] { Run(); });
  }

  ~TestTlsServer()
  {
    // Accept new connections while earlier ones are still open (the client
    // pools keep-alive connections, and a test may talk through a proxy), and
    // never wait for the client to hang up: shut the live sockets down so the
    // handlers finish.
    std::vector<std::thread> handlers;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (const int fd : connection_fds_) {
        ::shutdown(fd, SHUT_RDWR);
      }
      handlers.swap(handler_threads_);
    }
    if (listen_fd_ >= 0) {
      ::shutdown(listen_fd_, SHUT_RDWR);
      ::close(listen_fd_);
    }
    if (thread_.joinable()) {
      thread_.join();
    }
    for (std::thread& handler : handlers) {
      if (handler.joinable()) {
        handler.join();
      }
    }
    if (ctx_ != nullptr) {
      SSL_CTX_free(ctx_);
    }
    X509_free(cert_.cert);
    EVP_PKEY_free(cert_.key);
  }

  bool IsValid() const
  {
    return listen_fd_ >= 0 && ctx_ != nullptr;
  }
  uint16_t port() const
  {
    return port_;
  }
  const std::string& cert_pem() const
  {
    return cert_.cert_pem;
  }

  // Raw request headers of every handled request, in order.
  std::vector<std::string> Requests()
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return requests_;
  }

private:
  void Run()
  {
    for (;;) {
      sockaddr_in client{};
      socklen_t client_len = sizeof(client);
      const int cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&client), &client_len);
      if (cfd < 0) {
        return;
      }
      if (abort_first_ && !aborted_first_) {
        aborted_first_ = true;
        CloseDuringHandshake(cfd);
        continue;
      }
      std::lock_guard<std::mutex> lock(mutex_);
      connection_fds_.push_back(cfd);
      handler_threads_.emplace_back([this, cfd] {
        HandleConnection(cfd);
        ::close(cfd);
      });
    }
  }

  void HandleConnection(int cfd)
  {
    SSL* ssl = SSL_new(ctx_);
    if (ssl == nullptr) {
      return;
    }
    SSL_set_fd(ssl, cfd);
    if (SSL_accept(ssl) == 1) {
      bool keep_serving = true;
      while (keep_serving) {
        char buffer[4096];
        std::string request;
        while (request.find("\r\n\r\n") == std::string::npos) {
          const int n = SSL_read(ssl, buffer, sizeof(buffer));
          if (n <= 0) {
            keep_serving = false;
            break;
          }
          request.append(buffer, static_cast<std::size_t>(n));
        }
        if (!keep_serving || request.find("\r\n\r\n") == std::string::npos) {
          break;
        }
        const std::size_t ps = request.find(' ');
        const std::size_t pe = request.find(' ', ps + 1);
        const std::string path = ps != std::string::npos && pe != std::string::npos
                                     ? request.substr(ps + 1, pe - ps - 1)
                                     : "/";
        std::string response;
        if (path == "/downgrade") {
          // A https server redirecting to plaintext http (SSL stripping).
          response = "HTTP/1.1 302 Found\r\nLocation: http://example.invalid/\r\n"
                     "Content-Length: 0\r\n\r\n";
        } else {
          // "<h1>Hello TLS</h1>" is 18 bytes; Content-Length must match
          // exactly (a mismatch is a truncated response and the client now
          // rejects it).
          response = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 18\r\n"
                     "\r\n<h1>Hello TLS</h1>";
        }
        SSL_write(ssl, response.data(), static_cast<int>(response.size()));
        {
          std::lock_guard<std::mutex> lock(mutex_);
          requests_.push_back(request);
        }
        if (path == "/abrupt-close") {
          // Simulate a CDN that closes the TCP connection WITHOUT a
          // close_notify alert after sending the full response (observed
          // on real sites such as sohu/bing).  The client must accept the
          // complete response even though the TLS stream is truncated.
          SSL_free(ssl);
          ssl = nullptr;
          break;
        }
        if (!keep_alive_) {
          break;
        }
      }
    }
    if (ssl != nullptr) {
      SSL_shutdown(ssl);
      SSL_free(ssl);
    }
  }

  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::thread thread_;
  SSL_CTX* ctx_ = nullptr;
  TestCert cert_;
  bool keep_alive_ = false;
  bool abort_first_ = false;
  bool aborted_first_ = false;
  std::mutex mutex_;
  std::vector<std::string> requests_;
  std::vector<std::thread> handler_threads_;
  std::vector<int> connection_fds_;
};

class TestConnectProxy
{
public:
  TestConnectProxy()
  {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      return;
    }
    int yes = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 1) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { Run(); });
  }

  ~TestConnectProxy()
  {
    // A test server must not depend on the client closing the connection: the
    // engine pools keep-alive connections now, so nothing guarantees an EOF
    // here.  Shut the relayed sockets down so Relay() returns and the accept
    // thread (and the upstream relay it joins) can finish.
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (const int fd : open_fds_) {
        ::shutdown(fd, SHUT_RDWR);
      }
    }
    if (listen_fd_ >= 0) {
      ::shutdown(listen_fd_, SHUT_RDWR);
      ::close(listen_fd_);
    }
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  bool IsValid() const
  {
    return listen_fd_ >= 0;
  }
  uint16_t port() const
  {
    return port_;
  }

  std::string Request()
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return request_;
  }

private:
  // Sockets the relay loop reads from, so the destructor can end it.
  void TrackConnection(int fd)
  {
    std::lock_guard<std::mutex> lock(mutex_);
    open_fds_.push_back(fd);
  }

  static void Relay(int from, int to)
  {
    char buffer[4096];
    for (;;) {
      const ssize_t received = ::recv(from, buffer, sizeof(buffer), 0);
      if (received <= 0) {
        ::shutdown(to, SHUT_WR);
        return;
      }
      std::size_t sent = 0;
      while (sent < static_cast<std::size_t>(received)) {
        const ssize_t count =
            ::send(to, buffer + sent, static_cast<std::size_t>(received) - sent, 0);
        if (count <= 0) {
          return;
        }
        sent += static_cast<std::size_t>(count);
      }
    }
  }

  void Run()
  {
    sockaddr_in client{};
    socklen_t client_len = sizeof(client);
    const int client_fd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&client), &client_len);
    if (client_fd < 0) {
      return;
    }
    TrackConnection(client_fd);
    std::string request;
    char buffer[4096];
    while (request.find("\r\n\r\n") == std::string::npos) {
      const ssize_t received = ::recv(client_fd, buffer, sizeof(buffer), 0);
      if (received <= 0) {
        ::close(client_fd);
        return;
      }
      request.append(buffer, static_cast<std::size_t>(received));
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      request_ = request;
    }

    const std::size_t authority_start = request.find(' ') + 1;
    const std::size_t port_separator = request.find(':', authority_start);
    const std::size_t authority_end = request.find(' ', port_separator);
    const uint16_t target_port = static_cast<uint16_t>(
        std::stoi(request.substr(port_separator + 1, authority_end - port_separator - 1)));
    const auto target = Socket::Connect("127.0.0.1", target_port);
    if (!target.has_value()) {
      ::close(client_fd);
      return;
    }
    TrackConnection(target.value().fd());
    static constexpr std::string_view response = "HTTP/1.1 200 Connection Established\r\n\r\n";
    ::send(client_fd, response.data(), response.size(), 0);
    std::thread upstream([&target, client_fd] { Relay(client_fd, target.value().fd()); });
    Relay(target.value().fd(), client_fd);
    upstream.join();
    ::close(client_fd);
  }

  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::thread thread_;
  std::mutex mutex_;
  std::string request_;
  std::vector<int> open_fds_;
};
#endif

TEST(HttpTest, ParseBasicResponse)
{
  const auto result =
      ParseHttpResponse("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 5\r\n"
                        "\r\nhello");
  ASSERT_TRUE(result.has_value());
  const HttpResponse& r = result.value();
  EXPECT_EQ(r.status_code, 200);
  EXPECT_EQ(r.reason, "OK");
  EXPECT_EQ(r.GetHeader("content-type"), "text/html");
  EXPECT_EQ(r.body, "hello");
}

TEST(HttpTest, ParseChunkedResponse)
{
  const auto result = ParseHttpResponse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                                        "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().status_code, 200);
  EXPECT_EQ(result.value().body, "hello world");
}

TEST(HttpTest, BodylessResponsesEndAtTheHeaderBoundary)
{
  for (const std::string header : {"HTTP/1.1 204 No Content\r\n",
                                   "HTTP/1.1 304 Not Modified\r\n",
                                   "HTTP/1.1 304 Not Modified\r\nTransfer-Encoding: chunked\r\n",
                                   "HTTP/1.1 103 Early Hints\r\n"}) {
    const auto result = ParseHttpResponse(header + "\r\nextra bytes");
    ASSERT_TRUE(result.has_value()) << header;
    EXPECT_TRUE(result.value().body.empty()) << header;
  }
}

TEST(HttpTest, ParseMalformed)
{
  EXPECT_FALSE(ParseHttpResponse("not http").has_value());
  EXPECT_FALSE(ParseHttpResponse("HTTP/1.1 200 OK\r\nContent-Length: abc\r\n\r\nx").has_value());
}

TEST(HttpTest, RejectsOverlongStatusCode)
{
  // A status code longer than the 3-digit form must be rejected instead of
  // overflowing the int accumulation.
  EXPECT_FALSE(ParseHttpResponse("HTTP/1.1 999999999999999999999999999999 OK\r\n\r\n").has_value());
  EXPECT_FALSE(ParseHttpResponse("HTTP/1.1 123456 OK\r\n\r\n").has_value());
}

TEST(HttpTest, RejectsChunkSizeOverflow)
{
  // A chunk size of 2^64 wraps to 0 in size_t arithmetic; the decoder must
  // reject it instead of silently truncating the body.
  const auto result = ParseHttpResponse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                                        "10000000000000000\r\nhello\r\n0\r\n\r\n");
  EXPECT_FALSE(result.has_value());
}

TEST(HttpTest, RejectsChunkSizeWrapsToSmallValue)
{
  // 1 followed by many zeros wraps to a small nonzero value that passes the
  // "chunk fits in remaining data" check; the decoder must still reject it.
  const auto result = ParseHttpResponse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                                        "100000000000000000000000000000000000000000000000000\r\n"
                                        "hello\r\n0\r\n\r\n");
  EXPECT_FALSE(result.has_value());
}

TEST(HttpTest, RejectsContentLengthOverflow)
{
  // A 30-digit Content-Length overflows size_t and wraps to a small value;
  // the decoder must reject it instead of slicing the body at a bogus
  // offset.
  const auto result = ParseHttpResponse(
      "HTTP/1.1 200 OK\r\nContent-Length: 999999999999999999999999999999\r\n\r\nhello");
  EXPECT_FALSE(result.has_value());
}

TEST(HttpTest, RejectsConflictingContentLength)
{
  // Two different Content-Length values make the body boundary ambiguous
  // (a request-smuggling / response-splitting vector); reject (RFC 7230
  // 3.3.3).
  const auto result =
      ParseHttpResponse("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 100\r\n\r\nhello");
  EXPECT_FALSE(result.has_value());
}

TEST(HttpTest, AcceptsIdenticalContentLength)
{
  // Duplicate but identical Content-Length values are permitted.
  const auto result =
      ParseHttpResponse("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nContent-Length: 5\r\n\r\nhello");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().body, "hello");
}

TEST(HttpTest, RejectsTransferEncodingWithContentLength)
{
  // Content-Length alongside Transfer-Encoding is ambiguous and must be
  // rejected (RFC 7230 3.3.3).
  const auto result =
      ParseHttpResponse("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\n"
                        "5\r\nhello\r\n0\r\n\r\n");
  EXPECT_FALSE(result.has_value());
}

TEST(HttpTest, RejectsUnsupportedTransferEncoding)
{
  // A non-chunked Transfer-Encoding must not be silently treated as a plain
  // body.
  const auto result =
      ParseHttpResponse("HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n\x1f\x8b\x08\x00");
  EXPECT_FALSE(result.has_value());
}

TEST(HttpTest, UnsupportedSchemeIsNotImplemented)
{
  const auto url = url::Url::Parse("ftp://example.com/file");
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().category(), base::ErrorCategory::kNotImplemented);
}

// data: URLs are decoded locally (RFC 2397) — no network involved, which is
// what makes base64 icon fonts / images in real pages work.
TEST(HttpTest, DecodesBase64DataUrl)
{
  // "wOFF" is the WOFF signature: d09GRg decodes to 0x774F4646.
  const auto url =
      url::Url::Parse("data:application/font-woff;charset=utf-8;base64,d09GRgABAAAAAAZgABAAAA==");
  ASSERT_TRUE(url.has_value());
  const auto response = HttpGet(url.value());
  ASSERT_TRUE(response.has_value()) << response.error().message();
  EXPECT_EQ(response.value().status_code, 200);
  EXPECT_EQ(response.value().GetHeader("content-type"), "application/font-woff;charset=utf-8");
  ASSERT_GE(response.value().body.size(), 4u);
  EXPECT_EQ(response.value().body.substr(0, 4), "wOFF");
  EXPECT_EQ(response.value().final_url, url.value().Serialize(/*include_fragment=*/false));
}

TEST(HttpTest, DecodesPlainAndPercentEncodedDataUrl)
{
  const auto url = url::Url::Parse("data:text/plain,hello%20world");
  ASSERT_TRUE(url.has_value());
  const auto response = HttpGet(url.value());
  ASSERT_TRUE(response.has_value()) << response.error().message();
  EXPECT_EQ(response.value().GetHeader("content-type"), "text/plain");
  EXPECT_EQ(response.value().body, "hello world");
}

TEST(HttpTest, DataUrlWithoutMetadataDefaultsToTextPlain)
{
  const auto url = url::Url::Parse("data:,");
  ASSERT_TRUE(url.has_value());
  const auto response = HttpGet(url.value());
  ASSERT_TRUE(response.has_value()) << response.error().message();
  EXPECT_EQ(response.value().GetHeader("content-type"), "text/plain;charset=US-ASCII");
  EXPECT_TRUE(response.value().body.empty());
}

TEST(HttpTest, DataUrlFragmentIsNotPartOfThePayload)
{
  const auto url = url::Url::Parse("data:text/plain,body#section");
  ASSERT_TRUE(url.has_value());
  const auto response = HttpGet(url.value());
  ASSERT_TRUE(response.has_value()) << response.error().message();
  EXPECT_EQ(response.value().body, "body");
}

TEST(HttpTest, DataUrlBase64SkipsWhitespaceAndMissingPadding)
{
  // Whitespace inside the payload (percent-encoded, as a URL requires) plus
  // missing '=' padding: both are common in hand-written data URLs.
  const auto url = url::Url::Parse("data:;base64,d2%209m%0AZg");
  ASSERT_TRUE(url.has_value());
  const auto response = HttpGet(url.value());
  ASSERT_TRUE(response.has_value()) << response.error().message();
  EXPECT_EQ(response.value().body, "woff");
}

// Real pages emit a literal space after the comma (bilibili does this for its
// inline base64 WOFF font) and line-wrapped URLs contain raw newlines.  The
// URL parser rejects the latter, so the decoder must cope with both when it is
// handed the raw text.
TEST(HttpTest, DataUrlBase64SkipsRawSpaceAfterTheComma)
{
  const auto url = url::Url::Parse("data:application/font-woff;charset=utf-8;base64, d29mZg");
  ASSERT_TRUE(url.has_value());
  const auto response = HttpGet(url.value());
  ASSERT_TRUE(response.has_value()) << response.error().message();
  EXPECT_EQ(response.value().body, "woff");
  bool saw_content_type = false;
  for (const HttpHeader& header : response.value().headers) {
    if (header.name == "content-type") {
      saw_content_type = true;
      EXPECT_EQ(header.value, "application/font-woff;charset=utf-8");
    }
  }
  EXPECT_TRUE(saw_content_type);
}

TEST(HttpTest, DecodeDataUrlToleratesRawNewlinesInThePayload)
{
  const auto response = network::DecodeDataUrl("data:;base64,d2 9m\r\nZg");
  ASSERT_TRUE(response.has_value()) << response.error().message();
  EXPECT_EQ(response.value().body, "woff");
}

// Round-trip property over random byte strings (all three padding remainders,
// embedded NULs, high bytes): what the encoder produces the decoder must
// reproduce byte for byte.
TEST(HttpTest, DataUrlBase64RoundTripsRandomPayloads)
{
  std::mt19937 rng(20260815U);
  std::uniform_int_distribution<int> length_dist(0, 400);
  std::uniform_int_distribution<int> byte_dist(0, 255);
  for (int iteration = 0; iteration < 300; ++iteration) {
    std::string bytes(static_cast<std::size_t>(length_dist(rng)), '\0');
    for (char& byte : bytes) {
      byte = static_cast<char>(byte_dist(rng));
    }
    const std::string url = "data:application/octet-stream;base64," + EncodeBase64(bytes);
    const auto response = network::DecodeDataUrl(url);
    ASSERT_TRUE(response.has_value()) << response.error().message() << " for " << url;
    EXPECT_EQ(response.value().body, bytes);
    EXPECT_EQ(response.value().status_code, 200);
  }
}

TEST(HttpTest, MalformedDataUrlsAreRejected)
{
  for (const char* raw :
       {"data:no-comma", "data:;base64,!!!!", "data:;base64,d2 9m!", "data:;base64,d29m=g"}) {
    const auto url = url::Url::Parse(raw);
    ASSERT_TRUE(url.has_value()) << raw;
    const auto response = HttpGet(url.value());
    EXPECT_FALSE(response.has_value()) << raw;
  }
}

#ifndef _WIN32
TEST(TlsTest, GetFromLocalTlsServer)
{
  TestTlsServer server;
  ASSERT_TRUE(server.IsValid());
  TlsOptions options;
  options.extra_ca_cert_pem = server.cert_pem();
  ScopedEnvironmentVariable lower_no_proxy("no_proxy", "localhost");
  ScopedEnvironmentVariable upper_no_proxy("NO_PROXY", "localhost");
  const std::string host = "https://localhost:" + std::to_string(server.port()) + "/";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value(), 5, {}, options);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result.value().status_code, 200);
  EXPECT_EQ(result.value().body, "<h1>Hello TLS</h1>");
}

// A peer that accepts the TCP connection and closes it before answering any
// handshake byte (a proxy that stops tunnelling, a middlebox reset, an
// unreachable edge).  The error must name what happened: no certificate was
// received, so blaming certificate verification is misleading.
class TestTlsResetServer
{
public:
  TestTlsResetServer()
  {
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
      return;
    }
    int yes = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
        ::listen(listen_fd_, 1) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    socklen_t len = sizeof(addr);
    if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
      return;
    }
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] {
      // Keep resetting connections until destruction: the client retries a
      // handshake the peer aborted (once, capped at TLS 1.2), so a single
      // accept+close would leave the retry hanging in the listen backlog.
      for (;;) {
        sockaddr_in client{};
        socklen_t client_len = sizeof(client);
        const int cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&client), &client_len);
        if (cfd < 0) {
          return;
        }
        CloseDuringHandshake(cfd);
      }
    });
  }

  ~TestTlsResetServer()
  {
    if (listen_fd_ >= 0) {
      ::shutdown(listen_fd_, SHUT_RDWR);
      ::close(listen_fd_);
    }
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  bool IsValid() const
  {
    return listen_fd_ >= 0;
  }
  uint16_t port() const
  {
    return port_;
  }

private:
  int listen_fd_ = -1;
  uint16_t port_ = 0;
  std::thread thread_;
};

// Writing to a socket whose peer has closed must come back as a failed write,
// never as a process-killing SIGPIPE.  The TLS path cannot ask for that per
// call (OpenSSL's socket BIO uses write(2)), so the network module takes over
// the *default* SIGPIPE disposition.  Applications do this too, but a library
// that reuses connections the peer may have closed cannot rely on it.
TEST(SocketTest, NetworkIoDoesNotLeaveSigpipeAtItsDefaultDisposition)
{
#ifndef _WIN32
  // Touch the network stack first so the module's one-time initialization has
  // run (port 1 on loopback is refused, which is all that is needed).
  (void)Socket::Connect("127.0.0.1", 1, /*timeout_ms=*/500);
  struct sigaction current = {};
  ASSERT_EQ(::sigaction(SIGPIPE, nullptr, &current), 0);
  EXPECT_NE(current.sa_handler, SIG_DFL)
      << "a write to a closed socket would terminate the process";
#endif
}

TEST(TlsTest, PeerClosingDuringTheHandshakeIsReportedAsAPeerClose)
{
  TestTlsResetServer server;
  ASSERT_TRUE(server.IsValid());
  const auto url = url::Url::Parse("https://localhost:" + std::to_string(server.port()) + "/");
  ASSERT_TRUE(url.has_value());

  const auto result = HttpGet(url.value());
  ASSERT_FALSE(result.has_value());
  const std::string message = result.error().message();
  EXPECT_NE(message.find("closed the connection during the TLS handshake"), std::string::npos)
      << message;
  EXPECT_EQ(message.find("certificate verification failed"), std::string::npos) << message;
}

TEST(TlsTest, RetriesWithTls12WhenThePeerAbortsTheFirstHandshake)
{
  // Some server edges reject an offered TLS 1.3 by closing the connection
  // without a protocol_version alert (www.baidu.com does this); the client
  // must retry once capped at TLS 1.2 instead of failing the load.
  TestTlsServer server(/*keep_alive=*/false, /*abort_first=*/true);
  ASSERT_TRUE(server.IsValid());
  TlsOptions options;
  options.extra_ca_cert_pem = server.cert_pem();
  const auto url = url::Url::Parse("https://localhost:" + std::to_string(server.port()) + "/");
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value(), 5, {}, options);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result.value().body, "<h1>Hello TLS</h1>");
}

TEST(TlsTest, GetThroughHttpConnectProxy)
{
  TestTlsServer server;
  TestConnectProxy proxy;
  ASSERT_TRUE(server.IsValid());
  ASSERT_TRUE(proxy.IsValid());
  TlsOptions options;
  options.extra_ca_cert_pem = server.cert_pem();
  options.proxy_host = "127.0.0.1";
  options.proxy_port = proxy.port();
  const std::string host = "https://localhost:" + std::to_string(server.port()) + "/";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value(), 5, {}, options);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result.value().body, "<h1>Hello TLS</h1>");
  EXPECT_NE(
      proxy.Request().find("CONNECT localhost:" + std::to_string(server.port()) + " HTTP/1.1\r\n"),
      std::string::npos);
}

// The *route* to an origin is part of a connection's identity.  With
// HTTPS_PROXY set (and the host not excluded by NO_PROXY) the connection is
// dialed through the proxy, so it must not be interchangeable with one that was
// dialed directly -- otherwise a NO_PROXY host could silently travel through
// the proxy, and the reverse.
TEST(TlsTest, DoesNotReuseADirectConnectionWhenAProxyAppears)
{
  TestTlsServer server(/*keep_alive=*/true);
  TestConnectProxy proxy;
  ASSERT_TRUE(server.IsValid());
  ASSERT_TRUE(proxy.IsValid());
  TlsOptions options;
  options.extra_ca_cert_pem = server.cert_pem();
  const auto url = url::Url::Parse("https://localhost:" + std::to_string(server.port()) + "/");
  ASSERT_TRUE(url.has_value());
  // A per-test client, so the pooled connection really is this test's own.
  HttpClient client;

  // First request: direct (no proxy in the environment).
  const auto direct = client.Get(url.value(), 5, {}, options);
  ASSERT_TRUE(direct.has_value()) << direct.error().message();
  EXPECT_EQ(client.stats().connections_opened, 1u);
  EXPECT_EQ(proxy.Request(), ""); // nothing has gone through the proxy yet

  // Second request: same origin, now behind a proxy.  NO_PROXY is emptied so
  // localhost is proxied like any other host.
  ScopedEnvironmentVariable lower("https_proxy",
                                  "http://127.0.0.1:" + std::to_string(proxy.port()));
  ScopedEnvironmentVariable upper("HTTPS_PROXY",
                                  "http://127.0.0.1:" + std::to_string(proxy.port()));
  ScopedEnvironmentVariable no_proxy("NO_PROXY", "");
  ScopedEnvironmentVariable lower_no_proxy("no_proxy", "");

  const auto proxied = client.Get(url.value(), 5, {}, options);
  ASSERT_TRUE(proxied.has_value()) << proxied.error().message();
  EXPECT_EQ(proxied.value().body, "<h1>Hello TLS</h1>");
  EXPECT_EQ(client.stats().connections_opened, 2u); // a new route needs a new connection
  EXPECT_NE(
      proxy.Request().find("CONNECT localhost:" + std::to_string(server.port()) + " HTTP/1.1\r\n"),
      std::string::npos)
      << "the second request reused the direct connection instead of the proxy";
}

TEST(TlsTest, UsesHttpsProxyEnvironmentVariable)
{
  TestTlsServer server;
  TestConnectProxy proxy;
  ASSERT_TRUE(server.IsValid());
  ASSERT_TRUE(proxy.IsValid());
  ScopedEnvironmentVariable lower_proxy("https_proxy",
                                        "http://127.0.0.1:" + std::to_string(proxy.port()));
  ScopedEnvironmentVariable upper_proxy("HTTPS_PROXY",
                                        "http://127.0.0.1:" + std::to_string(proxy.port()));
  ScopedEnvironmentVariable no_proxy("NO_PROXY", "");
  ScopedEnvironmentVariable lower_no_proxy("no_proxy", "");
  TlsOptions options;
  options.extra_ca_cert_pem = server.cert_pem();
  const std::string host = "https://localhost:" + std::to_string(server.port()) + "/";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value(), 5, {}, options);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result.value().body, "<h1>Hello TLS</h1>");
  EXPECT_NE(
      proxy.Request().find("CONNECT localhost:" + std::to_string(server.port()) + " HTTP/1.1\r\n"),
      std::string::npos);
}

TEST(TlsTest, NoProxyBypassesHttpsProxyForMatchingHost)
{
  TestTlsServer server;
  ASSERT_TRUE(server.IsValid());
  ScopedEnvironmentVariable lower_proxy("https_proxy", "http://127.0.0.1:1");
  ScopedEnvironmentVariable upper_proxy("HTTPS_PROXY", "http://127.0.0.1:1");
  ScopedEnvironmentVariable no_proxy("NO_PROXY", "localhost");
  ScopedEnvironmentVariable lower_no_proxy("no_proxy", "localhost");
  TlsOptions options;
  options.extra_ca_cert_pem = server.cert_pem();
  const std::string host = "https://localhost:" + std::to_string(server.port()) + "/";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value(), 5, {}, options);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result.value().body, "<h1>Hello TLS</h1>");
}

TEST(TlsTest, AcceptsCompleteResponseAfterAbruptClose)
{
  // Regression: real CDN-fronted sites (sohu.com, cn.bing.com) close the TCP
  // connection without a TLS close_notify after sending the full response.
  // OpenSSL reports this as "unexpected eof while reading"; the client must
  // still accept the (length-validated) response instead of failing the
  // whole request.  The HTTP layer's Content-Length check is the integrity
  // backstop, so a genuinely truncated body is still rejected.
  TestTlsServer server;
  ASSERT_TRUE(server.IsValid());
  TlsOptions options;
  options.extra_ca_cert_pem = server.cert_pem();
  ScopedEnvironmentVariable lower_no_proxy("no_proxy", "localhost");
  ScopedEnvironmentVariable upper_no_proxy("NO_PROXY", "localhost");
  const std::string host = "https://localhost:" + std::to_string(server.port()) + "/abrupt-close";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value(), 5, {}, options);
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result.value().status_code, 200);
  EXPECT_EQ(result.value().body, "<h1>Hello TLS</h1>");
}

TEST(HttpTest, RejectsTruncatedContentLengthBody)
{
  // A response whose body is shorter than Content-Length must be rejected
  // (truncation): the TLS layer hands back whatever a truncated close
  // delivered, and this check is what stops a truncated response from being
  // accepted silently.
  EXPECT_FALSE(ParseHttpResponse("HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nshort").has_value());
}

TEST(HttpTest, RejectsOversizedContentLength)
{
  // A Content-Length above the body limit must be rejected before any
  // allocation (DoS guard); HttpGet must not try to read a 1 GiB body.
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/huge-cl";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_FALSE(result.has_value());
  EXPECT_NE(result.error().message().find("content-length"), std::string::npos);
}

TEST(HttpTest, RejectsOversizedUnframedBody)
{
  // Without Content-Length or chunked framing, the connection-close path must
  // still enforce the aggregate response body limit.
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host =
      "http://127.0.0.1:" + std::to_string(server.port()) + "/unframed-oversized";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().message(), "response body too large");
}

TEST(TlsTest, HttpsToHttpRedirectIsRefused)
{
  // A https server must not silently follow a redirect to plaintext http
  // (SSL stripping); the request is refused with an error instead.
  TestTlsServer server;
  ASSERT_TRUE(server.IsValid());
  TlsOptions options;
  options.extra_ca_cert_pem = server.cert_pem();
  ScopedEnvironmentVariable lower_no_proxy("no_proxy", "localhost");
  ScopedEnvironmentVariable upper_no_proxy("NO_PROXY", "localhost");
  const std::string host = "https://localhost:" + std::to_string(server.port()) + "/downgrade";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value(), 5, {}, options);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().category(), base::ErrorCategory::kNotImplemented);
  EXPECT_NE(result.error().message().find("downgrade"), std::string::npos);
}

TEST(TlsTest, UntrustedCertificateIsRejected)
{
  // Without passing the server's self-signed certificate as a trust anchor,
  // verification must fail: the default is to reject untrusted peers.
  TestTlsServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "https://localhost:" + std::to_string(server.port()) + "/";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().category(), base::ErrorCategory::kNetwork);
}

TEST(TlsTest, InvalidPeerNamesAreRejectedBeforeConnecting)
{
  for (auto host : {std::string_view{}, std::string_view{"localhost\0.example", 18}}) {
    const auto result = TlsSocket::Connect(host, 443);
    ASSERT_FALSE(result.has_value());
    EXPECT_EQ(result.error().message(), "TLS: invalid peer name");
  }
}

TEST(TlsTest, IpLiteralRequiresAnIpSubjectAlternativeName)
{
  for (const bool ip_san : {false, true}) {
    TestTlsServer server(false, false, ip_san ? "IP:127.0.0.1" : "DNS:127.0.0.1");
    ASSERT_TRUE(server.IsValid());
    TlsOptions options;
    options.extra_ca_cert_pem = server.cert_pem();
    const auto connected = TlsSocket::Connect("127.0.0.1", server.port(), options);
    EXPECT_EQ(connected.has_value(), ip_san);
  }
}

TEST(TlsTest, HostnameMismatchIsRejected)
{
  // The certificate is valid for "localhost" only; connecting by IP must fail
  // hostname verification even with the trust anchor supplied.
  TestTlsServer server;
  ASSERT_TRUE(server.IsValid());
  TlsOptions options;
  options.extra_ca_cert_pem = server.cert_pem();
  const std::string host = "https://127.0.0.1:" + std::to_string(server.port()) + "/";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value(), 5, {}, options);
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().category(), base::ErrorCategory::kNetwork);
}
#endif

// ---------------------------------------------------------------------------
// Host trust store discovery (system_trust_store.h)
//
// A packaged build bundles libcrypto from the release runner, so
// SSL_CTX_set_default_verify_paths() resolves the *runner's* CA paths
// (/usr/lib/ssl on Ubuntu) and reports success even when they do not exist on
// the machine actually running the binary (Arch, Fedora, openSUSE, macOS,
// Windows): every https:// handshake then failed with "certificate verify
// failed" (2026-09 rc2 Linux release).  These tests pin the mechanism that
// replaced it.
// ---------------------------------------------------------------------------

namespace {

// A scratch directory below the system temp dir, removed on scope exit.
class ScratchDir
{
public:
  explicit ScratchDir(const std::string& name)
  {
    std::error_code error;
    dir_ = std::filesystem::temp_directory_path(error) / ("neko-trust-store-" + name);
    std::filesystem::remove_all(dir_, error);
    std::filesystem::create_directories(dir_, error);
  }

  ~ScratchDir()
  {
    std::error_code error;
    std::filesystem::remove_all(dir_, error);
  }

  ScratchDir(const ScratchDir&) = delete;
  ScratchDir& operator=(const ScratchDir&) = delete;

  const std::filesystem::path& path() const
  {
    return dir_;
  }

  std::filesystem::path Write(const std::string& name, const std::string& contents) const
  {
    const std::filesystem::path file = dir_ / name;
    std::ofstream out(file, std::ios::binary);
    out << contents;
    return file;
  }

private:
  std::filesystem::path dir_;
};

// Owns the OpenSSL objects of a generated test certificate.
class TestCertOwner
{
public:
  TestCertOwner() : cert_(GenerateLocalhostCert()) {}

  ~TestCertOwner()
  {
    X509_free(cert_.cert);
    EVP_PKEY_free(cert_.key);
  }

  TestCertOwner(const TestCertOwner&) = delete;
  TestCertOwner& operator=(const TestCertOwner&) = delete;

  const std::string& pem() const
  {
    return cert_.cert_pem;
  }

private:
  TestCert cert_;
};

using StorePtr = std::unique_ptr<X509_STORE, decltype(&X509_STORE_free)>;

} // namespace

TEST(TrustStoreTest, LoadsEveryCertificateOfAPemBundle)
{
  ScratchDir scratch("bundle");
  const TestCertOwner first;
  const TestCertOwner second;
  const std::filesystem::path bundle = scratch.Write("ca.pem", first.pem() + second.pem());

  StorePtr store(X509_STORE_new(), X509_STORE_free);
  ASSERT_NE(store, nullptr);
  const auto loaded =
      LoadTrustStoreCandidates(store.get(), {{TrustStoreKind::kPemFile, bundle.string()}});
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message();
  EXPECT_EQ(loaded.value().certificates, 2u);
  EXPECT_FALSE(loaded.value().empty());
  // The anchors really are in the store the handshake verifies against.
  auto* certificates = X509_STORE_get1_all_certs(store.get());
  ASSERT_NE(certificates, nullptr);
  EXPECT_EQ(sk_X509_num(certificates), 2);
  sk_X509_pop_free(certificates, X509_free);
}

TEST(TrustStoreTest, AcceptsOnlyDirectoriesThatHoldHashedCertificates)
{
  ScratchDir scratch("directories");
  const TestCertOwner cert;
  const std::filesystem::path stale = scratch.path() / "stale";
  const std::filesystem::path hashed = scratch.path() / "hashed";
  std::error_code error;
  std::filesystem::create_directories(stale, error);
  std::filesystem::create_directories(hashed, error);
  std::filesystem::copy_file(scratch.Write("ca.pem", cert.pem()), hashed / "9d66eef0.0", error);

  // A directory OpenSSL would happily register (X509_STORE_load_path reports
  // success for an empty one) must not count as a trust store: verification
  // would then run with zero anchors again.  A directory given as a PEM file
  // does not count either.
  const std::vector<TrustStoreCandidate> candidates = ExistingTrustStoreCandidates({
      {TrustStoreKind::kHashedDirectory, stale.string()},
      {TrustStoreKind::kPemFile, scratch.path().string()},
      {TrustStoreKind::kHashedDirectory, hashed.string()},
  });
  ASSERT_EQ(candidates.size(), 1u);
  EXPECT_EQ(candidates[0].location, hashed.string());

  StorePtr store(X509_STORE_new(), X509_STORE_free);
  ASSERT_NE(store, nullptr);
  const auto loaded = LoadTrustStoreCandidates(store.get(), candidates);
  ASSERT_TRUE(loaded.has_value()) << loaded.error().message();
  EXPECT_EQ(loaded.value().directories, 1u);
  EXPECT_EQ(loaded.value().certificates, 0u);
  EXPECT_FALSE(loaded.value().empty());
}

TEST(TrustStoreTest, HostTrustStoreProvidesAnchors)
{
  StorePtr store(X509_STORE_new(), X509_STORE_free);
  ASSERT_NE(store, nullptr);
  const auto loaded = LoadSystemTrustStore(store.get());
  ASSERT_TRUE(loaded.has_value())
      << loaded.error().message()
      << " (on Windows the anchors come from OpenSSL's org.openssl.winstore:// loader)";
  EXPECT_FALSE(loaded.value().empty());
#ifndef _WIN32
  // Every supported POSIX host ships a PEM bundle; the packaged build used to
  // look for the release runner's (/usr/lib/ssl) instead and found none here.
  EXPECT_GT(loaded.value().certificates, 0u);
#endif
}

TEST(TrustStoreTest, LoadsAreConsistentAndSafeAcrossThreads)
{
  // The parsed anchors live in a process-wide cache and the browser fetches
  // subresources from a thread pool, so concurrent loads are the normal case.
  constexpr std::size_t kThreads = 8;
  // Plain chars, not std::vector<bool>: its bit packing would make two threads
  // writing different elements race on the same byte.
  std::vector<char> ok(kThreads, 0);
  std::vector<std::size_t> counts(kThreads, 0);
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (std::size_t i = 0; i < kThreads; ++i) {
    threads.emplace_back([i, &ok, &counts] {
      StorePtr store(X509_STORE_new(), X509_STORE_free);
      const auto loaded = LoadSystemTrustStore(store.get());
      if (!loaded.has_value()) {
        return;
      }
      ok[i] = 1;
      counts[i] = loaded.value().certificates + loaded.value().directories + loaded.value().stores;
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  for (std::size_t i = 0; i < kThreads; ++i) {
    EXPECT_EQ(ok[i], 1) << "thread " << i << " failed to load the trust store";
    EXPECT_EQ(counts[i], counts[0]) << "thread " << i << " saw a different trust store";
  }
  EXPECT_GT(counts[0], 0u);
}

#ifndef _WIN32
TEST(TrustStoreTest, HostWithoutAnyTrustStoreFailsClosedWithAHint)
{
  ScopedEnvironmentVariable cert_file("SSL_CERT_FILE", "/nonexistent/neko-ca.pem");
  ScopedEnvironmentVariable cert_dir("SSL_CERT_DIR", "/nonexistent/neko-certs");
  StorePtr store(X509_STORE_new(), X509_STORE_free);
  ASSERT_NE(store, nullptr);

  const auto loaded = LoadSystemTrustStore(store.get());
  ASSERT_FALSE(loaded.has_value());
  EXPECT_NE(loaded.error().message().find("SSL_CERT_FILE"), std::string::npos);
  EXPECT_NE(loaded.error().message().find("/nonexistent/neko-ca.pem"), std::string::npos);
}

TEST(TrustStoreTest, EnvironmentTrustStoreIsUsedForVerification)
{
  // End to end: the only anchor available is the one in the trust store
  // discovered from the environment (no extra_ca_cert_pem), so a successful
  // https:// handshake proves the discovered store reaches verification.
  TestTlsServer server;
  ASSERT_TRUE(server.IsValid());
  ScratchDir scratch("environment");
  const std::filesystem::path bundle = scratch.Write("server-ca.pem", server.cert_pem());
  ScopedEnvironmentVariable cert_file("SSL_CERT_FILE", bundle.string());
  ScopedEnvironmentVariable cert_dir("SSL_CERT_DIR", "/nonexistent/neko-certs");
  ScopedEnvironmentVariable lower_no_proxy("no_proxy", "localhost");
  ScopedEnvironmentVariable upper_no_proxy("NO_PROXY", "localhost");

  const auto url = url::Url::Parse("https://localhost:" + std::to_string(server.port()) + "/");
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_TRUE(result.has_value()) << result.error().message();
  EXPECT_EQ(result.value().status_code, 200);
}
#endif

#ifndef _WIN32
TEST(HttpTest, GetFromLocalServer)
{
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().status_code, 200);
  EXPECT_EQ(result.value().GetHeader("content-type"), "text/html");
  EXPECT_EQ(result.value().body, "<h1>Hello World</h1>");
}

TEST(HttpTest, RedirectFollowed)
{
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/redirect";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().status_code, 200);
  EXPECT_EQ(result.value().body, "<h1>Hello World</h1>");
  // The response must expose the final (post-redirect) URL so callers can
  // resolve relative references against the real document location.
  EXPECT_EQ(result.value().final_url, "http://127.0.0.1:" + std::to_string(server.port()) + "/");
}

TEST(HttpTest, ChunkedFromServer)
{
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/chunked";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().status_code, 200);
  EXPECT_EQ(result.value().body, "hello world");
}

TEST(HttpTest, NotFound)
{
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/missing";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().status_code, 404);
}

TEST(HttpTest, GzipDecodedFromServer)
{
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/gzip";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().status_code, 200);
  EXPECT_EQ(result.value().body, "Hello World");
}

TEST(HttpTest, DeflateDecodedFromServer)
{
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/deflate";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().status_code, 200);
  EXPECT_EQ(result.value().body, "Hello World");
}

TEST(HttpTest, RawDeflateDecodedFromServer)
{
  // Some servers emit a raw (wrapper-less) deflate stream for
  // "Content-Encoding: deflate"; the client must still decode it.
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/raw-deflate";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().body, "Hello World");
}

TEST(HttpTest, DoubleEncodedDecodedFromServer)
{
  // Content-Encoding: gzip, deflate — encodings applied in order, decoded in
  // reverse (RFC 7231 §3.1.2.1).
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/double-encoded";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().body, "Hello World");
}

TEST(HttpTest, BadGzipIsParseError)
{
  // A gzip Content-Encoding whose body is not a valid gzip stream must be an
  // explicit error, never corrupted content.
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/bad-gzip";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().category(), base::ErrorCategory::kParse);
}

TEST(CompressionTest, GzipRoundTrip)
{
  const std::string body = "the quick brown fox jumps over the lazy dog";
  const std::string compressed = GzipCompress(body);
  ASSERT_FALSE(compressed.empty());
  const auto result = InflateGzip(compressed);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value(), body);
}

TEST(CompressionTest, DeflateZlibRoundTrip)
{
  const std::string body = std::string(1000, 'x');
  const std::string compressed = ZlibCompress(body);
  ASSERT_FALSE(compressed.empty());
  const auto result = InflateDeflate(compressed);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value(), body);
}

TEST(CompressionTest, DeflateRawRoundTrip)
{
  const std::string body = std::string(1000, 'y');
  const std::string compressed = RawDeflateCompress(body);
  ASSERT_FALSE(compressed.empty());
  const auto result = InflateDeflate(compressed);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value(), body);
}

TEST(CompressionTest, GzipRejectsGarbage)
{
  const auto result = InflateGzip("\x1f\x8b\x08\x00garbage");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().category(), base::ErrorCategory::kParse);
}

TEST(CompressionTest, DecodeIdentityNoop)
{
  const auto result = DecodeContentEncodings("identity", "plain body");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value(), "plain body");
}

TEST(CompressionTest, DecodeEmptyNoop)
{
  const auto result = DecodeContentEncodings("", "plain body");
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value(), "plain body");
}

// An empty payload is an empty body even when the header claims a coding: a
// 204/304 or a zero-length CDN response must not become a network error.
// (news.cctv.com served an empty gzip-labelled script and the fetch failed.)
TEST(CompressionTest, DecodeEmptyBodyWithCodingIsEmpty)
{
  const auto gzip = DecodeContentEncodings("gzip", "");
  ASSERT_TRUE(gzip.has_value());
  EXPECT_TRUE(gzip.value().empty());
  const auto chain = DecodeContentEncodings("gzip, deflate", "");
  ASSERT_TRUE(chain.has_value());
  EXPECT_TRUE(chain.value().empty());
  // A non-empty bogus stream is still rejected.
  const auto garbage = DecodeContentEncodings("gzip", "not a gzip stream");
  ASSERT_FALSE(garbage.has_value());
  EXPECT_EQ(garbage.error().category(), base::ErrorCategory::kParse);
}

TEST(CompressionTest, DecodeChain)
{
  // Header lists codings in application order: gzip first, then deflate.
  // The decoder must undo deflate first, then gzip.
  const std::string body = "nested encoding payload";
  const std::string gzipped = GzipCompress(body);
  const std::string deflated = ZlibCompress(gzipped);
  const auto result = DecodeContentEncodings("gzip, deflate", deflated);
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value(), body);
}

TEST(CompressionTest, DecodeRejectsUnknownCoding)
{
  const auto result = DecodeContentEncodings("br", "something");
  ASSERT_FALSE(result.has_value());
  EXPECT_EQ(result.error().category(), base::ErrorCategory::kParse);
}

TEST(HttpTest, ExtraHeadersSent)
{
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value(), 5, [](const url::Url&) {
    return std::vector<HttpHeader>{{"cookie", "session=abc123"}};
  });
  ASSERT_TRUE(result.has_value());
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 1u);
  // Header names are emitted verbatim from the provider (lowercase here;
  // HTTP header names are case-insensitive on the wire).
  EXPECT_NE(requests[0].find("cookie: session=abc123"), std::string::npos);
}

TEST(HttpTest, ExtraHeadersRecomputedPerRedirectHop)
{
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/redirect";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  int calls = 0;
  const auto result = HttpGet(url.value(), 5, [&calls](const url::Url& target) {
    ++calls;
    // Cookie scoped to the redirect target host.
    return std::vector<HttpHeader>{{"cookie", "host=" + target.host()}};
  });
  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result.value().status_code, 200);
  EXPECT_GE(calls, 2); // initial request + redirect hop
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 2u);
  // The cookie header on the redirected request targets the final host.
  EXPECT_NE(requests[1].find("cookie: host="), std::string::npos);
}

TEST(HttpTest, RequestTargetOmitsClientSideRoutingState)
{
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const auto base = url::Url::Parse("http://127.0.0.1:" + std::to_string(server.port()) + "/page");
  ASSERT_TRUE(base.has_value());
  for (const auto* reference : {"/page#tab?mode=local", "?q=visible#tab?mode=local"}) {
    const auto target = url::Url::Parse(reference, base.value());
    ASSERT_TRUE(target.has_value());
    ASSERT_TRUE(HttpGet(target.value()).has_value());
  }
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 2u);
  EXPECT_TRUE(requests[0].starts_with("GET /page HTTP/1.1\r\n"));
  EXPECT_TRUE(requests[1].starts_with("GET /page?q=visible HTTP/1.1\r\n"));
  for (const auto& request : requests)
    EXPECT_EQ(request.find("mode=local"), std::string::npos);
}

TEST(HttpTest, RequestTargetIsPercentEncoded)
{
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  // Spaces are legal in a parsed path but must be percent-encoded on the
  // wire so they cannot smuggle bytes into the request line.
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/a b/c?q=x y";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());
  const auto result = HttpGet(url.value());
  ASSERT_TRUE(result.has_value());
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 1u);
  EXPECT_NE(requests[0].find("GET /a%20b/c?q=x%20y HTTP/1.1"), std::string::npos);
}

TEST(SocketTest, ConnectRefused)
{
  // Find a port that is very likely closed by binding and releasing.
  const auto socket = Socket::Connect("127.0.0.1", 1, 500);
  EXPECT_FALSE(socket.has_value());
  EXPECT_NE(socket.error().message().find("IPv4 127.0.0.1"), std::string::npos);
  EXPECT_NE(socket.error().message().find("connect:"), std::string::npos);
}

TEST(HttpTest, HeaderWithControlCharactersIsNotSent)
{
  // Regression (security): caller-supplied header names/values were
  // concatenated into the request verbatim, so a value carrying CR/LF could
  // inject arbitrary headers or split the request.  The request target is
  // percent-encoded, but the header block had no equivalent guard.
  TestHttpServer server;
  ASSERT_TRUE(server.IsValid());
  const std::string host = "http://127.0.0.1:" + std::to_string(server.port()) + "/";
  const auto url = url::Url::Parse(host);
  ASSERT_TRUE(url.has_value());

  const auto result = HttpGet(url.value(), 5, [](const url::Url&) {
    std::vector<HttpHeader> headers;
    headers.push_back(HttpHeader{"X-Good", "fine"});
    // Must be dropped entirely rather than emitted.
    headers.push_back(HttpHeader{"X-Evil", std::string("a\r\nX-Injected: 1")});
    headers.push_back(HttpHeader{"X-Evil2", std::string("a\nb")});
    headers.push_back(HttpHeader{"X-Evil3", std::string("a\rb")});
    headers.push_back(HttpHeader{std::string("X\r\nEvil: 1"), "v"});
    headers.push_back(HttpHeader{"X-Evil4", std::string("a\x7f")});
    return headers;
  });
  ASSERT_TRUE(result.has_value());
  const auto requests = server.Requests();
  ASSERT_EQ(requests.size(), 1u);
  const std::string& raw = requests[0];
  // The legitimate header still goes out ...
  EXPECT_NE(raw.find("X-Good: fine"), std::string::npos);
  // ... and none of the hostile ones, nor any smuggled header, appear.
  EXPECT_EQ(raw.find("X-Injected"), std::string::npos);
  EXPECT_EQ(raw.find("X-Evil"), std::string::npos);
  EXPECT_EQ(raw.find("Evil: 1"), std::string::npos);
  // Exactly one request was received: nothing was split off.
  EXPECT_EQ(raw.find("GET /"), 0u);
}
#endif

} // namespace
} // namespace neko::network
