// rhmi_weather.h — weather for the Audi connect "Počasí" app (weather_v2).
//
// Audi's remote-HMI template (fetched through the MBB relay) is kept; its two
// data requests are answered locally in the captured formats:
//   today?lat=..&lon=..&unitTemp=..  viewBrowser: TTS summary + callUrl view?..
//   view?lat=..&lon=..               the 680 px page the HMI's browser renders
// plus the resources that page uses:
//   cz/radar.png                     newest ČHMÚ MAX Z composite (png_masked)
//   cz/<asset>.png                   icons, radar background, legend (asset dir)
// Forecast: Open-Meteo (ICON-D2 / ECMWF "best match", no key). Place names:
// Google Places (google_places.h).
#pragma once

#include <string>

// Directory with the static PNGs (default /mnt/app/armle/etc/weather).
void weather_set_asset_dir(const char* dir);

// Answer GET /mbb/weather/v2/<path>?<query>. Returns the HTTP status with
// content type and body, or 0 if the path is not one of ours (the relay then
// forwards it to Audi: template, Audi's pictures).
int weather_handle(const std::string& path, const std::string& query,
                   std::string& content_type, std::string& body);
