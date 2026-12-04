#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <driver/i2s.h>
#include <esp_system.h>
#include <time.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "../angy_fish.h"
#include "../phrases.h"
#include "broker_ca.h"

namespace {

constexpr char DEVICE_ID[] = "angyfish-01";
constexpr char NVS_NAMESPACE[] = "angyfish";
constexpr uint16_t MQTT_PORT = 8883;
constexpr uint32_t MIC_SAMPLE_RATE = 16000;
constexpr uint32_t MQTT_RETRY_START_MS = 1000;
constexpr uint32_t MQTT_RETRY_MAX_MS = 30000;
constexpr uint32_t WIFI_RETRY_MS = 20000;
constexpr uint32_t HEARTBEAT_MS = 60000;
constexpr uint32_t LOUDNESS_PUBLISH_ARMED_MS = 200;
constexpr uint32_t LOUDNESS_PUBLISH_PAUSED_MS = 1000;
constexpr uint32_t BOOT_QUIET_MS = 5000;
constexpr uint32_t MIN_EVENT_GAP_MS = 5000;
constexpr uint32_t POST_SPEECH_QUIET_MS = 2500;
constexpr float LOUD_RATIO = 2.2f;
constexpr float LOUD_FLOOR = 0.004f;
constexpr float LOUD_HOLD_MS = 120.0f;
constexpr char DEFAULT_MQTT_HOST[] = "l01d7130.ala.us-east-1.emqxsl.com";

constexpr gpio_num_t MIC_BCLK_PIN = GPIO_NUM_26;
constexpr gpio_num_t MIC_WS_PIN = GPIO_NUM_25;
constexpr gpio_num_t MIC_DATA_PIN = GPIO_NUM_33;
constexpr gpio_num_t SPEAKER_BCLK_PIN = GPIO_NUM_19;
constexpr gpio_num_t SPEAKER_WS_PIN = GPIO_NUM_18;
constexpr gpio_num_t SPEAKER_DATA_PIN = GPIO_NUM_21;
constexpr uint8_t MOUTH_FORWARD_PIN = 32;
constexpr uint8_t MOUTH_REVERSE_PIN = 14;
constexpr uint8_t HEAD_FORWARD_PIN = 23;
constexpr uint8_t HEAD_REVERSE_PIN = 22;
constexpr uint8_t STATUS_LED_PIN = 2;

constexpr uint8_t MOUTH_FORWARD_CHANNEL = 0;
constexpr uint8_t MOUTH_REVERSE_CHANNEL = 1;
constexpr uint8_t HEAD_FORWARD_CHANNEL = 2;
constexpr uint8_t HEAD_REVERSE_CHANNEL = 3;

constexpr i2s_port_t MIC_I2S_PORT = I2S_NUM_0;
constexpr i2s_port_t SPEAKER_I2S_PORT = I2S_NUM_1;
constexpr char MQTT_TOPIC_BASE[] = "angyfish";

struct Credentials {
  String wifiSsid;
  String wifiPassword;
  String mqttHost;
  String mqttUser;
  String mqttPassword;
};

struct MotorPulse {
  uint8_t channelForward;
  uint8_t channelReverse;
  bool active{false};
  uint32_t stopAt{0};
};

Credentials credentials;
Preferences preferences;
WiFiClientSecure tlsClient;
PubSubClient mqttClient(tlsClient);

MotorPulse mouthPulse{MOUTH_FORWARD_CHANNEL, MOUTH_REVERSE_CHANNEL};
MotorPulse headPulse{HEAD_FORWARD_CHANNEL, HEAD_REVERSE_CHANNEL};

bool micReady = false;
bool speakerReady = false;
bool talking = false;
bool mouthOpen = false;
uint32_t rearmAtMs = BOOT_QUIET_MS;
uint32_t sequenceNumber = 0;
uint32_t interactionsToday = 0;
uint32_t lastWifiAttemptMs = 0;
uint32_t lastMqttAttemptMs = 0;
uint32_t mqttBackoffMs = MQTT_RETRY_START_MS;
uint32_t lastHeartbeatMs = 0;
uint32_t lastLoudnessPublishMs = 0;
uint32_t lastMouthPulseMs = 0;
uint32_t mouthOpenedAtMs = 0;
uint32_t audioDrainStartedMs = 0;
uint32_t lastDayKey = 0;
float mouthEnvelope = 0.0f;
String topicPrefix;
String mqttClientId;

String readSerialLine(uint32_t timeoutMs = 0, size_t maxLength = 128) {
  String line;
  const uint32_t start = millis();
  while (timeoutMs == 0 || millis() - start < timeoutMs) {
    while (Serial.available()) {
      const char c = static_cast<char>(Serial.read());
      if (c == '\r') continue;
      if (c == '\n') {
        line.trim();
        return line;
      }
      if (line.length() < maxLength) line += c;
    }
    delay(5);
  }
  return String();
}

String ask(const char *prompt) {
  Serial.print(prompt);
  Serial.print(' ');
  String value = readSerialLine();
  Serial.println();
  return value;
}

String cleanHost(String host) {
  host.trim();
  if (host.startsWith("mqtts://")) host.remove(0, 8);
  if (host.startsWith("ssl://")) host.remove(0, 6);
  const int slash = host.indexOf('/');
  if (slash >= 0) host.remove(slash);
  const int colon = host.indexOf(':');
  if (colon >= 0) host.remove(colon);
  return host;
}

bool loadCredentials() {
  if (!preferences.begin(NVS_NAMESPACE, true)) return false;
  credentials.wifiSsid = preferences.getString("wifi_ssid", "");
  credentials.wifiPassword = preferences.getString("wifi_pass", "");
  credentials.mqttHost = preferences.getString("mqtt_host", "");
  credentials.mqttUser = preferences.getString("mqtt_user", "");
  credentials.mqttPassword = preferences.getString("mqtt_pass", "");
  sequenceNumber = preferences.getUInt("seq", 0);
  preferences.end();
  return !credentials.wifiSsid.isEmpty() &&
         !credentials.mqttHost.isEmpty() &&
         !credentials.mqttUser.isEmpty();
}

bool saveCredentials() {
  if (!preferences.begin(NVS_NAMESPACE, false)) {
    Serial.println("ERROR: Could not open NVS to save credentials.");
    return false;
  }
  bool saved = true;
  saved &= preferences.putString("wifi_ssid", credentials.wifiSsid) > 0;
  saved &= preferences.putString("wifi_pass", credentials.wifiPassword) > 0;
  saved &= preferences.putString("mqtt_host", credentials.mqttHost) > 0;
  saved &= preferences.putString("mqtt_user", credentials.mqttUser) > 0;
  saved &= preferences.putString("mqtt_pass", credentials.mqttPassword) > 0;
  preferences.putUInt("seq", sequenceNumber);
  preferences.end();
  if (!saved) Serial.println("ERROR: NVS did not save all credentials.");
  return saved;
}

void forgetCredentials() {
  if (preferences.begin(NVS_NAMESPACE, false)) {
    preferences.clear();
    preferences.end();
  }
  credentials = Credentials();
  Serial.println("Angy Fish credentials erased from NVS.");
}

void provisionCredentials() {
  Serial.println("\n=== Angy Fish serial setup ===");
  Serial.println("Credentials are stored in this board's NVS (not encrypted).");
  do {
    credentials.wifiSsid = ask("Wi-Fi SSID:");
  } while (credentials.wifiSsid.isEmpty());
  credentials.wifiPassword = ask("Wi-Fi password (blank for open network):");
  String host = ask("MQTT TLS host (Enter for project default):");
  if (host.isEmpty()) host = DEFAULT_MQTT_HOST;
  credentials.mqttHost = cleanHost(host);
  do {
    credentials.mqttUser = ask("MQTT username:");
  } while (credentials.mqttUser.isEmpty());
  credentials.mqttPassword = ask("MQTT password:");
  if (saveCredentials()) {
    Serial.println("Credentials saved to NVS; values were not printed.");
  }
}

bool provisionWifiCredentials() {
  Serial.println("\n=== Wi-Fi-only setup ===");
  const String previousSsid = credentials.wifiSsid;
  const String previousPassword = credentials.wifiPassword;

  String ssid;
  do {
    ssid = ask("New Wi-Fi SSID:");
  } while (ssid.isEmpty());
  const String password = ask("New Wi-Fi password (blank for open network):");

  credentials.wifiSsid = ssid;
  credentials.wifiPassword = password;
  if (!saveCredentials()) {
    credentials.wifiSsid = previousSsid;
    credentials.wifiPassword = previousPassword;
    Serial.println("ERROR: Wi-Fi credentials were not saved.");
    return false;
  }

  Serial.println("Wi-Fi credentials saved; MQTT settings were left unchanged.");
  return true;
}

void setupCredentials() {
  Serial.println("Type PROVISION, WIFI, or FORGET within 3 seconds to manage credentials.");
  String command = readSerialLine(3000);
  command.toUpperCase();
  if (command == "PROVISION" || command == "WIFI" || command == "FORGET") {
    Serial.println("Type YES within 10 seconds to confirm:");
    String confirmation = readSerialLine(10000);
    confirmation.toUpperCase();
    if (confirmation != "YES") {
      Serial.println("Credential maintenance cancelled.");
      command = "";
    }
  }

  bool haveCredentials = loadCredentials();
  if (command == "FORGET") {
    forgetCredentials();
    haveCredentials = false;
  }
  if (command == "PROVISION") {
    provisionCredentials();
  } else if (command == "WIFI" && haveCredentials) {
    if (provisionWifiCredentials()) {
      Serial.println("Restarting with the new Wi-Fi network...");
      delay(250);
      ESP.restart();
    }
  } else if (!haveCredentials) {
    Serial.println("No saved credentials. Enter them now.");
    provisionCredentials();
  } else {
    Serial.println("Credentials loaded from NVS (values redacted).");
  }
}

bool installI2S(i2s_port_t port, i2s_config_t &config,
                const i2s_pin_config_t &pins) {
  esp_err_t error = i2s_driver_install(port, &config, 0, nullptr);
  if (error != ESP_OK) {
    Serial.printf("I2S driver install failed on port %d: %s\n",
                  static_cast<int>(port), esp_err_to_name(error));
    return false;
  }
  error = i2s_set_pin(port, &pins);
  if (error != ESP_OK) {
    Serial.printf("I2S pin setup failed on port %d: %s\n",
                  static_cast<int>(port), esp_err_to_name(error));
    i2s_driver_uninstall(port);
    return false;
  }
  i2s_zero_dma_buffer(port);
  return true;
}

bool setupAudio() {
  i2s_config_t micConfig = {};
  micConfig.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_RX);
  micConfig.sample_rate = MIC_SAMPLE_RATE;
  micConfig.bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT;
  micConfig.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  micConfig.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  micConfig.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  micConfig.dma_buf_count = 4;
  micConfig.dma_buf_len = 256;
  micConfig.use_apll = false;
  micConfig.tx_desc_auto_clear = false;
  micConfig.fixed_mclk = 0;

  i2s_pin_config_t micPins = {};
  micPins.bck_io_num = MIC_BCLK_PIN;
  micPins.ws_io_num = MIC_WS_PIN;
  micPins.data_out_num = I2S_PIN_NO_CHANGE;
  micPins.data_in_num = MIC_DATA_PIN;
  micReady = installI2S(MIC_I2S_PORT, micConfig, micPins);

  i2s_config_t speakerConfig = {};
  speakerConfig.mode = static_cast<i2s_mode_t>(I2S_MODE_MASTER | I2S_MODE_TX);
  speakerConfig.sample_rate = MIC_SAMPLE_RATE;
  speakerConfig.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
  speakerConfig.channel_format = I2S_CHANNEL_FMT_ONLY_LEFT;
  speakerConfig.communication_format = I2S_COMM_FORMAT_STAND_I2S;
  speakerConfig.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
  speakerConfig.dma_buf_count = 8;
  speakerConfig.dma_buf_len = 256;
  speakerConfig.use_apll = false;
  speakerConfig.tx_desc_auto_clear = true;
  speakerConfig.fixed_mclk = 0;

  i2s_pin_config_t speakerPins = {};
  speakerPins.bck_io_num = SPEAKER_BCLK_PIN;
  speakerPins.ws_io_num = SPEAKER_WS_PIN;
  speakerPins.data_out_num = SPEAKER_DATA_PIN;
  speakerPins.data_in_num = I2S_PIN_NO_CHANGE;
  speakerReady = installI2S(SPEAKER_I2S_PORT, speakerConfig, speakerPins);

  Serial.println(micReady ? "INMP441 microphone ready." : "INMP441 unavailable.");
  Serial.println(speakerReady ? "I2S speaker ready." : "I2S speaker unavailable.");
  return micReady && speakerReady;
}

void setupMotors() {
  pinMode(STATUS_LED_PIN, OUTPUT);
  digitalWrite(STATUS_LED_PIN, LOW);
  ledcSetup(MOUTH_FORWARD_CHANNEL, 20000, 8);
  ledcSetup(MOUTH_REVERSE_CHANNEL, 20000, 8);
  ledcSetup(HEAD_FORWARD_CHANNEL, 20000, 8);
  ledcSetup(HEAD_REVERSE_CHANNEL, 20000, 8);
  ledcAttachPin(MOUTH_FORWARD_PIN, MOUTH_FORWARD_CHANNEL);
  ledcAttachPin(MOUTH_REVERSE_PIN, MOUTH_REVERSE_CHANNEL);
  ledcAttachPin(HEAD_FORWARD_PIN, HEAD_FORWARD_CHANNEL);
  ledcAttachPin(HEAD_REVERSE_PIN, HEAD_REVERSE_CHANNEL);
  ledcWrite(MOUTH_FORWARD_CHANNEL, 0);
  ledcWrite(MOUTH_REVERSE_CHANNEL, 0);
  ledcWrite(HEAD_FORWARD_CHANNEL, 0);
  ledcWrite(HEAD_REVERSE_CHANNEL, 0);
}

void driveMotor(const MotorPulse &motor, bool forward, uint8_t duty) {
  ledcWrite(motor.channelForward, forward ? duty : 0);
  ledcWrite(motor.channelReverse, forward ? 0 : duty);
}

void stopMotor(const MotorPulse &motor) {
  ledcWrite(motor.channelForward, 0);
  ledcWrite(motor.channelReverse, 0);
}

void pulseMotor(MotorPulse &motor, bool forward, uint8_t duty,
                uint32_t durationMs) {
  driveMotor(motor, forward, duty);
  motor.active = true;
  motor.stopAt = millis() + durationMs;
}

void serviceMotorPulses() {
  const uint32_t now = millis();
  if (mouthPulse.active && static_cast<int32_t>(now - mouthPulse.stopAt) >= 0) {
    stopMotor(mouthPulse);
    mouthPulse.active = false;
  }
  if (headPulse.active && static_cast<int32_t>(now - headPulse.stopAt) >= 0) {
    stopMotor(headPulse);
    headPulse.active = false;
  }
}

String topic(const char *suffix) {
  return topicPrefix + "/" + suffix;
}

String makeTimestamp() {
  const time_t now = time(nullptr);
  if (now < 1700000000) return String();
  struct tm utc;
  gmtime_r(&now, &utc);
  char value[24];
  strftime(value, sizeof(value), "%Y-%m-%dT%H:%M:%SZ", &utc);
  return String(value);
}

void publishInteraction(float rms) {
  if (!mqttClient.connected()) {
    Serial.println("WARNING: MQTT is offline; interaction was not published.");
    return;
  }
  const String timestamp = makeTimestamp();
  char payload[256];
  if (timestamp.isEmpty()) {
    snprintf(payload, sizeof(payload),
             "{\"type\":\"interaction\",\"device_id\":\"%s\",\"ts\":null,"
             "\"mic_rms\":%.6f,\"seq\":%lu}",
             DEVICE_ID, rms, static_cast<unsigned long>(sequenceNumber));
  } else {
    snprintf(payload, sizeof(payload),
             "{\"type\":\"interaction\",\"device_id\":\"%s\",\"ts\":\"%s\","
             "\"mic_rms\":%.6f,\"seq\":%lu}",
             DEVICE_ID, timestamp.c_str(), rms,
             static_cast<unsigned long>(sequenceNumber));
  }
  if (!mqttClient.publish(topic("interaction").c_str(), payload, false)) {
    Serial.println("WARNING: MQTT rejected the interaction publish.");
  }
}

void publishHeartbeat() {
  if (!mqttClient.connected()) return;
  const String timestamp = makeTimestamp();
  char payload[256];
  const int rssi = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
  if (timestamp.isEmpty()) {
    snprintf(payload, sizeof(payload),
             "{\"type\":\"heartbeat\",\"device_id\":\"%s\",\"ts\":null,"
             "\"uptime_s\":%lu,\"rssi_dbm\":%d,\"interactions_today\":%lu}",
             DEVICE_ID, static_cast<unsigned long>(millis() / 1000), rssi,
             static_cast<unsigned long>(interactionsToday));
  } else {
    snprintf(payload, sizeof(payload),
             "{\"type\":\"heartbeat\",\"device_id\":\"%s\",\"ts\":\"%s\","
             "\"uptime_s\":%lu,\"rssi_dbm\":%d,\"interactions_today\":%lu}",
             DEVICE_ID, timestamp.c_str(),
             static_cast<unsigned long>(millis() / 1000), rssi,
             static_cast<unsigned long>(interactionsToday));
  }
  if (!mqttClient.publish(topic("heartbeat").c_str(), payload, false)) {
    Serial.println("WARNING: MQTT rejected the heartbeat publish.");
  }
}

void publishLoudness(bool armed, bool force = false) {
  if (!mqttClient.connected()) return;

  const uint32_t now = millis();
  const uint32_t interval =
      armed ? LOUDNESS_PUBLISH_ARMED_MS : LOUDNESS_PUBLISH_PAUSED_MS;
  if (!force && now - lastLoudnessPublishMs < interval) return;
  lastLoudnessPublishMs = now;

  const float fast = angy_fish::detector.fast();
  const float baseline = angy_fish::detector.baseline();
  const float threshold = std::max(baseline * LOUD_RATIO, LOUD_FLOOR);
  const float relativeDb =
      angy_fish::LoudnessDetector::to_dbfs(fast) -
      angy_fish::LoudnessDetector::to_dbfs(baseline);
  const float thresholdDb =
      angy_fish::LoudnessDetector::to_dbfs(threshold) -
      angy_fish::LoudnessDetector::to_dbfs(baseline);
  const String timestamp = makeTimestamp();
  char payload[256];
  if (timestamp.isEmpty()) {
    snprintf(payload, sizeof(payload),
             "{\"type\":\"loudness\",\"device_id\":\"%s\",\"ts\":null,"
             "\"fast_rms\":%.6f,\"baseline_rms\":%.6f,"
             "\"threshold_rms\":%.6f,\"relative_db\":%.2f,"
             "\"threshold_db\":%.2f,\"armed\":%s}",
             DEVICE_ID, fast, baseline, threshold, relativeDb, thresholdDb,
             armed ? "true" : "false");
  } else {
    snprintf(payload, sizeof(payload),
             "{\"type\":\"loudness\",\"device_id\":\"%s\",\"ts\":\"%s\","
             "\"fast_rms\":%.6f,\"baseline_rms\":%.6f,"
             "\"threshold_rms\":%.6f,\"relative_db\":%.2f,"
             "\"threshold_db\":%.2f,\"armed\":%s}",
             DEVICE_ID, timestamp.c_str(), fast, baseline, threshold,
             relativeDb, thresholdDb, armed ? "true" : "false");
  }
  if (!mqttClient.publish(topic("loudness").c_str(), payload, false)) {
    Serial.println("WARNING: MQTT rejected the loudness publish.");
  }
}

void startReaction() {
  if (talking || !speakerReady) return;
  talking = true;
  rearmAtMs = millis() + MIN_EVENT_GAP_MS;
  ++sequenceNumber;
  ++interactionsToday;
  if (preferences.begin(NVS_NAMESPACE, false)) {
    preferences.putUInt("seq", sequenceNumber);
    preferences.end();
  }
  const size_t phraseIndex = angy_fish::player.pick(esp_random());
  angy_fish::player.start(phraseIndex);
  audioDrainStartedMs = 0;
  mouthEnvelope = 0.0f;
  mouthOpen = false;
  digitalWrite(STATUS_LED_PIN, HIGH);
  pulseMotor(headPulse, true, 255, 500);
  Serial.printf("Too loud! level=%.1f dBFS -> \"%s\"\n",
                angy_fish::LoudnessDetector::to_dbfs(
                    angy_fish::detector.trigger_rms()),
                angy_fish::player.current()->text);
  publishInteraction(angy_fish::detector.trigger_rms());
}

void finishReaction() {
  angy_fish::player.finish();
  if (mouthOpen) {
    pulseMotor(mouthPulse, false, 190, 160);
    mouthOpen = false;
  }
  pulseMotor(headPulse, false, 204, 500);
  digitalWrite(STATUS_LED_PIN, LOW);
  talking = false;
  rearmAtMs = millis() + POST_SPEECH_QUIET_MS;
  audioDrainStartedMs = 0;
}

void updateMouthFromAudio(const int16_t *samples, size_t count) {
  if (count == 0) return;
  double sumSquares = 0.0;
  for (size_t i = 0; i < count; ++i) {
    const double sample = static_cast<double>(samples[i]) / 32768.0;
    sumSquares += sample * sample;
  }
  const float rms = static_cast<float>(std::sqrt(sumSquares / count));
  mouthEnvelope = 0.25f * rms + 0.75f * mouthEnvelope;
  const uint32_t now = millis();

  if (!mouthOpen && mouthEnvelope > 0.06f &&
      now - lastMouthPulseMs > 40) {
    pulseMotor(mouthPulse, true, 204, 110);
    mouthOpen = true;
    mouthOpenedAtMs = now;
    lastMouthPulseMs = now;
  } else if (mouthOpen && mouthEnvelope > 0.06f &&
             now - lastMouthPulseMs > 140) {
    pulseMotor(mouthPulse, true, 204, 60);
    lastMouthPulseMs = now;
  } else if (mouthOpen &&
             (mouthEnvelope < 0.06f || now - mouthOpenedAtMs > 900)) {
    pulseMotor(mouthPulse, false, 190, 160);
    mouthOpen = false;
    lastMouthPulseMs = now;
  }
}

void serviceMicrophone() {
  if (!micReady) return;
  int32_t rawSamples[256];
  const size_t capacity = sizeof(rawSamples);
  size_t bytesRead = 0;
  const esp_err_t error = i2s_read(MIC_I2S_PORT, rawSamples, capacity,
                                   &bytesRead, 0);
  if (error != ESP_OK || bytesRead < sizeof(int32_t)) return;

  const size_t sampleCount = bytesRead / sizeof(int32_t);
  int16_t pcm[256];
  for (size_t i = 0; i < sampleCount; ++i) {
    pcm[i] = static_cast<int16_t>(rawSamples[i] >> 16);
  }

  const bool armed = !talking &&
      static_cast<int32_t>(millis() - rearmAtMs) >= 0;
  const bool triggered = angy_fish::detector.feed(
      reinterpret_cast<const uint8_t *>(pcm),
      sampleCount * sizeof(pcm[0]), armed);
  publishLoudness(armed, triggered);
  if (triggered) {
    startReaction();
  }
}

void servicePlayback() {
  if (!talking || !speakerReady) return;
  size_t length = 0;
  const uint8_t *chunk = angy_fish::player.next_chunk(512, &length);
  if (length > 0) {
    int16_t outputSamples[256];
    const int16_t *inputSamples = reinterpret_cast<const int16_t *>(chunk);
    const size_t sampleCount = length / sizeof(int16_t);
    for (size_t i = 0; i < sampleCount; i += 2) {
      outputSamples[i] = i + 1 < sampleCount ? inputSamples[i + 1] : inputSamples[i];
      if (i + 1 < sampleCount) outputSamples[i + 1] = inputSamples[i];
    }

    size_t written = 0;
    const esp_err_t error = i2s_write(
        SPEAKER_I2S_PORT, outputSamples, length, &written, pdMS_TO_TICKS(20));
    if (written > 0) {
      updateMouthFromAudio(
          reinterpret_cast<const int16_t *>(chunk),
          written / sizeof(int16_t));
      angy_fish::player.advance(written);
    }
    if (error != ESP_OK && error != ESP_ERR_TIMEOUT) {
      Serial.printf("I2S speaker write failed: %s\n", esp_err_to_name(error));
    }
    return;
  }

  if (audioDrainStartedMs == 0) audioDrainStartedMs = millis();
  if (millis() - audioDrainStartedMs >= 300) finishReaction();
}

void onMqttMessage(char *incomingTopic, byte *payload, unsigned int length) {
  String message;
  message.reserve(length);
  for (unsigned int i = 0; i < length; ++i) {
    message += static_cast<char>(payload[i]);
  }
  message.trim();

  const String base = topicPrefix + "/button/";
  if (String(incomingTopic) == base + "react_now/command" &&
      message == "PRESS") {
    startReaction();
  } else if (String(incomingTopic) == base + "head_fwd_1s/command" &&
             message == "PRESS") {
    pulseMotor(headPulse, true, 255, 1000);
  } else if (String(incomingTopic) == base + "head_rev_1s/command" &&
             message == "PRESS") {
    pulseMotor(headPulse, false, 255, 1000);
  }
}

bool connectMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqttClient.connected()) return false;
  const String willTopic = topic("status");
  Serial.print("MQTT: connecting with verified TLS...");
  const bool connected = mqttClient.connect(
      mqttClientId.c_str(), credentials.mqttUser.c_str(),
      credentials.mqttPassword.c_str(), willTopic.c_str(), 1, true, "offline");
  if (!connected) {
    Serial.printf(" failed (state %d)\n", mqttClient.state());
    return false;
  }

  if (!mqttClient.publish(willTopic.c_str(), "online", true)) {
    Serial.println("MQTT: failed to publish online status.");
    mqttClient.disconnect();
    return false;
  }
  const bool subscribed =
      mqttClient.subscribe(topic("button/react_now/command").c_str()) &&
      mqttClient.subscribe(topic("button/head_fwd_1s/command").c_str()) &&
      mqttClient.subscribe(topic("button/head_rev_1s/command").c_str());
  if (!subscribed) {
    Serial.println("MQTT: failed to subscribe to one or more test topics.");
    mqttClient.disconnect();
    return false;
  }
  Serial.println(" connected.");
  mqttBackoffMs = MQTT_RETRY_START_MS;
  publishHeartbeat();
  return true;
}

void maintainNetwork() {
  const uint32_t now = millis();
  if (WiFi.status() != WL_CONNECTED &&
      now - lastWifiAttemptMs >= WIFI_RETRY_MS) {
    lastWifiAttemptMs = now;
    Serial.println("Wi-Fi: connecting/retrying...");
    WiFi.begin(credentials.wifiSsid.c_str(),
               credentials.wifiPassword.c_str());
  }

  if (WiFi.status() == WL_CONNECTED && !mqttClient.connected() &&
      now - lastMqttAttemptMs >= mqttBackoffMs) {
    lastMqttAttemptMs = now;
    if (connectMqtt()) {
      Serial.print("Wi-Fi IP: ");
      Serial.println(WiFi.localIP());
    } else {
      mqttBackoffMs = std::min(mqttBackoffMs * 2, MQTT_RETRY_MAX_MS) +
                      (now % 500);
    }
  }
}

void updateLocalDay() {
  const time_t now = time(nullptr);
  if (now < 1700000000) return;
  struct tm local;
  localtime_r(&now, &local);
  const uint32_t dayKey =
      static_cast<uint32_t>((local.tm_year + 1900) * 1000 + local.tm_yday);
  if (lastDayKey != 0 && dayKey != lastDayKey) interactionsToday = 0;
  lastDayKey = dayKey;
}

void handleSerialCommand(String command) {
  command.trim();
  command.toUpperCase();
  if (command.isEmpty()) return;
  if (command == "HELP") {
    Serial.println("Commands: HELP | STATUS | WIFI | PROVISION | FORGET");
  } else if (command == "STATUS") {
    Serial.print("Wi-Fi: ");
    Serial.println(WiFi.status() == WL_CONNECTED ? "connected" : "disconnected");
    Serial.print("MQTT: ");
    Serial.println(mqttClient.connected() ? "connected" : "disconnected");
    Serial.println("Credentials are configured (values redacted).");
  } else if (command == "WIFI" || command == "PROVISION" ||
             command == "FORGET") {
    Serial.println("Type YES to confirm:");
    String confirmation = readSerialLine(10000);
    confirmation.toUpperCase();
    if (confirmation != "YES") {
      Serial.println("Cancelled.");
      return;
    }
    if (mqttClient.connected()) {
      if (!mqttClient.publish(topic("status").c_str(), "offline", true)) {
        Serial.println("WARNING: Could not publish offline status.");
      }
      mqttClient.disconnect();
    }
    WiFi.disconnect(true, false);
    if (command == "FORGET") {
      forgetCredentials();
      Serial.println("Restart the device to provision new credentials.");
    } else if (command == "WIFI") {
      if (provisionWifiCredentials()) {
        Serial.println("Restarting with the new Wi-Fi network...");
        delay(250);
        ESP.restart();
      }
    } else {
      provisionCredentials();
      ESP.restart();
    }
  } else {
    Serial.println("Unknown command. Type HELP.");
  }
}

void pollSerial() {
  static String line;
  while (Serial.available()) {
    const char c = static_cast<char>(Serial.read());
    if (c == '\r') continue;
    if (c == '\n') {
      handleSerialCommand(line);
      line = "";
    } else if (line.length() < 128) {
      line += c;
    }
  }
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("\nAngy Fish - ESP32-WROOM / PlatformIO");

  setupMotors();
  angy_fish::detector.ratio = LOUD_RATIO;
  angy_fish::detector.floor = LOUD_FLOOR;
  angy_fish::detector.hold_ms = LOUD_HOLD_MS;
  setupCredentials();
  setupAudio();

  topicPrefix = String(MQTT_TOPIC_BASE) + "/" + DEVICE_ID;
  char chipId[9];
  snprintf(chipId, sizeof(chipId), "%08lX",
           static_cast<unsigned long>(ESP.getEfuseMac() & 0xFFFFFFFF));
  mqttClientId = String(DEVICE_ID) + "-" + chipId;

  tlsClient.setCACert(BROKER_CA_CERT);
  mqttClient.setServer(credentials.mqttHost.c_str(), MQTT_PORT);
  mqttClient.setCallback(onMqttMessage);
  mqttClient.setBufferSize(512);
  mqttClient.setKeepAlive(30);
  mqttClient.setSocketTimeout(5);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(credentials.wifiSsid.c_str(),
             credentials.wifiPassword.c_str());
  lastWifiAttemptMs = millis();

  setenv("TZ", "PST8PDT,M3.2.0,M11.1.0", 1);
  tzset();
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  Serial.println("Network configured. Type HELP for serial commands.");
}

void loop() {
  pollSerial();
  maintainNetwork();
  if (mqttClient.connected()) mqttClient.loop();
  serviceMicrophone();
  servicePlayback();
  serviceMotorPulses();
  updateLocalDay();

  if (millis() - lastHeartbeatMs >= HEARTBEAT_MS) {
    lastHeartbeatMs = millis();
    publishHeartbeat();
  }
}
