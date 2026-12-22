#pragma once

#include <stddef.h>
#include <stdint.h>

#include "hal.h"

namespace melophos {

// the Arduino ESP32 core this project pins (4.20017.260907) builds mbedTLS with
// CONFIG_MBEDTLS_HAVE_TIME_DATE switched off on both the ESP32-S3 and the
// classic ESP32, so the library checks the chain's signatures and the host
// name but NOT the validity dates. We check them ourselves after the handshake,
// for every certificate the broker presented.
struct CertTime {
    int year, month, day, hour, minute, second;  // as in the certificate, UTC
};

struct CertValidity {
    CertTime notBefore;
    CertTime notAfter;
};

// seconds since 1970 for a UTC date or -1 when the fields are out of range
int64_t certEpoch(const CertTime &t);

enum class CertCheck : uint8_t { Ok, NoClock, NotYetValid, Expired, Malformed, NoPeer, NoAuthority };

// now is the hub's wall clock in epoch seconds, 0 while it is not set. With no
// clock the answer is NoClock and the caller must refuse the connection: a
// certificate cannot be judged without the date.
CertCheck checkValidity(const CertValidity &v, int64_t now);

// the whole presented chain: every certificate is dated, the first failure wins. A chain of more than
// kMaxChain certificates is refused outright, not truncated
const size_t kMaxChain = 10;
CertCheck checkChain(const CertValidity *chain, size_t count, int64_t now);

// the decision after every handshake. peer is what the server presented (the library's getPeerCertificate chain)
// and authority the certificate authority the hub holds, parsed from its PEM. Fails closed: with no peer
// certificate to read (a library built without MBEDTLS_SSL_KEEP_PEER_CERTIFICATE) the dates cannot be judged, so the
// connection is refused (NoPeer). An authority that does not parse is refused too (NoAuthority) rather than
// leaving its dates unchecked. Each list may hold up to kMaxChain certificates and every one is dated
CertCheck checkPresented(const CertValidity *peer, size_t peerCount, const CertValidity *authority, size_t authorityCount,
                         int64_t now);

const char *certCheckText(CertCheck c);

// the body of a reply from the server's HTTPS API, held while it fits. The hub's replies are a few hundred bytes,
// so one that does not fit is refused whole (never cut short, never read on into memory). cap counts the
// terminating zero
class BoundedBody {
   public:
    BoundedBody(char *buffer, size_t cap) : buf_(buffer), cap_(cap) {
        if (cap_ > 0) {
            buf_[0] = '\0';
        }
    }
    // false once the body is longer than cap - 1 bytes. Nothing more is kept after that
    bool add(const uint8_t *data, size_t length);
    // a Content-Length the server announced (-1 when it did not): false when it cannot fit or is not a length
    bool announcedFits(long long contentLength) const {
        return contentLength == -1 || (contentLength >= 0 && (unsigned long long)contentLength < cap_);
    }
    bool overflowed() const { return overflowed_; }
    size_t length() const { return length_; }

   private:
    char *buf_;
    size_t cap_;
    size_t length_ = 0;
    bool overflowed_ = false;
};

// where a reply's body comes from, behind a seam so its time limits are tested on the host. The board's reads the
// HTTPClient stream (src/tls_transport.cpp)
class BodySource {
   public:
    virtual ~BodySource() {}
    // bytes that can be read now without waiting
    virtual size_t ready() = 0;
    // reads up to cap of them and returns how many it read
    virtual size_t read(uint8_t *out, size_t cap) = 0;
    // false once the server has closed the connection
    virtual bool open() = 0;
    // waits a moment before looking again (delay(1) on the board)
    virtual void pause() = 0;
};

// a body waits at most kBodyIdleMs for its next byte and kBodyTotalMs in all, so a server that stalls or drips
// cannot hold the network task (and with it the broker connection) for long
const uint32_t kBodyIdleMs = 5000;
const uint32_t kBodyTotalMs = 10000;

enum class BodyRead : uint8_t { Ok, TooLarge, Stalled, TooSlow, Cut, Chunked };

// reads the body of a reply with this status and announced Content-Length (-1 when none) into body. A 1xx, 204 or
// 304 reply and one that announced 0 bytes have no body: it returns at once and never waits. A chunked body is
// refused (the stream would carry the chunk framing). The body ends when the announced length has arrived or, with
// none announced, when the server closes the connection; closed short of the announced length it is Cut
BodyRead readReplyBody(BodySource &source, const Clock &clock, BoundedBody &body, int status, long long announced, bool chunked);

const char *bodyReadText(BodyRead r);

}  // namespace melophos
