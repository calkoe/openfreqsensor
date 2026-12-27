// TLS 1.2 client on BearSSL. The mbedTLS build that ships with the Arduino core
// needs up to 77 KB of heap during the handshake and 49 KB afterwards. This one
// takes about 26 KB in connect() and never allocates again until stop().
#pragma once
#include <Client.h>
#include <WiFiClient.h>

class TlsClient : public Client {
public:
    enum Error : int { None = 0, TooLarge = 6 /* BearSSL */, NoMemory = 1001, NoTime = 1003, Tcp = 1010, Timeout = 1011, Closed = 1012 };  // else: BearSSL code (< 1000)

    TlsClient() {}
    ~TlsClient() override { stop(); }
    TlsClient(const TlsClient&) = delete;
    TlsClient& operator=(const TlsClient&) = delete;

    static constexpr uint32_t HEAP_NEEDED = 27 * 1024, BLOCK_NEEDED = 17 * 1024;
    // For servers known to send short records: saves 10 KB. A longer record ends the connection with TooLarge.
    static constexpr uint32_t SHORT_RECORDS = 6 * 1024, SHORT_SAVES = 10 * 1024;
    void shortRecords(bool on) { inSize_ = on ? SHORT_RECORDS : 0; }

    // Certificate chain, host name and dates are checked against `caBundle`
    // (tools/gen_ca_bundle.py) at time `epoch`.
    void verifyWith(const uint8_t* caBundle, uint32_t epoch) { bundle_ = caBundle; epoch_ = epoch; }
    // Encrypted, but the peer is not authenticated.
    void insecure() { bundle_ = nullptr; }
    int lastError() const { return err_; }

    int connect(IPAddress ip, uint16_t port) override;   // no host name: fails with verifyWith()
    int connect(const char* host, uint16_t port) override;
    size_t write(uint8_t b) override { return write(&b, 1); }
    size_t write(const uint8_t* buf, size_t len) override;
    int available() override;
    int read() override;
    int read(uint8_t* buf, size_t len) override;
    int peek() override;
    void flush() override;
    void stop() override;
    uint8_t connected() override;
    operator bool() override { return connected(); }

private:
    struct Ctx;
    static constexpr uint32_t CONNECT_MS = 8000, HANDSHAKE_MS = 15000, IO_MS = 8000;
    Ctx* c_ = nullptr;
    WiFiClient tcp_;
    const uint8_t* bundle_ = nullptr;
    uint32_t epoch_ = 0;
    int err_ = None;
    uint32_t inSize_ = 0;   // 0 = full size

    int fail(int e);
    // Moves records until the engine reaches one of the `target` states.
    // wait = 0: only what is possible without waiting.
    bool pump(unsigned target, uint32_t waitMs);
};
