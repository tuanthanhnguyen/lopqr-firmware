#include <Arduino.h>
#include <math.h>
#include <stdarg.h>
#include <string.h>
#include "freertos/timers.h"
#include "driver/ledc.h"
#include "esp_camera.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_timer.h"
#include "quirc.h"
#include "lopqr_client.h"

// AI-Thinker ESP32-CAM Pinout
#define PWDN_GPIO_NUM 32
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 0
#define SIOD_GPIO_NUM 26
#define SIOC_GPIO_NUM 27
#define Y9_GPIO_NUM 35
#define Y8_GPIO_NUM 34
#define Y7_GPIO_NUM 39
#define Y6_GPIO_NUM 36
#define Y5_GPIO_NUM 21
#define Y4_GPIO_NUM 19
#define Y3_GPIO_NUM 18
#define Y2_GPIO_NUM 5
#define VSYNC_GPIO_NUM 25
#define HREF_GPIO_NUM 23
#define PCLK_GPIO_NUM 22

#define STATUS_LED_GPIO 33 // Rear red status LED (active-LOW)
#define STATUS_LEDC_CHANNEL LEDC_CHANNEL_3
#define FLASH_LED_GPIO 4   // Front white flash LED (active-HIGH, primary visible status LED)
#define FLASH_LEDC_TIMER LEDC_TIMER_2
#define FLASH_LEDC_CHANNEL LEDC_CHANNEL_2
#define FLASH_LED_DUTY 12           // Default 0..255 (~5% brightness)
#define FLASH_STATUS_MAX_DUTY_8B 12 // Hard cap for continuous white LED status patterns (~5%)
#define LED_PWM_RES LEDC_TIMER_12_BIT
#define LED_PWM_MAX 4095U

#define SERIAL_BAUD 115200
#define QR_WIDTH 320
#define QR_HEIGHT 240

static SemaphoreHandle_t serialMutex = nullptr;
static SemaphoreHandle_t camMutex = nullptr;

static struct quirc *qr = nullptr;
static float latestFps = 0.0f;
static volatile bool profEnabled = false;
static uint8_t flashLedDuty = FLASH_LED_DUTY;

static TimerHandle_t ledAnimTimer = nullptr;
static volatile uint32_t statusAckUntilMs = 0;
static volatile uint32_t statusAckGapUntilMs = 0;

static void serialWriteTagged(const char *tag, const char *msg)
{
  if (!msg || !serialMutex)
    return;
  xSemaphoreTake(serialMutex, portMAX_DELAY);
  Serial.print(tag);
  Serial.print(msg);
  Serial.print("\r\n");
  xSemaphoreGive(serialMutex);
}

static void sendLog(const char *fmt, ...)
{
  char buf[240];
  va_list args;
  va_start(args, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  if (n <= 0)
    return;
  buf[sizeof(buf) - 1] = '\0';
  serialWriteTagged("[LOG] ", buf);
}

static void lopqrLogBridge(const char *msg)
{
  if (msg)
    serialWriteTagged("[LOG] ", msg);
}

static void lopqrStatusBridge(const char *statusText)
{
  if (statusText)
    serialWriteTagged("[STATUS] ", statusText);
}

static uint32_t scale8To12(uint8_t duty8)
{
  return ((uint32_t)duty8 * LED_PWM_MAX + 127U) / 255U;
}

static void setWhiteLedDuty12(uint32_t duty12)
{
  if (duty12 > LED_PWM_MAX)
    duty12 = LED_PWM_MAX;
  ledc_set_duty(LEDC_LOW_SPEED_MODE, FLASH_LEDC_CHANNEL, duty12);
  ledc_update_duty(LEDC_LOW_SPEED_MODE, FLASH_LEDC_CHANNEL);
}

static void setRearLedDuty12(uint32_t duty12)
{
  if (duty12 > LED_PWM_MAX)
    duty12 = LED_PWM_MAX;
  ledc_set_duty(LEDC_LOW_SPEED_MODE, STATUS_LEDC_CHANNEL, duty12);
  ledc_update_duty(LEDC_LOW_SPEED_MODE, STATUS_LEDC_CHANNEL);
}

static void applyStatusLedLevel(uint8_t level)
{
  // Perceptual quadratic curve in 0..4095
  uint32_t rearDuty12 = ((uint32_t)level * (uint32_t)level * LED_PWM_MAX + 32512U) / 65025U;
  setRearLedDuty12(rearDuty12);

  // White front LED is capped to min(flashLedDuty, FLASH_STATUS_MAX_DUTY_8B) for continuous status
  uint8_t cap8 = (flashLedDuty < FLASH_STATUS_MAX_DUTY_8B) ? flashLedDuty : FLASH_STATUS_MAX_DUTY_8B;
  if (cap8 == 0)
  {
    setWhiteLedDuty12(0);
    return;
  }
  uint32_t cap12 = scale8To12(cap8);
  uint32_t whiteDuty12 = (rearDuty12 * cap12 + (LED_PWM_MAX / 2U)) / LED_PWM_MAX;
  setWhiteLedDuty12(whiteDuty12);
}

static uint8_t evalBreatheLevel(uint32_t nowMs, uint32_t periodMs, uint8_t minLvl, uint8_t maxLvl)
{
  float phase = (float)(nowMs % periodMs) / (float)periodMs;
  float wave = 0.5f * (1.0f - cosf(6.2831853f * phase));
  return (uint8_t)(minLvl + (uint8_t)((float)(maxLvl - minLvl) * wave + 0.5f));
}

static void ledAnimCb(TimerHandle_t)
{
  uint32_t nowMs = millis();

  // Brief crisp ACK flash overlay (75 ms pulse at capped ACK brightness, then 80 ms OFF gap)
  if ((int32_t)(statusAckUntilMs - nowMs) > 0)
  {
    setRearLedDuty12(LED_PWM_MAX);
    uint8_t ack8 = flashLedDuty;
    if (ack8 > 0)
    {
      uint8_t boosted = (ack8 <= 16) ? (uint8_t)(ack8 + 8) : ack8;
      if (boosted > 32)
        boosted = 32;
      setWhiteLedDuty12(scale8To12(boosted));
    }
    else
    {
      setWhiteLedDuty12(0);
    }
    return;
  }
  if ((int32_t)(statusAckGapUntilMs - nowMs) > 0)
  {
    setRearLedDuty12(0);
    setWhiteLedDuty12(0);
    return;
  }

  LopqrLedState st = lopqrGetLedState();
  uint8_t level = 0;

  switch (st)
  {
  case LOPQR_LED_READY:
    // Nominal idle: slow calm breathe (3.2 s, subtle peak ~55% of cap)
    level = evalBreatheLevel(nowMs, 3200, 18, 150);
    break;

  case LOPQR_LED_CLOCK_WAIT:
    // Wi-Fi up, waiting for clock sync: medium smooth breathe (1.6 s)
    level = evalBreatheLevel(nowMs, 1600, 18, 195);
    break;

  case LOPQR_LED_PENDING:
    // Pending queue uploading or Setup QR verifying: brisk smooth breathe (0.85 s, full cap)
    level = evalBreatheLevel(nowMs, 850, 24, 255);
    break;

  case LOPQR_LED_OFFLINE:
  {
    // Provisioned but Wi-Fi down: slow single blip (120 ms ON every 2.0 s)
    uint32_t t = nowMs % 2000;
    level = (t < 120) ? 225 : 0;
    break;
  }

  case LOPQR_LED_SETUP:
  {
    // Setup mode (waiting for Setup QR): double-blink every 1.2 s
    uint32_t t = nowMs % 1200;
    level = (t < 100 || (t >= 200 && t < 300)) ? 255 : 0;
    break;
  }

  case LOPQR_LED_TOKEN_INVALID:
  {
    // Auth error (401 invalid_token): fast triple-blink every 1.2 s
    uint32_t t = nowMs % 1200;
    level = (t < 75 || (t >= 150 && t < 225) || (t >= 300 && t < 375)) ? 255 : 0;
    break;
  }

  case LOPQR_LED_STORAGE_FAULT:
  {
    // Storage/queue fault: continuous rapid 5 Hz blink (scanning halted)
    level = ((nowMs % 200) < 100) ? 255 : 0;
    break;
  }
  }

  applyStatusLedLevel(level);
}

static void triggerQrLedFlash()
{
  uint32_t nowMs = millis();
  statusAckUntilMs = nowMs + 75;
  statusAckGapUntilMs = nowMs + 155;
  setRearLedDuty12(LED_PWM_MAX);
  uint8_t ack8 = flashLedDuty;
  if (ack8 > 0)
  {
    uint8_t boosted = (ack8 <= 16) ? (uint8_t)(ack8 + 8) : ack8;
    if (boosted > 32)
      boosted = 32;
    setWhiteLedDuty12(scale8To12(boosted));
  }
  else
  {
    setWhiteLedDuty12(0);
  }
}

static void applyDeviceCameraCfg(uint8_t flashDuty, int8_t vflip, int8_t hmirror)
{
  flashLedDuty = flashDuty;
  if (vflip >= 0 || hmirror >= 0)
  {
    xSemaphoreTake(camMutex, portMAX_DELAY);
    sensor_t *s = esp_camera_sensor_get();
    if (s)
    {
      if (vflip >= 0)
        s->set_vflip(s, vflip);
      if (hmirror >= 0)
        s->set_hmirror(s, hmirror);
    }
    xSemaphoreGive(camMutex);
  }
}

static bool initCamera()
{
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 16000000;
  config.pixel_format = PIXFORMAT_GRAYSCALE;
  config.frame_size = FRAMESIZE_QVGA;
  config.jpeg_quality = 12;
  config.fb_location = CAMERA_FB_IN_PSRAM;
  config.fb_count = 3;
  config.grab_mode = CAMERA_GRAB_LATEST;

  if (esp_camera_init(&config) != ESP_OK)
  {
    sendLog("Camera init failed!");
    return false;
  }

  sensor_t *s = esp_camera_sensor_get();
  if (s)
  {
    if (s->id.PID == OV3660_PID)
    {
      s->set_vflip(s, 1);
      s->set_hmirror(s, 0);
      s->set_brightness(s, 0);
      s->set_contrast(s, 1);
      s->set_sharpness(s, 0);
      s->set_ae_level(s, 0);
      s->set_gain_ctrl(s, 1);
      s->set_exposure_ctrl(s, 1);
      if (s->get_reg && s->set_reg)
      {
        int r3a00 = s->get_reg(s, 0x3A00, 0xFF);
        if (r3a00 >= 0 && (r3a00 & 0x04))
          s->set_reg(s, 0x3A00, 0xFF, r3a00 & ~0x04);
      }
    }
  }
  return true;
}

static bool ensureQuircSize(int w, int h)
{
  if (!qr)
  {
    qr = quirc_new();
    if (!qr)
      return false;
  }
  if (quirc_resize(qr, w, h) < 0)
  {
    sendLog("quirc_resize(%d,%d) failed!", w, h);
    return false;
  }
  return true;
}

static void handleCommandLine(const char *line)
{
  if (strcmp(line, "REBOOT") == 0)
  {
    sendLog("Rebooting...");
    xSemaphoreTake(serialMutex, portMAX_DELAY);
    Serial.flush();
    xSemaphoreGive(serialMutex);
    delay(50);
    ESP.restart();
  }
  else if (strcmp(line, "STATUS") == 0)
  {
    lopqrLogStatus();
  }
  else if (strcmp(line, "FORMAT:STORAGE") == 0)
  {
    sendLog("WARN: FORMAT:STORAGE erases all queued/review scans. Send 'FORMAT:STORAGE CONFIRM' to proceed.");
  }
  else if (strcmp(line, "FORMAT:STORAGE CONFIRM") == 0)
  {
    lopqrFormatStorage();
  }
  else if (lopqrHasStorageFault())
  {
    if (strcmp(line, "HELP") == 0)
      sendLog("Storage fault recovery commands: STATUS | FORMAT:STORAGE CONFIRM | REBOOT");
    else
      sendLog("Storage fault active; only STATUS, FORMAT:STORAGE CONFIRM, and REBOOT are available.");
  }
  else if (strcmp(line, "HELP") == 0)
  {
    sendLog("Commands: STATUS | FLUSH | PING | PROF[:ON|:OFF] | SETUP | SETUP:OFF | WIFI:<ssid>|<pass> | ORIGIN:<url> | CLEAR:PROV | CLEAR:QUEUE CONFIRM | SHOW:REVIEW | CLEAR:REVIEW | FORMAT:STORAGE CONFIRM | REBOOT");
  }
  else if (strcmp(line, "PING") == 0)
  {
    sendLog("PONG | FPS=%.1f", latestFps);
  }
  else if (strcmp(line, "PROF") == 0)
  {
    profEnabled = !profEnabled;
    sendLog("PROF logs %s", profEnabled ? "ON" : "OFF");
  }
  else if (strcmp(line, "PROF:ON") == 0)
  {
    profEnabled = true;
    sendLog("PROF logs ON");
  }
  else if (strcmp(line, "PROF:OFF") == 0)
  {
    profEnabled = false;
    sendLog("PROF logs OFF");
  }
  else if (strcmp(line, "FLUSH") == 0)
  {
    lopqrRequestFlush();
  }
  else if (strcmp(line, "SETUP") == 0 || strcmp(line, "SETUP:ON") == 0)
  {
    lopqrSetSetupMode(true);
  }
  else if (strcmp(line, "SETUP:OFF") == 0)
  {
    lopqrSetSetupMode(false);
  }
  else if (strncmp(line, "WIFI:", 5) == 0)
  {
    const char *rest = line + 5;
    const char *sep = strchr(rest, '|');
    if (!sep || sep == rest)
    {
      sendLog("Usage: WIFI:<ssid>|<password>");
      return;
    }
    char ssid[65];
    size_t slen = (size_t)(sep - rest);
    if (slen >= sizeof(ssid))
    {
      sendLog("Wi-Fi SSID too long");
      return;
    }
    memcpy(ssid, rest, slen);
    ssid[slen] = '\0';
    lopqrSetWifi(ssid, sep + 1);
  }
  else if (strncmp(line, "ORIGIN:", 7) == 0)
  {
    lopqrSetAllowedOrigin(line + 7);
  }
  else if (strcmp(line, "CLEAR:PROV") == 0)
  {
    lopqrClearProvisioning();
  }
  else if (strcmp(line, "CLEAR:QUEUE") == 0)
  {
    sendLog("WARN: CLEAR:QUEUE permanently discards pending attendance scans. Send 'CLEAR:QUEUE CONFIRM' to proceed.");
  }
  else if (strcmp(line, "CLEAR:QUEUE CONFIRM") == 0)
  {
    lopqrClearPendingQueue();
  }
  else if (strcmp(line, "SHOW:REVIEW") == 0)
  {
    lopqrDumpReviewQueue();
  }
  else if (strcmp(line, "CLEAR:REVIEW") == 0)
  {
    lopqrClearReviewQueue();
  }
  else
  {
    sendLog("Unknown command: %s (type HELP)", line);
  }
}

static void pollSerialCommands()
{
  static char cmdBuf[192];
  static size_t cmdLen = 0;

  while (Serial.available() > 0)
  {
    char c = (char)Serial.read();
    if (c == '\r' || c == '\n')
    {
      if (cmdLen > 0)
      {
        cmdBuf[cmdLen] = '\0';
        handleCommandLine(cmdBuf);
        cmdLen = 0;
      }
    }
    else if (cmdLen < sizeof(cmdBuf) - 1)
    {
      cmdBuf[cmdLen++] = c;
    }
  }
}

static void qrScannerTask(void *pvParameters)
{
  (void)pvParameters;
  struct quirc_code *code = (struct quirc_code *)heap_caps_malloc(sizeof(struct quirc_code), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!code)
    code = (struct quirc_code *)malloc(sizeof(struct quirc_code));
  struct quirc_data *data = (struct quirc_data *)heap_caps_malloc(sizeof(struct quirc_data), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!data)
    data = (struct quirc_data *)malloc(sizeof(struct quirc_data));
  if (!code || !data)
  {
    vTaskDelete(NULL);
    return;
  }

  uint32_t lastTick = millis();
  uint32_t lastFbFailLogMs = 0;
  uint32_t lastProfMs = millis();
  uint64_t profCamUs = 0;
  uint64_t profCopyUs = 0;
  uint64_t profEndUs = 0;
  uint64_t profDecUs = 0;
  uint64_t profTotalUs = 0;
  uint32_t profFrames = 0;

  while (true)
  {
    pollSerialCommands();

    xSemaphoreTake(camMutex, portMAX_DELAY);
    int64_t t0 = esp_timer_get_time();
    camera_fb_t *fb = esp_camera_fb_get();
    int64_t t1 = esp_timer_get_time();
    if (!fb)
    {
      xSemaphoreGive(camMutex);
      uint32_t failNow = millis();
      if (failNow - lastFbFailLogMs >= 2000)
      {
        lastFbFailLogMs = failNow;
        sendLog("WARN: esp_camera_fb_get() returned NULL");
      }
      vTaskDelay(5 / portTICK_PERIOD_MS);
      continue;
    }

    uint32_t now = millis();
    uint32_t dt = now - lastTick;
    if (dt > 0)
    {
      float instFps = 1000.0f / (float)dt;
      latestFps = (latestFps > 0.0f) ? (0.7f * latestFps + 0.3f * instFps) : instFps;
    }
    lastTick = now;

    int qw = 0, qh = 0;
    uint8_t *image = quirc_begin(qr, &qw, &qh);
    if (!image || fb->format != PIXFORMAT_GRAYSCALE || fb->len != (size_t)(qw * qh))
    {
      esp_camera_fb_return(fb);
      xSemaphoreGive(camMutex);
      if (image)
        quirc_end(qr);
      vTaskDelay(10 / portTICK_PERIOD_MS);
      continue;
    }

    bool fbInPsram = esp_ptr_external_ram(fb->buf);
    bool qbufInPsram = esp_ptr_external_ram(image);
    int64_t t2 = esp_timer_get_time();
    memcpy(image, fb->buf, fb->len);
    int64_t t3 = esp_timer_get_time();
    esp_camera_fb_return(fb);
    xSemaphoreGive(camMutex);

    int64_t t4 = esp_timer_get_time();
    quirc_end(qr);
    int64_t t5 = esp_timer_get_time();
    int count = quirc_count(qr);
    for (int i = 0; i < count; i++)
    {
      quirc_extract(qr, i, code);
      quirc_decode_error_t err = quirc_decode(code, data);
      if (err == QUIRC_ERROR_DATA_ECC || err == QUIRC_ERROR_FORMAT_ECC)
      {
        quirc_flip(code);
        if (quirc_decode(code, data) == QUIRC_SUCCESS)
          err = QUIRC_SUCCESS;
      }
      if (err == QUIRC_SUCCESS)
      {
        lopqrOnQrDecoded((const char *)data->payload, (size_t)data->payload_len);
      }
    }
    lopqrFinishFrame();
    int64_t t6 = esp_timer_get_time();

    profCamUs += (uint64_t)(t1 - t0);
    profCopyUs += (uint64_t)(t3 - t2);
    profEndUs += (uint64_t)(t5 - t4);
    profDecUs += (uint64_t)(t6 - t5);
    profTotalUs += (uint64_t)(t6 - t0);
    profFrames++;

    uint32_t profNow = millis();
    if (profNow - lastProfMs >= 1000 && profFrames > 0)
    {
      if (profEnabled)
      {
        float invMs = 1.0f / (1000.0f * (float)profFrames);
        sendLog("PROF(%dx%d n=%lu fps=%.1f): total=%.1fms | cam=%.1f copy=%.1f end=%.1f dec=%.1f | fb=%s qbuf=%s",
                qw, qh, (unsigned long)profFrames, latestFps,
                (float)profTotalUs * invMs,
                (float)profCamUs * invMs,
                (float)profCopyUs * invMs,
                (float)profEndUs * invMs,
                (float)profDecUs * invMs,
                fbInPsram ? "PSRAM" : "SRAM",
                qbufInPsram ? "PSRAM" : "SRAM");
      }
      profCamUs = profCopyUs = profEndUs = profDecUs = profTotalUs = 0;
      profFrames = 0;
      lastProfMs = profNow;
    }

    taskYIELD();
  }
}

void setup()
{
  ledc_timer_config_t flashTimerCfg = {};
  flashTimerCfg.speed_mode = LEDC_LOW_SPEED_MODE;
  flashTimerCfg.timer_num = FLASH_LEDC_TIMER;
  flashTimerCfg.duty_resolution = LED_PWM_RES;
  flashTimerCfg.freq_hz = 5000;
  flashTimerCfg.clk_cfg = LEDC_AUTO_CLK;
  ledc_timer_config(&flashTimerCfg);

  ledc_channel_config_t flashChanCfg = {};
  flashChanCfg.speed_mode = LEDC_LOW_SPEED_MODE;
  flashChanCfg.channel = FLASH_LEDC_CHANNEL;
  flashChanCfg.timer_sel = FLASH_LEDC_TIMER;
  flashChanCfg.gpio_num = FLASH_LED_GPIO;
  flashChanCfg.duty = 0;
  flashChanCfg.hpoint = 0;
  ledc_channel_config(&flashChanCfg);

  ledc_channel_config_t statusChanCfg = {};
  statusChanCfg.speed_mode = LEDC_LOW_SPEED_MODE;
  statusChanCfg.channel = STATUS_LEDC_CHANNEL;
  statusChanCfg.timer_sel = FLASH_LEDC_TIMER;
  statusChanCfg.gpio_num = STATUS_LED_GPIO;
  statusChanCfg.duty = 0;
  statusChanCfg.hpoint = 0;
  statusChanCfg.flags.output_invert = 1; // Rear red LED is active-LOW
  ledc_channel_config(&statusChanCfg);

  Serial.begin(SERIAL_BAUD);
  esp_log_level_set("*", ESP_LOG_NONE);
  Serial.setRxBufferSize(256);
  delay(300);

  serialMutex = xSemaphoreCreateMutex();
  camMutex = xSemaphoreCreateMutex();
  ledAnimTimer = xTimerCreate("ledAnim", pdMS_TO_TICKS(25), pdTRUE, nullptr, ledAnimCb);
  if (ledAnimTimer)
    xTimerStart(ledAnimTimer, 0);

  if (!initCamera())
  {
    while (true)
      delay(1000);
  }

  // Allocate Quirc's contiguous SRAM buffer before Wi-Fi/LittleFS initialization
  if (!ensureQuircSize(QR_WIDTH, QR_HEIGHT))
  {
    while (true)
      delay(1000);
  }

  if (!lopqrInit(lopqrLogBridge, lopqrStatusBridge, triggerQrLedFlash, applyDeviceCameraCfg))
  {
    sendLog("Storage or queue initialization failed. Scanning disabled. Serial recovery active (type HELP).");
    while (true)
    {
      pollSerialCommands();
      vTaskDelay(pdMS_TO_TICKS(20));
    }
  }
  applyDeviceCameraCfg(lopqrGetFlashDuty(), lopqrGetVflip(), lopqrGetHmirror());
  lopqrStartTask();
  sendLog("LopQR Camera Ready (QVGA %dx%d) | Type HELP for commands", QR_WIDTH, QR_HEIGHT);

  xTaskCreatePinnedToCore(qrScannerTask, "qrScan", 12288, NULL, 2, NULL, 1);
}

void loop()
{
  vTaskDelete(NULL);
}
