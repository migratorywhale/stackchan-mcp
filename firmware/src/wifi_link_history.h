#pragma once

#include <ArduinoJson.h>
#include <stddef.h>
#include <stdint.h>

namespace wifi_link {

enum class Kind : uint8_t { Associated, Disconnected, GotIP, LostIP };

struct Event {
    uint32_t ms;
    Kind kind;
    uint8_t reason;
};

template <typename T, size_t N>
struct Recent {
    T entries[N]{};
    size_t next = 0;
    size_t size = 0;

    void push(T value) {
        entries[next] = value;
        next = (next + 1) % N;
        if (size < N) ++size;
    }

    const T& oldest(size_t i) const { return entries[(next + N - size + i) % N]; }
};

struct History {
    bool observerRegistered = false;
    Recent<Event, 8> events;
    // Repeated sketch retries are not station transitions and must not evict them.
    Recent<uint32_t, 4> manualAttempts;

    void appendTo(JsonDocument& doc) const {
        JsonObject link = doc["wifi_link"].to<JsonObject>();
        link["observer_registered"] = observerRegistered;
        JsonArray list = link["events"].to<JsonArray>();
        for (size_t i = 0; i < events.size; ++i) {
            const auto& event = events.oldest(i);
            JsonObject row = list.add<JsonObject>();
            row["ms"] = event.ms;
            switch (event.kind) {
                case Kind::Associated: row["event"] = "associated"; break;
                case Kind::Disconnected:
                    row["event"] = "disconnected";
                    row["reason"] = event.reason;
                    break;
                case Kind::GotIP: row["event"] = "got_ip"; break;
                case Kind::LostIP: row["event"] = "lost_ip"; break;
            }
        }
        JsonArray attempts = link["manual_reconnect_ms"].to<JsonArray>();
        for (size_t i = 0; i < manualAttempts.size; ++i) attempts.add(manualAttempts.oldest(i));
    }
};

}  // namespace wifi_link
