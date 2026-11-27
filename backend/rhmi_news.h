// rhmi_news.h — Czech news for the Audi connect "Zprávy online" app (news_v2).
//
// Audi's remote-HMI template (SCXML, fetched through the MBB relay) is kept;
// only its data requests are answered locally, in the formats captured from
// Audi's own service:
//   feeds?lan=..                       viewListGeneric of categories
//   list?lan=..&feedid=N[&paginglink=P] viewListPreview of articles (+ paging rows)
//   detail?lan=..&feedid=N&itemid=I     viewBrowser (TTS text, picture, title)
//   detail?inHtml=true&...             the article page the HMI's browser renders
//   imagescaler?url=..&width=&height=   resized picture (via wsrv.nl)
// Categories aggregate the RSS feeds of ČT24, iRozhlas, Seznam Zprávy,
// Novinky.cz, iDNES.cz and Aktuálně.cz; article text is extracted from the
// publisher's page (iDNES, behind a consent-or-subscribe wall, shows its RSS
// summary only). Audi's in-page script that shortens the text while driving
// is kept.
#pragma once

#include <string>

// Answer GET /mbb/news/v2/<path>?<query>. Returns the HTTP status with
// content type and body, or 0 if the path is not one of ours (the relay then
// forwards it to Audi: template, pictures).
int news_handle(const std::string& path, const std::string& query,
                std::string& content_type, std::string& body);

// Exposed for host tests.
struct NewsItem;
// Parse an RSS 2.0 document into items[0..max); returns the number stored.
int news_parse_rss(const std::string& xml, int source, NewsItem* items, int max);
// Article paragraphs from a publisher page: anchored on the RSS perex, then
// the following <p> blocks of the same story. Returns "" if nothing usable.
std::string news_extract_paragraphs(const std::string& page, const std::string& perex,
                                    std::string* og_image);

struct NewsItem {
    unsigned id;           // FNV-1a of the link: stable itemid across refreshes
    int source;            // index into the source table
    long when;             // publication time (Unix), 0 if unknown
    std::string title, link, perex, image;
};
