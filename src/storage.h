// SPDX-License-Identifier: GPL-3.0-only
#pragma once
#include <Arduino.h>
#include "config.h"

namespace session { struct StringResult; }

namespace storage {

void begin();

// Monotonic string id, persisted across reboots (NVS-backed counter).
uint32_t nextStringId();

// Append a finished string to the JSONL log (rotates when oversized).
void appendString(const session::StringResult& r);

// Stream up to the last `maxStrings` JSON lines whose id > afterId,
// calling emit() for each line. Used for WS reconnect sync.
void replay(uint32_t afterId, int maxStrings,
            void (*emit)(const char* jsonLine, void* ctx), void* ctx);

// Same, for any JSONL file (diary uses this).
void replayFile(const char* path, uint32_t afterId, int maxLines,
                void (*emit)(const char* jsonLine, void* ctx), void* ctx);

// Diary: append-only signed records. Returns resulting file size.
size_t appendDiaryLine(const String& jsonLine);
bool   deleteDiaryEntry(uint32_t id);
void   clearDiary();
uint32_t nextDiaryId();

// Update the hit counts of a stored string. Returns the updated JSON line
// in `out` (empty if the id wasn't found).
// Returns false if the run was already scored and authorization was missing.
bool updateHits(uint32_t id, const uint8_t hits[HITS_N], const String& tlocJson,
                const String& tgt, bool authorized, String& out);

// Remove one string from the log. Returns true if found.
bool deleteString(uint32_t id);
void stripAllTloc();   // remove tap-location data from every run (times/scores kept)
void appendRaw(const String& jsonLine);   // pre-serialized run (imports)
void archiveOwner(const char* owner);     // New match: keep owner's runs as archive
bool hasSubstr(const char* needle);       // provenance dedupe scan

// Wipe the log (UI "clear history" action).
void clearAll();

} // namespace storage
