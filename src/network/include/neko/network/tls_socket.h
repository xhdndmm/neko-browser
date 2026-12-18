#pragma once

#include "neko/base/status.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace neko::network {

// Optional TLS connection settings.
struct TlsOptions
{
  // PEM certificate of an additional trust anchor.  Certificate verification
  // is always on; this only adds a CA to the trust store (used by tests with
  // a locally-generated CA).  Empty by default.
  std::string extra_ca_cert_pem;

  // Bounds the TCP connect, the TLS handshake and each read.
  int timeout_ms = 10000;

  // Optional HTTP proxy endpoint.  When set, HTTPS connections establish an
  // HTTP CONNECT tunnel before starting TLS to the requested host.
  std::string proxy_host;
  uint16_t proxy_port = 0;
};

// A TLS (SSL/TLS) client socket over a TCP connection, wrapping OpenSSL
// behind this project-owned interface.  Performs the TLS handshake with SNI,
// and verifies the server certificate against the trust store of the host
// machine plus any |extra_ca_cert_pem| anchor, including hostname
// verification.
//
// TlsSocket is move-only, like Socket.  It is NOT thread-safe: one connection
// per object, used from one thread.
class TlsSocket
{
public:
  TlsSocket();
  ~TlsSocket();

  TlsSocket(TlsSocket&& other) noexcept;
  TlsSocket& operator=(TlsSocket&& other) noexcept;
  TlsSocket(const TlsSocket&) = delete;
  TlsSocket& operator=(const TlsSocket&) = delete;

  // Resolves |host|, connects a TCP socket and performs a TLS handshake.
  // DNS names are used for SNI and hostname verification. IP literals are
  // checked against IP SANs without sending SNI. Returns a Network
  // error when the handshake or certificate verification fails.
  static base::Result<TlsSocket>
  Connect(std::string_view host, uint16_t port, const TlsOptions& options = {});

  base::Result<std::size_t> Send(std::string_view data);
  // Reads up to |max_bytes| bytes, returning whatever is available without
  // waiting for a clean TLS close.  An empty result means the peer closed or
  // the timeout elapsed before any byte arrived.  A peer that closes the TCP
  // connection without a close_notify alert is treated as EOF here: the
  // completeness of the HTTP message is validated by the HTTP layer (via
  // Content-Length / the chunked terminator), which keeps a truncated-stream
  // attack from being accepted silently.
  //
  // Use ReceiveWithOutcome when the caller must tell "timeout" apart from
  // "peer closed" (polling protocols such as WebSocket).
  base::Result<std::string> Receive(std::size_t max_bytes, int timeout_ms = 10000);

  // The outcome of a receive attempt, distinguishing a deadline from EOF.
  struct ReceiveOutcome
  {
    std::string data;       // bytes received (possibly empty)
    bool timed_out = false; // deadline elapsed with no new byte available
  };
  base::Result<ReceiveOutcome> ReceiveWithOutcome(std::size_t max_bytes, int timeout_ms = 10000);
  // Reads until a clean TLS close, EOF or |timeout_ms|, returning everything
  // received so far.
  base::Result<std::string> ReceiveAll(int timeout_ms = 10000);

  // Reads once.  Returns as soon as any bytes are available, without waiting to
  // fill |max_bytes|; an empty result means the deadline elapsed or the peer
  // closed.  This is the primitive a framing-aware reader needs: it must never
  // sit waiting for bytes that belong to a *later* message (which is what makes
  // a persistent HTTP/1.1 connection usable at all).
  base::Result<std::string> ReadSome(std::size_t max_bytes, int timeout_ms = 10000);

  // Non-consuming readiness probe, TLS-aware.  |true| when application data or
  // a TLS record (including close_notify) is waiting, |false| when the
  // connection is idle.  Used to validate a pooled keep-alive connection
  // before reuse; never consumes bytes.
  base::Result<bool> HasPendingInput();

  void Close();
  bool IsOpen() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace neko::network
