#include "esp_camera.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <WebServer.h>
#include "mbedtls/gcm.h"
#include "mbedtls/sha256.h"

const char webpage[] PROGMEM = R"rawliteral(
  <!DOCTYPE html>
  <html>
  <head>
    <meta charset="UTF-8">
    <title>GATE CONFIG</title>
  </head>
  <body>
    <h1>GATE CONFIG</h1>
    server IP<br>
    <input id="inp_ip" type="tel"><br>
    WiFi SSID<br>
    <input id="inp_ssid" type="text"><br>
    WiFi password<br>
    <input id="inp_pass" type="text"><br>
    Encryption password<br>
    <input id="inp_key" type="text"><br>
    <br>
    <button id="btn_set" onclick="set()">Set configuration</button>
    <br><br>
    <button id="btn_open" onclick="openGate()">Open gate</button>
    <button id="btn_close" onclick="closeGate()">Close gate</button>
    <script>
        function set(){
            let config = {
                ip: document.getElementById('inp_ip').value,
                ssid: document.getElementById('inp_ssid').value,
                pass: document.getElementById('inp_pass').value,
                key: document.getElementById('inp_key').value
            }
            fetch('/config/set', {
                method: 'POST',
                headers: {'Content-Type': 'application/json' },
                body: JSON.stringify(config)
            });
        }
        function openGate(){ fetch('/config/open'); }
        function closeGate(){ fetch('/config/close'); }
    </script>
  </body>
  </html>
)rawliteral";

Preferences prefs;

String WIFI_SSID;
String WIFI_PASS;
String SERVER_URL;
String ENCRYPT_PASSWORD;

// Пароль по умолчанию (любая строка — хэшируется в 32-байтный AES-ключ)
const char* DEFAULT_ENCRYPT_PASSWORD = "HVZVLXPZVA3_K*ZOWl2@yeVWW+#fnz1LTQ%Mfb^y8)l!WRaKp7)4YJC9xAhhV4FH";

// 32-байтный AES-ключ (получается из пароля через SHA-256)
uint8_t AES_KEY[32];

String AP_SSID = "gate-config";
String AP_PASS = "D@nilHVZVLXPZVA3";

WebServer server(80);

#define COM_PIN 14
#define RESET_BTN 13

#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

const unsigned long SNAPSHOT_INTERVAL_MS = 1000;
unsigned long lastSnapshot = 0;
bool is_forced = false;
uint32_t time_to_close = 0;
bool operating_mode = false;
static unsigned long last_wifi_check = 0;

// ================= КРИПТОГРАФИЯ =================

// Пароль (любая строка) -> 32-байтный AES-ключ через SHA-256

void deriveAesKey(const String& password) {
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);  
    mbedtls_sha256_update(&ctx, (const unsigned char*)password.c_str(), password.length());
    mbedtls_sha256_finish(&ctx, AES_KEY);
    mbedtls_sha256_free(&ctx);
}

// AES-256-GCM encrypt: output = nonce(12) + ciphertext(len) + tag(16)
// output buffer must be at least (12 + len + 16) bytes
bool aesGcmEncrypt(const uint8_t* key, const uint8_t* plaintext, size_t len, uint8_t* output) {
    uint8_t* nonce      = output;
    uint8_t* ciphertext = output + 12;
    uint8_t* tag        = output + 12 + len;

    esp_fill_random(nonce, 12);  // случайный уникальный nonce

    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
        rc = mbedtls_gcm_crypt_and_tag(
            &ctx, MBEDTLS_GCM_ENCRYPT, len,
            nonce, 12, NULL, 0,
            plaintext, ciphertext,
            16, tag
        );
    }
    mbedtls_gcm_free(&ctx);
    return rc == 0;
}

// AES-256-GCM decrypt: input = nonce(12) + ciphertext(N) + tag(16)
// plaintext buffer must be at least (total_len - 28) bytes
bool aesGcmDecrypt(const uint8_t* key, const uint8_t* input, size_t total_len, uint8_t* plaintext) {
    if (total_len < 28) return false;  // минимум 12 nonce + 16 tag

    const uint8_t* nonce      = input;
    size_t ct_len             = total_len - 12 - 16;
    const uint8_t* ciphertext = input + 12;
    const uint8_t* tag        = input + 12 + ct_len;

    mbedtls_gcm_context ctx;
    mbedtls_gcm_init(&ctx);
    int rc = mbedtls_gcm_setkey(&ctx, MBEDTLS_CIPHER_ID_AES, key, 256);
    if (rc == 0) {
        rc = mbedtls_gcm_auth_decrypt(
            &ctx, ct_len,
            nonce, 12, NULL, 0,
            tag, 16,
            ciphertext, plaintext
        );
    }
    mbedtls_gcm_free(&ctx);
    return rc == 0;
}

// ================= КАМЕРА / ПРОЧЕЕ =================

bool initCamera() {
    camera_config_t config;
    config.ledc_channel = LEDC_CHANNEL_0;
    config.ledc_timer   = LEDC_TIMER_0;
    config.pin_d0       = Y2_GPIO_NUM;
    config.pin_d1       = Y3_GPIO_NUM;
    config.pin_d2       = Y4_GPIO_NUM;
    config.pin_d3       = Y5_GPIO_NUM;
    config.pin_d4       = Y6_GPIO_NUM;
    config.pin_d5       = Y7_GPIO_NUM;
    config.pin_d6       = Y8_GPIO_NUM;
    config.pin_d7       = Y9_GPIO_NUM;
    config.pin_xclk     = XCLK_GPIO_NUM;
    config.pin_pclk     = PCLK_GPIO_NUM;
    config.pin_vsync    = VSYNC_GPIO_NUM;
    config.pin_href     = HREF_GPIO_NUM;
    config.pin_sscb_sda = SIOD_GPIO_NUM;
    config.pin_sscb_scl = SIOC_GPIO_NUM;
    config.pin_pwdn     = PWDN_GPIO_NUM;
    config.pin_reset    = RESET_GPIO_NUM;
    config.xclk_freq_hz = 20000000;
    config.pixel_format = PIXFORMAT_JPEG;
    config.frame_size   = FRAMESIZE_VGA;
    config.jpeg_quality = 12;
    config.fb_count     = 2;
    config.grab_mode    = CAMERA_GRAB_LATEST;

    esp_err_t err = esp_camera_init(&config);
    if (err != ESP_OK) {
        Serial.printf("Camera init failed: 0x%x\n", err);
        return false;
    }
    return true;
}

void prefs_reset() {
    prefs.begin("gate", false);
    prefs.putString("server_ip", "");
    prefs.putString("ssid", "");
    prefs.putString("pass", "");
    prefs.putString("key", "");
    prefs.end();
    ESP.restart();
}

bool sendSnapshot() {
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) {
        Serial.println("Camera capture failed");
        return false;
    }

    // Состояние шлагбаума (пока в заголовке — в следующем шаге перенесём в тело)
    JsonDocument gateState;
    gateState["state"] = digitalRead(COM_PIN) ? "open" : "closed";
    gateState["mode"]  = is_forced ? "manual" : "auto";
    String gateStateJSON;
    serializeJson(gateState, gateStateJSON);

    // Шифруем JPEG
    size_t enc_len = 12 + fb->len + 16;
    uint8_t* enc_buf = (uint8_t*)malloc(enc_len);
    if (!enc_buf) {
        Serial.println("malloc failed");
        esp_camera_fb_return(fb);
        return false;
    }
    if (!aesGcmEncrypt(AES_KEY, fb->buf, fb->len, enc_buf)) {
        Serial.println("Encryption failed");
        free(enc_buf);
        esp_camera_fb_return(fb);
        return false;
    }

    HTTPClient http;
    http.begin(SERVER_URL);
    http.setTimeout(5000);
    http.addHeader("Content-Type", "application/octet-stream");
    http.addHeader("X-Gate-State", gateStateJSON);

    int code = http.POST(enc_buf, enc_len);
    free(enc_buf);

    Serial.printf("POST enc %u bytes -> HTTP %d\n", (unsigned)enc_len, code);

    if (code == 200) {
        int resp_size = http.getSize();
        Serial.printf("resp_size: %d\n", resp_size);

        if (resp_size > 28 && resp_size <= 512) {
            uint8_t resp_buf[512];
            WiFiClient* stream = http.getStreamPtr();
            size_t read = 0;
            unsigned long deadline = millis() + 5000;
            while (read < (size_t)resp_size && millis() < deadline) {
                if (stream->available()) {
                    read += stream->readBytes(resp_buf + read, resp_size - read);
                } else {
                    delay(1);
                }
            }

            if (read == (size_t)resp_size) {
                uint8_t plain_buf[512];
                if (aesGcmDecrypt(AES_KEY, resp_buf, resp_size, plain_buf)) {
                    size_t plain_len = resp_size - 28;

                    JsonDocument doc;
                    DeserializationError err = deserializeJson(doc, plain_buf, plain_len);
                    if (!err) {
                        String command = doc["command"] | "wait";
                        int timeout = doc["timeout"] | 5000;
                        Serial.printf("cmd: %s, timeout: %d\n", command.c_str(), timeout);

                        if (command == "reset") {
                            prefs_reset();
                        } else if (command == "open") {
                            digitalWrite(COM_PIN, 1);
                            if (timeout == 0) {
                                is_forced = true;
                            } else {
                                time_to_close = millis() + timeout;
                                is_forced = false;
                            }
                        } else if (command == "close") {
                            digitalWrite(COM_PIN, 0);
                            if (timeout == 0) {
                                is_forced = true;
                            } else {
                                is_forced = false;
                            }
                        } else if (command == "wait") {
                            is_forced = false;
                        }

                    } else {
                        Serial.printf("JSON err: %s\n", err.c_str());
                    }
                } else {
                    Serial.println("Decrypt failed (tag mismatch)");
                }
            } else {
                Serial.printf("Read incomplete: %zu/%d\n", read, resp_size);
            }
        } else {
            Serial.printf("Bad resp_size: %d\n", resp_size);
        }
    } else if (code > 0) {
        Serial.printf("HTTP %d\n", code);
    } else {
        Serial.printf("  err: %s\n", http.errorToString(code).c_str());
    }

    http.end();
    esp_camera_fb_return(fb);
    return code == 200;
}

void setup() {
    pinMode(COM_PIN, OUTPUT);
    pinMode(RESET_BTN, INPUT_PULLUP);
    Serial.begin(115200);
    Serial.println(digitalRead(RESET_BTN));
    delay(500);

    if (digitalRead(RESET_BTN) == LOW) {
        prefs_reset();
    }

    // Читаем все настройки одной сессией Preferences
    prefs.begin("gate", true);
    String p_server_ip = prefs.getString("server_ip", "");
    WIFI_SSID = prefs.getString("ssid", "");
    WIFI_PASS = prefs.getString("pass", "");
    ENCRYPT_PASSWORD = prefs.getString("key", "");
    prefs.end();

    // Если ключ не задан — берём дефолтный
    if (ENCRYPT_PASSWORD.isEmpty()) {
        ENCRYPT_PASSWORD = DEFAULT_ENCRYPT_PASSWORD;
    }
    // Пароль -> 32-байтный AES-ключ
    deriveAesKey(ENCRYPT_PASSWORD);

    Serial.printf("Encryption password: %s\n", ENCRYPT_PASSWORD.c_str());
    Serial.print("AES key (hex): ");
    for (int i = 0; i < 32; i++) Serial.printf("%02x", AES_KEY[i]);
    Serial.println();

    if (p_server_ip.isEmpty() || WIFI_SSID.isEmpty()) {
        operating_mode = false;
        WiFi.mode(WIFI_AP);
        WiFi.softAP(AP_SSID.c_str(), AP_PASS.c_str());

        Serial.println("\nconfig mode");
        Serial.println(WiFi.softAPIP());

        server.on("/", []() {
            server.send(200, "text/html", webpage);
        });
        server.on("/config/open", []() {
            digitalWrite(COM_PIN, 1);
            server.send(200);
        });
        server.on("/config/close", []() {
            digitalWrite(COM_PIN, 0);
            server.send(200);
        });
        server.on("/config/set", HTTP_POST, []() {
            if (!server.hasArg("plain")) {
                server.send(400, "text/plain", "body not received");
                return;
            }
            JsonDocument json_config_resolver;
            DeserializationError error = deserializeJson(json_config_resolver, server.arg("plain"));
            if (!error) {
                prefs.begin("gate", false);
                prefs.putString("server_ip", json_config_resolver["ip"].as<String>());
                prefs.putString("ssid", json_config_resolver["ssid"].as<String>());
                prefs.putString("pass", json_config_resolver["pass"].as<String>());
                prefs.putString("key", json_config_resolver["key"].as<String>());
                prefs.end();
                server.send(200, "application/json", "{\"status\":\"ok\"}");
                delay(200);
                ESP.restart();
            } else {
                server.send(400, "application/json", "{\"status\":\"error\",\"msg\":\"bad json\"}");
            }
        });

        server.begin();
    } else {
        operating_mode = true;
        Serial.println("\nESP32-CAM -> server");
        SERVER_URL = "http://" + p_server_ip + ":8080/upload";

        if (!initCamera()) {
            Serial.println("Halt: camera failed");
            while (true) delay(1000);
        }

        WiFi.mode(WIFI_STA);
        WiFi.begin(WIFI_SSID.c_str(), WIFI_PASS.c_str());
        Serial.print("Connecting to WiFi");
        int setup_timeout = 40;  // 40 * 500ms = 20 секунд
        while (WiFi.status() != WL_CONNECTED && setup_timeout > 0) {
            delay(500);
            Serial.print(".");
            setup_timeout--;
        }
        if (WiFi.status() != WL_CONNECTED) {
            Serial.println("\nWiFi failed → config mode");
            prefs_reset();
        }
        Serial.printf("\nConnected. IP: %s\n", WiFi.localIP().toString().c_str());
        Serial.printf("Target server: %s\n", SERVER_URL);
    }
}


void () {
    if (operating_mode) {
        if (millis() - last_wifi_check > 10000) {
            last_wifi_check = millis();
            if (WiFi.status() != WL_CONNECTED) {
                Serial.println("WiFi lost, reconnecting...");
                WiFi.reconnect();
            }
        }
        if (millis() - lastSnapshot >= SNAPSHOT_INTERVAL_MS) {
            lastSnapshot = millis();
            sendSnapshot();
        }
        if ((long)(millis() - time_to_close) >= 0 && !is_forced) {
            digitalWrite(COM_PIN, 0);
        }
    } else {
        server.handleClient();
    }
}


