// rhmi_test.cpp — host test for the local Audi connect apps (Czech news and
// weather). Not deployed.
//
//   rhmi_test                 offline checks against samples/news/*
//   rhmi_test live <target>   run one request through the handlers against the
//                             real sites and print the reply, e.g.
//                             rhmi_test live '/mbb/news/v2/list?feedid=1'
//
// Build: ./build.sh rhmi-test
#include "google_auth.h"
#include "rhmi_news.h"
#include "rhmi_weather.h"
#include "util.h"
#include "web_util.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

static int failures = 0;

#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); \
                   printf("\n"); failures++; } } while (0)

static std::string slurp(const char* path) {
    std::string s;
    FILE* f = fopen(path, "rb");
    if (!f) return s;
    char b[8192];
    size_t n;
    while ((n = fread(b, 1, sizeof(b), f)) > 0) s.append(b, n);
    fclose(f);
    return s;
}

static NewsItem items[64];

static void rss_case(const char* file, int min_items, bool images) {
    std::string xml = slurp(file);
    if (xml.empty()) { printf("== SKIP %s (missing)\n", file); return; }
    int n = news_parse_rss(xml, 0, items, 64);
    int with_img = 0, dated = 0;
    for (int i = 0; i < n; ++i) {
        if (!items[i].image.empty()) ++with_img;
        if (items[i].when > 1700000000) ++dated;
    }
    printf("== %-36s %2d items, %2d dated, %2d with image | %.60s\n", file, n, dated, with_img,
           n ? items[0].title.c_str() : "");
    CHECK(n >= min_items, "%s: %d items", file, n);
    CHECK(dated == n, "%s: %d/%d dated", file, dated, n);
    if (images) CHECK(with_img >= n / 2, "%s: only %d images", file, with_img);
    for (int i = 0; i < n; ++i) {
        CHECK(items[i].title.find('<') == std::string::npos && items[i].title.find("&amp;") == std::string::npos,
              "%s: raw markup in title '%s'", file, items[i].title.c_str());
        CHECK(items[i].link.compare(0, 8, "https://") == 0, "%s: link '%s'", file, items[i].link.c_str());
        CHECK(items[i].title.compare(0, 7, "SOUTĚŽ") != 0, "%s: promo kept '%s'", file, items[i].title.c_str());
    }
}

static void extract_case(const char* rss, const char* page, size_t min_chars) {
    std::string x = slurp(rss), p = slurp(page);
    if (x.empty() || p.empty()) { printf("== SKIP %s\n", page); return; }
    int n = news_parse_rss(x, 0, items, 1);
    std::string og;
    std::string html = news_extract_paragraphs(p, n ? items[0].perex : "", &og);
    std::string text = html_text(html);
    int paras = 0;
    for (size_t k = html.find("<p>"); k != std::string::npos; k = html.find("<p>", k + 1)) ++paras;
    printf("== %-36s %2d paragraphs, %5lu chars, og:image=%s\n   %.110s\n", page, paras,
           (unsigned long) text.size(), og.empty() ? "no" : "yes", text.c_str());
    CHECK(text.size() >= min_chars, "%s: only %lu chars", page, (unsigned long) text.size());
    CHECK(n && text.compare(0, 20, items[0].perex.substr(0, 20)) == 0, "%s: does not start at the perex", page);
}

int main(int argc, char** argv) {
    if (argc > 2 && !strcmp(argv[1], "live")) {
        if (getenv("GOOGLE_SA")) google_auth_load(getenv("GOOGLE_SA"), NULL);   // place names
        if (getenv("WEATHER_ASSETS")) weather_set_asset_dir(getenv("WEATHER_ASSETS"));
        std::string target = argv[2];
        size_t q = target.find('?');
        std::string path = target.substr(0, q), query = q == std::string::npos ? "" : target.substr(q + 1);
        std::string ctype, body;
        int status = news_handle(path, query, ctype, body);
        if (!status) status = weather_handle(path, query, ctype, body);
        fprintf(stderr, "status %d, %s, %lu bytes\n", status, ctype.c_str(), (unsigned long) body.size());
        if (ctype.compare(0, 6, "image/") == 0) {
            FILE* f = fopen("/tmp/rhmi_test_image", "wb");
            if (f) { fwrite(body.data(), 1, body.size(), f); fclose(f); }
            fprintf(stderr, "image written to /tmp/rhmi_test_image\n");
        } else {
            fwrite(body.data(), 1, body.size(), stdout);
        }
        return status == 200 ? 0 : 1;
    }

    rss_case("samples/news/rss_ct24.xml", 25, true);
    rss_case("samples/news/rss_irozhlas.xml", 15, true);
    rss_case("samples/news/rss_seznam.xml", 25, false);
    rss_case("samples/news/rss_novinky.xml", 25, false);
    rss_case("samples/news/rss_idnes.xml", 25, true);
    rss_case("samples/news/rss_aktualne.xml", 15, true);

    extract_case("samples/news/rss_ct24.xml", "samples/news/page_ct24.html", 600);
    extract_case("samples/news/rss_seznam.xml", "samples/news/page_seznamzpravy.html", 2500);
    extract_case("samples/news/rss_novinky.xml", "samples/news/page_novinky.html", 3000);
    extract_case("samples/news/rss_aktualne.xml", "samples/news/page_aktualne.html", 2000);
    {
        // Broken pages (found by fuzzing): no '<' before og:image used to throw
        // std::out_of_range; a "<p" left open swallowed the rest of the page.
        std::string og = "x";
        news_extract_paragraphs("property=\"og:image\" content=\"a\">", "", &og);
        CHECK(og == "x", "og:image without a tag: '%s'", og.c_str());
        std::string p = "<p class=x</p><p>" + std::string(100, 'a') + "</p>";
        CHECK(html_text(news_extract_paragraphs(p, "", &og)) == std::string(100, 'a'),
              "unclosed <p");
    }

    // Text helpers.
    CHECK(html_text("A&nbsp;<b>B</b>.\n  C &#269;&#x161; &bdquo;x&ldquo;") ==
          "A B. C \xC4\x8D\xC5\xA1 \xE2\x80\x9Ex\xE2\x80\x9C", "html_text: '%s'",
          html_text("A&nbsp;<b>B</b>.\n  C &#269;&#x161; &bdquo;x&ldquo;").c_str());
    CHECK(cp1250_to_utf8("\x8a\x9a\xe8\xf8") == "\xC5\xA0\xC5\xA1\xC4\x8D\xC5\x99", "cp1250");
    CHECK(parse_rfc822("Mon, 02 Nov 2026 11:08:00 +0100") == parse_rfc822("Mon, 02 Nov 2026 10:08:00 GMT"),
          "rfc822 zones");
    struct tm t;
    prague_time(parse_rfc822("Mon, 02 Nov 2026 10:08:00 GMT"), &t);
    CHECK(t.tm_hour == 11, "CET: %d", t.tm_hour);                  // winter: UTC+1
    prague_time(parse_rfc822("Mon, 06 Jul 2026 10:08:00 GMT"), &t);
    CHECK(t.tm_hour == 12, "CEST: %d", t.tm_hour);                 // summer: UTC+2

    printf(failures ? "== %d FAILURE(S) ==\n" : "== all checks passed ==\n", failures);
    return failures ? 1 : 0;
}
