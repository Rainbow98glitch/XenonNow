// GeForce NOW sign-in, CloudMatch session and NVST signalling. Protocol details follow OpenNOW-vita (MPL-2.0,
// src/gfn/*.rs) and tools/gfnproto.py, which was tested against the live service first.
#include "gfn.h"
#include "update.h"
#include "platform.h"
#include "http.h"
#include "json.h"
#include "ws.h"
#include "net.h"
#include "ui.h"
#include "sdp.h"
#include "webrtc.h"
#include "video.h"
#include "audio.h"
#include "sctp.h"
#include "overlay.h"

#include "settings.h"
#include "catalog.h"

namespace {
// 960x544 has 43% fewer pixels than 1280x720 for the console to decode, so each picture reaches the screen sooner;
// the GPU scales it up. The settings screen picks 1280x720 or 1920x1080 instead.
int streamWidth = 960, streamHeight = 544;
Settings settings;

void ApplySettings() {
	settings = SettingsLoad();
	streamWidth = RESOLUTION_WIDTH[settings.resolution];
	streamHeight = RESOLUTION_HEIGHT[settings.resolution];
}
}  // namespace
#include "input.h"
#include <stdio.h>
#include <stdlib.h>
#include <vector>

namespace {

// NVIDIA's login client and identity provider, as used by the open clients
const char* LOGIN_CLIENT_ID = "q61ddeJrVt7O90Nl-P-N7I36yctih4Ml6FyXLrb6j-U";
const char* IDP_ID = "PDiAhv2kJTFeQ7WOPqiQ2tRZ7lGhR2X11dXvM4TZSxg";
const char* SCOPE = "openid consent email tk_client age";
const char* DISPLAY_NAME = "XenonNow (Xbox 360)";
const char* LOGIN_UA = "Mozilla/5.0 (X11; Linux x86_64; Steam Deck) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0.0.0 Safari/537.36";

const char* CLIENT_VERSION = "2.0.89.154";
const char* UA = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/152.0.0.0 Safari/537.36";
const char* SIGNALING_UA = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36";
const char* ORIGIN = "https://play.geforcenow.com";
const char* CLOUDMATCH = "https://prod.cloudmatchbeta.nvidiagrid.net";

const char* TOKENS_PATH = "game:\\tokens.json";
const char* DEVICE_ID_PATH = "game:\\device_id.txt";

struct Tokens {
	std::string access, id, client;
	uint64_t expiresAt;
	std::string provider, streamingUrl;    // the GeForce NOW partner signed in with ("NVIDIA", "ABY"...) and its servers
};

// NVIDIA and the GeForce NOW Alliance partners (ABYA in Brazil, Digevo in Latin America...), each with its own accounts.
// The list is public: pcs.geforcenow.com/v1/serviceUrls, the one the official clients read.
struct Provider {
	std::string code, name, idp, url;
	int priority;
};
const char* SERVICE_URLS = "https://pcs.geforcenow.com/v1/serviceUrls";

// Game sessions go to the partner's servers when signed in with one; NVIDIA accounts use the global endpoint
std::string SessionBase(const Tokens& t) {
	if (t.provider.empty() || t.provider == "NVIDIA" || t.streamingUrl.empty())
		return CLOUDMATCH;
	std::string url = t.streamingUrl;
	while (!url.empty() && url[url.size() - 1] == '/')
		url.erase(url.size() - 1);
	return url;
}

std::string Hex(const unsigned char* data, size_t length) {
	static const char digits[] = "0123456789abcdef";
	std::string out;
	for (size_t i = 0; i < length; i++) {
		out += digits[data[i] >> 4];
		out += digits[data[i] & 15];
	}
	return out;
}

std::string NewUuid() {
	unsigned char b[16];
	RandomBytes(b, sizeof(b));
	b[6] = (b[6] & 0x0F) | 0x40;
	b[8] = (b[8] & 0x3F) | 0x80;
	std::string h = Hex(b, 16);
	return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4) + "-" + h.substr(16, 4) + "-" + h.substr(20);
}

std::string DeviceId() {
	static std::string id;
	if (!id.empty())
		return id;
	if (ReadFileString(DEVICE_ID_PATH, id) && id.size() == 32)
		return id;
	unsigned char b[16];
	RandomBytes(b, sizeof(b));
	id = Hex(b, 16);
	WriteFileString(DEVICE_ID_PATH, id);
	return id;
}

std::string Form(const char* const* pairs, int count) {
	std::string out;
	for (int i = 0; i < count; i += 2) {
		if (i)
			out += '&';
		out += UrlEncode(pairs[i]) + "=" + UrlEncode(pairs[i + 1]);
	}
	return out;
}

std::vector<std::string> LoginHeaders() {
	std::vector<std::string> h;
	h.push_back("Accept: application/json, text/plain, */*");
	h.push_back(std::string("Origin: ") + ORIGIN);
	h.push_back(std::string("Referer: ") + ORIGIN + "/");
	h.push_back(std::string("User-Agent: ") + LOGIN_UA);
	return h;
}

bool SaveTokens(const Tokens& t) {
	char expires[32];
	_snprintf(expires, sizeof(expires), "%llu", (unsigned long long)t.expiresAt);
	expires[sizeof(expires) - 1] = 0;
	std::string json = "{\"access_token\":" + JsonQuote(t.access) + ",\"id_token\":" + JsonQuote(t.id) +
		",\"client_token\":" + JsonQuote(t.client) + ",\"expires_at\":" + expires + ",\"provider\":" +
		JsonQuote(t.provider) + ",\"streaming_url\":" + JsonQuote(t.streamingUrl) + "}";
	return WriteFileString(TOKENS_PATH, json);
}

bool LoadTokens(Tokens& t) {
	std::string text;
	if (!ReadFileString(TOKENS_PATH, text))
		return false;
	Json* json = JsonParse(text);
	t.access = JsonString(json, "access_token");
	t.id = JsonString(json, "id_token");
	t.client = JsonString(json, "client_token");
	t.expiresAt = (uint64_t)JsonNumber(json, "expires_at");
	t.provider = JsonString(json, "provider");
	t.streamingUrl = JsonString(json, "streaming_url");
	JsonFree(json);
	return !t.access.empty();
}

void TakeTokenReply(const Json* reply, Tokens& t) {
	std::string value;
	if (!(value = JsonString(reply, "access_token")).empty()) t.access = value;
	if (!(value = JsonString(reply, "id_token")).empty()) t.id = value;
	if (!(value = JsonString(reply, "client_token")).empty()) t.client = value;
	double expiresIn = JsonNumber(reply, "expires_in", 3600);
	t.expiresAt = UnixTime() + (uint64_t)expiresIn;
}

// A partner's own name hides where it serves ("au" is KDDI in Japan, not Australia): the names the open clients use
std::string ProviderName(const std::string& code, const std::string& name) {
	static const char* const names[][2] = {
		{ "NVIDIA", "NVIDIA" }, { "ABY", "ABYA (Brazil)" }, { "DIG", "Digevo (Latin America)" },
		{ "KDD", "au (KDDI, Japan)" }, { "PNT", "Cloud.GG (Australia)" }, { "TWM", "Taiwan Mobile (Taiwan)" },
		{ "STR", "StarHub (Singapore)" }, { "GKR", "GFN Korea" }, { "RAN", "rain (South Africa)" },
		{ "BPC", "bro.game" }, { "ZAI", "Zain (Middle East)" }, { "TKC", "GAME+ (Turkey)" },
		{ "GCS", "GFN.AM (Armenia)" }, { "YES", "YES (Israel)" },
	};
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (code == names[i][0])
			return names[i][1];
	return name.empty() ? code : name;
}

// Only https on port 443 to a named host, and an id that's safe in a form: the list comes from the network
bool ValidProvider(const Provider& p) {
	if (p.code.empty() || p.idp.empty() || p.url.compare(0, 8, "https://") != 0)
		return false;
	std::string host = p.url.substr(8);
	host = host.substr(0, host.find_first_of("/?#"));
	size_t colon = host.find(':');
	if (host.empty() || host.find('.') == std::string::npos || host.find('@') != std::string::npos ||
		(colon != std::string::npos && host.substr(colon) != ":443"))
		return false;
	for (size_t i = 0; i < p.idp.size(); i++) {
		char c = p.idp[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
			return false;
	}
	return true;
}

// NVIDIA first, then the partners in NVIDIA's order. recommended is the one NVIDIA suggests for this country.
std::vector<Provider> FetchProviders(int& recommended) {
	std::vector<Provider> list;
	Provider nvidia;
	nvidia.code = "NVIDIA";
	nvidia.name = "NVIDIA";
	nvidia.idp = IDP_ID;
	nvidia.url = std::string(CLOUDMATCH) + "/";
	nvidia.priority = 0;
	list.push_back(nvidia);
	recommended = 0;
	HttpResponse response;
	std::string error;
	if (!HttpRequest("GET", SERVICE_URLS, LoginHeaders(), "", nullptr, response, error) || response.status != 200) {
		Log("Sign-in: no partner list (HTTP %d %s), NVIDIA only", response.status, error.c_str());
		return list;
	}
	Json* reply = JsonParse(response.body);
	const Json* info = JsonGet(reply, "gfnServiceInfo");
	const Json* endpoints = JsonGet(info, "gfnServiceEndpoints");
	for (const Json* e = endpoints ? endpoints->child : nullptr; e; e = e->next) {
		Provider p;
		p.code = JsonString(e, "loginProviderCode");
		p.idp = JsonString(e, "idpId");
		p.url = JsonString(e, "streamingServiceUrl");
		p.name = ProviderName(p.code, JsonString(e, "loginProviderDisplayName"));
		p.priority = (int)JsonNumber(e, "loginProviderPriority", 100);
		if (p.code != "NVIDIA" && ValidProvider(p)) {
			size_t at = list.size();
			while (at > 1 && list[at - 1].priority > p.priority)
				at--;
			list.insert(list.begin() + at, p);
		}
	}
	// NVIDIA's suggestion for this country: the first preferred provider (a code or a display name), else the default
	std::string preferred;
	const Json* prefs = JsonGet(info, "loginPreferredProviders");
	if (prefs && prefs->child && prefs->child->type == JSON_STRING)
		preferred = prefs->child->text;
	if (preferred.empty())
		preferred = JsonString(info, "defaultProvider");
	for (size_t i = 0; i < list.size() && !preferred.empty(); i++)
		if (list[i].code == preferred || list[i].name == preferred)
			recommended = (int)i;
	Log("Sign-in: %u logins, country %s suggests %s", (unsigned)list.size(), JsonString(info, "clientCountryCode").c_str(),
		list[recommended].code.c_str());
	JsonFree(reply);
	return list;
}

bool DeviceLogin(Tokens& t) {
	std::vector<std::string> headers = LoginHeaders();
	headers.push_back("x-device-id: " + DeviceId());
	headers.push_back(std::string("nv-client-id: ") + LOGIN_CLIENT_ID);
	headers.push_back("nv-client-streamer: WEBRTC");
	headers.push_back("nv-client-type: BROWSER");
	headers.push_back("nv-client-platform-name: browser");
	headers.push_back("nv-browser-type: CHROME");
	headers.push_back("nv-device-os: STEAMOS");
	headers.push_back("nv-device-type: CONSOLE");
	headers.push_back("nv-device-model: STEAMDECK");
	headers.push_back("nv-device-make: VALVE");
	std::string deviceId = DeviceId();
	UiSetStatus("Asking NVIDIA for a sign-in code");
	int recommended = 0;
	std::vector<Provider> providers = FetchProviders(recommended);
	std::vector<std::string> names;
	for (size_t i = 0; i < providers.size(); i++)
		names.push_back(providers[i].name);
	UiSetProviders(names, 0, recommended);
	HttpResponse response;
	std::string error;
	int choice = 0;
restart:
	// The login first, NVIDIA selected (most people's), then the code for it. B on the code screen comes back here.
	if (providers.size() > 1) {
		UiHideCode();
		choice = UiPickProvider(names, choice, recommended);
		if (choice < 0)
			return false;
		UiSetStatus("Asking for a sign-in code");
	}
	if (choice < 0 || choice >= (int)providers.size())
		choice = 0;
	Log("Sign-in with %s", providers[choice].code.c_str());
	{
	const char* form[] = { "client_id", LOGIN_CLIENT_ID, "scope", SCOPE, "device_id", deviceId.c_str(),
		"display_name", DISPLAY_NAME, "idp_id", providers[choice].idp.c_str() };
	if (!HttpRequest("POST", "https://login.nvidia.com/device/authorize", headers, Form(form, 10),
		"application/x-www-form-urlencoded", response, error)) {
		Log("Sign-in request failed: %s", error.c_str());
		return false;
	}
	Json* auth = JsonParse(response.body);
	std::string deviceCode = JsonString(auth, "device_code");
	std::string userCode = JsonString(auth, "user_code");
	std::string url = JsonString(auth, "verification_uri_complete");
	if (url.empty())
		url = JsonString(auth, "verification_uri");
	int interval = (int)JsonNumber(auth, "interval", 5);
	int expiresIn = (int)JsonNumber(auth, "expires_in", 600);
	JsonFree(auth);
	if (response.status != 200 || deviceCode.empty()) {
		Log("Sign-in request refused: HTTP %d %.200s", response.status, response.body.c_str());
		return false;
	}

	Log("Sign in on your phone: %s  code %s", url.c_str(), userCode.c_str());
	UiShowCode(url.c_str(), userCode.c_str());
	UiSetStatus("Waiting for you to approve the code on your phone");
	DWORD deadline = Ms() + expiresIn * 1000;
	if (interval < 1)
		interval = 1;
	while ((LONG)(deadline - Ms()) > 0 && !g_quitRequested) {
		// Waits in short steps so B (another login) goes back to the list straight away
		bool back = false;
		for (DWORD waitUntil = Ms() + interval * 1000; (LONG)(waitUntil - Ms()) > 0 && !back; Sleep(100))
			back = UiCodeBack();
		if (back) {
			Log("Sign-in: back to the login list");
			goto restart;
		}
		const char* poll[] = { "grant_type", "urn:ietf:params:oauth:grant-type:device_code",
			"device_code", deviceCode.c_str(), "client_id", LOGIN_CLIENT_ID };
		if (!HttpRequest("POST", "https://login.nvidia.com/token", LoginHeaders(), Form(poll, 6),
			"application/x-www-form-urlencoded", response, error)) {
			Log("Sign-in poll failed, retrying: %s", error.c_str());
			continue;
		}
		Json* reply = JsonParse(response.body);
		if (response.status == 200 && !JsonString(reply, "access_token").empty()) {
			TakeTokenReply(reply, t);
			JsonFree(reply);
			UiHideCode();
			if (t.client.empty()) {
				std::vector<std::string> h = LoginHeaders();
				h.push_back("Authorization: Bearer " + t.access);
				if (HttpRequest("GET", "https://login.nvidia.com/client_token", h, "", nullptr, response, error) &&
					response.status == 200) {
					Json* ct = JsonParse(response.body);
					t.client = JsonString(ct, "client_token");
					JsonFree(ct);
				}
			}
			t.provider = providers[choice].code;
			t.streamingUrl = providers[choice].url;
			SaveTokens(t);
			UiSetProviders(std::vector<std::string>(), 0, 0);
			Log("Signed in with %s, login saved (renewable: %s)", t.provider.c_str(), t.client.empty() ? "no" : "yes");
			return true;
		}
		std::string err = JsonString(reply, "error");
		JsonFree(reply);
		if (err == "slow_down")
			interval += 5;
		else if (!err.empty() && err != "authorization_pending") {
			Log("Sign-in failed: %s", err.c_str());
			UiHideCode();
			return false;
		}
	}
	UiHideCode();
	}
	UiSetProviders(std::vector<std::string>(), 0, 0);
	Log("The sign-in code expired");
	return false;
}

std::string Base64UrlDecode(const std::string& in) {
	std::string out;
	unsigned int buffer = 0;
	int bits = 0;
	for (size_t i = 0; i < in.size(); i++) {
		char c = in[i];
		int v;
		if (c >= 'A' && c <= 'Z') v = c - 'A';
		else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
		else if (c >= '0' && c <= '9') v = c - '0' + 52;
		else if (c == '-' || c == '+') v = 62;
		else if (c == '_' || c == '/') v = 63;
		else continue;
		buffer = (buffer << 6) | v;
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			out += (char)((buffer >> bits) & 0xFF);
		}
	}
	return out;
}

// A JWT payload field as text ("sub"), or a number field as text too ("exp")
std::string JwtField(const std::string& token, const char* field) {
	size_t a = token.find('.');
	size_t b = token.find('.', a + 1);
	if (a == std::string::npos || b == std::string::npos)
		return "";
	Json* payload = JsonParse(Base64UrlDecode(token.substr(a + 1, b - a - 1)));
	const Json* value = JsonGet(payload, field);
	std::string text;
	if (value && value->type == JSON_NUMBER) {
		char number[32];
		_snprintf(number, sizeof(number), "%.0f", value->number);
		number[sizeof(number) - 1] = 0;
		text = number;
	} else {
		text = JsonString(payload, field);
	}
	JsonFree(payload);
	return text;
}

// For the log: which token the catalog gets and how long it has left by the console's clock. A console clock that
// is far off makes a saved login look fresh when it isn't.
void LogTokenState(const Tokens& t) {
	const std::string& token = t.id.empty() ? t.access : t.id;
	double exp = atof(JwtField(token, "exp").c_str());
	double now = (double)UnixTime();
	Log("Login: catalog uses the %s token, %.0f min left by the console clock (console time %.0f), saved login %.0f min",
		t.id.empty() ? "access" : "id", exp ? (exp - now) / 60 : -1, now, ((double)t.expiresAt - now) / 60);
}

std::string JwtSubject(const std::string& token) {
	size_t a = token.find('.');
	size_t b = token.find('.', a + 1);
	if (a == std::string::npos || b == std::string::npos)
		return "";
	Json* payload = JsonParse(Base64UrlDecode(token.substr(a + 1, b - a - 1)));
	std::string sub = JsonString(payload, "sub");
	JsonFree(payload);
	return sub;
}

// The access token only lasts an hour, the long-lived client token gets a new one
bool RenewTokens(Tokens& t) {
	std::string sub = JwtSubject(t.id.empty() ? t.access : t.id);
	const char* form[] = { "grant_type", "urn:ietf:params:oauth:grant-type:client_token", "client_token", t.client.c_str(),
		"client_id", LOGIN_CLIENT_ID, "sub", sub.c_str() };
	HttpResponse response;
	std::string error;
	if (!HttpRequest("POST", "https://login.nvidia.com/token", LoginHeaders(), Form(form, 8),
		"application/x-www-form-urlencoded", response, error)) {
		Log("Renewing the login failed: %s", error.c_str());
		return false;
	}
	Json* reply = JsonParse(response.body);
	bool ok = response.status == 200 && !JsonString(reply, "access_token").empty();
	if (ok)
		TakeTokenReply(reply, t);
	JsonFree(reply);
	if (!ok) {
		Log("NVIDIA didn't renew the saved login (HTTP %d), signing in again", response.status);
		return false;
	}
	SaveTokens(t);
	Log("Saved login renewed");
	return true;
}

bool EnsureSignedIn(Tokens& t) {
	if (LoadTokens(t)) {
		if (t.expiresAt > UnixTime() + 600) {
			Log("Using the saved login (%s)", t.provider.empty() ? "NVIDIA" : t.provider.c_str());
			return true;
		}
		if (!t.client.empty() && RenewTokens(t))
			return true;
	}
	t = Tokens();
	return DeviceLogin(t);
}

std::vector<std::string> CloudMatchHeaders(const Tokens& t, const std::string& clientId) {
	std::vector<std::string> h;
	h.push_back("Accept: application/json");
	h.push_back("Authorization: GFNJWT " + (t.id.empty() ? t.access : t.id));
	h.push_back(std::string("Origin: ") + ORIGIN);
	h.push_back(std::string("Referer: ") + ORIGIN + "/");
	h.push_back("nv-browser-type: CHROME");
	h.push_back("nv-client-id: " + clientId);
	h.push_back("nv-client-streamer: WEBRTC");
	h.push_back("nv-client-type: BROWSER");
	h.push_back(std::string("nv-client-version: ") + CLIENT_VERSION);
	h.push_back("nv-device-make: UNKNOWN");
	h.push_back("nv-device-model: UNKNOWN");
	h.push_back("nv-device-os: WINDOWS");
	h.push_back("nv-device-type: DESKTOP");
	h.push_back("x-device-id: " + DeviceId());
	h.push_back(std::string("User-Agent: ") + UA);
	return h;
}

// appLaunchMode 2 is GeForce NOW's gamepad-friendly console mode (as OpenNOW-Switch sends it): games and launchers
// open their controller experience, Steam its Big Picture mode
std::string SessionRequestData(const std::string& appId, int width, int height, int fps) {
	char resolution[96], monitor[256];
	_snprintf(resolution, sizeof(resolution), "{\"horizontalPixels\": %d, \"verticalPixels\": %d}", width, height);
	resolution[sizeof(resolution) - 1] = 0;
	_snprintf(monitor, sizeof(monitor), "{\"monitorId\":0,\"positionX\":0,\"positionY\":0,\"widthInPixels\":%d,"
		"\"heightInPixels\":%d,\"framesPerSecond\":%d,\"sdrHdrMode\":0,\"displayData\":{},\"hdr10PlusGamingData\":null,\"dpi\":0}",
		width, height, fps);
	monitor[sizeof(monitor) - 1] = 0;
	return std::string("{\"appId\":") + JsonQuote(appId) +
		",\"internalTitle\":null,\"availableSupportedControllers\":[],\"networkTestSessionId\":null,\"parentSessionId\":null,"
		"\"clientIdentification\":\"GFN-PC\",\"deviceHashId\":" + JsonQuote(DeviceId()) +
		",\"clientVersion\":\"30.0\",\"sdkVersion\":\"1.0\",\"streamerVersion\":1,\"clientPlatformName\":\"browser\","
		"\"clientRequestMonitorSettings\":[" + monitor + "],\"useOps\":true,\"audioMode\":2,\"metaData\":["
		"{\"key\":\"SubSessionId\",\"value\":" + JsonQuote(NewUuid()) + "},"
		"{\"key\":\"wssignaling\",\"value\":\"1\"},{\"key\":\"GSStreamerType\",\"value\":\"WebRTC\"},"
		"{\"key\":\"networkType\",\"value\":\"Unknown\"},{\"key\":\"ClientImeSupport\",\"value\":\"0\"},"
		"{\"key\":\"clientPhysicalResolution\",\"value\":" + JsonQuote(resolution) + "},"
		"{\"key\":\"surroundAudioInfo\",\"value\":\"2\"}],"
		"\"sdrHdrMode\":0,\"clientDisplayHdrCapabilities\":null,\"surroundAudioInfo\":0,\"remoteControllersBitmap\":0,"
		"\"clientTimezoneOffset\":0,\"enhancedStreamMode\":1,\"appLaunchMode\":2,\"secureRTSPSupported\":false,"
		"\"partnerCustomData\":\"\",\"accountLinked\":true,\"enablePersistingInGameSettings\":false,\"userAge\":26,"
		"\"requestedStreamingFeatures\":{\"reflex\":false,\"bitDepth\":0,\"cloudGsync\":false,\"enabledL4S\":false,"
		"\"supportedHidDevices\":0,\"profile\":0,\"fallbackToLogicalResolution\":false,\"chromaFormat\":0,"
		"\"prefilterMode\":1,\"prefilterSharpness\":50,\"prefilterNoiseReduction\":0,\"hudStreamingMode\":0}}";
}

std::string SessionBody(const std::string& appId, int width, int height, int fps) {
	return "{\"sessionRequestData\":" + SessionRequestData(appId, width, height, fps) + "}";
}

std::string StatusText(const Json* reply) {
	Json* status = JsonGet(reply, "requestStatus");
	return JsonString(status, "statusCode", "?") + " " + JsonString(status, "statusDescription");
}

// Free accounts get ads in the queue, and the queue only moves on once the client answers each one. The console can't
// play them, so it says so, as OpenNOW does: a cancel with FAILED_TO_REQUEST_ADS. Each ad is answered once.
void AnswerQueueAds(const Tokens& t, const std::string& sessionId, const std::string& clientId, const Json* session,
	std::vector<std::string>& answered) {
	const Json* ads = JsonGet(session, "sessionAds");
	for (const Json* ad = ads ? ads->child : nullptr; ad; ad = ad->next) {
		std::string id = JsonString(ad, "adId");
		bool done = id.empty();
		for (size_t i = 0; i < answered.size() && !done; i++)
			done = answered[i] == id;
		if (done)
			continue;
		char stamp[24];
		_snprintf(stamp, sizeof(stamp), "%llu", (unsigned long long)UnixTime());
		stamp[sizeof(stamp) - 1] = 0;
		std::string body = std::string("{\"action\":6,\"adUpdates\":[{\"adId\":") + JsonQuote(id) +
			",\"adAction\":5,\"clientTimestamp\":" + stamp + ",\"cancelReason\":\"FAILED_TO_REQUEST_ADS\","
			"\"watchedTimeInMs\":0,\"pausedTimeInMs\":0,\"adDurationInMs\":0}]}";
		HttpResponse response;
		std::string error;
		if (!HttpRequest("PUT", SessionBase(t) + "/v2/session/" + sessionId, CloudMatchHeaders(t, clientId), body,
			"application/json", response, error)) {
			Log("Queue ad %s: answering failed: %s", id.c_str(), error.c_str());
			continue;
		}
		Json* reply = JsonParse(response.body);
		bool ok = response.status == 200 && JsonNumber(JsonGet(reply, "requestStatus"), "statusCode") == 1;
		Log("Queue ad %s: told GeForce NOW the console can't show ads: HTTP %d %s", id.c_str(), response.status,
			StatusText(reply).c_str());
		JsonFree(reply);
		if (ok)
			answered.push_back(id);
	}
}

void EndSession(const Tokens& t, const std::string& base, const std::string& sessionId, const std::string& clientId) {
	HttpResponse response;
	std::string error;
	if (!HttpRequest("DELETE", base + "/v2/session/" + sessionId, CloudMatchHeaders(t, clientId), "",
		nullptr, response, error)) {
		Log("Ending the session failed: %s", error.c_str());
		return;
	}
	Json* reply = JsonParse(response.body);
	Log("Session ended: HTTP %d %s", response.status, StatusText(reply).c_str());
	JsonFree(reply);
}

// A session still running in the cloud: left running from the in-game menu, a dropped stream, or started on another
// device (a PC, a phone). GeForce NOW keeps it a while, and any device signed in to the account can pick it up.
struct CloudSession {
	std::string id, appId;
	std::string base;     // its zone's CloudMatch, where it's resumed and ended
	int status;           // 1 setting up, 2 ready, 3 streaming, 4-5 paused, 6 resuming
	int width, height, fps;
};

// The session this console left running, so it's found again even when GET /v2/session doesn't list it (after another
// device picked it up): its id, its zone's CloudMatch and its appId, a line each
const char* const RUNNING_PATH = "game:\\running.txt";

void RememberSession(const std::string& id, const std::string& base, const std::string& appId) {
	WriteFileString(RUNNING_PATH, id + "\n" + base + "\n" + appId + "\n");
}

void ForgetSession() {
	DeleteFileA(RUNNING_PATH);
}

// Fills out from a session object of a CloudMatch reply; false unless it can still be picked up (1-6; 7 is finished)
bool ReadSession(const Json* s, const std::string& base, CloudSession& out) {
	int status = (int)JsonNumber(s, "status");
	std::string id = JsonString(s, "sessionId");
	std::string appId = JsonString(JsonGet(s, "sessionRequestData"), "appId");
	std::string host = JsonString(JsonGet(s, "sessionControlInfo"), "ip");
	Log("Running sessions: %.8s app %s status %d on %s", id.c_str(), appId.c_str(), status,
		host.empty() ? "?" : host.c_str());
	if (status < 1 || status > 6 || id.empty() || appId.empty())
		return false;
	out.id = id;
	out.appId = appId;
	out.status = status;
	out.base = host.empty() ? base : "https://" + host;
	out.width = out.height = out.fps = 0;
	Json* monitors = JsonGet(s, "monitorSettings");
	if (!monitors || !monitors->child)
		monitors = JsonGet(JsonGet(s, "sessionRequestData"), "clientRequestMonitorSettings");
	if (monitors && monitors->child) {
		out.width = (int)JsonNumber(monitors->child, "widthInPixels");
		out.height = (int)JsonNumber(monitors->child, "heightInPixels");
		out.fps = (int)JsonNumber(monitors->child, "framesPerSecond");
	}
	return true;
}

// The session this console left running, asked for by id on its own zone
bool FindRememberedSession(const Tokens& t, const std::string& clientId, CloudSession& out) {
	std::string text;
	if (!ReadFileString(RUNNING_PATH, text))
		return false;
	size_t a = text.find('\n'), b = a == std::string::npos ? a : text.find('\n', a + 1);
	if (b == std::string::npos)
		return false;
	std::string id = text.substr(0, a), base = text.substr(a + 1, b - a - 1);
	HttpResponse response;
	std::string error;
	if (!HttpRequest("GET", base + "/v2/session/" + id, CloudMatchHeaders(t, clientId), "", nullptr, response, error)) {
		Log("Running sessions: asking for %.8s failed: %s", id.c_str(), error.c_str());
		return false;
	}
	Json* reply = JsonParse(response.body);
	Json* session = JsonGet(reply, "session");
	Log("Running sessions: the one left running, %.8s: HTTP %d %s", id.c_str(), response.status,
		StatusText(reply).c_str());
	bool found = session && JsonNumber(JsonGet(reply, "requestStatus"), "statusCode") == 1 &&
		ReadSession(session, base, out);
	JsonFree(reply);
	// Over (or never answered as running): no use asking again next time
	if (!found && response.status < 500)
		ForgetSession();
	return found;
}

// The account's running session from GET /v2/session, or the one this console left running
bool FindRunningSession(const Tokens& t, const std::string& clientId, CloudSession& out) {
	HttpResponse response;
	std::string error;
	if (!HttpRequest("GET", SessionBase(t) + "/v2/session", CloudMatchHeaders(t, clientId), "", nullptr, response,
		error)) {
		Log("Running sessions: the request failed: %s", error.c_str());
		return false;
	}
	Json* reply = JsonParse(response.body);
	Json* sessions = JsonGet(reply, "sessions");
	bool found = false;
	for (Json* s = sessions ? sessions->child : nullptr; s; s = s->next) {
		CloudSession candidate;
		if (ReadSession(s, SessionBase(t), candidate) && !found) {
			out = candidate;
			found = true;
		}
	}
	if (!sessions)
		Log("Running sessions: HTTP %d %s", response.status, StatusText(reply).c_str());
	else if (!found)
		Log("Running sessions: none listed: %.300s", response.body.c_str());
	JsonFree(reply);
	return found || FindRememberedSession(t, clientId, out);
}

// Claims a running session for this console, as OpenNOW does: a PUT with action 2, "RESUME". A session still setting
// up (1) or already resuming (6) only needs polling.
bool ResumeSession(const Tokens& t, const CloudSession& s, const std::string& clientId, std::string& reason) {
	if (s.status == 1 || s.status == 6)
		return true;
	std::string body = "{\"action\":2,\"data\":\"RESUME\",\"sessionRequestData\":" +
		SessionRequestData(s.appId, s.width, s.height, s.fps ? s.fps : 30) + ",\"metaData\":null,\"adUpdates\":null}";
	HttpResponse response;
	std::string error;
	if (!HttpRequest("PUT", s.base + "/v2/session/" + s.id + "?keyboardLayout=us&languageCode=pl_PL",
		CloudMatchHeaders(t, clientId), body, "application/json", response, error)) {
		Log("Resume: the request failed: %s", error.c_str());
		reason = error;
		return false;
	}
	Json* reply = JsonParse(response.body);
	int code = (int)JsonNumber(JsonGet(reply, "requestStatus"), "statusCode");
	Log("Resume: HTTP %d %s", response.status, StatusText(reply).c_str());
	reason = JsonString(JsonGet(reply, "requestStatus"), "statusDescription");
	JsonFree(reply);
	// 34 is SESSION_NOT_PAUSED: nothing to wake, the session is ready to connect to
	return code == 1 || code == 34;
}

// The linked stores for Connect account. Returns the list, empty when GeForce NOW didn't answer.
std::vector<LinkedStore> ShowLinkedStores(const std::string& jwt) {
	std::vector<LinkedStore> stores;
	std::string error;
	if (!CatalogLinkedStores(jwt, stores, error))
		Log("Linked stores didn't load: %s", error.c_str());
	std::vector<std::string> names;
	for (size_t i = 0; i < stores.size(); i++)
		names.push_back(stores[i].store);
	UiSetLinkedStores(names);
	return stores;
}

// Connect account: the store's sign-in page as a QR code, then GeForce NOW is asked every few seconds whether the
// store is linked. Then its library is synced and the game list loaded again. Returns the note for the Settings row.
std::string ConnectStore(const std::string& jwt, const std::string& vpcId, const std::string& store,
	std::vector<Game>& library) {
	std::string name = UiStoreName(store);
	UiSetStatus(("Getting the " + name + " sign-in page").c_str());
	std::string url, error;
	// GeForce NOW only takes these local addresses to send the browser to when it's done (OpenNOW's callback ports).
	// The phone can't open them and shows an error page, but the link is made before it goes there.
	static const char* const ports[] = { "2259", "6460", "7119", "8870", "9096" };
	bool got = false;
	for (size_t i = 0; i < sizeof(ports) / sizeof(ports[0]) && !got; i++) {
		error.clear();
		got = CatalogLinkUrl(jwt, store, std::string("http://localhost:") + ports[i] + "/", url, error);
		if (!got)
			Log("Connect: no sign-in page for %s returning to port %s: %s", store.c_str(), ports[i], error.c_str());
	}
	if (!got)
		return "GeForce NOW didn't give a " + name + " sign-in page. Try again in a moment.";
	size_t hostEnd = url.find('/', url.find("://") == std::string::npos ? 0 : url.find("://") + 3);
	Log("Connect: %s sign-in page on %s, %u characters", store.c_str(), url.substr(0, hostEnd).c_str(),
		(unsigned int)url.size());
	// Linked already: done once another account (or the same one again, which changes nothing we can see) is linked
	bool wasLinked = false;
	std::string oldUser;
	std::vector<LinkedStore> current;
	error.clear();
	if (CatalogLinkedStores(jwt, current, error))
		for (size_t i = 0; i < current.size(); i++)
			if (current[i].store == store) {
				wasLinked = true;
				oldUser = current[i].user;
			}
	// Five minutes to sign in, then it gives up
	DWORD start = Ms();
	bool linked = false;
	UiShowLink(name, url, wasLinked ? name + " is already connected. Sign in to connect another account, or press B "
		"to keep this one." : "Waiting for you to sign in");
	while (!linked && !UiLinkCancelled() && !g_quitRequested && Ms() - start < 300000) {
		for (int i = 0; i < 30 && !UiLinkCancelled(); i++)
			Sleep(100);
		std::vector<LinkedStore> stores;
		error.clear();
		if (!CatalogLinkedStores(jwt, stores, error))
			continue;
		for (size_t i = 0; i < stores.size(); i++)
			linked = linked || (stores[i].store == store && (!wasLinked || stores[i].user != oldUser));
	}
	bool cancelled = UiLinkCancelled();
	UiShowLink(std::string(), std::string(), std::string());
	if (!linked) {
		Log("Connect: %s %s", store.c_str(), cancelled ? "cancelled" : "not linked after five minutes");
		if (wasLinked)
			return name + " is still connected to the same account.";
		return cancelled ? name + " wasn't connected." : name + " wasn't connected within five minutes. Try again.";
	}
	Log("Connect: %s linked", store.c_str());
	ShowLinkedStores(jwt);
	// Its games: a sync where the store has one, then the library again
	if (store != "EPIC") {
		error.clear();
		UiSetStatus(("Syncing " + name).c_str());
		if (!CatalogSyncStore(jwt, store, error))
			Log("Connect: %s sync refused: %s", store.c_str(), error.c_str());
		else
			Sleep(5000);
	}
	UiSetStatus("Loading your games");
	std::vector<Game> fresh;
	error.clear();
	size_t had = library.size();
	if (CatalogFetch(jwt, vpcId, true, 2000, fresh, error))
		library.swap(fresh);
	char count[160];
	_snprintf(count, sizeof(count), " Your library has %u games (%u before).", (unsigned int)library.size(),
		(unsigned int)had);
	count[sizeof(count) - 1] = 0;
	// Nothing new: still importing, or the store's games are private (then only a new link after fixing that helps)
	if (library.size() <= had)
		return name + " is connected." + count + " No new games came in yet: use Sync library in a few minutes. Still "
			"none? Check your " + name + " privacy settings" + (store == "STEAM" ? " (Game details Public)" : "") +
			", then connect it again.";
	return name + " is connected." + count + " If some are missing, use Sync library in a few minutes.";
}

// "Steam, Xbox and Ubisoft"
std::string StoreList(const std::vector<std::string>& stores) {
	std::string text;
	for (size_t i = 0; i < stores.size(); i++)
		text += (i ? (i + 1 == stores.size() ? " and " : ", ") : "") + UiStoreName(stores[i]);
	return text;
}

// Settings, Sync library: GeForce NOW reads every linked store again (as play.geforcenow.com's Connections page does),
// then the library is fetched once those syncs are done. Returns the note for the Settings row.
std::string SyncLibrary(const std::string& jwt, const std::string& vpcId, std::vector<Game>& library) {
	UiSetStatus("Looking up your linked stores");
	std::vector<LinkedStore> before, now;
	std::string error;
	if (!CatalogLinkedStores(jwt, before, error)) {
		Log("Sync: the linked stores didn't load: %s", error.c_str());
		return "GeForce NOW didn't list your linked stores (" + error + "). Try again in a moment.";
	}
	std::string names;
	for (size_t i = 0; i < before.size(); i++)
		names += " " + before[i].store + "(" + (before[i].syncState.empty() ? "never" : before[i].syncState) + ")";
	Log("Sync: linked stores:%s", names.empty() ? " none" : names.c_str());
	if (before.empty())
		return "No stores are linked to your GeForce NOW account. Link Steam, Xbox, Ubisoft or others at "
			"play.geforcenow.com, Settings, Connections, then sync here.";
	std::vector<std::string> pending, failed;
	for (size_t i = 0; i < before.size(); i++) {
		if (before[i].store == "EPIC")
			continue;
		UiSetStatus(("Syncing " + UiStoreName(before[i].store)).c_str());
		error.clear();
		if (CatalogSyncStore(jwt, before[i].store, error)) {
			pending.push_back(before[i].store);
		} else {
			Log("Sync: %s refused: %s", before[i].store.c_str(), error.c_str());
			failed.push_back(before[i].store);
		}
	}
	// NVIDIA reads the stores in the background: wait up to a minute for each to show a newer sync date
	std::vector<std::string> done;
	DWORD start = Ms();
	while (!pending.empty() && Ms() - start < 60000 && !g_quitRequested) {
		UiSetStatus(("Waiting for " + UiStoreName(pending[0]) + " to sync").c_str());
		Sleep(3000);
		error.clear();
		if (!CatalogLinkedStores(jwt, now, error))
			continue;
		for (size_t p = 0; p < pending.size();) {
			const LinkedStore* was = nullptr, *is = nullptr;
			for (size_t i = 0; i < before.size(); i++)
				if (before[i].store == pending[p])
					was = &before[i];
			for (size_t i = 0; i < now.size(); i++)
				if (now[i].store == pending[p])
					is = &now[i];
			if (is && was && is->syncDate != was->syncDate && !is->syncDate.empty()) {
				Log("Sync: %s finished: %s, %d games", is->store.c_str(), is->syncState.c_str(), is->games);
				(is->syncState == "SYNC_SUCCESS" ? done : failed).push_back(pending[p]);
				pending.erase(pending.begin() + p);
			} else {
				p++;
			}
		}
	}
	for (size_t p = 0; p < pending.size(); p++)
		Log("Sync: %s still syncing after a minute", pending[p].c_str());
	UiSetStatus("Loading your games");
	std::vector<Game> fresh;
	error.clear();
	size_t had = library.size();
	if (CatalogFetch(jwt, vpcId, true, 2000, fresh, error))
		library.swap(fresh);
	else
		Log("Sync: the library didn't load again: %s", error.c_str());
	Log("Sync: %u games in the library, %u before", (unsigned int)library.size(), (unsigned int)had);

	std::string note;
	char count[96];
	_snprintf(count, sizeof(count), "Your library has %u game%s (%u before).", (unsigned int)library.size(),
		library.size() == 1 ? "" : "s", (unsigned int)had);
	count[sizeof(count) - 1] = 0;
	if (!done.empty())
		note += "Synced " + StoreList(done) + ". ";
	if (!pending.empty())
		note += StoreList(pending) + " is still syncing: sync again in a few minutes. ";
	if (!failed.empty())
		note += StoreList(failed) + " didn't sync: link it again at play.geforcenow.com. ";
	if (done.empty() && pending.empty() && failed.empty())
		note += "Only Epic Games is linked, and GeForce NOW syncs it by itself. ";
	return note + count;
}

// host, port and path of the NVST WebSocket, following OpenNOW's buildSignalingUrl
bool SignalingTarget(const Json* session, std::string& host, std::string& path) {
	Json* conns = JsonGet(session, "connectionInfo");
	const Json* conn14 = nullptr;
	for (Json* c = conns ? conns->child : nullptr; c; c = c->next) {
		Log("  connection usage %s %s:%s %s", JsonString(c, "usage").c_str(), JsonString(c, "ip").c_str(),
			JsonString(c, "port").c_str(), JsonString(c, "resourcePath").c_str());
		if (!conn14 && JsonNumber(c, "usage") == 14)
			conn14 = c;
	}
	std::string serverIp = JsonString(conn14, "ip");
	if (serverIp.empty())
		serverIp = JsonString(JsonGet(session, "sessionControlInfo"), "ip");
	std::string resource = JsonString(conn14, "resourcePath", "/nvst/");
	path = "/nvst/";
	host = serverIp;
	if (resource.compare(0, 8, "rtsps://") == 0 || resource.compare(0, 7, "rtsp://") == 0 || resource.compare(0, 6, "wss://") == 0) {
		size_t start = resource.find("://") + 3;
		size_t end = resource.find_first_of(":/", start);
		host = resource.substr(start, end == std::string::npos ? std::string::npos : end - start);
		if (resource.compare(0, 6, "wss://") == 0) {
			size_t slash = resource.find('/', start);
			path = slash == std::string::npos ? "/" : resource.substr(slash);
		}
	} else if (!resource.empty() && resource[0] == '/') {
		path = resource;
	}
	return !host.empty();
}

// The NVST signalling WebSocket, kept open for the whole session (OpenNOW-vita's signaling.rs)
struct Signaling {
	WebSocket* ws;
	std::string peerName;
	unsigned int localId, remoteId, ackCounter;
	DWORD lastHeartbeat;
	std::string offer;
	std::vector<std::string> candidates;   // guarded by candidateLock once the signalling thread runs
	CRITICAL_SECTION candidateLock;
	volatile bool closed;
	volatile bool stopThread;
	HANDLE thread;
	// Alliance servers can leave the picture waiting on a keyframe a PLI alone never brings, so with a partner login
	// each PLI is also asked for over signalling (as OpenNOW-4Handhelds does). The media loop counts the asks, the
	// signalling thread sends them, so only one thread ever writes to the socket.
	bool alliance;
	volatile LONG keyframeAsks;
	LONG keyframesSent;
};

bool SignalingOpen(Signaling& s, const std::string& host, const std::string& path, const std::string& sessionId) {
	char peer[32];
	unsigned int r1, r2;
	RandomBytes(&r1, sizeof(r1));
	RandomBytes(&r2, sizeof(r2));
	_snprintf(peer, sizeof(peer), "peer-%u%05u", r1 % 100000, r2 % 100000);
	peer[sizeof(peer) - 1] = 0;
	s.peerName = peer;
	s.localId = 0;
	s.remoteId = 1;
	s.ackCounter = 0;
	s.closed = false;
	std::string base = path;
	if (base.empty() || base[base.size() - 1] != '/')
		base += '/';
	std::string fullPath = base + "sign_in?peer_id=" + s.peerName + "&version=3.0&peer_role=1&pairing_id=" + sessionId;
	Log("Signalling: wss://%s%ssign_in", host.c_str(), base.c_str());
	UiSetStatus("Connecting to the cloud PC");

	std::string error;
	s.ws = WsConnect(host, 443, fullPath, "x-nv-sessionid." + sessionId, ORIGIN, SIGNALING_UA, error);
	if (!s.ws) {
		Log("Signalling failed: %s", error.c_str());
		return false;
	}
	Log("Signalling connected, certificate verified");
	char hello[256];
	_snprintf(hello, sizeof(hello), "{\"ackid\":%u,\"peer_info\":{\"browser\":\"Chrome\",\"browserVersion\":\"131\",\"connected\":true,"
		"\"id\":0,\"name\":\"%s\",\"peerRole\":1,\"resolution\":\"%dx%d\",\"version\":2}}", ++s.ackCounter, s.peerName.c_str(),
		streamWidth, streamHeight);
	hello[sizeof(hello) - 1] = 0;
	WsSend(s.ws, hello);
	s.lastHeartbeat = Ms();
	return true;
}

void SignalingSendPeer(Signaling& s, const std::string& msg) {
	char head[96];
	_snprintf(head, sizeof(head), "{\"peer_msg\":{\"from\":%u,\"to\":%u,\"msg\":", s.localId, s.remoteId);
	head[sizeof(head) - 1] = 0;
	char tail[32];
	_snprintf(tail, sizeof(tail), "},\"ackid\":%u}", ++s.ackCounter);
	tail[sizeof(tail) - 1] = 0;
	WsSend(s.ws, head + JsonQuote(msg) + tail);
}

// Handles at most one message, waiting up to timeoutMs for it (0 only takes one that's already there), and keeps the
// heartbeat going
void SignalingPump(Signaling& s, unsigned int timeoutMs) {
	if (s.closed)
		return;
	if (Ms() - s.lastHeartbeat >= 5000) {
		WsSend(s.ws, "{\"hb\":1}");
		s.lastHeartbeat = Ms();
	}
	if (!timeoutMs) {
		if (!WsReadable(s.ws))
			return;
		timeoutMs = 200;
	}
	std::string text;
	int result = WsReceive(s.ws, text, timeoutMs);
	if (result < 0) {
		Log("Signalling closed by the cloud PC");
		s.closed = true;
		return;
	}
	if (result == 0)
		return;
	Json* msg = JsonParse(text);
	if (!msg) {
		Log("Signalling sent something that isn't JSON");
		return;
	}
	Json* info = JsonGet(msg, "peer_info");
	if (info && JsonString(info, "name") == s.peerName)
		s.localId = (unsigned int)JsonNumber(info, "id");
	if (JsonGet(msg, "ackid") && !(info && (unsigned int)JsonNumber(info, "id") == s.localId))
		WsSend(s.ws, "{\"ack\":" + JsonString(msg, "ackid") + "}");
	if (JsonGet(msg, "hb")) {
		WsSend(s.ws, "{\"hb\":1}");
	} else if (JsonGet(msg, "error")) {
		Log("Signalling error: %s", JsonString(msg, "error").c_str());
		if (JsonString(msg, "error") == "peerRemoved")
			s.closed = true;
	} else if (Json* peerMsg = JsonGet(msg, "peer_msg")) {
		if (JsonGet(peerMsg, "from"))
			s.remoteId = (unsigned int)JsonNumber(peerMsg, "from");
		std::string body = JsonString(peerMsg, "msg");
		if (body == "BYE") {
			Log("The cloud PC said BYE");
			s.closed = true;
		} else {
			Json* payload = JsonParse(body);
			if (JsonString(payload, "type") == "offer")
				s.offer = JsonString(payload, "sdp");
			else if (JsonGet(payload, "candidate")) {
				EnterCriticalSection(&s.candidateLock);
				s.candidates.push_back(JsonString(payload, "candidate"));
				LeaveCriticalSection(&s.candidateLock);
			}
			else
				Log("Signalling: %.90s", body.c_str());
			JsonFree(payload);
		}
	}
	JsonFree(msg);
}

void ReportOffer(const std::string& sdp) {
	Log("Got the SDP offer, %u bytes", (unsigned)sdp.size());
	WriteFileString("game:\\offer.sdp", sdp);
	size_t p = 0;
	int candidates = 0;
	while (p < sdp.size()) {
		size_t end = sdp.find('\n', p);
		std::string line = sdp.substr(p, end == std::string::npos ? std::string::npos : end - p);
		if (!line.empty() && line[line.size() - 1] == '\r')
			line.erase(line.size() - 1);
		if (line.compare(0, 2, "m=") == 0 || line.compare(0, 10, "a=ice-lite") == 0 ||
			(line.compare(0, 7, "a=fmtp:") == 0 && line.find("profile-level-id=42") != std::string::npos))
			Log("  %.100s", line.c_str());
		if (line.compare(0, 12, "a=candidate:") == 0)
			candidates++;
		if (end == std::string::npos)
			break;
		p = end + 1;
	}
	Log("  %d candidates in the offer", candidates);
}

// During the stream the signalling socket gets its own thread: reading it can wait for a whole WebSocket frame,
// which must never hold up the media loop
DWORD WINAPI SignalingThread(LPVOID context) {
	Signaling& s = *(Signaling*)context;
	while (!s.stopThread && !s.closed) {
		LONG asks = s.keyframeAsks;
		if (asks != s.keyframesSent) {
			s.keyframesSent = asks;
			char msg[128];
			_snprintf(msg, sizeof(msg), "{\"type\":\"request_keyframe\",\"reason\":\"decoder\",\"backlogFrames\":0,"
				"\"attempt\":%ld}", asks);
			msg[sizeof(msg) - 1] = 0;
			SignalingSendPeer(s, msg);
		}
		// Short waits while a keyframe is being asked for, so the next ask isn't held up by a quiet socket
		SignalingPump(s, s.alliance ? 50 : 100);
	}
	return 0;
}

void StartSignalingThread(Signaling& s) {
	s.stopThread = false;
	s.thread = CreateThread(nullptr, 64 * 1024, SignalingThread, &s, CREATE_SUSPENDED, nullptr);
	XSetThreadProcessor(s.thread, 1);
	ResumeThread(s.thread);
}

void StopSignalingThread(Signaling& s) {
	if (!s.thread)
		return;
	s.stopThread = true;
	WaitForSingleObject(s.thread, 2000);
	CloseHandle(s.thread);
	s.thread = nullptr;
}

// A literal address, or one encoded in the first label of NVIDIA's host names (77-111-249-145.cloudmatchbeta...)
bool AddressFromHost(const std::string& host, IN_ADDR& address) {
	std::string label = host.substr(0, host.find('.'));
	unsigned int a, b, c, d;
	char rest;
	if (sscanf(label.c_str(), "%u-%u-%u-%u%c", &a, &b, &c, &d, &rest) != 4 || a > 255 || b > 255 || c > 255 || d > 255)
		return false;
	address.S_un.S_un_b.s_b1 = (unsigned char)a;
	address.S_un.S_un_b.s_b2 = (unsigned char)b;
	address.S_un.S_un_b.s_b3 = (unsigned char)c;
	address.S_un.S_un_b.s_b4 = (unsigned char)d;
	return true;
}

std::string AddressText(IN_ADDR address) {
	char text[16];
	_snprintf(text, sizeof(text), "%u.%u.%u.%u", address.S_un.S_un_b.s_b1, address.S_un.S_un_b.s_b2,
		address.S_un.S_un_b.s_b3, address.S_un.S_un_b.s_b4);
	text[sizeof(text) - 1] = 0;
	return text;
}

// "candidate:<foundation> <component> <transport> <priority> <ip> <port> typ <type>"
bool ParseCandidate(const std::string& line, IN_ADDR& address, int& port) {
	char transport[16], ip[64];
	unsigned int foundation, component, priority;
	if (sscanf(line.c_str(), "candidate:%u %u %15s %u %63s %d", &foundation, &component, transport, &priority, ip, &port) != 6)
		return false;
	if (_stricmp(transport, "udp") != 0)
		return false;
	address.s_addr = inet_addr(ip);
	return address.s_addr != INADDR_NONE && port > 0;
}

// The slowest parts of the stream loop outside MediaPoll
struct LoopPeaks {
	unsigned int inputMs, outsideMs;
};
LoopPeaks loopPeaks;

// The stream stopped sending video while connected: usually another device picked the game up
bool streamWentSilent;
const DWORD SILENT_MS = 10000;

void LogMediaStats(Media* media, DWORD since) {
	const MediaStats& st = MediaGetStats(media);
	DWORD seconds = (Ms() - since) / 1000;
	Log("Media: %u packets, %u kbit/s, video %u, audio %u, rtcp %u, auth failures %u, IDR %u, NACKs %u, recovered %u, "
		"lost %u, PLIs %u, TWCC %u", st.packets, seconds ? st.bytes / 125 / seconds : 0, st.videoPackets, st.audioPackets,
		st.rtcp, st.authFailures, st.idr, st.nacks, st.recovered, st.unrecovered, st.plis, st.twccReports);
	MediaPeaks peaks = MediaTakePeaks(media);
	Log("Loss: RTT %u ms, longest stall %u ms, biggest batch %u, gaps %u (longest %u), given up %u (longest %u), "
		"slowest recovery %u ms", st.rttMs, peaks.stallMs, peaks.batch, peaks.gaps, peaks.longestGap, peaks.givenUp,
		peaks.longestGivenUp, peaks.recoverMs);
	Log("Slowest: packets %u ms, dtls %u, deliver %u, feedback %u, sctp %u, input %u, outside media %u", peaks.packetsMs,
		peaks.dtlsMs, peaks.deliverMs, peaks.feedbackMs, peaks.sctpMs, loopPeaks.inputMs, loopPeaks.outsideMs);
	memset(&loopPeaks, 0, sizeof(loopPeaks));
	VideoStats v = VideoGetStats();
	Log("Video: %u frames in, %u decoded (%u keyframes), dropped %u (%u before the first keyframe, %u queue full), "
		"%u damaged, %u errors, decode %u ms avg %u max, shown %u, not shown %u, longest gap on screen %u ms, "
		"%u without deblocking (%u keyframes asked to clean up)", v.accessUnits, v.decoded, v.keyframes, v.dropped, v.droppedWaiting, v.droppedQueue,
		v.damaged, v.decodeErrors, v.decoded ? v.decodeMsTotal / v.decoded : 0, v.decodeMsMax, v.shown, v.notShown,
		v.showGapMs, v.unfiltered, v.deblockRefreshes);
	Log("Delay: arrival to screen %u ms avg %u max, longest wait for a picture from the network %u ms, slowest decode %u ms, "
		"deepest queue %u, slowest screen refresh %u ms, %u-%u slices per picture", v.latencyCount ? v.latencyMsTotal / v.latencyCount : 0,
		v.latencyMsMax, v.arriveGapMs, v.windowDecodeMs, v.windowQueueMax, v.renderMs, v.slicesMin, v.slicesMax);
	Log("Gap: longest %u ms on screen; its picture arrived %u ms after the one before, waited %u ms for the decoder, "
		"decoded in %u ms, copied in %u ms, shown %u ms later; %s, slices %u %u %u %u bytes; ended %u ms into the window", v.showGapMs, v.gapArriveMs,
		v.gapQueueMs, v.gapDecodeMs, v.gapStoreMs, v.gapShowMs, v.gapKey ? "keyframe" : "not a keyframe",
		v.gapSliceBytes[0], v.gapSliceBytes[1], v.gapSliceBytes[2], v.gapSliceBytes[3], v.gapAtMs);
	AudioStats a = AudioGetStats();
	Log("Audio: %u packets, %u decoded, %u filled in, %u dropped, %u errors, %u underruns, most queued %u ms", a.packets,
		a.decoded, a.concealed, a.dropped, a.errors, a.underruns, a.queuedMsMax);
}

// Sends the first connected controller as controller 0 when it changes, at least every 100 ms, and the heartbeat
struct InputPump {
	InputEncoder encoder;
	XINPUT_GAMEPAD last;
	bool haveLast;
	DWORD lastSent, lastHeartbeat;
	unsigned int sent;
};

bool SendInputPacket(void* media, const std::string& packet) {
	return MediaSendInput((Media*)media, packet);
}

// How often the stream loop reads the controller: this adds up to that much to the input lag
const unsigned int INPUT_POLL_MS = 20;

void PumpInput(Media* media, InputPump& pump) {
	if (!MediaInputReady(media))
		return;
	DWORD now = Ms();
	if (now - pump.lastHeartbeat >= 2000) {
		MediaSendInput(media, InputHeartbeat(pump.encoder));
		pump.lastHeartbeat = now;
	}
	XINPUT_STATE state;
	bool found = false;
	for (DWORD i = 0; i < XUSER_MAX_COUNT && !found; i++)
		found = XInputGetState(i, &state) == ERROR_SUCCESS;
	if (!found)
		memset(&state, 0, sizeof(state));
	// The overlay takes the controller for its menu, the cursor and the keyboard, and says what the game's pad sees
	XINPUT_GAMEPAD game;
	OverlayHandle(state.Gamepad, pump.encoder, SendInputPacket, media, game);
	bool changed = !pump.haveLast || memcmp(&pump.last, &game, sizeof(game)) != 0;
	if (changed || now - pump.lastSent >= 100) {
		if (MediaSendInput(media, InputGamepad(pump.encoder, 0, 1, game))) {
			pump.last = game;
			pump.haveLast = true;
			pump.lastSent = now;
			pump.sent++;
		}
	}
}

void OnVideoPayload(void*, const unsigned char* payload, size_t length, uint16_t seq, uint32_t timestamp, bool marker) {
	VideoPacket(payload, length, seq, timestamp, marker);
}

void OnAudioPayload(void*, const unsigned char* payload, size_t length, uint16_t seq) {
	AudioPacket(payload, length, seq);
}

// Answers the offer, connects ICE and DTLS, then streams until Back is pressed or the cloud PC ends it
bool RunMedia(Signaling& sig, const std::string& host, Media*& media) {
	Offer offer;
	std::string error;
	if (!ParseOffer(sig.offer, offer, error)) {
		Log("Offer: %s", error.c_str());
		return false;
	}
	Log("Offer: video PT %d (rtx %d), audio PT %d, media port %d, %u sections, transport-cc id %d", offer.videoPt, offer.rtxPt,
		offer.audioPt, offer.port, (unsigned)offer.kinds.size(), offer.twccId);
	UiSetStatus("Setting up the stream");
	media = MediaCreate(error);
	if (!media) {
		Log("Media: %s", error.c_str());
		return false;
	}
	MediaSetRemote(media, offer.ufrag, offer.pwd, offer.fingerprint, offer.videoPt, offer.rtxPt, offer.audioPt);
	MediaSetTransportCc(media, offer.twccId);
	if (!VideoStart(error, settings)) {
		Log("Video: %s", error.c_str());
		MediaDestroy(media);
		media = nullptr;
		return false;
	}
	MediaSetVideoSink(media, OnVideoPayload, nullptr);
	// The stream works without sound, so a failure here is only logged
	if (AudioStart(error))
		MediaSetAudioSink(media, OnAudioPayload, nullptr);
	else
		Log("Audio: %s", error.c_str());
	static InputPump pump;
	InputInit(pump.encoder);
	pump.haveLast = false;
	pump.lastSent = pump.lastHeartbeat = 0;
	pump.sent = 0;
	MediaSetInput(media, &pump.encoder);
	OverlayReset(streamWidth, streamHeight);

	Answer answer;
	answer.ufrag = MediaUfrag(media);
	answer.pwd = MediaPwd(media);
	answer.fingerprint = MediaFingerprint(media);
	answer.width = streamWidth;
	answer.height = streamHeight;
	answer.fps = settings.fps;
	answer.maxKbps = settings.maxKbps;
	// Two slices per decoder thread, shared out as threads free up (see video.cpp)
	answer.slices = StreamSlices(settings);
	std::string answerSdp = BuildAnswer(offer, answer);
	WriteFileString("game:\\answer.sdp", answerSdp);
	SignalingSendPeer(sig, "{\"type\":\"answer\",\"sdp\":" + JsonQuote(answerSdp) + ",\"nvstSdp\":" +
		JsonQuote(BuildNvstSdp(offer, answer)) + "}");
	char candidate[96];
	_snprintf(candidate, sizeof(candidate), "candidate:1 1 UDP 2122260223 %s %d typ host", AddressText(NetLocalAddress()).c_str(),
		MediaLocalPort(media));
	candidate[sizeof(candidate) - 1] = 0;
	SignalingSendPeer(sig, std::string("{\"candidate\":") + JsonQuote(candidate) + ",\"sdpMid\":" + JsonQuote(offer.mids[0]) +
		",\"sdpMLineIndex\":0,\"usernameFragment\":" + JsonQuote(answer.ufrag) + "}");
	Log("Answer sent, our candidate %s", candidate + 10);

	IN_ADDR server;
	if (!AddressFromHost(host, server) && !NetResolve(host, server, error)) {
		Log("No address for the cloud PC: %s", error.c_str());
		MediaDestroy(media);
		media = nullptr;
		return false;
	}
	// Where ICE checks go: the signalling host on the offer's port, then the offer's own candidates. Some cloud PCs
	// (an ABYA one in issue #3) only answer on a candidate's address or port, so the checks take turns until one answers.
	std::vector<IN_ADDR> targetAddresses(1, server);
	std::vector<int> targetPorts(1, offer.port);
	for (size_t p = 0; p < sig.offer.size();) {
		size_t end = sig.offer.find('\n', p);
		std::string line = sig.offer.substr(p, end == std::string::npos ? std::string::npos : end - p);
		IN_ADDR address;
		int port;
		if (line.compare(0, 2, "a=") == 0 && ParseCandidate(line.substr(2), address, port)) {
			bool seen = false;
			for (size_t t = 0; t < targetAddresses.size(); t++)
				seen = seen || (targetAddresses[t].s_addr == address.s_addr && targetPorts[t] == port);
			if (!seen) {
				targetAddresses.push_back(address);
				targetPorts.push_back(port);
				Log("Offer candidate: %s:%d", AddressText(address).c_str(), port);
			}
		}
		if (end == std::string::npos)
			break;
		p = end + 1;
	}
	size_t targetAt = 0;
	DWORD targetSince = Ms();
	Log("ICE checks to %s:%d", AddressText(server).c_str(), offer.port);
	MediaSetTarget(media, server, offer.port);
	UiSetStatus("Connecting the stream");
	StartSignalingThread(sig);

	DWORD start = Ms(), connectedAt = 0, lastStats = Ms(), lastVideoAt = Ms();
	unsigned int lastVideoPackets = 0;
	streamWentSilent = false;
	size_t candidatesSeen = 0;
	bool ok = true;
	memset(&loopPeaks, 0, sizeof(loopPeaks));
	while (!g_quitRequested && !sig.closed) {
		if (!MediaPoll(media, INPUT_POLL_MS)) {
			ok = false;
			break;
		}
		DWORD outside = Ms();
		if (VideoWaitingForKeyframe() && MediaRequestKeyframe(media) && sig.alliance)
			InterlockedIncrement(&sig.keyframeAsks);
		DWORD inputStart = Ms();
		PumpInput(media, pump);
		if (Ms() - inputStart > loopPeaks.inputMs)
			loopPeaks.inputMs = Ms() - inputStart;
		while (true) {
			EnterCriticalSection(&sig.candidateLock);
			std::string candidate;
			bool have = candidatesSeen < sig.candidates.size();
			if (have)
				candidate = sig.candidates[candidatesSeen++];
			LeaveCriticalSection(&sig.candidateLock);
			if (!have)
				break;
			IN_ADDR address;
			int port;
			Log("Server candidate: %.80s", candidate.c_str());
			if (!MediaIceConnected(media) && ParseCandidate(candidate, address, port)) {
				Log("ICE checks to %s:%d instead", AddressText(address).c_str(), port);
				MediaSetTarget(media, address, port);
				// The trickled one joins the turns, starting now
				targetAddresses.push_back(address);
				targetPorts.push_back(port);
				targetAt = targetAddresses.size() - 1;
				targetSince = Ms();
			}
		}
		// No answer yet: the next address gets the checks for a while
		if (!MediaIceConnected(media) && targetAddresses.size() > 1 && Ms() - targetSince >= 1000) {
			targetAt = (targetAt + 1) % targetAddresses.size();
			targetSince = Ms();
			MediaSetTarget(media, targetAddresses[targetAt], targetPorts[targetAt]);
		}
		if (MediaDtlsConnected(media) && !connectedAt) {
			connectedAt = Ms();
			lastStats = connectedAt;
			g_streaming = true;
			UiSetStatus("Receiving the stream");
		}
		// Every 5 seconds with Detailed logging on; the summary when the stream ends is always logged
		if (connectedAt && settings.detailedLog && Ms() - lastStats >= 5000) {
			LogMediaStats(media, connectedAt);
			SctpStats sctp;
			memset(&sctp, 0, sizeof(sctp));
			MediaTakeSctpStats(media, sctp);
			Log("Input: %s, %u controller updates sent, resent %u after the timer and %u early, acknowledged in %u ms "
				"avg %u max", MediaInputReady(media) ? "ready" : "not ready", pump.sent, sctp.retransmits,
				sctp.fastRetransmits, sctp.acks ? sctp.ackMsTotal / sctp.acks : 0, sctp.slowestAckMs);
			lastStats = Ms();
		}
		if (Ms() - outside > loopPeaks.outsideMs)
			loopPeaks.outsideMs = Ms() - outside;
		// GeForce NOW sends pictures all the time, even of a still screen: none for a while means the game went
		// elsewhere (another device resumed it), and the stream would only freeze
		unsigned int videoPackets = MediaGetStats(media).videoPackets;
		if (videoPackets != lastVideoPackets) {
			lastVideoPackets = videoPackets;
			lastVideoAt = Ms();
		} else if (connectedAt && lastVideoPackets && Ms() - lastVideoAt > SILENT_MS) {
			Log("Media: no video for %u s, the game may have moved to another device", SILENT_MS / 1000);
			streamWentSilent = true;
			break;
		}
		if (!connectedAt && Ms() - start > 45000) {
			Log("Media: no connection after 45 s");
			ok = false;
			break;
		}
	}
	g_streaming = false;
	if (connectedAt)
		LogMediaStats(media, connectedAt);
	VideoStats v = VideoGetStats();
	bool passed = v.decoded > 0;
	if (passed)
		Log("Milestone 3 passed: %u pictures decoded and shown", v.decoded);
	else
		Log("Milestone 3 not reached: %s", MediaFailure(media).empty() ? "no picture decoded" : MediaFailure(media).c_str());
	return passed;
}

}  // namespace

void GfnRun() {
	Log("XenonNow: stream with controller input, Back+Start quits");
	UiSetStatus("Starting the network");
	if (!NetInit())
		return UiSetStatus("No network, check the cable and restart");
	if (!TlsInit())
		return UiSetStatus("TLS setup failed");
	// Only while Check for updates is on; installing is the player's choice (Settings, Update XenonNow)
	if (SettingsLoad().checkUpdates)
		UpdateCheckStart();

	Tokens tokens;
	if (!EnsureSignedIn(tokens))
		return UiSetStatus("Not signed in");

	// The game list
	std::string jwt = tokens.id.empty() ? tokens.access : tokens.id;
	UiSetStatus("Loading your games");
	std::vector<Region> regions;
	std::string vpcId = CatalogVpcId(jwt, SessionBase(tokens), &regions);
	static std::vector<Game> library, all;
	bool allLoaded = false;
	std::string error;
	LogTokenState(tokens);
	if (!CatalogFetch(jwt, vpcId, true, 2000, library, error))
		Log("Catalog: the library didn't load: %s", error.c_str());
	// An empty library while GeForce NOW itself shows games has been a stale login or a wrong region: renew the login,
	// look the region up again and ask once more, then with the other token
	if (library.empty() && !tokens.client.empty()) {
		Log("Catalog: the library is empty, renewing the login and asking again");
		if (RenewTokens(tokens)) {
			LogTokenState(tokens);
			jwt = tokens.id.empty() ? tokens.access : tokens.id;
			vpcId = CatalogVpcId(jwt, SessionBase(tokens), &regions);
			error.clear();
			CatalogFetch(jwt, vpcId, true, 2000, library, error);
		}
		if (library.empty() && !tokens.id.empty() && !tokens.access.empty()) {
			Log("Catalog: still empty, trying the access token");
			error.clear();
			if (CatalogFetch(tokens.access, vpcId, true, 2000, library, error) && !library.empty())
				jwt = tokens.access;
		}
	}
	// All games too, so the All games tab and Home's popular row are there straight away
	UiSetStatus("Loading all games");
	error.clear();
	if (CatalogFetch(jwt, vpcId, false, 1000, all, error))
		allLoaded = true;
	else
		Log("Catalog: all games didn't load: %s", error.c_str());
	// For Connect account: which stores are linked already
	ShowLinkedStores(jwt);
	// For Settings, Stream, Server: the regions this login's provider lists
	std::string providerCode = tokens.provider.empty() ? "NVIDIA" : tokens.provider;
	std::vector<std::string> regionNames;
	for (size_t i = 0; i < regions.size(); i++)
		regionNames.push_back(regions[i].name);
	UiSetServers(providerCode, regionNames);
	Log("Servers: %u regions from %s", (unsigned)regions.size(), providerCode.c_str());
	// A game still running in the cloud goes first on Home, to pick up where it was left
	std::string clientId = NewUuid();
	CloudSession running;
	bool haveRunning = FindRunningSession(tokens, clientId, running);
	UiSetRunning(haveRunning ? running.appId : std::string());
	MenuResult choice;
	while (true) {
		UiSetStatus("Choose a game");
		choice = UiChooseGame(&library, &all, allLoaded);
		if (choice.action == MENU_SYNC) {
			UiSetSyncNote(SyncLibrary(jwt, vpcId, library));
			continue;
		}
		if (choice.action == MENU_CONNECT) {
			UiSetConnectNote(ConnectStore(jwt, vpcId, choice.store, library));
			continue;
		}
		if (choice.action != MENU_LOAD_ALL)
			break;
		UiSetStatus("Loading all games");
		error.clear();
		if (!CatalogFetch(jwt, vpcId, false, 1000, all, error))
			Log("Catalog: all games didn't load: %s", error.c_str());
		allLoaded = true;
	}
	if (choice.action == MENU_QUIT) {
		g_quitRequested = true;
		return;
	}
	if (choice.action == MENU_BENCHMARK) {
		UiSetStatus("Benchmarking the decoder, about a minute");
		std::string summary = VideoBenchmark();
		UiSetStatus((summary + "   A: back to the games").c_str());
		// The benchmark leaves decoder threads behind (see VideoBenchmark), so the game list comes back by restarting
		g_relaunch = true;
		return;
	}
	if (choice.action == MENU_UPDATE) {
		// Either way the app restarts: into the new version, or back to the list on this one
		g_relaunch = true;
		std::string why;
		if (UpdateInstall(why)) {
			UiSetStatus("Updated, restarting XenonNow");
			g_quitRequested = true;
			return;
		}
		Log("Update failed: %s", why.c_str());
		char message[320];
		_snprintf(message, sizeof(message), "The update didn't install: %s.\nThis version still works. Press A for the "
			"game list.", why.c_str());
		message[sizeof(message) - 1] = 0;
		UiSetStatus(message);
		return;
	}
	if (choice.action == MENU_SIGN_OUT) {
		DeleteFileA(TOKENS_PATH);
		Log("Signed out");
		g_relaunch = true;
		g_quitRequested = true;
		return;
	}
	std::string appId = choice.appId;
	// From here on the game list comes back by restarting the app, for a clean decoder and network state
	g_relaunch = true;

	ApplySettings();
	bool resume = haveRunning && choice.resume && running.appId == appId;
	// GeForce NOW runs one session at a time: another game ends the one left running first
	if (haveRunning && !resume) {
		Log("Ending the session left running (app %s) for the new game", running.appId.c_str());
		UiSetStatus("Ending the game left running");
		EndSession(tokens, running.base, running.id, clientId);
		ForgetSession();
	}
	char starting[160];
	_snprintf(starting, sizeof(starting), "%s %s", resume ? "Resuming" : "Starting", choice.title.c_str());
	starting[sizeof(starting) - 1] = 0;
	UiSetStatus(starting);
	UiSetPlaying(choice.title.c_str());
	HttpResponse response;
	Json* reply = nullptr;
	std::string sessionId, base = SessionBase(tokens);
	if (resume) {
		// The stream comes at the size and frame rate the session was started with, maybe on another device
		if (running.width > 0 && running.height > 0) {
			streamWidth = running.width;
			streamHeight = running.height;
		}
		if (running.fps > 0)
			settings.fps = running.fps;
		Log("Resuming session %.8s for %s (app %s, status %d) at %dx%d, %d fps", running.id.c_str(),
			choice.title.c_str(), appId.c_str(), running.status, streamWidth, streamHeight, settings.fps);
		std::string reason;
		if (!ResumeSession(tokens, running, clientId, reason)) {
			char message[320];
			_snprintf(message, sizeof(message), "GeForce NOW didn't resume the game. Press A for the game list.\n%s%s",
				reason.empty() ? "" : "Reason: ", reason.empty() ? "No reason given" : reason.c_str());
			message[sizeof(message) - 1] = 0;
			return UiSetStatus(message);
		}
		sessionId = running.id;
		base = running.base;
	} else {
		// A region chosen in Settings, while this login's provider still lists it; otherwise Auto (SessionBase)
		if (!settings.server.empty()) {
			bool found = false;
			for (size_t i = 0; i < regions.size() && !found; i++)
				if (settings.serverProvider == providerCode && regions[i].name == settings.server) {
					base = regions[i].url;
					found = true;
				}
			if (found)
				Log("Server: %s, %s", settings.server.c_str(), base.c_str());
			else
				Log("Server: %s isn't offered to this login now, using Auto", settings.server.c_str());
		}
		Log("Creating a session for %s (app %s) at %dx%d, %d fps, up to %d kbit/s", choice.title.c_str(), appId.c_str(),
			streamWidth, streamHeight, settings.fps, settings.maxKbps);
		std::vector<std::string> headers = CloudMatchHeaders(tokens, clientId);
		// A timeout or a busy server (408, 429, 5xx) is temporary: ask twice more, as OpenNOW does, before giving up.
		bool transient = false;
		for (int attempt = 0; attempt < 3; attempt++) {
			if (attempt > 0) {
				Log("Session request: HTTP %d, asking again", response.status);
				Sleep(attempt == 1 ? 250 : 750);
			}
			if (!HttpRequest("POST", base + "/v2/session?keyboardLayout=us&languageCode=pl_PL", headers,
				SessionBody(appId, streamWidth, streamHeight, settings.fps), "application/json", response, error)) {
				Log("Session request failed: %s", error.c_str());
				return UiSetStatus("The session request failed, see the log. Press A for the game list.");
			}
			int s = response.status;
			transient = s == 408 || s == 429 || s == 500 || s == 502 || s == 503 || s == 504;
			if (!transient)
				break;
		}
		reply = JsonParse(response.body);
		sessionId = JsonString(JsonGet(reply, "session"), "sessionId");
		if (response.status != 200 || JsonNumber(JsonGet(reply, "requestStatus"), "statusCode") != 1 || sessionId.empty()) {
			Log("Session refused: HTTP %d %s", response.status, StatusText(reply).c_str());
			// A reply that isn't the usual JSON comes from a gateway: its start says which one and why.
			if (!JsonGet(reply, "requestStatus"))
				Log("Session reply: %.200s", response.body.c_str());
			if (transient) {
				JsonFree(reply);
				char busy[200];
				_snprintf(busy, sizeof(busy), "GeForce NOW timed out or is busy (HTTP %d). Press A for the game list, "
					"then try again in a minute.", response.status);
				busy[sizeof(busy) - 1] = 0;
				return UiSetStatus(busy);
			}
			// The reason on screen too: players can't see the log. A game from All games that isn't in the library is
			// the usual cause.
			std::string reason = JsonString(JsonGet(reply, "requestStatus"), "statusDescription");
			JsonFree(reply);
			bool owned = false;
			for (size_t g = 0; g < library.size() && !owned; g++) {
				owned = library[g].appId == appId;
				for (size_t s = 0; s < library[g].stores.size() && !owned; s++)
					owned = library[g].stores[s].owned && library[g].stores[s].appId == appId;
			}
			if (reason.find("LIMITED_MODE") != std::string::npos)
				return UiSetStatus("GeForce NOW refused the session: your account is in limited mode. Press A for the game list."
					"\nNVIDIA limits some free accounts, often at busy times. Try later, or check a game starts at "
					"play.geforcenow.com.");
			char message[320];
			_snprintf(message, sizeof(message), "GeForce NOW refused the session. Press A for the game list.\n%s%s (HTTP %d)%s",
				reason.empty() ? "" : "Reason: ", reason.empty() ? "No reason given" : reason.c_str(), response.status,
				owned ? "" : ". This game isn't in your GeForce NOW library: add it there first.");
			message[sizeof(message) - 1] = 0;
			return UiSetStatus(message);
		}
		JsonFree(reply);
		Log("Session %.8s created", sessionId.c_str());
	}
	// Remembered from the start: leaving through the Guide button kills XenonNow before the end below, and the next
	// launch has to find this session to resume or end it. A new one is refused (HTTP 403) while it runs.
	RememberSession(sessionId, base, appId);

	Signaling sig;
	sig.ws = nullptr;
	sig.closed = false;
	sig.thread = nullptr;
	sig.alliance = !tokens.provider.empty() && tokens.provider != "NVIDIA";
	sig.keyframeAsks = sig.keyframesSent = 0;
	InitializeCriticalSection(&sig.candidateLock);
	std::string signalingHost, pollError;
	std::vector<std::string> answeredAds;
	// Free queues can take an hour: wait until the cloud PC is ready, Back gives up
	DWORD queueDeadline = Ms() + 2 * 60 * 60 * 1000;
	// The queue's own pace: where it was first seen and when. seatSetupEta is only the setup once it's our turn (about a
	// minute at any place in the queue), so the wait is estimated from how fast the place goes down.
	DWORD queueSince = 0, paceSince = 0;
	int paceFrom = 0;
	for (int attempt = 0; !g_quitRequested && (LONG)(queueDeadline - Ms()) > 0; attempt++) {
		if (!HttpRequest("GET", base + "/v2/session/" + sessionId, CloudMatchHeaders(tokens, clientId), "",
			nullptr, response, error)) {
			Log("Poll failed: %s", error.c_str());
			Sleep(3000);
			continue;
		}
		reply = JsonParse(response.body);
		Json* session = JsonGet(reply, "session");
		if (response.status != 200 || !session) {
			Log("Poll: HTTP %d %s", response.status, StatusText(reply).c_str());
			pollError = JsonString(JsonGet(reply, "requestStatus"), "statusDescription");
			if (!JsonGet(reply, "requestStatus"))
				Log("Poll reply: %.200s", response.body.c_str());
			JsonFree(reply);
			// A timeout or a busy server (408, 425, 429, 5xx) is temporary: keep the place in the queue and ask again.
			// Giving up here ended a 30 minute wait over one gateway timeout.
			int s = response.status;
			if (s != 408 && s != 425 && s != 429 && s < 500)
				break;
			Sleep(s >= 500 ? 5000 : 2000);
			continue;
		}
		// An answer that isn't a success ends the wait, as in OpenNOW: the session is over
		double code = JsonNumber(JsonGet(reply, "requestStatus"), "statusCode", 1);
		if (code != 1) {
			Log("Poll: %s", StatusText(reply).c_str());
			pollError = JsonString(JsonGet(reply, "requestStatus"), "statusDescription", "No reason given");
			JsonFree(reply);
			break;
		}
		int status = (int)JsonNumber(session, "status");
		Json* seat = JsonGet(session, "seatSetupInfo");
		AnswerQueueAds(tokens, sessionId, clientId, session, answeredAds);
		int position = (int)JsonNumber(seat, "queuePosition", 0);
		char line[200];
		int estimate = 0;
		if (position > 0) {
			DWORD now = Ms();
			if (!queueSince)
				queueSince = now;
			// Moved back (or first seen): the pace is measured from here
			if (!paceFrom || position > paceFrom) {
				paceFrom = position;
				paceSince = now;
			}
			// An estimate once the queue has moved a few places over a minute or more: places left at the pace so far
			int moved = paceFrom - position;
			DWORD paceMs = now - paceSince;
			if (moved >= 3 && paceMs >= 60000)
				estimate = (int)(((double)position * paceMs / moved + 59999) / 60000);
			int waited = (int)((now - queueSince) / 60000);
			char waiting[48] = "";
			if (waited > 0)
				_snprintf(waiting, sizeof(waiting), estimate ? " (waiting %d min)" : ", waiting %d min", waited);
			waiting[sizeof(waiting) - 1] = 0;
			if (estimate)
				_snprintf(line, sizeof(line), "In the queue for a cloud PC: number %d, about %d min%s\nBACK gives up",
					position, estimate, waiting);
			else
				_snprintf(line, sizeof(line), "In the queue for a cloud PC: number %d%s\nBACK gives up", position, waiting);
		} else
			_snprintf(line, sizeof(line), "Getting a cloud PC ready");
		line[sizeof(line) - 1] = 0;
		UiSetStatus(line);
		if (attempt % 5 == 0 || status == 2 || status == 3)
			Log("Poll: status %d, queue %s, eta %s ms, estimate %d min", status, JsonString(seat, "queuePosition",
				"?").c_str(), JsonString(seat, "seatSetupEta", "?").c_str(), estimate);
		if (status == 2 || status == 3) {
			std::string host, path;
			if (SignalingTarget(session, host, path) && SignalingOpen(sig, host, path, sessionId)) {
				signalingHost = host;
				DWORD deadline = Ms() + 60000;
				while (sig.offer.empty() && !sig.closed && !g_quitRequested && (LONG)(deadline - Ms()) > 0)
					SignalingPump(sig, 1000);
			} else if (host.empty()) {
				Log("The ready session has no signalling address");
			}
			JsonFree(reply);
			break;
		}
		JsonFree(reply);
		Sleep(2000);
	}

	bool passed = false;
	Media* media = nullptr;
	if (!sig.offer.empty()) {
		ReportOffer(sig.offer);
		passed = RunMedia(sig, signalingHost, media);
	}
	// The session keeps running when the player left it running, or when a stream that played stopped without them
	// quitting (the network, or another device took it over): Continue playing picks it up. Otherwise it ends before
	// anything else, so a hang while cleaning up can't leave it running.
	bool keep = g_leaveRunning || (passed && !g_quitRequested);
	if (keep) {
		Log("Session %.8s left running in the cloud", sessionId.c_str());
		RememberSession(sessionId, base, appId);
	} else {
		EndSession(tokens, base, sessionId, clientId);
		ForgetSession();
	}
	StopSignalingThread(sig);
	if (sig.ws)
		WsClose(sig.ws);
	MediaDestroy(media);
	AudioStop();
	VideoStop();
	if (g_leaveRunning)
		UiSetStatus("The game is still running in the cloud. Press A for the game list.\nResume it from Continue "
			"playing, here or on another device, before GeForce NOW closes it.");
	else if (keep && streamWentSilent)
		UiSetStatus("The stream stopped, maybe the game is playing on another device. Press A for the game list.\n"
			"Once you leave it there without quitting, it's first in Continue playing here.");
	else if (keep)
		UiSetStatus("The stream stopped. Press A for the game list.\nIf the game is still running in the cloud, it's "
			"first in Continue playing.");
	else if (passed)
		UiSetStatus("The stream ended. Press A for the game list.");
	else if (sig.offer.empty() && !pollError.empty()) {
		char message[320];
		_snprintf(message, sizeof(message), "GeForce NOW ended the wait for a cloud PC. Press A for the game list.\n"
			"Reason: %s", pollError.c_str());
		message[sizeof(message) - 1] = 0;
		UiSetStatus(message);
	} else
		UiSetStatus(sig.offer.empty() ? "No offer from the cloud PC, see the log. Press A for the game list." :
			"The stream didn't start, see the log. Press A for the game list.");
}
