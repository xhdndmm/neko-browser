// TLS client socket wrapping OpenSSL behind the neko::network interface.

#include "neko/network/tls_socket.h"

#include "neko/network/socket.h"
#include "neko/platform/socket_platform.h"

#include "openssl_error.h"
#include "system_trust_store.h"

#include <cstdint>
#include <cstring>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace neko::network {
namespace {

using SslCtxPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;
using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;
using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;

} // namespace

struct TlsSocket::Impl
{
  Socket tcp;    // owns the TCP fd (closed on destruction)
  SslCtxPtr ctx; // owns the SSL_CTX
  SslPtr ssl;    // borrows the fd from |tcp|
  int timeout_ms = 10000;

  Impl() : ctx(nullptr, SSL_CTX_free), ssl(nullptr, SSL_free) {}
};

TlsSocket::TlsSocket() : impl_(std::make_unique<Impl>()) {}

TlsSocket::~TlsSocket()
{
  Close();
}

TlsSocket::TlsSocket(TlsSocket&& other) noexcept = default;

TlsSocket& TlsSocket::operator=(TlsSocket&& other) noexcept = default;

base::Result<TlsSocket>
TlsSocket::Connect(std::string_view host, uint16_t port, const TlsOptions& options)
{
  if (host.empty() || host.find('\0') != std::string_view::npos) {
    return base::Err(base::Error::Network("TLS: invalid peer name"));
  }
  // Some server edges (observed on www.baidu.com) abort the connection
  // instead of answering a TLS 1.3 ClientHello with a protocol_version
  // alert.  Browsers retry such connections with TLS 1.2, so do the same:
  // one retry, capped at TLS 1.2, only when the peer closed the connection
  // before presenting a certificate.  If the retry fails too, the first
  // (more informative) failure is reported.
  std::optional<base::Error> peer_close_error;
  for (;;) {
    const bool tls12_only = peer_close_error.has_value();
    TlsSocket socket;
    socket.impl_->timeout_ms = options.timeout_ms;

    // Plain TCP first; the TLS layer rides on top of this fd.
    const bool use_proxy = !options.proxy_host.empty();
    base::Result<Socket> tcp =
        Socket::Connect(use_proxy ? std::string_view(options.proxy_host) : host,
                        use_proxy ? options.proxy_port : port,
                        options.timeout_ms);
    if (!tcp) {
      return base::Err(tcp.error());
    }
    socket.impl_->tcp = std::move(tcp.value());

    if (use_proxy) {
      const std::string authority = std::string(host) + ":" + std::to_string(port);
      const std::string request = "CONNECT " + authority + " HTTP/1.1\r\nHost: " + authority +
                                  "\r\nProxy-Connection: keep-alive\r\n\r\n";
      const base::Result<std::size_t> sent = socket.impl_->tcp.Send(request);
      if (!sent) {
        return base::Err(sent.error());
      }
      std::string response;
      while (response.find("\r\n\r\n") == std::string::npos) {
        if (response.size() >= 16384) {
          return base::Err(base::Error::Network("proxy CONNECT response headers too large"));
        }
        const base::Result<std::string> chunk = socket.impl_->tcp.Receive(1, options.timeout_ms);
        if (!chunk) {
          return base::Err(chunk.error());
        }
        if (chunk.value().empty()) {
          return base::Err(base::Error::Network("proxy closed before CONNECT response"));
        }
        response += chunk.value();
      }
      const std::size_t status_start = response.find(' ') + 1;
      if (response.rfind("HTTP/1.", 0) != 0 || status_start == 0 ||
          status_start + 3 > response.size() || response[status_start] != '2') {
        const std::size_t line_end = response.find("\r\n");
        return base::Err(
            base::Error::Network("proxy CONNECT failed: " + response.substr(0, line_end)));
      }
    }

    // Bound the socket's blocking operations (used by the TLS BIO during the
    // handshake and by SSL_read/SSL_write) so a stalled peer cannot hang the
    // caller beyond |options.timeout_ms|.
    if (!platform::SetSocketTimeouts(socket.impl_->tcp.fd(), options.timeout_ms)) {
      return base::Err(base::Error::Network("cannot set socket timeouts"));
    }

    SslCtxPtr ctx(SSL_CTX_new(TLS_client_method()), SSL_CTX_free);
    if (!ctx) {
      return base::Err(base::Error::Network("TLS: cannot create context: " + SslErrorString()));
    }
    // Require TLS >= 1.2 (rejects SSLv3 / TLS 1.0 / TLS 1.1).
    SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION);
    if (tls12_only) {
      SSL_CTX_set_max_proto_version(ctx.get(), TLS1_2_VERSION);
    }
    // Verify the peer against the trust store of the machine this process runs
    // on.  SSL_CTX_set_default_verify_paths() must NOT be used here: it resolves
    // the paths compiled into libcrypto, i.e. the *build* machine's layout for a
    // packaged build, and reports success even when that finds no anchor at all
    // (see system_trust_store.h).
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);
    X509_STORE* store = SSL_CTX_get_cert_store(ctx.get());
    const base::Result<TrustStoreLoad> trust_store = LoadSystemTrustStore(store);
    if (!trust_store) {
      return base::Err(trust_store.error());
    }
    if (!options.extra_ca_cert_pem.empty()) {
      BioPtr bio(BIO_new_mem_buf(options.extra_ca_cert_pem.data(),
                                 static_cast<int>(options.extra_ca_cert_pem.size())),
                 BIO_free);
      if (!bio) {
        return base::Err(base::Error::Network("TLS: cannot load extra CA"));
      }
      X509* cert = PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr);
      if (cert == nullptr) {
        return base::Err(
            base::Error::Network("TLS: invalid extra CA certificate: " + SslErrorString()));
      }
      X509Ptr cert_owner(cert, X509_free);
      if (store == nullptr || X509_STORE_add_cert(store, cert) != 1) {
        return base::Err(
            base::Error::Network("TLS: cannot add extra CA certificate: " + SslErrorString()));
      }
    }

    SslPtr ssl(SSL_new(ctx.get()), SSL_free);
    if (!ssl) {
      return base::Err(base::Error::Network("TLS: cannot create session: " + SslErrorString()));
    }
    const std::string host_str(host);
    // IP literals match iPAddress SANs only. SNI carries DNS names only.
    // SSL_ctrl avoids the old-style cast in SSL_set_tlsext_host_name.
    std::uint8_t address[16] = {};
    const bool is_ip = platform::ParseIpv4(host, address) || platform::ParseIpv6(host, address);
    if (!is_ip && SSL_ctrl(ssl.get(),
                           SSL_CTRL_SET_TLSEXT_HOSTNAME,
                           TLSEXT_NAMETYPE_host_name,
                           const_cast<char*>(host_str.c_str())) != 1) {
      return base::Err(base::Error::Network("TLS: cannot set SNI"));
    }
    X509_VERIFY_PARAM* params = SSL_get0_param(ssl.get());
    if (params == nullptr ||
        (is_ip ? X509_VERIFY_PARAM_set1_ip_asc(params, host_str.c_str())
               : X509_VERIFY_PARAM_set1_host(params, host_str.c_str(), host_str.size())) != 1) {
      return base::Err(base::Error::Network("TLS: cannot set hostname check"));
    }
    if (SSL_set_fd(ssl.get(), socket.impl_->tcp.fd()) != 1) {
      return base::Err(base::Error::Network("TLS: cannot attach socket"));
    }

    const int hs = SSL_connect(ssl.get());
    if (hs != 1) {
      const int err = SSL_get_error(ssl.get(), hs);
      if (err == SSL_ERROR_SSL) {
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
        // The peer went away mid-handshake: no certificate was ever presented,
        // so reporting "certificate verification failed" sends the reader down
        // the wrong path.  This is what a proxy that stops tunnelling, a
        // middlebox reset, or an unreachable server edge looks like.
        if (ERR_GET_REASON(ERR_peek_error()) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
          if (peer_close_error.has_value()) {
            return base::Err(*peer_close_error);
          }
          peer_close_error = base::Error::Network(
              "the peer closed the connection during the TLS handshake for " + host_str +
              " (no certificate was received; check the network path or any HTTPS proxy in use)");
          continue; // the only retry, with TLS 1.2
        }
#endif
        // The most common failure is certificate verification; surface the
        // OpenSSL message (e.g. "certificate verify failed").
        if (peer_close_error.has_value()) {
          return base::Err(*peer_close_error);
        }
        return base::Err(
            base::Error::Network("TLS handshake / certificate verification failed for " + host_str +
                                 ": " + SslErrorString()));
      }
      if (peer_close_error.has_value()) {
        return base::Err(*peer_close_error);
      }
      return base::Err(
          base::Error::Network("TLS handshake failed for " + host_str + ": " + SslErrorString()));
    }

    socket.impl_->ctx = std::move(ctx);
    socket.impl_->ssl = std::move(ssl);
    return socket;
  }
}

base::Result<std::size_t> TlsSocket::Send(std::string_view data)
{
  if (impl_->ssl == nullptr) {
    return base::Err(base::Error::Network("TLS: not connected"));
  }
  std::size_t sent = 0;
  while (sent < data.size()) {
    const int n =
        SSL_write(impl_->ssl.get(), data.data() + sent, static_cast<int>(data.size() - sent));
    if (n <= 0) {
      const int err = SSL_get_error(impl_->ssl.get(), n);
      if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
        continue; // blocking socket with timeouts: retry
      }
      return base::Err(base::Error::Network("TLS send failed: " + SslErrorString()));
    }
    sent += static_cast<std::size_t>(n);
  }
  return sent;
}

base::Result<std::string> TlsSocket::ReadSome(std::size_t max_bytes, int timeout_ms)
{
  if (impl_->ssl == nullptr) {
    return base::Err(base::Error::Network("TLS: not connected"));
  }
  if (max_bytes == 0) {
    return std::string();
  }
  char buffer[16384];
  std::string out;
  while (out.empty()) {
    // Hand back data already buffered inside the TLS layer before waiting.
    if (SSL_pending(impl_->ssl.get()) <= 0) {
      const int pr = platform::WaitSocket(impl_->tcp.fd(),
                                          /*want_read=*/true,
                                          /*want_write=*/false,
                                          timeout_ms);
      if (pr == 0) {
        return out; // timeout: nothing arrived
      }
      if (pr < 0) {
        if (platform::IsInterrupted(platform::LastError())) {
          continue;
        }
        return base::Err(base::Error::Network("TLS wait for readable failed"));
      }
    }
    const std::size_t want = std::min<std::size_t>(max_bytes, sizeof(buffer));
    const int n = SSL_read(impl_->ssl.get(), buffer, static_cast<int>(want));
    if (n > 0) {
      out.append(buffer, static_cast<std::size_t>(n));
      break;
    }
    const int err = SSL_get_error(impl_->ssl.get(), n);
    if (err == SSL_ERROR_ZERO_RETURN) {
      return out; // clean TLS shutdown
    }
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
      continue;
    }
    if (err == SSL_ERROR_SSL || (err == SSL_ERROR_SYSCALL && n == 0)) {
      // The peer closed the TCP connection without a complete close_notify
      // (RFC 8448 §6.1); the HTTP layer validates the message framing.
      return out;
    }
    return base::Err(base::Error::Network("TLS read failed: " + SslErrorString()));
  }
  return out;
}

base::Result<std::string> TlsSocket::Receive(std::size_t max_bytes, int timeout_ms)
{
  if (impl_->ssl == nullptr) {
    return base::Err(base::Error::Network("TLS: not connected"));
  }
  std::string out;
  char buffer[16384];
  while (out.size() < max_bytes) {
    // Hand back any data that is already buffered inside the TLS layer
    // before waiting on the socket.
    if (SSL_pending(impl_->ssl.get()) <= 0) {
      const int pr = platform::WaitSocket(impl_->tcp.fd(),
                                          /*want_read=*/true,
                                          /*want_write=*/false,
                                          timeout_ms);
      if (pr == 0) {
        return out; // timeout: hand back what we have
      }
      if (pr < 0) {
        if (platform::IsInterrupted(platform::LastError())) {
          continue;
        }
        return base::Err(base::Error::Network("TLS wait for readable failed"));
      }
    }
    const std::size_t want = std::min<std::size_t>(max_bytes - out.size(), sizeof(buffer));
    const int n = SSL_read(impl_->ssl.get(), buffer, static_cast<int>(want));
    if (n > 0) {
      out.append(buffer, static_cast<std::size_t>(n));
      continue;
    }
    const int err = SSL_get_error(impl_->ssl.get(), n);
    if (err == SSL_ERROR_ZERO_RETURN) {
      return out; // clean TLS shutdown
    }
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
      continue;
    }
    if (err == SSL_ERROR_SSL || (err == SSL_ERROR_SYSCALL && n == 0)) {
      // The peer closed the TCP connection without a complete close_notify
      // (RFC 8448 §6.1).  Some real servers (CDN-fronted sites) do this
      // after sending the full response.  Hand back what we have; the HTTP
      // layer validates the message framing (Content-Length / chunked
      // terminator), so a genuinely truncated response is still rejected
      // there rather than accepted silently.
      return out;
    }
    return base::Err(base::Error::Network("TLS read failed: " + SslErrorString()));
  }
  return out;
}

base::Result<bool> TlsSocket::HasPendingInput()
{
  if (impl_->ssl == nullptr) {
    return base::Err(base::Error::Network("TLS: not connected"));
  }
  // Application data already handed to OpenSSL by an earlier read counts as
  // pending: a pooled connection must be byte-clean before it is reused.
  if (SSL_pending(impl_->ssl.get()) > 0) {
    return true;
  }
  for (;;) {
    const int ready = platform::WaitSocket(impl_->tcp.fd(),
                                           /*want_read=*/true,
                                           /*want_write=*/false,
                                           /*timeout_ms=*/0);
    if (ready >= 0) {
      // A readable TLS connection with no application data pending is a
      // control record (close_notify / alert) or a TCP FIN: not reusable.
      return ready > 0;
    }
    if (!platform::IsInterrupted(platform::LastError())) {
      return base::Err(base::Error::Network("TLS wait for readable failed"));
    }
  }
}

base::Result<TlsSocket::ReceiveOutcome> TlsSocket::ReceiveWithOutcome(std::size_t max_bytes,
                                                                      int timeout_ms)
{
  if (impl_->ssl == nullptr) {
    return base::Err(base::Error::Network("TLS: not connected"));
  }
  ReceiveOutcome outcome;
  char buffer[16384];
  while (outcome.data.size() < max_bytes) {
    // Hand back any data that is already buffered inside the TLS layer
    // before waiting on the socket.
    if (SSL_pending(impl_->ssl.get()) <= 0) {
      const int pr = platform::WaitSocket(impl_->tcp.fd(),
                                          /*want_read=*/true,
                                          /*want_write=*/false,
                                          timeout_ms);
      if (pr == 0) {
        outcome.timed_out = true;
        return outcome;
      }
      if (pr < 0) {
        if (platform::IsInterrupted(platform::LastError())) {
          continue;
        }
        return base::Err(base::Error::Network("TLS wait for readable failed"));
      }
    }
    const std::size_t want = std::min<std::size_t>(max_bytes - outcome.data.size(), sizeof(buffer));
    const int n = SSL_read(impl_->ssl.get(), buffer, static_cast<int>(want));
    if (n > 0) {
      outcome.data.append(buffer, static_cast<std::size_t>(n));
      continue;
    }
    const int err = SSL_get_error(impl_->ssl.get(), n);
    if (err == SSL_ERROR_ZERO_RETURN) {
      return outcome; // clean close_notify: EOF
    }
    if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
      continue;
    }
    if (err == SSL_ERROR_SSL || (err == SSL_ERROR_SYSCALL && n == 0)) {
      // Abrupt TCP close without close_notify: treat as EOF, same as
      // Receive (see its comment for the framing-validation argument).
      return outcome;
    }
    return base::Err(base::Error::Network("TLS read failed: " + SslErrorString()));
  }
  return outcome;
}

base::Result<std::string> TlsSocket::ReceiveAll(int timeout_ms)
{
  if (impl_->ssl == nullptr) {
    return base::Err(base::Error::Network("TLS: not connected"));
  }
  std::string out;
  for (;;) {
    const base::Result<std::string> chunk = Receive(16384, timeout_ms);
    if (!chunk) {
      return chunk;
    }
    if (chunk.value().empty()) {
      return out; // clean close, truncated close or timeout
    }
    out += chunk.value();
  }
}

void TlsSocket::Close()
{
  if (impl_ == nullptr) {
    return;
  }
  if (impl_->ssl != nullptr) {
    // Best-effort close_notify; the socket is closed right after anyway.
    SSL_shutdown(impl_->ssl.get());
  }
  impl_->ssl.reset();
  impl_->ctx.reset();
  impl_->tcp.Close();
}

bool TlsSocket::IsOpen() const
{
  return impl_ != nullptr && impl_->ssl != nullptr;
}

} // namespace neko::network
