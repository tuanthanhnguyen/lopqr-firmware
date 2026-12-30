#pragma once

#include <stddef.h>
#include <stdint.h>

typedef void (*LopqrLogFn)(const char *msg);
typedef void (*LopqrStatusFn)(const char *statusText);
typedef void (*LopqrLedFn)(void);
typedef void (*LopqrDeviceCfgFn)(uint8_t flashDuty, int8_t vflip, int8_t hmirror);

enum LopqrLedState : uint8_t
{
  LOPQR_LED_READY = 0,        // Nominal: provisioned, Wi-Fi connected, clock synced, queue empty
  LOPQR_LED_PENDING,          // Online with queued scans uploading/retrying, or verifying Setup QR
  LOPQR_LED_CLOCK_WAIT,       // Provisioned, Wi-Fi connected, waiting for clock sync
  LOPQR_LED_OFFLINE,          // Provisioned, Wi-Fi disconnected
  LOPQR_LED_SETUP,            // Setup mode (unprovisioned or manual SETUP)
  LOPQR_LED_TOKEN_INVALID,    // Auth error (401 invalid_token) — waiting for room Setup QR
  LOPQR_LED_STORAGE_FAULT     // Storage mount or queue read failure — scanning disabled until recovered
};

/**
 * Return the current high-level device status for the status LED (lock-free, safe from timer callbacks).
 */
LopqrLedState lopqrGetLedState();

/**
 * Initialize NVS config, LittleFS queues, and synchronization primitives.
 * Must be called after ensureQuircSize() so Quirc keeps its contiguous SRAM block.
 */
bool lopqrInit(LopqrLogFn logFn, LopqrStatusFn statusFn, LopqrLedFn ledAckFn,
               LopqrDeviceCfgFn devCfgFn = nullptr);

uint8_t lopqrGetFlashDuty();
int8_t lopqrGetVflip();
int8_t lopqrGetHmirror();

/**
 * Start the network and persistent-queue worker task pinned to Core 0.
 */
void lopqrStartTask();

/**
 * Enter or exit Setup Mode (auto-times out after 120 seconds).
 */
void lopqrSetSetupMode(bool enable);

/**
 * Returns true if the device is currently waiting for an instructor setup QR.
 */
bool lopqrIsSetupMode();

/**
 * Handle a decoded QR payload from Core 1.
 * In Setup Mode, validates the setup QR envelope and queues it for room/token verification (GET /session).
 * In scanning mode, extracts/validates the MSSV and queues a room-bound attendance event for flash persistence
 * (server matches room + timestamp + MSSV against scheduled classes; no local session gating).
 */
void lopqrOnQrDecoded(const char *rawText, size_t rawLen);

// Called once after all decoded QRs in a valid frame, including empty frames.
void lopqrFinishFrame();

/**
 * Persist Wi-Fi credentials to NVS (never logged) and trigger reconnect.
 */
void lopqrSetWifi(const char *ssid, const char *pass);

/**
 * Override the allowed HTTPS origin for self-hosted deployments (empty resets to default).
 */
void lopqrSetAllowedOrigin(const char *origin);

/**
 * Clear the token while retaining Wi-Fi and (when pending scans exist) the room identity.
 */
void lopqrClearProvisioning();

/**
 * Permanently discard all pending scans in RAM and /queue.jsonl (operator escape hatch).
 */
bool lopqrClearPendingQueue();

/**
 * Format LittleFS storage after an explicit operator confirmation (recovery from storage fault).
 */
bool lopqrFormatStorage();

/**
 * Returns true if storage/queue initialization failed and scanning is halted.
 */
bool lopqrHasStorageFault();

/**
 * Clear quarantined events in /review.jsonl and trigger a telemetry sync.
 */
bool lopqrClearReviewQueue();

/**
 * Print quarantined events in /review.jsonl to the serial diagnostic log.
 */
void lopqrDumpReviewQueue();

/**
 * Immediately trigger a queue flush and room telemetry sync (resets retry backoff).
 */
void lopqrRequestFlush();

/**
 * Emit a safe diagnostic summary (no tokens, passwords, or student identifiers).
 */
void lopqrLogStatus();
