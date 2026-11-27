// google_places.h — Google Places API (New) client, authenticated with the
// service account (google_auth.h): text and nearby search for the online POI
// search, and the area name ("Vinohrady") for the weather page.
#pragma once

#include <string>

// Text search ranked by relevance, biased to a circle around lat/lon (distance
// ranking put Prague's station first for "Brno hlavní nádraží"). fields = the
// X-Goog-FieldMask. Returns the HTTP status (0 = no link / no credentials).
int places_search_text(const std::string& text, double lat, double lon, double radius_m,
                       int max, const std::string& lang, const char* fields, std::string& json);

// Nearby search, nearest first, inside the circle. filter = a JSON member such
// as "\"includedTypes\":[\"parking\"]", or NULL for any place.
int places_search_nearby(const char* filter, double lat, double lon, double radius_m,
                         int max, const std::string& lang, const char* fields, std::string& json);

// Most specific area name around a point from the nearest places' address
// components: quarter ("Vinohrady"), district ("Brno-střed") or town
// ("Lhota"). "" when unavailable. (The Geocoding API would be the obvious
// choice but takes API keys only, not the service account.)
std::string places_area_name(double lat, double lon);
