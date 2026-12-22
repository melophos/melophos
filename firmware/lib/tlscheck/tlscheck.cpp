#include "tlscheck.h"

namespace melophos {

namespace {

bool validDate(const CertTime &t) {
    if (t.year < 1970 || t.year > 9999 || t.month < 1 || t.month > 12 || t.day < 1 || t.hour < 0 || t.hour > 23 ||
        t.minute < 0 || t.minute > 59 || t.second < 0 || t.second > 60) {
        return false;
    }
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = (t.year % 4 == 0 && t.year % 100 != 0) || t.year % 400 == 0;
    int max = days[t.month - 1] + (t.month == 2 && leap ? 1 : 0);
    return t.day <= max;
}

}  // namespace

int64_t certEpoch(const CertTime &t) {
    if (!validDate(t)) {
        return -1;
    }
    // days from civil, after Howard Hinnant
    int64_t y = t.year - (t.month <= 2 ? 1 : 0);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t mp = t.month > 2 ? t.month - 3 : t.month + 9;
    int64_t doy = (153 * mp + 2) / 5 + t.day - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return days * 86400 + t.hour * 3600 + t.minute * 60 + t.second;
}

CertCheck checkValidity(const CertValidity &v, int64_t now) {
    int64_t from = certEpoch(v.notBefore);
    int64_t to = certEpoch(v.notAfter);
    if (from < 0 || to < 0 || to < from) {
        return CertCheck::Malformed;
    }
    if (now <= 0) {
        return CertCheck::NoClock;
    }
    if (now < from) {
        return CertCheck::NotYetValid;
    }
    if (now > to) {
        return CertCheck::Expired;
    }
    return CertCheck::Ok;
}

CertCheck checkChain(const CertValidity *chain, size_t count, int64_t now) {
    if (chain == nullptr || count == 0 || count > kMaxChain) {
        return CertCheck::Malformed;
    }
    for (size_t i = 0; i < count; i++) {
        CertCheck c = checkValidity(chain[i], now);
        if (c != CertCheck::Ok) {
            return c;
        }
    }
    return CertCheck::Ok;
}

CertCheck checkPresented(const CertValidity *peer, size_t peerCount, const CertValidity *authority, size_t authorityCount,
                         int64_t now) {
    if (peer == nullptr || peerCount == 0) {
        return CertCheck::NoPeer;
    }
    if (authority == nullptr || authorityCount == 0) {
        return CertCheck::NoAuthority;
    }
    CertCheck c = checkChain(peer, peerCount, now);
    if (c != CertCheck::Ok) {
        return c;
    }
    return checkChain(authority, authorityCount, now);
}

bool BoundedBody::add(const uint8_t *data, size_t length) {
    if (overflowed_ || cap_ == 0 || (length > 0 && data == nullptr)) {
        overflowed_ = true;
        return false;
    }
    if (length > cap_ - 1 - length_) {
        overflowed_ = true;
        return false;
    }
    for (size_t i = 0; i < length; i++) {
        buf_[length_ + i] = (char)data[i];
    }
    length_ += length;
    buf_[length_] = '\0';
    return true;
}

BodyRead readReplyBody(BodySource &source, const Clock &clock, BoundedBody &body, int status, long long announced, bool chunked) {
    if ((status >= 100 && status < 200) || status == 204 || status == 304 || announced == 0) {
        return BodyRead::Ok;  // no body: nothing to wait for
    }
    if (chunked) {
        return BodyRead::Chunked;
    }
    if (!body.announcedFits(announced)) {
        return BodyRead::TooLarge;  // refused before a byte is read
    }
    const uint32_t started = clock.nowMs();
    uint32_t lastByte = started;
    unsigned long long got = 0;
    uint8_t chunk[64];
    for (;;) {
        size_t n = source.ready();
        if (n > 0) {
            if (n > sizeof chunk) {
                n = sizeof chunk;
            }
            if (announced > 0 && n > (unsigned long long)announced - got) {
                n = (size_t)((unsigned long long)announced - got);  // never past the announced end
            }
            size_t r = source.read(chunk, n);
            if (r > 0) {
                if (!body.add(chunk, r)) {
                    return BodyRead::TooLarge;
                }
                got += r;
                lastByte = clock.nowMs();
                if (announced > 0 && got == (unsigned long long)announced) {
                    return BodyRead::Ok;
                }
            }
        } else if (!source.open()) {
            return announced > 0 ? BodyRead::Cut : BodyRead::Ok;
        } else {
            if ((uint32_t)(clock.nowMs() - lastByte) >= kBodyIdleMs) {
                return BodyRead::Stalled;
            }
            source.pause();
        }
        if ((uint32_t)(clock.nowMs() - started) >= kBodyTotalMs) {
            return BodyRead::TooSlow;
        }
    }
}

const char *bodyReadText(BodyRead r) {
    switch (r) {
        case BodyRead::Ok:
            return "ok";
        case BodyRead::TooLarge:
            return "the server's reply was larger than the hub accepts";
        case BodyRead::Stalled:
            return "the server stopped sending its reply";
        case BodyRead::TooSlow:
            return "the server's reply took too long";
        case BodyRead::Cut:
            return "the server's reply was cut short";
        default:
            return "the server's reply came in chunks, which the hub does not read";
    }
}

const char *certCheckText(CertCheck c) {
    switch (c) {
        case CertCheck::Ok:
            return "ok";
        case CertCheck::NoClock:
            return "the clock is not set yet, so the broker's certificate cannot be judged";
        case CertCheck::NotYetValid:
            return "the broker's certificate is not valid yet";
        case CertCheck::Expired:
            return "the broker's certificate has expired";
        case CertCheck::NoPeer:
            return "the server presented no certificate that can be dated, so the connection is refused";
        case CertCheck::NoAuthority:
            return "the stored certificate authority could not be read, so the connection is refused";
        default:
            return "the broker's certificate dates are malformed";
    }
}

}  // namespace melophos
