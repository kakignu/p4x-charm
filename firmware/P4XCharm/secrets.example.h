// このファイルを secrets.h という名前でコピーして書き換える。
// BRIDGE_* の 3 行は Mac で `bin/charm token` を実行すると表示される。
#pragma once
#define WIFI_SSID    "your-ssid"        // 2.4GHz のみ（C6 アドオン）
#define WIFI_PASS    "your-password"
#define BRIDGE_HOST  ""                 // 空文字なら Bonjour で自動検出。固定するなら "192.168.x.x"
#define BRIDGE_PORT  8790
#define BRIDGE_TOKEN "paste-token-here"
