# REPORT_BRIEF — Instructions for the cloud agent

This file is a self-contained handoff spec. You have no prior context. Everything is in the repository `tuanthanhnguyen/lopqr-full` (private): firmware at the root, the full web/API server under `server/`.

## Step-by-Step Execution Order

1. **Read first, in this order:** this file (all of it) → `platformio.ini` → `src/lopqr_client.h` → `src/lopqr_client.cpp` (constants at lines ~30–50, dedup/queue/flush functions) → `src/main.cpp` → `server/public/camera-api-v1.md` (authoritative API spec) → `server/lib/camera-device.ts` and `server/lib/serve-api.ts` → `server/migrations/*.sql` (D1, 0000–0008) → `server/components/attendance/camera.tsx` → `server/README.md`.
2. Note any value in the source that differs from this brief; **source code wins**. List such differences in a short `reports/NOTES.md`.
3. Create `reports/` and write, in this order: `high-level-report.md`, `low-level-report.md`, `slides.md` (outlines in §0). Use the 6 starter diagrams in §7 (localise labels to Vietnamese; never change identifiers or numbers).
4. **Verification checklist before finishing:**
   - [ ] All text is Vietnamese except code identifiers, constants, file names, API paths.
   - [ ] Every constant used appears in §2–§6 or in the source (spot-check ≥10 against source).
   - [ ] Every Mermaid block renders (no HTML tags in labels; quote labels with parentheses/brackets).
   - [ ] Slides: 16–18 slides, each ≤ 6 bullets, each diagram placed as specified.
   - [ ] High-level report contains no source code and no unexplained jargon.
   - [ ] No secrets are included (none exist; do not invent any).
5. Commit the three files plus `NOTES.md` into `reports/` on a new branch `reports` and open a PR (or commit to `main` if instructed). Do not modify firmware or server code.

**Output language: Vietnamese (`lang: VI`)** for all deliverables (keep code identifiers, constants, file names and API paths in English).

Project: **LớpQR** — a QR-code classroom attendance system. An ESP32-CAM mounted in a room decodes students' QR codes (containing the MSSV, student ID) and reports them over HTTPS to a server; instructors manage classes/sessions in a web app and export CSV.

## 0. Deliverables (write into a `reports/` folder)

### 0.1 `reports/high-level-report.md` (VI, non-jargon, ~6–10 pages, audience: lecturers)

Exact sections:
1. **Bối cảnh và vấn đề** — manual attendance is slow; goal: scan QR, record MSSV, one record per student per session; ~200 students per class; rapid repeated scans must not bloat the cache.
2. **Phần cứng sử dụng** — ESP32-CAM table (§2) + Diagram 1.
3. **Kiến trúc client–server** — camera, server, web dashboard, room/instructor/token concepts + Diagram 0 and Diagram 2 (provisioning).
4. **Từ khung hình đến bộ nhớ flash** — presentation filter, capture queue and durable queue. Compare a held QR with a deliberate second presentation. See Diagram 3.
5. **Hoạt động khi mất mạng (offline)** — clock must be valid; queue before ack; upload oldest first; 24 h delay limit; token errors + Diagram 4.
6. **Đồng bộ, chống trùng và bảng điều khiển** — batch upload, idempotency, telemetry, clean-cache check before closing a session + Diagram 5.
7. **Năng lực cho lớp ~200 sinh viên** — 5-line summary of §5.
8. **Kết luận và hướng phát triển**.
The **6 subtask block diagrams** (0–5, §7) must all appear, each with 2–3 explanatory sentences.

### 0.2 `reports/low-level-report.md` (VI, exhaustive)

Exact sections:
1. Tổng quan và cấu trúc repo (file map §1).
2. **Phần cứng chi tiết**: pinout table (camera pins, LEDs, SCCB), sensor config, partition table (address/size), build flags, RAM/flash usage.
3. **Firmware**: Core 1 loop vs Core 0 `lopqrNet` task (priority, stack), `gStateMutex`/`gFsMutex` usage, FreeRTOS LED timer, state machine (READY/PENDING/CLOCK_WAIT/OFFLINE/SETUP/TOKEN_INVALID), serial commands, NVS keys, SNTP/clock rules.
4. **Rapid scans** — `PresentationFilter` in `src/scan_pipeline.h`, cooldown, disappearance and retry on storage failure. Explain checked queue replacement and offline capacity.
5. **API**: full `camera-api-v1` endpoints (`GET /session`, `POST /scans`, `POST /claim`), request/response JSON examples, telemetry headers, body limits, and the **complete error/response-handling table** (copy every row from the spec's "Offline queue and response handling" with firmware behaviour).
6. **Server and web internals**: routing/limits (`serve-api.ts`), `camera-device.ts` (pairing TTL 10 min, token rotation, idempotent `camera_scan_events`, receipt replay, issue log cap 30), session matching, late/ontime, `camera.tsx` 8 s/512-entry cooldown, dashboard poll 5 s / stale 12 s.
7. **Cơ sở dữ liệu**: full ER diagram (Mermaid `erDiagram`) built by reading every migration in `server/migrations/` (cross-check `migrations-pg/`); table-by-table description.
8. **Bảo mật**: threat/mitigation table (§6 security list).
9. **Toán dung lượng cho ~200 sinh viên**: RAM, flash, queue, batch counts (§5) shown as tables with formulas.
10. **Bảng các chế độ lỗi (failure modes)**: flash full, clock invalid, token revoked, Wi-Fi down, reboot loses dedup state, duplicate UUID `event_conflict`, `clock_ahead`, `scan_expired`, server 5xx/429 — each with detection, behaviour, recovery.
11. **Build và kiểm thử**: `pio run` result (RAM 21.9%, flash 41.5%), `npm run build`, `npm test` (11 tests pass; run on Node 24), deployment targets.
12. Phụ lục: toàn bộ hằng số (table of every constant in §2–§6).
Include all 6 diagrams (§7) plus the ER diagram.

### 0.3 `reports/slides.md` (VI, Marp: front-matter `marp: true`, slides separated by `---`) — exactly 17 slides

| # | Title | Key points | Diagram |
| --- | --- | --- | --- |
| 1 | LớpQR — điểm danh bằng QR | title, team, date | — |
| 2 | Vấn đề và mục tiêu | slow manual attendance, 200 students, no duplicates | — |
| 3 | Tổng quan hệ thống | components, data flow | Diagram 0 |
| 4 | Phần cứng ESP32-CAM | MCU, OV2640, PSRAM, 4 MB flash, LEDs | Diagram 1 |
| 5 | Bộ nhớ và phân vùng | RAM 21.9%, flash 41.5%, LittleFS 896 KB | Diagram 1 (memory part) |
| 6 | Kiến trúc client–server | rooms, tokens, API v1 | Diagram 0 |
| 7 | Ghép đôi camera (provisioning) | LQR1 code, 10 min, claim, token | Diagram 2 |
| 8 | Vấn đề quét liên tiếp | rapid decodes, old 8-slot ring, queue full | — |
| 9 | Phễu quét → chống trùng → cache | 3 s, 900 ms, 500 lines | Diagram 3 |
| 10 | Trước và sau khi sửa | before/after table | — |
| 11 | Hàng đợi trên flash | JSONL, compaction, 500/200 | Diagram 3 (queue part) |
| 12 | Hoạt động offline | clock valid, queue, 24 h | Diagram 4 |
| 13 | Máy trạng thái | READY/PENDING/CLOCK_WAIT/OFFLINE/SETUP/TOKEN_INVALID | Diagram 4 |
| 14 | Đồng bộ batch và idempotency | 8/batch, max 20, event_id | Diagram 5 |
| 15 | Bảng điều khiển và kiểm tra cache sạch | telemetry, last_clean_at | Diagram 5 |
| 16 | Dung lượng cho 200 sinh viên | numbers from §5 | table |
| 17 | Kết luận và hướng phát triển | persist dedup, server-side cap | — |

If you need 16 or 18 slides, merge 5 into 4 or split 10; stay within 16–18.

Use Mermaid for diagrams. Do not invent numbers: every constant must come from this brief or from the source files in §1. If you find a conflict, trust the source code.

## 1. File map

| Path | Content |
| --- | --- |
| `platformio.ini` | PlatformIO config (esp32cam, Arduino, huge_app partitions, quirc flags) |
| `src/main.cpp` | Camera init, LED patterns, frame grab → quirc decode loop, serial commands |
| `src/lopqr_client.h/.cpp` | Network/cache client: provisioning, Wi-Fi/SNTP, queue in LittleFS, dedup, batch upload, review queue |
| `lib/quirc/` | Local QR decoder library |
| `monitor.py` | PC-side serial monitor/provisioning helper (prompts password via getpass) |
| `server/lib/camera-device.ts` | Device API logic (session, claim, scan, scan batch, telemetry, issue log) |
| `server/lib/serve-api.ts` | HTTP routing, body limits for `/api/v1/device/*` |
| `server/lib/attendance-server.ts`, `accounts.ts`, `admin-server.ts`, `clock.ts`, `roster.ts` | Sessions/attendance, instructor accounts, sysadmin, clock, Excel/CSV roster |
| `server/components/attendance/*.tsx` | React UI: dashboard, camera-devices (room cameras), `camera.tsx` (webcam scanner), tables, forms, sysadmin |
| `server/migrations/` (D1/SQLite, 0000–0008) and `server/migrations-pg/` (Postgres, 0000–0006) | DB schema |
| `server/portable/` | Node server (`server.mjs`), Cloudflare worker entry, build script, tests (`accounts/camera/admin.test.mjs`) |
| `server/public/camera-api-v1.md` | **Authoritative device API spec** (identical copy in `server/built/web/`) |
| `server/README.md` | Deploy/run guide (Vietnamese) |
| `server/render.yaml`, `Dockerfile`, `wrangler.example.jsonc` | Deployment targets (Render, Docker, Cloudflare Workers + D1) |

> Note: `server/` IS included in the `lopqr-full` repository (without its own `.git` and `node_modules`). Build output `.pio/` is not included.

## 2. Hardware inventory (verified)

- Board: **AI-Thinker ESP32-CAM** (PlatformIO board `esp32cam`). MCU ESP32 dual-core Xtensa LX6 @ 240 MHz; 520 KB SRAM (build reports 327,680 B usable data RAM); PSRAM used for frame buffers; 4 MB flash.
- Camera: **OV2640**, SCCB SDA=GPIO26, SCL=GPIO27; XCLK GPIO0 @ 16 MHz; D0–D7 = GPIO 5,18,19,21,36,39,34,35; VSYNC 25, HREF 23, PCLK 22, PWDN 32, RESET −1. Mode: `PIXFORMAT_GRAYSCALE`, `FRAMESIZE_QVGA` 320×240, `fb_count`=3, `CAMERA_GRAB_LATEST`. Default vflip=1, hmirror=0 (server config can override `flash`, `vflip`, `hmirror`). Register 0x3A00 night-mode tweak.
- LEDs: GPIO4 white flash LED (active-HIGH, LEDC ch2/timer2, 12-bit PWM, default duty 12/255 ≈ 5%); GPIO33 rear red LED (active-LOW, LEDC ch3). States READY / PENDING / CLOCK_WAIT / OFFLINE / SETUP / TOKEN_INVALID / STORAGE_FAULT shown as breathing/blink patterns; acknowledgement pulse 75 ms on / 80 ms off. No buttons or other peripherals.
- Serial 115200 8N1 commands: `STATUS`, `FLUSH`, `PING`, `PROF`, `SETUP`, `SETUP:OFF`, `WIFI:ssid|pass`, `ORIGIN:url`, `CLEAR:PROV`, `CLEAR:QUEUE CONFIRM`, `SHOW:REVIEW`, `CLEAR:REVIEW`, `FORMAT:STORAGE CONFIRM`, `REBOOT`.
- Build: platform espressif32, Arduino framework (core: WiFi, LittleFS, Preferences), cJSON, esp_http_client with certificate bundle (TLS), SNTP. Flags `-O2 -DQUIRC_FLOAT_TYPE=float -DQUIRC_USE_TGMATH -DNDEBUG`.
- Partitions (`huge_app.csv`): nvs 0x9000/20 KB; otadata 0xE000/8 KB; app0 0x10000/3 MB; spiffs (LittleFS) 0x310000/0xE0000 = 896 KB; coredump 0x3F0000/64 KB.
- Check RAM and flash size on the current PlatformIO build.

## 3. Firmware architecture

- **Core 1, qrScannerTask** grabs a frame, decodes all codes, calls `lopqrOnQrDecoded`, then `lopqrFinishFrame`. Arduino loop() deletes its own task.
- **Core 0 `lopqrNet` task** (FreeRTOS, priority 1, 10 KB stack): capture queue → flash persist; Wi-Fi + SNTP state machine; session poll every 5 s; batch flush; setup/claim. A FreeRTOS timer drives LED animation. Mutexes `gStateMutex`, `gFsMutex`.
- Provisioning: instructor shows a **setup QR** (serial `SETUP` or auto-setup on unprovisioned device, timeout 120 s, QR ≤ 500 B). Compact form `LQR1:<16-char code>` (single use, 10-minute TTL; `LQR1|code|ssid|pass[|origin]` carries Wi-Fi); firmware calls `POST /claim`, receives the room token. Origin must be HTTPS and `/api/v1/device`; default `https://lopqr-server.onrender.com`. Credentials stored in NVS namespace `lopqr` (wifi_ssid, wifi_pass, origin, base_url, room_id, room_label, token, cd_ms, flash duty, vflip/hmirror).
- Clock: SNTP + `server_time_ms` from `GET /session`; scans are only accepted into the queue once the clock is valid (≥ 1700000000000 ms, `MIN_VALID_UNIX_MS`) — otherwise state `CLOCK_WAIT`.
- Other constants: Wi-Fi retry 10 s; max HTTP response 4,096 B; session poll 5 s.

## 4. Cache system and offline behaviour (core topic — explain thoroughly)

Problem solved: a student holding up a QR produces many decodes per second, and ~200 students pass in a short window; naive logging would bloat/overflow the cache.

Layers (firmware, `src/lopqr_client.cpp`):

1. **Debounce / cooldown** `DUPLICATE_DEBOUNCE_MS` = 3000 ms default (server `cd` config 500–30000 ms).
2. **Presentation filter** tracks up to 64 exact MSSVs. A repeat requires an observed absence of 900 ms and elapsed cooldown. A failed queue write releases the code immediately. The filter lives in RAM.
3. **Capture hand-off queue** (Core 1 → Core 0): depth 32 (`ScanEvent` ≈ 80 B ≈ 2.5 KB; was 16).
4. **Persistent queue** `/queue.jsonl` on LittleFS: one JSON line `{event_id (UUIDv4), mssv, scanned_at_ms}` per event, ≤ ~135 B/line, `MAX_QUEUE_ITEMS` = 500 ≈ 68 KB; compaction via `/queue.tmp` (temporary copy ≈ 136 KB) — fits in 896 KB partition. Persisted **before** the scan is acknowledged as queued.
5. **Review queue** `/review.jsonl`: quarantined events, `MAX_REVIEW_ITEMS` = 200.
6. **Flush**: oldest first, `BATCH_FLUSH_MAX` = 8 per `POST /scans` (server accepts 1–20), exponential backoff + jitter, honour `Retry-After`. 200 queued scans ≈ 25 batches at 8 (≥ 10 at 20).
7. **Telemetry** uses X-Device-Queue (RAM and flash) and X-Device-Review. Only explicit zeros for both confirm clean storage. A heartbeat follows a successful drain.

Offline behaviour: with a valid clock the camera keeps scanning and queueing without knowing which class runs; on reconnect it uploads oldest first. Server accepts delayed scans up to 24 h (`max_delay_ms` = 86,400,000) if `scanned_at_ms` lies in [session open, effective close). 401 `invalid_token` keeps the queue and requests a new setup QR. Full response-handling table: see `server/public/camera-api-v1.md` ("Offline queue and response handling").

Server/web side:
- Idempotency: `camera_scan_events` UNIQUE(room_id, event_id); resending an event returns its original receipt. First attendance row per student per session wins across webcam, manual and camera (`already_recorded`).
- Batch of 1–20 events, up to 16,384 B. The server processes each item in order, replays committed receipts and stops on invalid credentials. Earlier commits survive a later failure.
- Scan issue log capped at 30 per room.
- Web scanner `camera.tsx`: no offline queue/localStorage cache; per-code cooldown 8 s, map bounded at 512 entries (pruned/cleared) on top of consecutive-identical-code check.
- Timestamps: server caps client timestamps ≤ 2 s in the future (`futureToleranceMs`); `clock_ahead` 422 otherwise.

## 5. ~200-student capacity math (include in low-level report)

- 200 presentations take 200 of 500 pending slots. Re-presentations consume new slots.
- Flash: 500 × ~135 B ≈ 68 KB (+136 KB during compaction) vs 896 KB partition (< 25%).
- The capture queue holds 32 events. Sending 200 scans takes 25 full batches of eight.

## 6. Server, DB, security (low-level report)

- Stack: TypeScript/React 19 UI, Node ≥ 24 portable server (SQLite) with `node:test`; also deployable to Cloudflare Workers + D1 or Postgres (`pg`), Render, Docker. Scripts: `npm start`, `npm run build`, `npm test` (accounts, camera, admin and concurrency tests).
- Accounts: username + password (hashed, salted), 7-day sessions revoked on logout, no email. First registered user (or `ADMIN_USERNAMES`) is Sysadmin. Env: `PUBLIC_ORIGIN`, `HOST`, `PORT`, `DATABASE_FILE`.
- Rooms: each physical room (e.g. `D9-103`) shared by all instructors, one permanent **room access token** (Bearer) replaced/revoked on demand; session scheduling single/weekly recurring; server matches `(room_id, scanned_at_ms, mssv)` to open sessions (mode `room_schedule`). Late threshold inclusive; MSSV 2–32 chars, uppercased.
- Endpoints (`/api/v1/device`): `GET /session`, `POST /scans`, `POST /claim`. Camera poll/stale in dashboard: `CAMERA_POLL_MS` 5000, `CAMERA_STALE_MS` 12000.
- Security: HTTPS-only origin with TLS cert verification and redirects disabled on device; token and credentials only in NVS, never in logs/URLs; MSSV kept out of diagnostic logs; pairing code single-use 10 min from 32-char unambiguous alphabet `23456789ABCDEFGHJKLMNPQRSTUVWXYZ`; token rotates on claim; no hardcoded secrets in the repo (audited).
- DB: read migrations in order (D1 0000–0008: base tables, accounts, classroom devices, room schedules, device cache sync, sysadmin roles, pairing codes, camera scan issues; PG 0000–0006 equivalent) and describe tables/relations in an ER diagram.

## 7. Diagram breakdown — 6 starter diagrams (localise labels to Vietnamese; keep identifiers/numbers)

Do not merge these into one monolithic diagram. Keep each ≤ ~12 nodes.

**Diagram 0 — System Context**
```mermaid
flowchart LR
  S["Sinh viên (QR MSSV)"] --> C["ESP32-CAM"]
  C -- "HTTPS /api/v1/device" --> V["Máy chủ LớpQR"]
  V <--> D[("CSDL SQLite/D1/Postgres")]
  G["Giảng viên"] <--> W["Web dashboard"]
  W <--> V
```

**Diagram 1 — Hardware & Memory**
```mermaid
flowchart TD
  CAM["OV2640 QVGA 320x240 gray"] --> MCU["ESP32 240 MHz"]
  MCU --> PS["PSRAM: 3 frame buffers"]
  MCU --> SR["SRAM 520 KB, dùng 71,908 B"]
  MCU --> FL["Flash 4 MB"]
  FL --> APP["app0 3 MB"]
  FL --> LFS["LittleFS 896 KB: queue.jsonl, review.jsonl"]
  FL --> NVS["NVS 20 KB: wifi, token, cấu hình"]
  MCU --> LED["GPIO4 flash LED, GPIO33 red LED"]
```

**Diagram 2 — Provisioning Sequence**
```mermaid
sequenceDiagram
  participant I as Giảng viên
  participant W as Dashboard
  participant C as Camera
  participant S as Server
  I->>W: Tạo phòng, sinh QR ghép đôi
  W->>S: Tạo mã 16 ký tự, TTL 10 phút
  I->>C: Giữ nút, quét LQR1 code
  C->>S: POST /claim (code)
  S-->>C: token phòng + GET /session
  C->>C: Lưu NVS, SNTP đồng bộ giờ
```

**Diagram 3 — Scan → Dedup → Cache Funnel**
```mermaid
flowchart TD
  A["Giải mã QR (nhiều lần/giây)"] --> B["Cooldown 3000 ms"]
  B --> C["Quét lại sau khi mã biến mất 900 ms và hết thời gian chờ"]
  C -- "mới" --> D["Capture queue: 32"]
  C -- "trùng" --> X["Bỏ qua"]
  D --> E["/queue.jsonl: tối đa 500 dòng"]
  D -- "BUSY" --> F["Xóa entry dedup, cho quét lại"]
  E -- "đầy: QUEUE FULL" --> F
  E --> G["Gửi batch 8 scan"]
```

**Diagram 4 — Offline State Machine**
```mermaid
stateDiagram-v2
  [*] --> SETUP
  SETUP --> CLOCK_WAIT: claim thành công
  CLOCK_WAIT --> READY: đồng hồ hợp lệ, online
  CLOCK_WAIT --> OFFLINE: mất Wi-Fi
  READY --> PENDING: có scan chờ gửi
  PENDING --> READY: gửi xong, queue rỗng
  READY --> OFFLINE: mất Wi-Fi
  PENDING --> OFFLINE: mất Wi-Fi
  OFFLINE --> PENDING: có mạng lại
  READY --> TOKEN_INVALID: 401
  PENDING --> TOKEN_INVALID: 401
  TOKEN_INVALID --> SETUP: QR mới
```
(Check transitions against `src/lopqr_client.cpp` and fix the diagram if the code differs.)

**Diagram 5 — Batch Sync / Idempotency / Dashboard**
```mermaid
sequenceDiagram
  participant C as Camera
  participant S as Server
  participant DB as CSDL
  participant W as Dashboard
  C->>S: POST /scans (1-20 scan) + X-Device-Queue/Review
  loop từng scan
    S->>DB: UNIQUE(room_id, event_id)
    DB-->>S: recorded hoặc already_recorded
  end
  S-->>C: results[] + server_time_ms
  C->>S: GET /session với số lượng thực tế sau khi cập nhật hàng đợi
  S->>DB: last_clean_at nếu queue=0 và review=0
  W->>DB: kiểm tra last_clean_at trước khi đóng buổi
```

### Full chunk list (for the low-level report; Diagrams 0–5 above are mandatory, the rest optional)

1. **Context**: Student → QR → ESP32-CAM → Wi-Fi → Server ↔ DB; Instructor ↔ Web UI ↔ Server.
2. **Hardware block**: ESP32 + OV2640 + PSRAM + flash (LittleFS/NVS) + 2 LEDs + serial.
3. **Firmware tasks**: Core 1 decode loop, capture queue, Core 0 net task, LED timer.
4. **Scan pipeline / cache funnel**: decode → presentation filter → capture queue → `/queue.jsonl` → batch upload → server idempotency (flowchart with the numbers in §4).
5. **Offline/online state machine**: `stateDiagram-v2` with CLOCK_WAIT, OFFLINE, PENDING, READY, SETUP, TOKEN_INVALID.
6. **Provisioning sequence**: instructor dashboard → setup QR → camera `POST /claim` → token → `GET /session`.
7. **Upload sequence**: batch POST, per-item results, retry/backoff table.
8. **Server internals**: routing/limits → camera-device → DB tables → dashboard (telemetry, clean-cache check before closing session).
9. **Data model ER diagram** (from migrations).
10. **Capacity chart/table** for 200 students.

## 8. Style requirements

- Vietnamese, clear headings, tables for constants, each diagram followed by 2–3 sentences of explanation.
- High-level report: no source code, minimal jargon, define terms (cache, idempotency, debounce) briefly.
- Low-level report: include constants with file references, response-code table, memory/flash budgets, failure modes (flash full, clock invalid, token revoked, reboot loses dedup state, duplicate UUID `event_conflict`).
- Slides: one idea per slide, ≤ 6 bullets, diagrams from §7, end with capacity summary and future work (persist dedup across reboot, server-side per-student cap).
