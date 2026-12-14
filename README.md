# Webradio (ESP32-2432S028 / CYD)

1. Pas WIFI_SSID en WIFI_PASS aan in src/main.cpp
2. `pio run -t upload`
3. Optioneel: `pio run -t uploadfs` (zet data/stations.json als startlijst op de ESP)
4. Open het IP-adres dat op het scherm staat in je browser om zenders te beheren.
