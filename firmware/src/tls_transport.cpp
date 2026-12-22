#include "tls_transport.h"

#include "melophos_config.h"



#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <mbedtls/x509_crt.h>
#include <string.h>

#include <new>
#include <time.h>

#include "tlscheck.h"

namespace melophos {

namespace {

WiFiClient plainClient;
bool usingPlain = false;
// the authority for secureConnect, used by the update fetcher on the main task only. The network task's
// connections (broker and HTTPS API) each hold their own copy in CheckedClient, so the two tasks never share it
char caPem[idlimits::kCa + 1];

int64_t wallNow() {
    return trustedWallNow();  // never the raw SNTP answer
}

CertValidity validityOf(const mbedtls_x509_crt *c) {
    return CertValidity{CertTime{c->valid_from.year, c->valid_from.mon, c->valid_from.day, c->valid_from.hour, c->valid_from.min, c->valid_from.sec},
                        CertTime{c->valid_to.year, c->valid_to.mon, c->valid_to.day, c->valid_to.hour, c->valid_to.min, c->valid_to.sec}};
}

// the dates of every certificate the server sent and of the authority (ca) the hub holds. The rule, including
// failing closed when there is no peer certificate, is checkPresented in lib/tlscheck
const char *checkPeerDates(WiFiClientSecure &c, const char *ca) {
    CertValidity peer[kMaxChain + 1];
    size_t n = 0;
    // one more than the limit, so a longer chain is seen and refused
    for (const mbedtls_x509_crt *cert = c.getPeerCertificate(); cert != nullptr && n <= kMaxChain; cert = cert->next) {
        peer[n++] = validityOf(cert);
    }
    CertValidity authority[kMaxChain + 1];
    size_t m = 0;
    mbedtls_x509_crt anchor;
    mbedtls_x509_crt_init(&anchor);
    if (mbedtls_x509_crt_parse(&anchor, reinterpret_cast<const unsigned char *>(ca), strlen(ca) + 1) == 0) {
        for (const mbedtls_x509_crt *a = &anchor; a != nullptr && m <= kMaxChain; a = a->next) {
            authority[m++] = validityOf(a);
        }
    }
    mbedtls_x509_crt_free(&anchor);
    CertCheck r = checkPresented(peer, n, authority, m, wallNow());
    return r == CertCheck::Ok ? nullptr : certCheckText(r);
}

// connects, verifies the chain and the dates. Returns an error text or nullptr
const char *secureConnectImpl(WiFiClientSecure &c, IdentityStore &identity, const char *host, uint16_t port) {
    if (wallNow() == 0) {
        return certCheckText(CertCheck::NoClock);  // never connect until the date is known
    }
    if (identity.ca(caPem, sizeof caPem) == 0) {
        return "no certificate authority has been provisioned";
    }
    c.stop();
    c.setCACert(caPem);  // with a CA set the library demands a verified chain and the host name
    c.setTimeout(5);
    c.setHandshakeTimeout(10);  // the core's own default is 120 seconds
    if (!c.connect(host, port)) {
        return "the TLS connection failed: the broker, its certificate or its name was not accepted";
    }
    const char *dates = checkPeerDates(c, caPem);
    if (dates != nullptr) {
        c.stop();
        return dates;
    }
    return nullptr;
}

class MillisClock : public Clock {
   public:
    uint32_t nowMs() const override { return millis(); }
};

// the reply body straight from the connection, read under lib/tlscheck's limits (readReplyBody)
class StreamBody : public BodySource {
   public:
    explicit StreamBody(HTTPClient &http) : http_(http), stream_(http.getStreamPtr()) {}
    size_t ready() override {
        int n = stream_ != nullptr ? stream_->available() : 0;
        return n > 0 ? (size_t)n : 0;
    }
    size_t read(uint8_t *out, size_t cap) override {
        int n = stream_ != nullptr ? stream_->read(out, cap) : 0;
        return n > 0 ? (size_t)n : 0;
    }
    bool open() override { return stream_ != nullptr && http_.connected(); }
    void pause() override { delay(1); }

   private:
    HTTPClient &http_;
    WiFiClient *stream_;
};

}  // namespace

const char *secureConnect(WiFiClientSecure &c, IdentityStore &identity, const char *host, uint16_t port) {
    return secureConnectImpl(c, identity, host, port);
}

CheckedClient::~CheckedClient() {
    stop();
    setCACert(nullptr);  // the library keeps the pointer: it must not outlive the buffer
    if (ownsCa_) {
        delete[] ca_;
    }
}

int CheckedClient::connect(IPAddress, uint16_t) {
    why_ = "a connection by address alone is refused: the host name could not be checked";
    return 0;
}

int CheckedClient::connect(const char *host, uint16_t port) {
    why_ = "";
    if (wallNow() == 0) {
        why_ = certCheckText(CertCheck::NoClock);  // never connect until the date is known
        return 0;
    }
    if (ca_ == nullptr) {
        ca_ = new (std::nothrow) char[idlimits::kCa + 1];
        if (ca_ == nullptr) {
            why_ = "no memory for the certificate authority";
            return 0;
        }
    }
    if (identity_.ca(ca_, idlimits::kCa + 1) == 0) {
        why_ = "no certificate authority has been provisioned";
        return 0;
    }
    stop();
    setCACert(ca_);  // with a CA set the library demands a verified chain and the host name
    setTimeout(5);
    setHandshakeTimeout(10);  // the core's own default is 120 seconds
    if (!WiFiClientSecure::connect(host, port)) {
        why_ = "the TLS connection failed: the broker, its certificate or its name was not accepted";
        return 0;
    }
    const char *dates = checkPeerDates(*this, ca_);
    if (dates != nullptr) {
        stop();
        why_ = dates;
        return 0;
    }
    return 1;
}

bool TlsTransport::open(const char *host, uint16_t port) {
    usingPlain = false;
    error_ = "";
#ifndef MELOPHOS_RELEASE
    if (identity_.insecure()) {
        usingPlain = true;
        plainClient.stop();
        plainClient.setTimeout(5);
        return plainClient.connect(host, port);
    }
#endif
    if (port == kPlainMqttPort) {
        error_ = "port 1883 is the plain development listener: use the TLS port 8883";
        Serial.printf("mqtt: %s\n", error_);
        return false;
    }
    if (!secure_.connect(host, port)) {
        error_ = secure_.why();
        Serial.printf("mqtt: %s\n", error_);
        return false;
    }
    error_ = "";
    return true;
}

int TlsTransport::read(uint8_t *out, size_t cap) {
    WiFiClient &c = usingPlain ? static_cast<WiFiClient &>(plainClient) : static_cast<WiFiClient &>(secure_);
    int avail = c.available();
    if (avail > 0) {
        return c.read(out, cap > (size_t)avail ? (size_t)avail : cap);
    }
    return c.connected() ? 0 : -1;
}

bool TlsTransport::write(const uint8_t *data, size_t length) {
    WiFiClient &c = usingPlain ? static_cast<WiFiClient &>(plainClient) : static_cast<WiFiClient &>(secure_);
    return c.write(data, length) == length;
}

void TlsTransport::close() {
    plainClient.stop();
    secure_.stop();
}

bool TlsTransport::isOpen() {
    return usingPlain ? plainClient.connected() : secure_.connected();
}

void TlsTransport::idle() {
    delay(1);
}

bool HttpsApi::call(const char *method, const char *path, const char *auth, HttpReply &out) {
    out.status = 0;
    out.length = 0;
    out.retryAfterS = 0;
    char host[80];
    uint16_t port;
    if (!identity_.api(host, sizeof host, port)) {
        error_ = "the server address has not been provisioned";
        return false;
    }
    if (ca_ == nullptr) {
        ca_ = new (std::nothrow) char[idlimits::kCa + 1];
        if (ca_ == nullptr) {
            error_ = "no memory for the certificate authority";
            return false;
        }
    }
    CheckedClient client(identity_, ca_);  // a reconnect inside HTTPClient goes through the same checks
    if (!client.connect(host, port)) {
        error_ = client.why();
        return false;
    }
    HTTPClient http;
    http.setReuse(false);  // asks the server to close after the reply, so a body with no length ends with it
    http.setConnectTimeout(8000);
    http.setTimeout(10000);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);  // a redirect could leave the verified host
    const char *keys[] = {"Retry-After", "Transfer-Encoding"};
    http.collectHeaders(keys, 2);
    if (!http.begin(client, host, port, path, true)) {
        error_ = "the request could not start";
        return false;
    }
    if (auth) {
        http.addHeader("Authorization", auth);
    }
    int code = !strcmp(method, "POST") ? http.POST((uint8_t *)"", 0) : !strcmp(method, "DELETE") ? http.sendRequest("DELETE") : http.GET();
    if (code <= 0) {
        http.end();
        error_ = "the server did not answer";
        return false;
    }
    if (http.hasHeader("Retry-After")) {
        out.retryAfterS = (uint32_t)http.header("Retry-After").toInt();
    }
    // the body is read into the reply buffer and no further, under its own time limits: one that is too long, too
    // slow, cut short or chunked is refused whole and never parsed. Its status goes with it (a 401 or a 429 with
    // such a body counts as a network failure)
    String encoding = http.header("Transfer-Encoding");
    encoding.toLowerCase();
    BoundedBody body(out.body, sizeof out.body);
    StreamBody source(http);
    MillisClock clock;
    BodyRead read = readReplyBody(source, clock, body, code, http.getSize(), encoding.indexOf("chunked") >= 0);
    http.end();
    if (read != BodyRead::Ok) {
        out.retryAfterS = 0;
        out.length = 0;
        out.body[0] = '\0';
        error_ = bodyReadText(read);
        return false;
    }
    out.status = code;
    out.length = body.length();
    return true;
}

bool HttpsApi::requestIdentity(HttpReply &out) {
    return call("POST", "/api/v1/pairing", nullptr, out);
}

bool HttpsApi::checkDevice(const char *id, const char *secret, HttpReply &out) {
    char auth[170];
    snprintf(auth, sizeof auth, "Device %s:%s", id, secret);
    return call("GET", "/api/v1/device", auth, out);
}

bool HttpsApi::removeClaim(const char *id, const char *secret, HttpReply &out) {
    char auth[170];
    snprintf(auth, sizeof auth, "Device %s:%s", id, secret);
    return call("DELETE", "/api/v1/device/claim", auth, out);
}

}  // namespace melophos
