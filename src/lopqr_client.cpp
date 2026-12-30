#include "lopqr_client.h"
#include "scan_pipeline.h"
#include "queue_file.h"
#include "esp_partition.h"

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
  constexpr const char *QUEUE_PATH = "/littlefs/queue.jsonl";
  constexpr const char *QUEUE_TMP_PATH = "/littlefs/queue.tmp";
  constexpr const char *REVIEW_PATH = "/littlefs/review.jsonl";

  constexpr uint32_t SETUP_TIMEOUT_MS = 120000;
  constexpr uint32_t SESSION_POLL_INTERVAL_MS = 5000;
  constexpr uint32_t WIFI_RETRY_INTERVAL_MS = 10000;
  constexpr uint32_t DUPLICATE_DEBOUNCE_MS = 3000;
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
  static bool gProvisioned = false;
  static bool gTokenInvalid = false;
  static bool gStorageFault = false;
  static bool gClockSynced = false;
  static bool gSntpStarted = false;
  static bool gSntpSynced = false;
  static bool gSetupMode = false;
  static bool gSetupAuto = false;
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
    if (gStorageFault)
    {
      next = LOPQR_LED_STORAGE_FAULT;
    }
    else if (setupBusy)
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

  static PresentationFilter presentations;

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

  static bool mountQueueStorage()
  {
    if (LittleFS.begin(false)) return true;
    // Only format factory-erased storage, never a failed mount with data.
    const auto *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "spiffs");
    if (!part) return false;
    uint8_t block[512];
    for (size_t pos = 0; pos < part->size; pos += sizeof(block))
    {
      if (esp_partition_read(part, pos, block, sizeof(block)) != ESP_OK) return false;
      for (uint8_t byte : block)
        if (byte != 0xff) return false;
    }
    return LittleFS.begin(true);
  }

  static bool appendJsonLineLocked(const char *path, const char *line)
  {
    FILE *f = fopen(path, "a");
    if (!f) return false;
    bool ok = fprintf(f, "%s\n", line) == (int)strlen(line) + 1;
    return fclose(f) == 0 && ok;
  }

  static int formatScan(char *out, size_t capacity, const ScanEvent &ev)
  {
    return snprintf(out, capacity, "{\"event_id\":\"%s\",\"mssv\":\"%s\",\"scanned_at_ms\":%lld}",
                    ev.eventId, ev.mssv, (long long)ev.scannedAtMs);
  }

  static bool persistScanToQueue(const ScanEvent &ev)
  {
    char line[256];
    int n = formatScan(line, sizeof(line), ev);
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
    queuedOut = gQueuedCount + uxQueueMessagesWaiting(gCaptureQueue);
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
    xSemaphoreTake(gFsMutex, portMAX_DELAY);
    bool ok = compactQueue(QUEUE_PATH, QUEUE_TMP_PATH, removeMask, count, gQueuedCount);
    xSemaphoreGive(gFsMutex);
    return ok;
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
      FILE *f = fopen(QUEUE_PATH, "r");
      if (!f)
      {
        xSemaphoreGive(gFsMutex);
        return 0;
      }

      char line[256];
      while (count < maxCount && fgets(line, sizeof(line), f))
      {
        if (!strchr(line, '\n') && !feof(f)) break;
        if (!line[strspn(line, " \t\r\n")]) continue;
        if (!parseQueueLine(line, out[count]))
        {
          firstLineCorrupt = count == 0;
          break;
        }
        ++count;
      }
      const bool readFailed = ferror(f);
      fclose(f);
      xSemaphoreGive(gFsMutex);

      if (readFailed) return 0;
      if (firstLineCorrupt)
      {
        bool dropFirst[1] = {true};
        if (!removeBatchQueueEvents(dropFirst, 1)) return 0;
        emitLog("Dropped corrupt line from /queue.jsonl");
        continue;
      }
      return count;
    }
  }

  static bool appendReviewEvent(const ScanEvent &ev, int httpStatus, const char *errCode)
  {
    char line[256];
    int n = snprintf(line, sizeof(line),
             "{\"event_id\":\"%.36s\",\"mssv\":\"%.32s\",\"scanned_at_ms\":%lld,\"http\":%d,\"code\":\"%.40s\"}",
             ev.eventId, ev.mssv, (long long)ev.scannedAtMs,
             httpStatus, errCode ? errCode : "unknown");
    if (n <= 0 || n >= (int)sizeof(line)) return false;

    xSemaphoreTake(gFsMutex, portMAX_DELAY);
    bool ok = gReviewCount < MAX_REVIEW_ITEMS && appendJsonLineLocked(REVIEW_PATH, line);
    if (ok) ++gReviewCount;
    xSemaphoreGive(gFsMutex);
    return ok;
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

    if (clrMs <= gCfg.lastReviewClearMs || !lopqrClearReviewQueue()) return;
    gCfg.lastReviewClearMs = clrMs;
    Preferences prefs;
    if (prefs.begin(NVS_NAMESPACE, false))
    {
      prefs.putLong64("rev_clr_ms", clrMs);
      prefs.end();
    }
  }

  static void applyServerClock(cJSON *root)
  {
    cJSON *srvTimeItem = cJSON_GetObjectItemCaseSensitive(root, "server_time_ms");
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
  }

  static bool applySessionJson(const char *body, const char *expectedRoomId, char roomLabelOut[65])
  {
    cJSON *root = cJSON_Parse(body);
    if (!root)
      return false;

    cJSON *roomObj = cJSON_GetObjectItemCaseSensitive(root, "room");
    cJSON *roomIdItem = roomObj ? cJSON_GetObjectItemCaseSensitive(roomObj, "id") : nullptr;
    cJSON *roomLabelItem = roomObj ? cJSON_GetObjectItemCaseSensitive(roomObj, "label") : nullptr;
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

    applyServerClock(root);
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    if (roomLabelOut && roomLabelOut[0] != '\0')
      strlcpy(gCfg.roomLabel, roomLabelOut, sizeof(gCfg.roomLabel));
    xSemaphoreGive(gStateMutex);

    maybeHandleRemoteReviewClear(root);
    cJSON_Delete(root);
    return true;
  }

  static bool saveProvisionToNvs(const ProvisionConfig &cfg)
  {
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false))
      return false;
    prefs.putString("wifi_ssid", cfg.wifiSsid);
    prefs.putString("wifi_pass", cfg.wifiPass);
    bool stored = prefs.putString("base_url", cfg.baseUrl) &&
                  prefs.putString("room_id", cfg.roomId) &&
                  prefs.putString("token", cfg.token);
    prefs.putString("room_label", cfg.roomLabel);
    prefs.putString("ntp", cfg.ntpServer);
    prefs.putUChar("flash", cfg.flashDuty);
    prefs.putChar("vflip", cfg.vflip);
    prefs.putChar("hmirror", cfg.hmirror);
    prefs.putUInt("cd_ms", cfg.debounceMs);
    prefs.end();
    return stored;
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
    uint32_t minimum = retryAfterSec > 0 ? (uint32_t)min(retryAfterSec, 120) * 1000U : 500U;
    int32_t quarter = (int32_t)(baseMs / 4U);
    int32_t jitter = (quarter > 0) ? (int32_t)(esp_random() % (uint32_t)(quarter * 2 + 1)) - quarter : 0;
    int32_t total = (int32_t)baseMs + jitter;
    return max(minimum, (uint32_t)total);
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
    // Core 0 is the sole pending-file writer. A setup QR stops new captures.
    requireSameRoom = gQueuedCount > 0 || uxQueueMessagesWaiting(gCaptureQueue) > 0;
    if (!queueAllowsSetup(requireSameRoom, gCfg.baseUrl, gCfg.roomId, cand.baseUrl,
                          cand.isClaimCode ? "" : cand.roomId))
    {
      gSetupInProgress = false;
      xSemaphoreGive(gStateMutex);
      emitStatus("PENDING SCANS REQUIRE ORIGINAL ROOM AND SERVER");
      return;
    }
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
    // Persist ownership before admitting any captures for this room.
    if (!saveProvisionToNvs(gCfg))
    {
      gProvisioned = false;
      gSetupInProgress = false;
      xSemaphoreGive(gStateMutex);
      emitStatus("PROVISION STORAGE FAILED");
      return;
    }
    gProvisioned = true;
    gTokenInvalid = false;
    gSetupMode = false;
    gSetupAuto = false;
    gSetupInProgress = false;
    gRetryAttempt = 0;
    gNextRetryAtMs = 0;
    ProvisionConfig copy = gCfg;
    xSemaphoreGive(gStateMutex);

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
    if (status == 401)
    {
      enterInvalidTokenSetupMode();
    }
    else
    {
      emitLog("GET /session failed: HTTP %d (%s)", status, code[0] ? code : "net");
    }
    return false;
  }

  static void retryUpload(int status)
  {
    uint32_t delayMs = computeBackoffWithJitterMs(gRetryAttempt++, gHttpResp.retryAfterSec);
    gNextRetryAtMs = millis() + delayMs;
    emitLog("POST /scans unresolved (HTTP %d), retry in %lums", status, (unsigned long)delayMs);
  }

  static const char *jsonString(cJSON *object, const char *name)
  {
    cJSON *field = cJSON_GetObjectItemCaseSensitive(object, name);
    return cJSON_IsString(field) && field->valuestring ? field->valuestring : "";
  }

  static void processQueuedBatch()
  {
    char url[224], token[256];
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    if (!gProvisioned || gTokenInvalid)
    {
      xSemaphoreGive(gStateMutex);
      return;
    }
    snprintf(url, sizeof(url), "%s/scans", gCfg.baseUrl);
    strlcpy(token, gCfg.token, sizeof(token));
    xSemaphoreGive(gStateMutex);

    ScanEvent batch[BATCH_FLUSH_MAX] = {};
    size_t count = peekBatchQueueEvents(batch, BATCH_FLUSH_MAX);
    if (!count) return;

    size_t pos = strlcpy(gBatchBody, "{\"scans\":[", sizeof(gBatchBody));
    for (size_t i = 0; i < count; ++i)
    {
      if (i) gBatchBody[pos++] = ',';
      int n = formatScan(gBatchBody + pos, sizeof(gBatchBody) - pos, batch[i]);
      if (n <= 0 || (size_t)n + 3 > sizeof(gBatchBody) - pos)
      {
        emitStatus("SCAN SERIALIZATION FAILED");
        gHttpResp.retryAfterSec = -1;
        retryUpload(0);
        return;
      }
      pos += n;
    }
    strcpy(gBatchBody + pos, "]}");

    int status = performHttpsRequest(url, token, true, gBatchBody, gHttpResp);
    if (status == 401)
    {
      enterInvalidTokenSetupMode();
      return;
    }
    cJSON *root = status == 200 && !gHttpResp.truncated ? cJSON_Parse(gHttpResp.body) : nullptr;
    cJSON *results = root ? cJSON_GetObjectItemCaseSensitive(root, "results") : nullptr;
    if (!cJSON_IsArray(results))
    {
      cJSON_Delete(root);
      retryUpload(status);
      return;
    }
    applyServerClock(root);
    maybeHandleRemoteReviewClear(root);

    // Retry budgets follow retained events when the queue is compacted.
    static uint8_t clockAttempts[BATCH_FLUSH_MAX] = {};
    uint8_t remainingAttempts[BATCH_FLUSH_MAX] = {};
    bool removeMask[BATCH_FLUSH_MAX] = {};
    bool resync = false;
    size_t retained = 0, accepted = 0, reviewed = 0, rejected = 0;
    for (size_t i = 0; i < count; ++i)
    {
      // Never delete by position. Missing or ambiguous acknowledgments retry.
      cJSON *result = nullptr, *item = nullptr;
      cJSON_ArrayForEach(item, results)
      {
        if (strcmp(jsonString(item, "event_id"), batch[i].eventId)) continue;
        if (result) { result = nullptr; break; }
        result = item;
      }
      cJSON *http = result ? cJSON_GetObjectItemCaseSensitive(result, "http_status") : nullptr;
      int code = cJSON_IsNumber(http) ? http->valueint : 0;
      const char *value = result ? jsonString(result, code == 200 ? "outcome" : "code") : "";
      switch (classifyScan(code, value))
      {
      case ScanAction::Complete:
        ++accepted;
        removeMask[i] = true;
        if (count == 1)
          emitStatus("OK %s (%s %s)", value, jsonString(result, "status"), jsonString(result, "course_code"));
        break;
      case ScanAction::Reject:
        ++rejected;
        removeMask[i] = true;
        emitStatus("REJECT %s", value);
        break;
      case ScanAction::SyncClock:
        if (clockAttempts[i] < 2)
        {
          ++clockAttempts[i];
          resync = true;
          break;
        }
        value = "clock_ahead_unreliable";
        // fall through
      case ScanAction::Review:
        if (appendReviewEvent(batch[i], code, value))
        {
          ++reviewed;
          removeMask[i] = true;
          emitStatus("REVIEW %s", value);
        }
        else emitStatus("REVIEW STORAGE FULL OR UNAVAILABLE");
        break;
      case ScanAction::Retry:
        break;
      }
      if (!removeMask[i]) remainingAttempts[retained++] = clockAttempts[i];
    }
    cJSON_Delete(root);

    if (retained != count && !removeBatchQueueEvents(removeMask, count))
    {
      emitStatus("QUEUE UPDATE FAILED");
      retryUpload(status);
      return;
    }
    memcpy(clockAttempts, remainingAttempts, sizeof(clockAttempts));
    if (accepted && gLedAckFn) gLedAckFn();
    if (count > 1)
      emitStatus("BATCH OK %u REJECT %u REVIEW %u RETRY %u", (unsigned)accepted,
                 (unsigned)rejected, (unsigned)reviewed, (unsigned)retained);

    if (!gQueuedCount || reviewed || resync)
    {
      xSemaphoreTake(gStateMutex, portMAX_DELAY);
      gForceSessionRefresh = true;
      xSemaphoreGive(gStateMutex);
    }
    if (resync)
    {
      esp_sntp_restart();
      gNextRetryAtMs = millis() + 2500;
    }
    else if (retained)
      retryUpload(status);
    else
      gRetryAttempt = gNextRetryAtMs = 0;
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
          presentations.forget(newEv.mssv);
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

        if (gQueuedCount > 0 && (!gNextRetryAtMs || (int32_t)(millis() - gNextRetryAtMs) >= 0))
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

  if (!mountQueueStorage())
  {
    gStorageFault = true;
    gLedState = (uint8_t)LOPQR_LED_STORAGE_FAULT;
    emitLog("LittleFS mount failed! Send FORMAT:STORAGE CONFIRM to format, or REBOOT.");
    emitStatus("STORAGE FAULT");
    return false;
  }

  remove(QUEUE_TMP_PATH);
  if (!countQueue(QUEUE_PATH, gQueuedCount) || !countQueue(REVIEW_PATH, gReviewCount))
  {
    gStorageFault = true;
    gLedState = (uint8_t)LOPQR_LED_STORAGE_FAULT;
    emitLog("Cannot read the pending or review queue! Send FORMAT:STORAGE CONFIRM to format, or REBOOT.");
    emitStatus("QUEUE READ FAULT");
    return false;
  }
  gStorageFault = false;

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

void lopqrFinishFrame()
{
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  presentations.finishFrame(millis(), gCfg.debounceMs);
  xSemaphoreGive(gStateMutex);
}

void lopqrOnQrDecoded(const char *rawText, size_t rawLen)
{
  if (!gStateMutex || !rawText || rawLen == 0)
    return;

  bool setupMode = false;
  bool setupBusy = false;
  bool wifiConfigured = false;
  char allowedOrigin[128] = {};
  bool provisioned = false;
  bool tokenInvalid = false;
  bool clockSynced = false;

  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  setupMode = gSetupMode;
  setupBusy = gSetupInProgress || gHasPendingSetup;
  wifiConfigured = gWifiConfigured;
  strlcpy(allowedOrigin, gCfg.allowedOrigin, sizeof(allowedOrigin));
  provisioned = gProvisioned;
  tokenInvalid = gTokenInvalid;
  clockSynced = gClockSynced;
  xSemaphoreGive(gStateMutex);

  if (setupBusy) return;
  if (setupMode)
  {
    SetupCandidate cand = {};
    if (!parseSetupQr(rawText, rawLen, allowedOrigin, cand))
    {
      emitLog("Setup QR rejected (invalid format or disallowed origin)");
      emitStatus("SETUP QR INVALID");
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
  if (!presentations.accept(mssv, nowTick, gCfg.debounceMs))
  {
    xSemaphoreGive(gStateMutex);
    return;
  }
  xSemaphoreGive(gStateMutex);

  ScanEvent ev = {};
  generateUuidV4(ev.eventId);
  strlcpy(ev.mssv, mssv, sizeof(ev.mssv));
  ev.scannedAtMs = nowUtcMs;

  if (xQueueSend(gCaptureQueue, &ev, 0) != pdTRUE)
  {
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    presentations.forget(ev.mssv);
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
  if (!gStateMutex || !gFsMutex)
    return;

  uint32_t pending = 0;
  uint32_t rev = 0;
  getQueueTelemetryCounts(pending, rev);
  const bool keepOwner = pending > 0;

  Preferences prefs;
  if (prefs.begin(NVS_NAMESPACE, false))
  {
    // Preserve the pending queue owner across token clearing when scans remain.
    if (!keepOwner)
    {
      prefs.remove("base_url");
      prefs.remove("room_id");
    }
    prefs.remove("room_label");
    prefs.remove("token");
    prefs.end();
  }

  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  if (!keepOwner)
  {
    gCfg.baseUrl[0] = '\0';
    gCfg.roomId[0] = '\0';
  }
  gCfg.roomLabel[0] = '\0';
  gCfg.token[0] = '\0';
  gProvisioned = false;
  gTokenInvalid = false;
  gHasPendingSetup = false;
  gSetupMode = true;
  gSetupAuto = true;
  gSetupEnteredMs = millis();
  xSemaphoreGive(gStateMutex);

  if (keepOwner)
  {
    emitLog("Token cleared (%lu pending scans remain locked to original room/server; drain or run CLEAR:QUEUE CONFIRM)",
            (unsigned long)pending);
  }
  else
  {
    emitLog("Room provisioning cleared -> entering SETUP mode");
  }
  emitStatus("SETUP MODE: SCAN ROOM QR");
  refreshLedState(WiFi.status() == WL_CONNECTED);
}

bool lopqrClearPendingQueue()
{
  if (gStorageFault || !gFsMutex || !gStateMutex || !gCaptureQueue)
    return false;

  ScanEvent discarded = {};
  while (xQueueReceive(gCaptureQueue, &discarded, 0) == pdTRUE) {}

  xSemaphoreTake(gFsMutex, portMAX_DELAY);
  const bool qRemoved = remove(QUEUE_PATH) == 0 || errno == ENOENT;
  const bool tmpRemoved = remove(QUEUE_TMP_PATH) == 0 || errno == ENOENT;
  const bool cleared = qRemoved && tmpRemoved;
  if (cleared)
    gQueuedCount = 0;
  xSemaphoreGive(gFsMutex);

  if (!cleared)
  {
    emitStatus("QUEUE CLEAR FAILED");
    return false;
  }

  bool clearOwner = false;
  xSemaphoreTake(gStateMutex, portMAX_DELAY);
  if (!gProvisioned)
  {
    gCfg.baseUrl[0] = '\0';
    gCfg.roomId[0] = '\0';
    clearOwner = true;
  }
  gForceSessionRefresh = true;
  gRetryAttempt = 0;
  gNextRetryAtMs = 0;
  xSemaphoreGive(gStateMutex);

  if (clearOwner)
  {
    Preferences prefs;
    if (prefs.begin(NVS_NAMESPACE, false))
    {
      prefs.remove("base_url");
      prefs.remove("room_id");
      prefs.end();
    }
  }

  emitLog("Pending queue permanently cleared");
  emitStatus("PENDING QUEUE CLEARED");
  refreshLedState(WiFi.status() == WL_CONNECTED);
  return true;
}

bool lopqrFormatStorage()
{
  if (!gFsMutex)
    return false;
  xSemaphoreTake(gFsMutex, portMAX_DELAY);
  LittleFS.end();
  bool ok = LittleFS.format() && LittleFS.begin(false);
  if (ok)
  {
    gQueuedCount = 0;
    gReviewCount = 0;
  }
  xSemaphoreGive(gFsMutex);

  if (!ok)
  {
    emitLog("LittleFS format failed!");
    emitStatus("FORMAT FAILED");
    return false;
  }
  emitLog("LittleFS formatted cleanly. Send REBOOT to resume normal operation.");
  emitStatus("STORAGE FORMATTED - REBOOT");
  return true;
}

bool lopqrHasStorageFault()
{
  return gStorageFault;
}

bool lopqrClearReviewQueue()
{
  if (!gFsMutex)
    return false;
  xSemaphoreTake(gFsMutex, portMAX_DELAY);
  const bool cleared = remove(REVIEW_PATH) == 0 || errno == ENOENT;
  if (cleared) gReviewCount = 0;
  xSemaphoreGive(gFsMutex);
  if (!cleared)
  {
    emitStatus("REVIEW CLEAR FAILED");
    return false;
  }
  if (gStateMutex)
  {
    xSemaphoreTake(gStateMutex, portMAX_DELAY);
    gForceSessionRefresh = true;
    xSemaphoreGive(gStateMutex);
  }
  emitLog("Review queue cleared");
  return true;
}

void lopqrDumpReviewQueue()
{
  if (!gFsMutex)
    return;
  xSemaphoreTake(gFsMutex, portMAX_DELAY);
  FILE *f = fopen(REVIEW_PATH, "r");
  if (!f)
  {
    const bool missing = errno == ENOENT;
    xSemaphoreGive(gFsMutex);
    emitLog(missing ? "Review queue is empty" : "Failed to open /review.jsonl");
    return;
  }
  uint32_t idx = 0;
  char line[256];
  while (fgets(line, sizeof(line), f))
  {
    line[strcspn(line, "\r\n")] = 0;
    if (*line) emitLog("REVIEW[%lu]: %s", (unsigned long)++idx, line);
  }
  fclose(f);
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
  if (gStorageFault)
  {
    emitLog("STATUS | STORAGE_FAULT (scanning disabled) | Send FORMAT:STORAGE CONFIRM or REBOOT | intFree=%u maxBlk=%u",
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    return;
  }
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
  xSemaphoreGive(gStateMutex);

  emitLog("STATUS | WiFi=%s(%ddBm) | Clock=%s | Room=%s | Prov=%s | Q=%lu | Rev=%lu | Setup=%s | intFree=%u maxBlk=%u",
          wifiUp ? "UP" : "DOWN", rssi,
          clk ? (gSntpSynced ? "SNTP+SRV" : "SRV") : "UNSYNCED",
          room,
          prov ? (tokBad ? "INVALID_TOKEN" : "OK") : "NONE",
          (unsigned long)gQueuedCount,
          (unsigned long)gReviewCount,
          setup ? "ON" : "OFF",
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
          (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}
