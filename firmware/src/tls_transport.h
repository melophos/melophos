#pragma once

#include <WiFiClientSecure.h>

#include "identity.h"
#include "mqttwire.h"
#include "pairing.h"

namespace melophos {

// TLS to the broker and to the server's HTTPS API. The broker's certificate
// chain is verified against the certificate authority the owner provisioned
// (never compiled in). After the handshake every certificate the server
// presented has its validity dates checked here, because this core's mbedTLS
// has date checking compiled out (see lib/tlscheck). Without a set clock the
// connection is refused, so the hub waits for SNTP before it connects.
//
// Plain connections exist only in a development build and only when the
// owner has switched on the insecure flag. A release build has no such path.
//
// Compiles for the board. It has never run on one: see docs/mqtt.md.
// the hub's trusted wall time, from the ClockGuard (0 until it is believed). Defined in network_esp.cpp
int64_t trustedWallNow();

// connects with the same checks as the broker: the chain against the owner's authority, the host name,
// every certificate's dates and the clock. Returns an error text or nullptr. Used by the update fetcher, from the
// main task. Its authority buffer is that caller's alone: the network task's connections use CheckedClient. A
// client that HTTPClient reconnects on its own is NOT date checked again through this function: CheckedClient is
const char *secureConnect(WiFiClientSecure &c, IdentityStore &identity, const char *host, uint16_t port);

// a TLS client whose every connect, including one HTTPClient makes on its own when the first connection has
// closed, runs the same checks as secureConnect: the clock, the chain and the host name against the owner's
// authority, then the dates of every certificate presented and of the authority. The authority is copied into
// its own heap buffer or into one its owner lends it for the client's life (no buffer is shared between tasks).
// A connect by address alone is refused: the host name could not be checked
class CheckedClient : public WiFiClientSecure {
   public:
    explicit CheckedClient(IdentityStore &identity) : identity_(identity) {}
    // ca: a buffer of idlimits::kCa + 1 bytes that outlives this client and that no other live client uses
    CheckedClient(IdentityStore &identity, char *ca) : identity_(identity), ca_(ca), ownsCa_(false) {}
    ~CheckedClient();
    CheckedClient(const CheckedClient &) = delete;
    CheckedClient &operator=(const CheckedClient &) = delete;
    using WiFiClientSecure::connect;
    int connect(const char *host, uint16_t port) override;
    int connect(IPAddress ip, uint16_t port) override;
    // why the last connect failed, "" when it did not
    const char *why() const { return why_; }

   private:
    IdentityStore &identity_;
    char *ca_ = nullptr;
    bool ownsCa_ = true;
    const char *why_ = "";
};

class TlsTransport : public Transport {
   public:
    explicit TlsTransport(IdentityStore &identity) : identity_(identity) {}
    bool open(const char *host, uint16_t port) override;
    int read(uint8_t *out, size_t cap) override;
    bool write(const uint8_t *data, size_t length) override;
    void close() override;
    bool isOpen() override;
    void idle() override;
    // why the last open failed, for the serial log
    const char *lastError() const { return error_; }

   private:
    IdentityStore &identity_;
    CheckedClient secure_{identity_};
    const char *error_ = "";
};

// the server's HTTPS API. Every call is bounded: 5 s for the TCP connection, 10 s for the TLS handshake, 10 s
// without a header line and then the body's own limits (lib/tlscheck readReplyBody: 5 s without a byte, 10 s in
// all). The name lookup has the network library's limit and a header line has no limit of its own beyond the 10 s
// between lines (docs/mqtt.md)
class HttpsApi : public HttpsPort {
   public:
    explicit HttpsApi(IdentityStore &identity) : identity_(identity) {}
    ~HttpsApi() { delete[] ca_; }
    HttpsApi(const HttpsApi &) = delete;
    HttpsApi &operator=(const HttpsApi &) = delete;
    bool requestIdentity(HttpReply &out) override;
    bool checkDevice(const char *id, const char *secret, HttpReply &out) override;
    bool removeClaim(const char *id, const char *secret, HttpReply &out) override;
    const char *lastError() const { return error_; }

   private:
    IdentityStore &identity_;
    const char *error_ = "";
    // one authority buffer for every call, taken once: the calls run on the network task one at a time and each
    // call's client is gone before the next begins. The broker's client keeps its own, as its connection outlives
    // these calls and the library holds on to the pointer
    char *ca_ = nullptr;
    bool call(const char *method, const char *path, const char *auth, HttpReply &out);
};

}  // namespace melophos
