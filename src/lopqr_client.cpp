#include "lopqr_client.h"

#include <Arduino.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <WiFi.h>
#include <cJSON.h>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_random.h"
#include "esp_sntp.h"
#include "esp_tls.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/platform.h"

namespace
{

  constexpr const char *DEFAULT_ALLOWED_ORIGIN = "https://lopqr-server.onrender.com";
  constexpr const char *REQUIRED_API_PATH = "/api/v1/device";
  constexpr const char *NVS_NAMESPACE = "lopqr";
  constexpr const char *QUEUE_PATH = "/queue.jsonl";
  constexpr const char *QUEUE_TMP_PATH = "/queue.tmp";
  constexpr const char *REVIEW_PATH = "/review.jsonl";

  constexpr uint32_t SETUP_TIMEOUT_MS = 120000;
  constexpr uint32_t SESSION_POLL_INTERVAL_MS = 5000;
  constexpr uint32_t WIFI_RETRY_INTERVAL_MS = 10000;
  constexpr uint32_t DUPLICATE_DEBOUNCE_MS = 3000;
  // Long per-student dedup window: a student's QR held in front of the camera (or re-shown) is recorded once;
  // the server is idempotent per session so re-recording within 10 min adds no information.
  constexpr uint32_t STUDENT_DEDUP_WINDOW_MS = 600000;
  constexpr size_t RECENT_SCAN_SLOTS = 256; // > ~200 students per classroom; 256*16B = 4 KB RAM
  constexpr size_t CAPTURE_QUEUE_DEPTH = 32;
  constexpr uint32_t MAX_QUEUE_ITEMS = 500;
  constexpr uint32_t MAX_REVIEW_ITEMS = 200;
  constexpr size_t BATCH_FLUSH_MAX = 8;
  constexpr size_t MAX_SETUP_QR_BYTES = 500;
  constexpr size_t MAX_HTTP_RESP_BYTES = 4096;
  constexpr int64_t MIN_VALID_UNIX_MS = 1700000000000LL;

  struct ProvisionConfig
  {
    char wifiSsid[65];
    char wifiPass[65];
    char allowedOrigin[128];
    char baseUrl[192];
    char roomId[65];
    char roomLabel[65];
    char token[256];
    char ntpServer[65];
    uint8_t flashDuty;
    int8_t vflip;
    int8_t hmirror;
    uint32_t debounceMs;
    int64_t lastReviewClearMs;
  };

  struct SessionInfo
  {
    bool hasSession;
    char id[65];
    char courseCode[33];
    char state[17];
    int64_t opensAtMs;
    int64_t lateAtMs;
  };

  struct ScanEvent
  {
    char eventId[37];
    char mssv[33];
    int64_t scannedAtMs;
  };

  struct SetupCandidate
  {
    bool isClaimCode;
    char claimCode[32];
    char baseUrl[192];
    char roomId[65];
    char token[256];
    bool hasWifi;
    char wifiSsid[65];
    char wifiPass[65];
    bool hasNtp;
    char ntpServer[65];
    bool hasFlash;
    uint8_t flashDuty;
    bool hasVflip;
    int8_t vflip;
    bool hasHmirror;
    int8_t hmirror;
    bool hasDebounce;
    uint32_t debounceMs;
  };

  struct RecentScanEntry
  {
    uint64_t hash; // 64-bit FNV-1a of MSSV (0 = empty slot)
    uint32_t tickMs;
  };

  struct HttpResponseBuffer
  {
    char body[MAX_HTTP_RESP_BYTES + 1];
    size_t len;
    bool truncated;
    int retryAfterSec;
    esp_err_t tlsLastErr;
    int tlsStackErr;
    int tlsCertFlags;
  };

  static HttpResponseBuffer gHttpResp = {};
  static char gBatchBody[1536] = {};
  static esp_http_client_handle_t gHttpClient = nullptr;
  static char gHttpOrigin[128] = {};

  static void *psramMbedtlsCalloc(size_t n, size_t size)
  {
    void *p = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : heap_caps_calloc(n, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  }

  static void psramMbedtlsFree(void *ptr)
  {
    heap_caps_free(ptr);
  }

  static LopqrLogFn gLogFn = nullptr;
  static LopqrStatusFn gStatusFn = nullptr;
  static LopqrLedFn gLedAckFn = nullptr;
  static LopqrDeviceCfgFn gDevCfgFn = nullptr;

  static SemaphoreHandle_t gStateMutex = nullptr;
  static SemaphoreHandle_t gFsMutex = nullptr;
  static QueueHandle_t gCaptureQueue = nullptr;
  static TaskHandle_t gNetTaskHandle = nullptr;

  static ProvisionConfig gCfg = {};
  static SessionInfo gSession = {};
  static int64_t gMaxDelayMs = 86400000LL;

  static bool gProvisioned = false;
  static bool gTokenInvalid = false;
  static bool gClockSynced = false;
  static bool gSntpStarted = false;
  static bool gSntpSynced = false;
  static bool gSetupMode = false;
  static bool gSetupAuto = false;
  static bool gSetupRequireSameRoom = false;
  static bool gSetupInProgress = false;
  static uint32_t gSetupEnteredMs = 0;

  static bool gWifiConfigured = false;
  static bool gWifiReconnectRequested = false;
  static bool gForceSessionRefresh = false;
  static bool gFlushRequested = false;

  static bool gHasPendingSetup = false;
  static SetupCandidate gPendingSetup = {};

  static uint32_t gQueuedCount = 0;
  static uint32_t gReviewCount = 0;
  static uint32_t gRetryAttempt = 0;
  static uint32_t gNextRetryAtMs = 0;
  static uint8_t gClockAheadRetries = 0;
  static volatile uint8_t gLedState = LOPQR_LED_SETUP;

  static void refreshLedState(bool wifiConnected)
  {
    bool tokenInvalid = false;
    bool setupMode = false;
    bool setupBusy = false;
    bool provisioned = false;
    bool clockSynced = false;
    uint32_t queued = gQueuedCount;

    if (gStateMutex)
    {
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      tokenInvalid = gTokenInvalid;
      setupMode = gSetupMode;
      setupBusy = gSetupInProgress || gHasPendingSetup;
      provisioned = gProvisioned;
      clockSynced = gClockSynced;
      xSemaphoreGive(gStateMutex);
    }

    LopqrLedState next = LOPQR_LED_READY;
    if (setupBusy)
    {
      next = LOPQR_LED_PENDING;
    }
    else if (tokenInvalid)
    {
      next = LOPQR_LED_TOKEN_INVALID;
    }
    else if (setupMode || !provisioned)
    {
      next = LOPQR_LED_SETUP;
    }
    else if (!wifiConnected)
    {
      next = LOPQR_LED_OFFLINE;
    }
    else if (!clockSynced)
    {
      next = LOPQR_LED_CLOCK_WAIT;
    }
    else if (queued > 0)
    {
      next = LOPQR_LED_PENDING;
    }
    else
    {
      next = LOPQR_LED_READY;
    }

    gLedState = (uint8_t)next;
  }

  static RecentScanEntry gRecentScans[RECENT_SCAN_SLOTS] = {};

  static void emitLog(const char *fmt, ...)
  {
    if (!gLogFn)
      return;
    char buf[216];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    buf[sizeof(buf) - 1] = '\0';
    gLogFn(buf);
  }

  static void emitStatus(const char *fmt, ...)
  {
    if (!gStatusFn)
      return;
    char buf[96];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    buf[sizeof(buf) - 1] = '\0';
    gStatusFn(buf);
  }

  static int64_t getUtcNowMs()
  {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (int64_t)tv.tv_sec * 1000LL + (int64_t)(tv.tv_usec / 1000);
  }

  static void setSystemUtcMs(int64_t utcMs)
  {
    struct timeval tv;
    tv.tv_sec = (time_t)(utcMs / 1000LL);
    tv.tv_usec = (suseconds_t)((utcMs % 1000LL) * 1000LL);
    settimeofday(&tv, nullptr);
  }

  static bool hasValidOriginSyntax(const char *origin)
  {
    if (!origin || strncmp(origin, "https://", 8) != 0)
      return false;
    const char *host = origin + 8;
    if (host[0] == '\0')
      return false;
    for (const char *p = host; *p != '\0'; p++)
    {
      unsigned char c = (unsigned char)*p;
      if (c <= ' ' || c == '/' || c == '?' || c == '#' || c == '@')
        return false;
    }
    return true;
  }

  static bool isAllowedBaseUrl(const char *baseUrl, const char *allowedOrigin)
  {
    if (!baseUrl || !allowedOrigin || !hasValidOriginSyntax(allowedOrigin))
      return false;
    if (strncmp(baseUrl, "https://", 8) != 0)
      return false;
    for (const char *p = baseUrl; *p != '\0'; p++)
    {
      unsigned char c = (unsigned char)*p;
      if (c <= ' ' || c == '@' || c == '?' || c == '#')
        return false;
    }
    char expected[256];
    int n = snprintf(expected, sizeof(expected), "%s%s", allowedOrigin, REQUIRED_API_PATH);
    if (n <= 0 || n >= (int)sizeof(expected))
      return false;
    return strcmp(baseUrl, expected) == 0;
  }

  static void generateUuidV4(char out[37])
  {
    uint8_t b[16];
    esp_fill_random(b, sizeof(b));
    b[6] = (b[6] & 0x0F) | 0x40;
    b[8] = (b[8] & 0x3F) | 0x80;
    snprintf(out, 37,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3],
             b[4], b[5],
             b[6], b[7],
             b[8], b[9],
             b[10], b[11], b[12], b[13], b[14], b[15]);
  }

  static bool isValidMssvChar(char c)
  {
    return (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') ||
           c == '.' || c == '_' || c == '-';
  }

  static bool normalizeAndValidateMssv(const char *raw, size_t len, char out[33])
  {
    while (len > 0 && isspace((unsigned char)*raw))
    {
      raw++;
      len--;
    }
    while (len > 0 && isspace((unsigned char)raw[len - 1]))
    {
      len--;
    }
    if (len < 2 || len > 32)
      return false;

    for (size_t i = 0; i < len; i++)
    {
      unsigned char ch = (unsigned char)raw[i];
      char up = (ch >= 'a' && ch <= 'z') ? (char)(ch - 'a' + 'A') : (char)ch;
      if (i == 0 && !((up >= 'A' && up <= 'Z') || (up >= '0' && up <= '9')))
        return false;
      if (!isValidMssvChar(up))
        return false;
      out[i] = up;
    }
    out[len] = '\0';
    return true;
  }

  static bool extractMssv(const char *rawText, size_t rawLen, char out[33])
  {
    if (!rawText || rawLen == 0)
      return false;

    // Trim outer whitespace
    while (rawLen > 0 && isspace((unsigned char)*rawText))
    {
      rawText++;
      rawLen--;
    }
    while (rawLen > 0 && isspace((unsigned char)rawText[rawLen - 1]))
    {
      rawLen--;
    }
    if (rawLen < 2 || rawLen > 512)
      return false;

    char buf[513];
    memcpy(buf, rawText, rawLen);
    buf[rawLen] = '\0';

    // Ignore compact quick-pairing setup QR payloads during normal scanning
    if (strncasecmp(buf, "LQR1:", 5) == 0 || strncasecmp(buf, "LQR1|", 5) == 0)
      return false;

    // Ignore setup-like JSON payloads during normal scanning
    if (buf[0] == '{')
    {
      cJSON *root = cJSON_ParseWithLength(buf, rawLen);
      if (!root)
        return false;
      bool ok = false;
      if (cJSON_IsObject(root) &&
          !cJSON_GetObjectItemCaseSensitive(root, "token") &&
          !cJSON_GetObjectItemCaseSensitive(root, "base_url"))
      {
        cJSON *m = cJSON_GetObjectItemCaseSensitive(root, "mssv");
        if (!cJSON_IsString(m))
          m = cJSON_GetObjectItem(root, "mssv");
        if (cJSON_IsString(m) && m->valuestring)
        {
          ok = normalizeAndValidateMssv(m->valuestring, strlen(m->valuestring), out);
        }
      }
      cJSON_Delete(root);
      return ok;
    }

    // Case-insensitive search for "mssv=" parameter
    for (size_t i = 0; i + 5 <= rawLen; i++)
    {
      bool boundary = (i == 0 || buf[i - 1] == '?' || buf[i - 1] == '&' ||
                       buf[i - 1] == '/' || buf[i - 1] == ';' ||
                       buf[i - 1] == '|' || isspace((unsigned char)buf[i - 1]));
      if (boundary &&
          (buf[i] == 'm' || buf[i] == 'M') &&
          (buf[i + 1] == 's' || buf[i + 1] == 'S') &&
          (buf[i + 2] == 's' || buf[i + 2] == 'S') &&
          (buf[i + 3] == 'v' || buf[i + 3] == 'V') &&
          buf[i + 4] == '=')
      {
        const char *val = buf + i + 5;
        size_t vlen = 0;
        while (val[vlen] != '\0' && val[vlen] != '&' && val[vlen] != '|' &&
               val[vlen] != ',' && val[vlen] != ';' && !isspace((unsigned char)val[vlen]))
        {
          vlen++;
        }
        return normalizeAndValidateMssv(val, vlen, out);
      }
    }

    // Try whole trimmed string first
    if (normalizeAndValidateMssv(buf, rawLen, out))
      return true;

    // Otherwise try first delimited token (e.g. "00123456|Nguyen Van A|...")
    size_t tokLen = 0;
    while (buf[tokLen] != '\0' && buf[tokLen] != '|' && buf[tokLen] != ',' &&
           buf[tokLen] != ';' && !isspace((unsigned char)buf[tokLen]))
    {
      tokLen++;
    }
    if (tokLen >= 2)
      return normalizeAndValidateMssv(buf, tokLen, out);

    return false;
  }

  static bool parseOptionalBoolOrZeroOne(cJSON *item, int8_t &out)
  {
    if (!item)
      return false;
    if (cJSON_IsBool(item))
    {
      out = cJSON_IsTrue(item) ? 1 : 0;
      return true;
    }
    if (cJSON_IsNumber(item))
    {
      int v = (int)llround(item->valuedouble);
      if (v == 0 || v == 1)
      {
        out = (int8_t)v;
        return true;
      }
    }
    return false;
  }

  static bool hasValidNtpHost(const char *s)
  {
    if (!s || s[0] == '\0' || strlen(s) >= 65)
      return false;
    for (const char *p = s; *p != '\0'; p++)
    {
      if (isspace((unsigned char)*p))
        return false;
    }
    return true;
  }

  static bool isValidPairCode(const char *s, size_t len, char out[17])
  {
    static const char *kAlphabet = "23456789ABCDEFGHJKLMNPQRSTUVWXYZ";
    if (!s || len != 16)
      return false;
    for (size_t i = 0; i < 16; i++)
    {
      char c = s[i];
      if (c >= 'a' && c <= 'z')
        c = (char)(c - 'a' + 'A');
      if (!strchr(kAlphabet, c))
        return false;
      out[i] = c;
    }
    out[16] = '\0';
    return true;
  }

  static bool readEscapedPipeField(const char *&p, const char *end, char *out, size_t outCap, bool &hasMore)
  {
    size_t len = 0;
    hasMore = false;
    while (p < end)
    {
      char c = *p++;
      if (c == '\\')
      {
        if (p >= end)
          return false;
        c = *p++;
      }
      else if (c == '|')
      {
        hasMore = true;
        break;
      }
      if (len + 1 >= outCap)
        return false;
      out[len++] = c;
    }
    out[len] = '\0';
    return true;
  }

  static bool parseCompactSetupQr(const char *rawText, size_t rawLen, const char *allowedOrigin, SetupCandidate &out)
  {
    if (!rawText || rawLen < 6 || !hasValidOriginSyntax(allowedOrigin))
      return false;
    if (strncasecmp(rawText, "LQR1:", 5) == 0)
    {
      char code[17] = {};
      if (!isValidPairCode(rawText + 5, rawLen - 5, code))
        return false;
      int n = snprintf(out.baseUrl, sizeof(out.baseUrl), "%s%s", allowedOrigin, REQUIRED_API_PATH);
      if (n <= 0 || n >= (int)sizeof(out.baseUrl))
        return false;
      out.isClaimCode = true;
      strlcpy(out.claimCode, code, sizeof(out.claimCode));
      return true;
    }
    if (strncasecmp(rawText, "LQR1|", 5) != 0)
      return false;

    const char *p = rawText + 5;
    const char *end = rawText + rawLen;
    char codeRaw[24] = {};
    char ssid[65] = {};
    char pass[65] = {};
    char origin[128] = {};
    bool more = false;

    if (!readEscapedPipeField(p, end, codeRaw, sizeof(codeRaw), more) || !more)
      return false;
    char code[17] = {};
    if (!isValidPairCode(codeRaw, strlen(codeRaw), code))
      return false;

    if (!readEscapedPipeField(p, end, ssid, sizeof(ssid), more) || !more)
      return false;
    if (!readEscapedPipeField(p, end, pass, sizeof(pass), more))
      return false;

    if (more)
    {
      bool extra = false;
      if (!readEscapedPipeField(p, end, origin, sizeof(origin), extra) || extra)
        return false;
      if (origin[0] != '\0' && strcmp(origin, allowedOrigin) != 0)
        return false;
    }

    int n = snprintf(out.baseUrl, sizeof(out.baseUrl), "%s%s", allowedOrigin, REQUIRED_API_PATH);
    if (n <= 0 || n >= (int)sizeof(out.baseUrl))
      return false;

    out.isClaimCode = true;
    strlcpy(out.claimCode, code, sizeof(out.claimCode));
    if (ssid[0] != '\0')
    {
      out.hasWifi = true;
      strlcpy(out.wifiSsid, ssid, sizeof(out.wifiSsid));
      strlcpy(out.wifiPass, pass, sizeof(out.wifiPass));
    }
    return true;
  }

  static bool parseSetupQr(const char *rawText, size_t rawLen, const char *allowedOrigin, SetupCandidate &out)
  {
    if (!rawText || rawLen == 0 || rawLen > MAX_SETUP_QR_BYTES)
      return false;

    memset(&out, 0, sizeof(out));
    if (strncasecmp(rawText, "LQR1:", 5) == 0 || strncasecmp(rawText, "LQR1|", 5) == 0)
    {
      return parseCompactSetupQr(rawText, rawLen, allowedOrigin, out);
    }

    cJSON *root = cJSON_ParseWithLength(rawText, rawLen);
    if (!root)
      return false;

    bool valid = false;
    if (cJSON_IsObject(root))
    {
      int matchCount = 0;
      cJSON *matchedObj = nullptr;
      for (cJSON *child = root->child; child != nullptr; child = child->next)
      {
        if (!cJSON_IsObject(child))
          continue;
        cJSON *vItem = cJSON_GetObjectItemCaseSensitive(child, "v");
        cJSON *baseItem = cJSON_GetObjectItemCaseSensitive(child, "base_url");
        cJSON *roomItem = cJSON_GetObjectItemCaseSensitive(child, "room_id");
        cJSON *tokItem = cJSON_GetObjectItemCaseSensitive(child, "token");

        if (cJSON_IsNumber(vItem) && vItem->valuedouble == 1.0 &&
            cJSON_IsString(baseItem) && baseItem->valuestring && baseItem->valuestring[0] != '\0' &&
            cJSON_IsString(roomItem) && roomItem->valuestring && roomItem->valuestring[0] != '\0' &&
            cJSON_IsString(tokItem) && tokItem->valuestring && tokItem->valuestring[0] != '\0')
        {
          matchCount++;
          matchedObj = child;
        }
      }

      if (matchCount == 1 && matchedObj != nullptr)
      {
        const char *baseStr = cJSON_GetObjectItemCaseSensitive(matchedObj, "base_url")->valuestring;
        const char *roomStr = cJSON_GetObjectItemCaseSensitive(matchedObj, "room_id")->valuestring;
        const char *tokStr = cJSON_GetObjectItemCaseSensitive(matchedObj, "token")->valuestring;

        if (isAllowedBaseUrl(baseStr, allowedOrigin) &&
            strlen(baseStr) < sizeof(out.baseUrl) &&
            strlen(roomStr) < sizeof(out.roomId) &&
            strlen(tokStr) < sizeof(out.token))
        {
          strlcpy(out.baseUrl, baseStr, sizeof(out.baseUrl));
          strlcpy(out.roomId, roomStr, sizeof(out.roomId));
          strlcpy(out.token, tokStr, sizeof(out.token));
          valid = true;

          // Optional sibling Wi-Fi credentials (supports "SSID"/"ssid" + "wifipass"/"pass"/"password" or nested "wifi")
          cJSON *wifiObj = cJSON_GetObjectItemCaseSensitive(root, "wifi");
          cJSON *ssidItem = cJSON_GetObjectItemCaseSensitive(root, "SSID");
          if (!cJSON_IsString(ssidItem))
            ssidItem = cJSON_GetObjectItemCaseSensitive(root, "ssid");
          if (!cJSON_IsString(ssidItem) && cJSON_IsObject(wifiObj))
          {
            ssidItem = cJSON_GetObjectItemCaseSensitive(wifiObj, "SSID");
            if (!cJSON_IsString(ssidItem))
              ssidItem = cJSON_GetObjectItemCaseSensitive(wifiObj, "ssid");
          }

          cJSON *passItem = cJSON_GetObjectItemCaseSensitive(root, "wifipass");
          if (!cJSON_IsString(passItem))
            passItem = cJSON_GetObjectItemCaseSensitive(root, "pass");
          if (!cJSON_IsString(passItem))
            passItem = cJSON_GetObjectItemCaseSensitive(root, "password");
          if (!cJSON_IsString(passItem) && cJSON_IsObject(wifiObj))
          {
            passItem = cJSON_GetObjectItemCaseSensitive(wifiObj, "wifipass");
            if (!cJSON_IsString(passItem))
              passItem = cJSON_GetObjectItemCaseSensitive(wifiObj, "pass");
            if (!cJSON_IsString(passItem))
              passItem = cJSON_GetObjectItemCaseSensitive(wifiObj, "password");
          }

          if (cJSON_IsString(ssidItem) && ssidItem->valuestring && ssidItem->valuestring[0] != '\0')
          {
            const char *passStr = (cJSON_IsString(passItem) && passItem->valuestring) ? passItem->valuestring : "";
            if (strlen(ssidItem->valuestring) < sizeof(out.wifiSsid) && strlen(passStr) < sizeof(out.wifiPass))
            {
              out.hasWifi = true;
              strlcpy(out.wifiSsid, ssidItem->valuestring, sizeof(out.wifiSsid));
              strlcpy(out.wifiPass, passStr, sizeof(out.wifiPass));
            }
          }

          // Optional sibling device settings
          cJSON *ntpItem = cJSON_GetObjectItemCaseSensitive(root, "ntp");
          if (cJSON_IsString(ntpItem) && hasValidNtpHost(ntpItem->valuestring))
          {
            out.hasNtp = true;
            strlcpy(out.ntpServer, ntpItem->valuestring, sizeof(out.ntpServer));
          }

          cJSON *flashItem = cJSON_GetObjectItemCaseSensitive(root, "flash");
          if (cJSON_IsNumber(flashItem))
          {
            long fv = llround(flashItem->valuedouble);
            if (fv < 0)
              fv = 0;
            if (fv > 255)
              fv = 255;
            out.hasFlash = true;
            out.flashDuty = (uint8_t)fv;
          }

          int8_t flagVal = -1;
          if (parseOptionalBoolOrZeroOne(cJSON_GetObjectItemCaseSensitive(root, "vflip"), flagVal))
          {
            out.hasVflip = true;
            out.vflip = flagVal;
          }
          if (parseOptionalBoolOrZeroOne(cJSON_GetObjectItemCaseSensitive(root, "hmirror"), flagVal))
          {
            out.hasHmirror = true;
            out.hmirror = flagVal;
          }

          cJSON *cdItem = cJSON_GetObjectItemCaseSensitive(root, "cd");
          if (!cJSON_IsNumber(cdItem))
            cdItem = cJSON_GetObjectItemCaseSensitive(root, "debounce_ms");
          if (cJSON_IsNumber(cdItem))
          {
            long cd = llround(cdItem->valuedouble);
            if (cd < 500)
              cd = 500;
            if (cd > 30000)
              cd = 30000;
            out.hasDebounce = true;
            out.debounceMs = (uint32_t)cd;
          }
        }
      }
    }

    cJSON_Delete(root);
    return valid;
  }

  static uint64_t hashMssv(const char *mssv)
  {
    uint64_t h = 1469598103934665603ULL;
    for (; *mssv; mssv++)
    {
      h ^= (uint8_t)*mssv;
      h *= 1099511628211ULL;
    }
    return h ? h : 1;
  }

  // Caller holds gStateMutex. True if this student was already accepted within the dedup window
  // (at least the configured cooldown, at most STUDENT_DEDUP_WINDOW_MS).
  static bool isDuplicateRecentScan(const char *mssv, uint32_t nowMs)
  {
    uint32_t cooldown = (gCfg.debounceMs >= 500) ? gCfg.debounceMs : DUPLICATE_DEBOUNCE_MS;
    uint32_t window = (cooldown > STUDENT_DEDUP_WINDOW_MS) ? cooldown : STUDENT_DEDUP_WINDOW_MS;
    uint64_t h = hashMssv(mssv);
    for (size_t i = 0; i < RECENT_SCAN_SLOTS; i++)
    {
      if (gRecentScans[i].hash == h && (uint32_t)(nowMs - gRecentScans[i].tickMs) < window)
        return true;
    }
    return false;
  }

  // Caller holds gStateMutex. Reuses the student's slot, else an empty/expired slot, else evicts the oldest.
  static void recordRecentScan(const char *mssv, uint32_t nowMs)
  {
    uint64_t h = hashMssv(mssv);
    size_t pick = 0;
    uint32_t bestAge = 0;
    for (size_t i = 0; i < RECENT_SCAN_SLOTS; i++)
    {
      if (gRecentScans[i].hash == h)
      {
        pick = i;
        break;
      }
      uint32_t age = gRecentScans[i].hash == 0 ? 0xFFFFFFFFu : (uint32_t)(nowMs - gRecentScans[i].tickMs);
      if (age >= bestAge)
      {
        bestAge = age;
        pick = i;
      }
    }
    gRecentScans[pick].hash = h;
    gRecentScans[pick].tickMs = nowMs;
  }

  // Caller holds gStateMutex. Allows an immediate retry when the scan could not be queued/persisted.
  static void forgetRecentScan(const char *mssv)
  {
    uint64_t h = hashMssv(mssv);
    for (size_t i = 0; i < RECENT_SCAN_SLOTS; i++)
      if (gRecentScans[i].hash == h)
        gRecentScans[i].hash = 0;
  }

  static uint32_t countFileLinesLocked(const char *path)
  {
    if (!LittleFS.exists(path))
      return 0;
    File f = LittleFS.open(path, "r");
    if (!f)
      return 0;
    uint32_t count = 0;
    while (f.available())
    {
      String line = f.readStringUntil('\n');
      line.trim();
      if (line.length() > 0)
        count++;
    }
    f.close();
    return count;
  }

  static bool appendJsonLineLocked(const char *path, const char *line)
  {
    File f = LittleFS.open(path, "a");
    if (!f)
      return false;
    size_t len = strlen(line);
    size_t w1 = f.write((const uint8_t *)line, len);
    size_t w2 = f.write((const uint8_t *)"\n", 1);
    f.flush();
    f.close();
    return (w1 == len && w2 == 1);
  }

  static bool persistScanToQueue(const ScanEvent &ev)
  {
    char line[256];
    int n = snprintf(line, sizeof(line),
                     "{\"event_id\":\"%s\",\"mssv\":\"%s\",\"scanned_at_ms\":%lld}",
                     ev.eventId, ev.mssv, (long long)ev.scannedAtMs);
    if (n <= 0 || n >= (int)sizeof(line))
      return false;

    xSemaphoreTake(gFsMutex, portMAX_DELAY);
    bool ok = false;
    if (gQueuedCount < MAX_QUEUE_ITEMS)
    {
      ok = appendJsonLineLocked(QUEUE_PATH, line);
      if (ok)
        gQueuedCount++;
    }
    xSemaphoreGive(gFsMutex);
    return ok;
  }

  static void getQueueTelemetryCounts(uint32_t &queuedOut, uint32_t &reviewOut)
  {
    if (!gFsMutex)
    {
      queuedOut = gQueuedCount;
      reviewOut = gReviewCount;
      return;
    }
    xSemaphoreTake(gFsMutex, portMAX_DELAY);
    queuedOut = gQueuedCount;
    reviewOut = gReviewCount;
    xSemaphoreGive(gFsMutex);
  }

  static bool parseQueueLine(const char *lineStr, ScanEvent &out)
  {
    cJSON *root = cJSON_Parse(lineStr);
    if (!root)
      return false;

    bool valid = false;
    cJSON *eid = cJSON_GetObjectItemCaseSensitive(root, "event_id");
    cJSON *mssv = cJSON_GetObjectItemCaseSensitive(root, "mssv");
    cJSON *ts = cJSON_GetObjectItemCaseSensitive(root, "scanned_at_ms");
    if (cJSON_IsString(eid) && eid->valuestring && eid->valuestring[0] != '\0' &&
        cJSON_IsString(mssv) && mssv->valuestring && mssv->valuestring[0] != '\0' &&
        cJSON_IsNumber(ts))
    {
      strlcpy(out.eventId, eid->valuestring, sizeof(out.eventId));
      strlcpy(out.mssv, mssv->valuestring, sizeof(out.mssv));
      out.scannedAtMs = (int64_t)llround(ts->valuedouble);
      valid = true;
    }
    cJSON_Delete(root);
    return valid;
  }

  static bool removeBatchQueueEvents(const bool removeMask[], size_t count)
  {
    if (count == 0)
      return true;

    xSemaphoreTake(gFsMutex, portMAX_DELAY);
    if (!LittleFS.exists(QUEUE_PATH))
    {
      gQueuedCount = 0;
      xSemaphoreGive(gFsMutex);
      return true;
    }

    File src = LittleFS.open(QUEUE_PATH, "r");
    if (!src)
    {
      xSemaphoreGive(gFsMutex);
      return false;
    }

    File dst = LittleFS.open(QUEUE_TMP_PATH, "w");
    if (!dst)
    {
      src.close();
      xSemaphoreGive(gFsMutex);
      return false;
    }

    size_t idx = 0;
    uint32_t remaining = 0;
    while (src.available())
    {
      String line = src.readStringUntil('\n');
      line.trim();
      if (line.length() == 0)
        continue;
      if (idx < count && removeMask[idx])
      {
        idx++;
        continue;
      }
      idx++;
      dst.print(line);
      dst.print('\n');
      remaining++;
    }

    src.close();
    dst.flush();
    dst.close();

    LittleFS.remove(QUEUE_PATH);
    if (remaining > 0)
    {
      LittleFS.rename(QUEUE_TMP_PATH, QUEUE_PATH);
    }
    else
    {
      LittleFS.remove(QUEUE_TMP_PATH);
    }
    gQueuedCount = remaining;
    xSemaphoreGive(gFsMutex);
    return true;
  }

  static size_t peekBatchQueueEvents(ScanEvent out[], size_t maxCount)
  {
    if (maxCount == 0)
      return 0;

    while (true)
    {
      size_t count = 0;
      bool firstLineCorrupt = false;

      xSemaphoreTake(gFsMutex, portMAX_DELAY);
      if (!LittleFS.exists(QUEUE_PATH))
      {
        gQueuedCount = 0;
        xSemaphoreGive(gFsMutex);
        return 0;
      }

      File f = LittleFS.open(QUEUE_PATH, "r");
      if (!f)
      {
        xSemaphoreGive(gFsMutex);
        return 0;
      }

      while (f.available() && count < maxCount)
      {
        String line = f.readStringUntil('\n');
        line.trim();
        if (line.length() == 0)
          continue;

        ScanEvent ev = {};
        if (parseQueueLine(line.c_str(), ev))
        {
          out[count++] = ev;
        }
        else
        {
          if (count == 0)
            firstLineCorrupt = true;
          break;
        }
      }
      f.close();
      xSemaphoreGive(gFsMutex);

      if (firstLineCorrupt)
      {
        bool dropFirst[1] = {true};
        removeBatchQueueEvents(dropFirst, 1);
        emitLog("Dropped corrupt line from /queue.jsonl");
        continue;
      }
      return count;
    }
  }

  static bool popOldestQueueEvent()
  {
    bool mask[1] = {true};
    return removeBatchQueueEvents(mask, 1);
  }

  static void appendReviewEvent(const ScanEvent &ev, int httpStatus, const char *errCode)
  {
    char line[256];
    snprintf(line, sizeof(line),
             "{\"event_id\":\"%s\",\"mssv\":\"%s\",\"scanned_at_ms\":%lld,\"http\":%d,\"code\":\"%s\"}",
             ev.eventId, ev.mssv, (long long)ev.scannedAtMs,
             httpStatus, errCode ? errCode : "unknown");

    xSemaphoreTake(gFsMutex, portMAX_DELAY);
    if (gReviewCount < MAX_REVIEW_ITEMS)
    {
      if (appendJsonLineLocked(REVIEW_PATH, line))
        gReviewCount++;
    }
    xSemaphoreGive(gFsMutex);
  }

  static void quarantineEvent(const ScanEvent &ev, int httpStatus, const char *errCode)
  {
    appendReviewEvent(ev, httpStatus, errCode);
    popOldestQueueEvent();
  }

  static esp_err_t httpEventHandler(esp_http_client_event_t *evt)
  {
    HttpResponseBuffer *resp = (HttpResponseBuffer *)evt->user_data;
    if (!resp)
      return ESP_OK;

    if (evt->event_id == HTTP_EVENT_ERROR && evt->data)
    {
      esp_tls_error_handle_t tlsErr = (esp_tls_error_handle_t)evt->data;
      resp->tlsLastErr = tlsErr->last_error;
      resp->tlsStackErr = tlsErr->esp_tls_error_code;
      resp->tlsCertFlags = tlsErr->esp_tls_flags;
    }
    else if (evt->event_id == HTTP_EVENT_ON_HEADER)
    {
      if (evt->header_key && evt->header_value && strcasecmp(evt->header_key, "Retry-After") == 0)
      {
        int sec = atoi(evt->header_value);
        if (sec > 0)
          resp->retryAfterSec = sec;
      }
    }
    else if (evt->event_id == HTTP_EVENT_ON_DATA)
    {
      if (evt->data && evt->data_len > 0)
      {
        size_t avail = MAX_HTTP_RESP_BYTES - resp->len;
        size_t toCopy = ((size_t)evt->data_len < avail) ? (size_t)evt->data_len : avail;
        if (toCopy > 0)
        {
          memcpy(resp->body + resp->len, evt->data, toCopy);
          resp->len += toCopy;
          resp->body[resp->len] = '\0';
        }
        if ((size_t)evt->data_len > avail)
          resp->truncated = true;
      }
    }
    return ESP_OK;
  }

  static void extractOrigin(const char *url, char out[128])
  {
    out[0] = '\0';
    if (!url)
      return;
    const char *p = strstr(url, "://");
    if (!p)
      return;
    const char *slash = strchr(p + 3, '/');
    size_t len = slash ? (size_t)(slash - url) : strlen(url);
    if (len >= 128)
      len = 127;
    memcpy(out, url, len);
    out[len] = '\0';
  }

  static void resetHttpClient()
  {
    if (gHttpClient)
    {
      esp_http_client_cleanup(gHttpClient);
      gHttpClient = nullptr;
    }
    gHttpOrigin[0] = '\0';
  }

  static int performHttpsRequest(const char *url, const char *token, bool isPost,
                                 const char *postBody, HttpResponseBuffer &resp)
  {
    char origin[128];
    extractOrigin(url, origin);

    for (int attempt = 0; attempt < 2; attempt++)
    {
      memset(&resp, 0, sizeof(resp));
      resp.retryAfterSec = -1;

      if (gHttpClient && strcmp(origin, gHttpOrigin) != 0)
      {
        resetHttpClient();
      }

      bool reused = (gHttpClient != nullptr);
      if (!gHttpClient)
      {
        esp_http_client_config_t cfg = {};
        cfg.url = url;
        cfg.method = isPost ? HTTP_METHOD_POST : HTTP_METHOD_GET;
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.disable_auto_redirect = true;
        cfg.timeout_ms = 8000;
        cfg.buffer_size = 2048;
        cfg.buffer_size_tx = 2048;
        cfg.keep_alive_enable = true;
        cfg.keep_alive_idle = 15;
        cfg.keep_alive_interval = 5;
        cfg.keep_alive_count = 3;
        cfg.event_handler = httpEventHandler;
        cfg.user_data = &resp;

        gHttpClient = esp_http_client_init(&cfg);
        if (!gHttpClient)
          return -1;
        strlcpy(gHttpOrigin, origin, sizeof(gHttpOrigin));
      }
      else
      {
        esp_http_client_set_url(gHttpClient, url);
      }

      esp_http_client_set_method(gHttpClient, isPost ? HTTP_METHOD_POST : HTTP_METHOD_GET);

      uint32_t qCount = 0;
      uint32_t revCount = 0;
      getQueueTelemetryCounts(qCount, revCount);
      char qHdr[16];
      char revHdr[16];
      snprintf(qHdr, sizeof(qHdr), "%lu", (unsigned long)qCount);
      snprintf(revHdr, sizeof(revHdr), "%lu", (unsigned long)revCount);

      if (token && token[0] != '\0')
      {
        char authHeader[300];
        snprintf(authHeader, sizeof(authHeader), "Bearer %s", token);
        esp_http_client_set_header(gHttpClient, "Authorization", authHeader);
      }
      else
      {
        esp_http_client_delete_header(gHttpClient, "Authorization");
      }
      esp_http_client_set_header(gHttpClient, "Accept", "application/json");
      esp_http_client_set_header(gHttpClient, "Connection", "keep-alive");
      esp_http_client_set_header(gHttpClient, "X-Device-Queue", qHdr);
      esp_http_client_set_header(gHttpClient, "X-Device-Review", revHdr);

      if (isPost && postBody)
      {
        esp_http_client_set_header(gHttpClient, "Content-Type", "application/json");
        esp_http_client_set_post_field(gHttpClient, postBody, (int)strlen(postBody));
      }
      else
      {
        esp_http_client_delete_header(gHttpClient, "Content-Type");
        esp_http_client_set_post_field(gHttpClient, nullptr, 0);
      }

      esp_err_t err = esp_http_client_perform(gHttpClient);
      int httpCode = esp_http_client_get_status_code(gHttpClient);

      if (err == ESP_ERR_NOT_SUPPORTED && httpCode == 401)
      {
        resetHttpClient();
        return 401;
      }

      if (err != ESP_OK)
      {
        resetHttpClient();
        if (reused && attempt == 0 && httpCode <= 0)
          continue;
        emitLog("HTTPS err=%s(0x%x) http=%d tls=0x%x stack=-0x%x cert=0x%x | intFree=%u maxBlk=%u",
                esp_err_to_name(err), (unsigned)err, httpCode,
                (unsigned)resp.tlsLastErr, (unsigned)(-resp.tlsStackErr), (unsigned)resp.tlsCertFlags,
                (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return -1;
      }

      if (httpCode >= 300 && httpCode < 400)
      {
        resetHttpClient();
        // Redirects are disallowed by API spec
        return -2;
      }
      return httpCode;
    }
    return -1;
  }

  static void parseErrorCode(const char *body, char out[40])
  {
    out[0] = '\0';
    if (!body || body[0] == '\0')
      return;
    cJSON *root = cJSON_Parse(body);
    if (!root)
      return;
    cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
    if (cJSON_IsString(code) && code->valuestring)
      strlcpy(out, code->valuestring, 40);
    cJSON_Delete(root);
  }

  static void maybeHandleRemoteReviewClear(cJSON *root)
  {
    if (!root)
      return;
    cJSON *clrItem = cJSON_GetObjectItemCaseSensitive(root, "review_cleared_at_ms");
    if (!cJSON_IsNumber(clrItem))
      return;
    int64_t clrMs = (int64_t)llround(clrItem->valuedouble);
    if (clrMs <= 0)
      return;

    bool shouldApply = false;
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    if (clrMs > gCfg.lastReviewClearMs)
    {
      gCfg.lastReviewClearMs = clrMs;
      shouldApply = true;
    }
    xSemaphoreGive(gStateMutex);
    if (!shouldApply)
      return;

    Preferences prefs;
    if (prefs.begin(NVS_NAMESPACE, false))
    {
      prefs.putLong64("rev_clr_ms", clrMs);
      prefs.end();
    }

    uint32_t qCount = 0;
    uint32_t revCount = 0;
    getQueueTelemetryCounts(qCount, revCount);
    if (revCount > 0)
    {
      lopqrClearReviewQueue();
      emitLog("Review queue cleared remotely by dashboard");
    }
  }

  static bool applySessionJson(const char *body, const char *expectedRoomId, char roomLabelOut[65])
  {
    cJSON *root = cJSON_Parse(body);
    if (!root)
      return false;

    cJSON *roomObj = cJSON_GetObjectItemCaseSensitive(root, "room");
    cJSON *roomIdItem = roomObj ? cJSON_GetObjectItemCaseSensitive(roomObj, "id") : nullptr;
    cJSON *roomLabelItem = roomObj ? cJSON_GetObjectItemCaseSensitive(roomObj, "label") : nullptr;
    cJSON *srvTimeItem = cJSON_GetObjectItemCaseSensitive(root, "server_time_ms");
    cJSON *maxDelayItem = cJSON_GetObjectItemCaseSensitive(root, "max_delay_ms");
    cJSON *sessItem = cJSON_GetObjectItemCaseSensitive(root, "session");

    if (!cJSON_IsString(roomIdItem) || !roomIdItem->valuestring ||
        strcmp(roomIdItem->valuestring, expectedRoomId) != 0)
    {
      cJSON_Delete(root);
      return false;
    }

    if (roomLabelOut)
    {
      if (cJSON_IsString(roomLabelItem) && roomLabelItem->valuestring)
        strlcpy(roomLabelOut, roomLabelItem->valuestring, 65);
      else
        roomLabelOut[0] = '\0';
    }

    if (cJSON_IsNumber(srvTimeItem))
    {
      int64_t srvMs = (int64_t)llround(srvTimeItem->valuedouble);
      if (srvMs > MIN_VALID_UNIX_MS)
      {
        int64_t localMs = getUtcNowMs();
        bool needAdjust = (!gClockSynced) || (llabs(localMs - srvMs) > 1500);
        if (needAdjust)
        {
          setSystemUtcMs(srvMs);
        }
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gClockSynced = true;
        xSemaphoreGive(gStateMutex);
      }
    }

    SessionInfo nextSess = {};
    if (cJSON_IsObject(sessItem))
    {
      cJSON *sid = cJSON_GetObjectItemCaseSensitive(sessItem, "id");
      cJSON *cc = cJSON_GetObjectItemCaseSensitive(sessItem, "course_code");
      cJSON *st = cJSON_GetObjectItemCaseSensitive(sessItem, "state");
      cJSON *op = cJSON_GetObjectItemCaseSensitive(sessItem, "opens_at_ms");
      cJSON *lt = cJSON_GetObjectItemCaseSensitive(sessItem, "late_at_ms");
      if (cJSON_IsString(sid) && sid->valuestring && sid->valuestring[0] != '\0')
      {
        nextSess.hasSession = true;
        strlcpy(nextSess.id, sid->valuestring, sizeof(nextSess.id));
        if (cJSON_IsString(cc) && cc->valuestring)
          strlcpy(nextSess.courseCode, cc->valuestring, sizeof(nextSess.courseCode));
        if (cJSON_IsString(st) && st->valuestring)
          strlcpy(nextSess.state, st->valuestring, sizeof(nextSess.state));
        if (cJSON_IsNumber(op))
          nextSess.opensAtMs = (int64_t)llround(op->valuedouble);
        if (cJSON_IsNumber(lt))
          nextSess.lateAtMs = (int64_t)llround(lt->valuedouble);
      }
    }

    int64_t nextMaxDelay = gMaxDelayMs;
    if (cJSON_IsNumber(maxDelayItem))
      nextMaxDelay = (int64_t)llround(maxDelayItem->valuedouble);

    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    gSession = nextSess;
    gMaxDelayMs = nextMaxDelay;
    if (roomLabelOut && roomLabelOut[0] != '\0')
      strlcpy(gCfg.roomLabel, roomLabelOut, sizeof(gCfg.roomLabel));
    xSemaphoreGive(gStateMutex);

    maybeHandleRemoteReviewClear(root);
    cJSON_Delete(root);
    return true;
  }

  static void saveProvisionToNvs(const ProvisionConfig &cfg)
  {
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false))
      return;
    prefs.putString("wifi_ssid", cfg.wifiSsid);
    prefs.putString("wifi_pass", cfg.wifiPass);
    prefs.putString("base_url", cfg.baseUrl);
    prefs.putString("room_id", cfg.roomId);
    prefs.putString("room_label", cfg.roomLabel);
    prefs.putString("token", cfg.token);
    prefs.putString("ntp", cfg.ntpServer);
    prefs.putUChar("flash", cfg.flashDuty);
    prefs.putChar("vflip", cfg.vflip);
    prefs.putChar("hmirror", cfg.hmirror);
    prefs.putUInt("cd_ms", cfg.debounceMs);
    prefs.end();
  }

  static void startSntpSync(const char *customNtp)
  {
    if (customNtp && customNtp[0] != '\0')
    {
      configTime(0, 0, customNtp, "pool.ntp.org", "time.google.com");
    }
    else
    {
      configTime(0, 0, "pool.ntp.org", "time.google.com", "time.cloudflare.com");
    }
    gSntpStarted = true;
  }

  static uint32_t computeBackoffWithJitterMs(uint32_t attempt, int retryAfterSec)
  {
    uint32_t baseMs = 1000U << (attempt < 6 ? attempt : 6);
    if (baseMs > 60000U)
      baseMs = 60000U;
    if (retryAfterSec > 0)
    {
      uint32_t raMs = (uint32_t)min(retryAfterSec, 120) * 1000U;
      if (raMs > baseMs)
        baseMs = raMs;
    }
    int32_t quarter = (int32_t)(baseMs / 4U);
    int32_t jitter = (quarter > 0) ? (int32_t)(esp_random() % (uint32_t)(quarter * 2 + 1)) - quarter : 0;
    int32_t total = (int32_t)baseMs + jitter;
    return (total > 500) ? (uint32_t)total : 500U;
  }

  static void handlePendingProvision(bool &wasConnected, uint32_t &lastWifiAttemptMs)
  {
    SetupCandidate cand = {};
    bool prevWifiConfigured = false;
    bool requireSameRoom = false;
    char currentRoomId[65] = {};
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    if (!gHasPendingSetup)
    {
      xSemaphoreGive(gStateMutex);
      return;
    }
    cand = gPendingSetup;
    gHasPendingSetup = false;
    gSetupInProgress = true;
    prevWifiConfigured = gWifiConfigured;
    requireSameRoom = gSetupRequireSameRoom;
    strlcpy(currentRoomId, gCfg.roomId, sizeof(currentRoomId));
    xSemaphoreGive(gStateMutex);
    refreshLedState(WiFi.status() == WL_CONNECTED);

    if (cand.hasWifi)
    {
      resetHttpClient();
      emitLog("Setup QR: connecting Wi-Fi...");
      emitStatus("CONNECTING WIFI...");
      WiFi.disconnect(false);
      WiFi.mode(WIFI_STA);
      WiFi.setSleep(false);
      WiFi.begin(cand.wifiSsid, cand.wifiPass);
      lastWifiAttemptMs = millis();

      uint32_t startMs = millis();
      while (WiFi.status() != WL_CONNECTED && (millis() - startMs) < 15000)
      {
        vTaskDelay(pdMS_TO_TICKS(200));
      }

      if (WiFi.status() != WL_CONNECTED)
      {
        emitLog("SETUP failed: Wi-Fi connect timeout");
        emitStatus("SETUP WIFI FAILED");
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gSetupInProgress = false;
        if (prevWifiConfigured)
          gWifiReconnectRequested = true;
        xSemaphoreGive(gStateMutex);
        return;
      }
      wasConnected = true;
      emitLog("Wi-Fi connected | IP=%s | RSSI=%d", WiFi.localIP().toString().c_str(), WiFi.RSSI());
      startSntpSync(cand.hasNtp ? cand.ntpServer : gCfg.ntpServer);
    }
    else if (WiFi.status() != WL_CONNECTED)
    {
      uint32_t startMs = millis();
      while (WiFi.status() != WL_CONNECTED && (millis() - startMs) < 10000)
      {
        vTaskDelay(pdMS_TO_TICKS(200));
      }
      if (WiFi.status() != WL_CONNECTED)
      {
        emitLog("SETUP failed: Wi-Fi offline");
        emitStatus("WIFI OFFLINE");
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gSetupInProgress = false;
        xSemaphoreGive(gStateMutex);
        return;
      }
      wasConnected = true;
      startSntpSync(cand.hasNtp ? cand.ntpServer : gCfg.ntpServer);
    }

    char url[224];
    char roomLabel[65] = {};
    if (cand.isClaimCode)
    {
      snprintf(url, sizeof(url), "%s/claim", cand.baseUrl);
      cJSON *reqObj = cJSON_CreateObject();
      if (!reqObj)
      {
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gSetupInProgress = false;
        xSemaphoreGive(gStateMutex);
        return;
      }
      cJSON_AddStringToObject(reqObj, "code", cand.claimCode);
      if (requireSameRoom && currentRoomId[0] != '\0')
        cJSON_AddStringToObject(reqObj, "expected_room_id", currentRoomId);
      char *reqStr = cJSON_PrintUnformatted(reqObj);
      cJSON_Delete(reqObj);
      if (!reqStr)
      {
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gSetupInProgress = false;
        xSemaphoreGive(gStateMutex);
        return;
      }
      int status = performHttpsRequest(url, nullptr, true, reqStr, gHttpResp);
      cJSON_free(reqStr);

      if (status != 200)
      {
        char code[40];
        parseErrorCode(gHttpResp.body, code);
        emitLog("SETUP claim failed: HTTP %d (%s)", status, code[0] ? code : "net_err");
        if (status == 409 && strcmp(code, "room_mismatch") == 0)
          emitStatus("SETUP ROOM MISMATCH");
        else
          emitStatus("SETUP FAILED HTTP %d", status);
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gSetupInProgress = false;
        xSemaphoreGive(gStateMutex);
        return;
      }

      cJSON *root = cJSON_Parse(gHttpResp.body);
      if (!root || !cJSON_IsObject(root))
      {
        if (root)
          cJSON_Delete(root);
        emitLog("SETUP claim failed: invalid JSON");
        emitStatus("SETUP FAILED");
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gSetupInProgress = false;
        xSemaphoreGive(gStateMutex);
        return;
      }

      cJSON *tokItem = cJSON_GetObjectItemCaseSensitive(root, "token");
      cJSON *roomObj = cJSON_GetObjectItemCaseSensitive(root, "room");
      cJSON *roomIdItem = roomObj ? cJSON_GetObjectItemCaseSensitive(roomObj, "id") : nullptr;
      if (!cJSON_IsString(tokItem) || !tokItem->valuestring || tokItem->valuestring[0] == '\0' ||
          strlen(tokItem->valuestring) >= sizeof(cand.token) ||
          !cJSON_IsString(roomIdItem) || !roomIdItem->valuestring || roomIdItem->valuestring[0] == '\0' ||
          strlen(roomIdItem->valuestring) >= sizeof(cand.roomId))
      {
        cJSON_Delete(root);
        emitLog("SETUP claim failed: missing token or room.id");
        emitStatus("SETUP FAILED");
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gSetupInProgress = false;
        xSemaphoreGive(gStateMutex);
        return;
      }

      strlcpy(cand.token, tokItem->valuestring, sizeof(cand.token));
      strlcpy(cand.roomId, roomIdItem->valuestring, sizeof(cand.roomId));

      if (requireSameRoom && currentRoomId[0] != '\0' && strcmp(cand.roomId, currentRoomId) != 0)
      {
        cJSON_Delete(root);
        emitLog("SETUP claim failed: room_id mismatch");
        emitStatus("SETUP ROOM MISMATCH");
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gSetupInProgress = false;
        xSemaphoreGive(gStateMutex);
        return;
      }

      cJSON *cfgObj = cJSON_GetObjectItemCaseSensitive(root, "config");
      if (cJSON_IsObject(cfgObj))
      {
        cJSON *ntpItem = cJSON_GetObjectItemCaseSensitive(cfgObj, "ntp");
        if (cJSON_IsString(ntpItem) && hasValidNtpHost(ntpItem->valuestring))
        {
          cand.hasNtp = true;
          strlcpy(cand.ntpServer, ntpItem->valuestring, sizeof(cand.ntpServer));
        }
        cJSON *flashItem = cJSON_GetObjectItemCaseSensitive(cfgObj, "flash");
        if (cJSON_IsNumber(flashItem))
        {
          long fv = llround(flashItem->valuedouble);
          if (fv < 0)
            fv = 0;
          if (fv > 255)
            fv = 255;
          cand.hasFlash = true;
          cand.flashDuty = (uint8_t)fv;
        }
        int8_t flagVal = -1;
        if (parseOptionalBoolOrZeroOne(cJSON_GetObjectItemCaseSensitive(cfgObj, "vflip"), flagVal))
        {
          cand.hasVflip = true;
          cand.vflip = flagVal;
        }
        if (parseOptionalBoolOrZeroOne(cJSON_GetObjectItemCaseSensitive(cfgObj, "hmirror"), flagVal))
        {
          cand.hasHmirror = true;
          cand.hmirror = flagVal;
        }
        cJSON *cdItem = cJSON_GetObjectItemCaseSensitive(cfgObj, "cd");
        if (!cJSON_IsNumber(cdItem))
          cdItem = cJSON_GetObjectItemCaseSensitive(cfgObj, "debounce_ms");
        if (cJSON_IsNumber(cdItem))
        {
          long cd = llround(cdItem->valuedouble);
          if (cd < 500)
            cd = 500;
          if (cd > 30000)
            cd = 30000;
          cand.hasDebounce = true;
          cand.debounceMs = (uint32_t)cd;
        }
      }
      cJSON_Delete(root);

      if (!applySessionJson(gHttpResp.body, cand.roomId, roomLabel))
      {
        emitLog("SETUP claim failed: bad session payload");
        emitStatus("SETUP ROOM MISMATCH");
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gSetupInProgress = false;
        xSemaphoreGive(gStateMutex);
        return;
      }
      if (cand.hasNtp && wasConnected)
      {
        startSntpSync(cand.ntpServer);
      }
    }
    else
    {
      snprintf(url, sizeof(url), "%s/session", cand.baseUrl);

      int status = performHttpsRequest(url, cand.token, false, nullptr, gHttpResp);
      if (status != 200)
      {
        char code[40];
        parseErrorCode(gHttpResp.body, code);
        emitLog("SETUP verify failed: HTTP %d (%s)", status, code[0] ? code : "net_err");
        emitStatus("SETUP FAILED HTTP %d", status);
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gSetupInProgress = false;
        xSemaphoreGive(gStateMutex);
        return;
      }

      if (!applySessionJson(gHttpResp.body, cand.roomId, roomLabel))
      {
        emitLog("SETUP verify failed: room.id mismatch or bad JSON");
        emitStatus("SETUP ROOM MISMATCH");
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gSetupInProgress = false;
        xSemaphoreGive(gStateMutex);
        return;
      }
    }

    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    if (cand.hasWifi)
    {
      strlcpy(gCfg.wifiSsid, cand.wifiSsid, sizeof(gCfg.wifiSsid));
      strlcpy(gCfg.wifiPass, cand.wifiPass, sizeof(gCfg.wifiPass));
      gWifiConfigured = true;
      gWifiReconnectRequested = false;
    }
    if (cand.hasNtp)
      strlcpy(gCfg.ntpServer, cand.ntpServer, sizeof(gCfg.ntpServer));
    if (cand.hasFlash)
      gCfg.flashDuty = cand.flashDuty;
    if (cand.hasVflip)
      gCfg.vflip = cand.vflip;
    if (cand.hasHmirror)
      gCfg.hmirror = cand.hmirror;
    if (cand.hasDebounce)
      gCfg.debounceMs = cand.debounceMs;

    strlcpy(gCfg.baseUrl, cand.baseUrl, sizeof(gCfg.baseUrl));
    strlcpy(gCfg.roomId, cand.roomId, sizeof(gCfg.roomId));
    strlcpy(gCfg.roomLabel, roomLabel, sizeof(gCfg.roomLabel));
    strlcpy(gCfg.token, cand.token, sizeof(gCfg.token));
    gProvisioned = true;
    gTokenInvalid = false;
    gSetupMode = false;
    gSetupAuto = false;
    gSetupRequireSameRoom = false;
    gSetupInProgress = false;
    gRetryAttempt = 0;
    gNextRetryAtMs = 0;
    ProvisionConfig copy = gCfg;
    xSemaphoreGive(gStateMutex);

    saveProvisionToNvs(copy);
    if (gDevCfgFn)
      gDevCfgFn(copy.flashDuty, copy.vflip, copy.hmirror);
    if (gLedAckFn)
      gLedAckFn();
    emitLog("Provisioned room: %s", roomLabel[0] ? roomLabel : cand.roomId);
    emitStatus("PROVISIONED %s", roomLabel[0] ? roomLabel : "OK");
  }

  static void enterInvalidTokenSetupMode()
  {
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    gTokenInvalid = true;
    gSetupMode = true;
    gSetupAuto = true;
    gSetupRequireSameRoom = (gQueuedCount > 0);
    gSetupEnteredMs = millis();
    gHasPendingSetup = false;
    xSemaphoreGive(gStateMutex);

    emitLog("AUTH ERROR (401 invalid_token): stopped sending, queue=%lu preserved -> auto-entering SETUP mode",
            (unsigned long)gQueuedCount);
    emitStatus("TOKEN INVALID - SCAN NEW ROOM QR");
    refreshLedState(WiFi.status() == WL_CONNECTED);
  }

  static bool pollActiveSession()
  {
    char baseUrl[192];
    char roomId[65];
    char token[256];
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    if (!gProvisioned || gTokenInvalid)
    {
      xSemaphoreGive(gStateMutex);
      return false;
    }
    strlcpy(baseUrl, gCfg.baseUrl, sizeof(baseUrl));
    strlcpy(roomId, gCfg.roomId, sizeof(roomId));
    strlcpy(token, gCfg.token, sizeof(token));
    xSemaphoreGive(gStateMutex);

    char url[224];
    snprintf(url, sizeof(url), "%s/session", baseUrl);

    int status = performHttpsRequest(url, token, false, nullptr, gHttpResp);
    if (status == 200)
    {
      char label[65] = {};
      if (!applySessionJson(gHttpResp.body, roomId, label))
      {
        emitLog("GET /session: room mismatch or invalid JSON");
        return false;
      }
      return true;
    }

    char code[40];
    parseErrorCode(gHttpResp.body, code);
    if (status == 401 && strcmp(code, "invalid_token") == 0)
    {
      enterInvalidTokenSetupMode();
    }
    else
    {
      emitLog("GET /session failed: HTTP %d (%s)", status, code[0] ? code : "net");
    }
    return false;
  }

  static void processSingleQueuedEvent(const ScanEvent &ev, const char *baseUrl, const char *token)
  {
    char body[320];
    int blen = snprintf(body, sizeof(body),
                        "{\"event_id\":\"%s\",\"mssv\":\"%s\",\"scanned_at_ms\":%lld}",
                        ev.eventId, ev.mssv, (long long)ev.scannedAtMs);
    if (blen <= 0 || blen > 2048 || blen >= (int)sizeof(body))
    {
      quarantineEvent(ev, 0, "body_too_large");
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      gForceSessionRefresh = true;
      xSemaphoreGive(gStateMutex);
      emitLog("Scan quarantined: payload size invalid");
      return;
    }

    char url[224];
    snprintf(url, sizeof(url), "%s/scans", baseUrl);

    uint32_t tReqMs = millis();
    int status = performHttpsRequest(url, token, true, body, gHttpResp);
    uint32_t reqElapsedMs = millis() - tReqMs;

    if (status == 200)
    {
      char outcome[24] = {};
      char attStatus[16] = {};
      char courseCode[33] = {};
      cJSON *root = cJSON_Parse(gHttpResp.body);
      if (root)
      {
        cJSON *o = cJSON_GetObjectItemCaseSensitive(root, "outcome");
        cJSON *s = cJSON_GetObjectItemCaseSensitive(root, "status");
        cJSON *cc = cJSON_GetObjectItemCaseSensitive(root, "course_code");
        if (cJSON_IsString(o) && o->valuestring)
          strlcpy(outcome, o->valuestring, sizeof(outcome));
        if (cJSON_IsString(s) && s->valuestring)
          strlcpy(attStatus, s->valuestring, sizeof(attStatus));
        if (cJSON_IsString(cc) && cc->valuestring)
          strlcpy(courseCode, cc->valuestring, sizeof(courseCode));
        cJSON_Delete(root);
      }

      if (strcmp(outcome, "recorded") == 0 || strcmp(outcome, "already_recorded") == 0)
      {
        popOldestQueueEvent();
        uint32_t qAfter = 0, revAfter = 0;
        getQueueTelemetryCounts(qAfter, revAfter);
        gRetryAttempt = 0;
        gNextRetryAtMs = 0;
        gClockAheadRetries = 0;
        if (qAfter == 0)
        {
          xSemaphoreTake(gStateMutex, portMAX_DELAY);
          gForceSessionRefresh = true;
          xSemaphoreGive(gStateMutex);
        }
        if (gLedAckFn)
          gLedAckFn();
        const char *statusStr = attStatus[0] ? attStatus : "ok";
        if (courseCode[0] != '\0')
        {
          emitLog("Scan %s (%s, %s) in %lums | queue=%lu",
                  outcome, statusStr, courseCode,
                  (unsigned long)reqElapsedMs, (unsigned long)qAfter);
          emitStatus("OK %s (%s %s)", outcome, statusStr, courseCode);
        }
        else
        {
          emitLog("Scan %s (%s) in %lums | queue=%lu",
                  outcome, statusStr,
                  (unsigned long)reqElapsedMs, (unsigned long)qAfter);
          emitStatus("OK %s (%s)", outcome, statusStr);
        }
        return;
      }

      // Unexpected 200 body: treat conservatively with backoff
      uint32_t waitMs = computeBackoffWithJitterMs(gRetryAttempt++, gHttpResp.retryAfterSec);
      gNextRetryAtMs = millis() + waitMs;
      emitLog("POST /scans 200 unexpected body, retry in %lums", (unsigned long)waitMs);
      return;
    }

    char code[40];
    parseErrorCode(gHttpResp.body, code);

    if (status == 401 && strcmp(code, "invalid_token") == 0)
    {
      enterInvalidTokenSetupMode();
      return;
    }

    if (status == 400 || status == 403 || status == 413 || status == 415)
    {
      quarantineEvent(ev, status, code[0] ? code : "invalid_request");
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      gForceSessionRefresh = true;
      xSemaphoreGive(gStateMutex);
      emitLog("Scan flagged (HTTP %d %s) -> review queue", status, code);
      emitStatus("ERR HTTP %d (%s)", status, code);
      return;
    }

    if (status == 404 && strcmp(code, "wrong_session") == 0)
    {
      quarantineEvent(ev, status, code);
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      gForceSessionRefresh = true;
      xSemaphoreGive(gStateMutex);
      emitLog("Scan set aside (404 wrong_session) -> refreshing session");
      emitStatus("WRONG SESSION");
      return;
    }

    if (status == 409 && strcmp(code, "no_active_session") == 0)
    {
      popOldestQueueEvent();
      gRetryAttempt = 0;
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      gForceSessionRefresh = true;
      xSemaphoreGive(gStateMutex);
      emitLog("Scan rejected (409 no_active_session)");
      emitStatus("NO CLASS IN ROOM");
      return;
    }

    if (status == 409 && strcmp(code, "outside_session") == 0)
    {
      popOldestQueueEvent();
      gRetryAttempt = 0;
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      gForceSessionRefresh = true;
      xSemaphoreGive(gStateMutex);
      emitLog("Scan rejected (409 outside_session)");
      emitStatus("OUTSIDE SESSION");
      return;
    }

    if (status == 409 && strcmp(code, "event_conflict") == 0)
    {
      quarantineEvent(ev, status, code);
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      gForceSessionRefresh = true;
      xSemaphoreGive(gStateMutex);
      emitLog("Scan flagged (409 event_conflict: unexpected UUID reuse)");
      emitStatus("FLAG event_conflict");
      return;
    }

    if (status == 422 && strcmp(code, "student_not_enrolled") == 0)
    {
      popOldestQueueEvent();
      gRetryAttempt = 0;
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      gForceSessionRefresh = true;
      xSemaphoreGive(gStateMutex);
      emitLog("Scan rejected (422 student_not_enrolled)");
      emitStatus("NOT ENROLLED");
      return;
    }

    if (status == 422 && strcmp(code, "scan_expired") == 0)
    {
      quarantineEvent(ev, status, code);
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      gForceSessionRefresh = true;
      xSemaphoreGive(gStateMutex);
      emitLog("Scan set aside (422 %s)", code);
      emitStatus("REJECT %s", code);
      return;
    }

    if (status == 422 && strcmp(code, "clock_ahead") == 0)
    {
      emitLog("422 clock_ahead -> resyncing clock");
      esp_sntp_restart();
      pollActiveSession();
      gClockAheadRetries++;
      if (gClockAheadRetries <= 2)
      {
        gNextRetryAtMs = millis() + 2500;
        emitStatus("CLOCK SYNC RETRY");
      }
      else
      {
        quarantineEvent(ev, status, "clock_ahead_unreliable");
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gForceSessionRefresh = true;
        xSemaphoreGive(gStateMutex);
        gClockAheadRetries = 0;
        emitLog("Scan flagged in review queue (unreliable capture clock)");
        emitStatus("FLAG clock_ahead");
      }
      return;
    }

    // Timeout, network error, 429, 5xx, or unexpected transient error: keep exact event & backoff
    uint32_t waitMs = computeBackoffWithJitterMs(gRetryAttempt++, gHttpResp.retryAfterSec);
    gNextRetryAtMs = millis() + waitMs;
    emitLog("POST /scans transient (%d %s), retry in %lums | q=%lu",
            status, code[0] ? code : "net", (unsigned long)waitMs, (unsigned long)gQueuedCount);
  }

  static void processQueuedBatch()
  {
    ScanEvent batch[BATCH_FLUSH_MAX] = {};
    size_t count = peekBatchQueueEvents(batch, BATCH_FLUSH_MAX);
    if (count == 0)
      return;

    char baseUrl[192];
    char token[256];
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    if (!gProvisioned || gTokenInvalid)
    {
      xSemaphoreGive(gStateMutex);
      return;
    }
    strlcpy(baseUrl, gCfg.baseUrl, sizeof(baseUrl));
    strlcpy(token, gCfg.token, sizeof(token));
    xSemaphoreGive(gStateMutex);

    uint32_t qBefore = 0;
    uint32_t revBefore = 0;
    getQueueTelemetryCounts(qBefore, revBefore);
    uint32_t remaining = (qBefore > count) ? (qBefore - (uint32_t)count) : 0;

    size_t pos = 0;
    int n = snprintf(gBatchBody + pos, sizeof(gBatchBody) - pos, "{\"scans\":[");
    if (n <= 0 || (size_t)n >= sizeof(gBatchBody) - pos)
    {
      processSingleQueuedEvent(batch[0], baseUrl, token);
      return;
    }
    pos += (size_t)n;

    for (size_t i = 0; i < count; i++)
    {
      n = snprintf(gBatchBody + pos, sizeof(gBatchBody) - pos,
                   "%s{\"event_id\":\"%s\",\"mssv\":\"%s\",\"scanned_at_ms\":%lld}",
                   (i > 0) ? "," : "",
                   batch[i].eventId, batch[i].mssv, (long long)batch[i].scannedAtMs);
      if (n <= 0 || (size_t)n >= sizeof(gBatchBody) - pos)
      {
        processSingleQueuedEvent(batch[0], baseUrl, token);
        return;
      }
      pos += (size_t)n;
    }

    n = snprintf(gBatchBody + pos, sizeof(gBatchBody) - pos,
                 "],\"pending_after\":%lu,\"review_count\":%lu}",
                 (unsigned long)remaining, (unsigned long)revBefore);
    if (n <= 0 || (size_t)n >= sizeof(gBatchBody) - pos)
    {
      processSingleQueuedEvent(batch[0], baseUrl, token);
      return;
    }

    char url[224];
    snprintf(url, sizeof(url), "%s/scans/batch", baseUrl);

    uint32_t tReqMs = millis();
    int status = performHttpsRequest(url, token, true, gBatchBody, gHttpResp);
    uint32_t reqElapsedMs = millis() - tReqMs;

    if (status == 200)
    {
      cJSON *root = cJSON_Parse(gHttpResp.body);
      cJSON *results = root ? cJSON_GetObjectItemCaseSensitive(root, "results") : nullptr;
      if (!root || !cJSON_IsArray(results))
      {
        if (root)
          cJSON_Delete(root);
        uint32_t waitMs = computeBackoffWithJitterMs(gRetryAttempt++, gHttpResp.retryAfterSec);
        gNextRetryAtMs = millis() + waitMs;
        emitLog("POST /scans/batch 200 unexpected body, retry in %lums", (unsigned long)waitMs);
        return;
      }

      cJSON *srvTimeItem = cJSON_GetObjectItemCaseSensitive(root, "server_time_ms");
      if (cJSON_IsNumber(srvTimeItem))
      {
        int64_t srvMs = (int64_t)llround(srvTimeItem->valuedouble);
        if (srvMs > MIN_VALID_UNIX_MS)
        {
          int64_t localMs = getUtcNowMs();
          if (!gClockSynced || llabs(localMs - srvMs) > 1500)
            setSystemUtcMs(srvMs);
          xSemaphoreTake(gStateMutex, portMAX_DELAY);
          gClockSynced = true;
          xSemaphoreGive(gStateMutex);
        }
      }

      maybeHandleRemoteReviewClear(root);

      bool removeMask[BATCH_FLUSH_MAX] = {};
      bool matchedMask[BATCH_FLUSH_MAX] = {};
      bool clockAheadMask[BATCH_FLUSH_MAX] = {};
      size_t okCount = 0;
      size_t quarantinedCount = 0;
      size_t discardedCount = 0;
      bool needClockResync = false;
      bool hadTransient = false;
      char lastOutcome[24] = {};
      char lastStatus[16] = {};
      char lastCourse[33] = {};
      char lastRejectCode[40] = {};
      int lastRejectHttp = 0;

      size_t arrayIdx = 0;
      cJSON *item = nullptr;
      cJSON_ArrayForEach(item, results)
      {
        if (!cJSON_IsObject(item))
        {
          arrayIdx++;
          continue;
        }

        cJSON *evIdItem = cJSON_GetObjectItemCaseSensitive(item, "event_id");
        const char *evId = (cJSON_IsString(evIdItem) && evIdItem->valuestring) ? evIdItem->valuestring : "";

        size_t idx = count;
        if (evId[0] != '\0')
        {
          for (size_t k = 0; k < count; k++)
          {
            if (!matchedMask[k] && strcmp(batch[k].eventId, evId) == 0)
            {
              idx = k;
              break;
            }
          }
        }
        else if (arrayIdx < count && !matchedMask[arrayIdx])
        {
          idx = arrayIdx;
        }
        arrayIdx++;

        if (idx >= count)
          continue;
        matchedMask[idx] = true;

        cJSON *httpItem = cJSON_GetObjectItemCaseSensitive(item, "http_status");
        int itemHttp = cJSON_IsNumber(httpItem) ? (int)llround(httpItem->valuedouble) : 0;

        if (itemHttp == 200)
        {
          char outcome[24] = {};
          char attStatus[16] = {};
          char courseCode[33] = {};
          cJSON *o = cJSON_GetObjectItemCaseSensitive(item, "outcome");
          cJSON *s = cJSON_GetObjectItemCaseSensitive(item, "status");
          cJSON *cc = cJSON_GetObjectItemCaseSensitive(item, "course_code");
          if (cJSON_IsString(o) && o->valuestring)
            strlcpy(outcome, o->valuestring, sizeof(outcome));
          if (cJSON_IsString(s) && s->valuestring)
            strlcpy(attStatus, s->valuestring, sizeof(attStatus));
          if (cJSON_IsString(cc) && cc->valuestring)
            strlcpy(courseCode, cc->valuestring, sizeof(courseCode));

          if (strcmp(outcome, "recorded") == 0 || strcmp(outcome, "already_recorded") == 0)
          {
            removeMask[idx] = true;
            okCount++;
            strlcpy(lastOutcome, outcome, sizeof(lastOutcome));
            strlcpy(lastStatus, attStatus[0] ? attStatus : "ok", sizeof(lastStatus));
            strlcpy(lastCourse, courseCode, sizeof(lastCourse));
          }
          else
          {
            hadTransient = true;
          }
          continue;
        }

        char itemCode[40] = {};
        cJSON *cItem = cJSON_GetObjectItemCaseSensitive(item, "code");
        if (cJSON_IsString(cItem) && cItem->valuestring)
          strlcpy(itemCode, cItem->valuestring, sizeof(itemCode));

        bool discardNoReview =
            (itemHttp == 409 &&
             (strcmp(itemCode, "no_active_session") == 0 ||
              strcmp(itemCode, "outside_session") == 0)) ||
            (itemHttp == 422 && strcmp(itemCode, "student_not_enrolled") == 0);

        bool quarantineFault =
            !discardNoReview &&
            ((itemHttp == 400 || itemHttp == 403 || itemHttp == 404 ||
              itemHttp == 409 || itemHttp == 413 || itemHttp == 415) ||
             (itemHttp == 422 && strcmp(itemCode, "scan_expired") == 0));

        if (discardNoReview)
        {
          const char *codeStr = itemCode[0] ? itemCode : "rejected";
          removeMask[idx] = true;
          discardedCount++;
          lastRejectHttp = itemHttp;
          strlcpy(lastRejectCode, codeStr, sizeof(lastRejectCode));
          emitLog("Scan rejected (%d %s)", itemHttp, codeStr);
        }
        else if (quarantineFault)
        {
          const char *codeStr = itemCode[0] ? itemCode : "invalid_request";
          appendReviewEvent(batch[idx], itemHttp, codeStr);
          removeMask[idx] = true;
          quarantinedCount++;
          lastRejectHttp = itemHttp;
          strlcpy(lastRejectCode, codeStr, sizeof(lastRejectCode));
          emitLog("Scan set aside (%d %s) -> review queue", itemHttp, codeStr);
        }
        else if (itemHttp == 422 && strcmp(itemCode, "clock_ahead") == 0)
        {
          clockAheadMask[idx] = true;
          needClockResync = true;
        }
        else
        {
          hadTransient = true;
        }
      }
      cJSON_Delete(root);

      for (size_t k = 0; k < count; k++)
      {
        if (!matchedMask[k])
          hadTransient = true;
      }

      bool clockAheadQuarantined = false;
      if (needClockResync)
      {
        gClockAheadRetries++;
        if (gClockAheadRetries > 2)
        {
          for (size_t k = 0; k < count; k++)
          {
            if (clockAheadMask[k])
            {
              appendReviewEvent(batch[k], 422, "clock_ahead_unreliable");
              removeMask[k] = true;
              quarantinedCount++;
            }
          }
          gClockAheadRetries = 0;
          needClockResync = false;
          clockAheadQuarantined = true;
          emitLog("Scan flagged in review queue (unreliable capture clock)");
        }
      }

      removeBatchQueueEvents(removeMask, count);

      uint32_t qAfter = 0;
      uint32_t revAfter = 0;
      getQueueTelemetryCounts(qAfter, revAfter);

      if (okCount > 0)
      {
        if (gLedAckFn)
          gLedAckFn();
        gRetryAttempt = 0;
        if (!needClockResync && !hadTransient)
          gNextRetryAtMs = 0;
        if (!needClockResync)
          gClockAheadRetries = 0;

        if (lastCourse[0] != '\0')
        {
          emitLog("Batch flushed: ok=%u (%s, %s) q=%lu rev=%lu in %lums",
                  (unsigned)okCount, lastStatus[0] ? lastStatus : "ok", lastCourse,
                  (unsigned long)qAfter, (unsigned long)revAfter, (unsigned long)reqElapsedMs);
        }
        else
        {
          emitLog("Batch flushed: ok=%u q=%lu rev=%lu in %lums",
                  (unsigned)okCount,
                  (unsigned long)qAfter, (unsigned long)revAfter, (unsigned long)reqElapsedMs);
        }

        if (count == 1 && okCount == 1)
        {
          if (lastCourse[0] != '\0')
            emitStatus("OK %s (%s %s)", lastOutcome, lastStatus, lastCourse);
          else
            emitStatus("OK %s (%s)", lastOutcome, lastStatus);
        }
        else
        {
          if (lastCourse[0] != '\0')
            emitStatus("OK BATCH %u (%s)", (unsigned)okCount, lastCourse);
          else
            emitStatus("OK BATCH %u", (unsigned)okCount);
        }
      }
      else if (clockAheadQuarantined)
      {
        emitStatus("FLAG clock_ahead");
      }
      else if (quarantinedCount > 0 || discardedCount > 0)
      {
        gRetryAttempt = 0;
        if (lastRejectHttp == 409 && strcmp(lastRejectCode, "no_active_session") == 0)
          emitStatus("NO CLASS IN ROOM");
        else if (lastRejectHttp == 422 && strcmp(lastRejectCode, "student_not_enrolled") == 0)
          emitStatus("NOT ENROLLED");
        else if (lastRejectHttp == 409 && strcmp(lastRejectCode, "outside_session") == 0)
          emitStatus("OUTSIDE SESSION");
        else
          emitStatus("REJECT %s", lastRejectCode[0] ? lastRejectCode : "err");
      }

      if (quarantinedCount > 0 || discardedCount > 0 || qAfter != remaining)
      {
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gForceSessionRefresh = true;
        xSemaphoreGive(gStateMutex);
      }

      if (needClockResync)
      {
        emitLog("422 clock_ahead -> resyncing clock");
        esp_sntp_restart();
        pollActiveSession();
        gNextRetryAtMs = millis() + 2500;
        emitStatus("CLOCK SYNC RETRY");
      }
      else if (hadTransient)
      {
        uint32_t waitMs = computeBackoffWithJitterMs(gRetryAttempt++, gHttpResp.retryAfterSec);
        gNextRetryAtMs = millis() + waitMs;
        emitLog("POST /scans/batch partial transient, retry in %lums | q=%lu",
                (unsigned long)waitMs, (unsigned long)qAfter);
      }
      return;
    }

    char code[40];
    parseErrorCode(gHttpResp.body, code);

    if (status == 401 && strcmp(code, "invalid_token") == 0)
    {
      enterInvalidTokenSetupMode();
      return;
    }

    if (status == 404 && (code[0] == '\0' || strcmp(code, "not_found") == 0))
    {
      emitLog("POST /scans/batch unavailable (404), falling back to single POST /scans");
      processSingleQueuedEvent(batch[0], baseUrl, token);
      return;
    }

    // Timeout, network error, 429, 5xx, or unexpected transient error: keep entire batch & backoff
    uint32_t waitMs = computeBackoffWithJitterMs(gRetryAttempt++, gHttpResp.retryAfterSec);
    gNextRetryAtMs = millis() + waitMs;
    emitLog("POST /scans/batch transient (%d %s), retry in %lums | q=%lu",
            status, code[0] ? code : "net", (unsigned long)waitMs, (unsigned long)qBefore);
  }

  static void lopqrNetTask(void *pvParameters)
  {
    (void)pvParameters;
    bool wasConnected = false;
    uint32_t lastWifiAttemptMs = 0;
    uint32_t lastSessionPollMs = 0;

    while (true)
    {
      uint32_t nowMs = millis();

      // 1. Setup Mode 120s auto-timeout (only for manual SETUP when already provisioned)
      bool timedOut = false;
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      if (gSetupMode && !gSetupAuto && (nowMs - gSetupEnteredMs >= SETUP_TIMEOUT_MS))
      {
        gSetupMode = false;
        timedOut = true;
      }
      xSemaphoreGive(gStateMutex);
      if (timedOut)
      {
        emitLog("Setup mode timed out (120s)");
        emitStatus("SETUP TIMEOUT");
      }

      // 2. Always persist newly captured scan events to flash BEFORE acknowledging
      ScanEvent newEv;
      while (xQueueReceive(gCaptureQueue, &newEv, 0) == pdTRUE)
      {
        if (persistScanToQueue(newEv))
        {
          if (gLedAckFn)
            gLedAckFn();
          emitStatus("QUEUED (%lu)", (unsigned long)gQueuedCount);
          emitLog("Queued attendance event in flash (queue=%lu)", (unsigned long)gQueuedCount);
          refreshLedState(WiFi.status() == WL_CONNECTED);
        }
        else
        {
          xSemaphoreTake(gStateMutex, portMAX_DELAY);
          forgetRecentScan(newEv.mssv);
          xSemaphoreGive(gStateMutex);
          emitStatus("QUEUE FULL!");
          emitLog("ERROR: Flash queue full (%lu), scan dropped", (unsigned long)gQueuedCount);
        }
      }

      // 3. Process pending Setup QR even before Wi-Fi connects (if Setup QR carries SSID/wifipass)
      handlePendingProvision(wasConnected, lastWifiAttemptMs);

      // 4. Wi-Fi connection / SNTP state machine
      bool needReconnect = false;
      bool wifiConfigured = false;
      char ssid[65] = {};
      char pass[65] = {};
      char ntpHost[65] = {};
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      wifiConfigured = gWifiConfigured;
      needReconnect = gWifiReconnectRequested;
      strlcpy(ntpHost, gCfg.ntpServer, sizeof(ntpHost));
      if (needReconnect)
      {
        gWifiReconnectRequested = false;
        strlcpy(ssid, gCfg.wifiSsid, sizeof(ssid));
        strlcpy(pass, gCfg.wifiPass, sizeof(pass));
      }
      xSemaphoreGive(gStateMutex);

      if (needReconnect && wifiConfigured)
      {
        resetHttpClient();
        WiFi.disconnect(true);
        WiFi.mode(WIFI_STA);
        WiFi.setSleep(false);
        WiFi.begin(ssid, pass);
        lastWifiAttemptMs = nowMs;
        wasConnected = false;
        emitLog("Connecting Wi-Fi...");
      }

      wl_status_t wstatus = WiFi.status();
      bool isConnected = (wstatus == WL_CONNECTED);

      if (wifiConfigured && !isConnected && (nowMs - lastWifiAttemptMs >= WIFI_RETRY_INTERVAL_MS))
      {
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        strlcpy(ssid, gCfg.wifiSsid, sizeof(ssid));
        strlcpy(pass, gCfg.wifiPass, sizeof(pass));
        xSemaphoreGive(gStateMutex);
        WiFi.mode(WIFI_STA);
        WiFi.setSleep(false);
        WiFi.begin(ssid, pass);
        lastWifiAttemptMs = nowMs;
      }

      if (isConnected && !wasConnected)
      {
        wasConnected = true;
        emitLog("Wi-Fi connected | IP=%s | RSSI=%d", WiFi.localIP().toString().c_str(), WiFi.RSSI());
        if (!gSntpStarted)
        {
          startSntpSync(ntpHost);
        }
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gForceSessionRefresh = true;
        xSemaphoreGive(gStateMutex);
      }
      else if (!isConnected && wasConnected)
      {
        wasConnected = false;
        resetHttpClient();
        emitLog("Wi-Fi disconnected (offline queue active)");
      }

      if (!gSntpSynced && gSntpStarted && time(nullptr) > 1700000000)
      {
        gSntpSynced = true;
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        gClockSynced = true;
        xSemaphoreGive(gStateMutex);
        emitLog("SNTP clock synced");
      }

      // 5. Online operations
      if (isConnected)
      {
        bool wantPoll = false;
        bool flushReq = false;
        xSemaphoreTake(gStateMutex, portMAX_DELAY);
        if (gFlushRequested)
        {
          gFlushRequested = false;
          flushReq = true;
        }
        if (gProvisioned && !gTokenInvalid &&
            (gForceSessionRefresh || (nowMs - lastSessionPollMs >= SESSION_POLL_INTERVAL_MS)))
        {
          gForceSessionRefresh = false;
          wantPoll = true;
        }
        xSemaphoreGive(gStateMutex);

        if (flushReq)
        {
          gNextRetryAtMs = 0;
          gRetryAttempt = 0;
        }

        if (wantPoll)
        {
          lastSessionPollMs = nowMs;
          pollActiveSession();
        }

        if (gQueuedCount > 0 && nowMs >= gNextRetryAtMs)
        {
          processQueuedBatch();
        }
      }

      refreshLedState(isConnected);
      vTaskDelay(pdMS_TO_TICKS(100));
    }
  }

} // namespace

bool lopqrInit(LopqrLogFn logFn, LopqrStatusFn statusFn, LopqrLedFn ledAckFn,
               LopqrDeviceCfgFn devCfgFn)
{
  mbedtls_platform_set_calloc_free(psramMbedtlsCalloc, psramMbedtlsFree);

  gLogFn = logFn;
  gStatusFn = statusFn;
  gLedAckFn = ledAckFn;
  gDevCfgFn = devCfgFn;

  gCfg.flashDuty = 12;
  gCfg.vflip = -1;
  gCfg.hmirror = -1;
  gCfg.debounceMs = DUPLICATE_DEBOUNCE_MS;

  gStateMutex = xSemaphoreCreateMutex();
  gFsMutex = xSemaphoreCreateMutex();
  gCaptureQueue = xQueueCreate(CAPTURE_QUEUE_DEPTH, sizeof(ScanEvent));
  if (!gStateMutex || !gFsMutex || !gCaptureQueue)
    return false;

  if (!LittleFS.begin(true))
  {
    emitLog("LittleFS mount failed!");
    return false;
  }

  xSemaphoreTake(gFsMutex, portMAX_DELAY);
  gQueuedCount = countFileLinesLocked(QUEUE_PATH);
  gReviewCount = countFileLinesLocked(REVIEW_PATH);
  xSemaphoreGive(gFsMutex);

  Preferences prefs;
  if (prefs.begin(NVS_NAMESPACE, true))
  {
    String ssid = prefs.getString("wifi_ssid", "");
    String pass = prefs.getString("wifi_pass", "");
    String origin = prefs.getString("origin", DEFAULT_ALLOWED_ORIGIN);
    String baseUrl = prefs.getString("base_url", "");
    String roomId = prefs.getString("room_id", "");
    String roomLabel = prefs.getString("room_label", "");
    String token = prefs.getString("token", "");
    String ntp = prefs.getString("ntp", "");
    gCfg.flashDuty = prefs.getUChar("flash", 12);
    gCfg.vflip = prefs.getChar("vflip", -1);
    gCfg.hmirror = prefs.getChar("hmirror", -1);
    uint32_t cd = prefs.getUInt("cd_ms", DUPLICATE_DEBOUNCE_MS);
    if (cd < 500 || cd > 30000)
      cd = DUPLICATE_DEBOUNCE_MS;
    gCfg.debounceMs = cd;
    gCfg.lastReviewClearMs = prefs.getLong64("rev_clr_ms", 0);
    prefs.end();

    strlcpy(gCfg.wifiSsid, ssid.c_str(), sizeof(gCfg.wifiSsid));
    strlcpy(gCfg.wifiPass, pass.c_str(), sizeof(gCfg.wifiPass));
    if (hasValidOriginSyntax(origin.c_str()))
      strlcpy(gCfg.allowedOrigin, origin.c_str(), sizeof(gCfg.allowedOrigin));
    else
      strlcpy(gCfg.allowedOrigin, DEFAULT_ALLOWED_ORIGIN, sizeof(gCfg.allowedOrigin));

    strlcpy(gCfg.baseUrl, baseUrl.c_str(), sizeof(gCfg.baseUrl));
    strlcpy(gCfg.roomId, roomId.c_str(), sizeof(gCfg.roomId));
    strlcpy(gCfg.roomLabel, roomLabel.c_str(), sizeof(gCfg.roomLabel));
    strlcpy(gCfg.token, token.c_str(), sizeof(gCfg.token));
    if (hasValidNtpHost(ntp.c_str()))
      strlcpy(gCfg.ntpServer, ntp.c_str(), sizeof(gCfg.ntpServer));

    gWifiConfigured = (gCfg.wifiSsid[0] != '\0');
    gWifiReconnectRequested = gWifiConfigured;
    gProvisioned = (gCfg.baseUrl[0] != '\0' && gCfg.roomId[0] != '\0' && gCfg.token[0] != '\0');
  }
  else
  {
    strlcpy(gCfg.allowedOrigin, DEFAULT_ALLOWED_ORIGIN, sizeof(gCfg.allowedOrigin));
  }

  if (!gProvisioned)
  {
    gSetupMode = true;
    gSetupAuto = true;
    gSetupEnteredMs = millis();
  }

  emitLog("LopQR init | WiFi=%s | Prov=%s | Queue=%lu | Review=%lu",
          gWifiConfigured ? "configured" : "none",
          gProvisioned ? (gCfg.roomLabel[0] ? gCfg.roomLabel : "yes") : "none",
          (unsigned long)gQueuedCount, (unsigned long)gReviewCount);
  if (gSetupMode)
  {
    emitLog("Unprovisioned -> auto-entering SETUP mode (scan room Setup QR)");
    emitStatus("SETUP MODE: SCAN ROOM QR");
  }
  refreshLedState(false);
  return true;
}

LopqrLedState lopqrGetLedState()
{
  return (LopqrLedState)gLedState;
}

uint8_t lopqrGetFlashDuty()
{
  if (!gStateMutex)
    return 12;
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  uint8_t d = gCfg.flashDuty;
  xSemaphoreGive(gStateMutex);
  return d;
}

int8_t lopqrGetVflip()
{
  if (!gStateMutex)
    return -1;
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  int8_t v = gCfg.vflip;
  xSemaphoreGive(gStateMutex);
  return v;
}

int8_t lopqrGetHmirror()
{
  if (!gStateMutex)
    return -1;
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  int8_t h = gCfg.hmirror;
  xSemaphoreGive(gStateMutex);
  return h;
}

void lopqrStartTask()
{
  if (!gNetTaskHandle)
  {
    xTaskCreatePinnedToCore(lopqrNetTask, "lopqrNet", 10240, nullptr, 1, &gNetTaskHandle, 0);
  }
}

void lopqrSetSetupMode(bool enable)
{
  if (!gStateMutex)
    return;
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  gSetupMode = enable;
  gSetupAuto = false;
  gSetupRequireSameRoom = false;
  if (enable)
  {
    gSetupEnteredMs = millis();
    gHasPendingSetup = false;
  }
  xSemaphoreGive(gStateMutex);

  emitLog("Setup mode %s", enable ? "ENABLED (scan instructor QR within 120s)" : "DISABLED");
  emitStatus("%s", enable ? "SETUP MODE: SCAN ROOM QR" : "SETUP CANCELLED");
  refreshLedState(WiFi.status() == WL_CONNECTED);
}

bool lopqrIsSetupMode()
{
  if (!gStateMutex)
    return false;
  bool active = false;
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  active = gSetupMode;
  xSemaphoreGive(gStateMutex);
  return active;
}

void lopqrOnQrDecoded(const char *rawText, size_t rawLen)
{
  if (!gStateMutex || !rawText || rawLen == 0)
    return;

  bool setupMode = false;
  bool setupBusy = false;
  bool requireSameRoom = false;
  bool wifiConfigured = false;
  char allowedOrigin[128] = {};
  char currentRoomId[65] = {};
  bool provisioned = false;
  bool tokenInvalid = false;
  bool clockSynced = false;

  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  setupMode = gSetupMode;
  setupBusy = gSetupInProgress || gHasPendingSetup;
  requireSameRoom = gSetupRequireSameRoom;
  wifiConfigured = gWifiConfigured;
  strlcpy(allowedOrigin, gCfg.allowedOrigin, sizeof(allowedOrigin));
  strlcpy(currentRoomId, gCfg.roomId, sizeof(currentRoomId));
  provisioned = gProvisioned;
  tokenInvalid = gTokenInvalid;
  clockSynced = gClockSynced;
  xSemaphoreGive(gStateMutex);

  if (setupMode)
  {
    if (setupBusy)
      return;

    SetupCandidate cand = {};
    if (!parseSetupQr(rawText, rawLen, allowedOrigin, cand))
    {
      emitLog("Setup QR rejected (invalid format or disallowed origin)");
      emitStatus("SETUP QR INVALID");
      return;
    }

    if (!cand.isClaimCode && requireSameRoom && currentRoomId[0] != '\0' && strcmp(cand.roomId, currentRoomId) != 0)
    {
      emitLog("Setup QR room_id mismatch while queued scans exist (scan same room QR or run CLEAR:PROV)");
      emitStatus("WRONG ROOM QR");
      return;
    }

    if (WiFi.status() != WL_CONNECTED && !cand.hasWifi && !wifiConfigured)
    {
      emitLog("Setup QR has no Wi-Fi and no Wi-Fi is saved (press [w] or include SSID/wifipass)");
      emitStatus("WIFI NEEDED FOR SETUP");
      return;
    }

    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    gPendingSetup = cand;
    gHasPendingSetup = true;
    xSemaphoreGive(gStateMutex);
    refreshLedState(WiFi.status() == WL_CONNECTED);
    emitLog("Setup QR accepted (%s), %s...",
            cand.hasWifi ? "with Wi-Fi" : "saved Wi-Fi",
            cand.isClaimCode ? "claiming via POST /claim" : "verifying with GET /session");
    emitStatus(cand.isClaimCode ? "CLAIMING ROOM..." : "VERIFYING ROOM...");
    return;
  }

  // Normal student scanning mode
  char mssv[33] = {};
  if (!extractMssv(rawText, rawLen, mssv))
    return;

  if (!provisioned)
  {
    emitStatus("NOT PROVISIONED (SEND SETUP)");
    return;
  }
  if (tokenInvalid)
  {
    emitStatus("TOKEN INVALID (SEND SETUP)");
    return;
  }

  int64_t nowUtcMs = getUtcNowMs();
  if (!clockSynced || nowUtcMs < MIN_VALID_UNIX_MS)
  {
    emitStatus("UNAVAILABLE (CLOCK NOT SYNCED)");
    return;
  }

  uint32_t nowTick = millis();
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  if (isDuplicateRecentScan(mssv, nowTick))
  {
    xSemaphoreGive(gStateMutex);
    return;
  }
  recordRecentScan(mssv, nowTick);
  xSemaphoreGive(gStateMutex);

  ScanEvent ev = {};
  generateUuidV4(ev.eventId);
  strlcpy(ev.mssv, mssv, sizeof(ev.mssv));
  ev.scannedAtMs = nowUtcMs;

  if (xQueueSend(gCaptureQueue, &ev, 0) != pdTRUE)
  {
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    forgetRecentScan(ev.mssv);
    xSemaphoreGive(gStateMutex);
    emitStatus("BUSY - RETRY SCAN");
  }
}

void lopqrSetWifi(const char *ssid, const char *pass)
{
  if (!gStateMutex)
    return;
  if (!ssid || ssid[0] == '\0')
  {
    emitLog("Wi-Fi SSID cannot be empty");
    return;
  }
  if (strlen(ssid) >= sizeof(gCfg.wifiSsid) || (pass && strlen(pass) >= sizeof(gCfg.wifiPass)))
  {
    emitLog("Wi-Fi credentials too long");
    return;
  }

  Preferences prefs;
  if (prefs.begin(NVS_NAMESPACE, false))
  {
    prefs.putString("wifi_ssid", ssid);
    prefs.putString("wifi_pass", pass ? pass : "");
    prefs.end();
  }

  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  strlcpy(gCfg.wifiSsid, ssid, sizeof(gCfg.wifiSsid));
  strlcpy(gCfg.wifiPass, pass ? pass : "", sizeof(gCfg.wifiPass));
  gWifiConfigured = true;
  gWifiReconnectRequested = true;
  xSemaphoreGive(gStateMutex);

  emitLog("Wi-Fi credentials saved to NVS (reconnect queued)");
}

void lopqrSetAllowedOrigin(const char *origin)
{
  if (!gStateMutex)
    return;
  const char *nextOrigin = (origin && origin[0] != '\0') ? origin : DEFAULT_ALLOWED_ORIGIN;
  if (!hasValidOriginSyntax(nextOrigin) || strlen(nextOrigin) >= sizeof(gCfg.allowedOrigin))
  {
    emitLog("Invalid origin (must be https://host[:port] with no path)");
    return;
  }

  Preferences prefs;
  if (prefs.begin(NVS_NAMESPACE, false))
  {
    prefs.putString("origin", nextOrigin);
    prefs.end();
  }

  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  strlcpy(gCfg.allowedOrigin, nextOrigin, sizeof(gCfg.allowedOrigin));
  xSemaphoreGive(gStateMutex);

  emitLog("Allowed origin set to %s", nextOrigin);
}

void lopqrClearProvisioning()
{
  if (!gStateMutex)
    return;
  Preferences prefs;
  if (prefs.begin(NVS_NAMESPACE, false))
  {
    prefs.remove("base_url");
    prefs.remove("room_id");
    prefs.remove("room_label");
    prefs.remove("token");
    prefs.end();
  }

  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  gCfg.baseUrl[0] = '\0';
  gCfg.roomId[0] = '\0';
  gCfg.roomLabel[0] = '\0';
  gCfg.token[0] = '\0';
  gSession = {};
  gProvisioned = false;
  gTokenInvalid = false;
  gHasPendingSetup = false;
  gSetupMode = true;
  gSetupAuto = true;
  gSetupRequireSameRoom = false;
  gSetupEnteredMs = millis();
  xSemaphoreGive(gStateMutex);

  emitLog("Room provisioning cleared -> entering SETUP mode");
  emitStatus("SETUP MODE: SCAN ROOM QR");
  refreshLedState(WiFi.status() == WL_CONNECTED);
}

void lopqrClearReviewQueue()
{
  if (!gFsMutex)
    return;
  xSemaphoreTake(gFsMutex, portMAX_DELAY);
  LittleFS.remove(REVIEW_PATH);
  gReviewCount = 0;
  xSemaphoreGive(gFsMutex);
  if (gStateMutex)
  {
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    gForceSessionRefresh = true;
    xSemaphoreGive(gStateMutex);
  }
  emitLog("Review queue cleared");
}

void lopqrDumpReviewQueue()
{
  if (!gFsMutex)
    return;
  xSemaphoreTake(gFsMutex, portMAX_DELAY);
  if (!LittleFS.exists(REVIEW_PATH))
  {
    xSemaphoreGive(gFsMutex);
    emitLog("Review queue is empty");
    return;
  }
  File f = LittleFS.open(REVIEW_PATH, "r");
  if (!f)
  {
    xSemaphoreGive(gFsMutex);
    emitLog("Failed to open /review.jsonl");
    return;
  }
  uint32_t idx = 0;
  while (f.available())
  {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line.length() == 0)
      continue;
    idx++;
    emitLog("REVIEW[%lu]: %s", (unsigned long)idx, line.c_str());
  }
  f.close();
  xSemaphoreGive(gFsMutex);
  if (idx == 0)
    emitLog("Review queue is empty");
}

void lopqrRequestFlush()
{
  if (!gStateMutex || !gFsMutex)
    return;
  uint32_t qCount = 0;
  uint32_t revCount = 0;
  getQueueTelemetryCounts(qCount, revCount);

  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  gFlushRequested = true;
  gForceSessionRefresh = true;
  xSemaphoreGive(gStateMutex);

  emitLog("Manual queue flush requested (Q=%lu, Rev=%lu)",
          (unsigned long)qCount, (unsigned long)revCount);
}

void lopqrLogStatus()
{
  if (!gStateMutex)
    return;
  bool wifiUp = (WiFi.status() == WL_CONNECTED);
  int rssi = wifiUp ? WiFi.RSSI() : 0;

  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  bool prov = gProvisioned;
  bool tokBad = gTokenInvalid;
  bool clk = gClockSynced;
  bool setup = gSetupMode;
  char room[65];
  strlcpy(room, gCfg.roomLabel[0] ? gCfg.roomLabel : (gCfg.roomId[0] ? gCfg.roomId : "none"), sizeof(room));
  SessionInfo sess = gSession;
  xSemaphoreGive(gStateMutex);

  emitLog("STATUS | WiFi=%s(%ddBm) | Clock=%s | Room=%s | Prov=%s | Sess=%s(%s) | Q=%lu | Rev=%lu | Setup=%s | intFree=%u maxBlk=%u",
          wifiUp ? "UP" : "DOWN", rssi,
          clk ? (gSntpSynced ? "SNTP+SRV" : "SRV") : "UNSYNCED",
          room,
          prov ? (tokBad ? "INVALID_TOKEN" : "OK") : "NONE",
          sess.hasSession ? (sess.courseCode[0] ? sess.courseCode : "active") : "none",
          sess.hasSession ? (sess.state[0] ? sess.state : "open") : "-",
          (unsigned long)gQueuedCount,
          (unsigned long)gReviewCount,
          setup ? "ON" : "OFF",
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}
