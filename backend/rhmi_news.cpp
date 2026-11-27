// rhmi_news.cpp — see rhmi_news.h.
#include "rhmi_news.h"
#include "mutex_lock.h"
#include "util.h"
#include "web_util.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <time.h>

enum { SRC_CT24, SRC_IROZHLAS, SRC_SEZNAM, SRC_NOVINKY, SRC_IDNES, SRC_AKTUALNE };

struct NewsSource {
    const char* name;
    const char* site;
    bool full_text;        // false: the page is walled, show the RSS perex
};

static const NewsSource SOURCES[] = {
    { "ČT24",          "ct24.ceskatelevize.cz", true },
    { "iRozhlas",      "irozhlas.cz",           true },
    { "Seznam Zprávy", "seznamzpravy.cz",       true },
    { "Novinky.cz",    "novinky.cz",            true },
    { "iDNES.cz",      "idnes.cz",              false },   // consent-or-subscribe wall
    { "Aktuálně.cz",   "aktualne.cz",           true },
};

// Category ids are the feedid the HMI sends back. Novinky and Seznam Zprávy
// only publish one (main) feed; ČT24's "hlavni-zpravy" equals its "domaci".
static const char* const CATEGORIES[] = {
    "", "Hlavní zprávy", "Domácí", "Zahraničí", "Ekonomika", "Věda a technologie", "Sport", "Kultura",
};
static const int CATEGORY_COUNT = 7;

struct NewsFeed { int category; int source; const char* url; };

static const NewsFeed FEEDS[] = {
    { 1, SRC_CT24,     "https://ct24.ceskatelevize.cz/rss" },
    { 1, SRC_IROZHLAS, "https://www.irozhlas.cz/rss/irozhlas" },
    { 1, SRC_SEZNAM,   "https://www.seznamzpravy.cz/rss" },
    { 1, SRC_NOVINKY,  "https://www.novinky.cz/rss" },
    { 1, SRC_IDNES,    "https://servis.idnes.cz/rss.aspx?c=zpravodaj" },
    { 1, SRC_AKTUALNE, "https://www.aktualne.cz/rss/" },
    { 2, SRC_CT24,     "https://ct24.ceskatelevize.cz/rss/domaci" },
    { 2, SRC_IROZHLAS, "https://www.irozhlas.cz/rss/irozhlas/section/zpravy-domov" },
    { 2, SRC_IDNES,    "https://servis.idnes.cz/rss.aspx?c=domaci" },
    { 2, SRC_AKTUALNE, "https://www.aktualne.cz/rss/domaci/" },
    { 3, SRC_CT24,     "https://ct24.ceskatelevize.cz/rss/svet" },
    { 3, SRC_IROZHLAS, "https://www.irozhlas.cz/rss/irozhlas/section/zpravy-svet" },
    { 3, SRC_IDNES,    "https://servis.idnes.cz/rss.aspx?c=zahranicni" },
    { 3, SRC_AKTUALNE, "https://www.aktualne.cz/rss/zahranici/" },
    { 4, SRC_CT24,     "https://ct24.ceskatelevize.cz/rss/ekonomika" },
    { 4, SRC_IROZHLAS, "https://www.irozhlas.cz/rss/irozhlas/section/ekonomika" },
    { 4, SRC_IDNES,    "https://servis.idnes.cz/rss.aspx?c=ekonomikah" },
    { 4, SRC_AKTUALNE, "https://www.aktualne.cz/rss/ekonomika/" },
    { 5, SRC_CT24,     "https://ct24.ceskatelevize.cz/rss/veda" },
    { 5, SRC_IROZHLAS, "https://www.irozhlas.cz/rss/irozhlas/section/veda-technologie" },
    { 5, SRC_IDNES,    "https://servis.idnes.cz/rss.aspx?c=technet" },
    { 6, SRC_CT24,     "https://ct24.ceskatelevize.cz/rss/sport" },
    { 6, SRC_IROZHLAS, "https://www.irozhlas.cz/rss/irozhlas/section/sport" },
    { 6, SRC_IDNES,    "https://servis.idnes.cz/rss.aspx?c=sport" },
    { 6, SRC_AKTUALNE, "https://www.aktualne.cz/rss/sport/" },
    { 7, SRC_CT24,     "https://ct24.ceskatelevize.cz/rss/kultura" },
    { 7, SRC_IROZHLAS, "https://www.irozhlas.cz/rss/irozhlas/section/kultura" },
    { 7, SRC_IDNES,    "https://servis.idnes.cz/rss.aspx?c=kultura" },
    { 7, SRC_AKTUALNE, "https://www.aktualne.cz/rss/kultura/" },
};
static const int FEED_COUNT = (int)(sizeof(FEEDS) / sizeof(FEEDS[0]));

static const int  NEWS_MAX_ITEMS   = 48;        // per category, newest first
static const int  NEWS_PAGE_SIZE   = 12;        // rows per HMI page (+ paging rows)
static const int  NEWS_PARSE_MAX   = 220;       // items collected before sorting
static const long NEWS_CACHE_S     = 600;
static const int  NEWS_ARTICLES    = 16;        // extracted articles kept
static const int  NEWS_IMAGES      = 32;        // resized pictures kept
static const size_t NEWS_TEXT_MAX  = 16000;     // bytes of article text
static const size_t NEWS_TTS_MAX   = 3500;      // bytes read out by the HMI

struct CategoryCache { long fetched; int n; NewsItem items[NEWS_MAX_ITEMS]; };
static CategoryCache g_cat[8];
static NewsItem g_parse[NEWS_PARSE_MAX];

struct Article { unsigned id; std::string html, plain, image; bool full; };
static Article g_articles[NEWS_ARTICLES];
static int g_article_next = 0;

struct CachedImage { std::string key, type, data; };
static CachedImage g_images[NEWS_IMAGES];
static int g_image_next = 0;
// Guards all of the above (and news_extract_paragraphs' scratch): news_handle
// holds it for the whole request, fetches included.
static pthread_mutex_t g_news_mu = PTHREAD_MUTEX_INITIALIZER;

// ---- RSS ------------------------------------------------------------------

// Inner text of the first <tag>...</tag> in block, CDATA unwrapped.
static std::string tag_inner(const std::string& block, const char* tag) {
    std::string open = std::string("<") + tag, close = std::string("</") + tag + ">";
    size_t p = 0;
    for (;;) {
        p = block.find(open, p);
        if (p == std::string::npos) return "";
        char c = p + open.size() < block.size() ? block[p + open.size()] : 0;
        if (c == '>' || c == ' ' || c == '\t' || c == '\n') break;   // not <titleX
        p += open.size();
    }
    size_t gt = block.find('>', p);
    size_t end = block.find(close, gt);
    if (gt == std::string::npos || end == std::string::npos) return "";
    std::string s = block.substr(gt + 1, end - gt - 1);
    size_t cd = s.find("<![CDATA[");
    if (cd != std::string::npos) {
        size_t ce = s.find("]]>", cd);
        s = s.substr(cd + 9, ce == std::string::npos ? std::string::npos : ce - cd - 9);
    }
    return s;
}

// url="..." of the first <tag ...> that is an image (no type, or image/*).
static std::string image_attr(const std::string& block, const char* tag) {
    std::string open = std::string("<") + tag + " ";
    size_t p = 0;
    while ((p = block.find(open, p)) != std::string::npos) {
        size_t gt = block.find('>', p);
        if (gt == std::string::npos) break;
        std::string t = block.substr(p, gt - p);
        size_t ty = t.find("type=\"");
        bool image = ty == std::string::npos || t.compare(ty + 6, 6, "image/") == 0;
        size_t u = t.find("url=\"");
        if (image && u != std::string::npos) {
            size_t e = t.find('"', u + 5);
            if (e != std::string::npos) return html_unescape(t.substr(u + 5, e - u - 5));
        }
        p = gt;
    }
    return "";
}

int news_parse_rss(const std::string& xml, int source, NewsItem* items, int max) {
    int n = 0;
    size_t p = 0;
    while (n < max && (p = xml.find("<item", p)) != std::string::npos) {
        size_t e = xml.find("</item>", p);
        if (e == std::string::npos) break;
        std::string it = xml.substr(p, e - p);
        p = e + 7;
        NewsItem& ni = items[n];
        ni.title = html_text(html_unescape(tag_inner(it, "title")));
        ni.link = trim(html_unescape(tag_inner(it, "link")));
        if (ni.title.empty() || ni.link.empty()) continue;
        static const char promo[] = "SOUTĚŽ";                  // iRozhlas competitions
        if (ni.title.compare(0, sizeof(promo) - 1, promo) == 0) continue;
        ni.perex = utf8_truncate(html_text(html_unescape(tag_inner(it, "description"))), 700);
        ni.when = (long) parse_rfc822(trim(tag_inner(it, "pubDate")).c_str());
        ni.image = image_attr(it, "enclosure");
        if (ni.image.empty()) ni.image = image_attr(it, "media:content");
        if (ni.image.empty()) ni.image = image_attr(it, "media:thumbnail");
        ni.source = source;
        ni.id = fnv1a32(FNV32_INIT, ni.link.data(), ni.link.size());
        ++n;
    }
    return n;
}

// Fill g_cat[cat] from its feeds (all of them, merged newest first). Keeps the
// previous list when every feed fails (no link).
static void refresh_category(int cat) {
    int n = 0;
    for (int f = 0; f < FEED_COUNT; ++f) {
        if (FEEDS[f].category != cat) continue;
        std::string xml;
        if (web_get(FEEDS[f].url, xml) != 200) continue;
        n += news_parse_rss(xml, FEEDS[f].source, g_parse + n, NEWS_PARSE_MAX - n);
    }
    if (n == 0) return;
    // Newest first (insertion sort: n is small), then drop duplicate links.
    for (int i = 1; i < n; ++i) {
        NewsItem tmp = g_parse[i];
        int j = i - 1;
        while (j >= 0 && g_parse[j].when < tmp.when) { g_parse[j + 1] = g_parse[j]; --j; }
        g_parse[j + 1] = tmp;
    }
    CategoryCache& c = g_cat[cat];
    c.n = 0;
    for (int i = 0; i < n && c.n < NEWS_MAX_ITEMS; ++i) {
        bool dup = false;
        for (int k = 0; k < c.n && !dup; ++k) dup = c.items[k].id == g_parse[i].id;
        if (!dup) c.items[c.n++] = g_parse[i];
    }
    c.fetched = mono_s();
}

static CategoryCache* category(int cat) {
    if (cat < 1 || cat > CATEGORY_COUNT) return NULL;
    CategoryCache& c = g_cat[cat];
    if (c.n == 0 || mono_s() - c.fetched > NEWS_CACHE_S) refresh_category(cat);
    return c.n > 0 ? &c : NULL;
}

static const NewsItem* find_item(int cat, unsigned id) {
    CategoryCache* c = category(cat);
    for (int pass = 0; pass < 2 && c; ++pass) {
        for (int i = 0; i < c->n; ++i) if (c->items[i].id == id) return &c->items[i];
        if (pass == 0) { refresh_category(cat); c = &g_cat[cat]; }   // dropped off: refetch once
    }
    return NULL;
}

// ---- article text ---------------------------------------------------------

std::string news_extract_paragraphs(const std::string& page, const std::string& perex,
                                    std::string* og_image) {
    if (og_image) {
        size_t m = page.find("property=\"og:image\"");
        size_t tag = m == std::string::npos ? m : page.rfind('<', m);
        if (tag != std::string::npos) {
            std::string t = page.substr(tag, page.find('>', m) - tag);
            size_t c = t.find("content=\"");
            if (c != std::string::npos) {
                size_t e = t.find('"', c + 9);
                *og_image = html_unescape(t.substr(c + 9, e - c - 9));
            }
        }
    }
    // All <p> blocks with their text and position.
    struct Para { size_t start, end; std::string text; };
    static Para paras[400];
    int np = 0;
    size_t p = 0;
    while (np < 400 && (p = page.find("<p", p)) != std::string::npos) {
        char c = p + 2 < page.size() ? page[p + 2] : 0;
        if (c != '>' && c != ' ' && c != '\t' && c != '\n') { p += 2; continue; }
        size_t gt = page.find('>', p), e = page.find("</p>", p);
        if (gt == std::string::npos || e == std::string::npos) break;
        if (gt > e) { p = e + 4; continue; }         // "<p" never closed before "</p>"
        paras[np].start = p;
        paras[np].end = e + 4;
        paras[np].text = html_text(page.substr(gt + 1, e - gt - 1));
        ++np;
        p = e + 4;
    }
    // Anchor on the perex (the article's first paragraph on every source),
    // else on the first long paragraph.
    size_t klen = perex.size() < 24 ? perex.size() : 24;
    while (klen > 0 && klen < perex.size() && ((unsigned char) perex[klen] & 0xC0) == 0x80) --klen;
    std::string key = perex.substr(0, klen);                        // on a UTF-8 boundary
    int start = -1;
    for (int i = 0; i < np && start < 0 && key.size() >= 10; ++i)
        if (paras[i].text.compare(0, key.size(), key) == 0) start = i;
    for (int i = 0; i < np && start < 0; ++i)
        if (paras[i].text.size() >= 80) start = i;
    if (start < 0) return "";
    // Then every following paragraph of the same block: stop at a large gap
    // of markup (related articles, comments) — 30 KB clears video embeds.
    std::string out = "<p>" + xml_escape(paras[start].text) + "</p>";
    size_t total = paras[start].text.size(), last = paras[start].end;
    for (int i = start + 1; i < np && total < NEWS_TEXT_MAX; ++i) {
        if (paras[i].start - last > 30000) break;
        if (paras[i].text.size() < 40) continue;
        out += "<p>" + xml_escape(paras[i].text) + "</p>";
        total += paras[i].text.size();
        last = paras[i].end;
    }
    return out;
}

static const Article& article(const NewsItem& it) {
    for (int i = 0; i < NEWS_ARTICLES; ++i)
        if (g_articles[i].id == it.id && !g_articles[i].html.empty()) return g_articles[i];
    Article& a = g_articles[g_article_next];
    g_article_next = (g_article_next + 1) % NEWS_ARTICLES;
    a.id = it.id;
    a.full = false;
    a.image = it.image;
    a.html.clear();
    if (SOURCES[it.source].full_text) {
        std::string page, ctype, og;
        if (web_get(it.link, page, &ctype) == 200) {
            if (ctype.find("1250") != std::string::npos ||
                page.substr(0, 2048).find("windows-1250") != std::string::npos)
                page = cp1250_to_utf8(page);
            a.html = news_extract_paragraphs(page, it.perex, &og);
            if (a.image.empty()) a.image = og;
        }
    }
    // Keep the extraction only if it is more than the perex we already have.
    if (html_text(a.html).size() > it.perex.size() + 40) {
        a.full = true;
    } else {
        a.html = "<p>" + xml_escape(it.perex) + "</p>";
    }
    std::string plain = html_text(a.html);
    a.plain = plain;
    return a;
}

// ---- formatting -----------------------------------------------------------

// "právě teď" / "před 12 min" / "před 3 h 5 min" / "2. 11. v 08:15".
static std::string ago(long when) {
    if (when <= 0) return "";
    long d = (long) web_now() - when;
    char b[48];
    if (d < 60) return "právě teď";
    if (d < 3600) { snprintf(b, sizeof(b), "před %ld min", d / 60); return b; }
    if (d < 6 * 3600 && (d % 3600) / 60) {
        snprintf(b, sizeof(b), "před %ld h %ld min", d / 3600, (d % 3600) / 60);
        return b;
    }
    if (d < 86400) { snprintf(b, sizeof(b), "před %ld h", d / 3600); return b; }
    struct tm t;
    prague_time((time_t) when, &t);
    snprintf(b, sizeof(b), "%d. %d. v %02d:%02d", t.tm_mday, t.tm_mon + 1, t.tm_hour, t.tm_min);
    return b;
}

// "po 02.11.2026 07:57" (Audi's detail subtitle format).
static std::string stamp(long when) {
    static const char* const wd[7] = { "ne", "po", "út", "st", "čt", "pá", "so" };
    if (when <= 0) return "";
    struct tm t;
    prague_time((time_t) when, &t);
    char b[48];
    snprintf(b, sizeof(b), "%s %02d.%02d.%04d %02d:%02d", wd[t.tm_wday], t.tm_mday,
             t.tm_mon + 1, t.tm_year + 1900, t.tm_hour, t.tm_min);
    return b;
}

static const char* XML_HEAD =
    "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n"
    "<ns2:data xmlns=\"http://remotehmi.audi.de/CUSTOM\" "
    "xmlns:ns2=\"http://www.w3.org/2005/07/scxml\" name=\"rhmidata\">\n<dataUpdate>\n";
static const char* XML_TAIL = "</dataUpdate>\n</ns2:data>\n";

static std::string feeds_xml() {
    std::string x = XML_HEAD;
    x += "<speech id=\"speechNewsFeeds\">\n";
    for (int c = 1; c <= CATEGORY_COUNT; ++c)
        x += "<command id=\"" + str_printf("%d", c) + "\" confirmationPrompt=\"$\">" + CATEGORIES[c] + "</command>\n";
    x += "</speech>\n<viewListGeneric id=\"providers.scxml\" version=\"1\">\n<updating>0</updating>\n"
         "<subtitle>Zprávy online</subtitle>\n<subtitle>Audi connect</subtitle>\n";
    for (int c = 1; c <= CATEGORY_COUNT; ++c) {
        x += "<listText id=\"" + str_printf("%d", c) + "\">" + CATEGORIES[c] + "</listText>\n";
        x += "<listActionData id=\"" + str_printf("%d", c) + "\"></listActionData>\n";
    }
    x += "</viewListGeneric>\n";
    return x + XML_TAIL;
}

static std::string list_xml(int cat, int page) {
    CategoryCache* c = category(cat);
    std::string x = XML_HEAD;
    if (!c) {
        x += "<viewListPreview id=\"list.scxml\" version=\"1\">\n<updating>0</updating>\n"
             "<listActionData><nodata>true</nodata></listActionData>\n</viewListPreview>\n";
        return x + XML_TAIL;
    }
    int pages = (c->n + NEWS_PAGE_SIZE - 1) / NEWS_PAGE_SIZE;
    if (page < 1) page = 1;
    if (page > pages) page = pages;
    int first = (page - 1) * NEWS_PAGE_SIZE, last = first + NEWS_PAGE_SIZE;
    if (last > c->n) last = c->n;
    std::string action_base = "lan=cs_CZ&amp;feedid=" + str_printf("%d", cat) + "&amp;itemid=";

    x += "<speech id=\"speechNewsList\">\n";
    for (int i = first; i < last; ++i) {
        std::string n = str_printf("%d", i - first + 1);
        x += "<command id=\"ITEM_" + n + "\" confirmationPrompt=\"$\">" +
             xml_escape(c->items[i].title) + "</command>\n";
        x += "<ITEM_" + n + "><itemUrl id=\"" + n + "\">" + action_base +
             str_printf("%u", c->items[i].id) + "</itemUrl></ITEM_" + n + ">\n";
    }
    x += "</speech>\n<viewListPreview id=\"list.scxml\" version=\"1\">\n<updating>0</updating>\n";
    x += std::string("<subtitle>") + CATEGORIES[cat] + "</subtitle>\n<subtitle>Zprávy online</subtitle>\n";
    if (page > 1) {
        x += "<listText id=\"previous\">« Předchozí</listText>\n";
        x += "<listActionData id=\"previous\">" + str_printf("%d", page - 1) + "</listActionData>\n";
    }
    for (int i = first; i < last; ++i) {
        const NewsItem& it = c->items[i];
        std::string n = str_printf("%d", i - first + 1), meta = SOURCES[it.source].name;
        std::string when = ago(it.when);
        if (!when.empty()) meta += ", " + when;
        x += "<listText id=\"" + n + "\">" + xml_escape(it.title) + " | " + xml_escape(meta) + "</listText>\n";
        if (!it.image.empty())
            x += "<listTextImage id=\"" + n + "\">imagescaler?type=image/png&amp;width=180&amp;"
                 "height=160&amp;url=" + url_encode(it.image) + "</listTextImage>\n";
        x += "<listActionData id=\"" + n + "\">" + action_base + str_printf("%u", it.id) + "</listActionData>\n";
    }
    if (page < pages) {
        x += "<listText id=\"next\">Další »</listText>\n";
        x += "<listActionData id=\"next\">" + str_printf("%d", page + 1) + "</listActionData>\n";
    }
    x += "</viewListPreview>\n";
    return x + XML_TAIL;
}

static std::string detail_xml(int cat, const NewsItem* it) {
    std::string x =
        "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"no\"?>\n"
        "<ns2:data xmlns:hmi=\"http://remotehmi.audi.de/CUSTOM\" "
        "xmlns:ns2=\"http://www.w3.org/2005/07/scxml\" name=\"rhmidata\">\n<hmi:dataUpdate>\n"
        "<hmi:viewBrowser id=\"detail.scxml\" version=\"1\">\n<hmi:updating>0</hmi:updating>\n";
    if (!it) {
        x += "<hmi:actionData><nodata>true</nodata></hmi:actionData>\n";
    } else {
        const Article& a = article(*it);
        x += "<hmi:subtitle>" + stamp(it->when) + "</hmi:subtitle>\n";
        x += std::string("<hmi:subtitle>") + SOURCES[it->source].name + " · " + CATEGORIES[cat] +
             "</hmi:subtitle>\n<hmi:actionData>\n<tts>" +
             xml_escape(utf8_truncate(it->title + ". " + a.plain, NEWS_TTS_MAX)) + "</tts>\n";
        if (!a.image.empty()) x += "<pictureUrl>" + url_encode(a.image) + "</pictureUrl>\n";
        x += "<displayText>" + xml_escape(it->title) + "</displayText>\n</hmi:actionData>\n";
    }
    x += "</hmi:viewBrowser>\n</hmi:dataUpdate>\n</ns2:data>\n";
    return x;
}

// Audi's article page (680 px column, black, "Audi Type"), including its key
// handler that collapses the text to one line while the car is moving.
static std::string detail_html(int cat, const NewsItem* it) {
    std::string h =
        "<!DOCTYPE html>\n<html><head>\n"
        "<meta http-equiv=\"content-type\" content=\"text/html; charset=utf-8\"/>\n"
        "<style type=\"text/css\">\n"
        "* {margin:0; font-family:'Audi Type'; font-weight:600;}\n"
        "body {background:#000; color:#fff; font-family:'Audi Type'; font-weight:600;}\n"
        ".container {width:680px;}\n"
        ".news.article h1 {font-size:29px; margin-left:25px; margin-bottom:-15px;}\n"
        ".news.article h2 {font-size:21px; margin-left:25px; color:#b4b4b4;}\n"
        ".news.article .body {margin-left:25px; margin-top:20px; font-size:24px;}\n"
        ".news.article p {margin-left:0; margin-top:16px; font-size:24px; line-height:32px;}\n"
        ".news.article .articleImage {float:right; margin-left:30px; margin-bottom:10px;}\n"
        ".news.article .source {font-size:19px; color:#8c8c8c; margin-left:25px; margin-top:28px;}\n"
        ".ellipsis {white-space:nowrap; width:60%; overflow:hidden; text-overflow:ellipsis;}\n"
        ".ellipsis p {display:none;}\n"
        ".ellipsis p:first-of-type {display:block !important; overflow:hidden; "
        "text-overflow:ellipsis; white-space:nowrap;}\n"
        "</style>\n<script>\n"
        "function hmiEvent(event) {\n"
        "  if (event.charCode == 120) document.getElementById(\"description\").className = \"ellipsis\";\n"
        "  if (event.charCode == 121) document.getElementById(\"description\").className = '';\n"
        "}\ndocument.onkeypress = hmiEvent;\n</script>\n";
    if (!it) {
        return h + "<title>Zprávy online</title></head><body><div class=\"container\">"
                   "<div class=\"news article\"><h1>Článek už není k dispozici.</h1></div>"
                   "</div></body></html>\n";
    }
    const Article& a = article(*it);
    const NewsSource& s = SOURCES[it->source];
    std::string meta = s.name;
    std::string when = ago(it->when);
    if (!when.empty()) meta += " · " + when;
    h += std::string("<title>") + s.name + "</title>\n</head>\n<body>\n<div class=\"container\">\n"
         "<div class=\"news article\">\n<h1 class=\"headline\">" + xml_escape(it->title) + "</h1>\n"
         "<img src=\"pic/blueline_710.png\" class=\"separator\"/>\n"
         "<h2 class=\"timeAgo\">" + xml_escape(meta) + "</h2>\n<div class=\"body\">\n";
    if (!a.image.empty())
        h += "<img class=\"articleImage\" src=\"imagescaler?url=" + url_encode(a.image) +
             "&amp;width=220&amp;height=220\"/>\n";
    h += "<div id=\"description\">" + a.html + "</div>\n</div>\n";
    h += std::string("<p class=\"source\">Zdroj: ") + s.name + " (" + s.site + ")";
    if (!a.full)
        h += s.full_text ? " · celý článek se nepodařilo načíst"
                         : " · celý článek je jen na webu vydavatele";
    h += std::string("</p>\n</div>\n</div>\n</body>\n</html>\n");
    (void) cat;
    return h;
}

// Resized picture via wsrv.nl (the head unit has no image codec; publishers
// link multi-MB originals).
static int image_reply(const std::string& query, std::string& ctype, std::string& body) {
    std::string url = query_param(query, "url");
    if (url.empty()) return 404;
    std::string w = query_param(query, "width"), h = query_param(query, "height");
    bool png = query_param(query, "type") == "image/png";
    std::string key = url + "|" + w + "|" + h + (png ? "|png" : "|jpg");
    for (int i = 0; i < NEWS_IMAGES; ++i) {
        if (g_images[i].key == key) { ctype = g_images[i].type; body = g_images[i].data; return 200; }
    }
    // weserv (two domains of the same service; either can be down), then the
    // original if it is small enough for the head unit to decode.
    std::string args = "/?url=" + url_encode(url) + "&w=" + (w.empty() ? "220" : w) + "&h=" +
                       (h.empty() ? "220" : h) + "&fit=cover&output=" + (png ? "png" : "jpg");
    if (!png) args += "&q=80";
    static const char* const resizers[] = { "https://images.weserv.nl", "https://wsrv.nl" };
    bool ok = false;
    for (int i = 0; i < 2 && !ok; ++i) ok = web_get(resizers[i] + args, body) == 200 && body.size() > 64;
    if (ok) {
        ctype = png ? "image/png" : "image/jpeg";
    } else {
        std::string type;
        if (web_get(url, body, &type) != 200 || body.empty() || body.size() > 400 * 1024 ||
            (type.find("jpeg") == std::string::npos && type.find("png") == std::string::npos)) {
            body.clear();
            return 404;
        }
        ctype = type.find("png") != std::string::npos ? "image/png" : "image/jpeg";
    }
    CachedImage& slot = g_images[g_image_next];
    g_image_next = (g_image_next + 1) % NEWS_IMAGES;
    slot.key = key;
    slot.type = ctype;
    slot.data = body;
    return 200;
}

int news_handle(const std::string& path, const std::string& query,
                std::string& content_type, std::string& body) {
    static const std::string base = "/mbb/news/v2/";
    if (path.compare(0, base.size(), base) != 0) return 0;
    MutexLock lock(g_news_mu);
    std::string leaf = path.substr(base.size());
    int cat = atoi(query_param(query, "feedid").c_str());
    if (leaf == "feeds") {
        content_type = "text/xml;charset=utf-8";
        body = feeds_xml();
        return 200;
    }
    if (leaf == "list") {
        content_type = "text/xml;charset=utf-8";
        body = list_xml(cat, atoi(query_param(query, "paginglink").c_str()));
        return 200;
    }
    if (leaf == "detail") {
        unsigned id = (unsigned) strtoul(query_param(query, "itemid").c_str(), NULL, 10);
        const NewsItem* it = find_item(cat, id);
        if (query_param(query, "inHtml") == "true") {
            content_type = "text/html;charset=utf-8";
            body = detail_html(cat, it);
        } else {
            content_type = "text/xml;charset=utf-8";
            body = detail_xml(cat, it);
        }
        return 200;
    }
    if (leaf == "imagescaler") return image_reply(query, content_type, body);
    return 0;
}
