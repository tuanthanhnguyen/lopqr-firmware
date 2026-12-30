import argparse
import ctypes
import getpass
import struct
import sys
import time
import zlib
import cv2
import numpy as np
import serial
import serial.tools.list_ports

if sys.platform == "win32":
    from ctypes import wintypes

MAGIC = b"\xAA\x55\xA5\x5A"
HEADER_FMT = "<4sBBBBHHHHII"
HEADER_SIZE = struct.calcsize(HEADER_FMT)  # 24 bytes

PKT_FRAME_GRAY = 0x01
PKT_FRAME_JPEG = 0x02
PKT_QR = 0x03
PKT_LOG = 0x04
PKT_STATS = 0x05

RES_NAMES = ["QQVGA", "QVGA", "HVGA", "VGA", "SVGA", "XGA", "HD"]
BAUD_PRESETS = [921600, 1000000, 1200000, 1500000, 2000000]


def find_serial_port() -> str | None:
    ports = list(serial.tools.list_ports.comports())
    if not ports:
        return None
    print("Available serial ports:")
    for p in ports:
        print(f"  - {p.device}: {p.description}")
    for p in ports:
        desc = (p.description or "").upper()
        if "CH340" in desc or "USB-SERIAL" in desc or "CP210" in desc:
            return p.device
    return ports[0].device


def get_window_client_size(win_name: str) -> tuple[int, int]:
    if sys.platform == "win32":
        try:
            user32 = ctypes.windll.user32
            hwnd = user32.FindWindowW(None, win_name)
            if hwnd:
                rect = wintypes.RECT()
                if user32.GetClientRect(hwnd, ctypes.byref(rect)):
                    w = int(rect.right - rect.left)
                    h = int(rect.bottom - rect.top)
                    if w > 0 and h > 0:
                        return w, h
        except Exception:
            pass
    try:
        _, _, win_w, win_h = cv2.getWindowImageRect(win_name)
        if win_w > 0 and win_h > 0:
            return int(win_w), int(win_h)
    except cv2.error:
        pass
    return 0, 0


def letterbox_to_window(win_name: str, img: np.ndarray) -> np.ndarray:
    win_w, win_h = get_window_client_size(win_name)
    if win_w <= 0 or win_h <= 0:
        return img

    src_h, src_w = img.shape[:2]
    if src_w <= 0 or src_h <= 0:
        return img

    scale = min(win_w / src_w, win_h / src_h)
    new_w = max(1, int(round(src_w * scale)))
    new_h = max(1, int(round(src_h * scale)))
    interp = cv2.INTER_AREA if scale < 1.0 else cv2.INTER_LINEAR
    resized = cv2.resize(img, (new_w, new_h), interpolation=interp)

    canvas = np.zeros((win_h, win_w, 3), dtype=np.uint8)
    x0 = (win_w - new_w) // 2
    y0 = (win_h - new_h) // 2
    canvas[y0 : y0 + new_h, x0 : x0 + new_w] = resized
    return canvas


def render_frame(win_name: str, img: np.ndarray, hud: str, mode: int, last_qr: str, last_qr_ts: float) -> None:
    display = letterbox_to_window(win_name, img)
    cv2.rectangle(display, (0, 0), (display.shape[1], 28), (20, 20, 20), -1)
    cv2.putText(display, hud, (8, 19), cv2.FONT_HERSHEY_SIMPLEX, 0.5, (0, 255, 180), 1, cv2.LINE_AA)

    if mode == 0:
        qr_age = time.time() - last_qr_ts if last_qr_ts > 0 else 999
        qr_color = (80, 255, 80) if qr_age < 3.0 else (200, 200, 200)
        h_disp = display.shape[0]
        cv2.rectangle(display, (0, h_disp - 26), (display.shape[1], h_disp), (20, 20, 20), -1)
        cv2.putText(
            display,
            f"QR: {last_qr[:80]}",
            (8, h_disp - 8),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.5,
            qr_color,
            1,
            cv2.LINE_AA,
        )

    cv2.imshow(win_name, display)


def make_status_canvas(title: str, lines: list[str], w: int = 640, h: int = 360) -> np.ndarray:
    canvas = np.zeros((h, w, 3), dtype=np.uint8)
    canvas[:] = (24, 24, 28)
    cv2.putText(canvas, title, (20, 45), cv2.FONT_HERSHEY_SIMPLEX, 0.75, (0, 220, 255), 2, cv2.LINE_AA)
    y = 90
    for line in lines:
        cv2.putText(canvas, line, (20, y), cv2.FONT_HERSHEY_SIMPLEX, 0.52, (210, 210, 210), 1, cv2.LINE_AA)
        y += 28
    return canvas


def main() -> int:
    parser = argparse.ArgumentParser(description="ESP32-CAM Serial Camera Monitor")
    parser.add_argument("--port", "-p", help="Serial port (e.g. COM5). Auto-detects if omitted.")
    parser.add_argument("--baud", "-b", type=int, default=1500000, help="Baud rate (default: 1500000)")
    parser.add_argument("--debug", "-d", action="store_true", help="Log every packet header")
    args = parser.parse_args()

    port = args.port or find_serial_port()
    if not port:
        print("No serial ports found. Connect ESP32-CAM and pass --port COMx.", file=sys.stderr)
        return 1

    print(f"Opening {port} @ {args.baud} baud (DTR=0, RTS=0)...")
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = args.baud
    ser.timeout = 0.05
    ser.dtr = False
    ser.rts = False
    ser.open()

    try:
        ser.set_buffer_size(rx_size=1048576, tx_size=65536)
        print("Set Windows serial RX buffer to 1 MB.")
    except Exception as e:
        print(f"[WARN] Could not resize serial buffer: {e}")

    ser.reset_input_buffer()

    win_name = "ESP32-CAM Serial Monitor"
    cv2.namedWindow(win_name, cv2.WINDOW_NORMAL | cv2.WINDOW_FREERATIO)
    cv2.resizeWindow(win_name, 640, 480)

    current_mode = 0
    current_baud = args.baud
    jpeg_quality = 12
    last_qr = "None yet"
    last_qr_ts = 0.0
    rx_fps = 0.0
    last_frame_ts = time.perf_counter()
    last_frame_img: np.ndarray | None = None
    last_qr_canvas: np.ndarray | None = None
    last_hud = ""
    last_frame_mode = 0
    last_win_size = get_window_client_size(win_name)

    qr_fps = 0.0
    qr_sharp = 0.0
    qr_res_str = "QVGA (320x240)"
    qr_count = 0
    stats_ok = 0
    last_qr_log_ts = 0.0
    setup_mode = False

    rx_buf = bytearray()
    total_bytes = 0
    frames_ok = 0
    frames_bad = 0
    crc_err = 0
    resync_bytes = 0
    last_stat_ts = time.perf_counter()
    last_bytes_snapshot = 0
    last_log_line = "Waiting for data..."

    cv2.imshow(
        win_name,
        letterbox_to_window(
            win_name,
            make_status_canvas(
                f"Connected to {port} @ {current_baud}",
                ["Waiting for ESP32-CAM frames...", "Hotkeys: [m] Mode  [1-7] Res  [b] Baud  [q] Quit"],
            ),
        ),
    )
    cv2.waitKey(1)

    ser.write(b"PING\n")

    try:
        while True:
            waiting = ser.in_waiting
            chunk = ser.read(waiting if waiting > 0 else 1)
            if chunk:
                rx_buf.extend(chunk)
                total_bytes += len(chunk)

            # Parse all complete packets currently in rx_buf
            while True:
                idx = rx_buf.find(MAGIC)
                if idx < 0:
                    # Keep last 3 bytes in case MAGIC spans across reads
                    if len(rx_buf) > 3:
                        dropped = bytes(rx_buf[:-3])
                        resync_bytes += len(dropped)
                        printable = "".join(chr(b) if 32 <= b < 127 or b in (10, 13) else "" for b in dropped)
                        if len(printable.strip()) >= 4:
                            last_log_line = printable.strip()[:70]
                        del rx_buf[:-3]
                    break

                if idx > 0:
                    dropped = bytes(rx_buf[:idx])
                    resync_bytes += idx
                    printable = "".join(chr(b) if 32 <= b < 127 or b in (10, 13) else "" for b in dropped)
                    if len(printable.strip()) >= 4:
                        last_log_line = printable.strip()[:70]
                    del rx_buf[:idx]

                if len(rx_buf) < HEADER_SIZE:
                    break

                _, pkt_type, mode, res_id, _, width, height, sharp_x10, fps_x10, payload_len, crc32 = struct.unpack(
                    HEADER_FMT, rx_buf[:HEADER_SIZE]
                )

                if payload_len > 2_000_000:
                    print(f"[WARN] Implausible payload_len={payload_len}, skipping magic...")
                    del rx_buf[:4]
                    continue

                total_pkt_len = HEADER_SIZE + payload_len
                if len(rx_buf) < total_pkt_len:
                    break

                payload = bytes(rx_buf[HEADER_SIZE:total_pkt_len])
                del rx_buf[:total_pkt_len]

                if payload_len > 0 and (zlib.crc32(payload) & 0xFFFFFFFF) != crc32:
                    crc_err += 1
                    print(f"[WARN] CRC mismatch (type={pkt_type}, len={payload_len}, err={crc_err})")
                    continue

                current_mode = mode

                if args.debug:
                    print(
                        f"[PKT] type={pkt_type} mode={mode} res={res_id} ({width}x{height}) "
                        f"len={payload_len} fps={fps_x10/10.0:.1f}"
                    )

                if pkt_type == PKT_LOG:
                    msg = payload.decode("utf-8", errors="replace")
                    last_log_line = msg[:70]
                    print(f"[ESP] {msg}")
                    continue

                if pkt_type == PKT_QR:
                    last_qr = payload.decode("utf-8", errors="replace")
                    last_qr_ts = time.time()
                    qr_count += 1
                    print(f"[QR] {last_qr}")
                    continue

                if pkt_type == PKT_STATS:
                    stats_ok += 1
                    qr_fps = fps_x10 / 10.0
                    qr_sharp = sharp_x10 / 10.0
                    res_str = RES_NAMES[res_id] if res_id < len(RES_NAMES) else f"{width}x{height}"
                    qr_res_str = f"{res_str} ({width}x{height})"
                    last_frame_img = None
                    last_qr_canvas = make_status_canvas(
                        "QR Mode (Stream Disabled)",
                        [
                            f"Scan FPS: {qr_fps:.1f} fps | Sharpness: {qr_sharp:.1f}",
                            f"Res: {qr_res_str} | Baud: {current_baud}",
                            f"QR Reads: {qr_count} | Status: {last_qr[:60]}",
                            "Hotkeys: [m] Stream [s] Setup [w] WiFi [i] Status [1-4] Res [q] Quit",
                        ],
                    )
                    cv2.imshow(win_name, letterbox_to_window(win_name, last_qr_canvas))
                    now_q = time.perf_counter()
                    if now_q - last_qr_log_ts >= 1.0:
                        last_qr_log_ts = now_q
                        print(f"[QR] {qr_fps:.1f} fps | sharp={qr_sharp:.1f} | {qr_res_str}")
                    continue

                img = None
                if pkt_type == PKT_FRAME_GRAY:
                    expected = width * height
                    if len(payload) == expected and width > 0 and height > 0:
                        gray = np.frombuffer(payload, dtype=np.uint8).reshape((height, width))
                        img = cv2.cvtColor(gray, cv2.COLOR_GRAY2BGR)
                    else:
                        frames_bad += 1
                        print(f"[WARN] Bad GRAY frame: got {len(payload)} bytes, expected {expected}")
                elif pkt_type == PKT_FRAME_JPEG:
                    arr = np.frombuffer(payload, dtype=np.uint8)
                    img = cv2.imdecode(arr, cv2.IMREAD_COLOR)
                    if img is None:
                        frames_bad += 1
                        print(f"[WARN] Bad JPEG frame ({len(payload)} bytes)")

                if img is not None:
                    frames_ok += 1
                    now = time.perf_counter()
                    dt = now - last_frame_ts
                    if dt > 0:
                        rx_fps = 0.8 * rx_fps + 0.2 * (1.0 / dt) if rx_fps > 0 else (1.0 / dt)
                    last_frame_ts = now

                    mode_str = "QR (Grayscale)" if mode == 0 else "NO-QR (HW JPEG)"
                    res_str = RES_NAMES[res_id] if res_id < len(RES_NAMES) else f"{width}x{height}"
                    hud = (
                        f"{mode_str} | {res_str} ({width}x{height}) | {current_baud / 1e6:.2f}M | "
                        f"RX {rx_fps:.1f} fps (Cam {fps_x10 / 10.0:.1f}) | Sharp {sharp_x10 / 10.0:.1f} | Err {crc_err}"
                    )
                    last_frame_img = img
                    last_hud = hud
                    last_frame_mode = mode
                    last_win_size = get_window_client_size(win_name)
                    render_frame(win_name, img, hud, mode, last_qr, last_qr_ts)

            # Redraw immediately if user resized/maximized the window
            cur_win_size = get_window_client_size(win_name)
            if cur_win_size != last_win_size and cur_win_size[0] > 0:
                last_win_size = cur_win_size
                if last_frame_img is not None:
                    render_frame(win_name, last_frame_img, last_hud, last_frame_mode, last_qr, last_qr_ts)
                elif current_mode == 0 and last_qr_canvas is not None:
                    cv2.imshow(win_name, letterbox_to_window(win_name, last_qr_canvas))

            # Periodic status log + keep window responsive even when no frames arrive
            now = time.perf_counter()
            if now - last_stat_ts >= 1.0:
                bps = (total_bytes - last_bytes_snapshot) / (now - last_stat_ts)
                last_bytes_snapshot = total_bytes
                last_stat_ts = now
                if (frames_ok == 0 and stats_ok == 0) or args.debug:
                    print(
                        f"[STAT] rx={bps/1024:.1f} KB/s | total={total_bytes} B | "
                        f"ok={frames_ok} bad={frames_bad} crc_err={crc_err} resync_skip={resync_bytes} B"
                    )
                if frames_ok == 0 and stats_ok == 0:
                    cv2.imshow(
                        win_name,
                        letterbox_to_window(
                            win_name,
                            make_status_canvas(
                                f"Connected: {port} @ {current_baud}",
                                [
                                    f"RX rate: {bps/1024:.1f} KB/s (total {total_bytes} bytes)",
                                    f"Frames OK: {frames_ok} | Bad: {frames_bad} | CRC Err: {crc_err} | Skipped: {resync_bytes} B",
                                    f"Last msg: {last_log_line}",
                                    "Hotkeys: [m] Mode  [1-7] Res  [b] Baud  [p] Ping  [q] Quit",
                                ],
                            ),
                        ),
                    )

            key = cv2.waitKey(1) & 0xFF
            if key in (ord("q"), 27):
                break
            elif key == ord("p"):
                print("[CMD] PING")
                ser.write(b"PING\n")
            elif key == ord("s"):
                setup_mode = not setup_mode
                cmd = "SETUP:ON" if setup_mode else "SETUP:OFF"
                print(f"[CMD] {cmd}")
                ser.write(f"{cmd}\n".encode("ascii"))
            elif key == ord("i"):
                print("[CMD] STATUS")
                ser.write(b"STATUS\n")
            elif key == ord("w"):
                ssid = input("Wi-Fi SSID: ").strip()
                if ssid:
                    pw = getpass.getpass("Wi-Fi Password: ")
                    print("[CMD] WIFI:<ssid>|***")
                    ser.write(f"WIFI:{ssid}|{pw}\n".encode("utf-8"))
            elif key == ord("b"):
                if current_baud in BAUD_PRESETS:
                    next_baud = BAUD_PRESETS[(BAUD_PRESETS.index(current_baud) + 1) % len(BAUD_PRESETS)]
                else:
                    next_baud = BAUD_PRESETS[0]
                print(f"[CMD] BAUD:{next_baud}")
                ser.write(f"BAUD:{next_baud}\n".encode("ascii"))
                ser.flush()
                time.sleep(0.06)
                ser.baudrate = next_baud
                ser.reset_input_buffer()
                rx_buf.clear()
                crc_err = 0
                current_baud = next_baud
                ser.write(b"PING\n")
            elif key == ord("m"):
                next_mode = "JPEG" if current_mode == 0 else "QR"
                print(f"[CMD] MODE:{next_mode}")
                ser.write(f"MODE:{next_mode}\n".encode("ascii"))
            elif ord("1") <= key <= ord("7"):
                idx = key - ord("1")
                print(f"[CMD] RES:{RES_NAMES[idx]}")
                ser.write(f"RES:{RES_NAMES[idx]}\n".encode("ascii"))
            elif key == ord("["):
                jpeg_quality = max(10, jpeg_quality - 2)
                print(f"[CMD] Q:{jpeg_quality}")
                ser.write(f"Q:{jpeg_quality}\n".encode("ascii"))
            elif key == ord("]"):
                jpeg_quality = min(63, jpeg_quality + 2)
                print(f"[CMD] Q:{jpeg_quality}")
                ser.write(f"Q:{jpeg_quality}\n".encode("ascii"))
    finally:
        ser.close()
        cv2.destroyAllWindows()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
