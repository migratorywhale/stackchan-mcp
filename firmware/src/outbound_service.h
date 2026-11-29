#pragma once
#include <ArduinoJson.h>
#include <stdint.h>

void initOutboundService();
void serviceOutboundCommands();
// Thread-safe cancellation check; does not access WebSockets or hardware.
bool isOutboundGenerationCurrent(uint32_t generation);
// Metadata only; cleared by a device reboot, retained across socket reconnects.
void appendLastSnapshotTransfer(JsonDocument& status);
