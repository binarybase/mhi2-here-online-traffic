# CLAUDE.md

Guidance for AI coding agents working in this repository. Read this first.

## What this project is

Restore **live online traffic** on an **Audi MHI2 (CLU7)** head unit in regions
the factory backend refuses to serve (originally Croatia), using the
**HERE Traffic API v7** as the data source instead of Audi/TomTom/INRIX.

It has **two cooperating components**:

1. **Bundle patcher** (`PatchOnlineTraffic.java` + root `build.sh`) — surgical
   javassist bytecode edits to the head unit's online-traffic **OSGi bundle**,
   so the JVM mints a session and sends its `getMessages` traffic feed to a
   server we control, in plaintext (AES disabled).
2. **Native backend** (`backend/`) — a QNX C/C++ HTTP server that runs **on the
   head unit**, fetches real traffic from HERE (flow + incidents, OpenLR
   located), and re-encodes it into the **TPEG2** stream the head unit's
   `libTpegBusinessLogic` decoder already understands.

```
Head unit JVM (patched online-traffic OSGi bundle)
   │  getMessages: gzip(XML) request, plain HTTP, AES key nulled by patch
   ▼
traffic_backend (native QNX, binds uap0 10.173.189.1:8099)
   │  HTTPS GET /v7/flow + /v7/incidents  (locationReferencing=olr)  via mbedTLS
   ▼
HERE Traffic API v7  ──►  flow segments + incidents (OpenLR + TMC refs)
   ▲
   └── re-encoded as TPEG2 ──► head unit ──► libTpegBusinessLogic ──► map overlay
```

HERE returns **OpenLR** location references (same TISA scheme the decoder uses),
but note: **this specific head unit resolves TMC location codes natively and
cannot decode OpenLR** — so only TMC-referenced flow/incidents actually render.
That constraint drives a lot of the encoder design.

> The root `README.md` is partly historical. The backend now has working TLS
> fetch (mbedTLS) and a TPEG2 encoder; the "pending" items there are largely
> done. Trust the source and this file over the README's status checkboxes.

## Target device facts (verified)

- **Hardware/OS:** Audi MHI2 CLU7, QNX Neutrino **6.5.0**, Tegra2 **T30**,
  **ARMv7le** (`ntoarmv7`). Compiler is gcc 4.x era → use `-std=gnu++0x` /
  `-std=c99`, no modern STL.
- **JVM (OSGi):** IBM **J9 1.16** at `/ifs/jre/bin/j9`, launched `-jcl:foun11`
  (**CDC 1.1 / Foundation Profile 1.1** class library, under
  `/ifs/jre/lib/jclFoundation11`; core classes ROMized into `/ifs/lsd.jxe`).
  Bundle `.class` files are **class version 46** (Java 1.2). Any injected code
  may only use CDC 1.1 `java.io/java.lang/...` APIs (`File`, `Reader`,
  `StringReader` are all present). `java.*` is boot-delegated to every bundle.
- **SSH:** alias `mhi2w` = `root@10.173.189.1` over the car's `uap0` AP. The AP
  **drops intermittently** — SSH "Connection refused" / timeouts are normal;
  retry rather than assuming a code problem.
- **`scp` requires `-O`** (legacy protocol) to/from the car and the QNX VM.
- **`/mnt/app` is read-only** → `mount -uw /mnt/app` before writing there.
- **`/tmp` is a symlink to `/dev/shmem`** (RAM-backed). Logs there are volatile.
  It cannot hold directories (`mkdir` fails), but binaries placed there *can* be
  executed. `/fs/tmpfs` holds directories but is **noexec**.
- **The backend's ports (8099, relay 8100/8101) are NOT reachable from outside
  the head unit** — inbound connections from WiFi clients (e.g. the Mac on the
  car's AP) are blocked; only SSH gets in. Test HTTP endpoints **on the car**
  with the Rust client `/mnt/app/root/curlio.bin` (`curlio <METHOD> <URL> [-d data]`,
  e.g. `/mnt/app/root/curlio.bin GET http://127.0.0.1:8100/mbb/...`). It verifies
  HTTPS certificates against the RTC, so HTTPS fails while the clock reads 1970;
  use it for plain-HTTP localhost tests. It does not save binary bodies. The car's
  `grep` has no `-o`.
- **No `curl`, `find`, `sed`, `wc`, `cksum`, `date`, `which`, `reboot` on the car.**
  Use `ls -R | grep`, and compare files by copying them back. The HMI is restarted
  by the user (MMI reset); don't `slay j9`.
- **`slay -f <name>` kills every process with that name** — it took down the
  live `traffic_backend` along with a test copy (the `lsd.sh` respawn loop
  restarted it after 5 s). Stop test instances by their PID (`kill $pid`).
- **Clock:** the car RTC reads ~1970 until GPS/online sync. Backend works around
  this via the latest HTTPS reply's `Date` header (`https_server_time()`, `web_now()`).
- **On-device paths:**
  - backend binary → `/mnt/app/armle/bin/traffic_backend`
  - HERE key → `/mnt/app/armle/etc/here.key` (chmod 600)
  - native libs → `/mnt/app/armle/lib` (needs `LD_LIBRARY_PATH` to run manually)
  - OSGi bundles → `/mnt/app/eso/bundles/`
  - boot hook → `/mnt/app/eso/hmi/lsd/lsd.sh`
  - backend-select flag → `/mnt/persist/traffic_backend_here`
  - esotrace logs → `/fs/sda0/esotrace_SD/<NNN_YYYYMMDD_HH-MM-SS>/log_*.esotrace`

## Dev environment (host = macOS)

- **JDK:** OpenJDK 21 at `/opt/homebrew/opt/openjdk@21/libexec/openjdk.jdk/Contents/Home`
  (the `JH` var). The system `/usr/bin/jar` and `/usr/bin/javap` are stubs — use
  `$JH/bin/...`.
- **javassist:** auto-fetched to `/tmp/patchlib/javassist.jar` by root `build.sh`.
- **CFR decompiler:** `/tmp/cfr.jar` (maven `org/benf/cfr/0.152`) — used to read
  the Audi bundle. The bundle's `run()` method does NOT decompile cleanly, but
  `createTrafficSession`, `getDataFromTpegProvider`, and `TrafficSession` do.
- **QNX cross-build VM:** QNX SDP 6.5 in QEMU at `localhost:2222`,
  `sshpass -p root`. `backend/build.sh compile` tars the sources up to the VM,
  builds with `ntoarmv7-g++` (**GCC 4.4**), and pulls the ARM ELF back. mbedTLS is
  prebuilt on the VM at `/tmp/libmbedcrypto.a`. The VM's SSH auth can transiently
  fail — retry. **This is now the legacy fallback** (see the Docker toolchain below).
- **QNX cross-build Docker toolchain (PREFERRED):** `qnx65-armv7-toolchain:8.5`
  (**GCC 8.5.0, C++17**, gas 2.38; ld/objdump stay binutils 2.19). Image built from
  `~/Documents/qnx65-armv7-toolchain` (also provides `:4.9`, Go, Rust variants).
  No VM needed — `backend/build.sh compile-docker` mounts `backend/` at `/src` and
  runs `backend/build_qnx_docker.sh` in the container. Toolchain prefix:
  `arm-unknown-nto-qnx6.5.0eabi-{gcc,g++,ar,strip,readelf,...}`. Target is QNX **6.5**
  armle-v7, EABI5, **softfp**, dynamic linker `/usr/lib/ldqnx.so.2`.
  - **C++ ABI caveat:** GCC 8's `libstdc++` is incompatible with the device's stock
    `libstdc++.so.6.0.13` (GCC 4.4 ABI). We link **`-static-libstdc++ -static-libgcc`**
    so the binary is self-contained — verified `NEEDED` = only `libsocket.so.3`,
    `libz.so.2`, `libm.so.2`, `libc.so.3`.
  - **mbedTLS** is vendored under `backend/thirdparty/` (gitignored): a megalib
    `libmbedcrypto.a` (crypto+x509+TLS) + headers, built with the **same GCC 8.5
    toolchain/flags** (mbedTLS 3.6.7; see `backend/thirdparty/VERSIONS`). It is
    reused from the sibling `mmi-webradio` project's `qnx/thirdparty`. **zlib** and
    `libsocket` come from the image's QNX 6.5 sysroot.
  - **Arch flags** (keep in sync with `build_qnx_docker.sh` + VERSIONS):
    `-march=armv7-a -mtune=cortex-a9 -mfpu=neon -mfloat-abi=softfp`. Use `-mtune`,
    not `-mcpu=cortex-a9` (the latter emits an MP attribute ld 2.19 rejects).
- **Proprietary jars are NOT in the repo** (gitignored under `firmware/`). You
  must supply your own extracted `service.onlinetraffic_1.0.0.20181126-1131.jar`
  (and `service.lib.util_2.7.4.*.jar` for capture mode). The HERE API key lives
  in repo-root `here.key` (gitignored), never commit it.

## Repository layout

| Path | Purpose |
|------|---------|
| `PatchOnlineTraffic.java` | javassist patcher for the online-traffic bundle (3 additive, flag-gated patches). |
| `build.sh` (root) | Compile patcher → patch bundle → **structural verify** → optional deploy. |
| `backend/traffic_backend.cpp` | `main()`: the server loop (traffic port, relay ports), traffic cache/aiming, `getMessages` → TPEG2. |
| `backend/here_fetch.{cpp,h}` | HERE requests — the only HERE use is traffic: v7 flow/incidents (circle, corridor), Routing v8. |
| `backend/https_client.{cpp,h}` | The one HTTPS client (mbedTLS) for every outbound call; de-chunk + gunzip; `https_server_time()` from `Date`. |
| `backend/http_util.{cpp,h}` | Shared HTTP/socket helpers: header blocks, request/body reading, gzip, `net_listen`/`net_send_all`. |
| `backend/util.{c,h}`, `json_util.{c,h}`, `log.{cpp,h}`, `mutex_lock.h` | Shared C helpers (dates, monotonic clock, base64, FNV, geo distance); the single jsmn copy + `JsonDoc`; the logger; the scoped mutex lock. |
| `backend/google_places.{cpp,h}`, `poi_service.{cpp,h}` | Places client (service account; POI search + area names); the `/poi/` request handling (text, categories, voice). |
| `backend/here_source.{c,h}` | HERE v7 JSON parser → flat C structs (OpenLR, TMC refs, jam factor, subsegments). |
| `backend/tpeg_encode.{c,h}` | HERE structs → decrypted TPEG2 stream (Transport/SNI/TEC/TFP frames, CRCs). |
| `backend/traffic_focus.{c,h}`, `focus_test.c` | Heading/route from `getMessages`, query aiming, relevance ranking, HERE flexible polyline (`build.sh focus-test`). |
| `backend/tls_mbedtls.cpp`, `tls_stream.h` | Minimal TLS stream wrapper over mbedTLS. |
| `backend/jsmn.h` | Vendored MIT JSON tokenizer. |
| `backend/here_test.c`, `tpeg_encode_test.c` | Host unit tests (parser; encoder round-trip). |
| `PatchPoiSearch.java` + `build_poi.sh` | Online POI search patch for `service.dsi.poi` (see "Online POI search" below). |
| `backend/poi_search.{c,h}` | Google Places (New) JSON → the bundle's `POIOnlineSearchResult` XML; Google STT reply parser. |
| `PatchConnectDisclaimer.java` + `build_disclaimer.sh` | HMI patch (boot-classpath jar) that drops the Audi connect "while driving" disclaimer. |
| `backend/google_auth.{cpp,h}` | Google service account (JWT → OAuth token) for Speech-to-Text and Places. |
| `backend/mbb_relay.{cpp,h}`, `mbb_relay_test.cpp` | TLS 1.0→1.2 relay for Audi connect (VW MBB) + host test (`build.sh relay-test`). |
| `backend/rhmi_news.{cpp,h}`, `rhmi_weather.{cpp,h}`, `web_util.{cpp,h}` | Local data for Audi connect news (Czech RSS) and weather (Open-Meteo + ČHMÚ radar); shared URL/HTML/text/file helpers. |
| `backend/rhmi_test.cpp`, `backend/assets/make_weather_assets.py` | Host test for the two apps (`build.sh rhmi-test [live <target>]`); weather PNG generator. |
| `backend/poi_search_test.c`, `backend/tools/poi_oracle/` | Host test + oracle that runs the bundle's own `XmlManagerNanoParser` on our XML. |
| `backend/here_probe.sh` | Validate a HERE key + capture a real flow/incidents sample (key redacted). |
| `backend/build.sh` | Cross-compile/deploy/autostart/run-control + host tests. |
| `backend/tools/` | Python analysis: `tpeg_parse.py` (reference parser), TMC/OLR scanners, code harvesters. |
| `backend/samples/` | Captured HERE JSON + TPEG fixtures used by tests. |
| `backend/docs/` | ISO 21219-18 (TPEG2) references. |

## Build & run

### Native backend (`cd backend`)
```bash
./build.sh host-build          # build on host against Homebrew mbedTLS (local testing)
./build.sh here-test           # host unit test of the HERE JSON parser
./build.sh enc-test            # host round-trip: HERE fixtures → TPEG → tpeg_parse.py
./build.sh focus-test          # host test: request parsing, heading/route ranking, polyline
./build.sh compile-docker      # cross-compile ARM ELF via GCC 8.5 Docker toolchain (PREFERRED)
./build.sh compile             # LEGACY: cross-compile on the QEMU VM (GCC 4.4; expect "EXIT:0")
./build.sh deploy              # scp binary + here.key to the car
./build.sh all-docker          # compile-docker + deploy
./build.sh all                 # LEGACY: VM compile + deploy
./build.sh start|stop|restart|log|status
./build.sh autostart-install   # lsd.sh boot hook (idempotent, backed up); autostart-remove to undo
```
Manual on-car run needs the lib path and args, e.g.:
`LD_LIBRARY_PATH=/mnt/app/armle/lib:/usr/lib /mnt/app/armle/bin/traffic_backend -b 0.0.0.0 -p 8099`
(host dump mode: `-D lat lon outfile -k keypath`, or `-M getMessages.xml outfile` to replay a
captured request with its heading and route).

### Bundle patch (root)
```bash
./build.sh                                   # HR→SI remap + redirect to our backend (default)
REDIRECT_URL=none ./build.sh                 # remap only, no redirect
REDIRECT_URL=none CAPTURE_LATLON=46.0569,14.5058 ./build.sh   # capture a real TPEG sample
DEPLOY=1 ./build.sh                          # back up .orig on car, deploy, then REBOOT
```
**OSGi loads bundles at boot, not hot-reload** — every bundle change needs a car
reboot to take effect. Deploy backs up `<bundle>.orig` once; rollback by copying
it back.

## The three bundle patches (`PatchOnlineTraffic.java`)

All patches are **additive and flag-gated** — with the flag file absent the jar
behaves identically to stock.

- **Patch (1) — `GetNewDataResultEvent.createTrafficSession`** (always applied):
  - `HR`→`SI` remap of `currentCountry`/`destCountry` (`$2`/`$3`) so Audi mints a
    session (the factory backend 502s / errors on `HR`).
  - **Offline session mint (bypass, DEPLOYED & WORKING 2026-10-06):** when the
    flag file exists, build a `TrafficSession` locally from synthetic
    `<trafficSessionResponse>` XML, store it, and `return` **before** the core
    `getConnectionFactory().http_method("GET","traffic-online_v1",…)` call. That
    core call resolves the service name via Audi's **serviceList** (service
    discovery), which fails `ERRORCODE_CONNECTIVITY_ERROR` when Audi Connect is
    unreachable. Minting locally makes session creation independent of Audi —
    confirmed on-car: the session mints and traffic renders without Audi Connect.
- **Patch (2) — `TrafficSession.getURL()` / `getEncryptionKey()`** (when
  `REDIRECT_URL != none`): rewritten so that **flag present** → our backend URL +
  `null` key (plaintext path); **flag absent** → stock TomTom URL + real AES key.
  Constructor is untouched, so toggling needs no restart — just touch/rm the flag.
- **Patch (3) — `TrafficProviderResponseWriter.getXMLLocatablePosition`** (capture
  mode only): pins request position to a fixed busy point to capture a non-empty
  TPEG sample. Needs the util bundle + runtime classpath (`CAPTURE_DEPS`).

## Heading- and route-aware traffic (`traffic_focus.c`, 2026-11-05)

- **What the request carries** (esotrace 267): `<locations>` = car or last passed route
  point, then the guidance route thinned by `PositionUtils.consolidatingRoute(locs, 10)`
  (dense near the car — >150 km routes: points 0..2 = 20 km, ..4 = 100 km, ..9 = the
  rest — so far points are ~80 km apart), destination last with `<isStopOver>true`; no
  guidance = 1 loc. `<heading>` = newest FCD heading. `<fcdList>` = last ~30 s of
  positions (oldest first). `<velocity unit="kmh">` is **not** km/h (reads 4 at ~50 km/h):
  speed is computed from FCD displacement/time (timestamps are 1970 but deltas work).
- **Aiming:** both query circles lean ahead along the route (else the heading), scaled
  by speed (0 below 30 km/h, full from 100 km/h): incidents centre up to 20 km ahead,
  flow centre up to R/2 ahead. With guidance, HERE **corridors** cover the route beyond
  the circles — incidents to 300 km (r 2 km), flow to 120 km (r 1 km) — deduped against
  the circle results. Flow radius density is now measured from the incidents circle's
  centre over the whole candidate pool.
- **Road geometry:** chords between the sparse route points stray 3 km (city) to 9+ km
  from the road, so `refine_route()` asks **HERE Routing v8** (`router.hereapi.com`, same
  key; car + pass-through vias with `course`, ~0.3 s, ~10 KB) once per route and caches
  it until the destination changes or the car / a route point is >1 km off it. On failure
  (or a >2× detour) it falls back to chords (corridor r 5 km / 3 km) and retries after 60 s.
- **Ranking** (`focus_cost_km`, km-equivalents): ≤2 km from the car = distance (visible
  map); else ×1 ahead … ×2 side … ×3 behind; on the route = 2 + 0.1 × km along it
  (chords 0.25). The encoder emits flow chains in that order until the budget binds;
  incidents: the best 256 of up to 1024 candidates (previously the *first* 256 in HERE's
  order), then emitted nearest-first as before (the list follows stream order).
- **HERE corridor limits (probed):** `in=corridor:<flexpolyline>;r=<m>`, r ≤ 5000
  (E608017 above), ≤ 300 points, ~530 km accepted; works for `/flow` and `/incidents`.
  Payload, 200 km Prague→Brno: incidents r 2 km 17 KB gz; flow r 2 km 114 KB gz (the 15 km
  Prague circle is 479 KB).
- **HERE usage + cache (2026-11-05):** HERE bills every request. The bundle polls every
  `frequency-short` = 30 s (+ ~5 s) while guiding and `frequency` = 120 s otherwise (bundle
  limits: short 30–120 s, default 120; long 60–480 s, default 480 —
  `OnlineTrafficImpl.getUpdateRateInMillis`); fetching on every poll cost ~200 transactions
  per driving hour (usage report Aug–Oct 2026: ~6–9k/month, all Real-Time Traffic). Now the
  parsed results are cached in four pools (incidents/flow × circle/corridor) and every poll
  only re-ranks + re-encodes them for the current position. Refetch when older than the TTL
  (incidents 4 min, flow 3 min, corridors 10 min or a new route), or when the wanted centre
  moved > ¼ radius; never sooner than 60 s after the last attempt (also the failure
  back-off). Pools older than 10 min are not served. Flow keeps only TMC-located items and an
  OLR prefix (`HERE_FLOW_OLR_MAX`), and no sub-segments (nothing encodes them since the chain
  emitter replaced the per-segment one): 112 B/item, a full 5120-item circle ~0.6 MB.
- **Log line** per poll: `focus: car .., heading .., km/h, guidance on (n points, route
  X km, road, cached|new|chords ..)` and `HERE (k fetched): incidents N +route, age ->
  256 emitted (.., cut-off C); flow N TMC +route (R), age -> msgs (chains, cut-off C)`;
  cut-off = cost of the last item that fit. Replay a request on the host:
  `traffic_backend -k ../here.key -M req.xml out.tpg`.

## Online POI search ("Google search") — `service.dsi.poi`

- **Failure (esotrace 077, 2026-10-23):** text search goes
  `PoiDownloadImpl.downloadPOI` → `http_method("GET","poi_v2",urlParams,…)`,
  which needs Audi's serviceList (`ER-mib2high-mbbservices.audi-connect.de/mbb/services/v1/<inv_checksum>`).
  That host resets the TLS handshake → `Could not get the serviceList … ERRORCODE_CONNECTIVITY_ERROR`
  → `poiResult returnCode=56`. No POI request is ever sent.
- **Patch (`PatchPoiSearch`):** both `http_method` call sites in `downloadPOI` (text
  `poi_v2`; dynamic `fpi_v2`/`parkinfo_v1`/`gasstations_v1`/`poi-echarge`) become
  `http_get(http://10.173.189.1:8099/poi/<service>?<urlParams>)` when
  `/mnt/persist/poi_backend_here` exists (http_get = no serviceList, no auth). Flag absent = stock.
- **Backend (2026-11-05: Google Places):** HERE is for traffic only. `GET /poi/<service>` →
  Google Places (New): text → `places:searchText` (relevance + a 50 km `locationBias`
  circle; `rankPreference=DISTANCE` put Prague's station first for "Brno hlavní nádraží"),
  categories → `places:searchNearby` (nearest first; fuel = `includedPrimaryTypes
  gas_station`, else kiosks at the station appear; parking / EV chargers `includedTypes`).
  20 hits cached 5 min so HMI paging costs one call. Closed places (`businessStatus
  CLOSED_*`) are dropped — HERE's stale data (opticians/cafés as pharmacies, closed shops)
  was the reason to switch. Street = first lettered segment of `formattedAddress` (Google's
  Czech address components split/miss č.p./č.o.); city = locality → sublocality_level_1
  ("Praha 2", "Brno-střed"; Prague/Brno have no locality). Field mask incl. phone + website
  = Enterprise SKU (1,000 free/month). Credentials: the Google service account already on
  the car (`google_stt.key`, OAuth works for Places) — no API key, no HERE fallback. One-shot:
  `traffic_backend -k ../here.key -g <sa.json> -S '/poi/poi_v2?key=JYSK&lat=50.08&lon=14.43&lan=cs_CZ&num=10'`
  (`-S '/mbb/weather/v2/today?lat=..&lon=..&lan=cs_CZ'` runs a local app request the same way).
- **Request params** (from trace): `key, category, orderBy, lan=cs_CZ;de_DE, lat, lon
  (WGS84), num=10, index, radius, huregion, session, implicitLocation`.
- **Voice search:** `PoiVoiceDownloadImpl.downloadPOI` POSTs `poivoice_v1` (same
  serviceList failure); patched the same way. Body = Speex **wideband 16 kHz,
  one length byte per frame** (`speechEncoding=speex_byte`), produced by native
  `/mnt/app/eso/bin/apps/voice_encoder_app` (libspeex `speex_wb_mode`; also has
  OGG/Nuance header modes — the backend converts Ogg to byte-header) and
  streamed chunked by `AsiVoiceResponseWriter`. Backend forwards it as-is to
  Google STT v1 (`SPEEX_WITH_HEADER_BYTE`); credentials in `/mnt/app/armle/etc/google_stt.key`
  = service-account JSON (backend signs an RS256 JWT with mbedTLS, exchanges it at
  `oauth2.googleapis.com/token`, caches the 1 h token; `google_auth.cpp`) or a plain
  API key. Deploy picks `GOOGLE_STT_CRED`, `google_stt.json` or `google_stt.key`. Top transcript → `<searchKey>` + HERE discover;
  alternatives → `<VoiceRecognitionResults>`. Codes: 58 not recognized, 59 no
  results, 62 recognition failed. Host test: `traffic_backend -g google_stt.key -S
  '/poi/poivoice_v1?lan=de_DE&lat=..&lon=..' -V samples/voice_hotel_in_stuttgart.spxb`.
  Bundle test audio: `hotel.pcm` (WAV) / `hotel_in_stuttgart.pcm` (raw) inside the jar.
  Real captures: `touch /fs/sda0/voiceencoderdevmode` makes the encoder copy PCM+SPX
  to the SD card; `/tmp/ot_capture` makes the backend save `/tmp/poi_voice_N.{spx,json}`.
- **Not covered:** the dynamic-category precheck (`precheckOnlineServiceSymbolicName`),
  which still needs serviceList, so the fuel/parking/EV buttons may stay greyed out.
- Build/test: `./build_poi.sh` (`DEPLOY=1` to install + touch flag, then reboot);
  `cd backend && LSD_JAR=<lsd jar> ./build.sh poi-test`.

## Audi connect services (weather, news, fuel prices, ...) — MBB relay

- **Root cause (2026-10-23):** VW's MBB hosts (`er-mib2high-mbbservices.audi-connect.de`,
  `mbbmib2high-1a.prd.ece.vwg-connect.com`) are alive (they answer the head unit's
  Digest challenge, realms `AudiT1Realm`/`AudiT21Realm`) but **refuse TLS 1.0**.
  The HMI's J9JSSE 1.0 only does TLS 1.0 (best suite `TLS_RSA_WITH_AES_128_CBC_SHA`,
  logged as `SupportedCipherSuites=` at boot), so the service-list fetch dies with
  `SSLHandshakeException: The connection was reset` → `ERRORCODE_CONNECTIVITY_ERROR`
  → Audi connect menu "refreshing service list" → "service unavailable".
- **Fix:** `backend/mbb_relay.{cpp,h}` — plain-HTTP ports **8100** (→ er-mib2high) and
  **8101** (→ mbbmib2high-1a) forward each request unchanged over TLS 1.2, verifying
  VW's chain against the car's own `/mnt/ota/app/certs/ca-bundle.crt` (VW-CA-ROOT-05).
  Port per host (not a path prefix) because Digest covers the request-URI. Conditional
  headers are stripped (forces 200) and `https://<MBB host>` in text replies is rewritten
  to `http://10.173.189.1:810x`, so the service list's own URLs come back through it.
  While the RTC reads 1970, certificate *dates* are not checked (chain + name still are).
- **Switch-over:** `cd backend && ./build.sh relay-install` writes
  `/mnt/ols/core_services/backend.json` (corepath override, first in the lookup order of
  `service.lib.util`'s `corepath.json`), generated from the core jar's
  `META-INF/config/backend.json` with only the Live profile's two URLs changed. Needs an
  MMI restart. `relay-remove` + restart = stock. The generated file contains Audi's
  built-in credentials: `backend/build/` only, never commit.
- **Licences are ours, not VW's (2026-11-27):** VW's list gave `traffic-online_v1` and
  `parkinfo_v1` a one-month trial licence (id 0, activated 2026-10-26, expired 2026-11-26 13:04Z);
  the core then logged `DisableReasons: service_dsi_onlinetraffic: Licence States: EXPIRED` (and
  `service_dsi_poi`, which needs parkinfo_v1), so online traffic and POI search went dark with
  no request ever reaching 8099. `mbb_fix_licences()` now rewrites every `<license>` in a relayed
  `<serviceList>` (GET services or PUT vehicles reply) to activated until 2116 (ids kept, warn
  false), and puts the services the backend answers itself (traffic-online, poi, poivoice,
  parkinfo, news, weather) back from the `mbb_local` catalogue if VW drops them or their licence.
  Services without any licence that aren't ours (`dictation_v1`) stay as VW sends them. The core
  reads the list at boot → MMI restart after a change. Triage string: `Licence States:`.
- **Cached service lists** (format: header line + `<serviceList>` XML) live in
  `/mnt/ols/rhmi/Live/ServiceList/<md5>/servicelist`; remote-HMI app lists in
  `/mnt/ols/rhmi/app_list_*.xml` (signed apps, `signatureVersion 0.2`).
- Relay log lines (`MBB GET /mbb/... -> 200 (... bytes, other hosts: ...)`) go to
  `/tmp/traffic_backend.log`; "other hosts" lists https hosts in replies that are not
  relayed (candidates if icons/content are missing). Test on the car with curlio:
  `/mnt/app/root/curlio.bin GET http://127.0.0.1:8101/mbb/weather/v2/` → 401 = relay OK.

## Audi connect without VW: local MBB (`mbb_local.{cpp,h}`, 2026-11-08, emulator only so far)

- **Why:** the owner's decision (2026-11-08) is to replace the Audi connect servers entirely.
  An emulator (or any unit VW doesn't know) gets `PUT /mbb/vehicles/v1/` → 401 → **403
  `mbbc.inventory.webapi.access.denied` "Vehicle which is not known by Carport!"**, so the
  core never gets a service list and the menu stays at "Audi connect se inicializuje".
- **Switch:** `/mnt/persist/mbb_local` (checked per request). With it, the relay ports
  never contact VW. The news/weather data paths (own flags, below) are still answered first.
  `relay-install` (backend.json corepath override) is still needed so the core talks to the relay.
- **Core flow** (`OnlineRegistrationServiceImpl.getServiceListFromBackend`): `GET` the
  ServiceList URL with `If-None-Match` → on 404 `PUT` the inventory → 200 = `<serviceList>`
  XML + `ETag` (persisted) + `Date` (the core sets UTC from it); 304 = keep the cached list;
  401/403/406/500 = reset credentials. Digest is only answered when challenged, so a local
  200 needs no credentials.
- **Local answers:** `/mbb/vehicles/v1/…` and `/mbb/services/v1/…` (GET/PUT) → a generated
  list of 29 services: the 2026 catalogue's 22 plus 7 content services from the car's own
  list (picturenav, streetview, travelinfo, flightinfo, traininfo, cityevents, twitter; OTA,
  update and certificate services left out), URLs on the relay,
  licensed ones with licence id 0 activated until 2116; ETag = FNV-1a of the list; no
  `Date` while the clock is unknown (`web_now()` < 2020). Other GETs are served from files
  under `/mnt/app/armle/etc/mbb/` (`app_list.xml` with `{RELAY}`, `pic/<name>`,
  `www/<path>`; a trailing `/` maps to `index`; extensionless images are typed by their
  magic bytes). Anything else → 404 + a `LOCAL-MISS` line
  in `/tmp/traffic_backend.log`: that list is the to-do for our own services.
- **Without `app_list.xml` the Audi connect menu says "Tato služba není k dispozici"**
  (Remote HMI gets 404 for `applist_v2`). The emulator's copy (2026-11-08) is built from the
  car's own cache in `firmware/connect-capture/ols-rhmi/` (git-ignored, Audi content, never
  commit): `app_list.xml` (6 apps), the 4 cached templates (fpi, news, weather, parkinfo by
  `content-version`) and logos/icons matched by etag = `iconChecksum`/`checksum`. Logon and
  disclaimer have no cached template ("Službu nelze spustit"). Weather runs end to end with
  `mbb_weather_cz`.
- Core apps `hmi`, `service_browser`, `hotspotwlan`, `simcardalert`, operator call, tour
  import and weather-in-map stay disabled (REASONPRIO_UNKNOWNSERVICE): their ids
  (`menu_v2`, `hotspotwlan_v1`, …; `hmi` has none) are not in the car's list either.
- PUT bodies (inventory: VIN, part numbers) are kept in `/tmp/mbb_inventory.xml` (RAM) for
  inspection.
- Tests: `./build.sh relay-test` covers the list, 304, PUT, files, traversal, misses.

## Audi connect apps served locally: Czech news + weather

- Remote-HMI apps (`remotehmi.jar`, SCXML + JEXL) are `type server` and unsigned
  (`de.audi.remotehmi.mobile.sign=false` in `RemoteHMI.properties`), so the backend can
  answer their data requests. Audi's **templates still come from Audi** via the relay;
  `mbb_relay.cpp` answers these paths locally while a flag exists (checked per request):
  - `/mnt/persist/mbb_news_cz` → `rhmi_news.cpp`: `feeds` (7 categories), `list`
    (`viewListPreview`, 12/page, `next`/`previous` rows → `paginglink`), `detail`
    (`viewBrowser` XML with TTS) and `detail?inHtml=true` (article page in the HMI
    browser, Audi's CSS + the key script that collapses text while driving), `imagescaler`
    (images.weserv.nl → wsrv.nl → small original). Sources: ČT24, iRozhlas, Seznam Zprávy,
    Novinky.cz, iDNES.cz, Aktuálně.cz RSS; article text = `<p>` blocks anchored on the RSS
    perex. iDNES is consent/pay-walled → perex only. Novinky/Seznam have no RSS images.
  - `/mnt/persist/mbb_weather_cz` → `rhmi_weather.cpp`: `today` (viewBrowser + TTS +
    `callUrl view?..`), `view` (680 px HTML), `cz/radar.png` (newest ČHMÚ
    `maxz/png_masked` frame, EPSG:3857, panel lon 11.267–19.624 / lat 48.047–51.458 =
    left 598×378 px under an 82 px strip), `cz/<asset>.png` from `/mnt/app/armle/etc/weather`.
    Forecast: Open-Meteo (Windy's API returns shuffled data without a €990/yr key). Place:
    Google Places nearby search (service account; the Geocoding API takes API keys only):
    most common `neighborhood` → `sublocality_level_1` → `locality` → `postal_town` among the 5 nearest places
    ("Vinohrady", "Brno-město", "Lhota").
- `./build.sh apps-on|apps-off`, `weather-assets` (Pillow + rsvg-convert; Meteocons MIT
  icons with SMIL animation stripped; Natural Earth borders — CARTO tiles now need a key).
- Captured Audi formats (relay capture: `touch /tmp/mbb_capture`, files
  `/tmp/mbb_cap_<n>.txt` + index) are kept in `backend/samples/news/` (gitignored).

## Audi connect "use only while not driving" disclaimer — HMI patch

- Shown by the HMI itself (lsd.jxe), not a bundle: `OnlineSMM` transitions 230123/230134/230346
  into the remote-HMI apps go straight in when `ChoiceModel 151 == 0` (standing) or `ButtonModel
  230562` status > 1 (confirmed), else show screen 230083 (`remoteHmiDisclaimer`, text 230082).
  `RemoteHMIService`'s constructor sets 230562 to 1; OK sets 2.
- `PatchConnectDisclaimer` (javassist) appends `if (flag) this.disclaimerButton.setStatus(2);` to
  that constructor; nothing else changes (the build diffs all 162 methods). Source class: the
  rubiks `jxe-to-jar 0.0.7` conversion of the car's own `/ifs/lsd.jxe`
  (`~/Documents/mhi2-firmware/lsd/lsd-rks.jar`, from `lsd/lsd.jxe`, sha256 `6a2197b7…`, 44,688,282 bytes;
  re-running jxe-to-jar 0.0.7 reproduces it byte for byte). Ship classes from that jar: it is car-proven
  and keeps Audi's `invokevirtual` where luka's jxe2jar keeps J9's devirtualized `invokespecial`.
  The old June jxe2jar output mis-mapped string constants (`currentViewId = "isNativeLittleEndian"`);
  `lsd/lsd.jar` (current jxe2jar) is correct and is the compile classpath/decompile base.
- Toolchain = the car's proven HMI patches (`Audi-MHI2-RVC-fullscreen/CLU7_AU_G11/nav_kombi_patch`,
  `mhi2-touchpad-fix`): **Zulu 8 JDK** (`~/Documents/mhi2-firmware/jdk/zulu8`
  = `/opt/mhi2/jdk8`), class version 46, packaged with Zulu's `jar cf` (manifest `Created-By:
  1.8.0_412 (Azul Systems, Inc.)` — same layout as `nav_kombi_patch.jar`). Unlike those (javac
  `-source 1.2 -target 1.2` from source), only the constructor is changed with javassist, so the
  rest of the class stays the original bytecode.
- Shipped as `/mnt/app/eso/hmi/lsd/jars/connect_disclaimer.jar`, prepended to `BOOTCLASSPATH=` in
  `lsd.sh` (shadows the ROM class, like the car's `nav_kombi_patch.jar` / `carplay_hook.jar`);
  flag `/mnt/persist/no_connect_disclaimer`; both read at MMI start. `./build_disclaimer.sh`
  builds + verifies; `CHECK=1` loads it in a separate J9 on the car (`-Xbootclasspath:<jar>:/ifs/lsd.jxe`,
  harness `HmiJ9Check`) after checking `/ifs/lsd.jxe`'s size; `DEPLOY=1` also installs (backup
  `lsd.sh.pre_disclaimer`); `REMOVE=1` undoes. `build_hmi/` holds Audi code: never commit.

## Google Earth satellite map (licence only; imagery via a patched `libearthmobile.so`)

- **Imagery:** Google 403s User-Agents containing `QNX` and 404s the dbRoot variant
  `type=embedded`. A 7-byte patch of `libearthmobile.so` (`QNX` → `qnx` in the agent, the
  `type=embedded` query item skipped) makes the engine fetch `kh.google.com` directly — that's
  `mhi2-ui-redesign/scripts/patch_earthmobile.py`, see that repo's CHANGELOG (emulator-verified
  2026-11-08). The backend's former `ge_proxy` (and its `DefaultServer` edit of
  `/mnt/gecache/cache_{1,2}/.config/Google/GoogleEarthPlus.conf`) was removed 2026-11-09: the
  engine returns its built-in `http://kh.google.com/` whenever its product type
  (`0xe8976c()`) is non-zero, as on this MIB build, so it never saw a request.
- **Licence:** Audi dropped `satellitemaps_v1` from the service list, so the HMI shuts the view
  down (`ServiceListHandler.updateToken` → `forceServiceShutDown`). While `/mnt/persist/ge_bridge`
  (`SATELLITE_FLAG`, `mbb_relay.h`) exists the relay adds it with an activated licence (the entry
  from the car's own 2018 service list) to `/mbb/services/v1/…` replies and the local service list
  (`mbb_add_satellite`). Checked per request; the HMI reads the list at boot → MMI restart.
- `cd backend && ./build.sh ge-on|ge-off` touches/removes the flag.

## Weather alerts on the map via TPEG-TEC (PLANNED, analysis started 2026-11-05)

Idea (from a friend who did it over RDS-TMC): show weather alerts — thunderstorm, heavy rain,
ice/black ice, snow, fog, wind — as traffic messages on the map. RDS-TMC (ISO 14819-2) has weather
events since v1; we speak TPEG2-TEC, so an alert = a TEC message with a weather cause at a TMC
location. Nothing is implemented yet.

**Decoder findings (`~/Documents/mhi2-firmware/navigation/libTpegBusinessLogic.so`,
stripped ARM; radare2 works).** Strings are GOT-relative: GOT base 0x44320, string = GOT + literal.
- `TECDirectCause::Parse` @0x33c20 (literal pool @0x3405c): MainCause u8, WarningLevel u8, then a
  6-bit selector BitArray (wire bits 0x40 = index 0, 0x20 = index 1, … like the Event selector):
  idx0 unverifiedInformation (flag only), idx1 **SubCause u8**, idx2 LengthAffected (varint),
  idx3 laneRestrictionType u8, idx4 numberOfLanes u8, idx5 free text (LocalizedShortStringArray).
  So our `04 04 03 <cause> 01 00` = cause, WarningLevel 1, no options (WL position now confirmed);
  with a sub-cause: `04 05 04 <cause> <WL> 20 <sub>`.
- `TECToTMC::Convert` @0x173bc: with SubCause != 0 it stores key/value pairs on the TMC record
  (fcn 0x17244, ≤ 10 pairs): (100 + MainCause, SubCause), (3, WarningLevel), (4, laneRestrictionType);
  SubCause == 0 takes another path @0x17aac (not examined). Effect code 7 → TMC events
  0x1d9/0x1dc/0x1dd (fcn 0x1a8d8); LengthAffected → event 0x641.
- The final (cause, sub-cause) → TMC event / icon / text mapping is downstream in
  `navigation/libPathfinderApp.so` (24 MB, own TEC parser copy; texts such as `TMC_THUNDERSTORMS`,
  `tmc_danger_of_aquaplaning_on_route`) — not located. **Verify empirically:** serve a probe stream
  with weather causes/sub-causes at a TMC location known to resolve via the `/tmp/replay.tpg` hook
  and look at the map/list.
- Candidate TEC causes (ISO/TS 21219-15; numbers to verify on the car, sub-cause values unverified):
  6 slippery road (snow/ice/black ice on road), 7 aquaplaning, 9 hazardous driving conditions,
  17 extreme weather (strong wind, hail, thunderstorm, blizzard…), 18 visibility reduced (fog, heavy
  snow/rain…), 19 precipitation (heavy rain, heavy snowfall, hail). WarningLevel 1..4 (informative →
  danger L3). HERE incidents of type `weather` already go out as cause 6 (`cause_code()`).

**Data source (to decide).** ČHMÚ SIVS warnings in CAP 1.2 — docs
https://opendata.chmi.cz/meteorology/weather/alerts/metadata/Dokumentace_CAP.pdf, feed listed by the
WMO registry as http://portal.chmi.cz/files/portal/docs/meteo/om/bulletiny/XOCZ50_OKPR.xml (check it
is current). CAP areas are ORP codes without polygons → need ORP geometry or a mapping. Alternative:
Open-Meteo weather codes at points around the car / along the route (95–99 thunderstorm, 71–77 snow,
66–67 freezing rain, 45–48 fog).

**Location.** The head unit renders TMC-located messages only and we have no Czech TMC table with
coordinates (`samples/tmc_location_codes_v7-5.zip` is the Swiss table). Reuse the TMC codes + OLR
coordinates already in the HERE flow pool (circle + route corridor): attach an alert to the flow TMC
locations inside the warning area / near the hazardous point.

**Next steps:** (1) on-car probe of weather causes/sub-causes; (2) pick the data source; (3) a
`weather_alerts.{cpp,h}` module producing TEC entries, with `tpeg_enc_add_incident` extended to carry
sub-cause + warning level (reuse `util`/`json_util`/`https_client`, see Code organisation).

## Code organisation (2026-11-05)

- **HERE is for traffic only** (flow, incidents, routing for the corridor); search, place names,
  speech go to Google with the service account. No provider fallbacks — keep the binary small.
- **Reuse, don't duplicate:** helpers live in one place — dates/clock/base64/FNV/geo in `util.c`,
  JSON in `json_util` (the only jsmn copy; `JsonDoc` for C++; `json_parse` rejects token trees
  whose sizes don't add up — non-strict jsmn accepts `{"a"}` — so the accessors can never walk
  past the last token; use `json_int`/`json_get_int`, never `(int)` on a JSON number), HTTP/sockets/gzip in `http_util`,
  outbound HTTPS in `https_client`, strings/files/time in `web_util`, logging in `log`. Look
  there before writing a helper; new shared code goes there too.
- **Threads (2026-11-09):** `main()` accepts on all ports and serves every connection on its own
  detached thread (256 KB stack; the deepest path needs ~70 KB on ARM per `-fstack-usage`), at most
  4 at a time on the traffic/POI port and 6 per relay port (a port at its limit waits in its
  backlog). A slow app/relay/POI request no longer delays a traffic poll. State shared between
  requests is guarded where it lives, with a mutex taken through `MutexLock` (`mutex_lock.h`):
  `g_traffic_mu` (HERE pools, route cache, last TPEG — polls take turns), POI cache, Google token,
  news, weather, relay capture counter, server clock (`https_client`), CA bundles (`tls_mbedtls`),
  log. New module state needs the same. No `__thread` (the toolchain is `--disable-tls`).
  mbedTLS is built with `MBEDTLS_THREADING_C`/`_PTHREAD` and the vendored `mbedtls_config.h` must
  say so too (context sizes differ otherwise); `tls_init()` fills its lazily built tables before
  any thread starts; never call `psa_crypto_init()`. QNX 6.5's `getaddrinfo` is reentrant
  (NetBSD resolver state pool in libsocket); zlib's CRC table is static. Verified on the host
  with ThreadSanitizer (module stress over the network + server under concurrent polls/POI).

## Non-negotiable constraints / gotchas

- **OSGi class version MUST stay 46.** Root `build.sh` runs `javap -v` structural
  verification and **aborts** if any patched class isn't version 46 or fails to
  parse. Never bump it; never skip this check.
- **MANIFEST must stay first** in the jar (OSGi requirement). The patcher copies
  entries verbatim and only swaps patched `.class` entries.
- Keep the patch **flag-gated and reversible**. Don't make changes that alter
  stock behavior when `/mnt/persist/traffic_backend_here` is absent.
- Backend is **C99 / gnu++0x, no modern STL**, single-malloc growable buffers —
  it must cross-compile on gcc 4.x for QNX 6.5. Don't introduce C++11+ library
  features that the old toolchain lacks.
- **Network/RAM footprint matters:** the car's WiFi hotspot crashed under heavy
  HERE downloads. Flow is the dominant payload. Respect the adaptive-radius and
  TPEG budget tuning below.

### Tuned constants (don't change blindly — they're empirically balanced)
- `traffic_backend.cpp`: adaptive flow radius via `pick_flow_radius()` —
  `FLOW_RADIUS_URBAN_M=15000` / `MID=30000` / `RURAL=50000`, chosen by density
  (distance to the 150th-nearest incident: ≤30 km→urban, ≤60 km→mid, else rural).
  `HERE_MAX_FLOW=5120`, `HERE_MAX_INCIDENTS=256` (emitted; candidates
  `HERE_INCIDENT_POOL=768` + `HERE_INCIDENT_ROUTE_POOL=256`, flow corridor
  `HERE_MAX_FLOW_ROUTE=1024`). Heading/route aiming: `INC_AHEAD_MAX_KM`,
  `AHEAD_MIN/FULL_KMH`, `INC_ROUTE_KM`/`FLOW_ROUTE_KM`, corridor radii. Clock-1970
  workaround near the `gen = time(NULL)` block.
- `tpeg_encode.c`: `TPEG_FLOW_FRAME_MSGS=250`, `TPEG_FLOW_FRAMES=4`
  (`TPEG_FLOW_MSG_MAX=1000`), `TPEG_ENVELOPE_BUDGET=62000`. **Hard 16-bit
  transport ceiling is 65535** — exceeding it triggers "TransportFrame::Parse
  Checksum failed" and the **entire stream is dropped**. The emit loop stops on
  whichever binds first: message count or byte budget.

## TPEG2 encoder notes

The on-disk (decrypted) TPEG2 layout — Transport / SNI(SCID=0) / TEC(SCID=1) /
TFP(SCID=2) frames — is documented at the top of `backend/tpeg_encode.h`, with
every header/data CRC computed (TISA "CCITT" variant), never replayed.
`backend/tools/tpeg_parse.py` is the reference parser and the oracle for
`enc-test`. ISO 21219-18 PDFs are in `backend/docs/`.

## Current status / open work (2026-10-06)

- **Audi Connect bypass (offline session mint):** implemented in Patch (1),
  deployed, and **road-tested working** — with Audi Connect's serviceList
  unreachable, the head unit mints the session locally and renders live HERE
  traffic. The **data POST path needs no second patch**: the core's
  `http_binary_post(<absolute backend URL>)` does *not* re-run the serviceList
  precondition, so bypassing only the session mint is sufficient (the earlier
  OPEN RISK is resolved).
- **GCC 8.5 Docker backend:** built with the new toolchain, deployed, and
  validated on-device — one dump at Prague fetched 707 incidents + 895 flow via
  mbedTLS and encoded a 62037-byte TPEG. Runs on the car (self-contained ELF,
  no `libstdc++.so.6`).
- **Diagnostic note:** the earlier "shows TMC / createSession
  CoreServiceException" regression was Audi Connect connectivity (serviceList
  unreachable), **not** our backend/payload — now moot thanks to the bypass.
  Oracle strings for triage: `Could not get the serviceList`,
  `ERRORCODE_CONNECTIVITY_ERROR`, `FINISHEDERROR`.

## Working practices in this repo

- Prefer the `grep_search` / `file_search` / `read_file` tools over shell `grep`.
- When the car is unreachable, keep making progress host-side (builds and the
  firmware jar don't need the car); retry SSH periodically.
- Repo-scoped findings live in agent memory under `/memories/repo/`
  (`tpeg-capture.md`, `mhi2-maps-analysis.md`) — consult and update them.
- **Do not commit** `firmware/` jars, `here.key`, or `.env`.
- This is independent research — **no proprietary Audi firmware or HERE keys in
  the repo**. Not affiliated with Audi/VWG/HERE/TomTom.
