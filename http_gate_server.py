from utils.recognition import recognition, ALLOWED_CHARS
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
from datetime import datetime, timedelta
import os
import re
import numpy as np
import cv2
import json
import easyocr
from ultralytics import YOLO
from cryptography.hazmat.primitives.ciphers.aead import AESGCM
import hashlib
import threading
from datetime import datetime, timedelta

config = {
  "timeout": 10000,
  "port": 8080,
  "white_list":[],
  "image_validity_period": 60,
}

OPEN_COMMAND = "open"
CLOSE_COMMAND = "close"
WAIT_COMMAND = "wait"

WORK_DIR = os.getcwd()

yolo = None
ocr = None

latest_jpeg = None
latest_plate = ""

gate_state = None
gate_mode = None
last_update = None

is_forced = False
forced_responce = None

ESP_ENCRYPT_PASSWORD = "HVZVLXPZVA3_K*ZOWl2@yeVWW+#fnz1LTQ%Mfb^y8)l!WRaKp7)4YJC9xAhhV4FH"
AES_KEY = hashlib.sha256(ESP_ENCRYPT_PASSWORD.encode("utf-8")).digest()

ANDROID_ENCRYPT_PASSWORD = "HVZVLXPZVA3_YVNKw0(07UU$B6-+&%1Ht#Qvyn85B@kbMIjcU3_UQ^zo8_^3Zysw"
ANDROID_KEY = hashlib.sha256(ANDROID_ENCRYPT_PASSWORD.encode("utf-8")).digest()

REPORTS_DIR = os.path.join(WORK_DIR, "files", "reports")
REPORTS_COOLDOWN_SEC = 30

_report_lock = threading.Lock()
_last_report = {} 

# шифрование

def decrypt_blob(blob: bytes, e_key) -> bytes:
    if len(blob) < 28:
        raise ValueError("Blob too short")
    nonce = blob[:12]
    ct_and_tag = blob[12:]  
    aesgcm = AESGCM(e_key)
    print("decrypted succesfully")
    return aesgcm.decrypt(nonce, ct_and_tag, None) 

def encrypt_blob(plaintext: bytes, e_key) -> bytes:
    nonce = os.urandom(12)
    aesgcm = AESGCM(e_key)
    return nonce + aesgcm.encrypt(nonce, plaintext, None)

# конфиг

def load_config(path = os.path.join(WORK_DIR, "files", "config.json")):
    try:
        with open(path, "r", encoding="utf-8") as f:
            user_cfg = json.load(f)
    except FileNotFoundError:
        user_cfg = {}
    except json.JSONDecodeError as e:
        print(f"[!] Broken config: {e}, using defaults")
        user_cfg = {}

    cfg = {**config, **user_cfg}

    if (cfg != user_cfg):
        set_config_file(cfg)

    return cfg

def set_config_file(config, path = os.path.join(WORK_DIR, "files", "config.json")):
    try:
        with open(path, "w", encoding="utf-8") as f:
            f.write(json.dumps(config, indent=2))
    except Exception:
        pass

def _report_path(when: datetime) -> str:
    os.makedirs(REPORTS_DIR, exist_ok=True)
    return os.path.join(REPORTS_DIR, f"plates-{when.date().isoformat()}.jsonl")

def append_report(plate: str, result: str = "open") -> bool:
    """Возвращает True, если запись реально произошла (полезно для отладки)."""
    now = datetime.now().astimezone()

    with _report_lock:
        last = _last_report.get(plate)
        if last is not None and (now - last).total_seconds() < REPORTS_COOLDOWN_SEC:
            return False

        entry = {"ts": now.isoformat(timespec="seconds"),
                 "plate": plate, "result": result}
        line = json.dumps(entry, ensure_ascii=False) + "\n"
        try:
            with open(_report_path(now), "a", encoding="utf-8") as f:
                f.write(line)
        except OSError as e:
            print(f"[!] report write failed: {e}")
            return False

        _last_report[plate] = now
        return True

def read_reports(days: int = 3, limit: int = 200):
    today = datetime.now().date()
    entries = []
    for i in range(days):
        d = today - timedelta(days=i)
        path = os.path.join(REPORTS_DIR, f"plates-{d.isoformat()}.jsonl")
        if not os.path.exists(path):
            continue
        with _report_lock:
            with open(path, "r", encoding="utf-8") as f:
                for line in f:
                    line = line.strip()
                    if not line:
                        continue
                    try:
                        entries.append(json.loads(line))
                    except json.JSONDecodeError:
                        continue  
    entries.sort(key=lambda e: e["ts"])
    return entries[-limit:]

# handler

class Handler(BaseHTTPRequestHandler):
    def _send_encrypted(self, plaintext: bytes, e_key, code: int = 200):
        blob = encrypt_blob(plaintext, e_key)
        self.send_response(code)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(len(blob)))
        self.end_headers()
        print("encrypted message have been sent")
        self.wfile.write(blob)

    def _send_json(self, obj, key, code = 200):
        body = json.dumps(obj).encode()
        self._send_encrypted(body, key, code)

    def _check_post_request(self):
        length = int(self.headers.get("Content-Length", 0)) 
        if length == 0:
            self._send_encrypted(b'{"error":"empty_body"}', ANDROID_KEY, 400)
            return None

        body = self.rfile.read(length)
        try:
            plaintext = AESGCM(ANDROID_KEY).decrypt(body[:12], body[12:], None)
            req = json.loads(plaintext)
        except Exception as e:
            print(f"[!] /command decrypt failed: {e}")
            self.send_response(400)
            self.end_headers()
            return None

        return req

    def do_POST(self):
        global forced_responce, is_forced, latest_plate

        if self.path == "/upload":
            length = int(self.headers.get("Content-Length", 0))
            if length == 0:
                self._send_encrypted(b'{"error":"empty_body"}', ANDROID_KEY, 400)
                return

            body = self.rfile.read(length)
  
            try:
                data = decrypt_blob(body, AES_KEY)
            except Exception as e:
                print(f"[!] /upload decrypt failed: {e}")
                self.send_response(400)
                self.end_headers()
                return

            if not (data[:2] == b"\xff\xd8" and data[-2:] == b"\xff\xd9"):
                print(f"[!] Not JPEG: {len(data)} bytes")
                self.send_response(400)
                self.end_headers()
                return

            global gate_state, gate_mode, last_update, latest_jpeg

            state_hdr = self.headers.get("X-Gate-State")
            if state_hdr:
                try:
                    st = json.loads(state_hdr)
                    gate_state = st.get("state", "unknown")
                    gate_mode = st.get("mode", "unknown")
                    last_update = datetime.now()
                except json.JSONDecodeError:
                    pass
                except AttributeError:
                    pass

            path = os.path.join(WORK_DIR, "files", "latest.jpg")
            with open(path, "wb") as f:
                f.write(data)

            latest_jpeg = data

            if is_forced and forced_responce is not None:
                self._send_json(forced_responce, AES_KEY)
            else:
                arr = np.frombuffer(data, dtype=np.uint8)
                img = cv2.imdecode(arr, cv2.IMREAD_COLOR)

                gates_command = WAIT_COMMAND
                plate, img_recognized = recognition(img, 
                                                    yolo=yolo,
                                                    ocr=ocr,
                                                    conf=0.5)

                if plate != "":
                    _, jpeg = cv2.imencode('.jpg', img_recognized, [cv2.IMWRITE_JPEG_QUALITY, 80])
                    latest_jpeg = jpeg.tobytes()
                
                if plate != "":
                    if plate in config.get("white_list"):
                        gates_command = OPEN_COMMAND
                        latest_plate = "+" + plate
                        append_report(plate)
                    else:
                        latest_plate = "-" + plate
                else:
                    latest_plate = "none"
        
                response = {
                    "command": gates_command, 
                    "timeout": config.get("timeout"),
                }

                self._send_json(response, AES_KEY)

        elif self.path == "/command":           
            req = self._check_post_request()
            if req is None:
                return

            action = req.get("action", "")
            if action == "auto":
                forced_responce = None
                is_forced = False
            elif action in ("open", "close"):
                forced_responce = {"command": action, "timeout": 0}
                is_forced = True
            else:
                self.send_response(400)
                self.end_headers()
                return

            resp = json.dumps({
                "ok": True,
                "mode": "manual" if is_forced else "auto"
            }).encode()
            self._send_encrypted(resp, ANDROID_KEY)

        elif self.path == "/config_set":
            req = self._check_post_request()
            
            try:
                timeout = int(req.get("timeout"))
            except (TypeError, ValueError):
                self._send_encrypted(b'{"error":"bad_timeout"}', ANDROID_KEY, 400)
                return

            if timeout <= 0:
                self._send_encrypted(b'{"error":"timeout_must_be_positive"}', ANDROID_KEY, 400)
                return

            if config["timeout"] != timeout:
                config["timeout"] = timeout
                set_config_file(config)

            resp = json.dumps({
                "ok": True
            }).encode()
            self._send_encrypted(resp, ANDROID_KEY)

        elif self.path == "/white_list_add":
            req = self._check_post_request()
            plate = req.get("add", "")

            p_length = len(plate)
            if p_length != 6:
                if p_length == 0:
                    err_msg = "plate_is_empty"
                elif p_length < 6:
                    err_msg = "plate_is_too_short"
                elif p_length > 6:
                    err_msg = "plate_is_too_long"
                self._send_encrypted(b'{"error":"'+ err_msg + '"}', ANDROID_KEY, 400)
                return

            for p in plate:
                if p not in ALLOWED_CHARS:
                    self._send_encrypted(b'{"error":"wrong_char_in_plate"}', ANDROID_KEY, 400)
                    return

            if not re.match(r'^[A-Z]\d{3}[A-Z]{2}$', plate):
                self._send_encrypted(b'{"error":"wrong_format_of_plate"}', ANDROID_KEY, 400)
                return

            plates = config["white_list"]
            if not plate in plates:
                plates.append(plate)
                config["white_list"] = plates
                set_config_file(config)

            resp = json.dumps({
                "ok": True
            }).encode()
            self._send_encrypted(resp, ANDROID_KEY)

        elif self.path == "/white_list_delete":
            req = self._check_post_request()
            plate = req.get("delete", "")

            plates = config["white_list"]
            if not plate in plates:
                self._send_encrypted(b'{"error":"plate_is_not_in_white_list"}', ANDROID_KEY, 400)
                return

            plates.remove(plate)
            config["white_list"] = plates
            set_config_file(config)

            resp = json.dumps({
                "ok": True
            }).encode()
            self._send_encrypted(resp, ANDROID_KEY)
        
        else:
            self.send_response(404)
            self.end_headers()
            return

    def do_GET(self):
        global latest_jpeg, latest_plate
        if self.path == "/camera":
            img = latest_jpeg
            if img is None:
                self.send_response(503)
                self.end_headers()
                return
            
            if last_update is not None:
                update_delta = datetime.now() - last_update
                update_delta_sec = int(update_delta.total_seconds())
            else:
                update_delta_sec = -2

            if gate_mode == "manual":
                latest_plate = "manual"
            elif (update_delta_sec > config.get("image_validity_period")):
                latest_plate = "e503"

            gate_state_response = {
                "state": gate_state,
                "mode": gate_mode,
                "last_update": update_delta_sec,
                "info": latest_plate
            }
            state_json  = json.dumps(gate_state_response).encode()

            payload = len(state_json).to_bytes(4, "big") + state_json + img
        
            self._send_encrypted(payload, ANDROID_KEY)

        elif self.path == "/config_get":
            chosen_config = {
                "timeout": config.get("timeout"),
            }
            self._send_json(chosen_config, ANDROID_KEY)

        elif self.path == "/white_list_get":
            chosen_config = {
                "white_list": config.get("white_list"),
            }
            self._send_json(chosen_config, ANDROID_KEY)

        elif self.path == "/reports":
            self._send_json({"entries": read_reports()}, ANDROID_KEY)

        else:
            self.send_response(404)
            self.end_headers()

    def log_message(self, fmt, *args):
        # Отключаем дефолтный лог
        pass

if __name__ == "__main__":
    print ("\n=========== HTTP GATE SERVER ===========")
    config = load_config()

    yolo = YOLO(os.path.join(WORK_DIR, "utils", "best.pt"))
    ocr = easyocr.Reader(['en'] , gpu=False) # gpu=True, если есть видеокарта NVIDIA

    HOST, PORT = "0.0.0.0", config.get("port")
    print(f"Listening on http://{HOST}:{PORT}/upload")
    ThreadingHTTPServer((HOST, PORT), Handler).serve_forever()