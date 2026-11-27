// poi_service.h — the online POI search ("Google search" in the MMI) served to
// the patched service.dsi.poi bundle (PatchPoiSearch):
//   GET  /poi/<service>?key=..&lat=..&lon=..&lan=..&index=..&num=..
//        text search (poi_v2) or a category (fpi_v2 / gasstations_v1 fuel,
//        parkinfo_v1 parking, poi-echarge EV chargers) via Google Places;
//   POST /poi/poivoice_v1?...  Speex upload -> Google Speech-to-Text -> the
//        top transcript as a text search.
// Replies are the bundle's POIOnlineSearchResult XML (poi_search.h).
#pragma once

#include <string>

std::string poi_response(const std::string& target);
std::string poi_voice_response(const std::string& target, const std::string& speex);

// Save each voice upload and Speech-to-Text reply as /tmp/poi_voice_<n>.{spx,json}.
void poi_set_capture(bool on);
