#include "ota.h"
#include <atomic>
#include <string.h>
#include <esp_app_format.h>
#include <esp_image_format.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <mbedtls/sha256.h>
#include "syslog.h"
#include "web_util.h"

// Called by the Arduino core before app_main-level init: keep the new image in
// "pending verify" state until ota::confirm() ran. The core declares it in C
// (esp32-hal-misc.c), so it needs C linkage.
extern "C" bool verifyRollbackLater() { return true; }

namespace ota {

static std::atomic<bool> busy{false};
static esp_ota_handle_t handle = 0;
static const esp_partition_t* part = nullptr;
static mbedtls_sha256_context sha;
static uint8_t want[32];
static bool haveWant = false;
static size_t total = 0, written = 0, received = 0;
static uint8_t head[64];
static size_t headLen = 0;
static bool headDone = false;
static const char* err = "";
static bool confirmed = false;

static void cleanup() {
    if (handle) { esp_ota_abort(handle); handle = 0; }
    mbedtls_sha256_free(&sha);
    part = nullptr;
    headLen = 0; headDone = false; written = 0; received = 0; total = 0; haveWant = false;
    busy = false;
}

bool start(size_t size, const char* sha256Hex) {
    bool exp = false;
    if (!busy.compare_exchange_strong(exp, true)) { err = "Es läuft bereits ein Update"; return false; }
    err = "";
    mbedtls_sha256_init(&sha);
    if (sha256Hex && *sha256Hex) {
        if (!webutil::hexDecode(sha256Hex, want, 32)) { err = "Ungültige Prüfsumme (SHA-256)"; cleanup(); return false; }
        haveWant = true;
    } else {
        haveWant = false;
    }
    part = esp_ota_get_next_update_partition(nullptr);
    if (!part) { err = "Keine Update-Partition vorhanden"; cleanup(); return false; }
    if (size < sizeof(head) || size > part->size) { err = "Firmware passt nicht in die Partition"; cleanup(); return false; }
    total = size;
    written = 0; received = 0; headLen = 0; headDone = false;
    if (mbedtls_sha256_starts_ret(&sha, 0) != 0) { err = "SHA-256 Fehler"; cleanup(); return false; }
    // Sequential writes: sectors are erased as the data arrives, which spreads
    // the flash stalls over the whole upload instead of one long erase.
    if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &handle) != ESP_OK) {
        handle = 0; err = "Update-Partition konnte nicht vorbereitet werden"; cleanup(); return false;
    }
    LOGI("ota", "Update gestartet (%u Bytes) -> %s", (unsigned)size, part->label);
    return true;
}

static bool checkHead() {
    esp_image_header_t h; memcpy(&h, head, sizeof h);
    if (h.magic != ESP_IMAGE_HEADER_MAGIC) { err = "Keine gültige Firmware (Kennung)"; return false; }
    if (h.chip_id != ESP_CHIP_ID_ESP32) { err = "Firmware ist für einen anderen Chip"; return false; }
    uint32_t m; memcpy(&m, head + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), 4);
    if (m != ESP_APP_DESC_MAGIC_WORD) { err = "Keine App-Firmware (Beschreibung fehlt)"; return false; }
    return true;
}

bool write(const uint8_t* data, size_t len) {
    if (!busy || !handle) { err = "Kein Update aktiv"; return false; }
    if (len > total - received) { err = "Mehr Daten als angekündigt"; return false; }
    received += len;
    if (mbedtls_sha256_update_ret(&sha, data, len) != 0) { err = "SHA-256 Fehler"; return false; }
    if (!headDone) {
        size_t n = sizeof(head) - headLen < len ? sizeof(head) - headLen : len;
        memcpy(head + headLen, data, n);
        headLen += n; data += n; len -= n;
        if (headLen < sizeof(head)) return true;
        if (!checkHead()) return false;
        headDone = true;
        if (esp_ota_write(handle, head, sizeof(head)) != ESP_OK) { err = "Flash-Schreibfehler"; return false; }
        written += sizeof(head);
    }
    if (len) {
        if (esp_ota_write(handle, data, len) != ESP_OK) { err = "Flash-Schreibfehler"; return false; }
        written += len;
    }
    return true;
}

bool finish() {
    if (!busy || !handle) { err = "Kein Update aktiv"; return false; }
    bool ok = false;
    do {
        if (!headDone || written != total) { err = "Firmware unvollständig"; break; }
        uint8_t dig[32];
        if (mbedtls_sha256_finish_ret(&sha, dig) != 0) { err = "SHA-256 Fehler"; break; }
        if (haveWant && !webutil::ctEqual(dig, want, 32)) { err = "Prüfsumme stimmt nicht überein"; break; }
        esp_ota_handle_t h = handle; handle = 0;
        if (esp_ota_end(h) != ESP_OK) { err = "Firmware-Prüfung fehlgeschlagen"; break; }
        if (esp_ota_set_boot_partition(part) != ESP_OK) { err = "Neue Firmware konnte nicht aktiviert werden"; break; }
        LOGI("ota", "Update ok, Neustart in %s", part->label);
        ok = true;
    } while (false);
    if (!ok) LOGW("ota", "Update verworfen: %s", err);
    cleanup();
    return ok;
}

void abort() {
    if (busy) LOGW("ota", "Update abgebrochen");
    cleanup();
}

const char* error() { return err; }
bool active() { return busy; }

bool pendingVerify() {
    const esp_partition_t* run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    return run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
}

void confirm() {
    if (confirmed) return;
    confirmed = true;
    if (!pendingVerify()) return;
    if (esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) LOGI("ota", "Neue Firmware bestätigt");
    else LOGE("ota", "Firmware konnte nicht bestätigt werden");
}

const char* runningPartition() {
    const esp_partition_t* run = esp_ota_get_running_partition();
    return run ? run->label : "?";
}

}  // namespace ota
