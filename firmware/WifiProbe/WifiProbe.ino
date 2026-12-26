// C6 アドオンとの通信を確かめる診断スケッチ（音声合成は使わない）
#include <M5Unified.h>
#include <WiFi.h>
extern "C" {
#include "esp_hosted_transport_config.h"
}
#ifndef SDIO_KHZ
#define SDIO_KHZ 0   // 0 なら既定のまま
#endif
#ifndef SDIO_WIDTH
#define SDIO_WIDTH 4
#endif
void setup() {
  auto cfg = M5.config();
  cfg.serial_baudrate = 115200;
  M5.begin(cfg);
  delay(1500);
  Serial.printf("probe: bat %d%% %d mV, vbus %d mV, charging %d\n", (int)M5.Power.getBatteryLevel(),
                (int)M5.Power.getBatteryVoltage(), (int)M5.Power.getVBUSVoltage(), (int)M5.Power.isCharging());
  Serial.printf("probe: ext %d usb %d\n", (int)M5.Power.getExtOutput(), (int)M5.Power.getUsbOutput());
#ifdef POWER_CYCLE
  pinMode(42, OUTPUT); digitalWrite(42, LOW);
  M5.Power.setExtOutput(false); Serial.printf("probe: ext off -> %d\n", (int)M5.Power.getExtOutput());
  delay(5000);
#endif
  bool ok = M5.Power.setExtOutput(true);
  Serial.printf("probe: setExtOutput -> %d, ext %d\n", (int)ok, (int)M5.Power.getExtOutput());
  pinMode(42, OUTPUT); digitalWrite(42, LOW); delay(200); digitalWrite(42, HIGH); delay(1500);
  Serial.println("probe: c6 reset pulsed");
  struct esp_hosted_sdio_config c = esp_hosted_get_default_sdio_config();
  Serial.printf("probe: sdio default %u kHz, width %u\n", (unsigned)c.clock_freq_khz, (unsigned)c.bus_width);
  if (SDIO_KHZ) {
    struct esp_hosted_sdio_config *cur = nullptr;
    esp_hosted_sdio_get_config(&cur);
    if (cur) c = *cur;
    c.clock_freq_khz = SDIO_KHZ; c.bus_width = SDIO_WIDTH;
    int r = (int)esp_hosted_sdio_set_config(&c);
    Serial.printf("probe: sdio set %u kHz width %u -> %d\n", (unsigned)SDIO_KHZ, (unsigned)SDIO_WIDTH, r);
  }
  WiFi.mode(WIFI_STA);
  Serial.println("probe: mode ok");
  int n = WiFi.scanNetworks();
  Serial.printf("probe: scan found %d\n", n);
}
void loop() { delay(3000); Serial.printf("probe: alive %lu, scan %d\n", millis(), (int)WiFi.scanNetworks()); }
