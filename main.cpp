// WASD Launcher: a window around WebView2 that opens web sites as apps.
// Starts on the bookmarks page (home.html, embedded as a resource).
//
// Usage: WASDLauncher.exe [Chromium flags]      e.g. WASDLauncher.exe --disable-gpu-vsync --disable-frame-rate-limit
// The engine gets the flags from settings ("flags" in data\settings.json), then the command line.
// Saving new flags in settings restarts the program.
// Hotkeys: F1 bookmarks, Alt+Left back, Alt+Right forward, F5 reload, F9 frame as cover, F11 full screen, F12 DevTools.
//
// Data is in "data\" next to the exe: bookmarks.json, thumbs\<id>.<ext>, profile\ (engine cache and cookies).

#include <windows.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <wininet.h>
#include <bcrypt.h>
#include <commctrl.h>
#include <wrl.h>
#include <commdlg.h>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include <thread>
#include <memory>
#include <objidl.h>
#include <gdiplus.h>
#include <mmsystem.h>
#include <functional>
#include <roapi.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.ui.notifications.h>
#include <windows.data.xml.dom.h>
#include "WebView2.h"
#include "WebView2EnvironmentOptions.h"

using namespace Microsoft::WRL;

// The start page host. The exe answers every request to it.
static const wchar_t* kHomeOrigin = L"https://wasd.localhost";
static const wchar_t* kHomeUrl = L"https://wasd.localhost/";
static const wchar_t* kHomeFilter = L"https://wasd.localhost/*";
static const wchar_t* kUserAgent =
    L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/140.0.0.0 Safari/537.36";
static const UINT WM_APP_REPLY = WM_APP + 1;   // lParam = std::wstring* with a JSON message for the home page
static const UINT WM_APP_RELAUNCH = WM_APP + 2;
static const UINT WM_APP_TOAST_ICON = WM_APP + 3;   // to a notification window: lParam = std::string* with the icon file
static const UINT WM_APP_NOTE_OPEN = WM_APP + 4;    // a click on a Windows notification: lParam = its id in the list
static const UINT_PTR kWindowsGoneTimer = 5;  // see ForgetInWindows
static const UINT WM_APP_NOTE_WINDOWS = WM_APP + 5; // icon of a Windows notification is ready or missing, lParam = its id
static const UINT WM_APP_NOTES = WM_APP + 6;        // a site's icon arrived, send the list to the home page again
static const UINT WM_APP_EXPORT = WM_APP + 8;       // the list of bookmarks is waiting to be saved to a file (ExportBookmarks)
static const UINT WM_APP_SHORTCUT = WM_APP + 7;     // lParam = ShortcutAsk*, make the shortcut after the icon lookup
static const UINT_PTR kEscTimer = 6;                // check Esc while in full screen
static const UINT_PTR kNoteTimer = 4;         // open the site of a clicked notification if its worker opened nothing
static const UINT_PTR kRelaunchTimer = 2;     // fallback if the engine does not report its exit

// Flags for the browser process: background services off, the fast GPU,
// GPU acceleration on for blocklisted cards.
static const wchar_t* kBrowserArgs =
    L"--no-first-run "
    L"--disable-background-networking "
    L"--disable-component-update "
    L"--disable-sync "
    L"--disable-extensions "
    L"--disable-default-apps "
    L"--autoplay-policy=no-user-gesture-required "
    L"--force_high_performance_gpu "
    L"--ignore-gpu-blocklist "
    L"--enable-features=OverlayScrollbar "
    L"--disable-features=Translate,msSmartScreenProtection,msEdgeShoppingUI,msWebOOUI,msImplicitSignin,ScrollbarAnimations";

static const int kHomeHotkey = 1;
static HWND g_hwnd = nullptr;
static ComPtr<ICoreWebView2Environment> g_env;
static ComPtr<ICoreWebView2Profile4> g_profile4;
// Push delivery: a hidden WebView with push.html. Made when a site subscribes
// or at the start when settings.json counts subscriptions.
static ComPtr<ICoreWebView2Controller> g_bgController;
static ComPtr<ICoreWebView2> g_bg;
static bool g_bgStarting = false, g_bgReady = false;
static std::vector<std::wstring> g_bgQueue;   // messages for push.html until it is ready
static std::wstring g_startPage;       // --page=<address> with --bookmark: the page of that site to open, from a click on its notification
static bool g_private = false;         // started on a bookmark that opens InPrivate: this window's pages keep nothing
static std::wstring g_startBookmark;   // --bookmark=<id> from a bookmark's shortcut: open its site instead of the home page
static bool g_startDone = false;       // the home page is told once, to count the visit
static ComPtr<ICoreWebView2Controller> g_controller;
static ComPtr<ICoreWebView2> g_webview;
static std::wstring g_cmdFlags;   // raw command line
static std::wstring g_savedFlags; // the saved launch flags, one per line
static std::wstring g_flags;      // what the engine got: saved flags + command line
static bool g_restarting = false;
static std::wstring g_dataDir;    // <exe dir>\data
static std::wstring g_thumbDir;   // <exe dir>\data\thumbs

// The bookmark being played. A missing cover or a remote screenshot is replaced
// by a frame of the running game after kCoverDelayMs. F9 takes one at once.
static std::wstring g_playId;
static std::set<std::wstring> g_noSiteFullscreen;   // bookmarks whose site may not take the whole screen
static std::set<std::wstring> g_runsHidden;         // bookmarks whose site goes on as on the screen while the window is minimized
static void PageVisibility();
static std::map<std::wstring, bool> g_trayFor;      // bookmarks with their own answer to "minimize to the tray"
static void SetTrayFor(const std::wstring& id, const std::wstring& v) { if (v == L"1" || v == L"0") g_trayFor[id] = v == L"1"; else g_trayFor.erase(id); }
static std::wstring g_playHost;   // host of the game's first page, the only one frames are taken on
static bool g_playNeedsCover = false;
static std::wstring g_playTheme;                  // from the site's manifest: the color of the window frame
static bool g_playNeedsApp = false;               // the manifest of this bookmark's site is not read yet
// Cover files are written by download threads and by frame capture.
// g_frameIds holds the ids that got a frame in this run.
static std::mutex g_coverLock;
static std::set<std::wstring> g_frameIds;
static std::vector<std::wstring> g_pendingReplies;   // download results that arrived while a game was open
static const wchar_t* kPendingFile = L"\\pending.json";       // fresh covers and manifests for the home page
static const UINT_PTR kCoverTimer = 1;
static const UINT kCoverDelayMs = 45000;

static bool g_fullscreen = false;
static WINDOWPLACEMENT g_savedPlacement = { sizeof(WINDOWPLACEMENT) };
static COLORREF g_bgColor = RGB(14, 19, 29);   // window fill until the page is drawn

// ---------- small helpers ----------

static std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

static std::wstring FromUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static std::wstring JsonStr(const std::wstring& s) {
    std::wstring o = L"\"";
    for (wchar_t c : s) {
        switch (c) {
        case L'"': o += L"\\\""; break;
        case L'\\': o += L"\\\\"; break;
        case L'\n': o += L"\\n"; break;
        case L'\r': o += L"\\r"; break;
        case L'\t': o += L"\\t"; break;
        default:
            if (c < 0x20) { wchar_t b[8]; swprintf_s(b, L"\\u%04x", c); o += b; }
            else o += c;
        }
    }
    return o + L"\"";
}

static bool ReadFileBytes(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart < (512ll << 20);
    if (ok) {
        out.resize((size_t)size.QuadPart);
        DWORD got = 0;
        ok = out.empty() || (ReadFile(h, out.data(), (DWORD)out.size(), &got, nullptr) && got == out.size());
    }
    CloseHandle(h);
    return ok;
}

// Write to a temp file, then replace.
static bool WriteFileAtomic(const std::wstring& path, const std::string& data) {
    static std::atomic<unsigned> count{0};
    std::wstring tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(++count) + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    bool ok = WriteFile(h, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size();
    CloseHandle(h);
    if (ok) ok = MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

// A picture name from the page must be a bare file name inside data\thumbs.
static bool SafeFileName(const std::wstring& n) {
    if (n.empty() || n.size() > 80 || n[0] == L'.') return false;
    for (wchar_t c : n)
        if (!(iswalnum(c) || c == L'.' || c == L'-' || c == L'_')) return false;
    return true;
}

static std::vector<std::wstring> ListThumbs() {
    std::vector<std::wstring> files;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_thumbDir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return files;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && SafeFileName(fd.cFileName)) files.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return files;
}

static void DeleteThumbsOf(const std::wstring& id) {
    for (auto& f : ListThumbs()) {
        size_t dot = f.rfind(L'.');
        if (dot != std::wstring::npos && f.compare(0, dot, id) == 0 && dot == id.size())
            DeleteFileW((g_thumbDir + L"\\" + f).c_str());
    }
}

static const wchar_t* MimeOf(const std::wstring& name) {
    const wchar_t* ext = PathFindExtensionW(name.c_str());
    if (!_wcsicmp(ext, L".png")) return L"image/png";
    if (!_wcsicmp(ext, L".webp")) return L"image/webp";
    if (!_wcsicmp(ext, L".gif")) return L"image/gif";
    if (!_wcsicmp(ext, L".avif")) return L"image/avif";
    return L"image/jpeg";
}

// ---------- network: page meta and pictures ----------

static bool HttpGet(const std::wstring& url, std::string& body, size_t maxBytes, DWORD timeoutMs, DWORD* status = nullptr) {
    body.clear();
    HINTERNET net = InternetOpenW(kUserAgent, INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!net) return false;
    InternetSetOptionW(net, INTERNET_OPTION_CONNECT_TIMEOUT, &timeoutMs, sizeof(timeoutMs));
    InternetSetOptionW(net, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeoutMs, sizeof(timeoutMs));
    InternetSetOptionW(net, INTERNET_OPTION_SEND_TIMEOUT, &timeoutMs, sizeof(timeoutMs));
    const wchar_t* headers = L"Accept: text/html,application/xhtml+xml,image/avif,image/webp,image/*,*/*;q=0.8\r\n"
                             L"Accept-Language: ru,en;q=0.8\r\n";
    HINTERNET req = InternetOpenUrlW(net, url.c_str(), headers, (DWORD)-1,
        INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_NO_COOKIES | INTERNET_FLAG_NO_UI, 0);
    bool ok = false;
    if (req) {
        DWORD code = 0, len = sizeof(code);
        HttpQueryInfoW(req, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &code, &len, nullptr);
        if (status) *status = code;
        char buf[16384];
        DWORD got = 0;
        while (InternetReadFile(req, buf, sizeof(buf), &got) && got) {
            body.append(buf, got);
            if (body.size() >= maxBytes) break;
        }
        ok = code >= 200 && code < 300 && !body.empty();
        InternetCloseHandle(req);
    }
    InternetCloseHandle(net);
    return ok;
}

// The Kitesurf playground takes 3 requests in 10 seconds from one address. Two go out in 10 seconds: the requests of all threads wait for their turn here,
// and a refused one (429, another launcher on the same address) is sent again.
static bool KiteGet(const std::wstring& url, std::string& body, size_t maxBytes, DWORD timeoutMs) {
    static std::mutex lock;
    static ULONGLONG sent[2]{};   // when the last two requests went out
    for (int attempt = 0; attempt < 6; attempt++) {
        for (;;) {
            ULONGLONG now = GetTickCount64(), wait = 0;
            {
                std::lock_guard<std::mutex> hold(lock);
                int oldest = 0;
                if (sent[1] < sent[0]) oldest = 1;
                if (!sent[oldest] || now - sent[oldest] >= 10000) { sent[oldest] = now; break; }
                wait = 10000 - (now - sent[oldest]);
            }
            Sleep((DWORD)wait + 50);
        }
        DWORD status = 0;
        bool ok = HttpGet(url, body, maxBytes, timeoutMs, &status);
        if (status != 429) return ok;
        Sleep(10000);
    }
    body.clear();
    return false;
}

static std::wstring PictureExt(const std::string& b) {
    auto at = [&](size_t i) { return i < b.size() ? (unsigned char)b[i] : 0; };
    if (at(0) == 0xFF && at(1) == 0xD8) return L".jpg";
    if (at(0) == 0x89 && at(1) == 'P' && at(2) == 'N' && at(3) == 'G') return L".png";
    if (b.compare(0, 4, "RIFF") == 0 && b.size() > 12 && b.compare(8, 4, "WEBP") == 0) return L".webp";
    if (b.compare(0, 4, "GIF8") == 0) return L".gif";
    if (b.size() > 12 && b.compare(4, 4, "ftyp") == 0 && (b.compare(8, 4, "avif") == 0 || b.compare(8, 4, "avis") == 0)) return L".avif";
    return L"";
}

static std::string Lower(std::string s) {
    for (auto& c : s) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    return s;
}

static std::string DecodeEntities(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { o += s[i]; continue; }
        size_t semi = s.find(';', i);
        if (semi == std::string::npos || semi - i > 10) { o += s[i]; continue; }
        std::string ent = s.substr(i + 1, semi - i - 1);
        unsigned long cp = 0;
        if (ent == "amp") cp = '&'; else if (ent == "lt") cp = '<'; else if (ent == "gt") cp = '>';
        else if (ent == "quot") cp = '"'; else if (ent == "apos") cp = '\''; else if (ent == "nbsp") cp = 0xA0;
        else if (ent.size() > 1 && ent[0] == '#') cp = (ent[1] == 'x' || ent[1] == 'X') ? strtoul(ent.c_str() + 2, nullptr, 16) : strtoul(ent.c_str() + 1, nullptr, 10);
        if (!cp) { o += s[i]; continue; }
        std::wstring w;
        if (cp >= 0x10000) { cp -= 0x10000; w += (wchar_t)(0xD800 + (cp >> 10)); w += (wchar_t)(0xDC00 + (cp & 0x3FF)); }
        else w += (wchar_t)cp;
        o += ToUtf8(w);
        i = semi;
    }
    return o;
}

// Attribute value from one tag ("<meta property="og:image" content="...">"), by lower-case name.
static std::string TagAttr(const std::string& tag, const std::string& lowTag, const char* name) {
    size_t pos = 0;
    std::string key = name;
    while ((pos = lowTag.find(key, pos)) != std::string::npos) {
        bool startOk = pos > 0 && (isspace((unsigned char)lowTag[pos - 1]) || lowTag[pos - 1] == '"' || lowTag[pos - 1] == '\'');
        size_t p = pos + key.size();
        while (p < lowTag.size() && isspace((unsigned char)lowTag[p])) ++p;
        if (!startOk || p >= lowTag.size() || lowTag[p] != '=') { pos += key.size(); continue; }
        ++p;
        while (p < lowTag.size() && isspace((unsigned char)lowTag[p])) ++p;
        if (p >= tag.size()) return {};
        char q = tag[p];
        size_t end;
        if (q == '"' || q == '\'') { ++p; end = tag.find(q, p); }
        else { end = tag.find_first_of(" \t\r\n>", p); }
        if (end == std::string::npos) end = tag.size();
        return DecodeEntities(tag.substr(p, end - p));
    }
    return {};
}

struct PageMeta { std::string title, image; };

static PageMeta ParseMeta(const std::string& html) {
    PageMeta m;
    std::string low = Lower(html);
    std::string ogTitle, twTitle, ogImage, twImage, linkImage;
    for (const char* tagName : { "<meta", "<link" }) {
        size_t pos = 0;
        while ((pos = low.find(tagName, pos)) != std::string::npos) {
            size_t end = low.find('>', pos);
            if (end == std::string::npos) break;
            std::string tag = html.substr(pos, end - pos), lt = low.substr(pos, end - pos);
            if (tagName[1] == 'm') {
                std::string key = Lower(TagAttr(tag, lt, "property"));
                if (key.empty()) key = Lower(TagAttr(tag, lt, "name"));
                if (key.empty()) key = Lower(TagAttr(tag, lt, "itemprop"));
                std::string content = TagAttr(tag, lt, "content");
                if (!content.empty()) {
                    if (key == "og:title" && ogTitle.empty()) ogTitle = content;
                    else if (key == "twitter:title" && twTitle.empty()) twTitle = content;
                    else if ((key == "og:image" || key == "og:image:url" || key == "og:image:secure_url") && ogImage.empty()) ogImage = content;
                    else if ((key == "twitter:image" || key == "twitter:image:src") && twImage.empty()) twImage = content;
                    else if (key == "image" && linkImage.empty()) linkImage = content;
                }
            } else if (Lower(TagAttr(tag, lt, "rel")) == "image_src" && linkImage.empty()) {
                linkImage = TagAttr(tag, lt, "href");
            }
            pos = end;
        }
    }
    m.image = !ogImage.empty() ? ogImage : !twImage.empty() ? twImage : linkImage;
    m.title = !ogTitle.empty() ? ogTitle : twTitle;
    if (m.title.empty()) {
        size_t a = low.find("<title"), b;
        if (a != std::string::npos && (a = low.find('>', a)) != std::string::npos && (b = low.find("</title", a)) != std::string::npos)
            m.title = DecodeEntities(html.substr(a + 1, b - a - 1));
    }
    // Collapse whitespace in the title.
    std::string t; bool sp = false;
    for (char c : m.title) {
        if (isspace((unsigned char)c)) { sp = !t.empty(); continue; }
        if (sp) t += ' ';
        sp = false; t += c;
    }
    m.title = t.size() > 120 ? t.substr(0, 120) : t;
    return m;
}

static std::wstring ResolveUrl(const std::wstring& base, const std::wstring& rel) {
    wchar_t out[INTERNET_MAX_URL_LENGTH];
    DWORD n = INTERNET_MAX_URL_LENGTH;
    if (SUCCEEDED(UrlCombineW(base.c_str(), rel.c_str(), out, &n, 0))) return out;
    return rel;
}

static void PostReply(const std::wstring& json) {
    auto* msg = new std::wstring(json);
    if (!PostMessageW(g_hwnd, WM_APP_REPLY, 0, (LPARAM)msg)) delete msg;
}

static bool EnsureSiteIcon(const std::wstring& pageUrl, const std::string* html, bool force);
static std::wstring AppInfoOf(const std::wstring& pageUrl, const std::string& html);

// Runs on a worker thread. mode is "auto" (meta, then screenshot), "meta" or "shot".
static void FetchThumb(std::wstring id, std::wstring mode, std::wstring url) {
    std::wstring title, src, file, error, app;
    std::string picture;
    // Cloudflare Kitesurf public playground, no account or token. A slow page gives HTTP 200 with a text body.
    std::wstring encoded;
    for (unsigned char c : ToUtf8(url)) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') encoded += (wchar_t)c;
        else { wchar_t b[4]; swprintf_s(b, L"%%%02X", c); encoded += b; }
    }

    if (mode != L"shot") {
        std::string html;
        if (HttpGet(url, html, 1u << 20, 20000)) {
            PageMeta m = ParseMeta(html);
            title = FromUtf8(m.title);
            EnsureSiteIcon(url, &html, mode != L"auto");   // a new bookmark gets the site's icon, a manual update gets a fresh one
            app = AppInfoOf(url, html);
            if (!app.empty() || !title.empty())   // send the name first, the picture may take long
                PostReply(L"{\"type\":\"app\",\"id\":" + JsonStr(id) + L",\"title\":" + JsonStr(title) + (app.empty() ? L"" : L",\"app\":" + app) + L"}");
            if (!m.image.empty()) {
                std::wstring imgUrl = ResolveUrl(url, FromUtf8(m.image));
                if (HttpGet(imgUrl, picture, 16u << 20, 30000) && !PictureExt(picture).empty()) src = L"meta";
                else { picture.clear(); error = L"meta image download failed"; }
            } else {
                error = L"no meta image";
            }
        } else {
            error = L"page did not open";
        }
        // No picture: ask the page as Kitesurf renders it.
        if (src.empty()) {
            std::string html;
            if (KiteGet(L"https://kitesurf.dev/html?url=" + encoded, html, 4u << 20, 60000) && html.compare(0, 9, "kitesurf:") != 0) {
                PageMeta m = ParseMeta(html);
                if (title.empty() && !m.title.empty()) {
                    title = FromUtf8(m.title);
                    PostReply(L"{\"type\":\"app\",\"id\":" + JsonStr(id) + L",\"title\":" + JsonStr(title) + L"}");
                }
                if (!m.image.empty()) {
                    std::wstring imgUrl = ResolveUrl(url, FromUtf8(m.image));
                    if (HttpGet(imgUrl, picture, 16u << 20, 30000) && !PictureExt(picture).empty()) { src = L"meta"; error.clear(); }
                    else { picture.clear(); error = L"meta image download failed"; }
                }
            }
        }
    }

    if (src.empty() && mode != L"meta") {
        std::string shot;
        if (KiteGet(L"https://kitesurf.dev/screenshot?url=" + encoded, shot, 16u << 20, 120000) && PictureExt(shot) == L".png") {
            picture.swap(shot);
            src = L"shot";
            error.clear();
        } else {
            error = shot.compare(0, 9, "kitesurf:") == 0 ? L"screenshot: site timed out" : L"screenshot failed";
        }
    }

    if (!src.empty()) {
        std::lock_guard<std::mutex> lock(g_coverLock);
        if (mode == L"auto" && g_frameIds.count(id)) {
            src.clear(); error = L"game frame kept";
        } else {
            file = id + PictureExt(picture);
            DeleteThumbsOf(id);
            if (!WriteFileAtomic(g_thumbDir + L"\\" + file, picture)) { src.clear(); file.clear(); error = L"file write failed"; }
        }
    }

    std::wstring json = L"{\"type\":\"thumb\",\"id\":" + JsonStr(id) + L",\"ok\":" + (src.empty() ? L"false" : L"true") +
        L",\"manual\":" + (mode == L"auto" ? L"false" : L"true") + L",\"title\":" + JsonStr(title);
    if (!app.empty()) json += L",\"app\":" + app;
    if (!src.empty()) json += L",\"src\":" + JsonStr(src) + L",\"file\":" + JsonStr(file);
    else json += L",\"error\":" + JsonStr(error);
    PostReply(json + L"}");
}

// ---------- window colors (title bar, border, caption buttons) ----------

// Start page palette (home.html :root), used before the page reports its own colors.
static const COLORREF kDarkBg = RGB(0x0e, 0x13, 0x1d), kDarkFg = RGB(0xe7, 0xeb, 0xf3);
static const COLORREF kLightBg = RGB(0xee, 0xf1, 0xf6), kLightFg = RGB(0x14, 0x1a, 0x26);

static bool SystemIsDark() {
    DWORD light = 1, size = sizeof(light);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size);
    return light == 0;
}

static void SetPageBackground(COLORREF c) {
    ComPtr<ICoreWebView2Controller2> c2;
    if (g_controller && SUCCEEDED(g_controller.As(&c2)))
        c2->put_DefaultBackgroundColor({ 255, GetRValue(c), GetGValue(c), GetBValue(c) });
}

static bool g_dark = true;
static COLORREF g_fgColor = RGB(231, 235, 243);
static void InvalidateCaption();
static COLORREF g_capBg = RGB(14, 19, 29), g_capFg = RGB(231, 235, 243);  // the title bar as it is now
// The frame takes the site's manifest theme_color while that site is open.
static void SetFrameColor(COLORREF c) {
    bool dark = GetRValue(c) * 299 + GetGValue(c) * 587 + GetBValue(c) * 114 < 150000;
    BOOL d = dark ? TRUE : FALSE;
    COLORREF text = dark ? RGB(255, 255, 255) : RGB(20, 26, 38);
    DwmSetWindowAttribute(g_hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &d, sizeof(d));
    DwmSetWindowAttribute(g_hwnd, 35 /* DWMWA_CAPTION_COLOR */, &c, sizeof(c));
    DwmSetWindowAttribute(g_hwnd, 34 /* DWMWA_BORDER_COLOR */, &c, sizeof(c));
    DwmSetWindowAttribute(g_hwnd, 36 /* DWMWA_TEXT_COLOR */, &text, sizeof(text));
    g_capBg = c; g_capFg = text;
    InvalidateCaption();
}
static void ApplyWindowColors(COLORREF bg, COLORREF fg, bool dark) {
    g_bgColor = bg;
    g_fgColor = fg;
    g_dark = dark;
    BOOL d = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(g_hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &d, sizeof(d));
    DwmSetWindowAttribute(g_hwnd, 35 /* DWMWA_CAPTION_COLOR */, &bg, sizeof(bg));
    DwmSetWindowAttribute(g_hwnd, 34 /* DWMWA_BORDER_COLOR */, &bg, sizeof(bg));
    DwmSetWindowAttribute(g_hwnd, 36 /* DWMWA_TEXT_COLOR */, &fg, sizeof(fg));
    SetPageBackground(bg);
    g_capBg = bg; g_capFg = fg;
    InvalidateCaption();
}

// ---- The "..." button in the title bar, left of Minimize, while a site is open ----
// Its menu copies the page address or opens it in the default browser.
static const UINT kMoreCopy = 40001, kMoreOpen = 40002, kMoreSettings = 40007, kSettingsClose = 40008, kMoreBookmark = 40011;
static COLORREF MenuColor(bool hot);
static void OpenSettings(const std::wstring& edit = L"");   // with a bookmark's id: that bookmark's settings
static void CloseSettings();
static void PlaceSettings();
static bool SettingsOpen();
static void ShowMain();
static bool OnHomePage();
static bool ThemeIsDark();
static std::wstring PageAddress() {   // address of the open site, "" on the home page
    LPWSTR raw = nullptr;
    if (!g_webview || FAILED(g_webview->get_Source(&raw)) || !raw) return L"";
    std::wstring url = raw;
    CoTaskMemFree(raw);
    return (url.rfind(L"http://", 0) == 0 || url.rfind(L"https://", 0) == 0) && !OnHomePage() ? url : L"";
}
// Copy a web address or open it in the default browser. Only http(s).
static void AddressCommand(bool copy, const std::wstring& url) {
    if (url.rfind(L"http://", 0) != 0 && url.rfind(L"https://", 0) != 0) return;
    if (!copy) { ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL); return; }
    if (!OpenClipboard(g_hwnd)) return;
    EmptyClipboard();
    size_t bytes = (url.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (mem) {
        memcpy(GlobalLock(mem), url.c_str(), bytes);
        GlobalUnlock(mem);
        if (!SetClipboardData(CF_UNICODETEXT, mem)) GlobalFree(mem);
    }
    CloseClipboard();
}
static void ShowTip(const wchar_t* text);
static void MoreCommand(UINT cmd) {
    if (cmd == kMoreOpen || cmd == kMoreCopy) AddressCommand(cmd == kMoreCopy, PageAddress());
    if (cmd == kMoreCopy && !PageAddress().empty()) ShowTip(L"Copied");
}
static void ShowMoreMenu(const RECT& button) {   // button: on the screen
    if (HMODULE ux = GetModuleHandleW(L"uxtheme.dll")) {   // menu in the launcher's theme (uxtheme ordinals for SetPreferredAppMode and FlushMenuThemes)
        auto mode = (int (WINAPI*)(int))GetProcAddress(ux, MAKEINTRESOURCEA(135));
        auto flush = (void (WINAPI*)())GetProcAddress(ux, MAKEINTRESOURCEA(136));
        if (mode && flush) { mode(ThemeIsDark() ? 2 : 3); flush(); }
    }
    HMENU menu = CreatePopupMenu();
    if (!PageAddress().empty()) {
        AppendMenuW(menu, MF_OWNERDRAW, kMoreCopy, L"Copy address");   // drawn by MenuDraw, the text is the item's data
        AppendMenuW(menu, MF_OWNERDRAW, kMoreOpen, L"Open in browser");
        AppendMenuW(menu, MF_OWNERDRAW | MF_SEPARATOR, 0, nullptr);
    }
    if (!g_playId.empty() && !PageAddress().empty()) AppendMenuW(menu, MF_OWNERDRAW, kMoreBookmark, L"Bookmark settings");
    AppendMenuW(menu, MF_OWNERDRAW, kMoreSettings, L"Settings");
    HBRUSH menuBack = CreateSolidBrush(MenuColor(false));
    MENUINFO info{ sizeof(info), MIM_BACKGROUND };
    info.hbrBack = menuBack;
    SetMenuInfo(menu, &info);
    SetForegroundWindow(g_hwnd);
    UINT cmd = (UINT)TrackPopupMenu(menu, TPM_RIGHTALIGN | TPM_TOPALIGN | TPM_RETURNCMD | TPM_NONOTIFY, button.right, button.bottom, 0, g_hwnd, nullptr);
    DestroyMenu(menu);
    DeleteObject(menuBack);
    if (cmd) PostMessageW(g_hwnd, WM_COMMAND, cmd, 0);
}

// ---- The title bar: Home, Back, Forward, Reload and, while a site is open, its icon, its title and the "..." button ----
// The window has no title bar of Windows above its client area: the top of the client area is the title bar, drawn here.
// Minimize, Maximize and Close stay the ones of Windows, as do the drag, the double click, the edges and the system menu.
static const UINT kNavFirst = 40003;   // + 0 Home, 1 Back, 2 Forward, 3 Reload
static const int kCapMore = 4;   // the "..." button, after the four on the left
static const int kCapUpdate = 5; // the button of a new version, before it
static const UINT kUpdateNow = 40014;
static std::wstring g_updateUrl; // the archive of a newer release, "" while there is none
static bool g_updating = false;
static std::wstring g_updateVer; // its version
static bool ThemeIsDark();
// The hint of the update button: a tooltip of Windows over its place in the title bar.
static void UpdateHint(const RECT& button, const std::wstring& text) {
    static HWND tip = nullptr;
    static std::wstring shown;
    static RECT at{};
    static bool dark = false;
    if (!tip) {
        if (text.empty()) return;
        tip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, 0, 0, 0, 0, g_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (!tip) return;
        TOOLINFOW add{ sizeof(add), TTF_SUBCLASS, g_hwnd, 1 };
        add.lpszText = (LPWSTR)L"";
        SendMessageW(tip, TTM_ADDTOOLW, 0, (LPARAM)&add);
        dark = !ThemeIsDark();
    }
    TOOLINFOW t{ sizeof(t), TTF_SUBCLASS, g_hwnd, 1 };
    if (dark != ThemeIsDark()) { dark = !dark; SetWindowTheme(tip, dark ? L"DarkMode_Explorer" : L"Explorer", nullptr); }
    if (!EqualRect(&at, &button)) { at = button; t.rect = button; SendMessageW(tip, TTM_NEWTOOLRECTW, 0, (LPARAM)&t); }
    if (shown != text) { shown = text; t.lpszText = shown.data(); SendMessageW(tip, TTM_UPDATETIPTEXTW, 0, (LPARAM)&t); }
}
static bool g_updateDone = false;   // another window of this launcher put the new files in place: the button only restarts this one
static int g_navHot = -1, g_navDown = -1;
static bool g_capActive = true;
static Gdiplus::Bitmap* g_navIcon = nullptr;   // the site's icon (data\siteicons), else the launcher's
static ComPtr<IStream> g_navIconData;
static void StartGdiplus();
static void TrayIconChanged();
static void WindowIconChanged();
static void VolumeFade();
static std::wstring SiteIconOf(const std::wstring& url);
static void SetFullscreen(bool on);
static int NavDp(int v) { return MulDiv(v, (int)GetDpiForWindow(g_hwnd), 96); }
static int NavButton() { return NavDp(38); }
static bool NavCan(int i) {
    BOOL can = TRUE;
    if (!g_webview) return false;
    if (i == 0) return !PageAddress().empty();
    if (i == 1) g_webview->get_CanGoBack(&can);
    if (i == 2) g_webview->get_CanGoForward(&can);
    return can != FALSE;
}
static void NavCommand(int i) {
    if (!g_webview || g_restarting || !NavCan(i)) return;
    if (i == 0) { SetFullscreen(false); g_webview->Navigate(kHomeUrl); }
    else if (i == 1) g_webview->GoBack();
    else if (i == 2) g_webview->GoForward();
    else if (i == 3) g_webview->Reload();
}
static void LoadNavIcon() {
    delete g_navIcon; g_navIcon = nullptr; g_navIconData.Reset();
    std::wstring file = SiteIconOf(PageAddress());
    std::string bytes;
    if (!file.empty() && ReadFileBytes(file, bytes) && !bytes.empty()) {
        StartGdiplus();
        g_navIconData.Attach(SHCreateMemStream((const BYTE*)bytes.data(), (UINT)bytes.size()));
        Gdiplus::Bitmap* bmp = g_navIconData ? Gdiplus::Bitmap::FromStream(g_navIconData.Get()) : nullptr;
        if (bmp && bmp->GetLastStatus() == Gdiplus::Ok && bmp->GetWidth() > 0) g_navIcon = bmp;
        else { delete bmp; g_navIconData.Reset(); }
    }
    TrayIconChanged();
    WindowIconChanged();
    VolumeFade();
    InvalidateCaption();
}
static COLORREF NavMix(COLORREF a, COLORREF b, int share) {   // share: percent of b
    auto m = [share](int x, int y) { return (x * (100 - share) + y * share) / 100; };
    return RGB(m(GetRValue(a), GetRValue(b)), m(GetGValue(a), GetGValue(b)), m(GetBValue(a), GetBValue(b)));
}
// Icons: SVG path data for a 24 x 24 box (commands M L H V C Z, absolute), drawn as lines.
static const char kIconWindow[] = "M 5 4 H 19 C 20.1 4 21 4.9 21 6 V 18 C 21 19.1 20.1 20 19 20 H 5 C 3.9 20 3 19.1 3 18 V 6 C 3 4.9 3.9 4 5 4 Z M 3 9 H 21";
static const char kIconBrowse[] = "M 14 4 H 20 V 10 M 20 4 L 11 13 M 18 14 V 18 C 18 19.1 17.1 20 16 20 H 6 C 4.9 20 4 19.1 4 18 V 8 C 4 6.9 4.9 6 6 6 H 10";
static const char kIconCopy[] = "M 10 8 H 18 C 19.1 8 20 8.9 20 10 V 18 C 20 19.1 19.1 20 18 20 H 10 C 8.9 20 8 19.1 8 18 V 10 C 8 8.9 8.9 8 10 8 Z M 16 8 V 6 C 16 4.9 15.1 4 14 4 H 6 C 4.9 4 4 4.9 4 6 V 14 C 4 15.1 4.9 16 6 16 H 8";
static const char kIconSettings[] = "M 4 7 H 10 M 14 7 H 20 M 4 17 H 8 M 12 17 H 20 M 10 7 C 10 5.9 10.9 5 12 5 C 13.1 5 14 5.9 14 7 C 14 8.1 13.1 9 12 9 C 10.9 9 10 8.1 10 7 Z M 8 17 C 8 15.9 8.9 15 10 15 C 11.1 15 12 15.9 12 17 C 12 18.1 11.1 19 10 19 C 8.9 19 8 18.1 8 17 Z";
static const char kIconBookmark[] = "M 7 4 H 17 C 17.6 4 18 4.4 18 5 V 20 L 12 16 L 6 20 V 5 C 6 4.4 6.4 4 7 4 Z";
static const char kIconExit[] = "M 10 4 H 6 C 4.9 4 4 4.9 4 6 V 18 C 4 19.1 4.9 20 6 20 H 10 M 15 8 L 19 12 L 15 16 M 19 12 H 9";
static const char kIconHome[] = "M 4 11 L 12 4 L 20 11 V 19 C 20 19.6 19.6 20 19 20 H 15 V 14 H 9 V 20 H 5 C 4.4 20 4 19.6 4 19 Z";
static const char kIconBack[] = "M 19 12 H 5 M 11 6 L 5 12 L 11 18";
static const char kIconForward[] = "M 5 12 H 19 M 13 6 L 19 12 L 13 18";
static const char kIconReload[] = "M 20 12 C 20 15.82 17.3 19.1 13.56 19.85 C 9.82 20.59 6.07 18.59 4.61 15.06 C 3.15 11.54 4.38 7.47 7.56 5.35 C 10.73 3.23 14.96 3.64 17.66 6.34 L 19.5 8.5 M 19.5 4 V 8.5 H 15";
static const char kIconDots[] = "M 4.3 12 C 4.3 11.61 4.61 11.3 5 11.3 C 5.39 11.3 5.7 11.61 5.7 12 C 5.7 12.39 5.39 12.7 5 12.7 C 4.61 12.7 4.3 12.39 4.3 12 Z M 11.3 12 C 11.3 11.61 11.61 11.3 12 11.3 C 12.39 11.3 12.7 11.61 12.7 12 C 12.7 12.39 12.39 12.7 12 12.7 C 11.61 12.7 11.3 12.39 11.3 12 Z M 18.3 12 C 18.3 11.61 18.61 11.3 19 11.3 C 19.39 11.3 19.7 11.61 19.7 12 C 19.7 12.39 19.39 12.7 19 12.7 C 18.61 12.7 18.3 12.39 18.3 12 Z";
static const char kIconSound[] = "M 3 9.5 H 6.5 L 11 6 V 18 L 6.5 14.5 H 3 Z M 14.18 8.82 C 15.03 9.66 15.5 10.81 15.5 12 C 15.5 13.19 15.03 14.34 14.18 15.18 M 17.01 5.99 C 18.6 7.58 19.5 9.75 19.5 12 C 19.5 14.25 18.6 16.42 17.01 18.01";
static const char kIconMute[] = "M 3 9.5 H 6.5 L 11 6 V 18 L 6.5 14.5 H 3 Z M 15 9.5 L 20 14.5 M 20 9.5 L 15 14.5";
static const char kIconUpdate[] = "M 12 4 V 15 M 7 10 L 12 15 L 17 10 M 5 20 H 19";
static void DrawSvg(HDC dc, const char* d, float x, float y, float size, COLORREF color, float stroke = 1.6f) {
    StartGdiplus();
    Gdiplus::GraphicsPath path;
    float cx = 0, cy = 0, v[6]{};
    char cmd = 0;
    for (const char* p = d; *p;) {
        if (*p == ' ') { p++; continue; }
        if (*p >= 'A' && *p <= 'Z') {
            cmd = *p++;
            if (cmd == 'Z') path.CloseFigure();
            continue;
        }
        int need = cmd == 'C' ? 6 : cmd == 'H' || cmd == 'V' ? 1 : cmd == 'M' || cmd == 'L' ? 2 : 0;
        if (!need) return;
        for (int i = 0; i < need; i++) { char* end = nullptr; v[i] = strtof(p, &end); if (end == p) return; p = end; }
        if (cmd == 'M') { path.StartFigure(); cx = v[0]; cy = v[1]; cmd = 'L'; continue; }
        float nx = cmd == 'V' ? cx : cmd == 'C' ? v[4] : v[0], ny = cmd == 'H' ? cy : cmd == 'V' ? v[0] : cmd == 'C' ? v[5] : v[1];
        if (cmd == 'C') path.AddBezier(cx, cy, v[0], v[1], v[2], v[3], nx, ny); else path.AddLine(cx, cy, nx, ny);
        cx = nx; cy = ny;
    }
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.TranslateTransform(x, y);
    g.ScaleTransform(size / 24, size / 24);
    Gdiplus::Pen pen(Gdiplus::Color(255, GetRValue(color), GetGValue(color), GetBValue(color)), stroke);
    pen.SetStartCap(Gdiplus::LineCapRound); pen.SetEndCap(Gdiplus::LineCapRound); pen.SetLineJoin(Gdiplus::LineJoinRound);
    g.DrawPath(&pen, &path);
}
static bool HasCaption(HWND hwnd) { return hwnd && (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CAPTION) == WS_CAPTION && !IsIconic(hwnd); }
static RECT FrameSizes(HWND hwnd) {   // what Windows puts around the client area of such a window: -left, -top, right, bottom
    RECT r{};
    AdjustWindowRectExForDpi(&r, WS_OVERLAPPEDWINDOW, FALSE, 0, GetDpiForWindow(hwnd));
    return r;
}
static int CaptionH() {   // height of the title bar, 0 in full screen
    if (!HasCaption(g_hwnd)) return 0;
    RECT r = FrameSizes(g_hwnd);
    return -r.top;   // of a maximized window the top edge of it is off the screen
}
// ---- Sound of the open site: a speaker in the title bar, there while the site plays sound or is muted ----
// A click on it mutes the page of this window only, as Ctrl+M in the page does. The engine has no volume of a page.
static const int kCapVolume = 6;
static const UINT_PTR kVolFadeTimer = 21;
static bool g_volPlaying = false;   // the site plays sound now
static bool g_volMuted = false;     // this window's page is muted
static int g_volAlpha = 0;          // 0 hidden .. 255 shown
static bool VolumeWanted();
static void VolumeFade() { if (g_hwnd) SetTimer(g_hwnd, kVolFadeTimer, 15, nullptr); }   // towards shown or hidden, see WM_TIMER
static void PageMuteRead() {
    ComPtr<ICoreWebView2_8> v8;
    BOOL muted = FALSE;
    if (g_webview && SUCCEEDED(g_webview.As(&v8))) v8->get_IsMuted(&muted);
    g_volMuted = muted != FALSE;
    VolumeFade();
    InvalidateCaption();
}
static void PageMuteToggle() {
    ComPtr<ICoreWebView2_8> v8;
    BOOL muted = FALSE;
    if (g_webview && SUCCEEDED(g_webview.As(&v8)) && SUCCEEDED(v8->get_IsMuted(&muted))) v8->put_IsMuted(!muted);
    PageMuteRead();
}

struct Caption { int h, width, navLeft, navTop, sysLeft, sysTop, sysBottom, moreLeft, updLeft, volLeft, volRight, nav, down; bool site; };   // in the client area. nav: how many of the left buttons fit. volLeft = volRight: no slider
static bool CaptionLayout(Caption& c) {
    c = {};
    c.h = CaptionH();
    RECT cl, w{}, b{};
    if (c.h <= 0 || !GetClientRect(g_hwnd, &cl) || !GetWindowRect(g_hwnd, &w)) return false;
    c.width = cl.right;
    RECT f = w;
    POINT o{ 0, 0 };
    ClientToScreen(g_hwnd, &o);
    bool zoomed = IsZoomed(g_hwnd) != FALSE;
    bool got = SUCCEEDED(DwmGetWindowAttribute(g_hwnd, 5 /* DWMWA_CAPTION_BUTTON_BOUNDS */, &b, sizeof(b))) && b.right > b.left;
    DwmGetWindowAttribute(g_hwnd, 9 /* DWMWA_EXTENDED_FRAME_BOUNDS */, &f, sizeof(f));
    c.sysLeft = got ? w.left + b.left - o.x : cl.right - NavDp(138);
    c.sysTop = zoomed ? min((LONG)c.h, FrameSizes(g_hwnd).bottom) : got ? max(0L, w.top + b.top - o.y) : 0;
    c.sysBottom = got && !zoomed ? min((LONG)c.h, w.top + b.bottom - o.y) : c.h;
    c.site = !PageAddress().empty();
    c.moreLeft = c.sysLeft - (got ? (b.right - b.left) / 3 : NavDp(46));   // the "..." button is always there
    c.navLeft = zoomed ? 0 : max(0L, f.left + NavDp(8) - o.x);   // round corner when not maximized
    c.navTop = c.sysTop + (zoomed ? 0 : 1);
    c.updLeft = c.moreLeft - (g_updateUrl.empty() ? 0 : c.sysLeft - c.moreLeft);
    c.nav = max(0, min(4, (c.updLeft - c.navLeft) / NavButton()));
    c.down = zoomed ? 0 : 1;   // the top row is the frame: what is drawn goes a pixel down, to the middle of the rest
    c.volLeft = c.volRight = c.updLeft;
    if (g_volAlpha > 0 && c.nav == 4) {   // left out when the window is too narrow for it
        int left = c.navLeft + 4 * NavButton() + NavDp(c.site ? 8 + 16 + 8 + 64 : 8), w = c.sysLeft - c.moreLeft;
        if (c.updLeft - w >= left) { c.volRight = c.updLeft; c.volLeft = c.updLeft - w; }
    }
    return true;
}
static bool VolumeWanted() { return (g_volPlaying || g_volMuted) && !PageAddress().empty(); }
static int CaptionAt(int x, int y) {   // which button of the title bar is at this point of the client area, -1: none
    Caption c;
    if (!CaptionLayout(c) || y < 0 || y >= c.h) return -1;
    if (x >= c.volLeft && x < c.volRight && y >= c.sysTop && y < c.sysBottom && g_volAlpha > 100) return kCapVolume;
    if (x >= c.updLeft && x < c.moreLeft && y >= c.sysTop && y < c.sysBottom) return kCapUpdate;
    if (x >= c.moreLeft && x < c.sysLeft && y >= c.sysTop && y < c.sysBottom) return kCapMore;
    if (x >= c.navLeft && x < c.navLeft + NavButton() * c.nav && y >= c.navTop && y < c.sysBottom) return (x - c.navLeft) / NavButton();
    return -1;
}
static void InvalidateCaption() {
    RECT r;
    if (!g_hwnd || !GetClientRect(g_hwnd, &r)) return;
    r.bottom = CaptionH();
    if (r.bottom > 0) InvalidateRect(g_hwnd, &r, FALSE);
}
static void PaintCaption(HDC wdc) {
    Caption c;
    if (!CaptionLayout(c)) return;
    static bool ready = SUCCEEDED(BufferedPaintInit());
    RECT all{ 0, 0, c.width, c.h }, own{ 0, c.navTop - c.sysTop, c.sysLeft, c.h };   // right of "own" the buttons of Windows show through, above it the edge of the frame
    BP_PAINTPARAMS params{ sizeof(params), BPPF_ERASE };
    HDC dc = nullptr;
    HPAINTBUFFER buffer = ready ? BeginBufferedPaint(wdc, &all, BPBF_TOPDOWNDIB, &params, &dc) : nullptr;
    if (!buffer) return;
    COLORREF fg = g_capActive ? g_capFg : NavMix(g_capFg, g_capBg, 45);
    HBRUSH brush = CreateSolidBrush(g_capBg);
    FillRect(dc, &own, brush);
    DeleteObject(brush);
    SetBkMode(dc, TRANSPARENT);
    int dpi = (int)GetDpiForWindow(g_hwnd), bw = NavButton();
    HGDIOBJ oldFont = GetCurrentObject(dc, OBJ_FONT);
    static const char* kNavIcon[4] = { kIconHome, kIconBack, kIconForward, kIconReload };
    float side = (float)NavDp(16);
    for (int i = 0; i < c.nav; i++) {
        RECT b{ c.navLeft + i * bw, c.navTop, c.navLeft + (i + 1) * bw, c.sysBottom };
        bool can = NavCan(i);
        if (can && (i == g_navHot || i == g_navDown)) {
            HBRUSH hot = CreateSolidBrush(NavMix(g_capBg, g_capFg, i == g_navDown ? 20 : 12));
            FillRect(dc, &b, hot);
            DeleteObject(hot);
        }
        OffsetRect(&b, 0, c.down);
        DrawSvg(dc, kNavIcon[i], (b.left + b.right - side) / 2, (b.top + b.bottom - side) / 2, side, can ? fg : NavMix(g_capFg, g_capBg, 70));
    }
    {
        RECT m{ c.moreLeft, c.sysTop, c.sysLeft, c.sysBottom };
        if (g_navHot == kCapMore || g_navDown == kCapMore) {
            HBRUSH hot = CreateSolidBrush(NavMix(g_capBg, g_capFg, 12));
            FillRect(dc, &m, hot);
            DeleteObject(hot);
        }
        OffsetRect(&m, 0, c.down);
        DrawSvg(dc, kIconDots, (m.left + m.right - side) / 2, (m.top + m.bottom - side) / 2, side, g_capFg);
        if (c.volRight > c.volLeft) {
            int share = g_volAlpha * 100 / 255;   // fading: from the bar's own color to the full one
            RECT v{ c.volLeft, c.sysTop, c.volRight, c.sysBottom };
            if (g_navHot == kCapVolume) {
                HBRUSH hot = CreateSolidBrush(NavMix(g_capBg, g_capFg, 12 * share / 100));
                FillRect(dc, &v, hot);
                DeleteObject(hot);
            }
            OffsetRect(&v, 0, c.down);
            DrawSvg(dc, g_volMuted ? kIconMute : kIconSound, (v.left + v.right - side) / 2, (v.top + v.bottom - side) / 2, side, NavMix(g_capBg, g_capFg, share));
        }
        UpdateHint(RECT{ c.updLeft, c.sysTop, c.moreLeft, c.sysBottom },
                   c.updLeft >= c.moreLeft ? L"" : g_updateDone || g_updateVer.empty() ? L"Restart to update" : L"Update to " + g_updateVer);
        if (c.updLeft < c.moreLeft) {   // a green button with a white arrow: seen on a title bar of any color
            int w = NavDp(28), h = NavDp(22), x = (c.updLeft + c.moreLeft - w) / 2, y = (c.sysTop + c.sysBottom - h) / 2 + c.down;
            RECT pill{ x, y, x + w, y + h };
            COLORREF green = g_updating ? NavMix(RGB(46, 160, 67), g_capBg, 55) : g_navHot == kCapUpdate || g_navDown == kCapUpdate ? RGB(63, 185, 80) : RGB(46, 160, 67);
            HBRUSH fill = CreateSolidBrush(green);
            HPEN edge = CreatePen(PS_SOLID, 1, green);
            HGDIOBJ oldBrush = SelectObject(dc, fill), oldPen = SelectObject(dc, edge);
            RoundRect(dc, pill.left, pill.top, pill.right, pill.bottom, NavDp(8), NavDp(8));
            SelectObject(dc, oldBrush); SelectObject(dc, oldPen);
            DeleteObject(fill); DeleteObject(edge);
            DrawSvg(dc, kIconUpdate, x + (w - side) / 2, y + (h - side) / 2, side, RGB(255, 255, 255), 2.8f);
        }
    }
    if (c.site) {
        int side = NavDp(16), ix = c.navLeft + 4 * bw + NavDp(8), iy = c.navTop + c.down + (c.sysBottom - c.navTop - side) / 2;
        if (ix + side + NavDp(8) > c.volLeft) {   // no room for the icon
        } else if (g_navIcon) {
            Gdiplus::Graphics g(dc);
            g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
            g.DrawImage(g_navIcon, ix, iy, side, side);
        } else {
            DrawIconEx(dc, ix, iy, (HICON)GetClassLongPtrW(g_hwnd, GCLP_HICONSM), side, side, 0, nullptr, DI_NORMAL);
        }
        NONCLIENTMETRICSW ncm{ sizeof(ncm) };
        HFONT caption = SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, dpi) ? CreateFontIndirectW(&ncm.lfCaptionFont) : nullptr;
        wchar_t title[512]{};
        GetWindowTextW(g_hwnd, title, 512);
        RECT t{ ix + side + NavDp(8), c.navTop + c.down, c.volLeft - NavDp(8), c.sysBottom + c.down };
        SetTextColor(dc, fg);
        if (caption && t.right > t.left) {
            SelectObject(dc, caption);
            DrawTextW(dc, title, -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        }
        SelectObject(dc, oldFont);
        if (caption) DeleteObject(caption);
    }
    SelectObject(dc, oldFont);
    BufferedPaintSetAlpha(buffer, &own, 255);
    EndBufferedPaint(buffer, TRUE);
}
// Where the mouse is on the title bar, for Windows (WM_NCHITTEST). "inside" is what Windows itself says about the point.
static LRESULT CaptionHit(HWND hwnd, LRESULT inside, LPARAM lp) {
    if (inside != HTCLIENT || !HasCaption(hwnd)) return inside;
    POINT p{ (short)LOWORD(lp), (short)HIWORD(lp) };
    ScreenToClient(hwnd, &p);
    RECT cl;
    GetClientRect(hwnd, &cl);
    if (p.y < 0 || p.y >= CaptionH()) return HTCLIENT;
    if (CaptionAt(p.x, p.y) >= 0) return HTCLIENT;
    int edge = FrameSizes(hwnd).bottom;
    if (!IsZoomed(hwnd) && p.y < edge) return p.x < edge * 2 ? HTTOPLEFT : p.x >= cl.right - edge * 2 ? HTTOPRIGHT : HTTOP;
    return HTCAPTION;
}
static void CaptionMouse(HWND hwnd, UINT msg, int x, int y) {
    if (msg == WM_MOUSEMOVE) {
        int hot = CaptionAt(x, y);
        if (hot == g_navHot) return;
        g_navHot = hot;
        TRACKMOUSEEVENT t{ sizeof(t), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&t);
    } else if (msg == WM_MOUSELEAVE) {
        if (g_navHot < 0) return;
        g_navHot = -1;
    } else if (msg == WM_LBUTTONDOWN) {
        int i = CaptionAt(x, y);
        if (i < 0) return;
        if (i == kCapVolume) { PageMuteToggle(); return; }
        g_navDown = i;
        SetCapture(hwnd);
    } else if (msg == WM_LBUTTONUP) {
        int down = g_navDown;
        if (down < 0) return;
        g_navDown = -1;
        if (GetCapture() == hwnd) ReleaseCapture();
        InvalidateCaption();
        if (CaptionAt(x, y) != down) return;
        if (down == kCapUpdate) { PostMessageW(hwnd, WM_COMMAND, kUpdateNow, 0); return; }
        if (down < kCapMore) { PostMessageW(hwnd, WM_COMMAND, kNavFirst + down, 0); return; }
        Caption c;
        if (!CaptionLayout(c)) return;
        RECT m{ c.moreLeft, c.sysTop, c.sysLeft, c.sysBottom };
        MapWindowPoints(hwnd, nullptr, (POINT*)&m, 2);
        g_navHot = kCapMore;
        ShowMoreMenu(m);
        g_navHot = -1;
    } else if (msg == WM_CAPTURECHANGED) {
        if (g_navDown < 0) return;
        g_navDown = -1;
    }
    InvalidateCaption();
}

// Owner-drawn menu of the "..." button, in the launcher's colors.
static COLORREF MenuColor(bool hot) { return NavMix(g_bgColor, g_fgColor, hot ? 16 : 7); }
static HFONT MenuFont() {
    NONCLIENTMETRICSW ncm{ sizeof(ncm) };
    return SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, GetDpiForWindow(g_hwnd)) ? CreateFontIndirectW(&ncm.lfMenuFont) : nullptr;
}
static const char* MenuIcon(UINT id);
static bool MenuMeasure(MEASUREITEMSTRUCT* m) {
    if (!m || m->CtlType != ODT_MENU) return false;
    const wchar_t* text = (const wchar_t*)m->itemData;
    if (!text) { m->itemWidth = 0; m->itemHeight = NavDp(9); return true; }   // the line between the groups
    HDC dc = GetDC(g_hwnd);
    HFONT font = MenuFont();
    HGDIOBJ old = SelectObject(dc, font ? (HGDIOBJ)font : GetStockObject(DEFAULT_GUI_FONT));
    SIZE s{};
    GetTextExtentPoint32W(dc, text, lstrlenW(text), &s);
    SelectObject(dc, old);
    if (font) DeleteObject(font);
    ReleaseDC(g_hwnd, dc);
    m->itemWidth = s.cx + NavDp(78);
    m->itemHeight = NavDp(38);
    return true;
}
static bool MenuDraw(DRAWITEMSTRUCT* d) {
    if (!d || d->CtlType != ODT_MENU) return false;
    const wchar_t* text = (const wchar_t*)d->itemData;
    HBRUSH back = CreateSolidBrush(MenuColor(text && (d->itemState & ODS_SELECTED)));
    FillRect(d->hDC, &d->rcItem, back);
    DeleteObject(back);
    if (!text) {
        RECT line = d->rcItem;
        line.top = (line.top + line.bottom) / 2; line.bottom = line.top + 1;
        HBRUSH b = CreateSolidBrush(NavMix(g_bgColor, g_fgColor, 22));
        FillRect(d->hDC, &line, b);
        DeleteObject(b);
        return true;
    }
    HFONT font = MenuFont();
    HGDIOBJ old = SelectObject(d->hDC, font ? (HGDIOBJ)font : GetStockObject(DEFAULT_GUI_FONT));
    SetBkMode(d->hDC, TRANSPARENT);
    SetTextColor(d->hDC, g_fgColor);
    RECT t = d->rcItem;
    float side = (float)NavDp(16);
    if (const char* icon = MenuIcon(d->itemID)) DrawSvg(d->hDC, icon, (float)t.left + NavDp(16), (t.top + t.bottom - side) / 2, side, NavMix(g_fgColor, g_bgColor, 30));
    t.left += NavDp(44);
    DrawTextW(d->hDC, text, -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(d->hDC, old);
    if (font) DeleteObject(font);
    return true;
}
// ---- A short tip over the open site ("Copied") ----
static const wchar_t kTipClass[] = L"WASDLauncherTip";
static HWND g_tip = nullptr;
static LRESULT CALLBACK TipProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT r;
        GetClientRect(hwnd, &r);
        HBRUSH back = CreateSolidBrush(g_fgColor);
        FillRect(dc, &r, back);
        DeleteObject(back);
        wchar_t text[64]{};
        GetWindowTextW(hwnd, text, 64);
        HFONT font = MenuFont();
        HGDIOBJ old = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, g_bgColor);
        DrawTextW(dc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, old);
        DeleteObject(font);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER: DestroyWindow(hwnd); return 0;
    case WM_DESTROY: if (g_tip == hwnd) g_tip = nullptr; return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void ShowTip(const wchar_t* text) {
    static bool made = false;
    if (!made) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = TipProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kTipClass;
        made = RegisterClassW(&wc) != 0;
    }
    if (g_tip) DestroyWindow(g_tip);
    RECT c;
    POINT at{ 0, 0 };
    if (!GetClientRect(g_hwnd, &c) || !ClientToScreen(g_hwnd, &at)) return;
    SIZE size{};
    HDC dc = GetDC(g_hwnd);
    HFONT font = MenuFont();
    HGDIOBJ old = SelectObject(dc, font);
    GetTextExtentPoint32W(dc, text, (int)wcslen(text), &size);
    SelectObject(dc, old);
    DeleteObject(font);
    ReleaseDC(g_hwnd, dc);
    int w = size.cx + NavDp(36), h = size.cy + NavDp(22);
    g_tip = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kTipClass, text, WS_POPUP,
        at.x + (c.right - w) / 2, at.y + c.bottom - NavDp(64) - h, w, h, g_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_tip) return;
    int round = 2;   // DWMWCP_ROUND
    DwmSetWindowAttribute(g_tip, 33, &round, sizeof(round));
    ShowWindow(g_tip, SW_SHOWNOACTIVATE);
    SetTimer(g_tip, 1, 1800, nullptr);
}
// The window or the page changed: the title bar follows.
static void CaptionChanged() {
    if (!g_hwnd) return;
    if (SettingsOpen() && (g_fullscreen || PageAddress().empty())) CloseSettings();   // settings over a site close with the site
    MARGINS frame{ 0, 0, CaptionH(), 0 };   // Windows draws its buttons in this part of the client area
    DwmExtendFrameIntoClientArea(g_hwnd, &frame);
    InvalidateCaption();
}

static bool ParseHexColor(std::wstring s, COLORREF& out) {
    while (!s.empty() && iswspace(s.front())) s.erase(0, 1);
    while (!s.empty() && iswspace(s.back())) s.pop_back();
    if (s.size() != 7 || s[0] != L'#') return false;
    wchar_t* end = nullptr;
    unsigned long v = wcstoul(s.c_str() + 1, &end, 16);
    if (*end) return false;
    out = RGB((v >> 16) & 0xFF, (v >> 8) & 0xFF, v & 0xFF);
    return true;
}

// Window size and position are kept in data\window.bin (the normal size, also when closed in full screen).
static std::wstring g_sizeId;   // the bookmark whose own size the window has now
static RECT g_homeRect{};       // where the window was before it
extern bool g_homeMax;
static void SaveWindowPlace() {
    WINDOWPLACEMENT wp = { sizeof(wp) };
    if (g_fullscreen) wp = g_savedPlacement;
    else if (!GetWindowPlacement(g_hwnd, &wp)) return;
    if (!g_sizeId.empty()) { wp.rcNormalPosition = g_homeRect; wp.showCmd = g_homeMax ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL; }
    WriteFileAtomic(g_dataDir + L"\\window.bin", std::string((const char*)&wp, sizeof(wp)));
}

// ---------- restart with new flags ----------

// The new copy starts after the engine's browser process exits and unlocks the profile.
static void CloseBackground();
static void BeginRestart() {
    if (g_restarting || !g_env) return;
    g_restarting = true;
    SaveWindowPlace();
    ComPtr<ICoreWebView2Environment5> e5;
    if (SUCCEEDED(g_env.As(&e5)))
        e5->add_BrowserProcessExited(
            Callback<ICoreWebView2BrowserProcessExitedEventHandler>(
                [](ICoreWebView2Environment*, ICoreWebView2BrowserProcessExitedEventArgs*) -> HRESULT {
                    PostMessageW(g_hwnd, WM_APP_RELAUNCH, 0, 0);
                    return S_OK;
                }).Get(), nullptr);
    SetTimer(g_hwnd, kRelaunchTimer, 8000, nullptr);
    ShowWindow(g_hwnd, SW_HIDE);
    CloseSettings();
    CloseBackground();
    g_profile4.Reset();
    if (g_controller) g_controller->Close();
    g_webview.Reset();
    g_controller.Reset();
}

static bool g_byLink = false;   // started by a wasd: link, its command line is not reused
static void Relaunch() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = g_byLink ? L"\"" + std::wstring(exe) + L"\"" : std::wstring(GetCommandLineW());   // same command line, flags stay
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

// ---------- messages from the home page ----------

static void CloseAllToasts();
static void ClearNotes();
static void OpenNote(long long id);
static void NotesSeen();
static void DismissNote(long long id);
static void AskShortcut(const std::wstring& where, const std::wstring& id, const std::wstring& file, const std::wstring& url, const std::wstring& title);
static void ForgetBookmark(const std::wstring& id, const std::wstring& url, bool site);
static void ForgetSiteApp(const std::wstring& url);
static void SetNotify(const std::wstring& how);
static void HandleSubs(const std::vector<std::wstring>& p);
// ---- The launcher's own files in data ----
// settings.json, notifications.json, shortcuts.json, pending.json and remembered.json. A launcher window changes one
// of them by reading it, changing its part and writing it back, under a lock shared by all the windows of this folder.
static size_t JsonSkip(const std::string& s, size_t i);
static bool JsonMember(const std::string& s, size_t at, const char* key, size_t& first, size_t& last);
static std::string JsonText(const std::string& s, size_t first, size_t last);
static std::string JsonTextOf(const std::string& s, size_t object, const char* key);
static std::vector<size_t> JsonObjects(const std::string& s, size_t at);
static bool JsonTrue(const std::string& s, size_t object, const char* key) {
    size_t a = 0, b = 0;
    return JsonMember(s, object, key, a, b) && s.compare(a, 4, "true") == 0;
}
struct DataLock {
    HANDLE h;
    explicit DataLock(const wchar_t* file) {
        std::wstring dir = g_dataDir;
        for (auto& c : dir) c = towlower(c);
        h = CreateMutexW(nullptr, FALSE, (L"Local\\WASDLauncher." + std::wstring(file) + L"." + std::to_wstring(std::hash<std::wstring>()(dir))).c_str());
        if (h) WaitForSingleObject(h, 3000);
    }
    ~DataLock() { if (h) { ReleaseMutex(h); CloseHandle(h); } }
};
// settings.json: {"theme", "notify", "startMinimized", "tray", "subscriptions", "flags": [...], "sites": [{"origin", "notify"}]}
struct Settings {
    std::wstring theme = L"system", notify = L"app";
    bool startMin = false, tray = false;
    bool updates = true;                            // look for a new version
    bool newWin = false, minOpen = false;           // bookmarks open in windows of their own, the main window is minimized then
    int subs = 0;                                   // push subscriptions; with none the hidden WebView is not made at the start
    std::wstring flags;                             // launch flags, one per line
    std::map<std::wstring, std::wstring> sites;     // origin -> how its notifications are shown
};
static Settings ReadSettings() {
    Settings v;
    std::string d;
    size_t a = 0, b = 0;
    if (!ReadFileBytes(g_dataDir + L"\\settings.json", d)) return v;
    size_t at = d.find('{');
    if (at == std::string::npos) return v;
    std::string t = JsonTextOf(d, at, "theme");
    if (t == "light" || t == "dark") v.theme = FromUtf8(t);
    t = JsonTextOf(d, at, "notify");
    if (t == "windows" || t == "list") v.notify = FromUtf8(t);
    v.startMin = JsonTrue(d, at, "startMinimized");
    v.tray = JsonTrue(d, at, "tray");
    v.newWin = JsonTrue(d, at, "bookmarkWindows");
    v.minOpen = JsonTrue(d, at, "minimizeOnOpen");
    if (JsonMember(d, at, "checkUpdates", a, b)) v.updates = JsonTrue(d, at, "checkUpdates");
    if (JsonMember(d, at, "subscriptions", a, b)) v.subs = atoi(d.c_str() + a);
    if (JsonMember(d, at, "flags", a, b) && d[a] == '[')
        for (size_t i = a + 1; i < b;) {
            while (i < b && (isspace((unsigned char)d[i]) || d[i] == ',')) i++;
            if (i >= b || d[i] != '"') break;
            size_t end = JsonSkip(d, i);
            v.flags += FromUtf8(JsonText(d, i, end)) + L"\n";
            i = end;
        }
    if (JsonMember(d, at, "sites", a, b) && d[a] == '[')
        for (size_t o : JsonObjects(d, a)) {
            std::wstring origin = FromUtf8(JsonTextOf(d, o, "origin")), how = FromUtf8(JsonTextOf(d, o, "notify"));
            if (!origin.empty() && !how.empty()) v.sites[origin] = how;
        }
    return v;
}
static void WriteSettings(const Settings& v) {
    std::wstring o = L"{\n\"theme\":" + JsonStr(v.theme) + L",\n\"notify\":" + JsonStr(v.notify);
    o += std::wstring(L",\n\"startMinimized\":") + (v.startMin ? L"true" : L"false") + L",\n\"tray\":" + (v.tray ? L"true" : L"false");
    o += std::wstring(L",\n\"bookmarkWindows\":") + (v.newWin ? L"true" : L"false") + L",\n\"minimizeOnOpen\":" + (v.minOpen ? L"true" : L"false");
    o += std::wstring(L",\n\"checkUpdates\":") + (v.updates ? L"true" : L"false");
    o += L",\n\"subscriptions\":" + std::to_wstring(v.subs) + L",\n\"flags\":[";
    bool first = true;
    for (size_t at = 0; at < v.flags.size();) {
        size_t end = v.flags.find(L'\n', at);
        if (end == std::wstring::npos) end = v.flags.size();
        std::wstring f = v.flags.substr(at, end - at);
        at = end + 1;
        f.erase(std::remove(f.begin(), f.end(), L'\r'), f.end());
        if (f.find_first_not_of(L' ') == std::wstring::npos) continue;
        o += (first ? L"" : L",") + JsonStr(f);
        first = false;
    }
    o += L"],\n\"sites\":[";
    first = true;
    for (auto& kv : v.sites) {
        o += std::wstring(first ? L"" : L",") + L"\n{\"origin\":" + JsonStr(kv.first) + L",\"notify\":" + JsonStr(kv.second) + L"}";
        first = false;
    }
    WriteFileAtomic(g_dataDir + L"\\settings.json", ToUtf8(o + L"]\n}\n"));
}
template <class F> static Settings ChangeSettings(F change) {
    DataLock lock(L"settings");
    Settings v = ReadSettings();
    change(v);
    WriteSettings(v);
    return v;
}
// pending.json: what the start page hears at its next load, a fresh cover {"cover": id} (from the site's page:
// "src", "file" too) or a site's manifest {"app": id, "data": ...}.
static void AddPending(const std::wstring& item) {
    DataLock lock(L"pending");
    std::string d, out = "[";
    ReadFileBytes(g_dataDir + kPendingFile, d);
    size_t at = d.find('[');
    if (at != std::string::npos) for (size_t o : JsonObjects(d, at)) out += (out.size() > 1 ? ",\n" : "\n") + d.substr(o, JsonSkip(d, o) - o);
    WriteFileAtomic(g_dataDir + kPendingFile, out + (out.size() > 1 ? ",\n" : "\n") + ToUtf8(item) + "\n]\n");
}
// Takes the list: JSON arrays of "id" or "id <tab> src <tab> file" for covers and "id <tab> manifest data" for apps.
static void TakePending(std::wstring& covers, std::wstring& apps) {
    DataLock lock(L"pending");
    std::string d;
    covers = apps = L"[";
    ReadFileBytes(g_dataDir + kPendingFile, d);
    DeleteFileW((g_dataDir + kPendingFile).c_str());
    size_t at = d.find('[');
    if (at != std::string::npos) for (size_t o : JsonObjects(d, at)) {
        std::wstring cover = FromUtf8(JsonTextOf(d, o, "cover")), app = FromUtf8(JsonTextOf(d, o, "app")), src = FromUtf8(JsonTextOf(d, o, "src"));
        if (!cover.empty()) covers += (covers.size() > 1 ? L"," : L"") + JsonStr(src.empty() ? cover : cover + L"\t" + src + L"\t" + FromUtf8(JsonTextOf(d, o, "file")));
        else if (!app.empty()) apps += (apps.size() > 1 ? L"," : L"") + JsonStr(app + L"\t" + FromUtf8(JsonTextOf(d, o, "data")));
    }
    covers += L"]";
    apps += L"]";
}

// Theme ("theme" in settings.json): "system" follows Windows, "light" and "dark" are fixed.
// Sites get it as prefers-color-scheme. The home page sends back the window colors.
static std::wstring g_theme;
static const std::wstring& ThemeMode() {
    if (g_theme.empty()) g_theme = ReadSettings().theme;
    return g_theme;
}
static bool ThemeIsDark() { return ThemeMode() == L"dark" || (ThemeMode() == L"system" && SystemIsDark()); }
static void ApplyTheme() {
    ComPtr<ICoreWebView2_13> wv13;
    ComPtr<ICoreWebView2Profile> profile;
    if (g_webview && SUCCEEDED(g_webview.As(&wv13)) && SUCCEEDED(wv13->get_Profile(&profile)) && profile)
        profile->put_PreferredColorScheme(ThemeIsDark() ? COREWEBVIEW2_PREFERRED_COLOR_SCHEME_DARK : COREWEBVIEW2_PREFERRED_COLOR_SCHEME_LIGHT);
}
static void RenameShortcuts(const std::wstring& id, const std::wstring& title);

// ---- wasd: links ----
// wasd://add?url=<address>[&title=<name>]          one site, added after a question
// wasd://import?url=<address of a JSON list>  or  wasd://import?json=<the list itself>
// Windows starts the launcher with the link as its only argument (RegisterLinks).
// A running launcher gets it by WM_COPYDATA and the new one ends.
// The link goes to the home page, which asks before changing anything.
static const wchar_t kLinkScheme[] = L"wasd:";
static const ULONG_PTR kLinkData = 0x57474C31;
static const wchar_t kMainClass[] = L"WASDLauncherWindow";
static void PostReply(const std::wstring& json);
static bool OnHomePage();
static void RegisterLinks() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const wchar_t* name = wcsrchr(exe, L'\\');
    if (!name || _wcsicmp(name + 1, L"WASDLauncher.exe") != 0) return;   // a copy under another name leaves the registration alone
    auto set = [](const wchar_t* key, const wchar_t* value, const std::wstring& data) {
        HKEY k = nullptr;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
        RegSetValueExW(k, value, 0, REG_SZ, (const BYTE*)data.c_str(), (DWORD)((data.size() + 1) * sizeof(wchar_t)));
        RegCloseKey(k);
    };
    set(L"Software\\Classes\\wasd", nullptr, L"URL:WASD Launcher");
    set(L"Software\\Classes\\wasd", L"URL Protocol", L"");
    set(L"Software\\Classes\\wasd\\DefaultIcon", nullptr, std::wstring(exe) + L",0");
    set(L"Software\\Classes\\wasd\\shell\\open\\command", nullptr, L"\"" + std::wstring(exe) + L"\" \"%1\"");
}
// The link of a command line, "" if there is none.
static std::wstring LinkOf(const std::wstring& cmd) {
    std::wstring low = cmd;   // a scheme is written in any case
    for (auto& c : low) c = towlower(c);
    size_t at = low.find(kLinkScheme);
    if (at == std::wstring::npos) return L"";
    size_t end = at;
    while (end < cmd.size() && !iswspace(cmd[end]) && cmd[end] != L'"') end++;
    return cmd.substr(at, end - at);
}
static void ReceiveLink(const std::wstring& link) {
    if (_wcsnicmp(link.c_str(), kLinkScheme, wcslen(kLinkScheme)) != 0 || link.size() > 60000) return;
    if (g_hwnd) {
        ShowMain();
        SetForegroundWindow(g_hwnd);
        if (g_webview && !OnHomePage()) FlashWindow(g_hwnd, TRUE);   // a site is open, the question waits on the home page
    }
    PostReply(L"{\"type\":\"link\",\"link\":" + JsonStr(link) + L"}");
}
// Hand the link to a running launcher of this file.
static bool HandOverLink(const std::wstring& link) {
    wchar_t mine[MAX_PATH]{};
    GetModuleFileNameW(nullptr, mine, MAX_PATH);
    for (HWND w = nullptr; (w = FindWindowExW(nullptr, w, kMainClass, nullptr)) != nullptr;) {
        DWORD pid = 0, n = MAX_PATH;
        GetWindowThreadProcessId(w, &pid);
        wchar_t its[MAX_PATH]{};
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        bool same = proc && QueryFullProcessImageNameW(proc, 0, its, &n) && _wcsicmp(its, mine) == 0;
        if (proc) CloseHandle(proc);
        if (!same) continue;
        AllowSetForegroundWindow(pid);
        COPYDATASTRUCT data{ kLinkData, (DWORD)((link.size() + 1) * sizeof(wchar_t)), (PVOID)link.c_str() };
        DWORD_PTR done = 0;
        if (SendMessageTimeoutW(w, WM_COPYDATA, 0, (LPARAM)&data, SMTO_ABORTIFHUNG, 5000, &done)) return true;
    }
    return false;
}
// ---- Start with Windows, start minimized, minimize to the tray ----
// "Start with Windows" is a value in the user's Run key, named after the exe, with --autostart.
// The other two are in settings.json.
// An autostart with "start minimized" goes to the taskbar, or to the tray.
static const UINT WM_APP_TRAY = WM_APP + 9;   // from the tray icon, lParam = the mouse message
static const UINT kTrayOpen = 40009, kTrayExit = 40010, kTraySettings = 40012, kTrayBookmark = 40013;
static const char* MenuIcon(UINT id) {
    return id == kMoreCopy ? kIconCopy : id == kMoreOpen ? kIconBrowse : id == kMoreBookmark || id == kTrayBookmark ? kIconBookmark :
           id == kMoreSettings || id == kTraySettings ? kIconSettings : id == kTrayOpen ? kIconWindow : id == kTrayExit ? kIconExit : nullptr;
}
static const wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static bool g_startMin = false, g_trayOpt = false, g_inTray = false, g_newWin = false, g_minOpen = false, g_updatesOpt = true;
static void CheckUpdate();
static int g_trayShow = SW_SHOW;   // how the window comes back from the tray
static void TellOthers(WPARAM what);
static std::wstring RunName() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring name = exe;
    size_t slash = name.find_last_of(L"\\/");
    if (slash != std::wstring::npos) name.erase(0, slash + 1);
    size_t dot = name.rfind(L'.');
    if (dot != std::wstring::npos) name.erase(dot);
    return name;
}
static std::wstring RunCommand() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return L"\"" + std::wstring(exe) + L"\" --autostart";
}
static bool AutostartOn(std::wstring* value = nullptr) {
    wchar_t buf[1024]{};
    DWORD size = sizeof(buf) - sizeof(wchar_t);
    bool on = RegGetValueW(HKEY_CURRENT_USER, kRunKey, RunName().c_str(), RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS && buf[0];
    if (on && value) *value = buf;
    return on;
}
static void SetAutostart(bool on) {
    std::wstring cmd = RunCommand();
    if (on) RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, RunName().c_str(), REG_SZ, cmd.c_str(), (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    else RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, RunName().c_str());
}
static void LoadOptions() {
    Settings v = ReadSettings();
    g_startMin = v.startMin;
    g_trayOpt = v.tray;
    g_newWin = v.newWin; g_minOpen = v.minOpen;
    g_updatesOpt = v.updates;
}
static void SetOptions(bool autostart, bool startMin, bool tray, bool newWin, bool minOpen, bool updates) {
    SetAutostart(autostart);
    g_startMin = startMin; g_trayOpt = tray; g_newWin = newWin; g_minOpen = minOpen; g_updatesOpt = updates;
    ChangeSettings([&](Settings& v) { v.startMin = startMin; v.tray = tray; v.newWin = newWin; v.minOpen = minOpen; v.updates = updates; });
    if (updates) CheckUpdate();
    else if (!g_updating && !g_updateUrl.empty()) { g_updateUrl.clear(); CaptionChanged(); InvalidateCaption(); }
    TellOthers(1);
}
static std::wstring OptionsJson() {   // a part of the state for the home page
    return std::wstring(L",\"autostart\":") + (AutostartOn() ? L"true" : L"false") + L",\"startmin\":" + (g_startMin ? L"true" : L"false") + L",\"tray\":" + (g_trayOpt ? L"true" : L"false") +
        L",\"newwin\":" + (g_newWin ? L"true" : L"false") + L",\"minopen\":" + (g_minOpen ? L"true" : L"false") + L",\"updates\":" + (g_updatesOpt ? L"true" : L"false") + L",\"private\":" + (g_private ? L"true" : L"false");
}
// ---- Updates: the latest release on GitHub. The archive holds a folder with the program in it. ----
#ifndef WASD_VERSION
#define WASD_VERSION L"1.0.1"
#endif
#ifdef WASD_UPDATE_TEST
static const wchar_t* kUpdateFeed = L"http://127.0.0.1:18995/latest";
static const char* kUpdateFrom = "http://127.0.0.1:18995/";
#else
static const wchar_t* kUpdateFeed = L"https://api.github.com/repos/alexz006/wasd-launcher/releases/latest";
static const char* kUpdateFrom = "https://github.com/alexz006/wasd-launcher/releases/download/";
#endif
static const UINT WM_APP_UPDATE = WM_APP + 10;   // wParam: 0 = the check is done (lParam = UpdateFound* or 0), 1 = the new files are in place, 2 = the update failed
static const UINT_PTR kUpdateTimer = 8;
struct UpdateFound { std::wstring url, ver; std::string sha; };
static std::string g_updateSha;   // SHA-256 of the archive, when the release tells it
static bool g_updateChecking = false;
static bool NewerVersion(const std::string& tag) {
    int theirs[3]{}, mine[3]{};
    sscanf_s(tag.c_str() + (tag[0] == 'v' ? 1 : 0), "%d.%d.%d", &theirs[0], &theirs[1], &theirs[2]);
    swscanf_s(WASD_VERSION, L"%d.%d.%d", &mine[0], &mine[1], &mine[2]);
    for (int i = 0; i < 3; i++) if (theirs[i] != mine[i]) return theirs[i] > mine[i];
    return false;
}
static std::string Sha256Hex(const std::string& data) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    unsigned char out[32]{};
    std::string hex;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return hex;
    if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
        if (BCryptHashData(hash, (PUCHAR)data.data(), (ULONG)data.size(), 0) == 0 && BCryptFinishHash(hash, out, sizeof(out), 0) == 0) {
            char two[3];
            for (unsigned char c : out) { sprintf_s(two, "%02x", c); hex += two; }
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return hex;
}
static void CheckUpdate() {
    if (g_updateChecking || g_updating || !g_updatesOpt || !g_updateUrl.empty() || !g_hwnd) return;
    g_updateChecking = true;
    std::thread([] {
        std::string d;
        UpdateFound* found = nullptr;
        size_t top = 0;
        std::string tag;
        if (HttpGet(kUpdateFeed, d, 1 << 20, 15000) && (top = d.find('{')) != std::string::npos && NewerVersion(tag = JsonTextOf(d, top, "tag_name"))) {
            size_t from = 0, p;
            while (!found && (p = d.find("\"browser_download_url\"", from)) != std::string::npos) {
                size_t q1 = d.find('"', d.find(':', p) + 1), q2 = q1 == std::string::npos ? q1 : d.find('"', q1 + 1);
                if (q2 == std::string::npos) break;
                std::string u = d.substr(q1 + 1, q2 - q1 - 1);
                if (u.size() > 4 && u.compare(u.size() - 4, 4, ".zip") == 0 && u.rfind(kUpdateFrom, 0) == 0) {
                    std::string before = d.substr(from, p - from);
                    size_t s = before.rfind("\"sha256:");
                    found = new UpdateFound{ FromUtf8(u), FromUtf8(tag.substr(tag[0] == 'v' ? 1 : 0, 20)), s != std::string::npos ? before.substr(s + 8, 64) : std::string() };
                }
                from = q2;
            }
        }
        if (!PostMessageW(g_hwnd, WM_APP_UPDATE, 0, (LPARAM)found)) delete found;
    }).detach();
}
static bool Unpack(const std::wstring& zip, const std::wstring& dir) {   // with the tar of Windows, without the folder of the archive
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring tar = std::wstring(sys) + L"\\tar.exe", cmd = L"\"" + tar + L"\" -xf \"" + zip + L"\" --strip-components=1 -C \"" + dir + L"\"";
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(tar.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) return false;
    DWORD code = 1;
    bool ok = WaitForSingleObject(pi.hProcess, 120000) == WAIT_OBJECT_0 && GetExitCodeProcess(pi.hProcess, &code) && code == 0;
    if (!ok) TerminateProcess(pi.hProcess, 1);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return ok;
}
// The archive is downloaded next to the exe, the running exe gets the name "<exe>.old", the new files take its place.
static void InstallUpdate() {
    if (g_updateDone) { BeginRestart(); return; }
    if (g_updating || g_updateUrl.empty() || g_restarting) return;
    g_updating = true;
    InvalidateCaption();
    std::wstring url = g_updateUrl;
    std::string sha = g_updateSha;
    std::thread([url, sha] {
        const size_t limit = 64u << 20;
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring self = exe, dir = self.substr(0, self.find_last_of(L"\\/"));
        std::wstring zip = dir + L"\\WASDLauncher-update.zip", old = self + L".old", fresh = dir + L"\\WASDLauncher.exe";
        for (int i = 1; i < 10 && GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES && !DeleteFileW(old.c_str()); i++)
            old = self + L".old" + std::to_wstring(i);   // an earlier old exe still runs in another window
        std::string data;
        bool ok = HttpGet(url, data, limit, 30000) && data.size() < limit && (sha.empty() || Sha256Hex(data) == sha) && WriteFileAtomic(zip, data);
        bool moved = false;
        if (ok) ok = moved = MoveFileExW(self.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        if (ok) ok = Unpack(zip, dir);
        if (ok && _wcsicmp(self.c_str(), fresh.c_str()) != 0) ok = MoveFileExW(fresh.c_str(), self.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
        if (ok) ok = GetFileAttributesW(self.c_str()) != INVALID_FILE_ATTRIBUTES;
        if (!ok && moved) MoveFileExW(old.c_str(), self.c_str(), MOVEFILE_REPLACE_EXISTING);
        DeleteFileW(zip.c_str());
        PostMessageW(g_hwnd, WM_APP_UPDATE, ok ? 1 : 2, 0);
    }).detach();
}
static void UpdateMessage(WPARAM what, LPARAM lp) {
    if (what == 0) {
        g_updateChecking = false;
        std::unique_ptr<UpdateFound> found((UpdateFound*)lp);
        if (found && g_updatesOpt) { g_updateUrl = found->url; g_updateVer = found->ver; g_updateSha = found->sha; CaptionChanged(); InvalidateCaption(); }
    } else if (what == 1) {
        TellOthers(4);
        BeginRestart();
    } else {
        g_updating = false;
        InvalidateCaption();
        ShowTip(L"Update failed");
    }
}
static void RemoveOldExe() {   // left by an update, the old copy may still be closing
    std::thread([] {
        wchar_t exe[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        for (int i = 0; i < 20; i++) {
            bool left = false;
            for (int k = 0; k < 10; k++) {
                std::wstring old = std::wstring(exe) + L".old" + (k ? std::to_wstring(k) : L"");
                if (GetFileAttributesW(old.c_str()) != INVALID_FILE_ATTRIBUTES && !DeleteFileW(old.c_str())) left = true;
            }
            if (!left) break;
            Sleep(1000);
        }
    }).detach();
}

static HICON SiteIconSized(int side) {   // the open site's icon in this size, null when it has none
    if (!g_navIcon || PageAddress().empty()) return nullptr;
    HICON icon = nullptr;
    Gdiplus::Bitmap pic(side, side, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(&pic);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        g.DrawImage(g_navIcon, 0, 0, side, side);
    }
    pic.GetHICON(&icon);
    return icon;
}
static HICON g_trayIcon = nullptr;   // the open site's icon in the size of the tray, when it has one
static HICON TrayPicture() {
    if (g_trayIcon) { DestroyIcon(g_trayIcon); g_trayIcon = nullptr; }
    g_trayIcon = SiteIconSized(GetSystemMetrics(SM_CXSMICON));
    return g_trayIcon ? g_trayIcon : (HICON)GetClassLongPtrW(g_hwnd, GCLP_HICONSM);
}
// ---- A bookmark's own window: a taskbar button of its own, with the site's icon ----
static bool g_ownWindow = false;   // started with --bookmark=<id>
static HICON g_winIcon[2]{};       // big, small
static void WindowIconChanged() {
    if (!g_ownWindow || !g_hwnd) return;
    int dpi = (int)GetDpiForWindow(g_hwnd);
    HICON old[2] = { g_winIcon[0], g_winIcon[1] };
    g_winIcon[0] = SiteIconSized(GetSystemMetricsForDpi(SM_CXICON, dpi));
    g_winIcon[1] = SiteIconSized(GetSystemMetricsForDpi(SM_CXSMICON, dpi));
    SendMessageW(g_hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_winIcon[0]);     // null: the launcher's icon again
    SendMessageW(g_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_winIcon[1]);
    for (HICON i : old) if (i) DestroyIcon(i);
}
// The taskbar groups windows by their app id: the window gets its own, and what a pinned button starts.
static void OwnTaskbarButton(const std::wstring& id, const std::wstring& name) {
    static const GUID fmt = { 0x9F4C2855, 0x9F79, 0x4B39, { 0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3 } };   // System.AppUserModel.*
    ComPtr<IPropertyStore> store;
    if (FAILED(SHGetPropertyStoreForWindow(g_hwnd, IID_PPV_ARGS(&store)))) return;
    auto set = [&](DWORD pid, const std::wstring& text) {
        PROPERTYKEY key{ fmt, pid };
        PROPVARIANT v{};
        if (FAILED(SHStrDupW(text.c_str(), &v.pwszVal))) return;
        v.vt = VT_LPWSTR;
        store->SetValue(key, v);
        PropVariantClear(&v);
    };
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring icon = g_dataDir + L"\\icons\\" + id + L".ico";
    set(5, L"WASDFly.WASDLauncher.Bookmark." + id);                     // ID
    set(2, L"\"" + std::wstring(exe) + L"\" --bookmark=" + id);          // RelaunchCommand
    set(4, name.empty() ? L"WASD Launcher" : name);                     // RelaunchDisplayNameResource
    if (GetFileAttributesW(icon.c_str()) != INVALID_FILE_ATTRIBUTES) set(3, icon + L",0");   // RelaunchIconResource
}
static void TrayIcon(bool add) {
    NOTIFYICONDATAW n{ sizeof(n) };
    n.hWnd = g_hwnd; n.uID = 1;
    if (!add) { Shell_NotifyIconW(NIM_DELETE, &n); return; }
    n.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    n.uCallbackMessage = WM_APP_TRAY;
    n.hIcon = TrayPicture();
    wcscpy_s(n.szTip, L"WASD Launcher");
    Shell_NotifyIconW(NIM_ADD, &n);
}
static void TrayIconChanged() {   // the page got another icon while the window is in the tray
    if (!g_inTray || !g_hwnd) return;
    NOTIFYICONDATAW n{ sizeof(n) };
    n.hWnd = g_hwnd; n.uID = 1;
    n.uFlags = NIF_ICON;
    n.hIcon = TrayPicture();
    Shell_NotifyIconW(NIM_MODIFY, &n);
}
// The page is told that it is not on the screen while the window is minimized or in the tray, unless its bookmark runs on.
static void PageVisibility() {
    if (!g_controller || !g_hwnd) return;
    bool away = g_inTray || IsIconic(g_hwnd);
    BOOL want = !away || (!g_playId.empty() && g_runsHidden.count(g_playId)), now = TRUE;
    if (SUCCEEDED(g_controller->get_IsVisible(&now)) && (now != FALSE) != (want != FALSE)) g_controller->put_IsVisible(want);
}
static void ToTray() {
    if (g_inTray || !g_hwnd) return;
    g_inTray = true;
    TrayIcon(true);
    ShowWindow(g_hwnd, SW_HIDE);
    PageVisibility();
    CaptionChanged();
}
static void FromTray() {
    if (!g_inTray) return;
    g_inTray = false;
    TrayIcon(false);
    ShowWindow(g_hwnd, g_trayShow);
    g_trayShow = SW_SHOW;
    PageVisibility();
    CaptionChanged();
}
// Bring the window to the front from any state.
static void ShowMain() {
    FromTray();
    if (IsIconic(g_hwnd)) ShowWindow(g_hwnd, SW_RESTORE);
}
static void TrayMenu() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_OWNERDRAW, kTrayOpen, L"Open");
    if (!g_playId.empty() && !PageAddress().empty()) AppendMenuW(menu, MF_OWNERDRAW, kTrayBookmark, L"Bookmark settings");
    AppendMenuW(menu, MF_OWNERDRAW, kTraySettings, L"Settings");
    AppendMenuW(menu, MF_OWNERDRAW, kTrayExit, L"Exit");
    HBRUSH back = CreateSolidBrush(MenuColor(false));
    MENUINFO info{ sizeof(info), MIM_BACKGROUND };
    info.hbrBack = back;
    SetMenuInfo(menu, &info);
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(g_hwnd);   // lets the menu close on a click elsewhere
    UINT cmd = (UINT)TrackPopupMenu(menu, TPM_RIGHTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, 0, g_hwnd, nullptr);
    DestroyMenu(menu);
    DeleteObject(back);
    if (cmd) PostMessageW(g_hwnd, WM_COMMAND, cmd, 0);
}
// ---- Several launchers running at once ----
// They share data\. A message to the other main windows:
// 1 = settings or bookmarks changed, read them again
// 2 = launch flags changed, restart
static UINT ChangedMsg() { static UINT m = RegisterWindowMessageW(L"WASDLauncher.Changed"); return m; }
static UINT TaskbarMsg() { static UINT m = RegisterWindowMessageW(L"TaskbarCreated"); return m; }   // Explorer restarted, the tray is empty
static void TellOthers(WPARAM what) {
    wchar_t mine[MAX_PATH]{};
    DWORD len = MAX_PATH;
    QueryFullProcessImageNameW(GetCurrentProcess(), 0, mine, &len);   // the file as it is named now: an update renames a running exe
    for (HWND w = nullptr; (w = FindWindowExW(nullptr, w, kMainClass, nullptr)) != nullptr;) {
        if (w == g_hwnd) continue;
        DWORD pid = 0, n = MAX_PATH;
        GetWindowThreadProcessId(w, &pid);
        wchar_t its[MAX_PATH]{};
        HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        bool same = proc && QueryFullProcessImageNameW(proc, 0, its, &n) && _wcsicmp(its, mine) == 0;
        if (proc) CloseHandle(proc);
        if (same) PostMessageW(w, ChangedMsg(), what, 0);
    }
}
// Settings > Export: save the list from the home page to a file the user picks.
// The file dialog opens outside the page's message (WM_APP_EXPORT).
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "uxtheme.lib")
static std::wstring g_exportText;
static bool g_fromSettings = false;       // the current message came from the settings over a site
static bool g_exportToSettings = false;   // the export answer goes there
static void SettingsPost(const std::wstring& json);
static void ExportBookmarks() {
    std::wstring text;
    text.swap(g_exportText);
    if (text.empty()) return;
    wchar_t path[MAX_PATH] = L"wasd-bookmarks.json";
    OPENFILENAMEW ask{};
    ask.lStructSize = sizeof(ask);
    ask.hwndOwner = g_hwnd;
    ask.lpstrFilter = L"JSON\0*.json\0";
    ask.lpstrFile = path;
    ask.nMaxFile = MAX_PATH;
    ask.lpstrDefExt = L"json";
    ask.Flags = OFN_EXPLORER | OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&ask)) return;
    bool ok = WriteFileAtomic(path, ToUtf8(text));
    std::wstring done = std::wstring(L"{\"type\":\"exported\",\"ok\":") + (ok ? L"true}" : L"false}");
    if (g_exportToSettings) SettingsPost(done); else PostReply(done);
}
// Fetch a bookmark list for an import. Only https, read as text.
static void FetchList(std::wstring url) {
    std::string text;
    bool ok = url.rfind(L"https://", 0) == 0 && HttpGet(url, text, 1u << 20, 15000);
    PostReply(L"{\"type\":\"fetched\",\"ok\":" + std::wstring(ok ? L"true" : L"false") + L",\"text\":" + JsonStr(ok ? FromUtf8(text) : L"") + L"}");
}
static std::wstring NotifyMode();
static std::wstring NotesJson();
static std::vector<std::wstring> SplitLines(const std::wstring& s, size_t maxParts) {
    std::vector<std::wstring> parts;
    size_t start = 0;
    while (parts.size() + 1 < maxParts) {
        size_t nl = s.find(L'\n', start);
        if (nl == std::wstring::npos) break;
        parts.push_back(s.substr(start, nl - start));
        start = nl + 1;
    }
    parts.push_back(s.substr(start));
    return parts;
}

// ---- what is remembered for a bookmark ----
// data\remembered.json: [{"id": "...", "window": [left, top, width, height], "page": "https://..."}].
// "window" is there for a bookmark that keeps its window place (null = not placed yet), with "max": true when that
// window was maximized, "page" for one that opens
// on its last page ("" = none yet). The list of bookmarks is written by the start page, this file by the launcher,
// one change at a time under a lock shared by all its windows.
static std::map<std::wstring, RECT> g_sizes;               // left, top, right, bottom
static std::set<std::wstring> g_maxed;                     // of those, the ones kept maximized
static std::map<std::wstring, std::wstring> g_lastPages;
static void LoadKept() {
    std::string data;
    g_sizes.clear();
    g_maxed.clear();
    g_lastPages.clear();
    if (!ReadFileBytes(g_dataDir + L"\\remembered.json", data)) return;
    size_t at = data.find('[');
    if (at == std::string::npos) return;
    for (size_t o : JsonObjects(data, at)) {
        std::wstring id = FromUtf8(JsonTextOf(data, o, "id"));
        size_t a = 0, b = 0;
        if (!SafeFileName(id + L".x")) continue;
        if (JsonMember(data, o, "window", a, b)) {
            int l = 0, t = 0, w = 0, h = 0;
            if (sscanf_s(data.c_str() + a, " [ %d , %d , %d , %d", &l, &t, &w, &h) != 4) l = t = w = h = 0;
            g_sizes[id] = { l, t, l + w, t + h };
            if (JsonMember(data, o, "max", a, b) && data.compare(a, 4, "true") == 0) g_maxed.insert(id);
        }
        if (JsonMember(data, o, "page", a, b)) g_lastPages[id] = FromUtf8(JsonTextOf(data, o, "page"));
    }
}
static void SaveKept() {
    std::map<std::wstring, int> ids;
    for (auto& s : g_sizes) ids[s.first];
    for (auto& p : g_lastPages) ids[p.first];
    std::wstring out = L"[";
    for (auto& i : ids) {
        out += (out.size() > 1 ? L",\n{\"id\":" : L"\n{\"id\":") + JsonStr(i.first);
        auto s = g_sizes.find(i.first);
        if (s != g_sizes.end()) {
            const RECT& r = s->second;
            out += r.right > r.left ? L",\"window\":[" + std::to_wstring(r.left) + L"," + std::to_wstring(r.top) + L"," + std::to_wstring(r.right - r.left) + L"," + std::to_wstring(r.bottom - r.top) + L"]" : L",\"window\":null";
            if (g_maxed.count(i.first)) out += L",\"max\":true";
        }
        auto p = g_lastPages.find(i.first);
        if (p != g_lastPages.end()) out += L",\"page\":" + JsonStr(p->second);
        out += L"}";
    }
    WriteFileAtomic(g_dataDir + L"\\remembered.json", ToUtf8(out + L"\n]\n"));
}
static const UINT_PTR kSizeTimer = 7;
static RECT g_sizeFrom{}, g_sizeTo{};
static ULONGLONG g_sizeStart = 0;
static void SetBookmarkSize(const std::wstring& id, bool keep) {
    if (!SafeFileName(id + L".x")) return;
    DataLock lock(L"remembered");
    LoadKept();
    if (keep == (g_sizes.count(id) > 0)) return;
    if (keep) g_sizes[id] = RECT{}; else { g_sizes.erase(id); g_maxed.erase(id); }
    SaveKept();
}
static bool WindowIsPlain() { return g_hwnd && !g_fullscreen && IsWindowVisible(g_hwnd) && !IsZoomed(g_hwnd) && !IsIconic(g_hwnd); }
static void MoveWindowSmoothly(const RECT& to) {
    GetWindowRect(g_hwnd, &g_sizeFrom);
    g_sizeTo = to;
    g_sizeStart = GetTickCount64();
    SetTimer(g_hwnd, kSizeTimer, 10, nullptr);
}
static void SizeStep() {
    double t = (GetTickCount64() - g_sizeStart) / 220.0;
    if (t >= 1 || !WindowIsPlain()) { t = 1; KillTimer(g_hwnd, kSizeTimer); }
    if (!WindowIsPlain()) return;
    double e = 1 - (1 - t) * (1 - t) * (1 - t);
    auto mix = [e](LONG a, LONG b) { return (int)(a + (b - a) * e + 0.5); };
    int l = mix(g_sizeFrom.left, g_sizeTo.left), top = mix(g_sizeFrom.top, g_sizeTo.top);
    SetWindowPos(g_hwnd, nullptr, l, top, mix(g_sizeFrom.right, g_sizeTo.right) - l, mix(g_sizeFrom.bottom, g_sizeTo.bottom) - top, SWP_NOZORDER | SWP_NOACTIVATE);
}
// The bookmark opens: the window goes where it was with it last time, kept inside the screen, maximized if it was.
// At the start (a shortcut, a new window) the window is not shown yet and is put there at once; "show" is how it
// is going to be shown and may change.
bool g_homeMax = false;             // the window was maximized before the bookmark
static bool g_sizeMax = false;      // the window is maximized with the bookmark
static bool g_sizeApplying = false; // the launcher itself is changing the window
static void PlaceWindow(const RECT& normal, bool maxed) {   // the normal place (empty: as it is) and the state, in one step
    WINDOWPLACEMENT wp = { sizeof(wp) };
    if (!GetWindowPlacement(g_hwnd, &wp)) return;
    if (normal.right > normal.left) {
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(MonitorFromRect(&normal, MONITOR_DEFAULTTONEAREST), &mi);
        wp.rcNormalPosition = normal;   // these are counted from the work area
        OffsetRect(&wp.rcNormalPosition, mi.rcMonitor.left - mi.rcWork.left, mi.rcMonitor.top - mi.rcWork.top);
    }
    wp.showCmd = maxed ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
    g_sizeApplying = true;
    SetWindowPlacement(g_hwnd, &wp);
    g_sizeApplying = false;
}
static void EnterBookmarkSize(const std::wstring& id, bool atStart = false, int* show = nullptr) {
    LoadKept();
    auto found = g_sizes.find(id);
    bool zoomed = atStart ? (show && *show == SW_SHOWMAXIMIZED) : IsZoomed(g_hwnd) != FALSE;
    if (found == g_sizes.end() || (!atStart && !WindowIsPlain() && !(zoomed && !g_fullscreen && IsWindowVisible(g_hwnd)))) return;
    if (g_sizeId.empty()) {
        WINDOWPLACEMENT wp = { sizeof(wp) };
        GetWindowRect(g_hwnd, &g_homeRect);
        if (zoomed && GetWindowPlacement(g_hwnd, &wp)) {
            MONITORINFO mi = { sizeof(mi) };
            GetMonitorInfoW(MonitorFromRect(&wp.rcNormalPosition, MONITOR_DEFAULTTONEAREST), &mi);
            g_homeRect = wp.rcNormalPosition;
            OffsetRect(&g_homeRect, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
        }
        g_homeMax = zoomed;
    }
    g_sizeId = id;
    g_sizeMax = g_maxed.count(id) > 0;
    RECT to{};
    const RECT kept = found->second;
    if (kept.right > kept.left && kept.bottom > kept.top) {
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(MonitorFromRect(&kept, MONITOR_DEFAULTTONEAREST), &mi);
        LONG w = min(kept.right - kept.left, mi.rcWork.right - mi.rcWork.left), h = min(kept.bottom - kept.top, mi.rcWork.bottom - mi.rcWork.top);
        LONG l = max(mi.rcWork.left, min(kept.left, mi.rcWork.right - w)), top = kept.top;
        top = max(mi.rcWork.top, min(top, mi.rcWork.bottom - h));
        to = { l, top, l + w, top + h };
    }
    if (atStart) {
        if (to.right > to.left) SetWindowPos(g_hwnd, nullptr, to.left, to.top, to.right - to.left, to.bottom - to.top, SWP_NOZORDER | SWP_NOACTIVATE);
        if (show && (kept.right > kept.left || g_sizeMax)) *show = g_sizeMax ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
        return;
    }
    if (kept.right <= kept.left && !g_sizeMax) { g_sizeMax = zoomed; return; }   // nothing kept yet: the window stays as it is
    if (g_sizeMax || zoomed) PlaceWindow(to, g_sizeMax);
    else if (to.right > to.left) MoveWindowSmoothly(to);
}
// Home again: the window goes back to where it was.
static void LeaveBookmarkSize() {
    if (g_sizeId.empty()) return;
    g_sizeId.clear();
    if (g_fullscreen) {
        g_savedPlacement.rcNormalPosition = g_homeRect;
        g_savedPlacement.showCmd = g_homeMax ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL;
        return;
    }
    if (WindowIsPlain() && !g_homeMax) { MoveWindowSmoothly(g_homeRect); return; }
    if (IsWindowVisible(g_hwnd) && !IsIconic(g_hwnd)) { PlaceWindow(g_homeRect, g_homeMax); return; }
    WINDOWPLACEMENT wp = { sizeof(wp) };
    if (GetWindowPlacement(g_hwnd, &wp)) { wp.rcNormalPosition = g_homeRect; g_sizeApplying = true; SetWindowPlacement(g_hwnd, &wp); g_sizeApplying = false; }
}
// The user moved or resized the window while the bookmark is open.
static void KeepBookmarkSize() {
    RECT r;
    if (g_sizeId.empty() || !WindowIsPlain() || !GetWindowRect(g_hwnd, &r)) return;
    DataLock lock(L"remembered");
    LoadKept();
    auto found = g_sizes.find(g_sizeId);
    if (found == g_sizes.end() || EqualRect(&found->second, &r)) return;
    found->second = r;
    SaveKept();
}
// The user maximized the window or took it back while the bookmark is open.
static void KeepBookmarkMax(bool maxed) {
    if (g_sizeApplying || g_fullscreen || g_sizeId.empty() || maxed == g_sizeMax) return;
    g_sizeMax = maxed;
    DataLock lock(L"remembered");
    LoadKept();
    if (!g_sizes.count(g_sizeId) || maxed == (g_maxed.count(g_sizeId) > 0)) return;
    if (maxed) g_maxed.insert(g_sizeId); else g_maxed.erase(g_sizeId);
    SaveKept();
}
// ---- a bookmark's last page ----
static std::wstring HostOfUrl(const wchar_t* url);
static void ClearSite(const std::wstring& url, bool cache, bool data);
static void SetBookmarkLast(const std::wstring& id, bool keep) {
    if (!SafeFileName(id + L".x")) return;
    DataLock lock(L"remembered");
    LoadKept();
    if (keep == (g_lastPages.count(id) > 0)) return;
    if (keep) g_lastPages[id] = L""; else g_lastPages.erase(id);
    SaveKept();
}
static std::wstring LastPageOf(const std::wstring& id) {
    LoadKept();
    auto found = g_lastPages.find(id);
    return found == g_lastPages.end() ? L"" : found->second;
}
static std::wstring LastPagesJson() {
    LoadKept();
    std::wstring out = L"{";
    for (auto& p : g_lastPages) if (!p.second.empty()) out += (out.size() > 1 ? L"," : L"") + JsonStr(p.first) + L":" + JsonStr(p.second);
    return out + L"}";
}
// The open bookmark is on another page of its site now.
static void KeepLastPage() {
    if (!g_webview || g_playId.empty() || g_playHost.empty()) return;
    LPWSTR src = nullptr;
    if (FAILED(g_webview->get_Source(&src)) || !src) return;
    std::wstring url = src;
    CoTaskMemFree(src);
    if ((url.rfind(L"https://", 0) != 0 && url.rfind(L"http://", 0) != 0) || url.find_first_of(L"\t\r\n") != std::wstring::npos) return;
    if (_wcsicmp(HostOfUrl(url.c_str()).c_str(), g_playHost.c_str()) != 0) return;
    DataLock lock(L"remembered");
    LoadKept();
    auto found = g_lastPages.find(g_playId);
    if (found == g_lastPages.end() || found->second == url) return;
    found->second = url;
    SaveKept();
}
// When a file was last written, 0 if there is none.
static ULONGLONG FileTime(const std::wstring& path) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    return GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d) ? ((ULONGLONG)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime : 0;
}
static ULONGLONG g_listSeen = 0;   // bookmarks.json as the page last read or wrote it
static void HandleHomeMessage(const std::wstring& msg) {
    std::wstring cmd = msg.substr(0, msg.find(L'\n'));
    if (cmd == L"load") {
        std::string data;
        g_listSeen = FileTime(g_dataDir + L"\\bookmarks.json");
        bool exists = ReadFileBytes(g_dataDir + L"\\bookmarks.json", data);
        for (int i = 0; !exists && i < 20 && GetFileAttributesW((g_dataDir + L"\\bookmarks.json").c_str()) != INVALID_FILE_ATTRIBUTES; i++) {   // held by another program
            Sleep(50);
            exists = ReadFileBytes(g_dataDir + L"\\bookmarks.json", data);
        }
        if (!exists && (GetFileAttributesW((g_dataDir + L"\\bookmarks.json").c_str()) != INVALID_FILE_ATTRIBUTES || (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND))) {
            g_webview->PostWebMessageAsJson(L"{\"type\":\"unread\"}");   // the page asks again, nothing is replaced
            return;
        }
        std::wstring thumbs = L"[";
        for (auto& f : ListThumbs()) thumbs += (thumbs.size() > 1 ? L"," : L"") + JsonStr(f);
        thumbs += L"]";
        LPWSTR ver = nullptr;
        std::wstring engine;
        if (SUCCEEDED(g_env->get_BrowserVersionString(&ver)) && ver) { engine = ver; CoTaskMemFree(ver); }
        std::wstring covers, apps;
        TakePending(covers, apps);
        g_webview->PostWebMessageAsJson((L"{\"type\":\"state\",\"first\":" + std::wstring(exists ? L"false" : L"true") +
            L",\"covers\":" + covers +
            L",\"bookmarks\":" + JsonStr(FromUtf8(data)) + L",\"thumbs\":" + thumbs +
            L",\"last\":" + LastPagesJson() + L",\"start\":" + JsonStr(g_startBookmark) + L",\"notes\":" + NotesJson() + L",\"notify\":" + JsonStr(NotifyMode()) + L",\"theme\":" + JsonStr(ThemeMode()) + L",\"apps\":" + apps +
            L",\"flags\":" + JsonStr(g_flags) + L",\"savedFlags\":" + JsonStr(g_savedFlags) + OptionsJson() + L",\"engine\":" + JsonStr(engine) + L",\"version\":\"" WASD_VERSION L"\"}").c_str());
        g_startBookmark.clear();
        for (auto& r : g_pendingReplies) g_webview->PostWebMessageAsJson(r.c_str());
        g_pendingReplies.clear();
    } else if (cmd == L"save") {
        auto p = SplitLines(msg, 2);
        if (p.size() != 2) return;
        if (FileTime(g_dataDir + L"\\bookmarks.json") != g_listSeen) {   // changed by another launcher since this page read it
            if (g_fromSettings) SettingsPost(L"{\"type\":\"refresh\"}"); else g_webview->PostWebMessageAsJson(L"{\"type\":\"refresh\"}");
            return;
        }
        if (WriteFileAtomic(g_dataDir + L"\\bookmarks.json", ToUtf8(p[1]))) { g_listSeen = FileTime(g_dataDir + L"\\bookmarks.json"); TellOthers(1); }
    } else if (cmd == L"del") {
        auto p = SplitLines(msg, 2);
        if (p.size() == 2 && SafeFileName(p[1])) DeleteFileW((g_thumbDir + L"\\" + p[1]).c_str());
    } else if (cmd == L"flags") {
        auto p = SplitLines(msg, 2);
        if (p.size() == 2) {
            std::wstring v = p[1];   // one flag per line
            for (auto& c : v) if (c == L'\r' || c == L'\t') c = L' ';
            ChangeSettings([&](Settings& to) { to.flags = v; });
            TellOthers(2);
            BeginRestart();
        }
    } else if (cmd == L"notes") {   // the list of notifications: seen | clear | open, id
        auto p = SplitLines(msg, 3);
        if (p.size() >= 2 && p[1] == L"seen") NotesSeen();
        else if (p.size() >= 2 && p[1] == L"clear") ClearNotes();
        else if (p.size() == 3 && p[1] == L"open") OpenNote(_wtoi64(p[2].c_str()));
    } else if (cmd == L"subs") {    // the sites allowed to notify
        HandleSubs(SplitLines(msg, 4));
    } else if (cmd == L"copy" || cmd == L"browse") {   // a bookmark's address to the clipboard or the default browser
        auto p = SplitLines(msg, 2);
        if (p.size() == 2) AddressCommand(cmd == L"copy", p[1]);
    } else if (cmd == L"opts") {   // opts, id, 1 = own window place, 1 = last page, 1 = the address was changed, 1 = no full screen for the site
        auto p = SplitLines(msg, 8);   // then 1 = it runs while minimized, 1 or 0 = to the tray or not when minimized (d = as in the settings)
        if (p.size() == 8) {
            SetTrayFor(p[1], p[7]);
            if (p[5] == L"1") g_noSiteFullscreen.insert(p[1]); else g_noSiteFullscreen.erase(p[1]);
            if (p[6] == L"1") g_runsHidden.insert(p[1]); else g_runsHidden.erase(p[1]);
            SetBookmarkSize(p[1], p[2] == L"1");
            if (p[4] == L"1") SetBookmarkLast(p[1], false);
            SetBookmarkLast(p[1], p[3] == L"1");
        }
    } else if (cmd == L"window") {   // a bookmark in a window of its own: another launcher with the same flags
        auto p = SplitLines(msg, 2);
        wchar_t exe[MAX_PATH]{};
        if (p.size() == 2 && SafeFileName(p[1] + L".x") && GetModuleFileNameW(nullptr, exe, MAX_PATH))
        {
            ShellExecuteW(nullptr, L"open", exe, (L"--bookmark=" + p[1] + (g_cmdFlags.empty() ? L"" : L" " + g_cmdFlags)).c_str(), nullptr, SW_SHOWNORMAL);
            if (g_newWin && g_minOpen) PostMessageW(g_hwnd, WM_SYSCOMMAND, SC_MINIMIZE, 0);
        }
    } else if (cmd == L"shortcut") {
        auto p = SplitLines(msg, 6);   // shortcut, where, id, cover file, address, title
        if (p.size() == 6 && (p[1] == L"desktop" || p[1] == L"start")) AskShortcut(p[1], p[2], p[3], p[4], p[5]);
    } else if (cmd == L"forget") {     // deleted bookmark: id, "1" when no other bookmark of that site is left, address
        auto p = SplitLines(msg, 4);
        if (p.size() == 4) ForgetBookmark(p[1], p[3], p[2] == L"1");
    } else if (cmd == L"notify") {
        auto p = SplitLines(msg, 2);
        if (p.size() == 2 && (p[1] == L"app" || p[1] == L"windows" || p[1] == L"list")) { SetNotify(p[1]); TellOthers(1); }
    } else if (cmd == L"options") {   // start with Windows, start minimized, minimize to the tray, 0 | 1 each
        auto p = SplitLines(msg, 7);   // then: bookmarks in new windows, the main window minimized when one opens, look for updates
        if (p.size() == 7) SetOptions(p[1] == L"1", p[2] == L"1", p[3] == L"1", p[4] == L"1", p[5] == L"1", p[6] == L"1");
    } else if (cmd == L"scheme") {
        auto p = SplitLines(msg, 2);
        if (p.size() == 2 && (p[1] == L"system" || p[1] == L"light" || p[1] == L"dark")) {
            g_theme = p[1];
            ChangeSettings([&](Settings& v) { v.theme = g_theme; });
            ApplyTheme();
            TellOthers(1);
        }
    } else if (cmd == L"export") {
        auto p = SplitLines(msg, 2);
        if (p.size() == 2 && !p[1].empty()) { g_exportText = p[1]; g_exportToSettings = g_fromSettings; PostMessageW(g_hwnd, WM_APP_EXPORT, 0, 0); }
    } else if (cmd == L"fetch") {
        auto p = SplitLines(msg, 2);
        if (p.size() == 2) std::thread(FetchList, p[1]).detach();
    } else if (cmd == L"clear") {   // clear, "cache" | "data" | "cache,data", the site's address
        auto p = SplitLines(msg, 3);
        if (p.size() == 3) ClearSite(p[2], p[1].find(L"cache") != std::wstring::npos, p[1].find(L"data") != std::wstring::npos);
    } else if (cmd == L"rename") {
        auto p = SplitLines(msg, 3);   // rename, id, the bookmark's new title
        if (p.size() == 3) RenameShortcuts(p[1], p[2]);
    } else if (cmd == L"theme") {
        auto p = SplitLines(msg, 4);  // theme, bg, fg, dark|light
        COLORREF bg, fg;
        if (p.size() == 4 && ParseHexColor(p[1], bg) && ParseHexColor(p[2], fg)) ApplyWindowColors(bg, fg, p[3] == L"dark");
    } else if (cmd == L"play") {
        auto p = SplitLines(msg, 10);  // (last two: 1 = it runs while minimized; 1, 0 or d = to the tray when minimized) play, id, current picture source, theme color, 1 = the manifest is not read yet, 1 = it has its own window place, 1 = it opens on its last page, 1 = no full screen for the site
        if (p.size() >= 3 && SafeFileName(p[1] + L".x")) {
            g_playId = p[1];
            g_playHost.clear();
            g_playNeedsCover = p[2] != L"meta" && p[2] != L"game";
            g_playTheme = p.size() > 3 ? p[3] : L"";
            g_playNeedsApp = p.size() > 4 && p[4] == L"1";
            SetBookmarkSize(p[1], p.size() > 5 && p[5] == L"1");
            SetBookmarkLast(p[1], p.size() > 6 && p[6] == L"1");
            if (p.size() > 7 && p[7] == L"1") g_noSiteFullscreen.insert(p[1]); else g_noSiteFullscreen.erase(p[1]);
            if (p.size() > 8 && p[8] == L"1") g_runsHidden.insert(p[1]); else g_runsHidden.erase(p[1]);
            SetTrayFor(p[1], p.size() > 9 ? p[9] : L"");
            EnterBookmarkSize(p[1]);
        }
    } else if (cmd == L"thumb") {
        auto p = SplitLines(msg, 4);  // thumb, id, mode, url
        if (p.size() == 4 && SafeFileName(p[1] + L".x") &&
            (p[3].rfind(L"http://", 0) == 0 || p[3].rfind(L"https://", 0) == 0)) {
            if (p[2] != L"auto") { std::lock_guard<std::mutex> lock(g_coverLock); g_frameIds.erase(p[1]); }   // a manual update may replace a frame
            std::thread(FetchThumb, p[1], p[2], p[3]).detach();
        }
    }
}

static std::wstring HostOfUrl(const wchar_t* url) {
    wchar_t host[256];
    DWORD n = 256;
    return url && SUCCEEDED(UrlGetPartW(url, host, &n, URL_PART_HOSTNAME, 0)) ? host : L"";
}

static std::wstring CurrentHost() {
    LPWSTR src = nullptr;
    std::wstring host;
    if (g_webview && SUCCEEDED(g_webview->get_Source(&src)) && src) { host = HostOfUrl(src); CoTaskMemFree(src); }
    return host;
}

// Save what the WebView shows now as the cover of g_playId.
static void CaptureCover(bool manual) {
    if (!g_webview || g_playId.empty() || g_playHost.empty() || _wcsicmp(CurrentHost().c_str(), g_playHost.c_str()) != 0) return;
    std::wstring id = g_playId;
    std::wstring tmp = g_thumbDir + L"\\~" + id + L".capture";   // "~" keeps it out of ListThumbs and DeleteThumbsOf
    ComPtr<IStream> stream;
    if (FAILED(SHCreateStreamOnFileEx(tmp.c_str(), STGM_CREATE | STGM_WRITE | STGM_SHARE_DENY_WRITE, FILE_ATTRIBUTE_NORMAL, TRUE, nullptr, &stream)))
        return;
    auto holder = std::make_shared<ComPtr<IStream>>(stream);
    g_webview->CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, stream.Get(),
        Callback<ICoreWebView2CapturePreviewCompletedHandler>(
            [id, tmp, holder, manual](HRESULT hr) -> HRESULT {
                (*holder)->Commit(STGC_DEFAULT);
                holder->Reset();   // close the file before moving it
                if (FAILED(hr)) { DeleteFileW(tmp.c_str()); return S_OK; }
                std::lock_guard<std::mutex> lock(g_coverLock);
                DeleteThumbsOf(id);
                if (MoveFileExW(tmp.c_str(), (g_thumbDir + L"\\" + id + L".png").c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    g_frameIds.insert(id);
                    AddPending(L"{\"cover\":" + JsonStr(id) + L"}");
                    g_playNeedsCover = false;
                    if (manual) MessageBeep(MB_OK);
                }
                return S_OK;
            }).Get());
}

// ---------- serving https://wasd.localhost/ (embedded page and pictures) ----------

// True if uri is on the start page's host. rest = the path after the host ("/", "/thumbs/x.png").
static bool IsHomeUrl(const wchar_t* uri, std::wstring* rest = nullptr) {
    size_t n = wcslen(kHomeOrigin);
    if (!uri || _wcsnicmp(uri, kHomeOrigin, n) != 0) return false;
    wchar_t c = uri[n];
    if (c != 0 && c != L'/' && c != L'?' && c != L'#') return false;   // rejects wasd.localhost.evil.com and :port
    if (rest) *rest = uri + n;
    return true;
}

// True if the request comes from a page of the start page's host.
static bool AskedByHome(ICoreWebView2WebResourceRequest* req) {
    ComPtr<ICoreWebView2HttpRequestHeaders> headers;
    LPWSTR raw = nullptr;
    if (FAILED(req->get_Headers(&headers)) || !headers || FAILED(headers->GetHeader(L"Referer", &raw)) || !raw) return false;
    bool home = IsHomeUrl(raw);
    CoTaskMemFree(raw);
    return home;
}
static void ServeHome(ICoreWebView2WebResourceRequestedEventArgs* args, bool background = false) {
    ComPtr<ICoreWebView2WebResourceRequest> req;
    args->get_Request(&req);
    LPWSTR uriRaw = nullptr;
    req->get_Uri(&uriRaw);
    std::wstring uri = uriRaw ? uriRaw : L"";
    CoTaskMemFree(uriRaw);

    std::wstring path;
    if (!IsHomeUrl(uri.c_str(), &path)) return;
    size_t q = path.find_first_of(L"?#");
    if (q != std::wstring::npos) path.resize(q);

    std::string body;
    std::wstring headers;
    int code = 200;
    if (path.empty() || path == L"/") {
        HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(101), RT_RCDATA);
        HGLOBAL mem = res ? LoadResource(nullptr, res) : nullptr;
        if (mem) body.assign((const char*)LockResource(mem), SizeofResource(nullptr, res));
        headers = L"Content-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nContent-Security-Policy: frame-ancestors 'none'";
    } else if (path == L"/push.html" && background) {   // only for the hidden view
        HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(102), RT_RCDATA);
        HGLOBAL mem = res ? LoadResource(nullptr, res) : nullptr;
        if (mem) body.assign((const char*)LockResource(mem), SizeofResource(nullptr, res));
        headers = L"Content-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\nContent-Security-Policy: frame-ancestors 'none'";
    } else if ((path.rfind(L"/siteicons/", 0) == 0 || path.rfind(L"/thumbs/", 0) == 0) && !AskedByHome(req.Get())) {
        code = 404;   // only for the start page
    } else if (path.rfind(L"/siteicons/", 0) == 0) {
        std::wstring name = path.substr(11);
        if (SafeFileName(name) && ReadFileBytes(g_dataDir + L"\\siteicons\\" + name, body)) headers = L"Content-Type: image/png\r\nCache-Control: no-store";
        else code = 404;
    } else if (path.rfind(L"/thumbs/", 0) == 0) {
        wchar_t name[MAX_PATH];
        DWORD n = MAX_PATH;
        std::wstring enc = path.substr(8);
        if (SUCCEEDED(UrlUnescapeW(enc.data(), name, &n, 0)) && SafeFileName(name) &&
            ReadFileBytes(g_thumbDir + L"\\" + name, body))
            headers = std::wstring(L"Content-Type: ") + MimeOf(name) + L"\r\nCache-Control: no-store";
        else code = 404;
    } else {
        code = 404;
    }

    ComPtr<IStream> stream;
    if (code == 200) stream.Attach(SHCreateMemStream((const BYTE*)body.data(), (UINT)body.size()));
    ComPtr<ICoreWebView2WebResourceResponse> resp;
    g_env->CreateWebResourceResponse(stream.Get(), code, code == 200 ? L"OK" : L"Not Found", headers.c_str(), &resp);
    args->put_Response(resp.Get());
}

// ---------- window ----------

static void ShowFullscreenHint(bool on);
static void ResizeWebView();
static void SetFullscreen(bool on) {
    if (on == g_fullscreen) return;
    g_fullscreen = on;
    ShowFullscreenHint(on);
    LONG_PTR style = GetWindowLongPtrW(g_hwnd, GWL_STYLE);
    if (on) {
        GetWindowPlacement(g_hwnd, &g_savedPlacement);
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(g_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    } else {
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        SetWindowPlacement(g_hwnd, &g_savedPlacement);
        SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    CaptionChanged();
    ResizeWebView();
}

static void ResizeWebView() {
    if (!g_controller) return;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    rc.top = min(rc.bottom, (LONG)CaptionH());
    g_controller->put_Bounds(rc);
    PlaceSettings();
}

static void Fail(const wchar_t* what, HRESULT hr) {
    wchar_t msg[512];
    swprintf_s(msg, L"%s\n0x%08X", what, (unsigned)hr);
    MessageBoxW(g_hwnd, msg, L"WASD Launcher", MB_ICONERROR);
    PostQuitMessage(1);
}

static bool OnHomePage() {
    LPWSTR src = nullptr;
    bool home = false;
    if (g_webview && SUCCEEDED(g_webview->get_Source(&src)) && src) {
        home = IsHomeUrl(src);
        CoTaskMemFree(src);
    }
    return home;
}

static const CLSID kPngEncoder = { 0x557cf406, 0x1a04, 0x11d3, { 0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e } };
static void StartGdiplus() {
    static bool started = false;
    if (started) return;
    Gdiplus::GdiplusStartupInput in; ULONG_PTR token = 0; Gdiplus::GdiplusStartup(&token, &in, nullptr);
    started = true;
}

// ---- Shortcuts of a bookmark (desktop, Start menu) ----
// The shortcut starts the launcher with --bookmark=<id>.
// Its icon is the cover cut to a square, saved as data\icons\<id>.ico (PNG 256, 48 and 32 px).
static bool PngOfSize(Gdiplus::Bitmap& src, int size, std::string& out) {
    int w = (int)src.GetWidth(), h = (int)src.GetHeight(), side = w < h ? w : h;
    Gdiplus::Bitmap dst(size, size, PixelFormat32bppARGB);
    {
        Gdiplus::Graphics g(&dst);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
        g.DrawImage(&src, Gdiplus::Rect(0, 0, size, size), (w - side) / 2, (h - side) / 2, side, side, Gdiplus::UnitPixel);
    }
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || dst.Save(stream.Get(), &kPngEncoder, nullptr) != Gdiplus::Ok) return false;
    HGLOBAL mem = nullptr; STATSTG st{};
    if (FAILED(GetHGlobalFromStream(stream.Get(), &mem)) || FAILED(stream->Stat(&st, STATFLAG_NONAME))) return false;
    const char* p = (const char*)GlobalLock(mem);
    if (!p) return false;
    out.assign(p, (size_t)st.cbSize.QuadPart);
    GlobalUnlock(mem);
    return !out.empty();
}
// ---- A little JSON reading (the list of bookmarks, a site's manifest) ----
static size_t JsonSkip(const std::string& s, size_t i) {   // the index after the value that starts at i
    while (i < s.size() && isspace((unsigned char)s[i])) i++;
    if (i >= s.size()) return i;
    if (s[i] == '"') { for (i++; i < s.size() && s[i] != '"'; i++) if (s[i] == '\\') i++; return i < s.size() ? i + 1 : s.size(); }
    if (s[i] == '{' || s[i] == '[') {
        int depth = 0;
        for (; i < s.size(); i++) {
            if (s[i] == '"') { i = JsonSkip(s, i) - 1; continue; }
            if (s[i] == '{' || s[i] == '[') depth++;
            else if ((s[i] == '}' || s[i] == ']') && --depth == 0) return i + 1;
        }
        return s.size();
    }
    while (i < s.size() && s[i] != ',' && s[i] != '}' && s[i] != ']' && !isspace((unsigned char)s[i])) i++;
    return i;
}
// The value of a key of the object at `at`: [first, last) of its text.
static bool JsonMember(const std::string& s, size_t at, const char* key, size_t& first, size_t& last) {
    while (at < s.size() && isspace((unsigned char)s[at])) at++;
    if (at >= s.size() || s[at] != '{') return false;
    for (size_t i = at + 1;;) {
        while (i < s.size() && (isspace((unsigned char)s[i]) || s[i] == ',')) i++;
        if (i >= s.size() || s[i] != '"') return false;
        size_t keyEnd = JsonSkip(s, i);
        if (keyEnd < i + 2) return false;
        std::string k = s.substr(i + 1, keyEnd - i - 2);
        i = keyEnd;
        while (i < s.size() && (isspace((unsigned char)s[i]) || s[i] == ':')) i++;
        size_t end = JsonSkip(s, i);
        if (end <= i) return false;
        if (k == key) { first = i; last = end; return true; }
        i = end;
    }
}
static std::string JsonText(const std::string& s, size_t first, size_t last) {   // a string value, read
    std::string o;
    if (last < first + 2 || last > s.size() || s[first] != '"') return o;
    for (size_t i = first + 1; i + 1 < last; i++) {
        if (s[i] != '\\') { o += s[i]; continue; }
        char c = s[++i];
        if (c == 'n') o += '\n';
        else if (c == 't' || c == 'r' || c == 'b' || c == 'f') o += ' ';
        else if (c == 'u' && i + 4 < last) { wchar_t w[2] = { (wchar_t)strtoul(s.substr(i + 1, 4).c_str(), nullptr, 16), 0 }; o += ToUtf8(w); i += 4; }
        else o += c;
    }
    return o;
}
static std::string JsonTextOf(const std::string& s, size_t object, const char* key) {
    size_t a = 0, b = 0;
    return JsonMember(s, object, key, a, b) ? JsonText(s, a, b) : std::string();
}
// The starts of the objects of the array at `at`.
static std::vector<size_t> JsonObjects(const std::string& s, size_t at) {
    std::vector<size_t> out;
    while (at < s.size() && isspace((unsigned char)s[at])) at++;
    if (at >= s.size() || s[at] != '[') return out;
    for (size_t i = at + 1; i < s.size();) {
        while (i < s.size() && (isspace((unsigned char)s[i]) || s[i] == ',')) i++;
        if (i >= s.size() || s[i] == ']') break;
        if (s[i] == '{') out.push_back(i);
        size_t end = JsonSkip(s, i);
        if (end <= i) break;
        i = end;
    }
    return out;
}
// A bookmark of the saved list: its address and where its cover came from ("none" without a cover).
static bool FindBookmark(const std::wstring& id, std::wstring& url, std::wstring& src) {
    std::string data, want = ToUtf8(id);
    if (!ReadFileBytes(g_dataDir + L"\\bookmarks.json", data)) return false;
    size_t at = data.find_first_of("{["), a = 0, b = 0;
    if (at == std::string::npos) return false;
    if (data[at] == '{') { if (!JsonMember(data, at, "bookmarks", a, b)) return false; at = a; }
    for (size_t o : JsonObjects(data, at)) {
        if (JsonTextOf(data, o, "id") != want) continue;
        url = FromUtf8(JsonTextOf(data, o, "url"));
        src = JsonTextOf(data, o, "file").empty() ? L"none" : FromUtf8(JsonTextOf(data, o, "src"));
        size_t a2 = 0, b2 = 0;
        g_playTheme = FromUtf8(JsonTextOf(data, o, "theme"));
        g_playNeedsApp = !JsonMember(data, o, "app", a2, b2);
        return !url.empty();
    }
    return false;
}

// The options kept with a bookmark in the list, read when the launcher starts on that bookmark.
static void ReadBookmarkOptions(const std::wstring& id) {
    std::string data, want = ToUtf8(id);
    if (!SafeFileName(id + L".x") || !ReadFileBytes(g_dataDir + L"\\bookmarks.json", data)) return;
    size_t at = data.find_first_of("{["), a = 0, b = 0;
    if (at == std::string::npos) return;
    if (data[at] == '{') { if (!JsonMember(data, at, "bookmarks", a, b)) return; at = a; }
    for (size_t o : JsonObjects(data, at)) {
        if (JsonTextOf(data, o, "id") != want) continue;
        SetBookmarkSize(id, JsonMember(data, o, "win", a, b));
        SetBookmarkLast(id, JsonMember(data, o, "last", a, b));
        if (JsonMember(data, o, "nofs", a, b)) g_noSiteFullscreen.insert(id);
        g_private = JsonMember(data, o, "incog", a, b);
        if (JsonMember(data, o, "bg", a, b)) g_runsHidden.insert(id);
        if (JsonMember(data, o, "tray", a, b)) SetTrayFor(id, FromUtf8(JsonTextOf(data, o, "tray")));
        return;
    }
}

// ---- The icon of a site ----
// Kept as data\siteicons\<host>.png. Search order: manifest icons, page icons, /favicon.ico.
// Fetched when a bookmark is added, or when a site without one shows a notification or gets a shortcut.
// SVG and WebP are skipped.
static std::wstring OriginOfUrl(const std::wstring& url);
static std::wstring SiteIconName(const std::wstring& url) {
    std::wstring name = HostOfUrl(url.c_str());
    for (auto& c : name) { c = towlower(c); if (c == L':' || c == L'[' || c == L']') c = L'_'; }
    name += L".png";
    return SafeFileName(name) ? name : L"";
}
static std::wstring SiteIconOf(const std::wstring& url) {   // the file, if there is one
    std::wstring name = SiteIconName(url);
    if (name.empty()) return L"";
    std::wstring path = g_dataDir + L"\\siteicons\\" + name;
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES ? path : L"";
}
struct IconCand { std::wstring url; int rank; };
static int IconRank(const std::string& sizes, int unknown) {   // prefer the smallest picture of 128 px or more, else the largest
    int best = 0;
    auto rank = [](int v) { return v >= 128 ? v : 100000 - v; };
    for (size_t i = 0; i < sizes.size();) {
        if (!isdigit((unsigned char)sizes[i])) { i++; continue; }
        int v = atoi(sizes.c_str() + i);
        while (i < sizes.size() && !isspace((unsigned char)sizes[i])) i++;
        if (v > 0 && (!best || rank(v) < rank(best))) best = v;
    }
    return rank(best ? best : unknown);
}
static bool IsSvg(const std::string& type, const std::string& url) {
    std::string u = Lower(url.substr(0, url.find_first_of("?#")));
    return Lower(type).find("svg") != std::string::npos || (u.size() > 4 && u.compare(u.size() - 4, 4, ".svg") == 0);
}
static bool SaveSiteIcon(const std::wstring& url, const std::wstring& path) {
    std::string bytes, png;
    if (!HttpGet(url, bytes, 2 * 1024 * 1024, 5000) || bytes.empty()) return false;
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream((const BYTE*)bytes.data(), (UINT)bytes.size()));
    if (!stream) return false;
    std::unique_ptr<Gdiplus::Bitmap> bmp(Gdiplus::Bitmap::FromStream(stream.Get()));
    if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok || bmp->GetWidth() < 16 || bmp->GetHeight() < 16) return false;
    int side = (int)(bmp->GetWidth() < bmp->GetHeight() ? bmp->GetWidth() : bmp->GetHeight());
    return PngOfSize(*bmp, side > 256 ? 256 : side, png) && WriteFileAtomic(path, png);
}
static std::mutex g_iconLock;
static std::set<std::wstring> g_iconTried;   // sites asked in this run
// On a worker thread. html is the page if the caller has it. True when the site has an icon file afterwards.
static bool EnsureSiteIcon(const std::wstring& pageUrl, const std::string* html, bool force) {
    std::wstring name = SiteIconName(pageUrl), origin = OriginOfUrl(pageUrl);
    if (name.empty() || origin.empty()) return false;
    std::wstring path = g_dataDir + L"\\siteicons\\" + name;
    bool have = GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
    {
        std::lock_guard<std::mutex> lock(g_iconLock);
        if (!force && (have || g_iconTried.count(name))) return have;
        g_iconTried.insert(name);
    }
    std::string page;
    if (!html && HttpGet(pageUrl, page, 1u << 20, 6000)) html = &page;
    std::vector<IconCand> fromManifest, fromPage;
    std::wstring manifestUrl;
    if (html) {
        std::string low = Lower(*html);
        for (size_t pos = 0; (pos = low.find("<link", pos)) != std::string::npos;) {
            size_t end = low.find('>', pos);
            if (end == std::string::npos) break;
            std::string tag = html->substr(pos, end - pos), lt = low.substr(pos, end - pos);
            pos = end;
            std::string rel = " " + Lower(TagAttr(tag, lt, "rel")) + " ", href = DecodeEntities(TagAttr(tag, lt, "href"));
            if (href.empty()) continue;
            if (rel.find(" manifest ") != std::string::npos) { if (manifestUrl.empty()) manifestUrl = ResolveUrl(pageUrl, FromUtf8(href)); continue; }
            bool apple = rel.find(" apple-touch-icon") != std::string::npos;
            if (!apple && rel.find(" icon ") == std::string::npos) continue;
            if (IsSvg(TagAttr(tag, lt, "type"), href)) continue;
            fromPage.push_back({ ResolveUrl(pageUrl, FromUtf8(href)), IconRank(TagAttr(tag, lt, "sizes"), apple ? 180 : 32) });
        }
    }
    std::string manifest;
    if (!manifestUrl.empty() && HttpGet(manifestUrl, manifest, 512 * 1024, 5000)) {
        size_t at = manifest.find('{'), a = 0, b = 0;
        if (at != std::string::npos && JsonMember(manifest, at, "icons", a, b))
            for (size_t o : JsonObjects(manifest, a)) {
                std::string src = JsonTextOf(manifest, o, "src"), purpose = Lower(JsonTextOf(manifest, o, "purpose"));
                if (src.empty() || IsSvg(JsonTextOf(manifest, o, "type"), src) || purpose == "monochrome") continue;
                bool plain = purpose.empty() || purpose.find("any") != std::string::npos;   // "maskable" icons go last
                fromManifest.push_back({ ResolveUrl(manifestUrl, FromUtf8(src)), IconRank(JsonTextOf(manifest, o, "sizes"), 64) + (plain ? 0 : 200000) });
            }
    }
    auto better = [](const IconCand& x, const IconCand& y) { return x.rank < y.rank; };
    std::stable_sort(fromManifest.begin(), fromManifest.end(), better);
    std::stable_sort(fromPage.begin(), fromPage.end(), better);
    if (fromManifest.size() > 3) fromManifest.resize(3);
    if (fromPage.size() > 3) fromPage.resize(3);
    fromManifest.insert(fromManifest.end(), fromPage.begin(), fromPage.end());
    fromManifest.push_back({ origin + L"/favicon.ico", 0 });
    CreateDirectoryW((g_dataDir + L"\\siteicons").c_str(), nullptr);
    for (auto& c : fromManifest)
        if (_wcsnicmp(c.url.c_str(), L"http", 4) == 0 && SaveSiteIcon(c.url, path)) return true;
    return have;
}

// Name, start address and color from the site's manifest. "" if there is no manifest or it cannot be read.
static std::wstring AppInfoOf(const std::wstring& pageUrl, const std::string& html) {
    std::string low = Lower(html), m;
    std::wstring manifestUrl;
    for (size_t pos = 0; manifestUrl.empty() && (pos = low.find("<link", pos)) != std::string::npos;) {
        size_t end = low.find('>', pos);
        if (end == std::string::npos) break;
        std::string tag = html.substr(pos, end - pos), lt = low.substr(pos, end - pos);
        pos = end;
        std::string rel = " " + Lower(TagAttr(tag, lt, "rel")) + " ", href = DecodeEntities(TagAttr(tag, lt, "href"));
        if (!href.empty() && rel.find(" manifest ") != std::string::npos) manifestUrl = ResolveUrl(pageUrl, FromUtf8(href));
    }
    size_t at = 0;
    if (manifestUrl.empty() || !HttpGet(manifestUrl, m, 512 * 1024, 5000) || (at = m.find('{')) == std::string::npos) return L"";
    auto text = [&](const char* key) { return FromUtf8(JsonTextOf(m, at, key)).substr(0, 300); };
    auto addr = [&](const char* key) { std::wstring v = text(key); return v.empty() ? v : ResolveUrl(manifestUrl, v); };
    return L"{\"name\":" + JsonStr(text("name")) + L",\"short\":" + JsonStr(text("short_name")) + L",\"start\":" + JsonStr(addr("start_url")) +
           L",\"scope\":" + JsonStr(addr("scope")) + L",\"theme\":" + JsonStr(text("theme_color")) + L"}";
}

// The same from inside the engine while the site is open: the page gives its manifest and icons.
// Works behind a visitor check and for SVG, WebP, AVIF. The icon replaces the one made above (<host>.done).
// Also returns the page's og:image for a bookmark without a cover.
static const wchar_t* kPageInfoScript = LR"JS((async (wantIcon, wantCover, wantApp) => {
  const out = {};
  const load = (url, cors) => new Promise((ok, no) => { const i = new Image(); if (cors) i.crossOrigin = 'anonymous'; i.onload = () => ok(i); i.onerror = () => no(new Error('load')); setTimeout(() => no(new Error('slow')), 8000); i.src = url; });
  const draw = async (url, vector, cover) => {
    for (const cors of [true, false]) {
      try {
        const img = await load(url, cors), w = img.naturalWidth || 256, h = img.naturalHeight || 256, c = document.createElement('canvas'), g = c.getContext('2d');
        if (cover) {
          if (w < 200 || h < 120) return '';
          const k = Math.min(1, 1280 / w);
          c.width = Math.round(w * k); c.height = Math.round(h * k);
          g.fillStyle = '#fff'; g.fillRect(0, 0, c.width, c.height);
          g.drawImage(img, 0, 0, c.width, c.height);
          return c.toDataURL('image/jpeg', 0.88);
        }
        const side = vector ? 256 : Math.max(16, Math.min(256, Math.max(w, h))), k = Math.min(side / w, side / h);
        c.width = c.height = side;
        g.drawImage(img, (side - w * k) / 2, (side - h * k) / 2, w * k, h * k);
        return c.toDataURL('image/png');
      } catch (e) {}
    }
    return '';
  };
  const web = (u, base) => { try { const x = new URL(u, base || document.baseURI); return /^https?:$/.test(x.protocol) ? x.href : ''; } catch (e) { return ''; } };
  const link = document.querySelector('link[rel~="manifest" i]');
  let manifest = null;
  if ((wantIcon || wantApp) && link && link.href) try { manifest = await (await fetch(link.href, { credentials: link.crossOrigin === 'use-credentials' ? 'include' : 'same-origin' })).json(); } catch (e) {}
  if (wantApp) {
    const m = manifest && typeof manifest === 'object' ? manifest : {}, text = v => typeof v === 'string' ? v.slice(0, 300) : '';
    const color = document.querySelector('meta[name="theme-color" i]');
    out.app = JSON.stringify({ name: text(m.name), short: text(m.short_name), start: text(m.start_url) && web(m.start_url, link.href), scope: text(m.scope) && web(m.scope, link.href), theme: text(m.theme_color) || (color ? text(color.getAttribute('content')) : '') });
  }
  if (wantIcon) {
    const score = v => v >= 128 ? v : 100000 - v;   // prefer the smallest picture of 128 px or more, else the largest
    const sized = (sizes, unknown) => { let best = 0; for (const m of String(sizes || '').matchAll(/(\d+)x\d+/gi)) if (!best || score(+m[1]) < score(best)) best = +m[1]; return score(best || unknown); };
    const isVector = (type, url, sizes) => /svg/i.test(type || '') || /\.svg([?#]|$)/i.test(url) || /\bany\b/i.test(sizes || '');
    const cands = [];
    if (manifest) try {
      const m = manifest;
      for (const i of Array.isArray(m.icons) ? m.icons : []) {
        const url = web(i && i.src, link.href), purpose = String(i && i.purpose || 'any').toLowerCase().split(/\s+/);
        if (!url || (!purpose.includes('any') && !purpose.includes('maskable'))) continue;
        const vector = isVector(i.type, url, i.sizes);
        cands.push({ url, vector, rank: (vector ? 256 : sized(i.sizes, 64)) + (purpose.includes('any') ? 0 : 200000) });   // "maskable" icons go last
      }
    } catch (e) {}
    for (const l of document.querySelectorAll('link[rel~="icon" i], link[rel^="apple-touch-icon" i]')) {
      const url = web(l.getAttribute('href') || ''), apple = /apple/i.test(l.rel), sizes = l.getAttribute('sizes');
      if (url) { const vector = isVector(l.type, url, sizes); cands.push({ url, vector, rank: 300000 + (vector ? 256 : sized(sizes, apple ? 180 : 32)) }); }
    }
    cands.push({ url: location.origin + '/favicon.ico', vector: false, rank: 900000 });
    cands.sort((a, b) => a.rank - b.rank);
    for (const c of cands.slice(0, 8)) { const data = await draw(c.url, c.vector, false); if (data) { out.icon = data; break; } }
  }
  if (wantCover) {
    const meta = document.querySelector('meta[property="og:image:secure_url" i], meta[property="og:image" i], meta[name="twitter:image" i], meta[name="twitter:image:src" i]');
    const url = meta ? web(meta.getAttribute('content') || '') : '';
    if (url) out.cover = await draw(url, false, true);
  }
  return JSON.stringify(out);
}))JS";
static std::string Unbase64(const std::string& text) {
    std::string out;
    unsigned buf = 0; int bits = 0;
    for (unsigned char c : text) {
        int v = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1;
        if (v < 0) continue;
        buf = (buf << 6) | (unsigned)v; bits += 6;
        if (bits >= 8) { bits -= 8; out += (char)((buf >> bits) & 255); }
    }
    return out;
}
static std::string DataUrlBytes(const std::string& url, const char* type) {   // "data:<type>;base64,..."
    std::string head = std::string("data:") + type + ";base64,";
    return url.compare(0, head.size(), head) == 0 ? Unbase64(url.substr(head.size())) : std::string();
}
static void PostNotes();
static std::set<std::wstring> g_pageAsked;   // sites asked in this run
// The page in the main WebView has loaded (main thread).
static void AskPageInfo() {
    LPWSTR raw = nullptr;
    if (!g_webview || FAILED(g_webview->get_Source(&raw)) || !raw) return;
    std::wstring url = raw; CoTaskMemFree(raw);
    std::wstring name = SiteIconName(url);
    if (name.empty() || OriginOfUrl(url).empty()) return;
    std::wstring base = g_dataDir + L"\\siteicons\\" + name.substr(0, name.size() - 4);
    bool wantIcon = !g_pageAsked.count(name) && GetFileAttributesW((base + L".done").c_str()) == INVALID_FILE_ATTRIBUTES;
    std::wstring playId = !g_playId.empty() && (g_playHost.empty() || _wcsicmp(HostOfUrl(url.c_str()).c_str(), g_playHost.c_str()) == 0) ? g_playId : L"";
    std::wstring coverId = g_playNeedsCover ? playId : L"", appId = g_playNeedsApp ? playId : L"";
    if (!wantIcon && coverId.empty() && appId.empty()) return;
    if (wantIcon) g_pageAsked.insert(name);
    if (!appId.empty()) g_playNeedsApp = false;
    std::wstring expr = std::wstring(kPageInfoScript) + (wantIcon ? L"(true," : L"(false,") + (coverId.empty() ? L"false," : L"true,") + (appId.empty() ? L"false)" : L"true)");
    g_webview->CallDevToolsProtocolMethod(L"Runtime.evaluate", (L"{\"expression\":" + JsonStr(expr) + L",\"awaitPromise\":true,\"returnByValue\":true}").c_str(),
        Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
            [base, coverId, appId](HRESULT hr, LPCWSTR json) -> HRESULT {
                if (FAILED(hr) || !json) return S_OK;
                std::string r = ToUtf8(json);
                size_t a = 0, b = 0, c = 0, d = 0;
                if (!JsonMember(r, 0, "result", a, b) || !JsonMember(r, a, "value", c, d)) return S_OK;
                std::string info = JsonText(r, c, d);
                std::string icon = DataUrlBytes(JsonTextOf(info, 0, "icon"), "image/png"), cover = DataUrlBytes(JsonTextOf(info, 0, "cover"), "image/jpeg");
                std::string app = JsonTextOf(info, 0, "app");
                if (!appId.empty() && app.size() > 1 && app.find_first_of("\t\r\n") == std::string::npos) {
                    AddPending(L"{\"app\":" + JsonStr(appId) + L",\"data\":" + JsonStr(FromUtf8(app)) + L"}");
                }
                CreateDirectoryW((g_dataDir + L"\\siteicons").c_str(), nullptr);
                if (icon.size() > 100 && WriteFileAtomic(base + L".png", icon)) { WriteFileAtomic(base + L".done", "1"); PostNotes(); LoadNavIcon(); }
                if (cover.size() > 1000 && !coverId.empty() && coverId == g_playId) {
                    std::lock_guard<std::mutex> lock(g_coverLock);
                    DeleteThumbsOf(coverId);
                    if (WriteFileAtomic(g_thumbDir + L"\\" + coverId + L".jpg", cover)) {
                        g_frameIds.erase(coverId);
                        AddPending(L"{\"cover\":" + JsonStr(coverId) + L",\"src\":\"meta\",\"file\":" + JsonStr(coverId + L".jpg") + L"}");
                        g_playNeedsCover = false;
                        KillTimer(g_hwnd, kCoverTimer);
                    }
                }
                return S_OK;
            }).Get());
}

// The .lnk files of the bookmarks: data\shortcuts.json, [{"id": ..., "path": ...}].
static const wchar_t* kShortcutsFile = L"\\shortcuts.json";
struct ShortcutRec { std::wstring id, path; };
static std::vector<ShortcutRec> LoadShortcuts() {
    std::vector<ShortcutRec> list;
    std::string d;
    if (!ReadFileBytes(g_dataDir + kShortcutsFile, d)) return list;
    size_t at = d.find('[');
    if (at != std::string::npos) for (size_t o : JsonObjects(d, at)) {
        ShortcutRec r{ FromUtf8(JsonTextOf(d, o, "id")), FromUtf8(JsonTextOf(d, o, "path")) };
        if (!r.id.empty() && !r.path.empty()) list.push_back(r);
    }
    return list;
}
static void SaveShortcuts(const std::vector<ShortcutRec>& list) {
    std::wstring out = L"[";
    for (auto& r : list) out += std::wstring(out.size() > 1 ? L",\n" : L"\n") + L"{\"id\":" + JsonStr(r.id) + L",\"path\":" + JsonStr(r.path) + L"}";
    WriteFileAtomic(g_dataDir + kShortcutsFile, ToUtf8(out + L"\n]\n"));
}
static void RememberShortcut(const std::wstring& id, const std::wstring& path) {
    DataLock lock(L"shortcuts");   // the file is also rewritten on a worker thread
    std::vector<ShortcutRec> list = LoadShortcuts();
    for (auto& r : list) if (r.id == id && r.path == path) return;
    list.push_back({ id, path });
    SaveShortcuts(list);
}
static void DeleteShortcutsOf(const std::wstring& id) {
    DataLock lock(L"shortcuts");
    std::vector<ShortcutRec> list = LoadShortcuts(), left;
    if (list.empty()) return;
    for (auto& r : list) {
        if (r.id != id) { left.push_back(r); continue; }
        ComPtr<IShellLinkW> link;   // only if it is still that shortcut
        ComPtr<IPersistFile> file;
        wchar_t args[512]{};
        if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) && SUCCEEDED(link.As(&file)) &&
            SUCCEEDED(file->Load(r.path.c_str(), STGM_READ)) && SUCCEEDED(link->GetArguments(args, 512)) && L"--bookmark=" + id == args) {
            file.Reset(); link.Reset();
            DeleteFileW(r.path.c_str());
            SHChangeNotify(SHCNE_DELETE, SHCNF_PATHW, r.path.c_str(), nullptr);
        }
    }
    SaveShortcuts(left);
}
static bool SafeId(const std::wstring& id) {
    if (id.empty() || id.size() > 40) return false;
    for (wchar_t c : id) if (!iswalnum(c) && c != L'-' && c != L'_') return false;
    return true;
}

// Shortcut icon: the site's icon, else the bookmark's cover.
static std::wstring BookmarkIcon(const std::wstring& id, const std::wstring& file, const std::wstring& url) {
    std::wstring from = SiteIconOf(url);
    if (from.empty() && !file.empty() && SafeFileName(file)) from = g_thumbDir + L"\\" + file;
    if (from.empty()) return L"";
    StartGdiplus();
    Gdiplus::Bitmap cover(from.c_str());
    if (cover.GetLastStatus() != Gdiplus::Ok || cover.GetWidth() == 0 || cover.GetHeight() == 0) return L"";
    static const int sizes[] = { 256, 48, 32 };
    std::string pics[3], ico;
    for (int i = 0; i < 3; i++) if (!PngOfSize(cover, sizes[i], pics[i])) return L"";
    auto put16 = [&](unsigned v) { ico += (char)(v & 255); ico += (char)(v >> 8 & 255); };
    auto put32 = [&](unsigned v) { put16(v & 0xffff); put16(v >> 16); };
    put16(0); put16(1); put16(3);
    unsigned at = 6 + 3 * 16;
    for (int i = 0; i < 3; i++) {
        ico += (char)(sizes[i] & 255); ico += (char)(sizes[i] & 255); ico += (char)0; ico += (char)0;   // 256 is written as 0
        put16(1); put16(32); put32((unsigned)pics[i].size()); put32(at);
        at += (unsigned)pics[i].size();
    }
    for (int i = 0; i < 3; i++) ico += pics[i];
    CreateDirectoryW((g_dataDir + L"\\icons").c_str(), nullptr);
    std::wstring path = g_dataDir + L"\\icons\\" + id + L".ico";
    return WriteFileAtomic(path, ico) ? path : L"";
}
// Shortcut file name: the bookmark's title. The nine characters a file name cannot hold
// are replaced by look-alikes.
static std::wstring ShortcutName(std::wstring title) {
    static const wchar_t bad[] = L"\\/:*?\"<>|", like[] = L"\u29F5\u2215\uA789\u2217\uFF1F\u201D\u2039\u203A\u2223";
    for (auto& c : title) {
        const wchar_t* at = c ? wcschr(bad, c) : nullptr;
        if (at) c = like[at - bad]; else if (c < 32) c = L' ';
    }
    if (title.size() > 150) title.resize(150);
    while (!title.empty() && (title.back() == L' ' || title.back() == L'.')) title.pop_back();
    while (!title.empty() && title.front() == L' ') title.erase(0, 1);
    return title.empty() ? L"WASD Launcher" : title;
}
static bool MakeShortcut(const std::wstring& where, const std::wstring& id, const std::wstring& file, const std::wstring& url, std::wstring title) {
    if (!SafeId(id)) return false;
    title = ShortcutName(title);
    PWSTR dir = nullptr;
    if (FAILED(SHGetKnownFolderPath(where == L"start" ? FOLDERID_Programs : FOLDERID_Desktop, 0, nullptr, &dir)) || !dir) return false;
    std::wstring path = std::wstring(dir) + L"\\" + title + L".lnk";
    CoTaskMemFree(dir);
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring folder = exe; folder.erase(folder.find_last_of(L'\\'));
    std::wstring icon = BookmarkIcon(id, file, url);
    ComPtr<IShellLinkW> link;
    ComPtr<IPersistFile> saver;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link))) || FAILED(link.As(&saver))) return false;
    link->SetPath(exe);
    link->SetArguments((L"--bookmark=" + id).c_str());
    link->SetWorkingDirectory(folder.c_str());
    link->SetDescription(title.c_str());
    link->SetIconLocation(icon.empty() ? exe : icon.c_str(), 0);
    if (FAILED(saver->Save(path.c_str(), TRUE))) return false;
    RememberShortcut(id, path);
    SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, path.c_str(), nullptr);   // tell the shell to redraw a changed icon
    return true;
}
// Rename the shortcuts of a renamed bookmark.
static void RenameShortcuts(const std::wstring& id, const std::wstring& title) {
    if (!SafeId(id)) return;
    DataLock lock(L"shortcuts");
    std::vector<ShortcutRec> list = LoadShortcuts();
    std::wstring name = ShortcutName(title);
    bool changed = false;
    for (auto& r : list) {
        if (r.id != id) continue;
        size_t slash = r.path.find_last_of(L'\\');
        std::wstring to = slash == std::wstring::npos ? L"" : r.path.substr(0, slash + 1) + name + L".lnk";
        bool same = _wcsicmp(to.c_str(), r.path.c_str()) == 0;   // same file, only letter case differs
        if (!to.empty() && to != r.path && GetFileAttributesW(r.path.c_str()) != INVALID_FILE_ATTRIBUTES &&
            (same || GetFileAttributesW(to.c_str()) == INVALID_FILE_ATTRIBUTES) && MoveFileW(r.path.c_str(), to.c_str())) {
            SHChangeNotify(SHCNE_RENAMEITEM, SHCNF_PATHW, r.path.c_str(), to.c_str());
            r.path = to;
            changed = true;
        }
    }
    if (changed) SaveShortcuts(list);
}

// ---- Notification list ----
// Every notification is kept in data\notifications.json (the newest 100), shown on the home page.
// "notify" in settings.json says how a new one is shown: "app" = the launcher's window, "windows" = a
// Windows notification, "list" = only the list.
static std::wstring OriginOfUrl(const std::wstring& url);
static std::wstring MainOrigin();
namespace wun = ABI::Windows::UI::Notifications;
namespace wdx = ABI::Windows::Data::Xml::Dom;
struct NoteRec {
    long long id = 0;                          // also its time, milliseconds since 1970
    bool read = false, relayed = false;        // came as a push message through push.html
    std::wstring origin, tag, title, body;     // the site's address
    std::wstring icon;                         // address of the picture the site gave with it, if any
    std::wstring app;                          // the Windows id it was shown under (the launcher's or the site's own)
    bool silent = false, sticky = false;       // what the site asked for (not kept in the file)
    ComPtr<ICoreWebView2Notification> note;    // set while the program runs, a click can be reported to the site
    ComPtr<wun::IToastNotification> win;       // the Windows notification, if it was shown that way
};
static std::vector<NoteRec> g_notes;           // oldest first
static std::wstring g_notify = L"app";
static std::wstring g_noteClicked;             // site whose notification was clicked: its worker may open one page of it
static ULONGLONG g_noteClickedAt = 0;
static std::wstring g_noteWaits;               // site to open if the clicked notification's worker opens nothing
static const wchar_t* kNotesFile = L"\\notifications.json";
static const wchar_t* kAppId = L"WASDFly.WASDLauncher";
static const size_t kMaxNotes = 100;

static void SaveNotes() {
    std::wstring out = L"[";
    for (auto& r : g_notes)
        out += std::wstring(out.size() > 1 ? L",\n" : L"\n") + L"{\"id\":" + std::to_wstring(r.id) + L",\"read\":" + (r.read ? L"true" : L"false") +
               L",\"relayed\":" + (r.relayed ? L"true" : L"false") + L",\"origin\":" + JsonStr(r.origin) + L",\"tag\":" + JsonStr(r.tag) +
               L",\"title\":" + JsonStr(r.title) + L",\"body\":" + JsonStr(r.body) + L",\"icon\":" + JsonStr(r.icon) + L"}";
    WriteFileAtomic(g_dataDir + kNotesFile, ToUtf8(out + L"\n]\n"));
    TellOthers(3);
}
static void ParseNotes(const std::string& data, std::vector<NoteRec>& out) {
    size_t at = data.find('[');
    if (at != std::string::npos) for (size_t o : JsonObjects(data, at)) {
        NoteRec r;
        size_t a = 0, b = 0;
        if (JsonMember(data, o, "id", a, b)) r.id = _atoi64(data.c_str() + a);
        r.read = JsonTrue(data, o, "read"); r.relayed = JsonTrue(data, o, "relayed");
        r.origin = FromUtf8(JsonTextOf(data, o, "origin")); r.tag = FromUtf8(JsonTextOf(data, o, "tag"));
        r.title = FromUtf8(JsonTextOf(data, o, "title")); r.body = FromUtf8(JsonTextOf(data, o, "body")); r.icon = FromUtf8(JsonTextOf(data, o, "icon"));
        if (r.id > 0) out.push_back(r);
    }
    if (g_notes.size() > kMaxNotes) g_notes.erase(g_notes.begin(), g_notes.end() - kMaxNotes);
}
// Another launcher saved the list: take it, keeping what this one holds for the notes both know.
static void SyncNotes() {
    std::string data;
    if (!ReadFileBytes(g_dataDir + kNotesFile, data)) return;
    std::vector<NoteRec> mine;
    mine.swap(g_notes);
    ParseNotes(data, g_notes);
    for (auto& r : g_notes)
        for (auto& m : mine) if (m.id == r.id) { bool read = r.read || m.read; r = m; r.read = read; break; }
}
static void LoadNotes() {
    std::string data;
    g_notify = ReadSettings().notify;
    if (!ReadFileBytes(g_dataDir + kNotesFile, data)) return;
    ParseNotes(data, g_notes);
}
static std::wstring NotesJson() {
    std::wstring j = L"[";
    for (auto& r : g_notes) {
        std::wstring host = HostOfUrl(r.origin.c_str());
        j += (j.size() > 1 ? L"," : L"") + (L"{\"id\":" + std::to_wstring(r.id)) + L",\"read\":" + (r.read ? L"true" : L"false") +
             L",\"host\":" + JsonStr(host.empty() ? r.origin : host) + L",\"title\":" + JsonStr(r.title) + L",\"body\":" + JsonStr(r.body) + L",\"icon\":" + JsonStr(r.icon) + L",\"site\":" + JsonStr(SiteIconOf(r.origin).empty() ? L"" : L"/siteicons/" + SiteIconName(r.origin)) + L"}";
    }
    return j + L"]";
}
static void PostNotes() {
    if (OnHomePage()) g_webview->PostWebMessageAsJson((L"{\"type\":\"notes\",\"notes\":" + NotesJson() + L"}").c_str());
}
static void HideWindowsNote(NoteRec& r);
static void ForgetInWindowsAgain();
static void ForgetInWindowsLater(const std::wstring& tag);
static NoteRec* FindNote(long long id) { for (auto& r : g_notes) if (r.id == id) return &r; return nullptr; }
static long long AddNote(ICoreWebView2Notification* note, const std::wstring& origin, const std::wstring& tag, const std::wstring& title, const std::wstring& body, const std::wstring& icon, bool relayed) {
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    long long id = ((((long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime) - 116444736000000000LL) / 10000;
    if (!g_notes.empty() && id <= g_notes.back().id) id = g_notes.back().id + 1;
    if (!tag.empty())   // same tag of the same site: the new one replaces the old
        for (size_t i = 0; i < g_notes.size(); i++) if (g_notes[i].tag == tag && g_notes[i].origin == origin) { g_notes.erase(g_notes.begin() + i); break; }
    while (g_notes.size() >= kMaxNotes) { HideWindowsNote(g_notes.front()); g_notes.erase(g_notes.begin()); }
    NoteRec r;
    r.id = id; r.relayed = relayed; r.origin = origin; r.tag = tag; r.title = title; r.body = body; r.icon = icon; r.note = note;
    g_notes.push_back(r);
    SaveNotes(); PostNotes();
    return id;
}
static void MarkNoteRead(long long id) {
    NoteRec* r = FindNote(id);
    if (r && !r->read) { r->read = true; SaveNotes(); PostNotes(); }
}
// With "Open bookmarks in new windows" a site that is not the one shown here opens in the window of its bookmark:
// the open one comes to the front, else a new one starts. false: the site has no bookmark, or the option is off.
static bool OpenInOwnWindow(const std::wstring& site, const std::wstring& page) {
    if (!g_newWin || site.empty() || MainOrigin() == site) return false;
    std::string data;
    std::wstring id;
    if (!ReadFileBytes(g_dataDir + L"\\bookmarks.json", data)) return false;
    size_t at = data.find_first_of("{["), a = 0, b = 0;
    if (at == std::string::npos) return false;
    if (data[at] == '{') { if (!JsonMember(data, at, "bookmarks", a, b)) return false; at = a; }
    for (size_t o : JsonObjects(data, at))
        if (OriginOfUrl(FromUtf8(JsonTextOf(data, o, "url"))) == site) { id = FromUtf8(JsonTextOf(data, o, "id")); break; }
    if (id.empty() || !SafeFileName(id + L".x")) return false;
    struct Find { std::wstring app; HWND found; } find{ L"WASDFly.WASDLauncher.Bookmark." + id, nullptr };
    EnumWindows([](HWND w, LPARAM lp) -> BOOL {
        Find* f = (Find*)lp;
        wchar_t cls[64]{};
        ComPtr<IPropertyStore> store;
        static const PROPERTYKEY appId{ { 0x9F4C2855, 0x9F79, 0x4B39, { 0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3 } }, 5 };
        PROPVARIANT v{};
        if (!GetClassNameW(w, cls, 64) || wcscmp(cls, kMainClass) != 0 || FAILED(SHGetPropertyStoreForWindow(w, IID_PPV_ARGS(&store))) || FAILED(store->GetValue(appId, &v))) return TRUE;
        bool same = v.vt == VT_LPWSTR && v.pwszVal && f->app == v.pwszVal;
        PropVariantClear(&v);
        if (same) f->found = w;
        return !same;
    }, (LPARAM)&find);
    if (find.found) {
        PostMessageW(find.found, WM_COMMAND, kTrayOpen, 0);   // out of the tray or the taskbar, to the front
        SetForegroundWindow(find.found);
        return true;
    }
    wchar_t exe[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return false;
    bool plain = !page.empty() && page.find_first_of(L" \t\"") == std::wstring::npos;
    ShellExecuteW(nullptr, L"open", exe, (L"--bookmark=" + id + (plain ? L" --page=" + page : L"") + (g_cmdFlags.empty() ? L"" : L" " + g_cmdFlags)).c_str(), nullptr, SW_SHOWNORMAL);
    return true;
}
// A click on a notification. The site's open page or its worker gets the click,
// otherwise the site is opened.
static void OpenNote(long long id) {
    NoteRec* r = FindNote(id);
    if (!r || !g_webview) return;
    if (!r->read) { r->read = true; SaveNotes(); }
    std::wstring site = OriginOfUrl(r->origin);
    ComPtr<ICoreWebView2Notification> note = r->note;
    bool relayed = r->relayed;
    if (!(note && relayed) && OpenInOwnWindow(site, L"")) { PostNotes(); return; }
    if (!g_newWin || MainOrigin() == site || !(note && relayed)) { ShowMain(); SetForegroundWindow(g_hwnd); }   // a relayed one: its worker says what to open, see "open"
    if (note && relayed) { g_noteClicked = site; g_noteClickedAt = GetTickCount64(); g_noteWaits = site; SetTimer(g_hwnd, kNoteTimer, 2500, nullptr); note->ReportClicked(); }
    else if (note && !site.empty() && MainOrigin() == site) note->ReportClicked();
    else if (!site.empty()) g_webview->Navigate((site + L"/").c_str());
    PostNotes();
}

// ---- Windows notifications ----
// Windows reads the program's name and icon from HKCU\Software\Classes\AppUserModelId\<kAppId>,
// written when the first notification is shown. Clicks arrive only while the program runs.
static ComPtr<wun::IToastNotifier> g_notifier;
static std::wstring XmlText(const std::wstring& s) {
    std::wstring r;
    for (size_t i = 0; i < s.size(); i++) {
        wchar_t c = s[i];
        bool high = c >= 0xD800 && c <= 0xDBFF, low = c >= 0xDC00 && c <= 0xDFFF;
        if (high && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) { r += c; r += s[++i]; continue; }
        if (high || low || c == 0xFFFE || c == 0xFFFF) continue;   // XML has no such characters
        if (c == L'&') r += L"&amp;"; else if (c == L'<') r += L"&lt;"; else if (c == L'>') r += L"&gt;"; else if (c == L'\n' || c == L'\t' || c >= 32) r += c;
    }
    return r;
}
static bool WindowsRegistered() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, (std::wstring(L"Software\\Classes\\AppUserModelId\\") + kAppId).c_str(), 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) return false;
    RegCloseKey(key);
    return true;
}
// A site with an icon is shown under its own name and icon.
// It gets its own id <kAppId>.<host> and registry key.
static std::map<std::wstring, ComPtr<wun::IToastNotifier>> g_notifiers;   // by id
static std::wstring AppKey(const std::wstring& app) { return L"Software\\Classes\\AppUserModelId\\" + app; }
static std::wstring AppIconFile(const std::wstring& app) { return g_dataDir + L"\\appicons\\" + app + L".png"; }
static wun::IToastNotifier* NotifierOf(const std::wstring& app, const std::wstring& name, const std::wstring& icon) {
    using Wrappers::HStringReference;
    auto found = g_notifiers.find(app);
    if (found != g_notifiers.end()) return found->second.Get();
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, AppKey(app).c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return nullptr;
    RegSetValueExW(key, L"DisplayName", 0, REG_SZ, (const BYTE*)name.c_str(), (DWORD)((name.size() + 1) * sizeof(wchar_t)));
    std::wstring shown = AppIconFile(app);   // Windows shows a large icon in inverted colours, so it gets a 48 px copy
    { StartGdiplus(); Gdiplus::Bitmap bmp(icon.c_str()); std::string png;
      CreateDirectoryW((g_dataDir + L"\\appicons").c_str(), nullptr);
      if (bmp.GetLastStatus() != Gdiplus::Ok || !PngOfSize(bmp, 48, png) || !WriteFileAtomic(shown, png)) shown = icon; }
    RegSetValueExW(key, L"IconUri", 0, REG_SZ, (const BYTE*)shown.c_str(), (DWORD)((shown.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    ComPtr<wun::IToastNotificationManagerStatics> mgr;
    ComPtr<wun::IToastNotifier> notifier;
    if (FAILED(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_UI_Notifications_ToastNotificationManager).Get(), IID_PPV_ARGS(&mgr))) ||
        FAILED(mgr->CreateToastNotifierWithId(HStringReference(app.c_str(), (unsigned int)app.size()).Get(), &notifier)) || !notifier) return nullptr;
    g_notifiers[app] = notifier;
    return notifier.Get();
}
static std::wstring SiteAppId(const std::wstring& origin) {
    std::wstring name = SiteIconName(origin);
    return name.empty() ? L"" : std::wstring(kAppId) + L"." + name.substr(0, name.size() - 4);
}
static bool WindowsNotifier() {
    using Wrappers::HStringReference;
    if (g_notifier) return true;
    std::wstring icon = g_dataDir + L"\\icon.png";
    if (GetFileAttributesW(icon.c_str()) == INVALID_FILE_ATTRIBUTES) {
        HRSRC res = FindResourceW(nullptr, MAKEINTRESOURCEW(103), RT_RCDATA);
        HGLOBAL mem = res ? LoadResource(nullptr, res) : nullptr;
        if (mem) WriteFileAtomic(icon, std::string((const char*)LockResource(mem), SizeofResource(nullptr, res)));
    }
    g_notifier = NotifierOf(kAppId, L"WASD Launcher", icon);
    return g_notifier != nullptr;
}
static const wchar_t kWindowsGroup[] = L"site";
static std::vector<std::pair<std::wstring, int>> g_windowsGone;   // "id <newline> tag" to remove from Windows again (ForgetInWindows). Empty tag = all of that id.
static std::wstring WindowsTag(const NoteRec& r) {
    return r.tag.empty() ? std::to_wstring(r.id) : std::to_wstring(std::hash<std::wstring>()(r.origin + L"\n" + r.tag));
}
// The notification picture as a PNG file for Windows (data\noteicons\, named by its address).
// Decoded and saved again, Windows does not read .ico.
static std::wstring NoteIconFile(const std::wstring& url) {
    return g_dataDir + L"\\noteicons\\" + std::to_wstring(std::hash<std::wstring>()(url)) + L".png";
}
static void FetchNoteIcon(const std::wstring& url, const std::wstring& file) {   // on its own thread
    std::string bytes;
    if (!HttpGet(url, bytes, 2 * 1024 * 1024, 5000) || bytes.empty()) return;
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream((const BYTE*)bytes.data(), (UINT)bytes.size()));
    if (!stream) return;
    std::unique_ptr<Gdiplus::Bitmap> bmp(Gdiplus::Bitmap::FromStream(stream.Get()));
    if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok || bmp->GetWidth() == 0) return;
    std::wstring tmp = file + L".tmp";
    if (bmp->Save(tmp.c_str(), &kPngEncoder, nullptr) == Gdiplus::Ok) MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING);
    else DeleteFileW(tmp.c_str());
}
static void DeleteNoteIcons() {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_dataDir + L"\\noteicons\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((g_dataDir + L"\\noteicons\\" + fd.cFileName).c_str()); } while (FindNextFileW(h, &fd));
    FindClose(h);
}
// Step 1: check that Windows can show it, else use the launcher's window. The picture is fetched off the main thread.
static bool ShowWindowsNote(long long id, bool silent, bool sticky) {
    NoteRec* r = FindNote(id);
    if (!r || !WindowsNotifier()) return false;
    wun::NotificationSetting setting = wun::NotificationSetting_Enabled;
    g_notifier->get_Setting(&setting);   // fails for a program without a Start menu shortcut, state unknown
    if (setting != wun::NotificationSetting_Enabled) return false;   // switched off in Windows
    r->silent = silent; r->sticky = sticky;
    std::wstring url = r->icon, file = url.empty() ? L"" : NoteIconFile(url), page = OriginOfUrl(r->origin).empty() ? L"" : OriginOfUrl(r->origin) + L"/";
    CreateDirectoryW((g_dataDir + L"\\noteicons").c_str(), nullptr);
    HWND target = g_hwnd;
    std::thread([id, url, file, page, target] {
        bool had = !SiteIconOf(page).empty(), site = had || (!page.empty() && EnsureSiteIcon(page, nullptr, false));
        if (!url.empty() && GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) FetchNoteIcon(url, file);
        PostMessageW(target, WM_APP_NOTE_WINDOWS, 0, (LPARAM)id);
        if (site && !had) PostMessageW(target, WM_APP_NOTES, 0, 0);
    }).detach();
    return true;
}
// Step 2: the notification. requireInteraction = Windows' "reminder" kind with the system Dismiss button.
static void ToastInstead(long long id);
static bool PostWindowsNote(long long id) {
    using Wrappers::HStringReference;
    NoteRec* r = FindNote(id);
    if (!r || !g_notifier) return false;
    std::wstring host = HostOfUrl(r->origin.c_str()), image, file = r->icon.empty() ? L"" : NoteIconFile(r->icon);
    std::wstring app = kAppId, siteIcon = SiteIconOf(r->origin);
    wun::IToastNotifier* notifier = g_notifier.Get();
    if (!siteIcon.empty() && !host.empty() && !SiteAppId(r->origin).empty())
        if (wun::IToastNotifier* own = NotifierOf(SiteAppId(r->origin), host, siteIcon)) { notifier = own; app = SiteAppId(r->origin); }
    r->app = app;
    if (!file.empty() && GetFileAttributesW(file.c_str()) != INVALID_FILE_ATTRIBUTES) {
        for (auto& c : file) if (c == L'\\') c = L'/';
        image = L"<image placement=\"appLogoOverride\" src=\"file:///" + XmlText(file) + L"\"/>";
    }
    std::wstring xml = std::wstring(L"<toast") + (r->sticky ? L" scenario=\"reminder\"" : L"") + L"><visual><binding template=\"ToastGeneric\">" + image +
        L"<text>" + XmlText(r->title) + L"</text><text>" + XmlText(r->body) +
        L"</text>" + (app == kAppId ? L"<text placement=\"attribution\">" + XmlText(host.empty() ? r->origin : host) + L"</text>" : L"") + L"</binding></visual>" +
        (r->sticky ? L"<actions><action activationType=\"system\" arguments=\"dismiss\" content=\"\"/></actions>" : L"") +
        (r->silent ? L"<audio silent=\"true\"/>" : L"") + L"</toast>";
    ComPtr<IInspectable> made;
    ComPtr<wdx::IXmlDocumentIO> io;
    ComPtr<wdx::IXmlDocument> doc;
    if (FAILED(RoActivateInstance(HStringReference(RuntimeClass_Windows_Data_Xml_Dom_XmlDocument).Get(), &made)) || FAILED(made.As(&io)) || FAILED(made.As(&doc))) return false;
    if (FAILED(io->LoadXml(HStringReference(xml.c_str(), (unsigned int)xml.size()).Get()))) return false;
    ComPtr<wun::IToastNotificationFactory> factory;
    ComPtr<wun::IToastNotification> toast;
    if (FAILED(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_UI_Notifications_ToastNotification).Get(), IID_PPV_ARGS(&factory)))) return false;
    if (FAILED(factory->CreateToastNotification(doc.Get(), &toast)) || !toast) return false;
    ComPtr<wun::IToastNotification2> named;
    if (SUCCEEDED(toast.As(&named))) {   // the same tag of the same site replaces the earlier notification
        std::wstring tag = WindowsTag(*r);
        named->put_Tag(HStringReference(tag.c_str(), (unsigned int)tag.size()).Get());
        named->put_Group(HStringReference(kWindowsGroup).Get());
    }
    EventRegistrationToken token{};
    toast->add_Activated(Callback<Implements<RuntimeClassFlags<ClassicCom>, ABI::Windows::Foundation::ITypedEventHandler<wun::ToastNotification*, IInspectable*>, FtmBase>>(
        [id](wun::IToastNotification*, IInspectable* args) -> HRESULT {   // a click on it. A click on its button has the arguments "dismiss".
            ComPtr<wun::IToastActivatedEventArgs> how;
            Wrappers::HString button;
            bool dismiss = args && SUCCEEDED(ComPtr<IInspectable>(args).As(&how)) && SUCCEEDED(how->get_Arguments(button.GetAddressOf())) && WindowsGetStringLen(button.Get()) > 0;
            PostMessageW(g_hwnd, WM_APP_NOTE_OPEN, dismiss ? 1 : 0, (LPARAM)id);
            return S_OK;
        }).Get(), &token);
    toast->add_Dismissed(Callback<Implements<RuntimeClassFlags<ClassicCom>, ABI::Windows::Foundation::ITypedEventHandler<wun::ToastNotification*, wun::ToastDismissedEventArgs*>, FtmBase>>(
        [id](wun::IToastNotification*, wun::IToastDismissedEventArgs* args) -> HRESULT {   // closed by the user
            wun::ToastDismissalReason why = wun::ToastDismissalReason_TimedOut;
            if (args && SUCCEEDED(args->get_Reason(&why)) && why == wun::ToastDismissalReason_UserCanceled) PostMessageW(g_hwnd, WM_APP_NOTE_OPEN, 1, (LPARAM)id);
            return S_OK;
        }).Get(), &token);
    { std::wstring one = app + L"\n" + WindowsTag(*r), all = app + L"\n";   // keeps a removal in progress from taking out a new one with that tag
      g_windowsGone.erase(std::remove_if(g_windowsGone.begin(), g_windowsGone.end(), [&](const std::pair<std::wstring, int>& g) { return g.first == one || g.first == all; }), g_windowsGone.end()); }
    if (FAILED(notifier->Show(toast.Get()))) return false;
    r->win = toast;
    return true;
}
// Remove a notification from Windows: Hide takes it off the screen, the history call out of the
// notification centre. Repeated every 1.5 s until Windows no longer lists it.
static void ForgetInWindows(const std::wstring& which) {
    using Wrappers::HStringReference;
    std::wstring app = which.substr(0, which.find(L'\n')), tag = which.find(L'\n') == std::wstring::npos ? L"" : which.substr(which.find(L'\n') + 1);
    Wrappers::HStringReference id(app.c_str(), (unsigned int)app.size());
    ComPtr<wun::IToastNotificationManagerStatics2> mgr;
    ComPtr<wun::IToastNotificationHistory> history;
    if (FAILED(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_UI_Notifications_ToastNotificationManager).Get(), IID_PPV_ARGS(&mgr))) ||
        FAILED(mgr->get_History(&history)) || !history) return;
    if (tag.empty()) history->ClearWithId(id.Get());
    else history->RemoveGroupedTagWithId(HStringReference(tag.c_str(), (unsigned int)tag.size()).Get(), HStringReference(kWindowsGroup).Get(), id.Get());
}
static bool StillInWindows(const std::wstring& which) {
    using Wrappers::HStringReference;
    std::wstring app = which.substr(0, which.find(L'\n')), tag = which.find(L'\n') == std::wstring::npos ? L"" : which.substr(which.find(L'\n') + 1);
    ComPtr<wun::IToastNotificationManagerStatics2> mgr;
    ComPtr<wun::IToastNotificationHistory> history;
    ComPtr<wun::IToastNotificationHistory2> lister;
    ComPtr<ABI::Windows::Foundation::Collections::IVectorView<wun::ToastNotification*>> all;
    unsigned int count = 0;
    if (FAILED(RoGetActivationFactory(HStringReference(RuntimeClass_Windows_UI_Notifications_ToastNotificationManager).Get(), IID_PPV_ARGS(&mgr))) ||
        FAILED(mgr->get_History(&history)) || !history || FAILED(history.As(&lister)) ||
        FAILED(lister->GetHistoryWithId(HStringReference(app.c_str(), (unsigned int)app.size()).Get(), &all)) || !all || FAILED(all->get_Size(&count))) return false;
    if (tag.empty()) return count > 0;
    for (unsigned int i = 0; i < count; i++) {
        ComPtr<wun::IToastNotification> one;
        ComPtr<wun::IToastNotification2> named;
        Wrappers::HString its;
        if (SUCCEEDED(all->GetAt(i, &one)) && one && SUCCEEDED(one.As(&named)) && SUCCEEDED(named->get_Tag(its.GetAddressOf())) &&
            tag == WindowsGetStringRawBuffer(its.Get(), nullptr)) return true;
    }
    return false;
}
static void ForgetInWindowsAgain() {
    std::vector<std::pair<std::wstring, int>> left;
    for (auto& g : g_windowsGone) {
        ForgetInWindows(g.first);
        if (g.second < 8 && (g.second < 2 || StillInWindows(g.first))) left.push_back({ g.first, g.second + 1 });
    }
    g_windowsGone = left;
    if (g_windowsGone.empty()) KillTimer(g_hwnd, kWindowsGoneTimer);
}
static void ForgetInWindowsLater(const std::wstring& tag) {
    ForgetInWindows(tag);
    g_windowsGone.push_back({ tag, 0 });
    SetTimer(g_hwnd, kWindowsGoneTimer, 1500, nullptr);
}
static void HideWindowsNote(NoteRec& r) {
    auto shown = g_notifiers.find(r.app);
    if (!r.win || shown == g_notifiers.end()) return;
    shown->second->Hide(r.win.Get());
    r.win.Reset();
    ForgetInWindowsLater(r.app + L"\n" + WindowsTag(r));
}
// Every id Windows knows the launcher by: its own and the sites'.
static std::vector<std::wstring> WindowsApps() {
    std::vector<std::wstring> out;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\AppUserModelId", 0, KEY_ENUMERATE_SUB_KEYS, &key) != ERROR_SUCCESS) return out;
    wchar_t name[256];
    for (DWORD i = 0;; i++) {
        DWORD n = 256;
        if (RegEnumKeyExW(key, i, name, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS) break;
        if (wcscmp(name, kAppId) == 0 || (wcsncmp(name, kAppId, wcslen(kAppId)) == 0 && name[wcslen(kAppId)] == L'.')) out.push_back(name);
    }
    RegCloseKey(key);
    return out;
}
// The site's last bookmark is gone, remove the site from Windows.
static void ForgetSiteApp(const std::wstring& url) {
    std::wstring app = SiteAppId(url);
    if (app.empty()) return;
    ComPtr<wun::IToastNotifier> notifier;
    std::vector<ComPtr<wun::IToastNotification>> shown;
    auto found = g_notifiers.find(app);
    if (found != g_notifiers.end()) notifier = found->second;
    for (auto& r : g_notes) if (r.app == app && r.win) { shown.push_back(r.win); r.win.Reset(); }
    g_windowsGone.erase(std::remove_if(g_windowsGone.begin(), g_windowsGone.end(), [&](const std::pair<std::wstring, int>& g) { return g.first.compare(0, app.size() + 1, app + L"\n") == 0; }), g_windowsGone.end());
    g_notifiers.erase(app);
    std::wstring key = AppKey(app), icon = AppIconFile(app);
    std::thread([app, key, icon, notifier, shown] {   // Windows may answer slowly: not on the window's thread
        RoInitialize(RO_INIT_MULTITHREADED);
        if (notifier) for (auto& t : shown) notifier->Hide(t.Get());
        HKEY k = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, KEY_QUERY_VALUE, &k) == ERROR_SUCCESS) {
            RegCloseKey(k);
            ForgetInWindows(app + L"\n");
            RegDeleteKeyW(HKEY_CURRENT_USER, key.c_str());
        }
        DeleteFileW(icon.c_str());
    }).detach();
}
// Closed by the user without a click: mark read, remove from Windows, report "closed" to the site.
static void DismissNote(long long id) {
    NoteRec* r = FindNote(id);
    if (!r) return;
    HideWindowsNote(*r);
    ComPtr<ICoreWebView2Notification> note = r->note;
    if (!r->read) { r->read = true; SaveNotes(); PostNotes(); }
    if (note) note->ReportClosed();
}
static void NotesSeen() {
    bool any = false;
    for (auto& r : g_notes) if (!r.read) { r.read = true; any = true; }
    if (any) { SaveNotes(); PostNotes(); }
}
static std::wstring NotifyMode() { return g_notify; }
static void SetNotify(const std::wstring& how) {
    g_notify = how;
    ChangeSettings([&](Settings& v) { v.notify = g_notify == L"windows" || g_notify == L"list" ? g_notify : L"app"; });
    if (g_notify != L"app") CloseAllToasts();
}
// How one site's notifications are shown ("sites" in settings.json). A site that is not listed follows Settings.
static std::map<std::wstring, std::wstring> g_siteNotify;
static bool g_siteNotifyRead = false;   // set back to false when another launcher changed the file
static std::wstring SiteNotify(const std::wstring& origin) {
    if (!g_siteNotifyRead) {
        g_siteNotifyRead = true;
        g_siteNotify.clear();
        g_siteNotify = ReadSettings().sites;
    }
    auto it = g_siteNotify.find(origin);
    return it == g_siteNotify.end() ? L"" : it->second;
}
static void SetSiteNotify(const std::wstring& origin, const std::wstring& how) {
    bool keep = how == L"app" || how == L"windows" || how == L"list" || how == L"off";
    g_siteNotify = ChangeSettings([&](Settings& v) { if (keep) v.sites[origin] = how; else v.sites.erase(origin); }).sites;
    g_siteNotifyRead = true;
}
static void ClearNotes() {
    for (auto& r : g_notes) HideWindowsNote(r);
    for (auto& app : WindowsApps()) ForgetInWindowsLater(app + L"\n");   // also the ones of an earlier run
    g_notes.clear();
    DeleteNoteIcons();
    SaveNotes(); PostNotes();
}

// ---- Site notifications ----
// The launcher shows a site's Notification in a small window at the bottom right of its monitor,
// also over a full-screen game. Supported: requireInteraction (else 7 s), silent, tag, renotify, icon, close().
// A click brings the launcher forward and reports the click to the page.
// Three are on the screen at most, the rest wait for a place. Time stands still while the mouse is over any of them.
static const int kToastSeconds = 7;
struct Toast {
    HWND hwnd = nullptr;
    ComPtr<ICoreWebView2Notification> note;
    std::wstring title, body, origin, tag;
    bool hot = false, overClose = false;
    int left = kToastSeconds;         // seconds until it closes, -1 = stays
    bool shown = false, sound = false; // on the screen, with the sound when it comes
    bool ready = false;               // its pictures are here: it goes on the screen when there is a place
    bool closing = false;             // fading out
    bool bar = false;                 // not a notification: the "Close all" line over them
    bool placed = false;
    bool clipped = false;             // cut at the edge of the screen on its way in
    int x = 0, y = 0, width = 0;      // its place on the screen
    int at = 0, from = 0;             // where it is now on its way to y, and where that way began
    ULONGLONG moveStart = 0, fadeStart = 0;
    int slide = 0;                    // how far to the right of its place it is now, while it comes in
    int edge = 0;                     // the right edge of its screen: nothing of it is seen past that
    ULONGLONG slideStart = 0;
    long long id = 0;                 // in the list
    int height = 0;
    ComPtr<IStream> iconData, siteData;
    Gdiplus::Bitmap* icon = nullptr;  // the picture of the notification
    Gdiplus::Bitmap* site = nullptr;  // the site's icon, before its name
};
static std::vector<Toast*> g_toasts;  // oldest first, the newest of the shown ones is the lowest on the screen
static Toast* g_toastBar = nullptr;   // "Close all (N)" over two notifications or more
static const wchar_t* kToastClass = L"WASDLauncherToast";
static const size_t kMaxToasts = 3, kMaxWaiting = 50;
static const UINT_PTR kToastTick = 1, kToastWait = 2, kToastSlide = 3, kToastMove = 4, kToastFade = 5;   // a second of its time, the longest wait for its pictures, steps of its way in, to a new place, out
static const int kToastSlideMs = 260, kToastMoveMs = 160, kToastFadeMs = 150;

static int ToastDpi() { return g_hwnd ? (int)GetDpiForWindow(g_hwnd) : 96; }
static int Dp(int v) { return MulDiv(v, ToastDpi(), 96); }
static HFONT ToastFont(int px, int weight) {
    return CreateFontW(-Dp(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
}
static RECT ToastCloseRect(const Toast* t) {
    RECT rc; GetClientRect(t->hwnd, &rc);
    return RECT{ rc.right - Dp(34), Dp(8), rc.right - Dp(8), Dp(34) };
}
// Draws the notification, or with dc == nullptr only measures its height.
static int DrawToast(Toast* t, HDC dc, int width) {
    HDC screen = dc ? nullptr : GetDC(nullptr);
    HDC d = dc ? dc : screen;
    const int pad = Dp(14), iconSize = Dp(40);
    COLORREF bg = g_dark ? RGB(0x16, 0x1d, 0x2b) : RGB(0xff, 0xff, 0xff), line = g_dark ? RGB(0x2a, 0x35, 0x49) : RGB(0xcf, 0xd7, 0xe4);
    COLORREF fg = g_dark ? RGB(0xe7, 0xeb, 0xf3) : RGB(0x14, 0x1a, 0x26), muted = g_dark ? RGB(0x8b, 0x96, 0xad) : RGB(0x5d, 0x68, 0x80);
    if (t->bar) {
        if (dc) {
            RECT all{ 0, 0, width, t->height };
            HBRUSH b = CreateSolidBrush(t->hot ? line : bg); FillRect(dc, &all, b); DeleteObject(b);
            HBRUSH l = CreateSolidBrush(line); FrameRect(dc, &all, l); DeleteObject(l);
            size_t count = 0;
            for (Toast* o : g_toasts) if (!o->closing) count++;
            std::wstring text = L"Close all (" + std::to_wstring(count) + L")";
            HFONT f = ToastFont(13, FW_NORMAL);
            HGDIOBJ old = SelectObject(dc, f);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, t->hot ? fg : muted);
            DrawTextW(dc, text.c_str(), -1, &all, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, old); DeleteObject(f);
        }
        if (screen) ReleaseDC(nullptr, screen);
        return Dp(30);
    }
    int x = pad + (t->icon ? iconSize + Dp(12) : 0), right = width - Dp(40), y = pad;
    if (dc) {
        RECT all{ 0, 0, width, t->height };
        HBRUSH b = CreateSolidBrush(bg); FillRect(dc, &all, b); DeleteObject(b);
        HBRUSH l = CreateSolidBrush(line); FrameRect(dc, &all, l); DeleteObject(l);
        if (t->icon) {
            Gdiplus::Graphics g(dc);
            g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            g.DrawImage(t->icon, pad, pad, iconSize, iconSize);
        }
        RECT c = ToastCloseRect(t);
        if (t->overClose) { HBRUSH h = CreateSolidBrush(line); FillRect(dc, &c, h); DeleteObject(h); }
        HPEN pen = CreatePen(PS_SOLID, Dp(1) > 1 ? Dp(1) : 1, t->overClose ? fg : muted);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        int cx = (c.left + c.right) / 2, cy = (c.top + c.bottom) / 2, r = Dp(5);
        MoveToEx(dc, cx - r, cy - r, nullptr); LineTo(dc, cx + r + 1, cy + r + 1);
        MoveToEx(dc, cx + r, cy - r, nullptr); LineTo(dc, cx - r - 1, cy + r + 1);
        SelectObject(dc, oldPen); DeleteObject(pen);
        SetBkMode(dc, TRANSPARENT);
    }
    struct Part { const std::wstring* text; int px, weight, lines; COLORREF color; int gap; };
    const Part parts[] = { { &t->title, 15, FW_SEMIBOLD, 2, fg, Dp(3) }, { &t->body, 14, FW_NORMAL, 4, fg, Dp(6) }, { &t->origin, 12, FW_NORMAL, 1, muted, 0 } };
    for (const Part& part : parts) {
        if (part.text->empty()) continue;
        HFONT f = ToastFont(part.px, part.weight);
        HGDIOBJ old = SelectObject(d, f);
        TEXTMETRICW tm; GetTextMetricsW(d, &tm);
        int from = x;
        if (part.text == &t->origin && t->site) {   // the site's icon before its name
            const int mark = Dp(14);
            if (dc) {
                Gdiplus::Graphics g(dc);
                g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
                g.DrawImage(t->site, x, y + (tm.tmHeight - mark) / 2, mark, mark);
            }
            from = x + mark + Dp(6);
        }
        RECT rc{ from, y, right, y };
        DrawTextW(d, part.text->c_str(), -1, &rc, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL);
        int h = rc.bottom - rc.top, maxH = tm.tmHeight * part.lines;
        if (h > maxH) h = maxH;
        if (dc) {
            RECT out{ from, y, right, y + h };
            SetTextColor(dc, part.color);
            DrawTextW(dc, part.text->c_str(), -1, &out, DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL | DT_END_ELLIPSIS);
        }
        SelectObject(d, old); DeleteObject(f);
        y += h + part.gap;
    }
    if (screen) ReleaseDC(nullptr, screen);
    int need = y + pad, minH = pad * 2 + (t->icon ? iconSize : Dp(20));
    return need > minH ? need : minH;
}
// At its place, or to the right of it while it comes in from the edge of the screen.
static void PlaceToast(Toast* t) {
    int seen = t->edge - (t->x + t->slide);   // the part left of the edge
    SetWindowRgn(t->hwnd, t->slide > 0 ? CreateRectRgn(0, 0, max(0, min(t->width, seen)), t->height) : nullptr, TRUE);
    SetWindowPos(t->hwnd, HWND_TOPMOST, t->x + t->slide, t->at, t->width, t->height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (t->slide > 0 || t->clipped) RedrawWindow(t->hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);   // a layered window does not paint by itself what its region uncovers
    t->clipped = t->slide > 0;
}
static HWND NewToastWindow(Toast* t) {
    HWND w = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kToastClass, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!w) return nullptr;
    SetLayeredWindowAttributes(w, 0, 255, LWA_ALPHA);
    SetWindowLongPtrW(w, GWLP_USERDATA, (LONG_PTR)t);
    int round = 2 /* DWMWCP_ROUND */;
    DwmSetWindowAttribute(w, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof(round));
    return w;
}
static void LayoutToasts() {
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    RECT area = g_fullscreen ? mi.rcMonitor : mi.rcWork;
    int w = Dp(360), y = area.bottom - Dp(16), x = area.right - w - Dp(16);
    auto put = [&](Toast* t) {   // at y, going there smoothly from where it is when only its place changed
        int h = DrawToast(t, nullptr, w);
        y -= h;
        if (t->placed && h == t->height && x == t->x && y != t->y) { t->from = t->at; t->moveStart = GetTickCount64(); SetTimer(t->hwnd, kToastMove, 10, nullptr); }
        else if (!t->placed || y != t->y || x != t->x) { KillTimer(t->hwnd, kToastMove); t->at = y; }
        t->height = h; t->x = x; t->y = y; t->width = w; t->edge = area.right; t->placed = true;
        PlaceToast(t);
        InvalidateRect(t->hwnd, nullptr, TRUE);
        y -= Dp(4);
    };
    size_t count = 0;
    bool any = false;
    for (size_t i = g_toasts.size(); i-- > 0;) {
        Toast* t = g_toasts[i];
        if (!t->closing) count++;
        if (t->shown) { put(t); any = true; }
    }
    if (any && count >= 2) {
        if (!g_toastBar) {
            g_toastBar = new Toast;
            g_toastBar->bar = true;
            g_toastBar->hwnd = NewToastWindow(g_toastBar);
        }
        if (g_toastBar->hwnd) put(g_toastBar);
    } else if (g_toastBar && g_toastBar->placed) {
        ShowWindow(g_toastBar->hwnd, SW_HIDE);
        KillTimer(g_toastBar->hwnd, kToastMove);
        g_toastBar->placed = g_toastBar->hot = false;
    }
}
static void ShowWaiting();
static void CloseToast(Toast* t, bool report) {
    for (size_t i = 0; i < g_toasts.size(); i++) if (g_toasts[i] == t) { g_toasts.erase(g_toasts.begin() + i); break; }
    if (report && t->note) t->note->ReportClosed();
    HWND h = t->hwnd;
    SetWindowLongPtrW(h, GWLP_USERDATA, 0);
    delete t->icon;
    delete t->site;
    delete t;
    DestroyWindow(h);
    ShowWaiting();
    LayoutToasts();
}
static void CloseAllToasts() { while (!g_toasts.empty()) CloseToast(g_toasts.back(), false); }
// Fades out, then closes.
static void DismissToast(Toast* t, bool report) {
    if (t->closing) return;
    if (!t->shown) { CloseToast(t, report); return; }
    if (report && t->note) t->note->ReportClosed();
    t->closing = true;
    t->fadeStart = GetTickCount64();
    KillTimer(t->hwnd, kToastTick);
    SetTimer(t->hwnd, kToastFade, 10, nullptr);
    LayoutToasts();
}
static void DismissAllToasts() {   // "Close all": as the cross of each
    std::vector<Toast*> waiting;
    for (Toast* t : g_toasts) if (!t->shown) waiting.push_back(t);
    for (Toast* t : waiting) { long long id = t->id; CloseToast(t, true); MarkNoteRead(id); }
    std::vector<Toast*> open = g_toasts;
    for (Toast* t : open) if (!t->closing) { long long id = t->id; DismissToast(t, true); MarkNoteRead(id); }
}
static bool ToastsHovered() {
    POINT pt;
    if (!GetCursorPos(&pt)) return false;
    HWND w = WindowFromPoint(pt);
    if (g_toastBar && w == g_toastBar->hwnd) return true;
    for (Toast* t : g_toasts) if (t->hwnd == w) return true;
    return false;
}
static void RestartToastTimes() { for (Toast* t : g_toasts) if (t->left > 0) t->left = kToastSeconds; }
static void PutToast(Toast* t) {   // on the screen, once
    if (t->shown) return;
    t->shown = true;
    t->slide = Dp(360 + 16);   // from behind the right edge of the screen
    t->slideStart = GetTickCount64();
    SetTimer(t->hwnd, kToastSlide, 10, nullptr);
    LayoutToasts();
    SetTimer(t->hwnd, kToastTick, 1000, nullptr);
    if (t->sound) PlaySoundW(L"Notification.Default", nullptr, SND_ALIAS | SND_ASYNC | SND_NODEFAULT);
}
static void ShowWaiting() {   // the oldest of the waiting ones go to the free places
    size_t open = 0;
    for (Toast* t : g_toasts) if (t->shown) open++;
    std::vector<Toast*> all = g_toasts;
    for (Toast* t : all) {
        if (open >= kMaxToasts) break;
        if (!t->shown && t->ready) { PutToast(t); open++; }
    }
}
static void ReadyToast(Toast* t) {   // its pictures are here, or it does not wait for them any longer
    if (t->ready) return;
    t->ready = true;
    KillTimer(t->hwnd, kToastWait);
    ShowWaiting();
    LayoutToasts();
}
static LRESULT CALLBACK ToastProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Toast* t = (Toast*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (msg == WM_APP_TOAST_ICON && wp == 2) {   // both pictures are here, or there are none
        if (t) ReadyToast(t);
        return 0;
    }
    if (msg == WM_APP_TOAST_ICON) {
        std::string* bytes = (std::string*)lp;   // wParam: 0 = the picture, 1 = the site's icon
        Gdiplus::Bitmap*& slot = wp ? t->site : t->icon;
        ComPtr<IStream>& held = wp ? t->siteData : t->iconData;
        if (t && !slot) {
            held.Attach(SHCreateMemStream((const BYTE*)bytes->data(), (UINT)bytes->size()));
            Gdiplus::Bitmap* bmp = held ? Gdiplus::Bitmap::FromStream(held.Get()) : nullptr;
            if (bmp && bmp->GetLastStatus() == Gdiplus::Ok && bmp->GetWidth() > 0) { slot = bmp; LayoutToasts(); InvalidateRect(hwnd, nullptr, FALSE); }
            else { delete bmp; held.Reset(); }
        }
        delete bytes;
        return 0;
    }
    if (!t) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        HDC mem = CreateCompatibleDC(dc); HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ old = SelectObject(mem, bmp);
        DrawToast(t, mem, rc.right);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (!t->hot) {
            t->hot = true; TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 }; TrackMouseEvent(&tme);
            RestartToastTimes();
            if (t->bar) InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (t->bar) return 0;
        POINT pt{ (short)LOWORD(lp), (short)HIWORD(lp) }; RECT c = ToastCloseRect(t);
        bool over = PtInRect(&c, pt) != 0;
        if (over != t->overClose) { t->overClose = over; InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    }
    case WM_MOUSELEAVE:
        t->hot = false;
        if (t->overClose || t->bar) { t->overClose = false; InvalidateRect(hwnd, nullptr, FALSE); }
        return 0;
    case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_ARROW)); return TRUE;
    case WM_LBUTTONUP: {
        POINT pt{ (short)LOWORD(lp), (short)HIWORD(lp) }; RECT c = ToastCloseRect(t);
        long long id = t->id;
        if (t->bar) { DismissAllToasts(); return 0; }
        if (t->closing) return 0;
        if (PtInRect(&c, pt)) { DismissToast(t, true); MarkNoteRead(id); return 0; }
        CloseToast(t, false);
        OpenNote(id);
        return 0;
    }
    case WM_TIMER:
        if (wp == kToastWait) { ReadyToast(t); return 0; }
        if (wp == kToastMove) {
            double at = (double)(GetTickCount64() - t->moveStart) / kToastMoveMs;
            if (at >= 1) { at = 1; KillTimer(hwnd, kToastMove); }
            t->at = t->y + (int)((t->from - t->y) * (1 - at) * (1 - at));
            PlaceToast(t);
            return 0;
        }
        if (wp == kToastFade) {
            double at = (double)(GetTickCount64() - t->fadeStart) / kToastFadeMs;
            if (at >= 1) { CloseToast(t, false); return 0; }
            SetLayeredWindowAttributes(hwnd, 0, (BYTE)(255 * (1 - at)), LWA_ALPHA);
            return 0;
        }
        if (wp == kToastSlide) {
            double at = (double)(GetTickCount64() - t->slideStart) / kToastSlideMs;
            if (at >= 1) { at = 1; KillTimer(hwnd, kToastSlide); }
            double rest = (1 - at) * (1 - at) * (1 - at);
            t->slide = (int)(Dp(360 + 16) * rest + 0.5);
            PlaceToast(t);
            return 0;
        }
        if (ToastsHovered()) { RestartToastTimes(); return 0; }   // the time of them all starts again when the mouse leaves
        if (t->left > 0 && --t->left == 0) DismissToast(t, false);   // stays open for the site and waits in the list
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static std::wstring TakeString(LPWSTR s) { std::wstring r = s ? s : L""; CoTaskMemFree(s); return r; }
// Put a notification window of the launcher on the screen.
static void OpenToast(Toast* t, const std::wstring& page, const std::wstring& iconUrl, bool sound, bool report) {
    while (g_toasts.size() >= kMaxToasts + kMaxWaiting) CloseToast(g_toasts.back(), false);   // a flood: the newest of the waiting ones only stay in the list
    t->hwnd = NewToastWindow(t);
    if (!t->hwnd) { delete t; return; }
    g_toasts.push_back(t);
    t->sound = sound;
    if (report && t->note) t->note->ReportShown();
    if (page.empty() && iconUrl.empty()) ReadyToast(t);
    else {
        LayoutToasts();
        SetTimer(t->hwnd, kToastWait, 1500, nullptr);   // slow pictures come later
        HWND target = t->hwnd, main = g_hwnd;
        std::thread([target, main, iconUrl, page] {
            bool had = !SiteIconOf(page).empty(), site = had || (!page.empty() && EnsureSiteIcon(page, nullptr, false));
            if (site && !had) PostMessageW(main, WM_APP_NOTES, 0, 0);
            std::string* mark = new std::string;
            if (!site || !ReadFileBytes(SiteIconOf(page), *mark) || mark->empty() || !PostMessageW(target, WM_APP_TOAST_ICON, 1, (LPARAM)mark)) delete mark;
            std::string* bytes = new std::string;
            if (iconUrl.empty() || !HttpGet(iconUrl, *bytes, 2 * 1024 * 1024, 8000) || bytes->empty() || !PostMessageW(target, WM_APP_TOAST_ICON, 0, (LPARAM)bytes)) delete bytes;
            PostMessageW(target, WM_APP_TOAST_ICON, 2, 0);
        }).detach();
    }
}
static void ShowToast(ICoreWebView2Notification* note, const std::wstring& origin, bool relayed = false) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{}; wc.lpfnWndProc = ToastProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = kToastClass;
        RegisterClassW(&wc);
        StartGdiplus();
        registered = true;
    }
    LPWSTR raw = nullptr; BOOL sticky = FALSE, silent = FALSE, renotify = FALSE;
    Toast* t = new Toast;
    t->note = note;
    std::wstring from = origin;
    t->origin = HostOfUrl(origin.c_str()); if (t->origin.empty()) t->origin = origin;
    raw = nullptr; note->get_Title(&raw); t->title = TakeString(raw);
    raw = nullptr; note->get_Body(&raw); t->body = TakeString(raw);
    raw = nullptr; note->get_Tag(&raw); t->tag = TakeString(raw);
    if (relayed) {   // from push.html: the tag is \x01 site \x01 unique part \x01 the site's own tag
        size_t a = t->tag.find(L'\x01', 1), b = a == std::wstring::npos ? a : t->tag.find(L'\x01', a + 1);
        if (t->tag.empty() || t->tag[0] != L'\x01' || b == std::wstring::npos) { delete t; return; }
        std::wstring site = t->tag.substr(1, a - 1);
        from = site;
        t->origin = HostOfUrl(site.c_str()); if (t->origin.empty()) t->origin = site;
        t->tag = t->tag.substr(b + 1);
    }
    raw = nullptr; note->get_IconUri(&raw); std::wstring iconUrl = TakeString(raw);
    note->get_RequiresInteraction(&sticky); note->get_IsSilent(&silent); note->get_ShouldRenotify(&renotify);
    if (_wcsnicmp(iconUrl.c_str(), L"https://", 8) != 0 && _wcsnicmp(iconUrl.c_str(), L"http://", 7) != 0) iconUrl.clear();
    if (sticky) t->left = -1;
    std::wstring how = SiteNotify(OriginOfUrl(from));
    if (how.empty()) how = g_notify;
    if (how == L"off") { delete t; note->ReportShown(); return; }
    bool replaced = false;
    if (!t->tag.empty())
        for (Toast* o : g_toasts) if (o->tag == t->tag && o->origin == t->origin) { CloseToast(o, true); replaced = true; break; }
    t->id = AddNote(note, from, t->tag, t->title, t->body, iconUrl, relayed);
    note->add_CloseRequested(Callback<ICoreWebView2NotificationCloseRequestedEventHandler>(
        [](ICoreWebView2Notification* sender, IUnknown*) -> HRESULT {
            for (Toast* o : g_toasts) if (o->note.Get() == sender && !o->closing) { DismissToast(o, true); break; }
            for (auto& r : g_notes) if (r.note.Get() == sender) HideWindowsNote(r);
            return S_OK;
        }).Get(), nullptr);
    std::wstring page = OriginOfUrl(from).empty() ? L"" : OriginOfUrl(from) + L"/";
    if (how == L"windows" && ShowWindowsNote(t->id, silent != FALSE, sticky != FALSE)) { delete t; note->ReportShown(); return; }
    if (how == L"list") {
        if (!page.empty() && SiteIconOf(page).empty()) {
            HWND main = g_hwnd;
            std::thread([page, main] { if (EnsureSiteIcon(page, nullptr, false)) PostMessageW(main, WM_APP_NOTES, 0, 0); }).detach();
        }
        delete t; note->ReportShown(); return;
    }
    OpenToast(t, page, iconUrl, !silent && (!replaced || renotify), true);
}
// Windows did not take the notification: the launcher shows it.
static void ToastInstead(long long id) {
    NoteRec* r = FindNote(id);
    if (!r) return;
    Toast* t = new Toast;
    t->note = r->note; t->title = r->title; t->body = r->body; t->tag = r->tag; t->id = id;
    t->origin = HostOfUrl(r->origin.c_str()); if (t->origin.empty()) t->origin = r->origin;
    if (r->sticky) t->left = -1;
    OpenToast(t, OriginOfUrl(r->origin).empty() ? L"" : OriginOfUrl(r->origin) + L"/", r->icon, !r->silent, false);
}

// ---- The question "may this site ...?" (notifications, location, camera, ...) ----
// The launcher asks about every permission the same way, in a small window at the top of its own.
// "Allow" is remembered by the engine for that site, "Not now" is not.
struct Ask {
    HWND hwnd = nullptr;
    ComPtr<ICoreWebView2PermissionRequestedEventArgs> args;
    ComPtr<ICoreWebView2Deferral> deferral;
    std::wstring host, what;
    int hot = 0;   // 1 = Allow, 2 = Not now under the mouse
};
static Ask* g_ask = nullptr;
static std::vector<Ask*> g_askQueue;   // asked while another question is open
static void ShowAsk(Ask* a);
static const wchar_t* kAskClass = L"WASDLauncherAsk";
static RECT AskButton(HWND hwnd, int which) {   // 1 = Allow (right), 2 = Not now
    RECT rc; GetClientRect(hwnd, &rc);
    int w = Dp(96), h = Dp(34), right = rc.right - Dp(14) - (which == 2 ? w + Dp(8) : 0);
    return RECT{ right - w, rc.bottom - Dp(14) - h, right, rc.bottom - Dp(14) };
}
static void PlaceAsk() {
    if (!g_ask) return;
    RECT rc; GetClientRect(g_hwnd, &rc);
    POINT pt{ (rc.right - Dp(420)) / 2, CaptionH() + Dp(16) };
    ClientToScreen(g_hwnd, &pt);
    SetWindowPos(g_ask->hwnd, HWND_TOP, pt.x, pt.y, Dp(420), Dp(118), SWP_NOACTIVATE | SWP_SHOWWINDOW);
}
static void AnswerAsk(bool allow) {
    Ask* a = g_ask;
    if (!a) return;
    g_ask = nullptr;
    a->args->put_State(allow ? COREWEBVIEW2_PERMISSION_STATE_ALLOW : COREWEBVIEW2_PERMISSION_STATE_DENY);
    ComPtr<ICoreWebView2PermissionRequestedEventArgs3> a3;
    if (!allow && SUCCEEDED(a->args.As(&a3))) a3->put_SavesInProfile(FALSE);
    if (a->deferral) a->deferral->Complete();
    HWND h = a->hwnd;
    if (h) SetWindowLongPtrW(h, GWLP_USERDATA, 0);
    delete a;
    if (h) DestroyWindow(h);
    if (!g_askQueue.empty()) { Ask* next = g_askQueue.front(); g_askQueue.erase(g_askQueue.begin()); ShowAsk(next); }
}
static LRESULT CALLBACK AskProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Ask* a = (Ask*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!a) return DefWindowProcW(hwnd, msg, wp, lp);
    auto over = [&]() { POINT pt{ (short)LOWORD(lp), (short)HIWORD(lp) }; RECT r1 = AskButton(hwnd, 1), r2 = AskButton(hwnd, 2); return PtInRect(&r1, pt) ? 1 : PtInRect(&r2, pt) ? 2 : 0; };
    switch (msg) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_ERASEBKGND: return 1;
    case WM_SETCURSOR: {
        POINT pt; GetCursorPos(&pt); ScreenToClient(hwnd, &pt);
        RECT r1 = AskButton(hwnd, 1), r2 = AskButton(hwnd, 2);
        SetCursor(LoadCursorW(nullptr, PtInRect(&r1, pt) || PtInRect(&r2, pt) ? IDC_HAND : IDC_ARROW));
        return TRUE;
    }
    case WM_MOUSEMOVE: {
        int h = over();
        if (h != a->hot) { a->hot = h; InvalidateRect(hwnd, nullptr, FALSE); TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, hwnd, 0 }; TrackMouseEvent(&tme); }
        return 0;
    }
    case WM_MOUSELEAVE: if (a->hot) { a->hot = 0; InvalidateRect(hwnd, nullptr, FALSE); } return 0;
    case WM_LBUTTONUP: { int h = over(); if (h) AnswerAsk(h == 1); return 0; }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        HDC mem = CreateCompatibleDC(dc); HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ oldBmp = SelectObject(mem, bmp);
        COLORREF bg = g_dark ? RGB(0x16, 0x1d, 0x2b) : RGB(0xff, 0xff, 0xff), line = g_dark ? RGB(0x2a, 0x35, 0x49) : RGB(0xcf, 0xd7, 0xe4);
        COLORREF fg = g_dark ? RGB(0xe7, 0xeb, 0xf3) : RGB(0x14, 0x1a, 0x26), muted = g_dark ? RGB(0x8b, 0x96, 0xad) : RGB(0x5d, 0x68, 0x80);
        COLORREF accent = g_dark ? RGB(0xf2, 0xa6, 0x5a) : RGB(0xc8, 0x73, 0x1f), accentFg = g_dark ? RGB(0x1b, 0x12, 0x06) : RGB(0xff, 0xff, 0xff);
        HBRUSH b = CreateSolidBrush(bg); FillRect(mem, &rc, b); DeleteObject(b);
        HBRUSH l = CreateSolidBrush(line); FrameRect(mem, &rc, l);
        SetBkMode(mem, TRANSPARENT);
        HFONT bold = ToastFont(15, FW_SEMIBOLD), normal = ToastFont(14, FW_NORMAL);
        HGDIOBJ oldFont = SelectObject(mem, bold);
        RECT t1{ Dp(16), Dp(14), rc.right - Dp(16), Dp(36) };
        SetTextColor(mem, fg); DrawTextW(mem, a->host.c_str(), -1, &t1, DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(mem, normal);
        RECT t2{ Dp(16), Dp(36), rc.right - Dp(16), Dp(58) };
        SetTextColor(mem, muted); DrawTextW(mem, a->what.c_str(), -1, &t2, DT_SINGLELINE | DT_NOPREFIX);
        for (int which = 1; which <= 2; which++) {
            RECT r = AskButton(hwnd, which);
            HBRUSH fill = CreateSolidBrush(which == 1 ? accent : (a->hot == 2 ? line : bg));
            FillRect(mem, &r, fill); DeleteObject(fill);
            if (which == 2) FrameRect(mem, &r, l);
            SelectObject(mem, which == 1 ? bold : normal);
            SetTextColor(mem, which == 1 ? accentFg : fg);
            DrawTextW(mem, which == 1 ? L"Allow" : L"Not now", -1, &r, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
        }
        SelectObject(mem, oldFont); DeleteObject(bold); DeleteObject(normal); DeleteObject(l);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, oldBmp); DeleteObject(bmp); DeleteDC(mem);
        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void ShowAsk(Ask* a) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{}; wc.lpfnWndProc = AskProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = kAskClass;
        RegisterClassW(&wc);
        registered = true;
    }
    a->hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kAskClass, L"", WS_POPUP, 0, 0, 10, 10, g_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    g_ask = a;
    if (!a->hwnd) { AnswerAsk(false); return; }
    SetWindowLongPtrW(a->hwnd, GWLP_USERDATA, (LONG_PTR)a);
    int round = 2 /* DWMWCP_ROUND */;
    DwmSetWindowAttribute(a->hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof(round));
    PlaceAsk();
}
// Names of what a site may ask for. Anything else keeps the engine's own question.
static const wchar_t* AskText(COREWEBVIEW2_PERMISSION_KIND kind) {
    switch (kind) {
    case COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS: return L"wants to show notifications";
    case COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION: return L"wants to know your location";
    case COREWEBVIEW2_PERMISSION_KIND_CAMERA: return L"wants to use your camera";
    case COREWEBVIEW2_PERMISSION_KIND_MICROPHONE: return L"wants to use your microphone";
    case COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ: return L"wants to read the clipboard";
    case COREWEBVIEW2_PERMISSION_KIND_OTHER_SENSORS: return L"wants to use motion sensors";
    case COREWEBVIEW2_PERMISSION_KIND_MULTIPLE_AUTOMATIC_DOWNLOADS: return L"wants to download several files";
    case COREWEBVIEW2_PERMISSION_KIND_FILE_READ_WRITE: return L"wants to change files on this computer";
    case COREWEBVIEW2_PERMISSION_KIND_LOCAL_FONTS: return L"wants to see the installed fonts";
    case COREWEBVIEW2_PERMISSION_KIND_MIDI_SYSTEM_EXCLUSIVE_MESSAGES: return L"wants full control of MIDI devices";
    case COREWEBVIEW2_PERMISSION_KIND_WINDOW_MANAGEMENT: return L"wants to place windows on your screens";
    default: return nullptr;
    }
}
// One question at a time. Requests for two things at once are asked in turn.
static void AskPermission(ICoreWebView2PermissionRequestedEventArgs* args, const wchar_t* what) {
    Ask* a = new Ask;
    a->args = args;
    a->what = what;
    LPWSTR uri = nullptr; args->get_Uri(&uri);
    a->host = uri ? HostOfUrl(uri) : L""; if (a->host.empty() && uri) a->host = uri;
    CoTaskMemFree(uri);
    args->GetDeferral(&a->deferral);
    if (g_ask) g_askQueue.push_back(a); else ShowAsk(a);
}
// Answer every open question "no" (not saved) when the page leaves or the program closes.
static void DropAsks() {
    std::vector<Ask*> waiting;
    waiting.swap(g_askQueue);
    for (Ask* a : waiting) {
        a->args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
        ComPtr<ICoreWebView2PermissionRequestedEventArgs3> a3;
        if (SUCCEEDED(a->args.As(&a3))) a3->put_SavesInProfile(FALSE);
        if (a->deferral) a->deferral->Complete();
        delete a;
    }
    AnswerAsk(false);
}

// ---- Push delivery: the bridge between the sites' pages, push.html and the engine ----
static std::wstring OriginOfUrl(const std::wstring& url) {   // https://host[:port], empty for anything but http(s)
    if (_wcsnicmp(url.c_str(), L"https://", 8) != 0 && _wcsnicmp(url.c_str(), L"http://", 7) != 0) return L"";
    size_t end = url.find_first_of(L"/?#", url.find(L"://") + 3);
    std::wstring o = url.substr(0, end);
    for (auto& c : o) c = towlower(c);
    // the engine writes a permission's site with its port (https://site:443), drop the default port
    const wchar_t* port = o[4] == L's' ? L":443" : L":80";
    size_t n = wcslen(port);
    if (o.size() > n && o.compare(o.size() - n, n, port) == 0) o.resize(o.size() - n);
    return o;
}
static std::wstring MainOrigin() {
    LPWSTR src = nullptr;
    std::wstring o;
    if (g_webview && SUCCEEDED(g_webview->get_Source(&src)) && src) { o = OriginOfUrl(src); CoTaskMemFree(src); }
    return o;
}
static void StartBackground();
static void BgPost(const std::wstring& json) {
    if (g_bgReady && g_bg) { g_bg->PostWebMessageAsJson(json.c_str()); return; }
    g_bgQueue.push_back(json);
    StartBackground();
}
static void HandleBgMessage(const std::wstring& msg) {
    std::wstring cmd = msg.substr(0, msg.find(L'\n'));
    if (cmd == L"ready") {
        g_bgReady = true;
        for (auto& m : g_bgQueue) g_bg->PostWebMessageAsJson(m.c_str());
        g_bgQueue.clear();
    } else if (cmd == L"log") {     // log a push event to data\push.log, the last 64 KB or so
        auto p = SplitLines(msg, 2);
        if (p.size() != 2 || p[1].size() > 600) return;
        std::string old;
        ReadFileBytes(g_dataDir + L"\\push.log", old);
        SYSTEMTIME now; GetLocalTime(&now);
        char when[40]; sprintf_s(when, "%04d-%02d-%02d %02d:%02d:%02d  ", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond);
        if (old.size() > 64 * 1024) { old.erase(0, old.size() - 32 * 1024); old.erase(0, old.find('\n') + 1); }
        std::wstring text = p[1];
        for (auto& c : text) if (c < 32) c = L' ';
        WriteFileAtomic(g_dataDir + L"\\push.log", old + when + ToUtf8(text) + "\r\n");
    } else if (cmd == L"count") {   // subscriptions left. With none, the hidden WebView is not made at the next start.
        auto p = SplitLines(msg, 2);
        if (p.size() == 2) ChangeSettings([&](Settings& v) { v.subs = _wtoi(p[1].c_str()); });
    } else if (cmd == L"cdp") {     // id, session, method, params -> { t: "cdp", id, ok, r }
        auto p = SplitLines(msg, 5);
        if (p.size() != 5 || !g_bg) return;
        std::wstring id = p[1];
        auto done = Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
            [id](HRESULT hr, LPCWSTR json) -> HRESULT {
                if (g_bg) g_bg->PostWebMessageAsJson((L"{\"t\":\"cdp\",\"id\":" + JsonStr(id) + L",\"ok\":" + (SUCCEEDED(hr) ? L"true" : L"false") +
                    L",\"r\":" + (SUCCEEDED(hr) && json && *json ? json : L"null") + L"}").c_str());
                return S_OK;
            });
        ComPtr<ICoreWebView2_11> bg11;
        HRESULT hr = p[2].empty() ? g_bg->CallDevToolsProtocolMethod(p[3].c_str(), p[4].c_str(), done.Get())
            : SUCCEEDED(g_bg.As(&bg11)) ? bg11->CallDevToolsProtocolMethodForSession(p[2].c_str(), p[3].c_str(), p[4].c_str(), done.Get()) : E_NOINTERFACE;
        if (FAILED(hr)) done->Invoke(hr, nullptr);
    } else if (cmd == L"reply") {   // origin, id, json: the answer for the site's page, if that site is still shown
        auto p = SplitLines(msg, 4);
        if (p.size() == 4 && g_webview && MainOrigin() == p[1])
            g_webview->PostWebMessageAsJson((L"{\"wasdpush\":" + JsonStr(p[2]) + L",\"r\":" + JsonStr(p[3]) + L"}").c_str());
    } else if (cmd == L"open") {    // click on a notification: the site's worker asked for this page
        auto p = SplitLines(msg, 2);
        if (p.size() == 2 && g_webview && !g_noteClicked.empty() && OriginOfUrl(p[1]) == g_noteClicked && GetTickCount64() - g_noteClickedAt < 30000) {
            std::wstring site = g_noteClicked;
            g_noteClicked.clear();
            KillTimer(g_hwnd, kNoteTimer); g_noteWaits.clear();
            if (OpenInOwnWindow(site, p[1])) return;
            g_webview->Navigate(p[1].c_str());
            ShowMain();
            SetForegroundWindow(g_hwnd);
        }
    }
}
// The sites allowed to show notifications, for the home page: { type: "subs", subs: [{ origin, host, site, mode }] }
static void PostSubs() {
    if (!g_profile4) return;
    g_profile4->GetNonDefaultPermissionSettings(
        Callback<ICoreWebView2GetNonDefaultPermissionSettingsCompletedHandler>(
            [](HRESULT hr, ICoreWebView2PermissionSettingCollectionView* list) -> HRESULT {
                UINT count = 0;
                if (FAILED(hr) || !list || FAILED(list->get_Count(&count)) || !OnHomePage()) return S_OK;
                std::wstring j;
                for (UINT i = 0; i < count; i++) {
                    ComPtr<ICoreWebView2PermissionSetting> one;
                    if (FAILED(list->GetValueAtIndex(i, &one)) || !one) continue;
                    COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
                    COREWEBVIEW2_PERMISSION_STATE state = COREWEBVIEW2_PERMISSION_STATE_DEFAULT;
                    LPWSTR raw = nullptr;
                    one->get_PermissionKind(&kind); one->get_PermissionState(&state); one->get_PermissionOrigin(&raw);
                    std::wstring origin = OriginOfUrl(TakeString(raw));
                    if (kind != COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS || state != COREWEBVIEW2_PERMISSION_STATE_ALLOW || origin.empty() || origin == kHomeOrigin) continue;
                    std::wstring host = HostOfUrl(origin.c_str());
                    j += (j.empty() ? L"" : L",") + (L"{\"origin\":" + JsonStr(origin)) + L",\"host\":" + JsonStr(host.empty() ? origin : host) + L",\"mode\":" + JsonStr(SiteNotify(origin)) +
                         L",\"site\":" + JsonStr(SiteIconOf(origin).empty() ? L"" : L"/siteicons/" + SiteIconName(origin)) + L"}";
                }
                g_webview->PostWebMessageAsJson((L"{\"type\":\"subs\",\"subs\":[" + j + L"]}").c_str());
                return S_OK;
            }).Get());
}
// The home page's list of those sites: list | mode, origin, how | delete, origin
static void HandleSubs(const std::vector<std::wstring>& p) {
    if (p.size() >= 2 && p[1] == L"list") { PostSubs(); return; }
    std::wstring origin = p.size() >= 3 ? OriginOfUrl(p[2]) : L"";
    if (origin.empty() || origin != p[2]) return;
    if (p.size() == 4 && p[1] == L"mode") { SetSiteNotify(origin, p[3]); TellOthers(1); PostSubs(); }
    else if (p.size() == 3 && p[1] == L"delete") {
        SetSiteNotify(origin, L"");
        TellOthers(1);
        if (g_bg) BgPost(L"{\"t\":\"forget\",\"origin\":" + JsonStr(origin) + L"}");
        if (!g_profile4 || FAILED(g_profile4->SetPermissionState(COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS, origin.c_str(), COREWEBVIEW2_PERMISSION_STATE_DEFAULT,
                Callback<ICoreWebView2SetPermissionStateCompletedHandler>([](HRESULT) -> HRESULT { PostSubs(); TellOthers(1); return S_OK; }).Get()))) PostSubs();
    }
}
// A site's page asks about its push subscription: "wasdpush", id, op, arg.
// The site and its notification permission are added here.
static void HandleSiteMessage(const std::wstring& origin, const std::wstring& msg) {
    auto p = SplitLines(msg, 4);
    if (p.size() != 4 || origin.empty() || msg.size() > 4096) return;
    std::wstring head = L"{\"t\":\"req\",\"origin\":" + JsonStr(origin) + L",\"id\":" + JsonStr(p[1]) + L",\"op\":" + JsonStr(p[2]) + L",\"arg\":" + JsonStr(p[3]) + L",\"allowed\":";
    if (p[2] != L"subscribe" || !g_profile4) { BgPost(head + L"false}"); return; }
    g_profile4->GetNonDefaultPermissionSettings(
        Callback<ICoreWebView2GetNonDefaultPermissionSettingsCompletedHandler>(
            [head, origin](HRESULT hr, ICoreWebView2PermissionSettingCollectionView* list) -> HRESULT {
                bool allowed = false;
                UINT count = 0;
                if (SUCCEEDED(hr) && list) list->get_Count(&count);
                for (UINT i = 0; i < count && !allowed; i++) {
                    ComPtr<ICoreWebView2PermissionSetting> one;
                    if (FAILED(list->GetValueAtIndex(i, &one)) || !one) continue;
                    COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
                    COREWEBVIEW2_PERMISSION_STATE state = COREWEBVIEW2_PERMISSION_STATE_DEFAULT;
                    LPWSTR raw = nullptr;
                    one->get_PermissionKind(&kind); one->get_PermissionState(&state); one->get_PermissionOrigin(&raw);
                    std::wstring o = TakeString(raw);
                    allowed = kind == COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS && state == COREWEBVIEW2_PERMISSION_STATE_ALLOW && OriginOfUrl(o) == origin;
                }
                BgPost(head + (allowed ? L"true}" : L"false}"));
                return S_OK;
            }).Get());
}
// ---- The settings while a site is open ("..." > Settings) ----
// The home page in its own view on the right side of the window, showing only the settings panel
// (address ending in #settings). It may read the state and save the settings.
static ComPtr<ICoreWebView2Controller> g_setController;
static ComPtr<ICoreWebView2> g_set;
static bool g_setStarting = false;
static HWND g_setWindow = nullptr;   // the view's own window inside the main one
static std::wstring g_setEdit;       // the bookmark whose settings it shows, empty for the launcher's settings
static void SettingsPost(const std::wstring& json) { if (g_set) g_set->PostWebMessageAsJson(json.c_str()); }
static void PlaceSettings() {
    if (!g_setController) return;
    RECT rc;
    GetClientRect(g_hwnd, &rc);
    rc.top = min(rc.bottom, (LONG)CaptionH());
    int width = NavDp(440);
    if (rc.right - rc.left > width) rc.left = rc.right - width;
    g_setController->put_Bounds(rc);
    if (g_setWindow && IsWindow(g_setWindow)) SetWindowPos(g_setWindow, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}
// The engine puts a new view's window under the existing ones.
// The settings window is found once and kept on top.
static void FindSettingsWindow() {
    RECT want;
    if (!g_setController || FAILED(g_setController->get_Bounds(&want))) return;
    POINT at{ want.left, want.top };
    ClientToScreen(g_hwnd, &at);
    g_setWindow = nullptr;
    for (HWND c = GetWindow(g_hwnd, GW_CHILD); c; c = GetWindow(c, GW_HWNDNEXT)) {
        RECT r;
        if (GetWindowRect(c, &r) && r.left == at.x && r.top == at.y && r.right - r.left == want.right - want.left && r.bottom - r.top == want.bottom - want.top) g_setWindow = c;
    }
}
static void CloseSettings() {
    if (!g_setController) return;
    g_setController->Close();
    g_set.Reset();
    g_setController.Reset();
    g_setWindow = nullptr;
    if (g_controller) g_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}
static void HandleSettingsMessage(const std::wstring& msg) {
    std::wstring cmd = msg.substr(0, msg.find(L'\n'));
    if (cmd == L"load") {
        std::string data;
        ReadFileBytes(g_dataDir + L"\\bookmarks.json", data);
        g_listSeen = FileTime(g_dataDir + L"\\bookmarks.json");
        SettingsPost(L"{\"type\":\"state\",\"first\":false,\"covers\":[],\"thumbs\":[],\"apps\":[],\"start\":\"\",\"bookmarks\":" + JsonStr(FromUtf8(data)) +
            L",\"notes\":" + NotesJson() + L",\"notify\":" + JsonStr(NotifyMode()) + L",\"theme\":" + JsonStr(ThemeMode()) +
            L",\"flags\":" + JsonStr(g_flags) + L",\"savedFlags\":" + JsonStr(g_savedFlags) + OptionsJson() + L",\"engine\":\"\"}");
    } else if (cmd == L"closeSettings") {
        PostMessageW(g_hwnd, WM_COMMAND, kSettingsClose, 0);   // not from inside its own message
    } else if (cmd == L"notify" || cmd == L"scheme" || cmd == L"flags" || cmd == L"export" || cmd == L"options" ||
               (!g_setEdit.empty() && (cmd == L"save" || cmd == L"opts" || cmd == L"rename")) ||
               (cmd == L"theme" && g_capBg == g_bgColor)) {   // window colors apply only while the frame is not in a site's color
        g_fromSettings = true;
        HandleHomeMessage(msg);
        g_fromSettings = false;
    }
}
static void OpenSettings(const std::wstring& edit) {
    if (g_setController && edit != g_setEdit) CloseSettings();
    if (g_setController) { g_setController->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC); return; }
    if (!g_setStarting) g_setEdit = edit;
    if (g_setStarting || !g_env || g_restarting || g_fullscreen || PageAddress().empty()) return;
    g_setStarting = true;
    g_env->CreateCoreWebView2Controller(g_hwnd,
        Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [](HRESULT res, ICoreWebView2Controller* ctrl) -> HRESULT {
                g_setStarting = false;
                if (FAILED(res) || !ctrl || g_restarting) return S_OK;
                ComPtr<ICoreWebView2> view;
                ctrl->get_CoreWebView2(&view);
                if (!view || g_fullscreen || PageAddress().empty()) { ctrl->Close(); return S_OK; }
                g_setController = ctrl;
                g_set = view;
                ComPtr<ICoreWebView2Controller2> c2;
                if (SUCCEEDED(g_setController.As(&c2))) c2->put_DefaultBackgroundColor(COREWEBVIEW2_COLOR{ 255, GetRValue(g_bgColor), GetGValue(g_bgColor), GetBValue(g_bgColor) });
                g_set->AddWebResourceRequestedFilter(kHomeFilter, COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
                g_set->add_WebResourceRequested(
                    Callback<ICoreWebView2WebResourceRequestedEventHandler>(
                        [](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT { ServeHome(args); return S_OK; }).Get(), nullptr);
                g_set->add_WebMessageReceived(
                    Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                        [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                            LPWSTR src = nullptr, text = nullptr;
                            args->get_Source(&src);
                            bool ours = IsHomeUrl(src);
                            CoTaskMemFree(src);
                            if (ours && SUCCEEDED(args->TryGetWebMessageAsString(&text)) && text) { HandleSettingsMessage(text); CoTaskMemFree(text); }
                            return S_OK;
                        }).Get(), nullptr);
                PlaceSettings();
                g_setController->put_IsVisible(TRUE);
                FindSettingsWindow();
                PlaceSettings();
                g_set->Navigate((std::wstring(kHomeOrigin) + (g_setEdit.empty() ? L"/#settings" : L"/#edit=" + g_setEdit)).c_str());
                g_setController->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
                return S_OK;
            }).Get());
}
static bool SettingsOpen() { return g_setController != nullptr; }
static void SetupBackground() {
    g_bg->AddWebResourceRequestedFilter(kHomeFilter, COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    g_bg->add_WebResourceRequested(
        Callback<ICoreWebView2WebResourceRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT { ServeHome(args, true); return S_OK; }).Get(), nullptr);
    g_bg->add_WebMessageReceived(
        Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                LPWSTR src = nullptr, text = nullptr;
                args->get_Source(&src);
                bool ours = IsHomeUrl(src);
                CoTaskMemFree(src);
                if (ours && SUCCEEDED(args->TryGetWebMessageAsString(&text)) && text) { HandleBgMessage(text); CoTaskMemFree(text); }
                return S_OK;
            }).Get(), nullptr);
    ComPtr<ICoreWebView2_24> bg24;
    if (SUCCEEDED(g_bg.As(&bg24)))
        bg24->add_NotificationReceived(
            Callback<ICoreWebView2NotificationReceivedEventHandler>(
                [](ICoreWebView2*, ICoreWebView2NotificationReceivedEventArgs* args) -> HRESULT {
                    ComPtr<ICoreWebView2Notification> note;
                    if (FAILED(args->get_Notification(&note)) || !note) return S_OK;
                    args->put_Handled(TRUE);
                    ShowToast(note.Get(), L"", true);
                    return S_OK;
                }).Get(), nullptr);
    static const wchar_t* events[] = { L"ServiceWorker.workerRegistrationUpdated", L"ServiceWorker.workerVersionUpdated", L"Target.detachedFromTarget", L"Runtime.bindingCalled" };
    for (const wchar_t* name : events) {
        ComPtr<ICoreWebView2DevToolsProtocolEventReceiver> receiver;
        if (FAILED(g_bg->GetDevToolsProtocolEventReceiver(name, &receiver)) || !receiver) continue;
        receiver->add_DevToolsProtocolEventReceived(
            Callback<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
                [name](ICoreWebView2*, ICoreWebView2DevToolsProtocolEventReceivedEventArgs* args) -> HRESULT {
                    LPWSTR raw = nullptr;
                    args->get_ParameterObjectAsJson(&raw);
                    std::wstring params = TakeString(raw), session;
                    ComPtr<ICoreWebView2DevToolsProtocolEventReceivedEventArgs2> args2;
                    if (SUCCEEDED(ComPtr<ICoreWebView2DevToolsProtocolEventReceivedEventArgs>(args).As(&args2))) { raw = nullptr; args2->get_SessionId(&raw); session = TakeString(raw); }
                    if (g_bg) g_bg->PostWebMessageAsJson((L"{\"t\":\"event\",\"method\":\"" + std::wstring(name) + L"\",\"session\":" + JsonStr(session) +
                        L",\"params\":" + (params.empty() ? L"{}" : params) + L"}").c_str());
                    return S_OK;
                }).Get(), nullptr);
    }
    auto go = [] { if (g_bg) g_bg->Navigate((std::wstring(kHomeOrigin) + L"/push.html").c_str()); };
    // push.html shows the sites' notifications through its own Notification, so allow it
    if (g_profile4 && SUCCEEDED(g_profile4->SetPermissionState(COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS, kHomeOrigin, COREWEBVIEW2_PERMISSION_STATE_ALLOW,
            Callback<ICoreWebView2SetPermissionStateCompletedHandler>([go](HRESULT) -> HRESULT { go(); return S_OK; }).Get()))) return;
    go();
}
static void StartBackground() {
    if (g_bgStarting || !g_env || g_restarting) return;
    g_bgStarting = true;
    g_env->CreateCoreWebView2Controller(g_hwnd,
        Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [](HRESULT res, ICoreWebView2Controller* ctrl) -> HRESULT {
                if (FAILED(res) || !ctrl || g_restarting) { g_bgStarting = false; return S_OK; }
                g_bgController = ctrl;
                g_bgController->put_IsVisible(FALSE);
                g_bgController->put_Bounds(RECT{ 0, 0, 0, 0 });
                g_bgController->get_CoreWebView2(&g_bg);
                if (g_bg) SetupBackground();
                return S_OK;
            }).Get());
}
static void CloseBackground() {
    g_bgReady = false;
    if (g_bgController) g_bgController->Close();
    g_bg.Reset();
    g_bgController.Reset();
}

// ---- A shortcut of a bookmark: first the site's icon (a thread), then the shortcut (WM_APP_SHORTCUT) ----
struct ShortcutAsk { std::wstring where, id, file, url, title; };
static void AskShortcut(const std::wstring& where, const std::wstring& id, const std::wstring& file, const std::wstring& url, const std::wstring& title) {
    auto* a = new ShortcutAsk{ where, id, file, url, title };
    HWND main = g_hwnd;
    std::thread([a, main] {
        EnsureSiteIcon(a->url, nullptr, false);
        if (!PostMessageW(main, WM_APP_SHORTCUT, 0, (LPARAM)a)) delete a;
    }).detach();
}
static void FinishShortcut(ShortcutAsk* a) {
    bool ok = MakeShortcut(a->where, a->id, a->file, a->url, a->title);
    if (g_webview) g_webview->PostWebMessageAsJson((L"{\"type\":\"shortcut\",\"where\":" + JsonStr(a->where) + L",\"ok\":" + (ok ? L"true" : L"false") + L"}").c_str());
    delete a;
}

// ---- A deleted bookmark takes its data along ----
// Always: its shortcuts and their icon. When no other bookmark of the site is left, also the site's
// profile data (cookies, storage, caches, service workers), permissions, push subscriptions,
// notifications in the list and icon.
static void ForgetBookmark(const std::wstring& id, const std::wstring& url, bool site) {
    if (SafeId(id))   // shortcuts may lie on a slow or synced folder: not on the window's thread
        std::thread([id] {
            CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            DeleteShortcutsOf(id);
            DeleteFileW((g_dataDir + L"\\icons\\" + id + L".ico").c_str());
            CoUninitialize();
        }).detach();
    SetBookmarkSize(id, false);
    SetBookmarkLast(id, false);
    std::wstring origin = OriginOfUrl(url);
    if (!site || origin.empty()) return;
    std::wstring icon = SiteIconOf(url);
    if (!icon.empty()) { DeleteFileW(icon.c_str()); DeleteFileW((icon.substr(0, icon.size() - 4) + L".done").c_str()); }
    g_pageAsked.erase(SiteIconName(url));
    ForgetSiteApp(url);
    if (!SiteNotify(origin).empty()) SetSiteNotify(origin, L"");
    { std::lock_guard<std::mutex> lock(g_iconLock); g_iconTried.erase(SiteIconName(url)); }
    bool changed = false;
    for (size_t i = g_notes.size(); i-- > 0;)
        if (OriginOfUrl(g_notes[i].origin) == origin) { HideWindowsNote(g_notes[i]); g_notes.erase(g_notes.begin() + i); changed = true; }
    if (changed) { SaveNotes(); PostNotes(); }
    if (g_webview)
        g_webview->CallDevToolsProtocolMethod(L"Storage.clearDataForOrigin", (L"{\"origin\":" + JsonStr(origin) + L",\"storageTypes\":\"all\"}").c_str(),
            Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>([](HRESULT, LPCWSTR) -> HRESULT { return S_OK; }).Get());
    if (g_profile4) {
        ComPtr<ICoreWebView2Profile4> profile = g_profile4;
        profile->GetNonDefaultPermissionSettings(
            Callback<ICoreWebView2GetNonDefaultPermissionSettingsCompletedHandler>(
                [profile, origin](HRESULT hr, ICoreWebView2PermissionSettingCollectionView* list) -> HRESULT {
                    UINT count = 0;
                    if (FAILED(hr) || !list || FAILED(list->get_Count(&count))) return S_OK;
                    for (UINT i = 0; i < count; i++) {
                        ComPtr<ICoreWebView2PermissionSetting> one;
                        if (FAILED(list->GetValueAtIndex(i, &one)) || !one) continue;
                        COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
                        LPWSTR raw = nullptr;
                        one->get_PermissionKind(&kind); one->get_PermissionOrigin(&raw);
                        if (raw && OriginOfUrl(raw) == origin)
                            profile->SetPermissionState(kind, raw, COREWEBVIEW2_PERMISSION_STATE_DEFAULT,
                                Callback<ICoreWebView2SetPermissionStateCompletedHandler>([](HRESULT) -> HRESULT { return S_OK; }).Get());
                        CoTaskMemFree(raw);
                    }
                    return S_OK;
                }).Get());
    }
    if (g_bg) BgPost(L"{\"t\":\"forget\",\"origin\":" + JsonStr(origin) + L"}");
}

// ---- A site's cache or data is cleared on request ----
// Cache: the site's cache storage and compiled shaders, and the engine's file cache, which is one for all sites.
// Data: cookies, storages, databases, service workers and their push subscriptions.
static void ClearSite(const std::wstring& url, bool cache, bool data) {
    std::wstring origin = OriginOfUrl(url);
    if (origin.empty() || !g_webview || (!cache && !data)) return;
    auto done = Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>([](HRESULT, LPCWSTR) -> HRESULT { return S_OK; });
    std::wstring types = cache && data ? L"all" : cache ? L"cache_storage,shader_cache" : L"cookies,local_storage,indexeddb,file_systems,websql,service_workers";
    g_webview->CallDevToolsProtocolMethod(L"Storage.clearDataForOrigin", (L"{\"origin\":" + JsonStr(origin) + L",\"storageTypes\":\"" + types + L"\"}").c_str(), done.Get());
    if (cache) g_webview->CallDevToolsProtocolMethod(L"Network.clearBrowserCache", L"{}", done.Get());
    if (data && g_bg) BgPost(L"{\"t\":\"forget\",\"origin\":" + JsonStr(origin) + L"}");
}

// ---- Full screen: how to leave it ----
// A line at the top of the screen for a few seconds after going full screen.
// Esc held for a second leaves it, a short press goes to the page.
static const wchar_t* kHintClass = L"WASDLauncherHint";
static const wchar_t* kHintText = L"F11 or hold Esc to exit full screen";
static HWND g_hint = nullptr;
static int g_escHeld = 0;
static LRESULT CALLBACK HintProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_TIMER: DestroyWindow(hwnd); return 0;
    case WM_NCDESTROY: if (g_hint == hwnd) g_hint = nullptr; break;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC dc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        HBRUSH b = CreateSolidBrush(RGB(0x16, 0x1d, 0x2b)); FillRect(dc, &rc, b); DeleteObject(b);
        HBRUSH l = CreateSolidBrush(RGB(0x2a, 0x35, 0x49)); FrameRect(dc, &rc, l); DeleteObject(l);
        HFONT font = ToastFont(14, FW_NORMAL);
        HGDIOBJ old = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(0xe7, 0xeb, 0xf3));
        DrawTextW(dc, kHintText, -1, &rc, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
        SelectObject(dc, old); DeleteObject(font);
        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
static void ShowFullscreenHint(bool on) {
    g_escHeld = 0;
    if (g_hint) DestroyWindow(g_hint);
    if (!on) { KillTimer(g_hwnd, kEscTimer); return; }
    SetTimer(g_hwnd, kEscTimer, 100, nullptr);
    static bool registered = false;
    if (!registered) {
        WNDCLASSW wc{}; wc.lpfnWndProc = HintProc; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = kHintClass;
        RegisterClassW(&wc);
        registered = true;
    }
    HDC dc = GetDC(nullptr);
    HFONT font = ToastFont(14, FW_NORMAL);
    HGDIOBJ old = SelectObject(dc, font);
    SIZE size{}; GetTextExtentPoint32W(dc, kHintText, (int)wcslen(kHintText), &size);
    SelectObject(dc, old); DeleteObject(font); ReleaseDC(nullptr, dc);
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
    int w = size.cx + Dp(44), h = Dp(40);
    g_hint = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT, kHintClass, L"", WS_POPUP,
        (mi.rcMonitor.left + mi.rcMonitor.right - w) / 2, mi.rcMonitor.top + Dp(28), w, h, g_hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_hint) return;
    SetLayeredWindowAttributes(g_hint, 0, 235, LWA_ALPHA);
    int round = 2 /* DWMWCP_ROUND */;
    DwmSetWindowAttribute(g_hint, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof(round));
    ShowWindow(g_hint, SW_SHOWNOACTIVATE);
    SetTimer(g_hint, 1, 4000, nullptr);
}
static void EscTick() {   // ten times a second while in full screen
    bool down = g_fullscreen && GetForegroundWindow() == g_hwnd && (GetAsyncKeyState(VK_ESCAPE) & 0x8000);
    g_escHeld = down ? g_escHeld + 1 : 0;
    if (g_escHeld < 10) return;
    g_escHeld = 0;
    if (g_webview) g_webview->ExecuteScript(L"document.fullscreenElement && document.exitFullscreen()", nullptr);
    SetFullscreen(false);
}

// Replace the engine's pushManager in a site's page with one that asks the launcher (see push.html).
static const wchar_t* kPushScript = LR"JS((() => {
  if (location.hostname === 'wasd.localhost' || window !== top || !window.chrome || !chrome.webview || !('PushManager' in window) || !('serviceWorker' in navigator)) return;
  const wv = chrome.webview, post = wv.postMessage.bind(wv), waiting = new Map();
  let seq = 0;
  const page = Math.random().toString(36).slice(2, 8) + '-';
  wv.addEventListener('message', e => {
    const m = e.data;
    if (!m || typeof m.wasdpush !== 'string' || !waiting.has(m.wasdpush)) return;
    const done = waiting.get(m.wasdpush);
    waiting.delete(m.wasdpush);
    let r = null;
    try { r = JSON.parse(m.r); } catch (x) {}
    done(r);
  });
  const failed = r => new DOMException(r && r.error ? r.error[1] : 'Registration failed - push service error', r && r.error ? r.error[0] : 'AbortError');
  const ask = (op, arg) => new Promise((ok, no) => {
    const id = page + ++seq, timer = setTimeout(() => { waiting.delete(id); no(failed(null)); }, 25000);
    waiting.set(id, r => { clearTimeout(timer); r && !r.error ? ok(r) : no(failed(r)); });
    post('wasdpush\n' + id + '\n' + op + '\n' + JSON.stringify(arg));
  });
  const b64 = v => { const b = v instanceof ArrayBuffer ? new Uint8Array(v) : new Uint8Array(v.buffer, v.byteOffset, v.byteLength); let s = ''; for (const c of b) s += String.fromCharCode(c); return btoa(s).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, ''); };
  const buf = t => Uint8Array.from(atob(t.replace(/-/g, '+').replace(/_/g, '/')), c => c.charCodeAt(0)).buffer;
  const make = (s, scope) => {
    const o = Object.create(PushSubscription.prototype);
    Object.defineProperties(o, { endpoint: { value: s.endpoint, enumerable: true }, expirationTime: { value: null, enumerable: true },
      options: { value: { userVisibleOnly: true, applicationServerKey: s.key ? buf(s.key) : null }, enumerable: true } });
    o.getKey = name => name === 'p256dh' ? buf(s.p256dh) : name === 'auth' ? buf(s.auth) : null;
    o.toJSON = () => ({ endpoint: s.endpoint, expirationTime: null, keys: { p256dh: s.p256dh, auth: s.auth } });
    o.unsubscribe = () => ask('unsubscribe', { scope }).then(r => !!r.ok);
    return o;
  };
  const managers = new WeakMap();
  const manager = reg => {
    let pm = managers.get(reg);
    if (pm) return pm;
    const scope = reg.scope;
    pm = Object.create(PushManager.prototype);
    pm.getSubscription = () => ask('get', { scope }).then(r => r.sub ? make(r.sub, scope) : null);
    pm.permissionState = () => Promise.resolve(Notification.permission === 'default' ? 'prompt' : Notification.permission);
    pm.subscribe = async options => {
      let key = options && options.applicationServerKey;
      key = key == null ? '' : typeof key === 'string' ? key.replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '') : b64(key);
      if (Notification.permission === 'default') await Notification.requestPermission();
      if (Notification.permission !== 'granted') throw new DOMException('Registration failed - permission denied', 'NotAllowedError');
      return make((await ask('subscribe', { scope, key })).sub, scope);
    };
    managers.set(reg, pm);
    return pm;
  };
  Object.defineProperty(ServiceWorkerRegistration.prototype, 'pushManager', { get() { return manager(this); }, configurable: true });
})();)JS";

// Sites are told they run as an installed app. The engine always reports display-mode "browser",
// so a script patches the page before the site's own code runs:
//  - matchMedia() answers display-mode queries as "standalone"
//  - @media (display-mode: ...) rules in readable style sheets (same origin, inline) are rewritten the same way
//  - navigator.standalone is true and getInstalledRelatedApps() names the page's own web app
// showNotification() called from a page becomes a plain Notification (see ShowToast).
static const wchar_t* kInstalledAppScript = LR"JS((() => {
  if (location.hostname === 'wasd.localhost') return;
  const RE = /\(\s*display-mode\s*:\s*([a-z-]+)\s*\)/gi;
  const fix = q => String(q).replace(RE, (m, mode) => mode.toLowerCase() === 'standalone' ? '(min-width: 0px)' : '(max-width: 0px) and (min-width: 1px)');
  try {
    const native = window.matchMedia;
    window.matchMedia = function (q) {
      const text = String(q), fixed = fix(text), list = native.call(window, fixed);
      if (fixed !== text) try { Object.defineProperty(list, 'media', { get: () => text, configurable: true }); } catch (e) {}
      return list;
    };
  } catch (e) {}
  const sheets = () => {
    const walk = rules => { for (const r of rules) { try {
      if (r.media && r.media.mediaText && RE.test(r.media.mediaText)) r.media.mediaText = fix(r.media.mediaText);
      RE.lastIndex = 0;
      if (r.cssRules) walk(r.cssRules);
    } catch (e) {} } };
    for (const s of document.styleSheets) { try { if (s.media && RE.test(s.media.mediaText)) s.media.mediaText = fix(s.media.mediaText); RE.lastIndex = 0; walk(s.cssRules); } catch (e) {} }
  };
  try {
    new MutationObserver(list => { if (list.some(m => [...m.addedNodes].some(n => n.nodeName === 'STYLE' || n.nodeName === 'LINK'))) sheets(); }).observe(document, { childList: true, subtree: true });
    addEventListener('DOMContentLoaded', sheets); addEventListener('load', sheets);
  } catch (e) {}
  try { Object.defineProperty(Navigator.prototype, 'standalone', { get: () => true, configurable: true }); } catch (e) {}
  try { Navigator.prototype.getInstalledRelatedApps = async function () { const l = document.querySelector('link[rel~="manifest"]'); return l ? [{ platform: 'webapp', url: l.href, id: l.href }] : []; }; } catch (e) {}
  try {
    if (self.ServiceWorkerRegistration && self.Notification) ServiceWorkerRegistration.prototype.showNotification = function (title, options) {
      return new Promise((done, fail) => { try { const o = Object.assign({}, options); delete o.actions; new Notification(title, o); done(); } catch (e) { fail(e); } });
    };
  } catch (e) {}
})();)JS";

static void SetupWebView() {
    ComPtr<ICoreWebView2Settings> settings;
    if (SUCCEEDED(g_webview->get_Settings(&settings))) {
        settings->put_IsStatusBarEnabled(FALSE);
        settings->put_AreDefaultContextMenusEnabled(FALSE);
        settings->put_IsZoomControlEnabled(FALSE);
        settings->put_AreDevToolsEnabled(TRUE);
        ComPtr<ICoreWebView2Settings3> s3;
        if (SUCCEEDED(settings.As(&s3))) s3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
        ComPtr<ICoreWebView2Settings4> s4;
        if (SUCCEEDED(settings.As(&s4))) { s4->put_IsPasswordAutosaveEnabled(FALSE); s4->put_IsGeneralAutofillEnabled(FALSE); }
    }

    // The home page is served from the exe.
    g_webview->AddWebResourceRequestedFilter(kHomeFilter, COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    g_webview->add_WebResourceRequested(
        Callback<ICoreWebView2WebResourceRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2WebResourceRequestedEventArgs* args) -> HRESULT {
                ServeHome(args);
                return S_OK;
            }).Get(), nullptr);

    // Only the home page may talk to the exe. Other pages may send push subscription requests only.
    g_webview->add_WebMessageReceived(
        Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                LPWSTR src = nullptr, text = nullptr;
                args->get_Source(&src);
                bool fromHome = IsHomeUrl(src);
                std::wstring origin = src ? OriginOfUrl(src) : L"";
                CoTaskMemFree(src);
                if (SUCCEEDED(args->TryGetWebMessageAsString(&text)) && text) {
                    if (fromHome) HandleHomeMessage(text);
                    else if (wcsncmp(text, L"wasdpush\n", 9) == 0) HandleSiteMessage(origin, text);   // the only thing a site may ask
                    CoTaskMemFree(text);
                }
                return S_OK;
            }).Get(), nullptr);

    // A game page finished loading: schedule the automatic cover frame if the bookmark needs one.
    g_webview->add_NavigationCompleted(
        Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                BOOL ok = FALSE;
                args->get_IsSuccess(&ok);
                CaptionChanged();
                LoadNavIcon();
                KillTimer(g_hwnd, kCoverTimer);
                if (OnHomePage()) {
                    g_playId.clear();
                    ApplyWindowColors(g_bgColor, g_fgColor, g_dark);   // restore the frame from the site's color
                    return S_OK;
                }
                if (ok) AskPageInfo();
                if (!ok || g_playId.empty()) return S_OK;
                if (g_playHost.empty()) {
                    g_playHost = CurrentHost();
                    COLORREF frame;
                    if (ParseHexColor(g_playTheme, frame)) SetFrameColor(frame);
                }
                KeepLastPage();
                if (g_playNeedsCover) SetTimer(g_hwnd, kCoverTimer, kCoverDelayMs, nullptr);
                return S_OK;
            }).Get(), nullptr);

    // Default page background: the theme color for the home page, white for other sites.
    // Sites switch to white when their document is ready.
    g_webview->add_NavigationStarting(
        Callback<ICoreWebView2NavigationStartingEventHandler>(
            [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                DropAsks();   // the page that asked is leaving
                LPWSTR uri = nullptr;
                if (SUCCEEDED(args->get_Uri(&uri)) && uri) { if (IsHomeUrl(uri)) { SetPageBackground(g_bgColor); LeaveBookmarkSize(); } CoTaskMemFree(uri); }
                return S_OK;
            }).Get(), nullptr);
    ComPtr<ICoreWebView2_2> wv2;
    if (SUCCEEDED(g_webview.As(&wv2)))
        wv2->add_DOMContentLoaded(
            Callback<ICoreWebView2DOMContentLoadedEventHandler>(
                [](ICoreWebView2*, ICoreWebView2DOMContentLoadedEventArgs*) -> HRESULT {
                    SetPageBackground(OnHomePage() ? g_bgColor : RGB(255, 255, 255));
                    return S_OK;
                }).Get(), nullptr);

    // The page asks for full screen (element.requestFullscreen): make the window full screen.
    g_webview->add_ContainsFullScreenElementChanged(
        Callback<ICoreWebView2ContainsFullScreenElementChangedEventHandler>(
            [](ICoreWebView2* sender, IUnknown*) -> HRESULT {
                BOOL fs = FALSE;
                sender->get_ContainsFullScreenElement(&fs);
                if (!g_playId.empty() && g_noSiteFullscreen.count(g_playId)) {   // not for this bookmark: the page is taken out of it
                    if (fs) { sender->ExecuteScript(L"document.exitFullscreen()", nullptr); ShowTip(L"Full screen is blocked in the bookmark settings"); }
                    return S_OK;
                }
                SetFullscreen(fs != FALSE);
                return S_OK;
            }).Get(), nullptr);

    {
        ComPtr<ICoreWebView2_8> wv8;
        if (SUCCEEDED(g_webview.As(&wv8)))
            wv8->add_IsMutedChanged(   // the speaker in the title bar, or Ctrl+M in the page
                Callback<ICoreWebView2IsMutedChangedEventHandler>([](ICoreWebView2*, IUnknown*) -> HRESULT { PageMuteRead(); return S_OK; }).Get(), nullptr);
        if (wv8)
            wv8->add_IsDocumentPlayingAudioChanged(
                Callback<ICoreWebView2IsDocumentPlayingAudioChangedEventHandler>(
                    [](ICoreWebView2* sender, IUnknown*) -> HRESULT {
                        ComPtr<ICoreWebView2> view(sender);
                        ComPtr<ICoreWebView2_8> v8;
                        BOOL playing = FALSE;
                        if (SUCCEEDED(view.As(&v8))) v8->get_IsDocumentPlayingAudio(&playing);
                        g_volPlaying = playing != FALSE;
                        PageMuteRead();
                        return S_OK;
                    }).Get(), nullptr);
    }

    g_webview->add_DocumentTitleChanged(
        Callback<ICoreWebView2DocumentTitleChangedEventHandler>(
            [](ICoreWebView2* sender, IUnknown*) -> HRESULT {
                LPWSTR title = nullptr;
                if (SUCCEEDED(sender->get_DocumentTitle(&title)) && title) {
                    SetWindowTextW(g_hwnd, *title ? title : L"WASD Launcher");
                    CoTaskMemFree(title);
                    InvalidateCaption();
                }
                return S_OK;
            }).Get(), nullptr);
    g_webview->add_HistoryChanged(
        Callback<ICoreWebView2HistoryChangedEventHandler>(
            [](ICoreWebView2*, IUnknown*) -> HRESULT {
                InvalidateCaption();
                KeepLastPage();
                return S_OK;
            }).Get(), nullptr);

    // A new window never opens. A clicked target="_blank" link to another host goes to the system browser.
    // Same-host links, sized popups such as sign-in windows and script-opened windows stay here.
    g_webview->add_NewWindowRequested(
        Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [](ICoreWebView2* sender, ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                LPWSTR uri = nullptr;
                if (SUCCEEDED(args->get_Uri(&uri)) && uri) {
                    args->put_Handled(TRUE);
                    BOOL byUser = FALSE, sized = FALSE;
                    args->get_IsUserInitiated(&byUser);
                    ComPtr<ICoreWebView2WindowFeatures> features;
                    if (SUCCEEDED(args->get_WindowFeatures(&features)) && features) features->get_HasSize(&sized);
                    std::wstring host = HostOfUrl(uri);
                    bool web = _wcsnicmp(uri, L"https://", 8) == 0 || _wcsnicmp(uri, L"http://", 7) == 0;
                    if (byUser && !sized && web && !host.empty() && !OnHomePage() && _wcsicmp(host.c_str(), CurrentHost().c_str()) != 0)
                        ShellExecuteW(nullptr, L"open", uri, nullptr, nullptr, SW_SHOWNORMAL);
                    else if (web)
                        sender->Navigate(uri);
                    CoTaskMemFree(uri);
                }
                return S_OK;
            }).Get(), nullptr);

    // Hotkeys come from the WebView, which has the focus.
    g_controller->add_AcceleratorKeyPressed(
        Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
            [](ICoreWebView2Controller*, ICoreWebView2AcceleratorKeyPressedEventArgs* args) -> HRESULT {
                COREWEBVIEW2_KEY_EVENT_KIND kind;
                UINT key = 0;
                args->get_KeyEventKind(&kind);
                args->get_VirtualKey(&key);
                bool sys = kind == COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN;
                if (kind != COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN && !sys) return S_OK;
                if (key == VK_F11) { SetFullscreen(!g_fullscreen); args->put_Handled(TRUE); }
                else if (key == VK_F5) { g_webview->Reload(); args->put_Handled(TRUE); }
                else if (key == VK_F12) { g_webview->OpenDevToolsWindow(); args->put_Handled(TRUE); }
                else if (key == VK_F9) { if (!OnHomePage()) CaptureCover(true); args->put_Handled(TRUE); }
                else if (key == 'M' && GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0 && GetKeyState(VK_SHIFT) >= 0) {   // mute: done here, so the speaker in the title bar always knows
                    COREWEBVIEW2_PHYSICAL_KEY_STATUS status{};
                    args->get_PhysicalKeyStatus(&status);
                    if (!status.WasKeyDown && !PageAddress().empty()) PageMuteToggle();
                    args->put_Handled(TRUE);
                }
                else if (sys && key == VK_LEFT) { g_webview->GoBack(); args->put_Handled(TRUE); }
                else if (sys && key == VK_RIGHT) { g_webview->GoForward(); args->put_Handled(TRUE); }
                return S_OK;
            }).Get(), nullptr);

    g_webview->AddScriptToExecuteOnDocumentCreated(kInstalledAppScript, nullptr);

    g_webview->add_PermissionRequested(
        Callback<ICoreWebView2PermissionRequestedEventHandler>(
            [](ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* args) -> HRESULT {
                COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
                args->get_PermissionKind(&kind);
                if (const wchar_t* what = AskText(kind)) AskPermission(args, what);
                return S_OK;
            }).Get(), nullptr);

    // Drop saved refusals at every start. The launcher never saves one ("Not now" is for one time),
    // a saved one comes from the engine refusing by itself.
    ComPtr<ICoreWebView2_13> wv13;
    ComPtr<ICoreWebView2Profile> profile;
    ComPtr<ICoreWebView2Profile4> profile4;
    if (SUCCEEDED(g_webview.As(&wv13)) && SUCCEEDED(wv13->get_Profile(&profile)) && profile && SUCCEEDED(profile.As(&profile4)))
        profile4->GetNonDefaultPermissionSettings(
            Callback<ICoreWebView2GetNonDefaultPermissionSettingsCompletedHandler>(
                [profile4](HRESULT hr, ICoreWebView2PermissionSettingCollectionView* list) -> HRESULT {
                    UINT count = 0;
                    if (FAILED(hr) || !list || FAILED(list->get_Count(&count))) return S_OK;
                    for (UINT i = 0; i < count; i++) {
                        ComPtr<ICoreWebView2PermissionSetting> one;
                        if (FAILED(list->GetValueAtIndex(i, &one)) || !one) continue;
                        COREWEBVIEW2_PERMISSION_KIND kind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
                        COREWEBVIEW2_PERMISSION_STATE state = COREWEBVIEW2_PERMISSION_STATE_DEFAULT;
                        LPWSTR origin = nullptr;
                        one->get_PermissionKind(&kind); one->get_PermissionState(&state); one->get_PermissionOrigin(&origin);
                        if (kind == COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS && state == COREWEBVIEW2_PERMISSION_STATE_DENY && origin)
                            profile4->SetPermissionState(kind, origin, COREWEBVIEW2_PERMISSION_STATE_DEFAULT,
                                Callback<ICoreWebView2SetPermissionStateCompletedHandler>([](HRESULT) -> HRESULT { return S_OK; }).Get());
                        CoTaskMemFree(origin);
                    }
                    return S_OK;
                }).Get());

    g_profile4 = profile4;
    ApplyTheme();
    g_webview->AddScriptToExecuteOnDocumentCreated(kPushScript, nullptr);
    if (ReadSettings().subs > 0) StartBackground();

    ComPtr<ICoreWebView2_24> wv24;
    if (SUCCEEDED(g_webview.As(&wv24)))
        wv24->add_NotificationReceived(
            Callback<ICoreWebView2NotificationReceivedEventHandler>(
                [](ICoreWebView2*, ICoreWebView2NotificationReceivedEventArgs* args) -> HRESULT {
                    ComPtr<ICoreWebView2Notification> note;
                    if (FAILED(args->get_Notification(&note)) || !note) return S_OK;
                    LPWSTR origin = nullptr;
                    args->get_SenderOrigin(&origin);
                    args->put_Handled(TRUE);
                    ShowToast(note.Get(), TakeString(origin));
                    return S_OK;
                }).Get(), nullptr);

    ResizeWebView();
    g_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    std::wstring startUrl, startSrc;
    if (!g_startBookmark.empty() && !g_startDone && SafeFileName(g_startBookmark + L".x") && FindBookmark(g_startBookmark, startUrl, startSrc) && !OriginOfUrl(startUrl).empty()) {
        g_startDone = true;   // a bookmark's shortcut: open its site at once
        g_playId = g_startBookmark;
        g_playHost.clear();
        { std::wstring last = LastPageOf(g_startBookmark); if (!last.empty()) startUrl = last; }
        if (!g_startPage.empty() && OriginOfUrl(g_startPage) == OriginOfUrl(startUrl)) startUrl = g_startPage;   // --page: a page of the same site only
        g_playNeedsCover = startSrc != L"meta" && startSrc != L"game";
        g_webview->Navigate(startUrl.c_str());
    } else {
        if (!g_startDone) g_startBookmark.clear();
        g_webview->Navigate(kHomeUrl);
    }
}

// The main page's controller, InPrivate for a bookmark with that option.
static __declspec(noinline) HRESULT MakeMainView(ICoreWebView2Environment* env, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler* made) {
    if (!g_private) return env->CreateCoreWebView2Controller(g_hwnd, made);
    ComPtr<ICoreWebView2Environment10> env10;
    ComPtr<ICoreWebView2ControllerOptions> opt;
    HRESULT hr = env->QueryInterface(IID_PPV_ARGS(&env10));
    if (SUCCEEDED(hr)) hr = env10->CreateCoreWebView2ControllerOptions(&opt);
    if (SUCCEEDED(hr)) hr = opt->put_IsInPrivateModeEnabled(TRUE);
    if (SUCCEEDED(hr)) hr = env10->CreateCoreWebView2ControllerWithOptions(g_hwnd, opt.Get(), made);
    return hr;
}

static void CreateWebView() {
    std::wstring args = kBrowserArgs;
    if (!g_flags.empty()) args += L" " + g_flags;

    auto options = Make<CoreWebView2EnvironmentOptions>();
    options->put_AdditionalBrowserArguments(args.c_str());

    std::wstring profile = g_dataDir + L"\\profile";
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        nullptr, profile.c_str(), options.Get(),
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [](HRESULT res, ICoreWebView2Environment* env) -> HRESULT {
                if (FAILED(res) || !env) { Fail(L"WebView2 failed to start.", res); return S_OK; }
                g_env = env;
                auto made = Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                        [](HRESULT res2, ICoreWebView2Controller* ctrl) -> HRESULT {
                            if (FAILED(res2) || !ctrl) { Fail(L"WebView2 failed to start.", res2); return S_OK; }
                            g_controller = ctrl;
                            PageVisibility();
                            g_controller->get_CoreWebView2(&g_webview);
                            bool dark = ThemeIsDark();
                            ApplyWindowColors(dark ? kDarkBg : kLightBg, dark ? kDarkFg : kLightFg, dark);
                            SetupWebView();
                            return S_OK;
                        });
                if (FAILED(MakeMainView(env, made.Get()))) Fail(L"WebView2 failed to start.", E_NOINTERFACE);
                return S_OK;
            }).Get());
    if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {   // no WebView2 Runtime on this computer
        if (MessageBoxW(g_hwnd, L"WebView2 Runtime is not installed.\nOpen its download page at Microsoft?", L"WASD Launcher", MB_ICONERROR | MB_YESNO) == IDYES)
            ShellExecuteW(nullptr, L"open", L"https://developer.microsoft.com/microsoft-edge/webview2/", nullptr, nullptr, SW_SHOWNORMAL);
        PostQuitMessage(1);
    } else if (FAILED(hr)) Fail(L"WebView2 not found.", hr);
}

// Another launcher changed something (TellOthers).
static void OthersChanged(WPARAM what) {
    if (what == 2) { BeginRestart(); return; }
    if (what == 3) { SyncNotes(); PostNotes(); return; }
    LoadOptions();
    g_theme.clear();
    g_notify = ReadSettings().notify;
    if (g_notify != L"app") CloseAllToasts();
    g_siteNotifyRead = false;
    PostSubs();
    ApplyTheme();
    if (g_webview && !g_restarting && OnHomePage()) g_webview->PostWebMessageAsJson(L"{\"type\":\"refresh\"}");
}
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    LRESULT buttons = 0;   // Minimize, Maximize and Close of Windows inside the client area
    if (DwmDefWindowProc(hwnd, msg, wp, lp, &buttons)) return buttons;
    if (msg == ChangedMsg() && msg >= 0xC000 && wp == 4) {   // another window installed the update
        g_updateDone = true;
        if (g_updateUrl.empty()) g_updateUrl = L"-";
        CaptionChanged(); InvalidateCaption();
        return 0;
    }
    if (msg == ChangedMsg() && msg >= 0xC000) { OthersChanged(wp); return 0; }
    if (msg == TaskbarMsg() && msg >= 0xC000) { if (g_inTray) TrayIcon(true); return 0; }
    switch (msg) {
    case WM_APP_REPLY: {
        std::unique_ptr<std::wstring> json((std::wstring*)lp);
        if (OnHomePage()) g_webview->PostWebMessageAsJson(json->c_str());
        else g_pendingReplies.push_back(*json);   // a game is open, the home page gets it on its next load
        return 0;
    }
    case WM_KEYDOWN:   // Ctrl+M while the window itself has the keys, not the page: the engine does not see it then
        if (wp == 'M' && GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0 && GetKeyState(VK_SHIFT) >= 0 && !(lp & 0x40000000) && !PageAddress().empty()) { PageMuteToggle(); return 0; }
        break;
    case WM_APP_NOTE_OPEN: if (wp) DismissNote((long long)lp); else OpenNote((long long)lp); return 0;
    case WM_APP_NOTE_WINDOWS: if (!PostWindowsNote((long long)lp)) ToastInstead((long long)lp); return 0;
    case WM_APP_NOTES: PostNotes(); return 0;
    case WM_APP_SHORTCUT: FinishShortcut((ShortcutAsk*)lp); return 0;
    case WM_APP_UPDATE: UpdateMessage(wp, lp); return 0;
    case WM_APP_RELAUNCH:
        if (!g_restarting) return 0;
        g_restarting = false;
        KillTimer(hwnd, kRelaunchTimer);
        g_env.Reset();
        Relaunch();
        DestroyWindow(hwnd);
        return 0;
    case WM_TIMER:
        if (wp == kRelaunchTimer) { PostMessageW(hwnd, WM_APP_RELAUNCH, 0, 0); return 0; }
        if (wp == kVolFadeTimer) {
            int target = VolumeWanted() ? 255 : 0;
            if (g_volAlpha == target) KillTimer(hwnd, kVolFadeTimer);
            else { g_volAlpha += max(-24, min(24, target - g_volAlpha)); InvalidateCaption(); }
            return 0;
        }
        if (wp == kUpdateTimer) { SetTimer(hwnd, kUpdateTimer, 6 * 60 * 60 * 1000, nullptr); CheckUpdate(); return 0; }
        if (wp == kWindowsGoneTimer) { ForgetInWindowsAgain(); return 0; }
        if (wp == kEscTimer) { EscTick(); return 0; }
        if (wp == kSizeTimer) { SizeStep(); return 0; }
        if (wp == kNoteTimer) {
            KillTimer(hwnd, kNoteTimer);
            if (g_webview && !g_noteWaits.empty() && MainOrigin() != g_noteWaits && !OpenInOwnWindow(g_noteWaits, L"")) {
                g_webview->Navigate((g_noteWaits + L"/").c_str());
                ShowMain();
                SetForegroundWindow(hwnd);
            }
            g_noteWaits.clear();
            return 0;
        }
        if (wp == kCoverTimer) {
            KillTimer(hwnd, kCoverTimer);
            if (g_playNeedsCover && !OnHomePage()) CaptureCover(false);
            return 0;
        }
        break;
    // F1 never reaches AcceleratorKeyPressed, so it is a hotkey registered while this window is active.
    case WM_APP_EXPORT: ExportBookmarks(); return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == kMoreCopy || LOWORD(wp) == kMoreOpen) { MoreCommand(LOWORD(wp)); return 0; }
        if (LOWORD(wp) >= kNavFirst && LOWORD(wp) < kNavFirst + 4) { NavCommand(LOWORD(wp) - kNavFirst); return 0; }
        if (LOWORD(wp) == kUpdateNow) { InstallUpdate(); return 0; }
        if (LOWORD(wp) == kMoreSettings) {
            if (!PageAddress().empty()) OpenSettings();
            else if (g_webview && OnHomePage()) g_webview->PostWebMessageAsJson(L"{\"type\":\"settings\"}");
            return 0;
        }
        if (LOWORD(wp) == kMoreBookmark) { if (!g_playId.empty()) OpenSettings(g_playId); return 0; }
        if (LOWORD(wp) == kSettingsClose) { CloseSettings(); return 0; }
        if (LOWORD(wp) == kTrayOpen) { ShowMain(); SetForegroundWindow(hwnd); return 0; }
        if (LOWORD(wp) == kTraySettings || LOWORD(wp) == kTrayBookmark) {   // the window comes back with the settings open
            ShowMain(); SetForegroundWindow(hwnd);
            if (LOWORD(wp) == kTrayBookmark) { if (!g_playId.empty()) OpenSettings(g_playId); }
            else if (!PageAddress().empty()) OpenSettings();
            else if (g_webview && OnHomePage()) g_webview->PostWebMessageAsJson(L"{\"type\":\"settings\"}");
            return 0;
        }
        if (LOWORD(wp) == kTrayExit) { PostMessageW(hwnd, WM_CLOSE, 0, 0); return 0; }
        break;
    case WM_MEASUREITEM: if (MenuMeasure((MEASUREITEMSTRUCT*)lp)) return TRUE; break;
    case WM_DRAWITEM: if (MenuDraw((DRAWITEMSTRUCT*)lp)) return TRUE; break;
    case WM_NCACTIVATE:
        g_capActive = wp != 0;
        InvalidateCaption();
        break;
    case WM_NCCALCSIZE:   // no title bar of Windows above the client area: its place is the top of the client area
        if (wp && HasCaption(hwnd)) {
            NCCALCSIZE_PARAMS* size = (NCCALCSIZE_PARAMS*)lp;
            LONG top = size->rgrc[0].top;
            DefWindowProcW(hwnd, msg, wp, lp);
            size->rgrc[0].top = top;
            return 0;
        }
        break;
    case WM_NCHITTEST: return CaptionHit(hwnd, DefWindowProcW(hwnd, msg, wp, lp), lp);
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        PaintCaption(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE:
    case WM_MOUSELEAVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_CAPTURECHANGED:
        CaptionMouse(hwnd, msg, (short)LOWORD(lp), (short)HIWORD(lp));
        break;
    case WM_COPYDATA: {   // a link from a launcher started by it (HandOverLink)
        const COPYDATASTRUCT* data = (const COPYDATASTRUCT*)lp;
        if (!data || data->dwData != kLinkData || data->cbData < sizeof(wchar_t) || data->cbData > 200000) return 0;
        std::wstring link((const wchar_t*)data->lpData, data->cbData / sizeof(wchar_t));
        link.resize(wcsnlen(link.c_str(), link.size()));
        ReceiveLink(link);
        return 1;
    }
    case WM_SETTINGCHANGE:   // Windows went light or dark
        if (lp && wcscmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0) ApplyTheme();
        break;
    case WM_ACTIVATE:
        if (LOWORD(wp) != WA_INACTIVE) RegisterHotKey(hwnd, kHomeHotkey, MOD_NOREPEAT, VK_F1); else UnregisterHotKey(hwnd, kHomeHotkey);
        break;
    case WM_SETFOCUS:   // the keyboard belongs to the page (or to the settings over it), not to the frame
        if (g_setController) g_setController->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        else if (g_controller) g_controller->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
        return 0;
    case WM_HOTKEY:
        if (wp == kHomeHotkey && g_webview && !g_restarting) { SetFullscreen(false); g_webview->Navigate(kHomeUrl); }
        return 0;
    case WM_SIZE:
        if (wp == SIZE_MAXIMIZED || wp == SIZE_RESTORED) KeepBookmarkMax(wp == SIZE_MAXIMIZED);
        PageVisibility();
        ResizeWebView();
        PlaceAsk();
        CaptionChanged();
        return 0;
    case WM_EXITSIZEMOVE:
        KeepBookmarkSize();
        break;
    case WM_MOVE:
        if (g_controller) g_controller->NotifyParentWindowPositionChanged();
        PlaceAsk();
        break;
    case WM_ERASEBKGND: {   // the theme color until the page covers the window
        RECT rc;
        GetClientRect(hwnd, &rc);
        rc.top = min(rc.bottom, (LONG)CaptionH());   // the title bar is drawn in WM_PAINT
        HBRUSH b = CreateSolidBrush(g_bgColor);
        FillRect((HDC)wp, &rc, b);
        DeleteObject(b);
        return 1;
    }
    case WM_APP_TRAY:
        if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) { ShowMain(); SetForegroundWindow(hwnd); }
        else if (lp == WM_RBUTTONUP) TrayMenu();
        return 0;
    case WM_SYSCOMMAND:
        if ((wp & 0xFFF0) == SC_MINIMIZE && !g_restarting) {
            auto own = g_playId.empty() ? g_trayFor.end() : g_trayFor.find(g_playId);
            if (own == g_trayFor.end() ? g_trayOpt : own->second) { ToTray(); return 0; }
        }
        break;
    case WM_CLOSE:
        if (!g_restarting) SaveWindowPlace();
        break;
    case WM_DESTROY:
        if (g_inTray) TrayIcon(false);
        DropAsks();
        CloseAllToasts();
        CloseBackground();
        g_profile4.Reset();
        if (g_controller) g_controller->Close();
        g_webview.Reset();
        g_controller.Reset();
        g_env.Reset();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR cmdLine, int nShow) {

    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    PathRemoveFileSpecW(exe);
    g_dataDir = std::wstring(exe) + L"\\data";
    g_thumbDir = g_dataDir + L"\\thumbs";
    CreateDirectoryW(g_dataDir.c_str(), nullptr);
    CreateDirectoryW(g_thumbDir.c_str(), nullptr);

    auto trim = [](std::wstring v) {
        while (!v.empty() && iswspace(v.front())) v.erase(0, 1);
        while (!v.empty() && iswspace(v.back())) v.pop_back();
        return v;
    };
    g_cmdFlags = trim(cmdLine ? cmdLine : L"");
    std::wstring startLink = LinkOf(g_cmdFlags);
    if (!startLink.empty()) {
        g_cmdFlags.clear();   // a link from outside: the rest of its command line is ignored
        g_byLink = true;
        if (HandOverLink(startLink)) return 0;
        g_pendingReplies.push_back(L"{\"type\":\"link\",\"link\":" + JsonStr(startLink) + L"}");
    }
    RegisterLinks();
    {   // --bookmark=<id> is the launcher's own, cut from the engine's flags
        for (int i = 0; i < 2; i++) {   // and --page=<address> with it
            const std::wstring key = i ? L"--page=" : L"--bookmark=";
            size_t at = g_cmdFlags.find(key);
            if (at == std::wstring::npos || (at != 0 && !iswspace(g_cmdFlags[at - 1]))) continue;
            size_t end = at + key.size();
            while (end < g_cmdFlags.size() && !iswspace(g_cmdFlags[end])) end++;
            (i ? g_startPage : g_startBookmark) = g_cmdFlags.substr(at + key.size(), end - at - key.size());
            g_cmdFlags = trim(g_cmdFlags.erase(at, end - at));
        }
    }
    bool autoStart = false;
    {   // --autostart (the Run entry) too
        const std::wstring key = L"--autostart";
        size_t at = g_cmdFlags.find(key);
        if (at != std::wstring::npos && (at == 0 || iswspace(g_cmdFlags[at - 1])) && (at + key.size() == g_cmdFlags.size() || iswspace(g_cmdFlags[at + key.size()]))) {
            autoStart = true;
            g_cmdFlags = trim(g_cmdFlags.erase(at, key.size()));
            if (g_cmdFlags.empty()) g_byLink = true;   // a restart for new launch flags is an ordinary start, not minimized
        }
    }
    LoadOptions();
    {   // the exe was moved, update the Run entry
        std::wstring run;
        if (AutostartOn(&run) && run != RunCommand()) SetAutostart(true);
    }
    g_savedFlags = trim(ReadSettings().flags);
    LoadNotes();
    StartGdiplus();
    g_savedFlags.erase(std::remove(g_savedFlags.begin(), g_savedFlags.end(), L'\r'), g_savedFlags.end());
    std::wstring flat = g_savedFlags;
    for (auto& c : flat) if (c == L'\n') c = L' ';
    g_flags = trim(flat + L" " + g_cmdFlags);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = CreateSolidBrush(ThemeIsDark() ? kDarkBg : kLightBg);
    wc.hIcon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR);
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    wc.lpszClassName = kMainClass;
    RegisterClassExW(&wc);

    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"WASD Launcher", WS_OVERLAPPEDWINDOW,
                             CW_USEDEFAULT, CW_USEDEFAULT, 1280, 800, nullptr, nullptr, hInst, nullptr);
    if (!g_hwnd) return 1;
    SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    CaptionChanged();
    RemoveOldExe();
    SetTimer(g_hwnd, kUpdateTimer, 5000, nullptr);
    // Same place and size as last time. The first run, and a bookmark in a window of its own, open in the middle of the main screen.
    std::string place;
    if (g_startBookmark.empty() && ReadFileBytes(g_dataDir + L"\\window.bin", place) && place.size() == sizeof(WINDOWPLACEMENT)) {
        WINDOWPLACEMENT wp;
        memcpy(&wp, place.data(), sizeof(wp));
        if (wp.showCmd == SW_SHOWMINIMIZED || wp.showCmd == SW_MINIMIZE || wp.showCmd == SW_HIDE) wp.showCmd = SW_SHOWNORMAL;
        nShow = (int)wp.showCmd;
        wp.showCmd = SW_HIDE;
        SetWindowPlacement(g_hwnd, &wp);
    } else {
        RECT wa;
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
        int dpi = (int)GetDpiForSystem();
        int w = min(MulDiv(1280, dpi, 96), (int)(wa.right - wa.left)), h = min(MulDiv(800, dpi, 96), (int)(wa.bottom - wa.top));
        SetWindowPos(g_hwnd, nullptr, wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - h) / 2, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (!g_startBookmark.empty()) ReadBookmarkOptions(g_startBookmark);
    {
        std::wstring url, src;
        if (SafeFileName(g_startBookmark + L".x") && FindBookmark(g_startBookmark, url, src)) {
            g_ownWindow = true;
            OwnTaskbarButton(g_startBookmark, HostOfUrl(url.c_str()));
        }
    }
    if (!g_startBookmark.empty() && !(autoStart && g_startMin)) EnterBookmarkSize(g_startBookmark, true, &nShow);
    {
        bool dark = ThemeIsDark();
        ApplyWindowColors(dark ? kDarkBg : kLightBg, dark ? kDarkFg : kLightFg, dark);
    }
    {   // The engine paints this color before the first frame of a page.
        wchar_t c[16];
        swprintf_s(c, L"0xFF%02X%02X%02X", GetRValue(g_bgColor), GetGValue(g_bgColor), GetBValue(g_bgColor));
        SetEnvironmentVariableW(L"WEBVIEW2_DEFAULT_BACKGROUND_COLOR", c);
    }
    if (autoStart && g_startMin && g_trayOpt) {
        g_trayShow = nShow;
        ToTray();
    } else if (autoStart && g_startMin) {
        WINDOWPLACEMENT wp{ sizeof(wp) };
        GetWindowPlacement(g_hwnd, &wp);
        wp.showCmd = SW_SHOWMINNOACTIVE;
        if (nShow == SW_SHOWMAXIMIZED) wp.flags |= WPF_RESTORETOMAXIMIZED;
        SetWindowPlacement(g_hwnd, &wp);
    } else {
        ShowWindow(g_hwnd, nShow);
    }
    UpdateWindow(g_hwnd);

    CreateWebView();

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    CoUninitialize();
    return (int)m.wParam;
}
