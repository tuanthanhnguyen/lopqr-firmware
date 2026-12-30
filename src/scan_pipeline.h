#pragma once

#include <stdint.h>
#include <string.h>

// Caller holds gStateMutex. Observe each decoded student, then finish each
// successfully processed frame (including frames containing no codes).
class PresentationFilter
{
  struct Entry
  {
    char id[33];
    uint32_t accepted;
    uint32_t lastSeen;
    bool seenInFrame;
    bool released;
  };
  Entry entries[64] = {};

public:
  bool accept(const char *id, uint32_t now, uint32_t cooldown)
  {
    const size_t len = strlen(id);
    if (!len || len >= sizeof(entries[0].id)) return false;
    Entry *slot = nullptr;
    for (auto &e : entries)
    {
      if (!e.id[0])
      {
        if (!slot || slot->released) slot = &e;
        continue;
      }
      if (strcmp(id, e.id) == 0)
      {
        const bool ready = e.released && now - e.accepted >= cooldown;
        e.lastSeen = now;
        e.seenInFrame = true;
        e.released = false;
        if (ready) e.accepted = now;
        return ready;
      }
      // Under pressure reuse only a code that has actually disappeared.
      if (e.released && !slot) slot = &e;
    }
    if (!slot) return false;
    memcpy(slot->id, id, len + 1);
    slot->accepted = slot->lastSeen = now;
    slot->seenInFrame = true;
    slot->released = false;
    return true;
  }

  void finishFrame(uint32_t now, uint32_t cooldown)
  {
    for (auto &e : entries)
    {
      if (!e.id[0]) continue;
      if (!e.seenInFrame && now - e.lastSeen >= 900)
      {
        e.released = true;
        if (now - e.accepted >= cooldown) e = {};
      }
      e.seenInFrame = false;
    }
  }

  void forget(const char *id)
  {
    for (auto &e : entries)
      if (strcmp(e.id, id) == 0) e = {};
  }
};

enum class ScanAction { Complete, Reject, Review, SyncClock, Retry };

inline ScanAction classifyScan(int status, const char *value)
{
  if (status == 200 && (!strcmp(value, "recorded") || !strcmp(value, "already_recorded")))
    return ScanAction::Complete;
  if ((status == 409 && !strcmp(value, "no_active_session")) ||
      (status == 422 && !strcmp(value, "student_not_enrolled")))
    return ScanAction::Reject;
  if (status == 422 && !strcmp(value, "clock_ahead"))
    return ScanAction::SyncClock;
  if ((status == 400 && !strcmp(value, "invalid_scan")) ||
      (status == 409 && !strcmp(value, "event_conflict")) ||
      (status == 422 && !strcmp(value, "scan_expired")))
    return ScanAction::Review;
  return ScanAction::Retry;
}

// Tracks per-event clock_ahead retries by event_id so dropped or compacted rows
// can never shift one event's retry budget onto another.
template <size_t Capacity = 8>
class ClockRetryTracker
{
  struct Entry
  {
    char eventId[37];
    uint8_t attempts;
  };
  Entry entries[Capacity] = {};

public:
  // Returns true while retries remain (attempts < maxRetries), or false once
  // exhausted so the caller quarantines the event.
  bool recordAttempt(const char *eventId, uint8_t maxRetries = 2)
  {
    if (!eventId || !eventId[0]) return false;
    const size_t len = strlen(eventId);
    if (len >= sizeof(entries[0].eventId)) return false;
    Entry *slot = nullptr;
    for (auto &e : entries)
    {
      if (!strcmp(e.eventId, eventId))
      {
        if (e.attempts >= maxRetries) return false;
        ++e.attempts;
        return true;
      }
      if (!e.eventId[0] && !slot) slot = &e;
    }
    if (!slot || maxRetries == 0) return false;
    memcpy(slot->eventId, eventId, len + 1);
    slot->attempts = 1;
    return true;
  }

  void retainOnly(const char *const activeIds[], size_t count)
  {
    for (auto &e : entries)
    {
      if (!e.eventId[0]) continue;
      bool keep = false;
      for (size_t i = 0; i < count; ++i)
      {
        if (activeIds[i] && !strcmp(e.eventId, activeIds[i]))
        {
          keep = true;
          break;
        }
      }
      if (!keep) e = {};
    }
  }

  void clear()
  {
    for (auto &e : entries) e = {};
  }
};

// Quick-pairing claim codes only: when scans are pending, require the original
// server URL (room identity is enforced via expected_room_id on POST /claim).
inline bool queueAllowsSetup(bool pending, const char *base, const char *room,
                             const char *candidateBase)
{
  return !pending || (room[0] && !strcmp(base, candidateBase));
}
