#include "catalog.h"
#include "platform.h"
#include "http.h"
#include "json.h"
#include <algorithm>
#include <ctype.h>
#include <stdio.h>
#include <string.h>

namespace {

const char* GRAPHQL = "https://games.geforce.com/graphql";
const char* CLIENT_ID = "ec7e38d4-03af-4b58-b131-cfb0495903ab";
const char* CLIENT_VERSION = "2.0.89.154";
const char* UA = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/152.0.0.0 Safari/537.36";
const char* ORIGIN = "https://play.geforcenow.com";
const int PAGE_SIZE = 200;
// Some networks stop a connection to some servers after about 16 KB (seen in Russia): a page of 200 games is close to
// a megabyte, about 4.7 KB a game. Once a reply stops part way, the game list comes in pages of SMALL_PAGE games with
// two pictures and the short description, about 1 KB a game, and All games keeps the SMALL_CATALOG most popular: each
// page is a connection of its own (with a 16 KB limit, 300 games took 7 seconds on a test console).
const int SMALL_PAGE = 10;
const size_t SMALL_CATALOG = 500;
bool smallPages;
// Most popular first, as the web client's "Most Popular" (its sortOrderDefinitions). The relevance it used to ask for
// only means something with a search, so without one everything came back A to Z. The library is sorted by last played
// afterwards (LaterPlayed).
const char* SORT = "itemMetadata.gfnPopularityRank:ASC,sortName:ASC";

const char* QUERY =
	"query GetCatalogApps($vpcId: String!, $locale: String!, $sortString: String!, $fetchCount: Int!, $cursor: String!, "
	"$filters: AppFilterFields!) { apps(vpcId: $vpcId, language: $locale, orderBy: $sortString, first: $fetchCount, "
	"after: $cursor, filters: $filters) { items { id title variants { id appStore gfn { library { lastPlayedDate status selected } features { ... on GfnSubscriptionFeatureValue { key value } } } } "
	"images { HERO_IMAGE MARQUEE_HERO_IMAGE FEATURE_IMAGE TV_BANNER SCREENSHOTS KEY_ART KEY_IMAGE GAME_BOX_ART } DESCRIPTION GENRES } "
	"pageInfo { hasNextPage endCursor } } }";

std::vector<std::string> Headers(const std::string& jwt, bool graphql) {
	std::vector<std::string> h;
	h.push_back(graphql ? "Accept: application/json, text/plain, */*" : "Accept: application/json");
	h.push_back("Authorization: GFNJWT " + jwt);
	h.push_back(std::string("nv-client-id: ") + CLIENT_ID);
	h.push_back(graphql ? "nv-client-type: NATIVE" : "nv-client-type: BROWSER");
	h.push_back(std::string("nv-client-version: ") + CLIENT_VERSION);
	h.push_back(graphql ? "nv-client-streamer: NVIDIA-CLASSIC" : "nv-client-streamer: WEBRTC");
	h.push_back("nv-device-os: WINDOWS");
	h.push_back("nv-device-type: DESKTOP");
	if (graphql) {
		h.push_back(std::string("Origin: ") + ORIGIN);
		h.push_back(std::string("Referer: ") + ORIGIN + "/");
		h.push_back("nv-device-make: UNKNOWN");
		h.push_back("nv-device-model: UNKNOWN");
		h.push_back("nv-browser-type: CHROME");
	}
	h.push_back(std::string("User-Agent: ") + UA);
	return h;
}

bool AllDigits(const std::string& text) {
	if (text.empty())
		return false;
	for (size_t i = 0; i < text.size(); i++)
		if (text[i] < '0' || text[i] > '9')
			return false;
	return true;
}

// The console's font is ASCII: typographic quotes and dashes become plain ones, trademark signs go, anything else is ?
std::string Ascii(const std::string& utf8) {
	std::string out;
	for (size_t i = 0; i < utf8.size(); ) {
		unsigned char c = (unsigned char)utf8[i];
		if (c < 0x80) {
			out += (char)c;
			i++;
			continue;
		}
		size_t length = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
		unsigned int code = 0;
		if (length == 2 && i + 1 < utf8.size())
			code = ((c & 0x1F) << 6) | (utf8[i + 1] & 0x3F);
		else if (length == 3 && i + 2 < utf8.size())
			code = ((c & 0x0F) << 12) | ((utf8[i + 1] & 0x3F) << 6) | (utf8[i + 2] & 0x3F);
		i += length;
		if (code == 0x2122 || code == 0xAE || code == 0xA9)
			continue;
		if (code == 0x2018 || code == 0x2019)
			out += '\'';
		else if (code == 0x201C || code == 0x201D)
			out += '"';
		else if (code == 0x2013 || code == 0x2014)
			out += '-';
		else if (code == 0xA0)
			out += ' ';
		else if (code >= 0xC0 && code <= 0xFF)
			out += "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYTsaaaaaaaceeeeiiiidnooooo/ouuuuyty"[code - 0xC0];
		else
			out += '?';
	}
	return out;
}

// The description fields to ask for. Their names aren't documented: the first the API accepts is used, and with none
// of them games have no description.
const char* const DESCRIPTION_FIELDS[] = { "longDescription shortDescription", "description", "" };
int descriptionField;

// The genres field isn't documented either: without it the Home tab has no genre rows
bool askGenres = true;

std::string Query() {
	std::string query = QUERY;
	size_t at = query.find("DESCRIPTION");
	query.replace(at, 11, smallPages && descriptionField == 0 ? "shortDescription" : DESCRIPTION_FIELDS[descriptionField]);
	if (smallPages) {
		at = query.find("images {");
		query.replace(at, query.find('}', at) + 1 - at, "images { TV_BANNER HERO_IMAGE }");
	}
	at = query.find("GENRES");
	return query.replace(at, 6, askGenres ? "genres" : "");
}

// "Role-Playing", "ROLE_PLAYING" and "role playing" all become "ROLEPLAYING "
void AddGenre(const std::string& name, std::string& genres) {
	for (size_t i = 0; i < name.size(); i++) {
		char c = name[i];
		if (c >= 'a' && c <= 'z')
			genres += (char)(c - 32);
		else if (c >= 'A' && c <= 'Z')
			genres += c;
	}
	genres += ' ';
}

// Description text for the UI: ASCII, without HTML tags, and spaces collapsed
std::string PlainText(const std::string& html) {
	std::string text, ascii = Ascii(html);
	bool tag = false, space = false;
	for (size_t i = 0; i < ascii.size(); i++) {
		char c = ascii[i];
		if (c == '<') {
			tag = true;
			if (!text.empty())
				space = true;
			continue;
		}
		if (tag) {
			tag = c != '>';
			continue;
		}
		if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
			space = !text.empty();
			continue;
		}
		if (space) {
			text += ' ';
			space = false;
		}
		text += c;
	}
	// The common HTML entities
	static const char* const entities[][2] = { { "&amp;", "&" }, { "&quot;", "\"" }, { "&#39;", "'" }, { "&apos;", "'" },
		{ "&lt;", "<" }, { "&gt;", ">" }, { "&nbsp;", " " } };
	for (size_t e = 0; e < sizeof(entities) / sizeof(entities[0]); e++)
		for (size_t at = text.find(entities[e][0]); at != std::string::npos; at = text.find(entities[e][0], at + 1))
			text.replace(at, strlen(entities[e][0]), entities[e][1]);
	return text;
}

// An image field is a URL or a list of them
std::string FirstUrl(const Json* images, const char* key) {
	const Json* field = JsonGet(images, key);
	if (!field)
		return std::string();
	if (field->type == JSON_ARRAY)
		return field->child && field->child->type == JSON_STRING ? field->child->text : std::string();
	return field->type == JSON_STRING ? field->text : std::string();
}

bool StoreFirst(const GameStore& a, const GameStore& b) {
	if (a.owned != b.owned)
		return a.owned;
	if (!a.owned)
		return false;    // the rest keep the catalog's order
	if (a.selected != b.selected)
		return a.selected;
	return a.lastPlayed > b.lastPlayed;
}

void TakeItem(const Json* item, std::vector<Game>& games) {
	Game game;
	game.title = Ascii(JsonString(item, "title"));
	std::string id = JsonString(item, "id");
	const Json* variants = JsonGet(item, "variants");
	const Json* chosen = nullptr;
	for (const Json* v = variants ? variants->child : nullptr; v; v = v->next) {
		if (!chosen && AllDigits(JsonString(v, "id")))
			chosen = v;
		const Json* library = JsonGet(JsonGet(v, "gfn"), "library");
		std::string played = JsonString(library, "lastPlayedDate");
		if (game.lastPlayed.empty() && !played.empty())
			game.lastPlayed = played;
		// Every store version, for the game page's store choice
		if (AllDigits(JsonString(v, "id"))) {
			std::string status = JsonString(library, "status");
			GameStore store;
			store.appId = JsonString(v, "id");
			store.store = JsonString(v, "appStore");
			store.lastPlayed = played;
			store.owned = !status.empty() && status != "NOT_OWNED";
			const Json* selected = JsonGet(library, "selected");
			store.selected = store.owned && selected && selected->number != 0;
			game.stores.push_back(store);
		}
		// Ray tracing on GeForce NOW's servers (the web client's RTX filter): kept with the genres as RTXENABLED, for
		// Home's RTX ON row
		const Json* features = JsonGet(JsonGet(v, "gfn"), "features");
		for (const Json* f = features && features->type == JSON_ARRAY ? features->child : nullptr; f; f = f->next)
			if (JsonString(f, "key") == "RTX_ENABLED" && JsonString(f, "value") != "false" &&
				game.genres.find("RTXENABLED ") == std::string::npos)
				AddGenre("RTX_ENABLED", game.genres);
	}
	if (!chosen && variants && !AllDigits(id))
		chosen = variants->child;
	game.appId = chosen ? JsonString(chosen, "id") : id;
	game.store = chosen ? JsonString(chosen, "appStore") : std::string();
	// An owned store rather than the first in the list: the one GeForce NOW has selected, else the last played
	std::stable_sort(game.stores.begin(), game.stores.end(), StoreFirst);
	if (!game.stores.empty()) {
		game.appId = game.stores[0].appId;
		game.store = game.stores[0].store;
	}
	// Wide art suits the tiles; the square image or the box art when a game has nothing wider
	const Json* images = JsonGet(item, "images");
	game.art = FirstUrl(images, "TV_BANNER");
	if (game.art.empty())
		game.art = FirstUrl(images, "KEY_ART");
	if (game.art.empty())
		game.art = FirstUrl(images, "KEY_IMAGE");
	if (game.art.empty())
		game.art = FirstUrl(images, "GAME_BOX_ART");
	// The game's page: the biggest wide picture it has
	static const char* const heroes[] = { "HERO_IMAGE", "MARQUEE_HERO_IMAGE", "FEATURE_IMAGE", "SCREENSHOTS", "TV_BANNER" };
	for (size_t h = 0; h < sizeof(heroes) / sizeof(heroes[0]) && game.hero.empty(); h++)
		game.hero = FirstUrl(images, heroes[h]);
	if (game.hero.empty())
		game.hero = game.art;
	std::string description = JsonString(item, "longDescription");
	if (description.empty())
		description = JsonString(item, "shortDescription");
	if (description.empty())
		description = JsonString(item, "description");
	game.description = PlainText(description);
	const Json* genres = JsonGet(item, "genres");
	for (const Json* g = genres && genres->type == JSON_ARRAY ? genres->child : nullptr; g; g = g->next)
		if (g->type == JSON_STRING)
			AddGenre(g->text, game.genres);
	if (!game.appId.empty() && !game.title.empty())
		games.push_back(game);
}

bool LaterPlayed(const Game& a, const Game& b) {
	if (a.lastPlayed != b.lastPlayed)
		return a.lastPlayed > b.lastPlayed;    // ISO 8601 sorts as text; never played (empty) goes last
	return a.title < b.title;
}

}  // namespace

namespace {

// serverInfo's metaData: "gfn-regions" names the regions, comma separated, and each name is a key of its own whose value
// is that region's CloudMatch. Only names it lists and https addresses on the usual port count, as in OpenNOW.
std::vector<Region> ReadRegions(const Json* reply) {
	std::vector<Region> regions;
	Json* metaData = JsonGet(reply, "metaData");
	std::vector<std::string> names;
	for (Json* e = metaData ? metaData->child : nullptr; e; e = e->next) {
		if (JsonString(e, "key") != "gfn-regions")
			continue;
		std::string list = JsonString(e, "value") + ",";
		size_t start = 0, comma;
		while ((comma = list.find(',', start)) != std::string::npos) {
			size_t a = list.find_first_not_of(' ', start), b = list.find_last_not_of(' ', comma - 1);
			if (a != std::string::npos && a < comma && b >= a)
				names.push_back(list.substr(a, b - a + 1));
			start = comma + 1;
		}
	}
	for (Json* e = metaData ? metaData->child : nullptr; e; e = e->next) {
		std::string name = JsonString(e, "key"), url = JsonString(e, "value");
		if (name.empty() || std::find(names.begin(), names.end(), name) == names.end())
			continue;
		while (!url.empty() && url[url.size() - 1] == '/')
			url.erase(url.size() - 1);
		size_t host = 8;
		if (url.compare(0, host, "https://") != 0 || url.size() <= host ||
			url.find_first_of("/@?#", host) != std::string::npos)
			continue;
		size_t colon = url.find(':', host);
		if (colon != std::string::npos && url.substr(colon) != ":443")
			continue;
		Region region;
		region.name = name;
		region.url = url;
		regions.push_back(region);
	}
	// In the provider's order: NVIDIA's goes by area (the USA, Canada, Europe, Asia), easier to step through than A to Z
	return regions;
}

}  // namespace

std::string CatalogVpcId(const std::string& jwt, const std::string& base, std::vector<Region>* regions) {
	if (regions)
		regions->clear();
	// A few tries: on a jittery connection (satellite) one request can time out, and the wrong VPC id gives a wrong
	// or empty library. A partner account asking NVIDIA's servers gets an NVIDIA region (NP-MIA-04 for ABYA in
	// Brazil instead of NPA-ABY-...): its library comes back empty and its games are refused.
	HttpResponse response;
	std::string error;
	for (int attempt = 1; attempt <= 3; attempt++) {
		error.clear();
		if (HttpRequest("GET", base + "/v2/serverInfo", Headers(jwt, false), "", nullptr, response, error) && response.status == 200) {
			Json* reply = JsonParse(response.body);
			std::string id = JsonString(JsonGet(reply, "requestStatus"), "serverId");
			if (regions && !id.empty())
				*regions = ReadRegions(reply);
			JsonFree(reply);
			if (!id.empty()) {
				Log("Catalog: VPC id %s", id.c_str());
				return id;
			}
		}
		Log("Catalog: serverInfo try %d failed (HTTP %d %s)", attempt, response.status, error.c_str());
		if (attempt < 3)
			Sleep(1000 * attempt);
	}
	Log("Catalog: no VPC id from serverInfo, using GFN-PC");
	return "GFN-PC";
}

bool CatalogFetch(const std::string& jwt, const std::string& vpcId, bool ownedOnly, size_t maxGames,
	std::vector<Game>& games, std::string& error) {
	games.clear();
	std::string cursor;
	const char* filters = ownedOnly ? "{\"variants\":{\"gfn\":{\"library\":{\"status\":{\"notEquals\":\"NOT_OWNED\"}}}}}" : "{}";
	while (games.size() < (smallPages && !ownedOnly && maxGames > SMALL_CATALOG ? SMALL_CATALOG : maxGames)) {
		char numbers[32];
		_snprintf(numbers, sizeof(numbers), "%d", smallPages ? SMALL_PAGE : PAGE_SIZE);
		numbers[sizeof(numbers) - 1] = 0;
		std::string body = std::string("{\"query\":") + JsonQuote(Query()) + ",\"variables\":{\"vpcId\":" + JsonQuote(vpcId) +
			",\"locale\":\"pl_PL\",\"sortString\":\"" + std::string(SORT) + "\",\"fetchCount\":" + numbers +
			",\"cursor\":" + JsonQuote(cursor) + ",\"filters\":" + filters + "}}";
		HttpResponse response;
		if (!HttpRequest("POST", GRAPHQL, Headers(jwt, true), body, "application/json", response, error)) {
			if (!smallPages && error.find(HTTP_STALLED) == 0) {
				Log("Catalog: %s, asking for %d games at a time from now on", error.c_str(), SMALL_PAGE);
				smallPages = true;
				error.clear();
				games.clear();
				cursor.clear();
				continue;
			}
			break;
		}
		Json* reply = JsonParse(response.body);
		const Json* apps = JsonGet(JsonGet(reply, "data"), "apps");
		if (response.status != 200 || !apps) {
			const Json* errors = JsonGet(reply, "errors");
			std::string message = errors && errors->child ? JsonString(errors->child, "message") : std::string();
			if (message.find("Cannot query field") != std::string::npos && askGenres &&
				message.find("genres") != std::string::npos) {
				Log("Catalog: no genres field, the Home tab has no genre rows");
				askGenres = false;
				JsonFree(reply);
				games.clear();
				cursor.clear();
				continue;
			}
			if (message.find("Cannot query field") != std::string::npos && DESCRIPTION_FIELDS[descriptionField][0]) {
				// The API doesn't know these description fields: start over with the next ones
				Log("Catalog: no %s field, trying the next", DESCRIPTION_FIELDS[descriptionField]);
				descriptionField++;
				JsonFree(reply);
				games.clear();
				cursor.clear();
				continue;
			}
			char text[160];
			_snprintf(text, sizeof(text), "HTTP %d %s", response.status,
				errors && errors->child ? JsonString(errors->child, "message").c_str() : "");
			text[sizeof(text) - 1] = 0;
			error = text;
			JsonFree(reply);
			break;
		}
		const Json* items = JsonGet(apps, "items");
		if (ownedOnly && cursor.empty() && !(items && items->child))
			Log("Catalog: empty library reply: %.300s", response.body.c_str());
		for (const Json* item = items ? items->child : nullptr; item && games.size() < maxGames; item = item->next)
			TakeItem(item, games);
		const Json* page = JsonGet(apps, "pageInfo");
		bool more = JsonGet(page, "hasNextPage") && JsonGet(page, "hasNextPage")->number != 0;
		cursor = JsonString(page, "endCursor");
		JsonFree(reply);
		if (!more || cursor.empty())
			break;
	}
	if (!ownedOnly && askGenres) {
		// Every genre name in the catalog once, to check the Home tab's genre rows against
		std::string seen = " ";
		for (size_t g = 0; g < games.size(); g++)
			for (size_t at = 0, end; (end = games[g].genres.find(' ', at)) != std::string::npos; at = end + 1) {
				std::string name = games[g].genres.substr(at, end - at + 1);
				if (seen.find(" " + name) == std::string::npos)
					seen += name;
			}
		Log("Catalog: genres:%s", seen.c_str());
	}
	if (ownedOnly) {
		std::stable_sort(games.begin(), games.end(), LaterPlayed);
		unsigned several = 0;
		for (size_t g = 0; g < games.size(); g++)
			several += games[g].stores.size() > 1 && games[g].stores[1].owned;
		Log("Catalog: %u of them on several stores", several);
	}
	Log("Catalog: %u %s", (unsigned)games.size(), ownedOnly ? "games in the library" : "games in the catalog");
	return !games.empty() || error.empty();
}

// Linked stores and their syncs: the queries play.geforcenow.com makes, as OpenNOW's account connections (MIT)
const char* LINKED_STORES_QUERY = "{ userAccount { storesData { store accountLinkingData { userIdentifier "
	"accountSyncingData { totalNumberOfSyncedGfnGames syncState syncDate } } } } }";
const char* ACCOUNT_LINKING = "https://als.geforcenow.com/v1";

bool CatalogLinkedStores(const std::string& jwt, std::vector<LinkedStore>& stores, std::string& error) {
	stores.clear();
	HttpResponse response;
	if (!HttpRequest("POST", GRAPHQL, Headers(jwt, true), std::string("{\"query\":") + JsonQuote(LINKED_STORES_QUERY) + "}",
		"application/json", response, error))
		return false;
	Json* reply = JsonParse(response.body);
	const Json* list = JsonGet(JsonGet(JsonGet(reply, "data"), "userAccount"), "storesData");
	if (response.status != 200 || !list) {
		const Json* errors = JsonGet(reply, "errors");
		error = errors && errors->child ? JsonString(errors->child, "message") : std::string("no store list");
		char status[32];
		_snprintf(status, sizeof(status), " (HTTP %d)", response.status);
		status[sizeof(status) - 1] = 0;
		error += status;
		JsonFree(reply);
		return false;
	}
	for (const Json* s = list->child; s; s = s->next) {
		const Json* linking = JsonGet(s, "accountLinkingData");
		if (!linking || linking->type == JSON_NULL)
			continue;
		const Json* sync = JsonGet(linking, "accountSyncingData");
		LinkedStore store;
		store.store = JsonString(s, "store");
		for (size_t i = 0; i < store.store.size(); i++)
			store.store[i] = store.store[i] == ' ' || store.store[i] == '-' ? '_' : (char)toupper((unsigned char)store.store[i]);
		if (store.store == "UBISOFT" || store.store == "UBISOFT_CONNECT")
			store.store = "UPLAY";
		else if (store.store == "BATTLE_NET" || store.store == "BLIZZARD")
			store.store = "BATTLENET";
		else if (store.store == "EPIC_GAMES" || store.store == "EPIC_GAMES_STORE")
			store.store = "EPIC";
		store.user = JsonString(linking, "userIdentifier");
		store.syncState = JsonString(sync, "syncState");
		store.syncDate = JsonString(sync, "syncDate");
		store.games = (int)JsonNumber(sync, "totalNumberOfSyncedGfnGames", 0);
		if (!store.store.empty())
			stores.push_back(store);
	}
	JsonFree(reply);
	return true;
}

std::vector<std::string> LinkingHeaders(const std::string& jwt) {
	std::vector<std::string> h;
	h.push_back("Accept: application/json, text/plain, */*");
	h.push_back("Authorization: Bearer " + jwt);
	h.push_back(std::string("Origin: ") + ORIGIN);
	h.push_back(std::string("Referer: ") + ORIGIN + "/");
	h.push_back(std::string("User-Agent: ") + UA);
	return h;
}

bool CatalogLinkUrl(const std::string& jwt, const std::string& store, const std::string& redirect, std::string& url,
	std::string& error) {
	url.clear();
	HttpResponse response;
	if (!HttpRequest("GET", std::string(ACCOUNT_LINKING) + "/login_url?platform=" + UrlEncode(store) + "&redirect_uri=" +
		UrlEncode(redirect) + "&client_id=gfn-pc", LinkingHeaders(jwt), "", nullptr, response, error))
		return false;
	Json* reply = JsonParse(response.body);
	url = JsonString(reply, "login_url");
	JsonFree(reply);
	if (response.status != 200 || url.empty()) {
		char text[64];
		_snprintf(text, sizeof(text), "HTTP %d", response.status);
		text[sizeof(text) - 1] = 0;
		error = text;
		if (!response.body.empty())
			error += " " + response.body.substr(0, 160);
		url.clear();
		return false;
	}
	return true;
}

bool CatalogSyncStore(const std::string& jwt, const std::string& store, std::string& error) {
	std::vector<std::string> h = LinkingHeaders(jwt);
	HttpResponse response;
	if (!HttpRequest("POST", std::string(ACCOUNT_LINKING) + "/sync/" + store, h, "{}", "application/json", response, error))
		return false;
	// 202: accepted, NVIDIA reads the store's library in the background
	if (response.status != 202 && response.status != 200) {
		char text[64];
		_snprintf(text, sizeof(text), "HTTP %d", response.status);
		text[sizeof(text) - 1] = 0;
		error = text;
		if (!response.body.empty())
			error += " " + response.body.substr(0, 160);
		return false;
	}
	return true;
}

std::string CatalogImageUrl(const std::string& art, int width) {
	if (art.empty() || art.find("img.nvidiagrid.net") == std::string::npos)
		return art;
	char suffix[32];
	_snprintf(suffix, sizeof(suffix), ";f=jpeg;w=%d", width);
	suffix[sizeof(suffix) - 1] = 0;
	return art + suffix;
}
