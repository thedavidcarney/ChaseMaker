// iftk_version_check.h: the "out of date" check every team After Effects plugin shares.
// Header only, C++17, no After Effects SDK needed (the drawing lives in iftk_version_strip.h).
//
//   Build the release version in:  -DIFTK_RELEASE_VERSION="\"1.4.0\""   (no define = dev build: no check, no warning)
//   iftk::Begin("noahglowah", "NoahGlowah");   // on the strip's first draw: never at load, so aerender/headless never checks
//   iftk::Status s = iftk::Get();              // any time after; cheap; s.line is the text, s.level the color
//   iftk::Shutdown();                          // in PF_Cmd_GLOBAL_SETDOWN: waits (<= a few s) for a fetch still running
//
// Where the newest versions come from, in order:
//   1. https://raw.githubusercontent.com/noahwitchell/iftk-versions/main/versions.json (public, no token), fetched
//      once per After Effects session on a background thread, 3 s timeout. Mac: /usr/bin/curl. Windows: WinHTTP.
//   2. The copy IFTK writes on each refresh (read straight away, so the strip has something before the fetch ends):
//      Mac ~/Library/Application Support/NoSchmo/Manager/versions.json, Windows %APPDATA%\NoSchmo\Manager\versions.json.
//      Only this copy has "held" (tools rolled back on purpose in IFTK's Versions tab).
//   3. Neither: just the plain version, no warning.
// Versions compare like publish.py and IFTK: 1.1.0-b5 < 1.1.0-b10 < 1.1.0-rc1 < 1.1.0 < 1.1.1.
#pragma once
#include <string>
#include <vector>
#include <map>
#include <mutex>
#include <thread>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <winhttp.h>
#  pragma comment(lib, "winhttp.lib")
#else
#  include <spawn.h>
#  include <unistd.h>
#  include <sys/wait.h>
#  include <signal.h>
#  include <fcntl.h>
extern char **environ;
#endif

#define IFTK_VERSION_CHECK_KIT "1.0.1"

namespace iftk {

#ifdef _WIN32
static constexpr const char *kPlatform = "win";
#else
static constexpr const char *kPlatform = "mac";
#endif
static constexpr const char *kHost = "raw.githubusercontent.com";
static constexpr const char *kPath = "/noahwitchell/iftk-versions/main/versions.json";

enum class Level { Quiet = 0, Warn = 1, Alert = 2 };   // grey, amber, red
enum class State { Dev, Unknown, NotListed, UpToDate, Held, Outdated, Newer };

struct Status {
	State state = State::Unknown;
	Level level = Level::Quiet;
	std::string own, latest, line;
};

// ---------- version compare ----------
namespace detail {
inline void parts(const std::string &v, int nums[3], std::vector<std::string> &pre) {
	size_t dash = v.find('-');
	std::string core = v.substr(0, dash), p = dash == std::string::npos ? "" : v.substr(dash + 1);
	nums[0] = nums[1] = nums[2] = 0;
	int i = 0; size_t s = 0;
	while (i < 3 && s <= core.size()) {
		size_t e = core.find('.', s); if (e == std::string::npos) e = core.size();
		nums[i++] = std::atoi(core.substr(s, e - s).c_str()); s = e + 1;
	}
	pre.clear(); std::string cur;   // split on '.' and on letter->digit boundaries ("b10" -> "b","10")
	for (size_t k = 0; k < p.size(); k++) {
		char c = p[k];
		if (c == '.') { if (!cur.empty()) pre.push_back(cur); cur.clear(); continue; }
		if (!cur.empty() && std::isdigit((unsigned char)c) && !std::isdigit((unsigned char)cur.back())) { pre.push_back(cur); cur.clear(); }
		cur += c;
	}
	if (!cur.empty()) pre.push_back(cur);
}
inline bool alldigits(const std::string &s) { for (char c : s) if (!std::isdigit((unsigned char)c)) return false; return !s.empty(); }
}  // namespace detail

inline int Compare(const std::string &a, const std::string &b) {
	int A[3], B[3]; std::vector<std::string> pa, pb;
	detail::parts(a, A, pa); detail::parts(b, B, pb);
	for (int i = 0; i < 3; i++) if (A[i] != B[i]) return A[i] < B[i] ? -1 : 1;
	if (pa.empty() || pb.empty()) return pa.size() == pb.size() ? 0 : (!pa.empty() ? -1 : 1);
	for (size_t i = 0; i < std::max(pa.size(), pb.size()); i++) {
		if (i >= pa.size()) return -1;
		if (i >= pb.size()) return 1;
		const std::string &x = pa[i], &y = pb[i];
		bool xn = detail::alldigits(x), yn = detail::alldigits(y);
		if (xn && yn) { long X = std::atol(x.c_str()), Y = std::atol(y.c_str()); if (X != Y) return X < Y ? -1 : 1; continue; }
		if (xn != yn) return xn ? -1 : 1;
		if (x != y) return x < y ? -1 : 1;
	}
	return 0;
}

// ---------- a small JSON reader (objects, strings, null; numbers/bools skipped) ----------
namespace json {
struct Value { enum T { Null, Str, Obj, Other } t = Null; std::string s; std::map<std::string, Value> o; };
struct Parser {
	const char *p, *end; bool ok = true;
	void ws() { while (p < end && std::isspace((unsigned char)*p)) p++; }
	bool str(std::string &out) {
		if (p >= end || *p != '"') return ok = false;
		p++;
		while (p < end && *p != '"') {
			if (*p == '\\' && p + 1 < end) {
				p++;
				char c = *p++;
				switch (c) {
				case 'n': out += '\n'; break; case 't': out += '\t'; break; case 'r': break; case 'b': case 'f': break;
				case 'u': {   // keep it simple: BMP code points to UTF-8
					if (end - p < 4) return ok = false;
					unsigned cp = (unsigned)std::strtoul(std::string(p, 4).c_str(), nullptr, 16); p += 4;
					if (cp < 0x80) out += (char)cp;
					else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 63)); }
					else { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 63)); out += (char)(0x80 | (cp & 63)); }
					break;
				}
				default: out += c;
				}
			} else out += *p++;
		}
		if (p >= end) return ok = false;
		p++; return true;
	}
	Value val(int depth = 0) {
		Value v; ws();
		if (p >= end || depth > 16) { ok = false; return v; }
		if (*p == '"') { v.t = Value::Str; str(v.s); return v; }
		if (*p == '{') {
			v.t = Value::Obj; p++; ws();
			if (p < end && *p == '}') { p++; return v; }
			while (ok) {
				ws(); std::string k; if (!str(k)) break;
				ws(); if (p >= end || *p != ':') { ok = false; break; } p++;
				v.o[k] = val(depth + 1); ws();
				if (p < end && *p == ',') { p++; continue; }
				if (p < end && *p == '}') { p++; break; }
				ok = false;
			}
			return v;
		}
		if (*p == '[') {   // not used by versions.json: skip it
			v.t = Value::Other; p++; ws();
			if (p < end && *p == ']') { p++; return v; }
			while (ok) { val(depth + 1); ws(); if (p < end && *p == ',') { p++; continue; } if (p < end && *p == ']') { p++; break; } ok = false; }
			return v;
		}
		if (end - p >= 4 && std::strncmp(p, "null", 4) == 0) { p += 4; return v; }
		v.t = Value::Other;
		while (p < end && (std::isalnum((unsigned char)*p) || *p == '.' || *p == '-' || *p == '+')) p++;
		return v;
	}
};
inline bool Parse(const std::string &text, Value &out) {
	Parser ps{text.data(), text.data() + text.size()};
	out = ps.val();
	return ps.ok && out.t == Value::Obj;
}
}  // namespace json

// What one versions.json says about one tool on this platform.
struct Entry { bool parsed = false, listed = false; std::string latest, notes, held; };

inline Entry Read(const std::string &text, const std::string &id, const char *platform = kPlatform) {
	Entry e; json::Value root;
	if (!json::Parse(text, root)) return e;
	e.parsed = root.o.count("tools") && root.o["tools"].t == json::Value::Obj;
	if (!e.parsed) return e;
	auto &tools = root.o["tools"].o;
	auto it = tools.find(id);
	if (it != tools.end() && it->second.t == json::Value::Obj) {
		auto &t = it->second.o;
		auto pv = t.find(platform);
		if (pv != t.end() && pv->second.t == json::Value::Str && !pv->second.s.empty()) { e.listed = true; e.latest = pv->second.s; }
		auto nv = t.find("notes");
		if (nv != t.end() && nv->second.t == json::Value::Str) e.notes = nv->second.s;
	}
	auto h = root.o.find("held");
	if (h != root.o.end() && h->second.t == json::Value::Obj) {
		auto hv = h->second.o.find(id);
		if (hv != h->second.o.end() && hv->second.t == json::Value::Str) e.held = hv->second.s;
	}
	return e;
}

// The decision, kept separate so it can be tested. own = this binary's built-in version ("" = dev build).
inline Status Decide(const std::string &name, const std::string &own, const Entry &e) {
	Status s; s.own = own; s.latest = e.latest;
	if (own.empty()) { s.state = State::Dev; s.line = name + " (dev build)"; return s; }
	if (!e.parsed) { s.state = State::Unknown; s.line = name + " " + own; return s; }
	if (!e.listed) { s.state = State::NotListed; s.line = name + " " + own; return s; }
	int c = Compare(own, e.latest);
	if (c == 0) { s.state = State::UpToDate; s.line = name + " " + own; return s; }
	if (!e.held.empty() && Compare(e.held, own) == 0) {
		s.state = State::Held; s.level = Level::Alert; s.line = "Kept at " + own + " in IFTK: " + e.latest + " available"; return s;
	}
	if (c < 0) { s.state = State::Outdated; s.level = Level::Alert; s.line = own + " installed, IFTK has " + e.latest + ": update in IFTK"; return s; }
	s.state = State::Newer; s.level = Level::Warn; s.line = "Test build " + own + " (IFTK has " + e.latest + ")";
	return s;
}

// ---------- I/O ----------
namespace detail {
inline std::string LocalPath() {
#ifdef _WIN32
	char buf[MAX_PATH * 2]; DWORD n = GetEnvironmentVariableA("APPDATA", buf, sizeof buf);
	if (!n || n >= sizeof buf) return "";
	return std::string(buf) + "\\NoSchmo\\Manager\\versions.json";
#else
	const char *home = std::getenv("HOME");
	return home ? std::string(home) + "/Library/Application Support/NoSchmo/Manager/versions.json" : "";
#endif
}
inline std::string ReadFile(const std::string &path) {
	std::string out; if (path.empty()) return out;
	FILE *f = std::fopen(path.c_str(), "rb"); if (!f) return out;
	char buf[8192]; size_t n;
	while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && out.size() < (1u << 20)) out.append(buf, n);
	std::fclose(f); return out;
}
inline std::string Fetch(const std::string &host, const std::string &path, int timeoutMs) {
	std::string out;
#ifdef _WIN32
	std::wstring wh(host.begin(), host.end()), wp(path.begin(), path.end());
	HINTERNET s = WinHttpOpen(L"IFTK-version-check", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!s) s = WinHttpOpen(L"IFTK-version-check", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!s) return out;
	WinHttpSetTimeouts(s, timeoutMs, timeoutMs, timeoutMs, timeoutMs);
	HINTERNET c = WinHttpConnect(s, wh.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
	HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", wp.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
	DWORD code = 0, sz = sizeof code;
	if (r && WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(r, nullptr) &&
	    WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &code, &sz, WINHTTP_NO_HEADER_INDEX) && code == 200) {
		DWORD avail = 0;
		while (WinHttpQueryDataAvailable(r, &avail) && avail && out.size() < (1u << 20)) {
			std::string chunk(avail, '\0'); DWORD got = 0;
			if (!WinHttpReadData(r, &chunk[0], avail, &got) || !got) break;
			out.append(chunk.data(), got);
		}
	}
	if (r) WinHttpCloseHandle(r);
	if (c) WinHttpCloseHandle(c);
	WinHttpCloseHandle(s);
#else
	int fd[2]; if (pipe(fd)) return out;
	posix_spawn_file_actions_t fa; posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, fd[1], 1);
	posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
	posix_spawnattr_t at; posix_spawnattr_init(&at);
#  ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
	posix_spawnattr_setflags(&at, POSIX_SPAWN_CLOEXEC_DEFAULT);   // the child gets stdout/stderr only, none of AE's files
#  endif
	std::string url = "https://" + host + path, tmo = std::to_string(timeoutMs / 1000.0);
	const char *argv[] = {"/usr/bin/curl", "-fsSL", "--max-time", tmo.c_str(), "--max-filesize", "1048576", url.c_str(), nullptr};
	pid_t pid = 0;
	int rc = posix_spawn(&pid, argv[0], &fa, &at, (char *const *)argv, environ);
	posix_spawn_file_actions_destroy(&fa); posix_spawnattr_destroy(&at);
	close(fd[1]);
	if (rc == 0) {
		char buf[8192]; ssize_t n;
		while ((n = read(fd[0], buf, sizeof buf)) > 0 && out.size() < (1u << 20)) out.append(buf, (size_t)n);
		int st = 0; waitpid(pid, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) out.clear();
	}
	close(fd[0]);
#endif
	return out;
}

struct Checker {
	std::mutex m;
	std::thread worker;
	std::atomic<bool> begun{false};
	std::string id, name, own;
	Status status;
	// test hooks
	std::string host = kHost, path = kPath, localPath;
	int timeoutMs = 3000;
};
inline Checker &G() { static Checker g; return g; }
}  // namespace detail

inline std::string OwnVersion() {
#ifdef IFTK_RELEASE_VERSION
	return IFTK_RELEASE_VERSION;
#else
	return "";
#endif
}

inline Status Get() { auto &g = detail::G(); std::lock_guard<std::mutex> l(g.m); return g.status; }

// Starts the check once (later calls do nothing). Reads IFTK's local copy now; fetches the public file in the background.
inline void Begin(const char *id, const char *name, const std::string &own = OwnVersion()) {
	auto &g = detail::G();
	if (g.begun.exchange(true)) return;
	g.id = id; g.name = name; g.own = own;
	if (g.localPath.empty()) g.localPath = detail::LocalPath();
	const std::string localText = detail::ReadFile(g.localPath);
	Entry local = Read(localText, g.id);
	{ std::lock_guard<std::mutex> l(g.m); g.status = Decide(g.name, g.own, local); }
	if (own.empty()) return;   // dev build: never goes online
	try {
		g.worker = std::thread([local]() {
			auto &g = detail::G();
			Entry pub = Read(detail::Fetch(g.host, g.path, g.timeoutMs), g.id);
			if (!pub.parsed) return;                 // offline: keep the local copy's answer
			pub.held = local.held;                   // "held" only lives in IFTK's local copy
			Status s = Decide(g.name, g.own, pub);
			std::lock_guard<std::mutex> l(g.m); g.status = s;
		});
	} catch (...) {}
}

inline void Shutdown() { auto &g = detail::G(); if (g.worker.joinable()) g.worker.join(); }

}  // namespace iftk
