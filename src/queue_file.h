#pragma once

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

// Only a missing file means an empty queue. A read failure must prevent
// setup and clean telemetry until the device can account for pending scans.
inline bool countQueue(const char *path, uint32_t &queued)
{
  FILE *src = fopen(path, "r");
  if (!src)
  {
    if (errno != ENOENT) return false;
    queued = 0;
    return true;
  }
  uint32_t count = 0;
  char line[256];
  while (fgets(line, sizeof(line), src))
  {
    if (!strchr(line, '\n') && !feof(src)) break;
    if (line[strspn(line, " \t\r\n")]) ++count;
  }
  const bool ok = feof(src) && !ferror(src);
  if (fclose(src) != 0 || !ok) return false;
  queued = count;
  return true;
}

// The temp file is never authoritative. LittleFS replaces an existing file
// atomically on rename, so a reset can replay old events but can't lose the tail.
inline bool compactQueue(const char *path, const char *temp, const bool removeMask[],
                         size_t count, uint32_t &queued)
{
  FILE *src = fopen(path, "r");
  if (!src) return false;
  FILE *dst = fopen(temp, "w");
  if (!dst)
  {
    fclose(src);
    return false;
  }

  char line[256];
  size_t index = 0;
  uint32_t remaining = 0;
  bool ok = true;
  while (fgets(line, sizeof(line), src))
  {
    const size_t len = strlen(line);
    if (!len || (line[len - 1] != '\n' && !feof(src)))
    {
      ok = false;
      break;
    }
    if (strspn(line, " \t\r\n") == len) continue;
    const bool drop = index < count && removeMask[index];
    ++index;
    if (drop) continue;
    if (fputs(line, dst) < 0 || (line[len - 1] != '\n' && fputc('\n', dst) == EOF))
    {
      ok = false;
      break;
    }
    ++remaining;
  }
  ok = ok && !ferror(src) && !ferror(dst) && index == queued && index >= count;
  if (fclose(src) != 0) ok = false;
  if (fclose(dst) != 0) ok = false;
  if (!ok || rename(temp, path) != 0)
  {
    remove(temp);
    return false;
  }
  queued = remaining;
  return true;
}
