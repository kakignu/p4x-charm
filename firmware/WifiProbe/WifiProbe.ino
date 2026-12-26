// C6 アドオンとの通信を確かめる診断スケッチ（音声合成は使わない）
#include <M5Unified.h>
#include <WiFi.h>
void setup() {
  auto cfg = M5.config();
  cfg.serial_baudrate = 115200;
  M5.begin(cfg);
  delay(1500);
  Serial.printf("probe: bat %d%% %d mV, vbus %d mV, charging %d\n", (int)M5.Power.getBatteryLevel(),
                (int)M5.Power.getBatteryVoltage(), (int)M5.Power.getVBUSVoltage(), (int)M5.Power.isCharging());
  Serial.printf("probe: ext %d usb %d\n", (int)M5.Power.getExtOutput(), (int)M5.Power.getUsbOutput());
  bool ok = M5.Power.setExtOutput(true);
  Serial.printf("probe: setExtOutput -> %d, ext %d\n", (int)ok, (int)M5.Power.getExtOutput());
  pinMode(42, OUTPUT); digitalWrite(42, LOW); delay(200); digitalWrite(42, HIGH); delay(1500);
  Serial.println("probe: c6 reset pulsed");
  WiFi.mode(WIFI_STA);
  Serial.println("probe: mode ok");
  int n = WiFi.scanNetworks();
  Serial.printf("probe: scan found %d\n", n);
}
void loop() { delay(3000); Serial.printf("probe: alive %lu\n", millis()); }
