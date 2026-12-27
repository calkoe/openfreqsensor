#include "tls_client.h"
#include <Arduino.h>
#include <esp_random.h>
#include <new>
#include <string.h>
#include "bssl/bearssl.h"

namespace {

// ---- certificate bundle ----------------------------------------------------
// Layout (big endian): u16 count, then per CA: u16 nameLen, u16 keyLen, subject
// (DER), SubjectPublicKeyInfo (DER).

uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }

// Reads one DER element with the expected tag. Advances p behind it.
bool der(const uint8_t*& p, const uint8_t* end, uint8_t tag, const uint8_t*& body, size_t& len) {
    if (end - p < 2 || p[0] != tag) return false;
    size_t n = p[1];
    p += 2;
    if (n & 0x80) {
        size_t k = n & 0x7f;
        if (k == 0 || k > 2 || (size_t)(end - p) < k) return false;
        for (n = 0; k; k--) n = n << 8 | *p++;
    }
    if ((size_t)(end - p) < n) return false;
    body = p; len = n; p += n;
    return true;
}

bool parseKey(const uint8_t* p, size_t len, br_x509_pkey& out) {
    static const uint8_t OID_RSA[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01};
    static const uint8_t OID_EC[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01};
    static const uint8_t OID_P256[] = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07};
    static const uint8_t OID_P384[] = {0x2b, 0x81, 0x04, 0x00, 0x22};
    static const uint8_t OID_P521[] = {0x2b, 0x81, 0x04, 0x00, 0x23};
    auto is = [](const uint8_t* b, size_t n, const uint8_t* o, size_t on) { return n == on && !memcmp(b, o, on); };
    const uint8_t *end = p + len, *seq, *alg, *oid, *bits;
    size_t seqN, algN, oidN, bitsN;
    if (!der(p, end, 0x30, seq, seqN)) return false;
    p = seq; end = seq + seqN;
    if (!der(p, end, 0x30, alg, algN) || !der(p, end, 0x03, bits, bitsN) || bitsN < 2 || bits[0]) return false;
    bits++; bitsN--;
    p = alg; end = alg + algN;
    if (!der(p, end, 0x06, oid, oidN)) return false;
    if (is(oid, oidN, OID_RSA, sizeof OID_RSA)) {
        const uint8_t *n, *e;
        size_t nN, eN;
        p = bits; end = bits + bitsN;
        if (!der(p, end, 0x30, seq, seqN)) return false;
        p = seq; end = seq + seqN;
        if (!der(p, end, 0x02, n, nN) || !der(p, end, 0x02, e, eN)) return false;
        while (nN && !*n) { n++; nN--; }
        out.key_type = BR_KEYTYPE_RSA;
        out.key.rsa.n = const_cast<uint8_t*>(n); out.key.rsa.nlen = nN;
        out.key.rsa.e = const_cast<uint8_t*>(e); out.key.rsa.elen = eN;
        return nN > 0;
    }
    if (is(oid, oidN, OID_EC, sizeof OID_EC)) {
        if (!der(p, end, 0x06, oid, oidN)) return false;
        int curve = is(oid, oidN, OID_P256, sizeof OID_P256) ? BR_EC_secp256r1
                  : is(oid, oidN, OID_P384, sizeof OID_P384) ? BR_EC_secp384r1
                  : is(oid, oidN, OID_P521, sizeof OID_P521) ? BR_EC_secp521r1 : 0;
        if (!curve) return false;
        out.key_type = BR_KEYTYPE_EC;
        out.key.ec.curve = curve;
        out.key.ec.q = const_cast<uint8_t*>(bits); out.key.ec.qlen = bitsN;
        return true;
    }
    return false;
}

// BearSSL's certificate check with the bundle as trust store. BearSSL wants all root
// certificates decoded in RAM; this looks up only the one that is needed, as soon as
// the issuer of a certificate is known. The trust check follows at its end.
struct Verifier {
    br_x509_minimal_context xc;   // must be first, BearSSL passes its address
    const uint8_t* bundle;
    br_x509_trust_anchor ta;
    uint8_t issuer[32];           // SHA-256 of the issuer name looked up last

    void begin(const uint8_t* b, uint32_t epoch) {
        static const br_x509_class vtable = [] { br_x509_class v = br_x509_minimal_vtable; v.append = append; return v; }();
        bundle = b;
        memset(issuer, 0, sizeof issuer);
        xc.vtable = &vtable;
        br_x509_minimal_set_time(&xc, epoch / 86400 + 719528, epoch % 86400);
    }

    static void append(const br_x509_class** c, const unsigned char* b, size_t n) {
        Verifier* v = reinterpret_cast<Verifier*>(c);
        while (n) {   // small steps: at least a public key and a signature follow the issuer
            size_t k = n < 32 ? n : 32;
            br_x509_minimal_vtable.append(c, b, k);
            b += k; n -= k;
            if (memcmp(v->issuer, v->xc.next_dn_hash, 32)) {
                memcpy(v->issuer, v->xc.next_dn_hash, 32);
                v->xc.trust_anchors = &v->ta;
                v->xc.trust_anchors_num = v->find() ? 1 : 0;
            }
        }
    }

    bool find() {
        const uint8_t* p = bundle;
        uint16_t count = be16(p);
        p += 2;
        for (uint16_t i = 0; i < count; i++) {
            size_t nameLen = be16(p), keyLen = be16(p + 2);
            const uint8_t* name = p + 4;
            p = name + nameLen + keyLen;
            uint8_t h[32];
            br_sha256_context sc;
            br_sha256_init(&sc);
            br_sha256_update(&sc, name, nameLen);
            br_sha256_out(&sc, h);
            if (memcmp(h, issuer, 32)) continue;
            memset(&ta, 0, sizeof ta);
            ta.dn.data = const_cast<uint8_t*>(name);
            ta.dn.len = nameLen;
            ta.flags = BR_X509_TA_CA;
            return parseKey(name + nameLen, keyLen, ta.pkey);
        }
        return false;
    }
};

// ---- "insecure" X.509 engine: takes the key of the first certificate --------
struct AnyCert {
    const br_x509_class* vtable;
    br_x509_decoder_context dec;
    bool first;

    static AnyCert* self(const br_x509_class** c) { return reinterpret_cast<AnyCert*>(c); }
    static void startChain(const br_x509_class** c, const char*) {
        self(c)->first = true;
        br_x509_decoder_init(&self(c)->dec, nullptr, nullptr);
    }
    static void startCert(const br_x509_class**, uint32_t) {}
    static void append(const br_x509_class** c, const unsigned char* b, size_t n) { if (self(c)->first) br_x509_decoder_push(&self(c)->dec, b, n); }
    static void endCert(const br_x509_class** c) { self(c)->first = false; }
    static unsigned endChain(const br_x509_class** c) { return br_x509_decoder_last_error(&self(c)->dec); }
    static const br_x509_pkey* pkey(const br_x509_class* const* c, unsigned* usages) {
        if (usages) *usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
        return br_x509_decoder_get_pkey(&reinterpret_cast<AnyCert*>(const_cast<const br_x509_class**>(c))->dec);
    }
};
const br_x509_class ANY_CERT = {sizeof(AnyCert), AnyCert::startChain, AnyCert::startCert, AnyCert::append,
                                AnyCert::endCert, AnyCert::endChain, AnyCert::pkey};

}  // namespace

struct TlsClient::Ctx {
    br_ssl_client_context sc;
    Verifier check;
    AnyCert any;
    uint8_t out[1024 + 85];   // we send small records only
    uint8_t* in = nullptr;    // the peer may send full 16 KB records
    ~Ctx() { free(in); }
};

int TlsClient::fail(int e) { stop(); err_ = e; return 0; }

int TlsClient::connect(IPAddress ip, uint16_t port) {
    String s = ip.toString();
    return connect(s.c_str(), port);
}

int TlsClient::connect(const char* host, uint16_t port) {
    stop();
    err_ = None;
    if (bundle_ && epoch_ < 1600000000u) return fail(NoTime);
    // Memory first: no point in bothering the server otherwise.
    c_ = new (std::nothrow) Ctx;
    const size_t inSize = inSize_ ? inSize_ : BR_SSL_BUFSIZE_INPUT;
    if (c_) c_->in = static_cast<uint8_t*>(malloc(inSize));
    if (!c_ || !c_->in) return fail(NoMemory);
    if (!tcp_.connect(host, port, CONNECT_MS)) return fail(Tcp);
    tcp_.setNoDelay(true);

    br_ssl_client_init_full(&c_->sc, &c_->check.xc, nullptr, 0);
    br_ssl_engine_context* eng = &c_->sc.eng;
    br_ssl_engine_set_versions(eng, BR_TLS12, BR_TLS12);
    if (bundle_) {
        c_->check.begin(bundle_, epoch_);
    } else {
        c_->any.vtable = &ANY_CERT;
        br_ssl_engine_set_x509(eng, &c_->any.vtable);
    }
    br_ssl_engine_set_buffers_bidi(eng, c_->in, inSize, c_->out, sizeof c_->out);
    uint8_t seed[32];
    esp_fill_random(seed, sizeof seed);
    br_ssl_engine_inject_entropy(eng, seed, sizeof seed);
    if (!br_ssl_client_reset(&c_->sc, host, 0)) return fail(br_ssl_engine_last_error(eng));

    if (!pump(BR_SSL_SENDAPP, HANDSHAKE_MS)) {
        int e = c_ ? br_ssl_engine_last_error(eng) : 0;
        return fail(e ? e : tcp_.connected() ? Timeout : Closed);
    }
    return 1;
}

bool TlsClient::pump(unsigned target, uint32_t waitMs) {
    if (!c_) return false;
    br_ssl_engine_context* eng = &c_->sc.eng;
    const uint32_t t0 = millis();
    for (;;) {
        const unsigned st = br_ssl_engine_current_state(eng);
        if (st & BR_SSL_CLOSED) return false;
        if (st & BR_SSL_SENDREC) {   // always drain the output first
            size_t n;
            uint8_t* b = br_ssl_engine_sendrec_buf(eng, &n);
            size_t w = tcp_.write(b, n);   // bounded by the socket timeout
            if (!w) return false;
            br_ssl_engine_sendrec_ack(eng, w);
            continue;
        }
        if (st & target) return true;
        int av = 0;
        if (st & BR_SSL_RECVREC) {
            av = tcp_.available();
            if (av > 0) {
                size_t n;
                uint8_t* b = br_ssl_engine_recvrec_buf(eng, &n);
                int r = tcp_.read(b, n < (size_t)av ? n : (size_t)av);
                if (r > 0) { br_ssl_engine_recvrec_ack(eng, r); continue; }
            }
        }
        if (av <= 0 && !tcp_.connected()) return false;
        if (millis() - t0 >= waitMs) return false;
        vTaskDelay(pdMS_TO_TICKS(5));
    }
}

size_t TlsClient::write(const uint8_t* buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        if (!pump(BR_SSL_SENDAPP, IO_MS)) return done;
        size_t n;
        uint8_t* b = br_ssl_engine_sendapp_buf(&c_->sc.eng, &n);
        if (n > len - done) n = len - done;
        memcpy(b, buf + done, n);
        br_ssl_engine_sendapp_ack(&c_->sc.eng, n);
        done += n;
    }
    flush();
    return done;
}

void TlsClient::flush() {
    if (!c_) return;
    br_ssl_engine_flush(&c_->sc.eng, 0);
    pump(BR_SSL_SENDAPP, IO_MS);
}

int TlsClient::available() {
    if (!c_) return 0;
    // PubSubClient polls this in a tight loop while it waits for an answer.
    if (!pump(BR_SSL_RECVAPP, 0)) { vTaskDelay(1); return 0; }
    size_t n;
    return br_ssl_engine_recvapp_buf(&c_->sc.eng, &n) ? (int)n : 0;
}

int TlsClient::read(uint8_t* buf, size_t len) {
    int av = available();
    if (av <= 0) return -1;
    size_t n;
    uint8_t* b = br_ssl_engine_recvapp_buf(&c_->sc.eng, &n);
    if (n > len) n = len;
    memcpy(buf, b, n);
    br_ssl_engine_recvapp_ack(&c_->sc.eng, n);
    return (int)n;
}

int TlsClient::read() { uint8_t b; return read(&b, 1) == 1 ? b : -1; }

int TlsClient::peek() {
    if (available() <= 0) return -1;
    size_t n;
    return *br_ssl_engine_recvapp_buf(&c_->sc.eng, &n);
}

uint8_t TlsClient::connected() {
    if (!c_) return 0;
    if (available() > 0) return 1;   // unread data counts, like WiFiClient
    if (br_ssl_engine_current_state(&c_->sc.eng) & BR_SSL_CLOSED) return 0;
    return tcp_.connected();
}

void TlsClient::stop() {
    if (c_) {
        // One attempt to say goodbye, without waiting for the answer.
        if (tcp_.connected() && !(br_ssl_engine_current_state(&c_->sc.eng) & BR_SSL_CLOSED)) {
            br_ssl_engine_close(&c_->sc.eng);
            pump(0, 0);
        }
    }
    tcp_.stop();
    delete c_;
    c_ = nullptr;
}
