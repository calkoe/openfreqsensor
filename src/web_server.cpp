// HTTP server (esp_http_server). Every handler runs in the single server task,
// so request scratch memory is static and shared. Responses are streamed in
// chunks of at most ~1 KB from stack buffers.
#include "web_server.h"
#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_core_dump.h>
#include <esp_http_server.h>
#include <esp_partition.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <lwip/sockets.h>
#include <mbedtls/md.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/sha256.h>
#include <errno.h>
#include <string.h>
#include <memory>
#include "app_state.h"
#include "board.h"
#include "config_store.h"
#include "data_store.h"
#include "history.h"
#include "mesh_link.h"
#include "net_manager.h"
#include "ota.h"
#include "push_link.h"
#include "settings.h"
#include "syslog.h"
#include "web_util.h"
#include "generated/web_index.h"

using webutil::JsonBuf;

namespace web {

// ------------------------------------------------------------------ constants
static constexpr size_t MAX_BODY = 4096;
static constexpr uint32_t PBKDF2_ITERATIONS = 5000;  // ~150-300 ms on ESP32, see syslog "pbkdf2" (verify on hardware)
static constexpr int MAX_SESSIONS = 4;
static constexpr uint64_t SESSION_MS = 12ull * 3600 * 1000;
static constexpr size_t CHUNK = 1024;

static httpd_handle_t server = nullptr;

// Scratch memory, only touched by handlers (one server task).
static config::Ref g_cfg;
static size_t g_unread = 0;  // body bytes of the current request not read yet
static webutil::IpLockouts g_lock;
static webutil::GlobalLimit g_glob;
static uint32_t g_peer = 0;       // folded address of the current client
static uint32_t g_deadline = 0;   // millis() at which the current response is abandoned

// Settings for the current request, renewed by beginRequest().
static const Settings& cfg() { return *g_cfg; }

// ------------------------------------------------------------------ responses
static const char* statusLine(int code) {
    switch (code) {
        case 200: return "200 OK";
        case 202: return "202 Accepted";
        case 302: return "302 Found";
        case 304: return "304 Not Modified";
        case 400: return "400 Bad Request";
        case 401: return "401 Unauthorized";
        case 403: return "403 Forbidden";
        case 404: return "404 Not Found";
        case 405: return "405 Method Not Allowed";
        case 408: return "408 Request Timeout";
        case 409: return "409 Conflict";
        case 413: return "413 Payload Too Large";
        case 429: return "429 Too Many Requests";
        case 503: return "503 Service Unavailable";
        default: return "500 Internal Server Error";
    }
}

static void apiHeaders(httpd_req_t* req, const char* type = "application/json") {
    httpd_resp_set_type(req, type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
}

// An error while part of the body is unread ends the connection: the rest of
// the stream could not be told apart from the next request.
static esp_err_t sendErr(httpd_req_t* req, int code, const char* err, const char* field = nullptr,
                         const char* msg = nullptr, uint32_t retryS = 0) {
    char b[560];
    JsonBuf j(b, sizeof b);
    j.raw("{\"error\":").str(err);
    if (field) j.raw(",\"field\":").str(field);
    if (msg) j.raw(",\"msg\":").str(msg);
    if (retryS) j.raw(",\"retryS\":").u(retryS);
    j.ch('}');
    httpd_resp_set_status(req, statusLine(code));
    apiHeaders(req);
    if (j.overflow()) httpd_resp_send(req, "{\"error\":\"internal\"}", HTTPD_RESP_USE_STRLEN);
    else httpd_resp_send(req, j.data(), j.size());
    return g_unread ? ESP_FAIL : ESP_OK;
}

static esp_err_t sendJson(httpd_req_t* req, int code, const JsonBuf& j) {
    httpd_resp_set_status(req, statusLine(code));
    apiHeaders(req);
    return httpd_resp_send(req, j.data(), j.size());
}

static esp_err_t sendEmpty(httpd_req_t* req, int code = 200) {
    char b[4]; JsonBuf j(b, sizeof b); j.raw("{}");
    return sendJson(req, code, j);
}

static esp_err_t errBusy(httpd_req_t* r, const char* msg) { return sendErr(r, 409, "busy", nullptr, msg); }
static esp_err_t errInvalid(httpd_req_t* r, const char* field, const char* msg) { return sendErr(r, 400, "invalid", field, msg); }
static esp_err_t errInternal(httpd_req_t* r, const char* msg) { return sendErr(r, 500, "internal", nullptr, msg); }
static esp_err_t errMemory(httpd_req_t* r) { return sendErr(r, 503, "memory", nullptr, "Not enough memory, please try again"); }

static bool late() { return (int32_t)(millis() - g_deadline) > 0; }

// Data on its way to the browser takes heap. If little is left, give it a moment to arrive.
static esp_err_t sendChunk(httpd_req_t* req, const char* buf, size_t n) {
    for (int i = 0; i < 50 && ESP.getFreeHeap() < 16 * 1024; i++) vTaskDelay(pdMS_TO_TICKS(10));   // at most 0.5 s
    return httpd_resp_send_chunk(req, buf, n);
}

// Streams JSON through a fixed buffer: reserve() flushes when the next unit
// might not fit.
class Chunker {
public:
    Chunker(httpd_req_t* r, char* buf, size_t cap, const char* type = "application/json")
        : r_(r), buf_(buf), j_(buf, cap) { apiHeaders(r, type); }
    JsonBuf& j() { return j_; }
    void reserve(size_t n) { if (j_.room() < n) flush(); }
    void flush() {
        if (j_.size() && !failed_) {
            if (j_.overflow() || late() || sendChunk(r_, buf_, j_.size()) != ESP_OK) failed_ = true;
        }
        j_.clear();
    }
    esp_err_t finish() {
        flush();
        if (!failed_) failed_ = sendChunk(r_, nullptr, 0) != ESP_OK;
        return failed_ ? ESP_FAIL : ESP_OK;
    }
    bool failed() const { return failed_; }
private:
    httpd_req_t* r_; char* buf_; JsonBuf j_; bool failed_ = false;
};

// ArduinoJson output -> chunks (config only).
class ChunkPrint : public Print {
public:
    explicit ChunkPrint(httpd_req_t* r) : r_(r) {}
    size_t write(uint8_t c) override { return write(&c, 1); }
    size_t write(const uint8_t* d, size_t n) override {
        size_t done = 0;
        while (done < n) {
            size_t k = sizeof(b_) - len_ < n - done ? sizeof(b_) - len_ : n - done;
            memcpy(b_ + len_, d + done, k); len_ += k; done += k;
            if (len_ == sizeof(b_)) flush();
        }
        return n;
    }
    void flush() {
        if (len_ && !failed_) failed_ = late() || sendChunk(r_, b_, len_) != ESP_OK;
        len_ = 0;
    }
    esp_err_t finish() {
        flush();
        if (!failed_) failed_ = sendChunk(r_, nullptr, 0) != ESP_OK;
        return failed_ ? ESP_FAIL : ESP_OK;
    }
private:
    httpd_req_t* r_; char b_[512]; size_t len_ = 0; bool failed_ = false;
};

// ------------------------------------------------------------------ request helpers
static bool hdr(httpd_req_t* req, const char* name, char* out, size_t cap) {
    return httpd_req_get_hdr_value_str(req, name, out, cap) == ESP_OK;
}

static bool query(httpd_req_t* req, char* out, size_t cap) {
    out[0] = 0;
    return httpd_req_get_url_query_str(req, out, cap) == ESP_OK;
}

static void setRecvTimeout(httpd_req_t* req, uint32_t ms) {
    timeval tv; tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(httpd_req_to_sockfd(req), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
}

// Returns false (response sent) on error.
static bool readBody(httpd_req_t* req, char* body, size_t& len, esp_err_t& rc) {
    size_t n = req->content_len;
    len = 0;
    if (n > MAX_BODY) { rc = sendErr(req, 413, "too_large", nullptr, "Request too large (max. 4 KB)"); return false; }
    const uint32_t t0 = millis();
    while (len < n) {
        uint32_t el = millis() - t0;
        if (el >= 10000) { rc = sendErr(req, 408, "invalid", nullptr, "Timeout while receiving"); return false; }
        setRecvTimeout(req, 10000 - el < 5000 ? 10000 - el : 5000);
        int r = httpd_req_recv(req, body + len, n - len);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) { rc = sendErr(req, 408, "invalid", nullptr, "Timeout while receiving"); return false; }
        if (r <= 0) { g_unread = 0; rc = ESP_FAIL; return false; }  // connection gone
        len += r;
        g_unread = n - len;
    }
    g_unread = 0;
    body[len] = 0;
    return true;
}

// Parses the body as a JSON object ({} for an empty body).
static bool readJson(httpd_req_t* req, JsonDocument& doc, esp_err_t& rc) {
    size_t n = req->content_len;
    std::unique_ptr<char[]> body(new (std::nothrow) char[(n < MAX_BODY ? n : MAX_BODY) + 1]);
    if (!body) { rc = errMemory(req); return false; }
    if (!readBody(req, body.get(), n, rc)) return false;
    if (n == 0) { doc.to<JsonObject>(); return true; }
    DeserializationError e = deserializeJson(doc, (const char*)body.get(), n, DeserializationOption::NestingLimit(4));
    if (e || !doc.is<JsonObject>()) { rc = errInvalid(req, nullptr, "Invalid JSON"); return false; }
    return true;
}

#define BODY(doc)                                         \
    JsonDocument doc;                                     \
    {                                                     \
        esp_err_t _rc;                                    \
        if (!readJson(req, doc, _rc)) return _rc;         \
    }

// ------------------------------------------------------------------ crypto
static void sha256(const void* d, size_t n, uint8_t out[32]) { mbedtls_sha256_ret((const unsigned char*)d, n, out, 0); }

static bool pbkdf2(const char* pw, const uint8_t* salt, uint8_t out[32]) {
    uint32_t t0 = millis();
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    int r = mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1);
    if (r == 0) r = mbedtls_pkcs5_pbkdf2_hmac(&ctx, (const unsigned char*)pw, strlen(pw), salt, 16, PBKDF2_ITERATIONS, 32, out);
    mbedtls_md_free(&ctx);
    if (r != 0) { memset(out, 0, 32); LOGE("web", "pbkdf2 failed (%d)", r); return false; }
    static bool logged = false;
    if (!logged) { logged = true; LOGI("web", "pbkdf2 %u iterations: %u ms", (unsigned)PBKDF2_ITERATIONS, (unsigned)(millis() - t0)); }
    return true;
}

// 1 = correct, 0 = wrong, -1 = internal error
static int checkPassword(const Settings& c, const char* pw) {
    if (!pw || strlen(pw) > 64) return 0;
    if (!c.webPwSet) {  // initial password = access point password
        if (!c.apPass[0]) return 0;
        uint8_t a[32], b[32];
        sha256(pw, strlen(pw), a);
        sha256(c.apPass, strlen(c.apPass), b);
        return webutil::ctEqual(a, b, 32) ? 1 : 0;
    }
    uint8_t h[32];
    if (!pbkdf2(pw, c.webSalt, h)) return -1;
    return webutil::ctEqual(h, c.webHash, 32) ? 1 : 0;
}

static uint32_t fingerprint(const char* s) {  // FNV-1a
    uint32_t h = 2166136261u;
    for (; *s; s++) { h ^= (uint8_t)*s; h *= 16777619u; }
    return h;
}

// ------------------------------------------------------------------ sessions
struct Sess {
    bool used = false;
    uint8_t idHash[32];
    char csrf[33];
    uint64_t exp = 0;
    bool initial = false;  // logged in with the initial password
    uint32_t apFp = 0;
};
static Sess sess[MAX_SESSIONS];
static Sess* g_sess = nullptr;  // session of the current request

static Sess* findSession(httpd_req_t* req, const Settings& c) {
    char ck[192], id[40];
    if (!hdr(req, "Cookie", ck, sizeof ck)) { if (httpd_req_get_hdr_value_len(req, "Cookie") == 0) return nullptr; }
    if (!webutil::cookieGet(ck, "ofs", id, sizeof id) || strlen(id) != 32) return nullptr;
    uint8_t h[32];
    sha256(id, 32, h);
    uint64_t now = app::upMs();
    Sess* found = nullptr;
    for (auto& s : sess) {  // no early exit: constant time
        if (s.used && webutil::ctEqual(s.idHash, h, 32)) found = &s;
    }
    if (!found) return nullptr;
    bool stale = now >= found->exp;
    // An access point password that changed under a session with the initial
    // password (LCD, "new password") ends that session.
    if (found->initial && (c.webPwSet || found->apFp != fingerprint(c.apPass))) stale = true;
    if (stale) { found->used = false; return nullptr; }
    return found;
}

static Sess* newSession(const Settings& c, char idOut[33]) {
    uint64_t now = app::upMs();
    Sess* slot = nullptr;
    for (auto& s : sess) if (s.used && now >= s.exp) s.used = false;
    for (auto& s : sess) if (!s.used) { slot = &s; break; }
    if (!slot) {
        slot = &sess[0];
        for (auto& s : sess) if (s.exp < slot->exp) slot = &s;
    }
    uint8_t rnd[16], csrf[16];
    esp_fill_random(rnd, sizeof rnd);
    esp_fill_random(csrf, sizeof csrf);
    webutil::hexEncode(rnd, 16, idOut);
    sha256(idOut, 32, slot->idHash);
    webutil::hexEncode(csrf, 16, slot->csrf);
    slot->exp = now + SESSION_MS;
    slot->used = true;
    slot->initial = !c.webPwSet;
    slot->apFp = fingerprint(c.apPass);
    return slot;
}

static bool tokenOk(httpd_req_t* req, const Settings& c) {
    char a[96];
    if (!c.tokenSet || !hdr(req, "Authorization", a, sizeof a)) return false;
    if (strncmp(a, "Bearer ", 7) != 0 || strlen(a + 7) != 64) return false;
    uint8_t h[32];
    sha256(a + 7, 64, h);
    return webutil::ctEqual(h, c.tokenHash, 32);
}

// ------------------------------------------------------------------ per-connection deadlines
// Header phase: a client has HDR_MS from the first byte of a request until its
// handler starts. Idle time between keep-alive requests does not count: the
// server only calls recv when select() reported data.
static constexpr uint32_t HDR_MS = 10000;
struct Conn { int fd = -1; bool active = false; uint32_t start = 0; };
static Conn conns[8];

static Conn* connOf(int fd) {
    for (auto& c : conns) if (c.fd == fd) return &c;
    return nullptr;
}

static int recvOverride(httpd_handle_t, int fd, char* buf, size_t len, int flags) {
    Conn* c = connOf(fd);
    uint32_t wait = 5000;
    if (c) {
        if (!c->active) { c->active = true; c->start = millis(); }
        uint32_t el = millis() - c->start;
        if (el >= HDR_MS) return HTTPD_SOCK_ERR_FAIL;  // too slow: the server closes the socket
        if (HDR_MS - el < wait) wait = HDR_MS - el;
        timeval tv; tv.tv_sec = wait / 1000; tv.tv_usec = (wait % 1000) * 1000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    }
    int r = recv(fd, buf, len, flags);
    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return HTTPD_SOCK_ERR_TIMEOUT;
        return HTTPD_SOCK_ERR_FAIL;
    }
    return r;
}

static esp_err_t onOpen(httpd_handle_t hd, int fd) {
    for (auto& k : conns) if (k.fd == -1) {
        k.fd = fd; k.active = false;
        return httpd_sess_set_recv_override(hd, fd, recvOverride);
    }
    return ESP_FAIL;  // table full: refuse the connection
}

static void onClose(httpd_handle_t, int fd) {
    if (Conn* c = connOf(fd)) { c->fd = -1; c->active = false; }
    close(fd);   // with a close_fn the server leaves this to us; without it every connection leaks
}

static void beginRequest(httpd_req_t* req, uint32_t budgetMs = 15000) {
    g_cfg = config::current();
    g_unread = req->content_len;
    g_deadline = millis() + budgetMs;
    int fd = httpd_req_to_sockfd(req);
    if (Conn* c = connOf(fd)) c->active = false;  // headers complete
    sockaddr_storage ss; socklen_t sl = sizeof ss;
    g_peer = 0;
    if (getpeername(fd, (sockaddr*)&ss, &sl) == 0) {
        if (ss.ss_family == AF_INET) g_peer = ((sockaddr_in*)&ss)->sin_addr.s_addr;
        else if (ss.ss_family == AF_INET6) {
            const uint8_t* a = ((sockaddr_in6*)&ss)->sin6_addr.s6_addr;
            uint32_t h = 2166136261u;
            size_t from = 0;
            static const uint8_t pre[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
            if (!memcmp(a, pre, 12)) { memcpy(&g_peer, a + 12, 4); return; }  // v4-mapped = the v4 key
            for (size_t i = from; i < 16; i++) { h ^= a[i]; h *= 16777619u; }
            g_peer = h | 1;
        }
    }
}

// ------------------------------------------------------------------ access control
enum class Lvl : uint8_t {
    Open,       // anyone
    Public,     // anyone if web.publicLive, else session or token
    Token,      // session or token
    Session,    // session (reads)
    Write,      // session + CSRF + password changed
    WriteAny,   // session + CSRF (also while the initial password is in use)
};

static bool originOk(httpd_req_t* req) {
    char o[96];
    if (httpd_req_get_hdr_value_len(req, "Origin") == 0) return true;
    char h[80];
    if (!hdr(req, "Origin", o, sizeof o) || !hdr(req, "Host", h, sizeof h)) return false;
    return webutil::originMatchesHost(o, h);
}

static bool guard(httpd_req_t* req, Lvl lvl, esp_err_t& rc) {
    beginRequest(req);
    g_sess = nullptr;
    const Settings& c = cfg();
    {   // DNS rebinding: only IP literals and names of this device
        char h[80], name[40];
        webutil::sanitizeHost(c.devName, name, sizeof name);
        if (!hdr(req, "Host", h, sizeof h) || !webutil::hostAllowed(h, name)) {
            rc = sendErr(req, 403, "csrf", nullptr, "Invalid host name");
            return false;
        }
    }
    if (!originOk(req)) {
        rc = sendErr(req, 403, "csrf", nullptr, "Cross-origin request rejected");
        return false;
    }
    if (lvl == Lvl::Open) return true;
    if (lvl == Lvl::Public && c.publicLive) return true;
    Sess* s = findSession(req, c);
    bool tok = !s && (lvl == Lvl::Public || lvl == Lvl::Token) && tokenOk(req, c);
    if (!s && !tok) {
        rc = sendErr(req, 401, "auth", nullptr, "Login required");
        return false;
    }
    g_sess = s;
    if (lvl == Lvl::Write || lvl == Lvl::WriteAny) {
        char t[40];
        if (!hdr(req, "X-CSRF", t, sizeof t) || strlen(t) != 32 || !webutil::ctEqual(t, s->csrf, 32)) {
            rc = sendErr(req, 403, "csrf", nullptr, "CSRF check failed");
            return false;
        }
        if (lvl == Lvl::Write && !c.webPwSet) {
            rc = sendErr(req, 403, "must_change", nullptr, "Please change the password first");
            return false;
        }
    }
    return true;
}

#define GUARD(level)                                       \
    {                                                      \
        esp_err_t _g;                                      \
        if (!guard(req, level, _g)) return _g;             \
    }

// Applies the lockouts for password checks; false = response sent. A wrong
// password answers 400 `invalid` with `wrongField` (401 is for login only).
static bool passwordGate(httpd_req_t* req, const char* pw, esp_err_t& rc, const char* wrongField = nullptr) {
    uint32_t retry = 0, r2 = 0;
    uint64_t now = app::upMs();
    bool lk = g_lock.locked(g_peer, now, retry);
    bool gl = g_glob.locked(now, r2);
    if (lk || gl) {
        rc = sendErr(req, 429, "locked", nullptr, "Too many failed attempts, please try again later", retry > r2 ? retry : r2);
        return false;
    }
    int ok = checkPassword(cfg(), pw);
    if (ok < 0) { rc = errInternal(req, "Internal error while checking the password"); return false; }
    if (!ok) {
        g_lock.fail(g_peer, now);
        g_glob.fail(now);
        LOGW("web", "Wrong password");
        if (g_lock.locked(g_peer, now, retry))
            rc = sendErr(req, 429, "locked", nullptr, "Too many failed attempts, please try again later", retry);
        else if (wrongField)
            rc = sendErr(req, 400, "invalid", wrongField, "Wrong password");
        else
            rc = sendErr(req, 401, "auth", "password", "Wrong password");
        return false;
    }
    g_lock.success(g_peer);
    return true;
}

// ------------------------------------------------------------------ names
static const char* netStateName(NetState s) {
    switch (s) {
        case NetState::Connecting: return "connecting";
        case NetState::Online: return "online";
        case NetState::Fallback: return "fallback";
        default: return "unconfigured";
    }
}
static const char* meshStateName(MeshState s) {
    switch (s) {
        case MeshState::Idle: return "idle";
        case MeshState::Connecting: return "connecting";
        case MeshState::Sending: return "sending";
        case MeshState::Error: return "error";
        default: return "off";
    }
}

static void writeEvent(JsonBuf& j, const ofs::AlarmEvent& e, uint32_t nowUp) {
    uint32_t end = e.active ? nowUp : e.endUp;
    uint32_t dur = end > e.startUp ? end - e.startUp : 0;
    j.raw("{\"id\":").u(e.id).raw(",\"type\":").str(ofs::alarmTypeName(e.type)).raw(",\"sev\":").str(ofs::severityName(e.sev));
    j.raw(",\"startUp\":").u(e.startUp).raw(",\"durS\":").u(dur).raw(",\"peakHz\":");
    if (e.type == ofs::AlarmType::Signal || e.peakHz <= 0.0f) j.null(); else j.f(e.peakHz, 3);
    j.raw(",\"peakRocof\":").f(e.peakRocof, 3).raw(",\"active\":").b(e.active).raw(",\"acked\":").b(e.acked).ch('}');
}

// ------------------------------------------------------------------ handlers: page and session
static esp_err_t h_index(httpd_req_t* req) {
    beginRequest(req);
    char inm[64];
    httpd_resp_set_hdr(req, "ETag", WEB_INDEX_ETAG);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(req, "Content-Security-Policy", "default-src 'self' 'unsafe-inline'");
    if (hdr(req, "If-None-Match", inm, sizeof inm) && !strcmp(inm, WEB_INDEX_ETAG)) {
        httpd_resp_set_status(req, statusLine(304));
        return httpd_resp_send(req, nullptr, 0);
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    for (size_t o = 0; o < WEB_INDEX_GZ_LEN; o += 1400) {
        const size_t n = WEB_INDEX_GZ_LEN - o < 1400 ? WEB_INDEX_GZ_LEN - o : 1400;
        if (late() || sendChunk(req, (const char*)WEB_INDEX_GZ + o, n) != ESP_OK) return ESP_FAIL;
    }
    return sendChunk(req, nullptr, 0);
}

static esp_err_t h_session(httpd_req_t* req) {
    GUARD(Lvl::Open);
    const Settings& c = cfg();
    Sess* s = findSession(req, c);
    char b[256]; JsonBuf j(b, sizeof b);
    j.raw("{\"name\":").str(c.devName).raw(",\"fw\":").str(OFS_VERSION).raw(",\"auth\":").b(s != nullptr);
    j.raw(",\"csrf\":"); if (s) j.str(s->csrf); else j.null();
    j.raw(",\"mustChange\":").b(s && !c.webPwSet).raw(",\"publicLive\":").b(c.publicLive).ch('}');
    return sendJson(req, 200, j);
}

static esp_err_t h_login(httpd_req_t* req) {
    GUARD(Lvl::Open);
    BODY(doc);
    const char* pw = doc["password"].is<const char*>() ? doc["password"].as<const char*>() : nullptr;
    if (!pw) return errInvalid(req, "password", "Password missing");
    esp_err_t rc;
    if (!passwordGate(req, pw, rc)) return rc;
    const Settings& c = cfg();
    char id[33];
    Sess* s = newSession(c, id);
    char cookie[112];
    snprintf(cookie, sizeof cookie, "ofs=%s; HttpOnly; SameSite=Strict; Path=/; Max-Age=%u", id, (unsigned)(SESSION_MS / 1000));
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    char b[96]; JsonBuf j(b, sizeof b);
    j.raw("{\"csrf\":").str(s->csrf).raw(",\"mustChange\":").b(!c.webPwSet).ch('}');
    LOGI("web", "Login");
    return sendJson(req, 200, j);
}

static esp_err_t h_logout(httpd_req_t* req) {
    GUARD(Lvl::WriteAny);
    if (g_sess) g_sess->used = false;
    httpd_resp_set_hdr(req, "Set-Cookie", "ofs=; HttpOnly; SameSite=Strict; Path=/; Max-Age=0");
    return sendEmpty(req);
}

static esp_err_t h_password(httpd_req_t* req) {
    GUARD(Lvl::WriteAny);
    BODY(doc);
    const char* oldPw = doc["old"].is<const char*>() ? doc["old"].as<const char*>() : nullptr;
    const char* newPw = doc["new"].is<const char*>() ? doc["new"].as<const char*>() : nullptr;
    if (!oldPw || !newPw) return errInvalid(req, !oldPw ? "old" : "new", "Old and new password required");
    size_t nl = strlen(newPw);
    if (nl < 10 || nl > 64) return errInvalid(req, "new", "The new password must be 10 to 64 characters long");
    esp_err_t rc;
    if (!passwordGate(req, oldPw, rc, "old")) return rc;
    uint8_t salt[16], hash[32];
    esp_fill_random(salt, sizeof salt);
    if (!pbkdf2(newPw, salt, hash)) return errInternal(req, "Password could not be processed");
    auto work = config::edit();  // fresh copy right before the change: no lost update
    if (!work) return errMemory(req);
    memcpy(work->webSalt, salt, sizeof salt);
    memcpy(work->webHash, hash, sizeof hash);
    work->webPwSet = true;
    if (!config::save(*work)) return errInternal(req, "Saving failed");
    for (auto& s : sess) if (&s != g_sess) s.used = false;
    if (g_sess) g_sess->initial = false;
    LOGI("web", "Web password changed");
    return sendEmpty(req);
}

static esp_err_t h_token(httpd_req_t* req) {
    GUARD(Lvl::Write);
    BODY(doc);
    if (doc["revoke"].is<bool>() && doc["revoke"].as<bool>()) {
        auto work = config::edit();
        if (!work) return errMemory(req);
        work->tokenSet = false;
        memset(work->tokenHash, 0, sizeof work->tokenHash);
        if (!config::save(*work)) return errInternal(req, "Saving failed");
        LOGI("web", "API token revoked");
        return sendEmpty(req);
    }
    uint8_t raw[32]; char hex[65];
    esp_fill_random(raw, sizeof raw);
    webutil::hexEncode(raw, 32, hex);
    uint8_t th[32];
    sha256(hex, 64, th);  // only the hash of the hex text is stored
    auto work = config::edit();
    if (!work) return errMemory(req);
    memcpy(work->tokenHash, th, sizeof th);
    work->tokenSet = true;
    if (!config::save(*work)) return errInternal(req, "Saving failed");
    LOGI("web", "API token created");
    char b[96]; JsonBuf j(b, sizeof b);
    j.raw("{\"token\":").str(hex).ch('}');
    return sendJson(req, 200, j);
}

// ------------------------------------------------------------------ handlers: live data
static void hz4(JsonBuf& j, int32_t mHz10) {  // 0.1 mHz offset -> "49.9874", integer arithmetic
    int32_t v = 500000 + mHz10;
    char t[16];
    snprintf(t, sizeof t, "%ld.%04ld", (long)(v / 10000), (long)(v % 10000));
    j.raw(t);
}

static esp_err_t h_live(httpd_req_t* req) {
    GUARD(Lvl::Public);
    char q[64]; uint32_t since = 0;
    if (query(req, q, sizeof q)) {
        char t[16];
        if (webutil::queryGet(q, "since", t, sizeof t) && !webutil::parseU32(t, since))
            return errInvalid(req, "since", "Invalid value");
    }
    const Settings& c = cfg();
    MeasureStatus ms = app::measure.get();
    uint32_t upS = app::upS();

    store::LiveSample blk[40];
    uint32_t seq = 0;
    uint64_t seqMs = 0;
    size_t n = store::live(since, blk, 40, seq, &seqMs);

    char buf[CHUNK];
    Chunker ck(req, buf, sizeof buf);
    JsonBuf& j = ck.j();
    bool valid = ms.est.valid();
    j.raw("{\"boot\":").u(syslog::bootId()).raw(",\"up\":").u(upS).raw(",\"epoch0\":").u(app::epoch0()).raw(",\"seq\":").u(seq);
    char ts[24]; snprintf(ts, sizeof ts, "%lu.%03u", (unsigned long)(seqMs / 1000), (unsigned)(seqMs % 1000));
    j.raw(",\"hz\":").u(c.measRateHz()).raw(",\"t\":").raw(ts);
    j.raw(",\"valid\":").b(valid).raw(",\"suspect\":").b(ms.est.flags & ofs::EST_SUSPECT);
    j.raw(",\"f\":"); if (valid) j.f(ms.est.fDisplay, 4); else j.null();
    j.raw(",\"rocof\":"); if (valid) j.f(ms.est.rocof, 4); else j.null();
    j.raw(",\"amp\":").f(ms.est.amplitude, 1).raw(",\"residual\":").f(ms.est.residual, 4);
    j.raw(",\"lim\":{\"std\":").f(c.limStd, 3).raw(",\"alert\":").f(c.limAlert, 3).raw(",\"l1\":").f(c.limL1, 3)
        .raw(",\"l2\":").f(c.limL2, 3).raw(",\"rocof\":").f(c.limRocof, 3).raw("},\"samples\":[");
    bool first = true;
    uint32_t lastEmitted = since;
    for (;;) {
        for (size_t i = 0; i < n; i++) {
            if (blk[i].seq > seq) continue;
            ck.reserve(48);
            if (!first) j.ch(',');
            first = false;
            j.ch('[').u(blk[i].seq).ch(',');
            if (blk[i].mHz10 == INT32_MIN) j.null(); else hz4(j, blk[i].mHz10);
            j.ch(']');
            lastEmitted = blk[i].seq;
        }
        if (n < 40 || lastEmitted >= seq || ck.failed()) break;
        uint32_t dummy;
        n = store::live(lastEmitted, blk, 40, dummy);
        if (!n) break;
    }
    j.ch(']');

    // Active alarm of the highest severity and number of unacknowledged events.
    ofs::AlarmEvent ev[8], best;
    bool haveBest = false;
    uint32_t unacked = 0, before = 0;
    for (int page = 0; page < 10; page++) {
        size_t k = store::events(before, ev, 8);
        for (size_t i = 0; i < k; i++) {
            if (!ev[i].acked) unacked++;
            if (ev[i].active && (!haveBest || (uint8_t)ev[i].sev > (uint8_t)best.sev)) { best = ev[i]; haveBest = true; }
        }
        if (k < 8) break;
        before = ev[k - 1].id;
    }
    ck.reserve(300);
    j.raw(",\"alarm\":"); if (haveBest) writeEvent(j, best, upS); else j.null();
    j.raw(",\"unacked\":").u(unacked).raw(",\"eventGen\":").u(store::eventGeneration());

    NetStatus ns = app::net.get();
    MqttStatus mq = app::mqtt.get();
    MeshStatus me = app::mesh.get();
    ck.reserve(640);
    j.raw(",\"net\":{\"state\":").str(netStateName(ns.state)).raw(",\"ssid\":").str(ns.ssid).raw(",\"ip\":").str(ns.ip)
        .raw(",\"rssi\":").i(ns.rssi).raw(",\"ap\":").b(ns.apUp).raw(",\"apSsid\":").str(ns.apSsid)
        .raw(",\"apClients\":").u(ns.apClients).raw(",\"time\":").b(ns.timeSynced).raw("},\"mqtt\":{\"on\":").b(mq.enabled)
        .raw(",\"up\":").b(mq.connected).raw("},\"mesh\":{\"on\":").b(me.state != MeshState::Off)
        .raw(",\"state\":").str(meshStateName(me.state));
    const PushStatus ps = app::push.get();
    bool pushOn = false, pushBad = false;
    for (const auto& a : ps.acc) { pushOn |= a.on; pushBad |= a.on && a.lastError[0]; }
    j.raw("},\"push\":{\"on\":").b(pushOn).raw(",\"ok\":").b(!pushBad).raw("}}");
    return ck.finish();
}

static esp_err_t h_historyInfo(httpd_req_t* req) {
    GUARD(Lvl::Public);
    char buf[CHUNK];
    Chunker ck(req, buf, sizeof buf);
    JsonBuf& j = ck.j();
    j.raw("{\"boot\":").u(syslog::bootId()).raw(",\"up\":").u(app::upS()).raw(",\"epoch0\":").u(app::epoch0()).raw(",\"tiers\":[");
    for (int t = 0; t < store::TIERS; t++) {
        store::TierInfo ti = store::tierInfo(t);
        if (t) j.ch(',');
        j.raw("{\"id\":").i(t).raw(",\"step\":").u(ti.stepS).raw(",\"rec\":").u(ti.recSize).raw(",\"cap\":").u(ti.capacity)
            .raw(",\"count\":").u(ti.count).raw(",\"oldestUp\":").u(ti.oldestUp).ch('}');
    }
    j.raw("]}");
    return ck.finish();
}

static void put16(uint8_t* p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

static esp_err_t h_history(httpd_req_t* req) {
    GUARD(Lvl::Public);
    char q[64]; uint32_t tier = 0, from = 0;
    bool haveQ = query(req, q, sizeof q);
    if (!haveQ || !webutil::queryU32(q, "tier", tier) || tier >= (uint32_t)store::TIERS) return errInvalid(req, "tier", "tier must be 0 to 2");
    char t[16];
    if (webutil::queryGet(q, "from", t, sizeof t) && !webutil::parseU32(t, from)) return errInvalid(req, "from", "Invalid value");

    store::TierInfo ti = store::tierInfo((int)tier);
    if (!ti.stepS) return errInternal(req, "History not available");
    const uint32_t step = ti.stepS, rs = ti.recSize;
    uint32_t aligned = from - from % step;
    uint32_t first = aligned > ti.oldestUp ? aligned : ti.oldestUp;
    uint32_t end = ti.oldestUp + ti.count * step;
    uint32_t count = first < end ? (end - first) / step : 0;

    uint8_t buf[32 + CHUNK];
    memset(buf, 0, 32);
    memcpy(buf, "OFH1", 4);
    buf[4] = 1; buf[5] = (uint8_t)tier; buf[6] = (uint8_t)rs;
    put16(buf + 8, step); put16(buf + 10, syslog::bootId());
    put32(buf + 12, count); put32(buf + 16, first); put32(buf + 20, app::epoch0()); put32(buf + 24, app::upS());

    apiHeaders(req, "application/octet-stream");
    size_t fill = 32;
    uint32_t nextUp = first, remaining = count;
    const uint32_t maxRecs = CHUNK / rs;
    bool ok = true;
    while (remaining) {
        uint32_t want = remaining < maxRecs ? remaining : maxRecs;
        uint32_t fu = 0, made = 0;
        size_t got = store::readTier((int)tier, nextUp, buf + fill, (size_t)want * rs, fu);
        if (got && fu == nextUp) {
            made = got < want ? (uint32_t)got : want;
        } else {  // the writer overtook the reader (or the data is gone): no-measurement records
            made = want;
            if (got && fu > nextUp) { uint32_t lead = (fu - nextUp) / step; if (lead < made) made = lead ? lead : 1; }
            for (uint32_t i = 0; i < made; i++) history::fillGap((int)tier, buf + fill + (size_t)i * rs);
        }
        fill += (size_t)made * rs;
        nextUp += made * step;
        remaining -= made;
        if (late() || sendChunk(req, (const char*)buf, fill) != ESP_OK) { ok = false; break; }
        fill = 0;
        vTaskDelay(1);
    }
    if (ok && fill) ok = sendChunk(req, (const char*)buf, fill) == ESP_OK;  // header only (count == 0)
    if (ok) ok = sendChunk(req, nullptr, 0) == ESP_OK;
    return ok ? ESP_OK : ESP_FAIL;
}

static esp_err_t h_events(httpd_req_t* req) {
    GUARD(Lvl::Public);
    char q[64]; uint32_t before = 0, limit = 20;
    if (query(req, q, sizeof q)) {
        char t[16];
        if (webutil::queryGet(q, "before", t, sizeof t) && !webutil::parseU32(t, before)) return errInvalid(req, "before", "Invalid value");
        if (webutil::queryGet(q, "limit", t, sizeof t) && !webutil::parseU32(t, limit)) return errInvalid(req, "limit", "Invalid value");
    }
    if (limit < 1) limit = 1;
    if (limit > 32) limit = 32;
    char buf[CHUNK];
    Chunker ck(req, buf, sizeof buf);
    JsonBuf& j = ck.j();
    uint32_t upS = app::upS();
    j.raw("{\"epoch0\":").u(app::epoch0()).raw(",\"total\":").u(store::eventCount()).raw(",\"events\":[");
    ofs::AlarmEvent ev[8];
    uint32_t sent = 0;
    while (sent < limit) {
        size_t k = store::events(before, ev, limit - sent < 8 ? limit - sent : 8);
        if (!k) break;
        for (size_t i = 0; i < k; i++) {
            ck.reserve(256);
            if (sent) j.ch(',');
            writeEvent(j, ev[i], upS);
            sent++;
        }
        before = ev[k - 1].id;
    }
    j.raw("]}");
    return ck.finish();
}

static esp_err_t h_eventsAck(httpd_req_t* req) {
    GUARD(Lvl::Write);
    BODY(doc);
    if (doc["all"].is<bool>() && doc["all"].as<bool>()) store::ack(0);
    else if (doc["id"].is<uint32_t>() && doc["id"].as<uint32_t>() > 0) store::ack(doc["id"].as<uint32_t>());
    else return errInvalid(req, "id", "id or all required");
    return sendEmpty(req);
}

// ------------------------------------------------------------------ handlers: configuration
static esp_err_t h_configGet(httpd_req_t* req) {
    GUARD(Lvl::Session);
    apiHeaders(req);
    ChunkPrint out(req);
    {
        JsonDocument doc;
        settings::toJson(cfg(), doc.to<JsonObject>());
        if (doc.overflowed()) return errMemory(req);
        serializeJson(doc, out);
    }
    return out.finish();
}

static esp_err_t h_configPatch(httpd_req_t* req) {
    GUARD(Lvl::Write);
    BODY(doc);
    auto work = config::edit();
    if (!work) return errMemory(req);
    uint8_t mask = 0; int changed = 0;
    settings::Error e = settings::patch(*work, doc.as<JsonObjectConst>(), mask, changed);
    if (!e) e = settings::validate(*work);
    if (e) return errInvalid(req, e.field.c_str(), e.msg.c_str());
    if (changed > 0 && !config::save(*work)) return errInternal(req, "Saving failed");
    if (changed > 0) LOGI("web", "Configuration changed (%d values)", changed);
    char b[64]; JsonBuf j(b, sizeof b);
    j.raw("{\"changed\":").i(changed).raw(",\"restart\":").b(mask & APPLY_RESTART).ch('}');
    return sendJson(req, 200, j);
}

// ------------------------------------------------------------------ handlers: wifi, AP, mesh
static esp_err_t h_wifiScanPost(httpd_req_t* req) {
    GUARD(Lvl::Write);
    net::startScan();
    return sendEmpty(req, 202);
}

static esp_err_t h_wifiScanGet(httpd_req_t* req) {
    GUARD(Lvl::Session);
    net::ScanEntry nets[20];
    net::ScanState st = net::scanState();
    size_t n = st == net::ScanState::Done ? net::scanResults(nets, 20) : 0;
    char buf[CHUNK];
    Chunker ck(req, buf, sizeof buf);
    JsonBuf& j = ck.j();
    j.raw("{\"state\":").str(st == net::ScanState::Running ? "running" : st == net::ScanState::Done ? "done" : "idle").raw(",\"nets\":[");
    for (size_t i = 0; i < n; i++) {
        ck.reserve(256);
        if (i) j.ch(',');
        j.raw("{\"ssid\":").str(nets[i].ssid).raw(",\"rssi\":").i(nets[i].rssi).raw(",\"ch\":").u(nets[i].channel).raw(",\"open\":").b(nets[i].open).ch('}');
    }
    j.raw("]}");
    return ck.finish();
}

static esp_err_t h_wifiJoinPost(httpd_req_t* req) {
    GUARD(Lvl::Write);
    BODY(doc);
    const char* ssid = doc["ssid"].is<const char*>() ? doc["ssid"].as<const char*>() : nullptr;
    const char* pass = doc["pass"].is<const char*>() ? doc["pass"].as<const char*>() : "";
    if (!ssid || !*ssid || strlen(ssid) > 32) return errInvalid(req, "ssid", "Network name must have 1 to 32 characters");
    size_t pl = strlen(pass);
    if (pl != 0 && (pl < 8 || pl > 63)) return errInvalid(req, "pass", "WiFi password must be empty or have 8 to 63 characters");
    if (!net::tryCredentials(ssid, pass)) return errBusy(req, "A connection attempt is already running");
    return sendEmpty(req, 202);
}

static esp_err_t h_wifiJoinGet(httpd_req_t* req) {
    GUARD(Lvl::Session);
    net::TrialState st = net::trialState();
    NetStatus ns = app::net.get();
    const char* name = st == net::TrialState::Running ? "running" : st == net::TrialState::Ok ? "ok" : st == net::TrialState::Failed ? "failed" : "none";
    char b[96]; JsonBuf j(b, sizeof b);
    j.raw("{\"state\":").str(name).raw(",\"ip\":").str(st == net::TrialState::Ok ? ns.ip : "").ch('}');
    return sendJson(req, 200, j);
}

static esp_err_t h_ap(httpd_req_t* req) {
    GUARD(Lvl::Write);
    BODY(doc);
    if (doc["newPassword"].is<bool>() && doc["newPassword"].as<bool>()) net::newApPassword();
    else if (doc["on"].is<bool>()) net::setAp(doc["on"].as<bool>());
    else return errInvalid(req, "on", "on or newPassword required");
    return sendEmpty(req);
}

static esp_err_t h_meshScanPost(httpd_req_t* req) {
    GUARD(Lvl::Write);
    if (!mesh_link::startScan()) return errInvalid(req, "mesh.on", cfg().meshOn ? "Please restart the sensor first" : "MeshCore is switched off");
    return sendEmpty(req, 202);
}

static esp_err_t h_meshScanGet(httpd_req_t* req) {
    GUARD(Lvl::Session);
    mesh_link::Node nodes[10];
    mesh_link::ScanState st = mesh_link::scanState();
    size_t n = st == mesh_link::ScanState::Done ? mesh_link::scanResults(nodes, 10) : 0;
    char buf[CHUNK];
    Chunker ck(req, buf, sizeof buf);
    JsonBuf& j = ck.j();
    j.raw("{\"state\":").str(st == mesh_link::ScanState::Running ? "running" : st == mesh_link::ScanState::Done ? "done" : "idle").raw(",\"nodes\":[");
    for (size_t i = 0; i < n; i++) {
        ck.reserve(256);
        if (i) j.ch(',');
        j.raw("{\"name\":").str(nodes[i].name).raw(",\"addr\":").str(nodes[i].addr).raw(",\"addrType\":").str(nodes[i].addrType ? "random" : "public")
            .raw(",\"rssi\":").i(nodes[i].rssi).ch('}');
    }
    j.raw("]}");
    return ck.finish();
}

static esp_err_t h_meshTest(httpd_req_t* req) {
    GUARD(Lvl::Write);
    char b[32]; JsonBuf j(b, sizeof b);
    j.raw("{\"queued\":").b(mesh_link::sendTest()).ch('}');
    return sendJson(req, 200, j);
}

static esp_err_t h_pushTest(httpd_req_t* req) {
    GUARD(Lvl::Write);
    BODY(doc);
    const int n = doc["account"].is<int>() ? doc["account"].as<int>() : 0;
    if (n < 1 || n > Settings::PUSH_ACCOUNTS) return errInvalid(req, "account", "account must be 1 to 3");
    const uint32_t kind = push_link::testKind(doc["kind"].is<const char*>() ? doc["kind"].as<const char*>() : "test");
    if (!kind) return errInvalid(req, "kind", "Unknown kind of test message");
    char b[32]; JsonBuf j(b, sizeof b);
    j.raw("{\"queued\":").b(push_link::sendTest(n - 1, kind)).ch('}');
    return sendJson(req, 200, j);
}

// ------------------------------------------------------------------ handlers: diagnostics
// The check reads up to 64 KB of flash; the result only changes on a crash or erase.
static int8_t g_coredump = -1;
static bool coredumpPresent() {
    if (g_coredump < 0) g_coredump = esp_core_dump_image_check() == ESP_OK;
    return g_coredump;
}

static esp_err_t h_system(httpd_req_t* req) {
    GUARD(Lvl::Token);
    const Settings& c = cfg();
    MeasureStatus ms = app::measure.get();
    NetStatus ns = app::net.get();
    MqttStatus mq = app::mqtt.get();
    MeshStatus me = app::mesh.get();
    UiStatus ui = app::ui.get();
    char buf[CHUNK];
    Chunker ck(req, buf, sizeof buf);
    JsonBuf& j = ck.j();
#ifdef OFS_BUILD
    const char* build = OFS_BUILD;
#else
    const char* build = __DATE__ " " __TIME__;
#endif
    j.raw("{\"name\":").str(c.devName).raw(",\"fw\":").str(OFS_VERSION).raw(",\"build\":").str(build).raw(",\"sdk\":").str(ESP.getSdkVersion());
    j.raw(",\"up\":").u(app::upS()).raw(",\"boot\":").u(syslog::bootId()).raw(",\"reset\":").str(syslog::resetReason())
        .raw(",\"crash\":").b(syslog::lastResetWasCrash()).raw(",\"partition\":").str(ota::runningPartition())
        .raw(",\"otaPending\":").b(ota::pendingVerify()).raw(",\"coredump\":").b(coredumpPresent());
    j.raw(",\"heap\":{\"free\":").u(heap_caps_get_free_size(MALLOC_CAP_8BIT)).raw(",\"min\":").u(heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT))
        .raw(",\"block\":").u(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)).raw("},\"tasks\":[");
    static const char* const NAMES[] = {"measure", "ui", "net", "mqtt", "mesh"};
    bool first = true;
    for (int i = 0; i < (int)TaskId::COUNT; i++) {
        TaskHandle_t h = app::taskHandle((TaskId)i);
        if (!h) continue;
        if (!first) j.ch(',');
        first = false;
        j.raw("{\"name\":").str(NAMES[i]).raw(",\"stackMin\":").u(uxTaskGetStackHighWaterMark(h)).raw(",\"beatMs\":").u(app::beatAgeMs((TaskId)i)).ch('}');
    }
    if (!first) j.ch(',');
    j.raw("{\"name\":\"http\",\"stackMin\":").u(uxTaskGetStackHighWaterMark(nullptr)).raw(",\"beatMs\":0}]");
    j.raw(",\"measure\":{\"running\":").b(ms.running).raw(",\"rate\":").f(ms.sampleRate, 2).raw(",\"overflows\":").u(ms.overflows)
        .raw(",\"suspects\":").u(ms.suspects).raw(",\"adcMin\":").u(ms.adcMin).raw(",\"adcMax\":").u(ms.adcMax)
        .raw(",\"amp\":").f(ms.est.amplitude, 1).raw(",\"residual\":").f(ms.est.residual, 4).raw("}");
    ck.reserve(700);
    j.raw(",\"net\":{\"state\":").str(netStateName(ns.state)).raw(",\"ssid\":").str(ns.ssid).raw(",\"ip\":").str(ns.ip)
        .raw(",\"rssi\":").i(ns.rssi).raw(",\"sinceUp\":").u(ns.staSinceUp).raw(",\"reconnects\":").u(ns.reconnects)
        .raw(",\"lastReason\":").u(ns.lastReason).raw(",\"ap\":").b(ns.apUp).raw(",\"apClients\":").u(ns.apClients).raw("}");
    j.raw(",\"mqtt\":{\"on\":").b(mq.enabled).raw(",\"up\":").b(mq.connected).raw(",\"lastError\":").i(mq.lastError)
        .raw(",\"reconnects\":").u(mq.reconnects).raw(",\"published\":").u(mq.published).raw(",\"dropped\":").u(mq.dropped).raw("}");
    ck.reserve(700);
    j.raw(",\"mesh\":{\"state\":").str(meshStateName(me.state)).raw(",\"up\":").b(me.linked).raw(",\"node\":").str(me.node).raw(",\"rssi\":").i(me.rssi)
        .raw(",\"queued\":").u(me.queued).raw(",\"sent\":").u(me.sent).raw(",\"failed\":").u(me.failed).raw(",\"lastOkUp\":").u(me.lastOkUp)
        .raw(",\"lastError\":").str(me.lastError);
    const PushStatus ps = app::push.get();
    j.raw("},\"push\":{\"sending\":").b(ps.sending).raw(",\"accounts\":[");
    for (int i = 0; i < Settings::PUSH_ACCOUNTS; i++) {
        const auto& a = ps.acc[i];
        ck.reserve(420);
        if (i) j.ch(',');
        j.raw("{\"on\":").b(a.on).raw(",\"queued\":").u(a.queued).raw(",\"sent\":").u(a.sent).raw(",\"failed\":").u(a.failed)
            .raw(",\"lastOkUp\":").u(a.lastOkUp).raw(",\"lastError\":").str(a.lastError).ch('}');
    }
    ck.reserve(100);
    j.raw("]},\"ui\":{\"lcd\":").b(ui.lcdPresent).raw(",\"i2cErrors\":").u(ui.i2cErrors).raw("}}");
    return ck.finish();
}

static esp_err_t h_log(httpd_req_t* req) {
    GUARD(Lvl::Token);
    char q[64]; uint32_t since = 0;
    if (query(req, q, sizeof q)) {
        char t[16];
        if (webutil::queryGet(q, "since", t, sizeof t) && !webutil::parseU32(t, since)) return errInvalid(req, "since", "Invalid value");
    }
    if (since > syslog::nextN()) since = 0;  // client from before a power cycle
    char buf[CHUNK];
    Chunker ck(req, buf, sizeof buf);
    JsonBuf& j = ck.j();
    // The lines are read first so that "next" can lead the document.
    static const int MAXL = 40;
    uint32_t next = since;
    syslog::Line line;
    int count = 0;
    uint32_t cursor = since;
    // Pass 1: find "next" without keeping the lines (cheap ring walk).
    while (count < MAXL && syslog::next(cursor, line)) { cursor = line.n + 1; next = cursor; count++; }
    j.raw("{\"next\":").u(next).raw(",\"lines\":[");
    cursor = since;
    bool firstLine = true;
    for (int i = 0; i < count && syslog::next(cursor, line); i++) {
        cursor = line.n + 1;
        char lb[900];
        JsonBuf l(lb, sizeof lb);
        l.raw("{\"n\":").u(line.n).raw(",\"up\":").u(line.up).raw(",\"boot\":").u(line.boot).raw(",\"lvl\":").str(syslog::levelName(line.level))
            .raw(",\"tag\":").str(line.tag).raw(",\"msg\":").str(line.msg).ch('}');
        if (l.overflow()) continue;
        ck.reserve(l.size() + 2);
        if (!firstLine) j.ch(',');
        firstLine = false;
        j.raw(l.data());
    }
    j.raw("]}");
    return ck.finish();
}

static esp_err_t h_coredumpGet(httpd_req_t* req) {
    GUARD(Lvl::Session);
    size_t addr = 0, size = 0;
    const esp_partition_t* p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, nullptr);
    if (!p || !coredumpPresent() || esp_core_dump_image_get(&addr, &size) != ESP_OK || addr < p->address || addr + size > p->address + p->size)
        return sendErr(req, 404, "not_found", nullptr, "No core dump available");
    g_deadline = millis() + 60000;
    apiHeaders(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"coredump.bin\"");
    uint8_t b[CHUNK];
    size_t off = addr - p->address;
    for (size_t done = 0; done < size;) {
        size_t n = size - done < sizeof b ? size - done : sizeof b;
        if (esp_partition_read(p, off + done, b, n) != ESP_OK) return ESP_FAIL;
        if (late() || sendChunk(req, (const char*)b, n) != ESP_OK) return ESP_FAIL;
        done += n;
        vTaskDelay(1);
    }
    return sendChunk(req, nullptr, 0) == ESP_OK ? ESP_OK : ESP_FAIL;
}

static esp_err_t h_coredumpDelete(httpd_req_t* req) {
    GUARD(Lvl::Write);
    if (esp_core_dump_image_erase() != ESP_OK) return errInternal(req, "Deleting failed");
    g_coredump = 0;
    return sendEmpty(req);
}

// ------------------------------------------------------------------ handlers: system actions
static esp_err_t h_ota(httpd_req_t* req) {
    GUARD(Lvl::Write);
    size_t total = req->content_len;
    char sha[80];
    if (!hdr(req, "X-SHA256", sha, sizeof sha) || strlen(sha) != 64) return errInvalid(req, "X-SHA256", "Header X-SHA256 (64 hex digits) missing");
    if (total == 0) return errInvalid(req, nullptr, "No firmware sent");
    if (ota::active()) return errBusy(req, "An update is already running");
    std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[MAX_BODY]);   // one flash sector
    if (!buf) return errMemory(req);
    if (!ota::start(total, sha)) return sendErr(req, 400, "invalid", nullptr, ota::error());
    size_t left = total;
    // Writing the flash makes WiFi lose packets, and the sender repeats them after longer and
    // longer pauses. So several seconds without data are normal.
    constexpr uint32_t STALL_MS = 30000, TOTAL_MS = 10 * 60 * 1000;
    const uint32_t begun = millis();
    uint32_t last = begun;
    while (left) {
        setRecvTimeout(req, 5000);
        // recvOverride limits a request to HDR_MS. An upload takes longer and has its own limits here.
        if (Conn* c = connOf(httpd_req_to_sockfd(req))) c->active = false;
        int r = httpd_req_recv(req, (char*)buf.get(), left < MAX_BODY ? left : MAX_BODY);
        const uint32_t now = millis();
        if (r == HTTPD_SOCK_ERR_TIMEOUT && now - last < STALL_MS && now - begun < TOTAL_MS) continue;
        if (r <= 0 || now - begun > TOTAL_MS) {
            LOGW("ota", "Upload aborted at %u of %u bytes (%s)", (unsigned)(total - left), (unsigned)total,
                 r == HTTPD_SOCK_ERR_TIMEOUT ? "no data" : r <= 0 ? "connection closed" : "too slow");
            ota::abort();
            g_unread = 0;
            return ESP_FAIL;
        }
        last = now;
        left -= r;
        g_unread = left;
        if (!ota::write(buf.get(), r)) {
            std::string msg = ota::error();
            ota::abort();
            return sendErr(req, 400, "invalid", nullptr, msg.c_str());  // closes the connection (body unread)
        }
        vTaskDelay(1);  // let other tasks run between flash writes
    }
    g_unread = 0;
    if (!ota::finish()) return sendErr(req, 400, "invalid", nullptr, ota::error());
    char b[24]; JsonBuf j(b, sizeof b); j.raw("{\"ok\":true}");
    esp_err_t e = sendJson(req, 200, j);
    app::requestReboot("Firmware update");
    return e;
}

static esp_err_t h_reboot(httpd_req_t* req) {
    GUARD(Lvl::Write);
    esp_err_t e = sendEmpty(req);
    app::requestReboot("Web");
    return e;
}

static esp_err_t h_factoryReset(httpd_req_t* req) {
    GUARD(Lvl::Write);
    BODY(doc);
    const char* pw = doc["password"].is<const char*>() ? doc["password"].as<const char*>() : nullptr;
    if (!pw) return errInvalid(req, "password", "Password missing");
    esp_err_t rc;
    if (!passwordGate(req, pw, rc, "password")) return rc;
    esp_err_t e = sendEmpty(req);
    LOGW("web", "Factory reset requested");
    app::requestFactoryReset();
    return e;
}

// ------------------------------------------------------------------ unknown URLs
static bool onApSide(httpd_req_t* req) {
    NetStatus ns = app::net.get();
    if (!ns.apUp) return false;
    sockaddr_storage ss; socklen_t sl = sizeof ss;
    if (getsockname(httpd_req_to_sockfd(req), (sockaddr*)&ss, &sl) != 0) return false;
    uint32_t local = 0;
    if (ss.ss_family == AF_INET) local = ((sockaddr_in*)&ss)->sin_addr.s_addr;
    else if (ss.ss_family == AF_INET6) {  // dual stack: v4-mapped ::ffff:a.b.c.d
        const uint8_t* a = ((sockaddr_in6*)&ss)->sin6_addr.s6_addr;
        static const uint8_t pre[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        if (memcmp(a, pre, 12) != 0) return false;
        memcpy(&local, a + 12, 4);
    } else return false;
    uint32_t ap = inet_addr(ns.apIp[0] ? ns.apIp : "192.168.4.1");
    return local != 0 && local == ap;
}

static esp_err_t h_any(httpd_req_t* req) {
    beginRequest(req);
    if (onApSide(req)) {  // captive portal probes of phones and laptops
        NetStatus ns = app::net.get();
        char loc[40];
        snprintf(loc, sizeof loc, "http://%s/", ns.apIp[0] ? ns.apIp : "192.168.4.1");
        httpd_resp_set_status(req, statusLine(302));
        httpd_resp_set_hdr(req, "Location", loc);
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        return httpd_resp_send(req, nullptr, 0);
    }
    return sendErr(req, 404, "not_found", nullptr, "Not found");
}

static esp_err_t errHandler(httpd_req_t* req, httpd_err_code_t code) {
    beginRequest(req);
    switch (code) {
        case HTTPD_405_METHOD_NOT_ALLOWED: sendErr(req, 405, "not_found", nullptr, "Method not allowed"); break;
        case HTTPD_404_NOT_FOUND: sendErr(req, 404, "not_found", nullptr, "Not found"); break;
        default: sendErr(req, 400, "invalid", nullptr, "Invalid request"); break;
    }
    return ESP_FAIL;  // always close: the request may be only partially parsed
}

// ------------------------------------------------------------------ start
// The query string must not take part in the match (also true for IDF itself,
// but not worth relying on).
static bool matchUri(const char* tpl, const char* uri, size_t len) {
    size_t pathLen = strcspn(uri, "?#");
    return httpd_uri_match_wildcard(tpl, uri, pathLen < len ? pathLen : len);
}

struct Route { const char* uri; httpd_method_t method; esp_err_t (*fn)(httpd_req_t*); };

static const Route ROUTES[] = {
    {"/", HTTP_GET, h_index},
    {"/api/session", HTTP_GET, h_session},
    {"/api/login", HTTP_POST, h_login},
    {"/api/logout", HTTP_POST, h_logout},
    {"/api/password", HTTP_POST, h_password},
    {"/api/token", HTTP_POST, h_token},
    {"/api/live", HTTP_GET, h_live},
    {"/api/history/info", HTTP_GET, h_historyInfo},
    {"/api/history", HTTP_GET, h_history},
    {"/api/events", HTTP_GET, h_events},
    {"/api/events/ack", HTTP_POST, h_eventsAck},
    {"/api/config", HTTP_GET, h_configGet},
    {"/api/config", HTTP_PATCH, h_configPatch},
    {"/api/wifi/scan", HTTP_POST, h_wifiScanPost},
    {"/api/wifi/scan", HTTP_GET, h_wifiScanGet},
    {"/api/wifi/join", HTTP_POST, h_wifiJoinPost},
    {"/api/wifi/join", HTTP_GET, h_wifiJoinGet},
    {"/api/ap", HTTP_POST, h_ap},
    {"/api/mesh/scan", HTTP_POST, h_meshScanPost},
    {"/api/mesh/scan", HTTP_GET, h_meshScanGet},
    {"/api/mesh/test", HTTP_POST, h_meshTest},
    {"/api/push/test", HTTP_POST, h_pushTest},
    {"/api/system", HTTP_GET, h_system},
    {"/api/log", HTTP_GET, h_log},
    {"/api/coredump", HTTP_GET, h_coredumpGet},
    {"/api/coredump", HTTP_DELETE, h_coredumpDelete},
    {"/api/ota", HTTP_POST, h_ota},
    {"/api/reboot", HTTP_POST, h_reboot},
    {"/api/factory-reset", HTTP_POST, h_factoryReset},
    {"/*", HTTP_GET, h_any},  // last: first match wins
};

bool begin() {
    if (server) return true;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.core_id = 0;
    c.task_priority = board::PRIO_HTTP;
    c.stack_size = 9216;
    c.max_open_sockets = 4;   // our page needs one, see api() in web/index.html. Each can hold 6 KB on its way
    c.max_uri_handlers = 40;
    c.max_resp_headers = 12;
    c.backlog_conn = 4;
    c.lru_purge_enable = true;
    c.recv_wait_timeout = 5;
    c.send_wait_timeout = 5;
    c.uri_match_fn = matchUri;
    c.open_fn = onOpen;
    c.close_fn = onClose;
    esp_err_t e = httpd_start(&server, &c);
    if (e != ESP_OK) {
        LOGE("web", "HTTP server does not start (0x%x)", (unsigned)e);
        server = nullptr;
        return false;
    }
    for (const Route& r : ROUTES) {
        httpd_uri_t u = {};
        u.uri = r.uri; u.method = r.method; u.handler = r.fn; u.user_ctx = nullptr;
        if (httpd_register_uri_handler(server, &u) != ESP_OK) LOGE("web", "Route %s not registered", r.uri);
    }
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, errHandler);
    httpd_register_err_handler(server, HTTPD_405_METHOD_NOT_ALLOWED, errHandler);
    httpd_register_err_handler(server, HTTPD_414_URI_TOO_LONG, errHandler);
    httpd_register_err_handler(server, HTTPD_431_REQ_HDR_FIELDS_TOO_LARGE, errHandler);
    LOGI("web", "HTTP server running");
    return true;
}

}  // namespace web

