// Persistent settings: two copies (A/B) with CRC in NVS. Flash is written only
// by save() and factoryReset().
#pragma once
#include <Arduino.h>
#include <atomic>
#include <memory>
#include "settings.h"

namespace config {

// All tasks share one read-only copy of the settings (about 1 KB). A change publishes a new
// one; the old one is freed when the last task has let go of it. A Ref belongs to one task,
// other tasks call current() for their own.
class Ref {
public:
    struct Node { Settings s; std::atomic<int> refs{1}; };
    Ref() = default;
    explicit Ref(Node* n) : n_(n) {}   // takes over the first reference
    Ref(const Ref& o) : n_(o.n_) { if (n_) n_->refs++; }
    Ref& operator=(Ref o) { std::swap(n_, o.n_); return *this; }
    ~Ref() { if (n_ && --n_->refs == 0) delete n_; }
    const Settings& operator*() const { return n_->s; }
    const Settings* operator->() const { return &n_->s; }
    explicit operator bool() const { return n_; }
private:
    Node* n_ = nullptr;
};

void begin(bool display);                       // loads, migrates config.h, creates secrets
Ref current();                      // any task
std::unique_ptr<Settings> edit();   // private copy to change and save, nullptr without memory
bool save(const Settings& s);       // validated by the caller; no write if equal
bool factoryReset();                // erases everything, caller reboots

// Changes made with save(): increments on every real change. Tasks poll this
// (cheap, lock-free) and reload their settings when it moved.
uint32_t generation();

// Random string without look-alike characters (0/O, 1/l/I).
constexpr size_t RANDOM_PW_LEN = 8;
// Password of the access point: random if it can be read on a display, otherwise 12345678.
void newApPassword(char* out, bool display);  // out: RANDOM_PW_LEN + 1 bytes

}  // namespace config
