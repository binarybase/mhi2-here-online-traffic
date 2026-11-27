// google_auth.h — Google credentials for Speech-to-Text and Places: the
// service-account JSON already on the car (google_stt.key, as downloaded from
// the Cloud console). The backend runs the OAuth2 JWT-bearer flow itself: an
// RS256-signed JWT (mbedTLS) is exchanged at the account's token_uri for a
// ~1 h access token, which is cached and refreshed shortly before it expires.
#pragma once

#include <string>

// Load the service account from `path`, falling back to $<env_name>. Returns
// true if it is usable. Secrets are never logged.
bool google_auth_load(const char* path, const char* env_name);

// "service account <email>", or "" when nothing is loaded.
std::string google_auth_describe();

// "Authorization: Bearer ...\r\n" for the next request (minting/refreshing
// the token as needed). False with a reason in `err` when there is none.
bool google_auth_header(std::string& header, std::string& err);

// Drop the cached access token (after a 401) so the next call mints anew.
void google_auth_invalidate();
