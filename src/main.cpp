// Left4Tracker
// Logs the players you meet in Left 4 Dead 2: when, how often, for how long, plus their public Steam profile.
// It reads the game's own `status` command through the netcon port (-netconport); it never touches game memory.

#include "imgui.h"
#include "imgui_internal.h"   // ShadeVertsLinearColorGradientKeepAlpha
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include <d3d11.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windows.h>
#include <commdlg.h>
#include <windowsx.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "app.h"
#include "firewall.h"
#include "i18n.h"
#include "sound.h"
#include "theme.h"
#include "util.h"
#include "version.h"

// ---------------------------------------------------------------- D3D11 plumbing (from the ImGui example)

static ID3D11Device* g_device = nullptr;
static ID3D11DeviceContext* g_context = nullptr;
static IDXGISwapChain* g_swapChain = nullptr;
static ID3D11RenderTargetView* g_rtv = nullptr;
static bool g_occluded = false;
static UINT g_resizeW = 0, g_resizeH = 0;
static HWND g_hwnd = nullptr;
static const int kHotkeyId = 1;      // main window (Insert by default)
static const int kHudHotkeyId = 2;   // mini HUD (F10 by default)

double NowSec() { return (double)GetTickCount64() / 1000.0; }

// Borderless window: the title bar is drawn by ImGui; WM_NCHITTEST uses these (client pixels).
static float g_scale = 1.0f;
static float g_titleBarHeight = 0;
static float g_titleButtonsX = 0;
static UiFonts g_fonts;

static void CreateRenderTarget() {
    ID3D11Texture2D* back = nullptr;
    g_swapChain->GetBuffer(0, IID_PPV_ARGS(&back));
    g_device->CreateRenderTargetView(back, nullptr, &g_rtv);
    back->Release();
}

static void CleanupRenderTarget() {
    if (g_rtv) { g_rtv->Release(); g_rtv = nullptr; }
}

static bool CreateDeviceD3D(HWND hwnd) {
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate = {60, 1};
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL level;
    const D3D_FEATURE_LEVEL levels[2] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2,
                                               D3D11_SDK_VERSION, &sd, &g_swapChain, &g_device, &level, &g_context);
    if (hr == DXGI_ERROR_UNSUPPORTED)
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, levels, 2, D3D11_SDK_VERSION,
                                           &sd, &g_swapChain, &g_device, &level, &g_context);
    if (hr != S_OK) return false;
    CreateRenderTarget();
    return true;
}

static void CleanupDeviceD3D() {
    CleanupRenderTarget();
    if (g_swapChain) { g_swapChain->Release(); g_swapChain = nullptr; }
    if (g_context) { g_context->Release(); g_context = nullptr; }
    if (g_device) { g_device->Release(); g_device = nullptr; }
}

// ---------------------------------------------------------------- App state (app.h)

static App* g_app = nullptr;

float S(float v) { return v * g_scale; }

void Toast(App& a, const std::string& text) {
    a.toast = text;
    a.toastUntil = NowSec() + 3.0;
}

static void ApplyWindowOptions(App& a) {
    SetWindowPos(g_hwnd, a.cfg.alwaysOnTop ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    UnregisterHotKey(g_hwnd, kHotkeyId);
    UnregisterHotKey(g_hwnd, kHudHotkeyId);
    a.hotkeyFailed[0] = a.hotkeyFailed[1] = false;
    if (a.capturingKey >= 0) return;   // keys are being rebound: don't let them fire
    if (a.cfg.mainHotkey)
        a.hotkeyFailed[0] = !RegisterHotKey(g_hwnd, kHotkeyId, a.cfg.mainKeyMods | MOD_NOREPEAT, a.cfg.mainKey);
    if (a.cfg.hudHotkey)
        a.hotkeyFailed[1] = !RegisterHotKey(g_hwnd, kHudHotkeyId, a.cfg.hudKeyMods | MOD_NOREPEAT, a.cfg.hudKey);
}

static void AsyncToast(App& a, const std::string& text) {
    std::lock_guard<std::mutex> lk(a.asyncMu);
    a.asyncToasts.push_back(text);
}

// Disconnects from a blocked server (any thread).
static void LeaveBlockedServer(App& a, const std::string& what) {
    int64_t now = NowUnix();
    if (now - a.lastAutoLeave < 5) return;   // "Connecting to" and "Connected to" both get here
    a.lastAutoLeave = now;
    a.netcon.SendCommand("disconnect");
    a.tracker->Notice(Fmt(Tr(N_("Left blocked server %s")).c_str(), what.c_str()));   // Tr: T() is for the UI thread
}

static void StartNetcon(App& a) {
    a.netconStarted = true;
    a.netcon.Start(a.cfg.netconPort, a.cfg.netconPassword, a.cfg.pollSeconds,
                   [&a](const StatusSnapshot& s) { a.tracker->OnSnapshot(s); },
                   [&a](const std::string& line, bool cut) {
                       if (!a.tracker->OnConsoleLine(line, cut)) return;
                       // Joining a server: ask for `status` every second so its name shows before the map loads.
                       a.netcon.PollFastFor(60);
                       if (!a.cfg.autoLeaveBlocked) return;
                       LobbyState l = a.tracker->Lobby();
                       if (a.db.IsServerBlocked(IpOnly(l.joiningAddress), l.joiningName))
                           LeaveBlockedServer(a, l.joiningName.empty() ? l.joiningAddress : l.joiningName);
                   });
}

static bool IsPrivateIp(const std::string& ip) {
    unsigned b1 = 0, b2 = 0;
    sscanf_s(ip.c_str(), "%u.%u", &b1, &b2);
    return b1 == 10 || b1 == 127 || b1 == 0 || (b1 == 192 && b2 == 168) || (b1 == 172 && b2 >= 16 && b2 <= 31);
}

// Adds a firewall rule in the background (Windows asks for permission first).
static void FirewallAsync(App& a, const std::string& ip, bool block, int64_t unblockId) {
    a.firewallBusy++;
    // Kept, not detached: it uses App, so exiting waits for it
    a.firewallThreads.emplace_back([&a, ip, block, unblockId] {
        bool ok = block ? FirewallBlockIp(ip) : FirewallUnblockIp(ip);
        if (ok && block) a.db.SetBlockedFirewall(ip, true);
        if (ok && !block) a.db.UnblockServer(unblockId);
        if (block) AsyncToast(a, ok ? Fmt(Tr(N_("Firewall rule added: %s can't be reached any more.")).c_str(), ip.c_str())
                                    : Tr(N_("No firewall rule (permission refused?). Auto-leave still works.")));
        else AsyncToast(a, ok ? Fmt(Tr(N_("Unblocked %s.")).c_str(), ip.c_str())
                              : Tr(N_("Couldn't remove the firewall rule (permission refused?).")));
        a.firewallBusy--;
    });
}

static void BlockServer(App& a, const std::string& address, const std::string& name) {
    std::string ip = IpOnly(address);
    if (ip.empty() && name.empty()) return;
    a.db.BlockServer(ip, name, NowUnix());
    a.blocked = a.db.ListBlocked();
    if (!ip.empty() && !IsPrivateIp(ip)) FirewallAsync(a, ip, true, 0);
    else Toast(a, Fmt(T("Blocked %s (by name: its real ip isn't known)."), (name.empty() ? ip : name).c_str()));
}

static void UnblockServer(App& a, const BlockedServer& b) {
    if (b.firewall && !b.ip.empty()) {
        FirewallAsync(a, b.ip, false, b.id);   // the entry goes once the rule is gone
    } else {
        a.db.UnblockServer(b.id);
        a.blocked = a.db.ListBlocked();
        Toast(a, Fmt(T("Unblocked %s."), (b.name.empty() ? b.ip : b.name).c_str()));
    }
}

// "Block server" button for the server you're on (or joining).
static void BlockButton(App& a, const std::string& address, const std::string& name) {
    ImGui::SameLine();
    bool blocked = a.db.IsServerBlocked(IpOnly(address), name);
    ImGui::BeginDisabled(blocked);
    if (ImGui::SmallButton(blocked ? T("Blocked") : T("Block server"))) BlockServer(a, address, name);
    ImGui::EndDisabled();
    if (!blocked && ImGui::IsItemHovered())
        ImGui::SetTooltip(T("Never play here again: adds a Windows Firewall rule for %s\n"
                          "(Windows asks for permission) and leaves the server."),
                          IpOnly(address).empty() ? T("this server") : IpOnly(address).c_str());
}

// HUD settings apply live; write the file once the slider has settled.
void SaveConfigSoon(App& a) { a.saveConfigAt = NowSec() + 0.5; }

static std::string KeyName(unsigned vk, unsigned mods) {
    std::string s;
    if (mods & MOD_CONTROL) s += "Ctrl+";
    if (mods & MOD_SHIFT) s += "Shift+";
    if (mods & MOD_ALT) s += "Alt+";
    UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    switch (vk) {   // keys that share a scan code with the numpad need the "extended" bit
        case VK_INSERT: case VK_DELETE: case VK_HOME: case VK_END: case VK_PRIOR: case VK_NEXT:
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_DIVIDE: case VK_NUMLOCK:
        case VK_RCONTROL: case VK_RMENU: case VK_SNAPSHOT:
            sc |= 0x100;
            break;
    }
    wchar_t buf[64];
    if (vk == VK_PAUSE) s += "Pause";
    else if (sc && GetKeyNameTextW((LONG)(sc << 16), buf, 64) > 0) s += Narrow(buf);
    else s += Fmt(T("Key %u"), vk);
    return s;
}

static bool IsModifierKey(int vk) {
    switch (vk) {
        case VK_SHIFT: case VK_CONTROL: case VK_MENU: case VK_LSHIFT: case VK_RSHIFT: case VK_LCONTROL:
        case VK_RCONTROL: case VK_LMENU: case VK_RMENU: case VK_LWIN: case VK_RWIN: case VK_CAPITAL:
            return true;
    }
    return false;
}

static void StartKeyCapture(App& a, int which) {
    a.capturingKey = which;
    for (int vk = 0; vk < 256; ++vk) a.keyHeldAtCapture[vk] = (GetAsyncKeyState(vk) & 0x8000) != 0;
    UnregisterHotKey(g_hwnd, kHotkeyId);
    UnregisterHotKey(g_hwnd, kHudHotkeyId);
}

// Called every loop while rebinding: the next key pressed (with Ctrl/Shift/Alt) becomes the hotkey.
static void PollKeyCapture(App& a) {
    if (a.capturingKey < 0) return;
    for (int vk = 0x08; vk <= 0xFE; ++vk) {
        bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
        if (!down) { a.keyHeldAtCapture[vk] = false; continue; }
        if (a.keyHeldAtCapture[vk] || IsModifierKey(vk)) continue;

        int which = a.capturingKey;
        a.capturingKey = -1;
        if (vk != VK_ESCAPE) {
            unsigned mods = 0;
            if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
            if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
            if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
            unsigned otherKey = which == 0 ? a.cfg.hudKey : a.cfg.mainKey;
            unsigned otherMods = which == 0 ? a.cfg.hudKeyMods : a.cfg.mainKeyMods;
            if ((unsigned)vk == otherKey && mods == otherMods) {
                Toast(a, Fmt(T("%s is already used by the other hotkey."), KeyName(vk, mods).c_str()));
            } else {
                (which == 0 ? a.cfg.mainKey : a.cfg.hudKey) = (unsigned)vk;
                (which == 0 ? a.cfg.mainKeyMods : a.cfg.hudKeyMods) = mods;
                SaveConfigSoon(a);
                Toast(a, Fmt(T("Hotkey set to %s."), KeyName(vk, mods).c_str()));
            }
        }
        ApplyWindowOptions(a);
        return;
    }
}

static void LoadEditBuffers(App& a) {
    strncpy_s(a.keyBuf, a.cfg.apiKey.c_str(), _TRUNCATE);
    strncpy_s(a.pwBuf, a.cfg.netconPassword.c_str(), _TRUNCATE);
    a.portEdit = a.cfg.netconPort;
    a.pollEdit = a.cfg.pollSeconds;
    strncpy_s(a.gameDirBuf, a.cfg.gameDir.c_str(), _TRUNCATE);
}

static void LoadDetail(App& a, bool resetEditors) {
    a.detailFound = a.selected && a.db.GetPlayer(a.selected, a.detail);
    if (!a.detailFound) return;
    a.detailGames = a.db.GetPlayerGames(a.selected);
    a.detailEncounters = a.db.GetLegacyEncounters(a.selected);
    a.detailNames = a.db.GetNames(a.selected);
    a.detailChat = a.db.GetChat(a.selected, "", 200);
    if (resetEditors) {
        strncpy_s(a.noteBuf, a.detail.note.c_str(), _TRUNCATE);
        strncpy_s(a.tagsBuf, a.detail.tags.c_str(), _TRUNCATE);
    }
}

// Clicking the player whose details are open closes the panel; any other player opens it.
static void Select(App& a, uint64_t sid) {
    if (a.selected == sid && a.cfg.detailOpen) {
        a.cfg.detailOpen = false;
        SaveConfigSoon(a);
        return;
    }
    if (!a.cfg.detailOpen) {
        a.cfg.detailOpen = true;
        SaveConfigSoon(a);
    }
    if (a.selected == sid) return;
    a.selected = sid;
    LoadDetail(a, true);
}

static void LoadGame(App& a) {
    a.gameFound = a.selectedGame && a.db.GetGame(a.selectedGame, a.game);
    a.gameMembers.clear();
    a.gameChat.clear();
    if (!a.gameFound) return;
    for (const GamePlayer& gp : a.db.GetGamePlayers(a.selectedGame)) {
        GameMember m;
        m.gp = gp;
        a.db.GetPlayer(gp.steamId, m.info);
        a.gameMembers.push_back(std::move(m));
    }
    a.gameChat = a.db.GetGameChat(a.selectedGame);
}

static void SelectGame(App& a, int64_t id) {
    a.selectedGame = id;
    LoadGame(a);
}

// ---------------------------------------------------------------- Campaigns and pictures

bool GameDataReady(const App& a) { return a.gameDataReady && a.gameData.Loaded(); }

std::string CampaignTitle(const App& a, const std::string& key) {
    if (GameDataReady(a)) return a.gameData.CampaignTitle(key);
    if (key.rfind("map:", 0) == 0) return key.substr(4);
    if (key.rfind("L4D2C", 0) == 0) return Fmt(T("Campaign %s"), key.substr(5).c_str());
    return key.empty() ? std::string(T("Unknown")) : key;
}

static std::string MapText(const App& a, const std::string& map) {
    return GameDataReady(a) ? a.gameData.DescribeMap(map) : map;
}

const Campaign* FindCampaign(const App& a, const std::string& key) {
    return GameDataReady(a) ? a.gameData.CampaignByKey(key) : nullptr;
}

// Picture paths (under materials/vgui/) to try for a map, best first.
std::vector<std::string> MapPictures(const App& a, const std::string& map, const std::string& campaignKey) {
    std::vector<std::string> out;
    int chapter = 0;
    const Campaign* c = GameDataReady(a) ? a.gameData.CampaignForMap(map, &chapter) : nullptr;
    if (c && chapter > 0 && chapter <= (int)c->chapters.size() && !c->chapters[chapter - 1].image.empty())
        out.push_back(c->chapters[chapter - 1].image);
    if (!map.empty()) out.push_back("maps/" + ToLowerAscii(map));
    if (const Campaign* cc = FindCampaign(a, campaignKey))
        if (!cc->image.empty()) out.push_back(cc->image);
    return out;
}

static std::vector<std::string> CampaignPictures(const App& a, const std::string& key, const std::string& maps) {
    std::vector<std::string> out;
    if (const Campaign* c = FindCampaign(a, key))
        if (!c->image.empty()) out.push_back(c->image);
    std::string first = maps.substr(0, maps.find(','));
    for (const std::string& p : MapPictures(a, first, key)) out.push_back(p);
    return out;
}

static ID3D11ShaderResourceView* CreateTexture(const std::vector<uint8_t>& rgba, int w, int h) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{rgba.data(), (UINT)w * 4, 0};
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(g_device->CreateTexture2D(&d, &init, &tex))) return nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    g_device->CreateShaderResourceView(tex, nullptr, &srv);
    tex->Release();
    return srv;
}

// nullptr: not tried yet (out of this frame's budget). Otherwise the entry, srv null if missing.
static const Picture* GetPicture(App& a, const std::string& path) {
    auto it = a.pictures.find(path);
    if (it != a.pictures.end()) return &it->second;
    if (!GameDataReady(a) || a.pictureBudget <= 0) return nullptr;
    --a.pictureBudget;
    Picture pic;
    std::vector<uint8_t> rgba;
    if (a.gameData.LoadVguiImage(path, rgba, pic.w, pic.h)) pic.srv = CreateTexture(rgba, pic.w, pic.h);
    return &(a.pictures[path] = pic);
}

// Draws the first picture that exists, or a dark box while loading / when there is none.
void DrawPicture(App& a, const std::vector<std::string>& candidates, ImVec2 size) {
    for (const std::string& path : candidates) {
        const Picture* pic = GetPicture(a, path);
        if (!pic) break;
        if (pic->srv) {
            ImGui::Image((ImTextureID)(intptr_t)pic->srv, size);
            return;
        }
    }
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), ThemeU32(CurrentTheme().frame));
    ImGui::Dummy(size);
}

// One box per chapter: filled = played in this game, outlined = the current map.
// Returns false (draws nothing) for maps without a known campaign.
bool DrawChapterBoxes(App& a, const std::string& campaignKey, const std::string& maps,
                      const std::string& currentMap, float h) {
    const Campaign* c = FindCampaign(a, campaignKey);
    if (!c || c->chapters.empty()) return false;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = h * 1.8f, gap = std::max(2.0f, h * 0.3f);
    for (size_t i = 0; i < c->chapters.size(); ++i) {
        const Chapter& ch = c->chapters[i];
        ImVec2 a0(p.x + i * (w + gap), p.y), a1(a0.x + w, a0.y + h);
        bool played = HasMap(maps, ch.map);
        dl->AddRectFilled(a0, a1, played ? ThemeU32(kAccent) : ThemeU32(CurrentTheme().text, 0.16f));
        if (!currentMap.empty() && ch.map == currentMap) dl->AddRect(a0, a1, ThemeU32(CurrentTheme().text), 0, 0, S(1.5f));
        if (ImGui::IsMouseHoveringRect(a0, a1) && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
            ImGui::SetTooltip("%d. %s%s", (int)i + 1, ch.name.c_str(), played ? "" : T(" (not played)"));
    }
    ImGui::Dummy(ImVec2(c->chapters.size() * (w + gap) - gap, h));
    return true;
}

// "3/5" chapters played in this game, plus whether the finale was reached.
static void ChapterProgress(App& a, const std::string& campaignKey, const std::string& maps, int& played, int& total,
                            bool& finale) {
    played = total = 0;
    finale = false;
    const Campaign* c = FindCampaign(a, campaignKey);
    if (!c) return;
    total = (int)c->chapters.size();
    for (const Chapter& ch : c->chapters)
        if (HasMap(maps, ch.map)) ++played;
    finale = total > 0 && HasMap(maps, c->chapters.back().map);
}

static std::string ServerName(const GameRow& g) {
    if (!g.hostname.empty()) return g.hostname;
    std::string s = g.server.substr(0, g.server.find(" | "));
    return s.empty() ? std::string(T("Unknown server")) : s;
}

static bool IsBanned(const PlayerInfo& p) { return p.vacBans > 0 || p.gameBans > 0 || p.communityBanned; }

// ---------------------------------------------------------------- the last game's players

// Players there for less than this aren't asked about: they only passed through
static const int64_t kReviewMinSeconds = 120;

static std::string JoinIds(const std::vector<int64_t>& ids) {
    std::string s;
    for (int64_t id : ids) s += (s.empty() ? "" : ",") + std::to_string(id);
    return s;
}

static std::vector<int64_t> SplitIds(const std::string& s) {
    std::vector<int64_t> out;
    for (size_t i = 0; i < s.size();) {
        size_t end = std::min(s.find(',', i), s.size());
        if (int64_t id = _strtoi64(s.substr(i, end - i).c_str(), nullptr, 10)) out.push_back(id);
        i = end + 1;
    }
    return out;
}

// The people of a finished game worth asking about, longest together first
static std::vector<ReviewRow> ReviewRows(App& a, const std::vector<int64_t>& games) {
    int64_t atLeast = kReviewMinSeconds;
#ifdef UI_TEST
    if (const char* s = getenv("TRACKER_TEST_MINTIME")) atLeast = atoi(s);
#endif
    std::vector<ReviewRow> rows;
    for (int64_t game : games)
        for (const GamePlayer& gp : a.db.GetGamePlayers(game)) {
            if (gp.steamId == a.selfId) continue;
            auto it = std::find_if(rows.begin(), rows.end(), [&](const ReviewRow& r) { return r.steamId == gp.steamId; });
            if (it == rows.end()) it = rows.insert(rows.end(), ReviewRow{gp.steamId});
            it->name = gp.name;
            it->seconds += gp.last - gp.first;
        }
    rows.erase(std::remove_if(rows.begin(), rows.end(), [&](const ReviewRow& r) { return r.seconds < atLeast; }), rows.end());
    for (ReviewRow& r : rows) {
        a.db.GetPlayer(r.steamId, r.info);
        r.hadVerdict = r.info.trust != TrustNone;
    }
    std::stable_sort(rows.begin(), rows.end(), [](const ReviewRow& x, const ReviewRow& y) {
        return x.hadVerdict != y.hadVerdict ? y.hadVerdict : x.seconds > y.seconds;
    });
    return rows;
}

static bool Skipped(const App& a, uint64_t sid) {
    return ("," + a.cfg.reviewSkip + ",").find("," + std::to_string(sid) + ",") != std::string::npos;
}

// Players shown who still have no verdict
static int ToRate(const App& a) {
    int n = 0;
    for (const ReviewRow& r : a.review) n += !r.info.trust && !Skipped(a, r.steamId);
    return n;
}

static void DismissReview(App& a) {
    a.cfg.reviewGames.clear();
    a.cfg.reviewSkip.clear();
    a.reviewLoaded.clear();
    a.review.clear();
    SaveConfigSoon(a);
}

// Picks up games that ended, and keeps the rows of the one asked about up to date
static void UpdateReview(App& a) {
    for (const std::vector<int64_t>& ended : a.tracker->TakeEndedGames()) {
        if (!a.cfg.reviewPlayers) continue;
        // A game with nobody to ask about leaves the one before it
        if (ReviewRows(a, ended).empty()) continue;
        a.cfg.reviewGames = JoinIds(ended);
        a.cfg.reviewSkip.clear();
        a.reviewLoaded.clear();
        SaveConfigSoon(a);
        Toast(a, T("Game over: you can rate the players you met (Current game tab)."));
    }
    std::string open = a.cfg.reviewPlayers ? JoinIds(a.tracker->OpenGame()) : "";
    if (open != a.cfg.reviewOpen) {
        a.cfg.reviewOpen = open;
        SaveConfigSoon(a);
    }
    if (!a.cfg.reviewPlayers && !a.cfg.reviewGames.empty()) DismissReview(a);
    if (a.cfg.reviewGames != a.reviewLoaded) {
        std::vector<int64_t> ids = SplitIds(a.cfg.reviewGames);
        a.review = ReviewRows(a, ids);
        if (a.review.empty() || !a.db.GetGame(ids.back(), a.reviewGame)) DismissReview(a);
        a.reviewLoaded = a.cfg.reviewGames;
        a.reviewArrived = true;
    }
    for (ReviewRow& r : a.review) a.db.GetPlayer(r.steamId, r.info);
}

// ---------------------------------------------------------------- warnings

// Someone in the game who is on your Avoid list or has a ban on record: once per player and game.
// Looked at every second, so a ban Steam tells about later still warns, when it is known.
static void CheckWarnings(App& a) {
    bool fresh = a.lobby.updated > 0 && NowUnix() - a.lobby.updated <= a.cfg.pollSeconds * 3 + 5;
    if (!fresh || !a.lobby.inGame) return;
    if (a.lobby.gameId != a.warnedGame) {
        a.warnedGame = a.lobby.gameId;
        a.warned.clear();
    }
    bool any = false;
    for (const LobbyRow& r : a.lobbyRows) {
        bool avoid = a.cfg.warnAvoid && r.info.trust == TrustAvoid;
        bool banned = a.cfg.warnBanned && (r.info.vacBans > 0 || r.info.gameBans > 0);
        if ((!avoid && !banned) || !a.warned.insert(r.lobby.steamId).second) continue;
        a.tracker->Warn(r.lobby.steamId, r.lobby.name, avoid, banned);
        any = true;
    }
    // One sound for all of them, also when their bans come in one after another
    if (any && a.cfg.warnSound && NowSec() - a.lastSound > 10) {
        a.lastSound = NowSec();
        PlayWarningSound(a.cfg.warnVolume);
    }
}

static void RefreshData(App& a, bool force = false) {
    double t = NowSec();
    if (!force && t < a.nextRefresh) return;
    a.nextRefresh = t + 1.0;

    a.lobby = a.tracker->Lobby();
    a.lobbyRows.clear();
    for (const LobbyPlayer& lp : a.lobby.players) {
        LobbyRow r;
        r.lobby = lp;
        a.db.GetPlayer(lp.steamId, r.info);
        r.previousSeen = a.db.PreviousEncounterEnd(lp.steamId, lp.encounterId);
        for (const NameEntry& n : a.db.GetNames(lp.steamId))   // newest first
            if (n.name != lp.name) { r.otherName = n.name; break; }
        a.lobbyRows.push_back(r);
    }
    a.currentGameFound = a.lobby.gameId && a.db.GetGame(a.lobby.gameId, a.currentGame);
    a.history = a.db.ListPlayers();
    a.historyViewDirty = true;
    a.laterBans.clear();
    int laterNew = 0;
    for (const PlayerInfo& p : a.history) {
        if (!p.laterBan) continue;
        a.laterBans.push_back(p);
        laterNew += p.laterBanNew;
    }
    std::stable_sort(a.laterBans.begin(), a.laterBans.end(), [](const PlayerInfo& x, const PlayerInfo& y) {
        return x.laterBan != y.laterBan ? x.laterBan > y.laterBan : x.banAt > y.banAt;
    });
    if (laterNew > a.laterBansNew) Toast(a, Fmt(T("%d player(s) banned since you met them: see History."), laterNew));
    a.laterBansNew = laterNew;
    a.games = a.db.ListGames(1000);
    CheckWarnings(a);
    UpdateReview(a);
    a.events = a.tracker->Events();
    a.chat = a.db.GetChat(0, Trim(a.chatSearchBuf), a.chatLimit);
    if (a.selected) LoadDetail(a, false);
    if (a.selectedGame) LoadGame(a);
    a.fetchError = a.fetcher.LastError();
    a.friendsStatus = a.fetcher.FriendsStatus();

    a.blocked = a.db.ListBlocked();
    {
        std::lock_guard<std::mutex> lk(a.asyncMu);
        if (!a.asyncToasts.empty()) Toast(a, a.asyncToasts.back());
        a.asyncToasts.clear();
    }
    // On a blocked server anyway (joined before the tracker saw it, or matched by name): leave.
    bool fresh = a.lobby.updated > 0 && NowUnix() - a.lobby.updated <= a.cfg.pollSeconds * 3 + 5;
    if (a.cfg.autoLeaveBlocked && fresh && a.lobby.inGame && a.lobby.gameId && a.lobby.gameId != a.leftGameId &&
        a.db.IsServerBlocked(IpOnly(a.lobby.connectAddress), a.lobby.hostname)) {
        a.leftGameId = a.lobby.gameId;
        LeaveBlockedServer(a, a.lobby.hostname);
    }

    for (FeatureInfo& f : a.features)
        if (f.on && f.impl) f.impl->Update(a);
}

static void RefreshHudFrame(App& a) {
    double t = NowSec();
    if (t < a.nextHudRefresh) return;
    a.nextHudRefresh = t + 0.25;
    HudFrame& f = a.hudFrame;
    bool fresh = a.lobby.updated > 0 && NowUnix() - a.lobby.updated <= a.cfg.pollSeconds * 3 + 5;
    f.connected = a.netcon.Connected();
    f.inGame = f.connected && fresh && a.lobby.inGame;
    f.map = MapText(a, a.lobby.map);
    f.hostname = a.lobby.hostname;
    f.address = a.lobby.connectAddress.empty() ? a.lobby.address : a.lobby.connectAddress;
    f.joining = f.connected && a.lobby.joiningAt > 0 && NowUnix() - a.lobby.joiningAt <= 90;
    f.joiningName = a.lobby.joiningName;
    f.joiningAddress = a.lobby.joiningAddress;
    f.joiningMap = a.lobby.joiningMap.empty() ? "" : MapText(a, a.lobby.joiningMap);
    f.bots = a.lobby.bots;
    f.players.clear();
    for (const LobbyRow& r : a.lobbyRows) {
        HudPlayer p;
        p.name = r.lobby.name;
        p.sessions = r.info.sessions;
        p.banned = r.info.vacBans > 0 || r.info.gameBans > 0 || r.info.communityBanned;
        p.hasNote = !r.info.note.empty();
        p.tags = r.info.tags;
        p.trust = r.info.trust;
        p.isFriend = r.info.isFriend;
        f.players.push_back(std::move(p));
    }
    f.events = a.tracker->Events();
}

// ---------------------------------------------------------------- UI helpers

static void DrawAvatar(App& a, uint64_t sid, const std::string& url, float size) {
    ID3D11ShaderResourceView* srv = a.avatars.Get(sid, url);
    if (srv) {
        ImGui::Image((ImTextureID)(intptr_t)srv, ImVec2(size, size));
    } else {
        ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddRectFilled(p, ImVec2(p.x + size, p.y + size), ThemeU32(CurrentTheme().frameHover));
        ImGui::Dummy(ImVec2(size, size));
    }
}

static void CenterTextInRow(float rowH) {
    float pad = (rowH - ImGui::GetTextLineHeight()) * 0.5f;
    if (pad > 0) ImGui::SetCursorPosY(ImGui::GetCursorPosY() + pad);
}

static std::string HoursText(const PlayerInfo& p) {
    if (p.l4d2Minutes >= 0) {
        char buf[32];
        snprintf(buf, sizeof(buf), T("%lld h"), p.l4d2Minutes / 60);
        return buf;
    }
    if (p.fetchedAt == 0) return "...";
    return T("private");
}

// 12345 -> "12,345" (English) or "12.345"
std::string ThousandsText(int n) {
    std::string digits = std::to_string(n), out;
    char sep = CurrentLocale() == "en" ? ',' : '.';
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (digits.size() - i) % 3 == 0) out += sep;
        out += digits[i];
    }
    return out;
}

static void DrawBadges(const PlayerInfo& p, bool firstTime) {
    bool any = false;
    auto badge = [&](const ImVec4& col, const char* text) {
        if (any) ImGui::SameLine();
        ImGui::TextColored(col, "%s", text);
        any = true;
    };
    if (firstTime) badge(kGreen, T("NEW"));
    if (p.isFriend) badge(kFriendColor, T("FRIEND"));
    if (p.trust) badge(TrustColor(p.trust), TrustLabel(p.trust));
    if (IsBanned(p)) badge(kRed, p.vacBans > 0 ? T("VAC BAN") : T("BAN"));
    if (!p.tags.empty()) badge(kYellow, p.tags.c_str());
    if (!p.note.empty()) badge(kBlue, T("note"));
    if (!any) ImGui::TextDisabled("-");
}

static const char* kRepoUrl = "https://github.com/" TRACKER_REPO;

// Combo with labels translated when shown.
bool ComboT(const char* label, int* value, const char* const* items, int count) {
    std::vector<const char*> shown(count);
    for (int i = 0; i < count; ++i) shown[i] = T(items[i]);
    return ImGui::Combo(label, value, shown.data(), count);
}

void OpenUrl(const std::string& url) {
    ShellExecuteW(nullptr, L"open", Widen(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static std::string ProfileUrl(const PlayerInfo& p) {
    return p.profileUrl.empty() ? "https://steamcommunity.com/profiles/" + std::to_string(p.steamId) : p.profileUrl;
}

// ---------------------------------------------------------------- Title bar (borderless window)

static ID3D11ShaderResourceView* g_logo = nullptr;   // the app icon, left of the title
static int g_logoSize = 0;

// The app icon from the exe's resources as a texture; null when built without assets\icon.ico.
static ID3D11ShaderResourceView* LoadIconTexture(int size) {
    HICON icon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, size, size, 0);
    if (!icon) return nullptr;
    ICONINFO ii{};
    bool ok = GetIconInfo(icon, &ii) && ii.hbmColor;
    std::vector<uint8_t> rgba((size_t)size * size * 4);
    if (ok) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = size;
        bi.bmiHeader.biHeight = -size;   // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        HDC dc = GetDC(nullptr);
        ok = GetDIBits(dc, ii.hbmColor, 0, size, rgba.data(), &bi, DIB_RGB_COLORS) == size;
        ReleaseDC(nullptr, dc);
    }
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    DestroyIcon(icon);
    if (!ok) return nullptr;
    for (size_t i = 0; i < rgba.size(); i += 4) std::swap(rgba[i], rgba[i + 2]);   // BGRA -> RGBA
    return CreateTexture(rgba, size, size);
}

static void DrawTitleBar() {
    const float h = S(34);
    const float bw = S(46);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 wp = ImGui::GetWindowPos();
    float ww = ImGui::GetWindowWidth();
    dl->AddRectFilled(wp, ImVec2(wp.x + ww, wp.y + h), ThemeU32(CurrentTheme().titleBar));

    float x = S(12);
    if (g_logo) {
        float size = (float)g_logoSize;
        ImGui::SetCursorPos(ImVec2(S(10), (h - size) * 0.5f));
        ImGui::Image((ImTextureID)(intptr_t)g_logo, ImVec2(size, size));
        x = S(10) + size + S(8);
    }
    ImGui::SetCursorPos(ImVec2(x, (h - ImGui::GetTextLineHeight()) * 0.5f));
    ImGui::TextUnformatted("Left4Tracker");
    ImGui::SameLine(0, S(16));
    if (g_app && g_app->cfg.mainHotkey) {
        std::string hint = KeyName(g_app->cfg.mainKey, g_app->cfg.mainKeyMods) + T(": show / hide");
        if (g_app->cfg.hudHotkey) hint += "    " + KeyName(g_app->cfg.hudKey, g_app->cfg.hudKeyMods) + T(": HUD");
        ImGui::TextDisabled("%s", hint.c_str());
    }

    float x0 = ww - bw * 3;
    bool maximized = IsZoomed(g_hwnd) != 0;
    for (int i = 0; i < 3; ++i) {
        ImGui::SetCursorPos(ImVec2(x0 + bw * i, 0));
        ImGui::PushID(i);
        bool clicked = ImGui::InvisibleButton("##tb", ImVec2(bw, h));
        bool hovered = ImGui::IsItemHovered();
        ImGui::PopID();
        ImVec2 p0(wp.x + x0 + bw * i, wp.y);
        ImVec2 p1(p0.x + bw, p0.y + h);
        if (hovered) dl->AddRectFilled(p0, p1, i == 2 ? IM_COL32(196, 43, 28, 255) : IM_COL32(255, 255, 255, 24));
        ImVec2 c((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
        float r = S(5);
        ImU32 col = ThemeU32(CurrentTheme().text);
        float th = S(1.0f);
        if (i == 0) {
            dl->AddLine(ImVec2(c.x - r, c.y), ImVec2(c.x + r, c.y), col, th);
            if (clicked) ShowWindow(g_hwnd, SW_MINIMIZE);
        } else if (i == 1) {
            if (maximized) {
                dl->AddRect(ImVec2(c.x - r + S(2), c.y - r), ImVec2(c.x + r, c.y + r - S(2)), col, 0, 0, th);
                dl->AddRectFilled(ImVec2(c.x - r, c.y - r + S(2)), ImVec2(c.x + r - S(2), c.y + r), ThemeU32(CurrentTheme().titleBar));
                dl->AddRect(ImVec2(c.x - r, c.y - r + S(2)), ImVec2(c.x + r - S(2), c.y + r), col, 0, 0, th);
            } else {
                dl->AddRect(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, 0, 0, th);
            }
            if (clicked) ShowWindow(g_hwnd, maximized ? SW_RESTORE : SW_MAXIMIZE);
        } else {
            dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, th);
            dl->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), col, th);
            if (clicked) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
        }
    }

    // GitHub button, left of the window buttons: the GitHub mark drawn with a few shapes
    float gx = x0 - bw;
    ImGui::SetCursorPos(ImVec2(gx, 0));
    bool ghClicked = ImGui::InvisibleButton("##github", ImVec2(bw, h));
    bool ghHovered = ImGui::IsItemHovered();
    if (ghHovered) {
        dl->AddRectFilled(ImVec2(wp.x + gx, wp.y), ImVec2(wp.x + gx + bw, wp.y + h), IM_COL32(255, 255, 255, 24));
        ImGui::SetTooltip(T("Source code on GitHub\n%s"), kRepoUrl);
    }
    if (ghClicked) OpenUrl(kRepoUrl);
    {
        ImVec2 c(wp.x + gx + bw * 0.5f, wp.y + h * 0.5f);
        ImU32 fg = ThemeU32(ghHovered ? CurrentTheme().text : CurrentTheme().textDim);
        ImU32 bg = ThemeU32(CurrentTheme().titleBar);
        dl->AddCircleFilled(c, S(8.5f), fg, 32);
        dl->AddCircleFilled(ImVec2(c.x, c.y - S(0.6f)), S(4.3f), bg, 24);                      // head
        dl->AddTriangleFilled(ImVec2(c.x - S(4.3f), c.y - S(1.6f)), ImVec2(c.x - S(3.9f), c.y - S(5.8f)),
                              ImVec2(c.x - S(1.3f), c.y - S(4.0f)), bg);                       // ears
        dl->AddTriangleFilled(ImVec2(c.x + S(4.3f), c.y - S(1.6f)), ImVec2(c.x + S(3.9f), c.y - S(5.8f)),
                              ImVec2(c.x + S(1.3f), c.y - S(4.0f)), bg);
        dl->AddRectFilled(ImVec2(c.x - S(1.9f), c.y + S(2.5f)), ImVec2(c.x + S(1.9f), c.y + S(8.5f)), bg);   // neck
        dl->AddLine(ImVec2(c.x - S(1.9f), c.y + S(5.2f)), ImVec2(c.x - S(5.0f), c.y + S(3.4f)), bg, S(1.3f)); // tail
        dl->AddCircle(c, S(8.5f), fg, 32, S(1.0f));   // keep the outer edge round where the neck cuts it
    }

    g_titleBarHeight = h;
    g_titleButtonsX = gx;
    ImGui::SetCursorPos(ImVec2(0, h));
}

// ---------------------------------------------------------------- Panels

// ---------------------------------------------------------------- Start Game (bottom right, while the game is closed)

static const char* kLaunchUrl = "steam://rungameid/550";   // through Steam, so your own launch options apply
static double g_startingUntil = 0;                         // clicked: wait for the game before offering again

// The game's process, looked for every 2 s: without -netconport there is no connection to tell by
static bool GameRunning(App& a) {
    static double next = 0;
    static bool running = false;
    if (NowSec() >= next) {
        next = NowSec() + 2.0;
        wchar_t name[128] = L"left4dead2.exe";
#ifdef UI_TEST
        GetEnvironmentVariableW(L"TRACKER_TEST_GAMEEXE", name, 128);
#endif
        running = false;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            PROCESSENTRY32W pe{sizeof(pe)};
            for (BOOL ok = Process32FirstW(snap, &pe); ok && !running; ok = Process32NextW(snap, &pe))
                running = _wcsicmp(pe.szExeFile, name) == 0;
            CloseHandle(snap);
        }
    }
    const bool yes = running || a.netcon.Connected();
    if (yes) g_startingUntil = 0;
    return yes;
}

// The game's banner from Steam's own library cache on this PC (no Valve picture ships with the app)
static ID3D11ShaderResourceView* Banner(int& w, int& h) {
    static ID3D11ShaderResourceView* banner = nullptr;
    static int bw = 0, bh = 0;
    static bool tried = false;
    if (!tried) {
        tried = true;
        wchar_t steam[MAX_PATH] = {};
        DWORD size = sizeof(steam);
        RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, steam, &size);
#ifdef UI_TEST
        GetEnvironmentVariableW(L"TRACKER_TEST_STEAM", steam, MAX_PATH);
#endif
        const std::wstring cache = std::wstring(steam) + L"\\appcache\\librarycache\\";
        std::vector<std::wstring> files = {cache + L"550\\header.jpg", cache + L"550_header.jpg"};
        WIN32_FIND_DATAW fd;   // newer Steam clients keep it one folder further down
        HANDLE find = FindFirstFileW((cache + L"550\\*").c_str(), &fd);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.')
                    files.push_back(cache + L"550\\" + fd.cFileName + L"\\header.jpg");
            } while (FindNextFileW(find, &fd));
            FindClose(find);
        }
        for (const std::wstring& file : files) {
            std::vector<uint8_t> rgba;
            std::ifstream in(file, std::ios::binary);
            const std::string bytes = steam[0] && in ? std::string(std::istreambuf_iterator<char>(in), {}) : std::string();
            if (bytes.empty() || !DecodeImageBytes(bytes, rgba, bw, bh)) continue;
            banner = CreateTexture(rgba, bw, bh);
            break;
        }
    }
    w = bw, h = bh;
    return banner;
}

static void DrawStartGame(App& a, const ImVec2& pos, const ImVec2& size) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 end(pos.x + size.x, pos.y + size.y);
    dl->AddRectFilled(pos, end, ThemeU32(CurrentTheme().titleBar));
    dl->AddLine(pos, ImVec2(end.x, pos.y), ThemeU32(CurrentTheme().border));

    int w = 0, h = 0;
    ID3D11ShaderResourceView* banner = Banner(w, h);
    const float height = size.y - S(16);
    const float bannerW = banner && h > 0 ? height * w / h : ImGui::CalcTextSize("Left 4 Dead 2").x + S(24);
    const ImVec2 b0(end.x - S(10) - bannerW, pos.y + S(8)), b1(end.x - S(10), end.y - S(8));
    if (banner) {
        dl->AddImage((ImTextureID)(intptr_t)banner, b0, b1);
    } else {
        const ImVec2 ts = ImGui::CalcTextSize("Left 4 Dead 2");
        dl->AddRect(b0, b1, ThemeU32(CurrentTheme().border));
        dl->AddText(ImVec2(b0.x + S(12), b0.y + (height - ts.y) * 0.5f), ThemeU32(CurrentTheme().text), "Left 4 Dead 2");
    }

    const bool starting = NowSec() < g_startingUntil;
    const char* label = starting ? T("Starting...") : T("Start Game");
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.25f);
    const ImVec2 ts = ImGui::CalcTextSize(label);
    const float icon = S(13), gap = S(12), arrowW = S(26);
    const float width = std::max(S(190), ts.x + (starting ? 0 : icon + gap) + S(48));
    const ImVec2 p0(b0.x - S(12) - arrowW - S(2) - width, b0.y), p1(p0.x + width, b1.y);
    const ImVec2 q0(p1.x + S(2), b0.y), q1(q0.x + arrowW, b1.y);
    // Like Steam's play button, in every theme: green from left to right, brighter under the mouse
    auto part = [&](const ImVec2& from, const ImVec2& to, bool hovered, bool held, ImDrawFlags corners) {
        const float k = starting ? 0.55f : held ? 0.88f : hovered ? 1.12f : 1.0f;
        auto green = [&](int red, int grn, int blu) {
            return IM_COL32(std::min(255, (int)(red * k)), std::min(255, (int)(grn * k)), std::min(255, (int)(blu * k)), 255);
        };
        const int first = dl->VtxBuffer.Size;
        dl->AddRectFilled(from, to, IM_COL32_WHITE, S(2), corners);
        ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, first, dl->VtxBuffer.Size, p0, ImVec2(p0.x + width * 0.9f, p0.y),
                                                      green(0x5c, 0xce, 0x28), green(0x19, 0xb1, 0x4e));
    };
    ImGui::BeginDisabled(starting);
    ImGui::SetCursorScreenPos(p0);
    const bool start = ImGui::InvisibleButton("startgame", ImVec2(width, height));
    part(p0, p1, ImGui::IsItemHovered(), ImGui::IsItemActive(), ImDrawFlags_RoundCornersLeft);
    ImGui::SetCursorScreenPos(q0);
    if (ImGui::InvisibleButton("startmenu", ImVec2(arrowW, height))) ImGui::OpenPopup("startmenu");
    part(q0, q1, ImGui::IsItemHovered(), ImGui::IsItemActive(), ImDrawFlags_RoundCornersRight);
    ImGui::EndDisabled();

    const float middle = (p0.y + p1.y) * 0.5f;
    const ImU32 white = IM_COL32(255, 255, 255, starting ? 170 : 255);
    float x = p0.x + (width - ts.x - (starting ? 0 : icon + gap)) * 0.5f;
    if (!starting) {
        dl->AddTriangleFilled(ImVec2(x, middle - icon * 0.56f), ImVec2(x + icon, middle), ImVec2(x, middle + icon * 0.56f),
                              IM_COL32(0xc4, 0xfa, 0xc8, 255));
        x += icon + gap;
    }
    dl->AddText(ImVec2(x, middle - ts.y * 0.5f), white, label);
    ImGui::PopFont();
    const float ax = (q0.x + q1.x) * 0.5f;
    dl->AddTriangleFilled(ImVec2(ax - S(5), middle - S(2)), ImVec2(ax + S(5), middle - S(2)), ImVec2(ax, middle + S(3)), white);

    auto open = [](const char* url) {
#ifdef UI_TEST
        if (const char* log = getenv("TRACKER_TEST_LAUNCHLOG"))   // a test never opens Steam or the game
            std::ofstream(log, std::ios::app) << url << "\n";
#else
        OpenUrl(url);
#endif
    };
    if (start) {
        g_startingUntil = NowSec() + 90;   // Steam may update or sync first; after that, offer it again
        open(kLaunchUrl);
    }
#ifdef UI_TEST
    if (getenv("TRACKER_TEST_STARTMENU") && !ImGui::IsPopupOpen("startmenu")) ImGui::OpenPopup("startmenu");
#endif
    ImGui::SetNextWindowPos(ImVec2(q1.x, q0.y - S(4)), ImGuiCond_Always, ImVec2(1, 1));
    if (ImGui::BeginPopup("startmenu")) {
        if (ImGui::MenuItem(T("Launch options (in Steam)"))) open("steam://gameproperties/550");
        if (ImGui::MenuItem(T("Library page (in Steam)"))) open("steam://nav/games/details/550");
        ImGui::EndPopup();
    }
}
static void DrawStatusBar(App& a) {
    bool fresh = a.lobby.updated > 0 && NowUnix() - a.lobby.updated <= a.cfg.pollSeconds * 3 + 5;
    bool joining = a.lobby.joiningAt > 0 && NowUnix() - a.lobby.joiningAt <= 90;
    if (!a.netcon.Connected()) {
        ImGui::TextColored(kYellow, T("Waiting for the game"));
        ImGui::SameLine();
        ImGui::TextDisabled(T("(launch it with -netconport %d)"), a.cfg.netconPort);
    } else if (joining) {
        const std::string& name = a.lobby.joiningName.empty() ? a.lobby.joiningAddress : a.lobby.joiningName;
        ImGui::TextColored(kYellow, T("Joining"));
        ImGui::SameLine();
        ImGui::TextUnformatted(name.c_str());
        if (!a.lobby.joiningName.empty()) { ImGui::SameLine(); ImGui::TextDisabled("| %s", a.lobby.joiningAddress.c_str()); }
        BlockButton(a, a.lobby.joiningAddress, IpOnly(a.lobby.joiningAddress).empty() ? a.lobby.joiningName : "");
    } else if (!fresh) {
        ImGui::TextColored(kYellow, T("Console connected, waiting for status..."));
    } else if (!a.lobby.inGame) {
        ImGui::TextColored(kGreen, T("Console connected"));
        ImGui::SameLine();
        ImGui::TextDisabled(T("| Not in a game (main menu)"));
    } else {
        ImGui::TextColored(kGreen, T("In game"));
        ImGui::SameLine();
        const std::string& addr = a.lobby.connectAddress.empty() ? a.lobby.address : a.lobby.connectAddress;
        ImGui::TextDisabled(T("| %s | %s | %s | %d players, %d bots"), a.lobby.hostname.c_str(), addr.c_str(),
                            MapText(a, a.lobby.map).c_str(), (int)a.lobby.players.size(), a.lobby.bots);
        BlockButton(a, a.lobby.connectAddress, a.lobby.hostname);
    }

    const char* apiText;
    ImVec4 apiCol;
    if (a.cfg.apiKey.empty()) { apiText = T("Steam API: no key"); apiCol = kYellow; }
    else if (!a.fetchError.empty()) { apiText = a.fetchError.c_str(); apiCol = kRed; }
    else { apiText = T("Steam API: ready"); apiCol = kGreen; }
    float w = ImGui::CalcTextSize(apiText).x;
    ImGui::SameLine(ImGui::GetWindowWidth() - w - ImGui::GetStyle().WindowPadding.x);
    ImGui::TextColored(apiCol, "%s", apiText);
}

static void DrawGameRowCampaign(App& a, const GameRow& g, float boxH) {
    int played, total;
    bool finale;
    ChapterProgress(a, g.campaign, g.maps, played, total, finale);
    ImGui::TextUnformatted(CampaignTitle(a, g.campaign).c_str());
    if (total > 0) {
        ImGui::SameLine();
        if (finale) ImGui::TextColored(kGreen, T("%d/%d finale"), played, total);
        else ImGui::TextDisabled("%d/%d", played, total);
    }
    DrawChapterBoxes(a, g.campaign, g.maps, "", boxH);
}

static void OpenGame(App& a, int64_t id) {
    SelectGame(a, id);
    a.switchTab = 1;
}

static const char* kTrustNames[] = {N_("No verdict"), N_("Trusted"), N_("Sus"), N_("Avoid")};

// Your verdict on a player, from their page or from the panel after a game
static void SetVerdict(App& a, uint64_t sid, int trust) {
    // You needn't be warned about someone you have just put on the list
    for (const LobbyRow& r : a.lobbyRows)
        if (r.lobby.steamId == sid && trust == TrustAvoid) a.warned.insert(sid);
    if (a.db.SaveTrust(sid, trust)) {
        RefreshData(a, true);
        Toast(a, trust ? Fmt(T("Marked as %s."), T(kTrustNames[trust])) : std::string(T("Verdict cleared.")));
    } else {
        Toast(a, T("Couldn't save the verdict."));
    }
}

// A button in the trust level's colour, filled when it is the current one
static bool VerdictButton(int trust, const char* label, bool on, bool compact) {
    ImVec4 col = trust ? TrustColor(trust) : ImVec4(0.45f, 0.47f, 0.50f, 1.0f);
    ImGui::PushStyleColor(ImGuiCol_Button, on ? ImVec4(col.x * 0.55f, col.y * 0.55f, col.z * 0.55f, 1.0f)
                                              : ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(col.x * 0.45f, col.y * 0.45f, col.z * 0.45f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, on ? ImVec4(1, 1, 1, 1) : col);
    bool clicked = compact ? ImGui::SmallButton(label) : ImGui::Button(label);
    ImGui::PopStyleColor(3);
    return clicked;
}

static void DrawDetail(App& a) {
    float closeW = ImGui::CalcTextSize(T("Close")).x + ImGui::GetStyle().FramePadding.x * 2;
    float right = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
    ImGui::TextDisabled(T("PLAYER"));
    ImGui::SameLine(right - closeW);
    if (ImGui::SmallButton(T("Close"))) {
        a.cfg.detailOpen = false;
        SaveConfigSoon(a);
    }
    ImGui::Separator();

    if (!a.selected) {
        ImGui::TextDisabled(T("Click a player to see details."));
        return;
    }
    if (!a.detailFound) {
        ImGui::TextDisabled(T("Player not found."));
        return;
    }
    PlayerInfo& p = a.detail;

    DrawAvatar(a, p.steamId, p.avatarUrl, S(64));
    ImGui::SameLine();
    ImGui::BeginGroup();
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.3f);
    ImGui::TextColored(p.trust == TrustAvoid || IsBanned(p) ? kRed : ImGui::GetStyleColorVec4(ImGuiCol_Text), "%s",
                       p.name.c_str());
    ImGui::PopFont();
    bool you = p.steamId == a.selfId;
    if (you || p.isFriend) {
        ImGui::TextColored(you ? kAccent : kFriendColor, "%s", you ? T("You") : T("Steam friend"));
        ImGui::SameLine();
    }
    if (!p.persona.empty() && p.persona != p.name) ImGui::TextDisabled(T("Steam: %s"), p.persona.c_str());
    else if (you || p.isFriend) ImGui::NewLine();
    if (a.detailNames.size() > 1) {
        std::string was;
        for (const NameEntry& n : a.detailNames) {
            if (n.name == p.name) continue;
            if (!was.empty()) was += ", ";
            was += n.name;
            if (was.size() > 60) { was += ", ..."; break; }
        }
        ImGui::TextColored(kYellow, T("Previously: %s"), was.c_str());
    }
    if (ImGui::SmallButton(T("Open profile"))) OpenUrl(ProfileUrl(p));
    ImGui::SameLine();
    if (ImGui::SmallButton(T("Copy ID"))) {
        ImGui::SetClipboardText(std::to_string(p.steamId).c_str());
        Toast(a, T("SteamID copied."));
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(T("Refresh profile"))) {
        a.fetcher.Enqueue(p.steamId);
        Toast(a, T("Refreshing Steam profile..."));
    }
    ImGui::EndGroup();

    // Your verdict, one click
    ImGui::Spacing();
    for (int i = 0; i < 4; ++i) {
        if (i) ImGui::SameLine(0, S(2));
        ImGui::PushID(i);
        if (VerdictButton(i, T(kTrustNames[i]), p.trust == i, false) && p.trust != i) SetVerdict(a, p.steamId, i);
        ImGui::PopID();
    }

    ImGui::Spacing();
    if (ImGui::BeginTable("info", 2, ImGuiTableFlags_SizingFixedFit)) {
        auto row = [](const char* label) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", label);
            ImGui::TableNextColumn();
        };
        row(T("First met"));
        ImGui::Text("%s", FormatDate(p.firstSeen).c_str());
        row(T("Last met"));
        ImGui::Text("%s (%s)", FormatDate(p.lastSeen).c_str(), FormatAgo(p.lastSeen).c_str());
        row(T("Games together"));
        ImGui::Text("%d", p.sessions);
        row(T("Time together"));
        ImGui::Text("%s", FormatDuration(p.seconds).c_str());
        row(T("L4D2 hours"));
        ImGui::Text("%s", HoursText(p).c_str());
        row(T("Steam account"));
        if (p.timeCreated > 0)
            ImGui::Text(T("%s (%lld years old)"), FormatDay(p.timeCreated).c_str(),
                        (NowUnix() - p.timeCreated) / (365LL * 86400));
        else
            ImGui::TextDisabled("%s", p.fetchedAt ? T("private") : "-");
        row(T("Country"));
        ImGui::Text("%s", p.country.empty() ? "-" : p.country.c_str());
        row(T("Profile"));
        if (p.fetchedAt == 0) ImGui::TextDisabled(T("not fetched yet"));
        else ImGui::Text("%s", p.visibility == 3 ? T("Public") : T("Private"));
        row(T("Bans"));
        if (p.fetchedAt == 0 && p.bansAt <= 0) ImGui::TextDisabled("-");
        else if (!IsBanned(p)) ImGui::TextColored(kGreen, T("Clean"));
        else {
            ImGui::TextColored(kRed, T("%d VAC, %d game ban(s)%s"), p.vacBans, p.gameBans,
                               p.communityBanned ? T(", community ban") : "");
            // Counted from the ban's day: the number Steam gave gets old
            int days = p.banAt ? (int)((NowUnix() - p.banAt) / 86400) : p.daysSinceBan;
            if (days > 0) ImGui::TextDisabled(T("last ban %d days ago"), days);
            if (p.laterBan) ImGui::TextColored(kYellow, T("banned after you met"));
        }
        row(T("Profile data"));
        ImGui::TextDisabled("%s", p.fetchedAt ? FormatAgo(p.fetchedAt).c_str() : "-");
        ImGui::EndTable();
    }

    ImGui::SeparatorText(T("Note and tags"));
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##tags", T("tags: good medic, rusher, afk..."), a.tagsBuf, sizeof(a.tagsBuf));
    ImGui::InputTextMultiline("##note", a.noteBuf, sizeof(a.noteBuf), ImVec2(-1, ImGui::GetTextLineHeight() * 4));
    if (ImGui::Button(T("Save"))) {
        if (a.db.SaveNote(p.steamId, a.noteBuf, Trim(a.tagsBuf))) {
            RefreshData(a, true);
            Toast(a, T("Note saved."));
        } else {
            Toast(a, T("Couldn't save the note."));   // the text stays in the boxes to try again
        }
    }

    char header[64];
    snprintf(header, sizeof(header), "%s###games", Fmt(T("Games together (%d)"), (int)a.detailGames.size()).c_str());
    if (ImGui::CollapsingHeader(header, ImGuiTreeNodeFlags_DefaultOpen)) {
        if (a.detailGames.empty()) ImGui::TextDisabled(T("Games are recorded from this version on."));
        const float rowH = S(40);
        if (!a.detailGames.empty() &&
            ImGui::BeginTable("pgames", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit)) {
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, rowH * 2);
            ImGui::TableSetupColumn(T("Campaign"), ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn(T("When"));
            for (const GameRow& g : a.detailGames) {
                ImGui::PushID((void*)(intptr_t)g.id);
                ImGui::TableNextRow(0, rowH);
                ImGui::TableNextColumn();
                ImVec2 cursor = ImGui::GetCursorPos();
                if (ImGui::Selectable("##g", false, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap,
                                      ImVec2(0, rowH)))
                    OpenGame(a, g.id);
                if (ImGui::IsItemHovered()) ImGui::SetTooltip(T("%s\nClick to open this game"), ServerName(g).c_str());
                ImGui::SetCursorPos(cursor);
                DrawPicture(a, CampaignPictures(a, g.campaign, g.maps), ImVec2(rowH * 2, rowH));
                ImGui::TableNextColumn();
                DrawGameRowCampaign(a, g, S(7));
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(FormatAgo(g.start).c_str());
                ImGui::TextDisabled("%s", FormatDuration(std::max<int64_t>(0, g.left - g.joined)).c_str());
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
    }

    if (!a.detailEncounters.empty()) {
        snprintf(header, sizeof(header), "%s###enc", Fmt(T("Earlier encounters (%d)"), (int)a.detailEncounters.size()).c_str());
        if (ImGui::CollapsingHeader(header)) {
            ImGui::TextDisabled(T("Recorded before campaigns were tracked."));
            if (ImGui::BeginTable("enc", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit)) {
                ImGui::TableSetupColumn(T("Date"));
                ImGui::TableSetupColumn(T("Duration"));
                ImGui::TableSetupColumn(T("Maps"), ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableHeadersRow();
                for (const Encounter& e : a.detailEncounters) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%s", FormatDate(e.start).c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%s", FormatDuration(e.end - e.start).c_str());
                    ImGui::TableNextColumn();
                    std::string first = e.maps.substr(0, e.maps.find(','));
                    ImGui::TextWrapped("%s", e.maps.empty() ? "-" : MapText(a, first).c_str());
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s\n%s", e.server.c_str(), e.maps.c_str());
                }
                ImGui::EndTable();
            }
        }
    }

    snprintf(header, sizeof(header), "%s###names", Fmt(T("Name history (%d)"), (int)a.detailNames.size()).c_str());
    if (ImGui::CollapsingHeader(header)) {
        for (const NameEntry& n : a.detailNames)
            ImGui::BulletText("%s  (%s - %s)", n.name.c_str(), FormatDay(n.firstSeen).c_str(), FormatDay(n.lastSeen).c_str());
    }

    snprintf(header, sizeof(header), "%s###chat", Fmt(T("Chat (%d)"), (int)a.detailChat.size()).c_str());
    if (ImGui::CollapsingHeader(header)) {
        if (a.detailChat.empty()) ImGui::TextDisabled(T("No messages yet."));
        for (const ChatEntry& c : a.detailChat) {
            ImGui::TextDisabled("%s%s", FormatDate(c.time).c_str(), c.team ? (std::string("  ") + T("(team)")).c_str() : "");
            ImGui::SameLine();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(c.message.c_str());
            ImGui::PopTextWrapPos();
        }
    }
}

static void DrawActivity(App& a) {
    if (a.events.empty()) {
        ImGui::TextDisabled(T("Joins, leaves, map changes and chat will show up here."));
        return;
    }
    for (auto it = a.events.rbegin(); it != a.events.rend(); ++it) DrawEventLine(*it, true);
}

static void DrawChat(App& a) {
    ImGui::SetNextItemWidth(S(260));
    if (ImGui::InputTextWithHint("##chatsearch", T("Search messages or names"), a.chatSearchBuf, sizeof(a.chatSearchBuf)))
        RefreshData(a, true);
    ImGui::SameLine();
    ImGui::TextDisabled(T("%d messages"),(int)a.chat.size());

    if (!ImGui::BeginTable("chat", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
                                          ImGuiTableFlags_Resizable))
        return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn(T("Time"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Player"), ImGuiTableColumnFlags_WidthFixed, S(150));
    ImGui::TableSetupColumn(T("Message"), ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn(T("Map"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableHeadersRow();
    const ChatEntry* prev = nullptr;
    for (const ChatEntry& c : a.chat) {
        // A header row for each game (older messages: new server or a long pause).
        bool newGroup = !prev || (c.gameId || prev->gameId ? c.gameId != prev->gameId
                                                           : prev->server != c.server || prev->time - c.time > 30 * 60);
        if (newGroup) {
            ImGui::TableNextRow();
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ThemeU32(CurrentTheme().select, 0.6f));
            ImGui::TableNextColumn();
            ImGui::TextColored(kAccent, "%s", FormatDay(c.time).c_str());
            ImGui::TableNextColumn();
            if (!c.map.empty()) {
                const GameData* gd = GameDataReady(a) ? &a.gameData : nullptr;
                ImGui::TextColored(kAccent, "%s", CampaignTitle(a, Tracker::CampaignKey(gd, c.map, nullptr)).c_str());
            }
            ImGui::TableNextColumn();
            std::string server = c.server.substr(0, c.server.find(" | "));
            ImGui::TextColored(kAccent, "%s", server.empty() ? T("Unknown server") : server.c_str());
            ImGui::TableNextColumn();
            if (c.gameId) {
                ImGui::PushID((void*)(intptr_t)(-c.id));
                if (ImGui::SmallButton(T("Open game"))) OpenGame(a, c.gameId);
                ImGui::PopID();
            }
        }
        prev = &c;

        ImGui::PushID((void*)(intptr_t)c.id);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", FormatDate(c.time).c_str());
        ImGui::TableNextColumn();
        bool self = c.steamId == a.selfId;
        if (self) ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
        if (ImGui::Selectable(self ? T("You") : c.name.c_str(), a.selected == c.steamId)) Select(a, c.steamId);
        if (self) ImGui::PopStyleColor();
        ImGui::TableNextColumn();
        if (c.team) { ImGui::TextDisabled(T("(team)")); ImGui::SameLine(); }
        ImGui::TextWrapped("%s", c.message.c_str());
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", MapText(a, c.map).c_str());
        ImGui::PopID();
    }
    if ((int)a.chat.size() >= a.chatLimit) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TableNextColumn();
        ImGui::TableNextColumn();
        if (ImGui::Button(T("Load older messages"))) {
            a.chatLimit += 500;
            RefreshData(a, true);
        }
    }
    ImGui::EndTable();
}

// Picture of the current map, campaign and chapter progress.
static void DrawCurrentGameHeader(App& a) {
    bool fresh = a.lobby.updated > 0 && NowUnix() - a.lobby.updated <= a.cfg.pollSeconds * 3 + 5;
    if (!fresh || !a.lobby.inGame) return;
    const float h = S(76);
    const GameData* gd = GameDataReady(a) ? &a.gameData : nullptr;
    std::string key = Tracker::CampaignKey(gd, a.lobby.map, nullptr);
    std::string maps = a.currentGameFound ? a.currentGame.maps : a.lobby.map;

    DrawPicture(a, MapPictures(a, a.lobby.map, key), ImVec2(h * 2, h));
    ImGui::SameLine(0, S(12));
    ImGui::BeginGroup();
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.35f);
    ImGui::TextUnformatted(CampaignTitle(a, key).c_str());
    ImGui::PopFont();
    int chapter = 0;
    const Campaign* c = gd ? gd->CampaignForMap(a.lobby.map, &chapter) : nullptr;
    if (c && chapter > 0 && chapter <= (int)c->chapters.size()) {
        ImGui::Text(T("Chapter %d/%d: %s"), chapter, (int)c->chapters.size(), c->chapters[chapter - 1].name.c_str());
        ImGui::SameLine(0, S(12));
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetTextLineHeight() - S(10)) * 0.5f);
        DrawChapterBoxes(a, key, maps, a.lobby.map, S(10));
    } else {
        ImGui::TextDisabled("%s", a.lobby.map.c_str());
    }
    std::string since = a.lobby.gameStart ? "  |  " + Fmt(T("playing for %s"), FormatDuration(NowUnix() - a.lobby.gameStart).c_str()) : "";
    ImGui::TextDisabled("%s%s", a.lobby.hostname.c_str(), since.c_str());
    ImGui::EndGroup();
    ImGui::Spacing();
}

// The players of the game that just ended, for a quick verdict. Part of the tab: nothing pops up.
static void DrawReview(App& a) {
    if (a.review.empty()) return;
    int shown = 0;
    for (const ReviewRow& r : a.review) shown += !Skipped(a, r.steamId);
    // Folded while you're busy playing the next one, open when you aren't; in between it stays as you leave it
    bool playing = a.lobby.inGame && NowUnix() - a.lobby.updated <= a.cfg.pollSeconds * 3 + 5;
    if (a.reviewArrived || playing != a.reviewPlaying) {
        a.reviewArrived = false;
        a.reviewPlaying = playing;
        ImGui::SetNextItemOpen(!playing);
    }
    std::string title = Fmt(T("Last game: %s, %s (%d players)"), CampaignTitle(a, a.reviewGame.campaign).c_str(),
                            FormatAgo(a.reviewGame.end).c_str(), shown) + "###review";
    bool keep = true;
    bool open = ImGui::CollapsingHeader(title.c_str(), &keep);   // the x dismisses it
    if (!keep || !shown) {
        DismissReview(a);
        return;
    }
    if (!open) return;

    float most = ImGui::GetContentRegionAvail().y * (playing ? 0.40f : 0.62f);
    ImGui::SetNextWindowSizeConstraints(ImVec2(0, 0), ImVec2(FLT_MAX, most));
    ImGui::BeginChild("reviewlist", ImVec2(0, 0), ImGuiChildFlags_AutoResizeY);
    const float rowH = S(30);
    ImGui::TextDisabled("%s", ServerName(a.reviewGame).c_str());
    if (ImGui::BeginTable("reviewrows", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH)) {
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, rowH);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed);
        for (size_t row = 0; row < a.review.size(); ++row) {
            const ReviewRow r = a.review[row];   // a copy: a click refreshes, which can replace the list
            if (Skipped(a, r.steamId)) continue;
            const PlayerInfo& p = r.info;
            const uint64_t sid = r.steamId;
            const float h = r.hadVerdict ? ImGui::GetTextLineHeight() : rowH;   // already rated: a small row
            ImGui::PushID((void*)(intptr_t)sid);
            ImGui::TableNextRow(0, h);
            ImGui::TableNextColumn();
            if (!r.hadVerdict) DrawAvatar(a, sid, p.avatarUrl, rowH);
            ImGui::TableNextColumn();
            CenterTextInRow(h);
            if (IsBanned(p) || p.trust == TrustAvoid) ImGui::PushStyleColor(ImGuiCol_Text, kRed);
            bool clicked = ImGui::Selectable(r.name.c_str(), a.selected == sid, 0,
                                             ImVec2(ImGui::CalcTextSize(r.name.c_str(), nullptr, true).x, 0));
            if (IsBanned(p) || p.trust == TrustAvoid) ImGui::PopStyleColor();
            if (clicked) Select(a, sid);
            if (p.vacBans > 0 || p.gameBans > 0) {
                ImGui::SameLine();
                ImGui::TextColored(kRed, "%s", p.vacBans > 0 ? T("VAC BAN") : T("BAN"));
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", T("Has a ban on record; it may be from another game."));
            }
            ImGui::TableNextColumn();
            CenterTextInRow(h);
            if (p.sessions <= 1) ImGui::TextColored(kGreen, "%s", T("first time"));
            else ImGui::TextDisabled(T("met %dx"), p.sessions);
            ImGui::TableNextColumn();
            CenterTextInRow(h);
            ImGui::TextDisabled("%s", FormatDuration(r.seconds).c_str());
            ImGui::TableNextColumn();
            if (!r.hadVerdict) ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (rowH - ImGui::GetFrameHeight()) * 0.5f);
            for (int i = 1; i < 4; ++i) {
                if (i > 1) ImGui::SameLine(0, S(2));
                ImGui::PushID(i);
                if (VerdictButton(i, T(kTrustNames[i]), p.trust == i, r.hadVerdict) && p.trust != i) SetVerdict(a, sid, i);
                ImGui::PopID();
            }
            ImGui::SameLine(0, S(8));
            const char* last = p.trust ? T("Clear###last") : T("Skip###last");
            if (r.hadVerdict ? ImGui::SmallButton(last) : ImGui::Button(last)) {
                if (p.trust) {
                    SetVerdict(a, sid, TrustNone);
                } else {
                    a.cfg.reviewSkip += (a.cfg.reviewSkip.empty() ? "" : ",") + std::to_string(sid);
                    SaveConfigSoon(a);
                }
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
    ImGui::Spacing();
}

static void DrawLobby(App& a) {
    if (a.lobbyRows.empty()) {
        ImGui::Spacing();
        if (!a.netcon.Connected()) {
            ImGui::TextWrapped(T("Can't reach the game console. In Steam, open Left 4 Dead 2 > Properties > "
                               "Launch options, add this and restart the game:"));
            ImGui::TextColored(kYellow, T("-netconport %d"), a.cfg.netconPort);
        } else {
            ImGui::TextDisabled(T("No other players in the lobby right now."));
        }
        return;
    }

    const float rowH = S(34);
    ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
                            ImGuiTableFlags_Resizable;
    if (!ImGui::BeginTable("lobby", 7, flags)) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, rowH);
    ImGui::TableSetupColumn(T("Player"), ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn(T("Met"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Previous"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Together"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn("L4D2", ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Status"), ImGuiTableColumnFlags_WidthStretch, 0.6f);
    ImGui::TableHeadersRow();

    for (const LobbyRow& r : a.lobbyRows) {
        const PlayerInfo& p = r.info;
        bool firstTime = p.sessions <= 1;
        ImGui::PushID((void*)(intptr_t)r.lobby.steamId);
        ImGui::TableNextRow(0, rowH);

        ImGui::TableNextColumn();
        ImVec2 cursor = ImGui::GetCursorPos();
        if (ImGui::Selectable("##row", a.selected == r.lobby.steamId,
                              ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap, ImVec2(0, rowH)))
            Select(a, r.lobby.steamId);
        ImGui::SetCursorPos(cursor);
        DrawAvatar(a, r.lobby.steamId, p.avatarUrl, rowH);

        ImGui::TableNextColumn();
        CenterTextInRow(rowH);
        if (IsBanned(p) || p.trust == TrustAvoid) ImGui::TextColored(kRed, "%s", r.lobby.name.c_str());
        else ImGui::TextUnformatted(r.lobby.name.c_str());
        if (!r.otherName.empty()) {
            ImGui::SameLine();
            ImGui::TextColored(kYellow, T("(was %s)"), r.otherName.c_str());
        }

        ImGui::TableNextColumn();
        CenterTextInRow(rowH);
        if (firstTime) ImGui::TextColored(kGreen, T("First game"));
        else ImGui::Text(T("%d games"), p.sessions);

        ImGui::TableNextColumn();
        CenterTextInRow(rowH);
        ImGui::Text("%s", r.previousSeen > 0 ? FormatAgo(r.previousSeen).c_str() : "-");

        ImGui::TableNextColumn();
        CenterTextInRow(rowH);
        ImGui::Text("%s", FormatDuration(p.seconds).c_str());

        ImGui::TableNextColumn();
        CenterTextInRow(rowH);
        ImGui::Text("%s", HoursText(p).c_str());

        ImGui::TableNextColumn();
        CenterTextInRow(rowH);
        DrawBadges(p, firstTime);

        ImGui::PopID();
    }
    ImGui::EndTable();
}

static bool MatchesSearch(const PlayerInfo& p, const std::string& q) {
    if (q.empty()) return true;
    for (const std::string* field : {&p.name, &p.persona, &p.tags, &p.note})
        if (ToLowerAscii(*field).find(q) != std::string::npos) return true;
    return std::to_string(p.steamId).find(q) != std::string::npos;
}

static void SortHistory(App& a, const ImGuiTableSortSpecs* specs) {
    std::string q = ToLowerAscii(Trim(a.searchBuf));
    a.historyView.clear();
    for (int i = 0; i < (int)a.history.size(); ++i)
        if (MatchesSearch(a.history[i], q)) a.historyView.push_back(i);
    if (!specs || specs->SpecsCount == 0) return;

    const ImGuiTableColumnSortSpecs& s = specs->Specs[0];
    bool asc = s.SortDirection == ImGuiSortDirection_Ascending;
    auto key = [&](const PlayerInfo& p) -> int64_t {
        switch (s.ColumnUserID) {
            case 1: return p.sessions;
            case 2: return p.seconds;
            case 3: return p.lastSeen;
            case 4: return p.firstSeen;
            case 5: return p.l4d2Minutes;
            case 6: return (int64_t)p.vacBans * 100 + p.gameBans;
            default: return 0;
        }
    };
    std::stable_sort(a.historyView.begin(), a.historyView.end(), [&](int ia, int ib) {
        const PlayerInfo& x = a.history[ia];
        const PlayerInfo& y = a.history[ib];
        if (s.ColumnUserID == 0) {
            int c = _stricmp(x.name.c_str(), y.name.c_str());
            return asc ? c < 0 : c > 0;
        }
        return asc ? key(x) < key(y) : key(x) > key(y);
    });
}

static void ExportCsv(App& a) {
    std::string path = a.dataDir + "\\players.csv";
    if (a.db.ExportCsv(path)) {
        Toast(a, T("Exported: players.csv"));
        ShellExecuteW(nullptr, L"open", L"explorer.exe", Widen("/select,\"" + path + "\"").c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        Toast(a, T("Couldn't write the CSV (is it open in Excel?)."));
    }
}

static void DrawHistory(App& a) {
    ImGui::SetNextItemWidth(S(260));
    if (ImGui::InputTextWithHint("##search", T("Search: name, SteamID, tag, note"), a.searchBuf, sizeof(a.searchBuf)))
        a.historyViewDirty = true;
    ImGui::SameLine();
    ImGui::TextDisabled(T("%d / %d players"), (int)a.historyView.size(), (int)a.history.size());
    ImGui::SameLine();
    if (ImGui::Button(T("Export CSV"))) ExportCsv(a);

    const float rowH = S(28);
    ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
                            ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable;
    if (!ImGui::BeginTable("history", 8, flags)) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn(T("Player"), ImGuiTableColumnFlags_WidthStretch, 0, 0);
    ImGui::TableSetupColumn(T("Games"), ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending, 0, 1);
    ImGui::TableSetupColumn(T("Together"), ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending, 0, 2);
    ImGui::TableSetupColumn(T("Last met"), ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_DefaultSort |
                                            ImGuiTableColumnFlags_PreferSortDescending, 0, 3);
    ImGui::TableSetupColumn(T("First met"), ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending, 0, 4);
    ImGui::TableSetupColumn("L4D2", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending, 0, 5);
    ImGui::TableSetupColumn(T("Bans"), ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending, 0, 6);
    ImGui::TableSetupColumn(T("Tags / note"), ImGuiTableColumnFlags_WidthStretch | ImGuiTableColumnFlags_NoSort, 0.6f, 7);
    ImGui::TableHeadersRow();

    ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs();
    if (a.historyViewDirty || (specs && specs->SpecsDirty)) {
        SortHistory(a, specs);
        if (specs) specs->SpecsDirty = false;
        a.historyViewDirty = false;
    }

    ImGuiListClipper clipper;
    clipper.Begin((int)a.historyView.size(), rowH);
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const PlayerInfo& p = a.history[a.historyView[row]];
            ImGui::PushID((void*)(intptr_t)p.steamId);
            ImGui::TableNextRow(0, rowH);

            ImGui::TableNextColumn();
            ImVec2 cursor = ImGui::GetCursorPos();
            if (ImGui::Selectable("##row", a.selected == p.steamId,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap, ImVec2(0, rowH)))
                Select(a, p.steamId);
            ImGui::SetCursorPos(cursor);
            DrawAvatar(a, p.steamId, p.avatarUrl, rowH);
            ImGui::SameLine();
            CenterTextInRow(rowH);
            if (IsBanned(p) || p.trust == TrustAvoid) ImGui::TextColored(kRed, "%s", p.name.c_str());
            else ImGui::TextUnformatted(p.name.c_str());

            ImGui::TableNextColumn(); CenterTextInRow(rowH); ImGui::Text("%d", p.sessions);
            ImGui::TableNextColumn(); CenterTextInRow(rowH); ImGui::Text("%s", FormatDuration(p.seconds).c_str());
            ImGui::TableNextColumn(); CenterTextInRow(rowH); ImGui::Text("%s", FormatAgo(p.lastSeen).c_str());
            ImGui::TableNextColumn(); CenterTextInRow(rowH); ImGui::Text("%s", FormatDay(p.firstSeen).c_str());
            ImGui::TableNextColumn(); CenterTextInRow(rowH); ImGui::Text("%s", HoursText(p).c_str());
            ImGui::TableNextColumn(); CenterTextInRow(rowH);
            if (p.fetchedAt == 0 && p.bansAt <= 0) ImGui::TextDisabled("-");
            else if (IsBanned(p)) ImGui::TextColored(kRed, T("%d VAC / %d"), p.vacBans, p.gameBans);
            else ImGui::TextColored(kGreen, T("none"));
            ImGui::TableNextColumn(); CenterTextInRow(rowH);
            bool you = p.steamId == a.selfId;
            if (you) { ImGui::TextColored(kAccent, T("YOU")); ImGui::SameLine(); }
            if (p.isFriend) { ImGui::TextColored(kFriendColor, T("FRIEND")); ImGui::SameLine(); }
            if (p.trust) { ImGui::TextColored(TrustColor(p.trust), "%s", TrustLabel(p.trust)); ImGui::SameLine(); }
            if (!p.tags.empty()) { ImGui::TextColored(kYellow, "%s", p.tags.c_str()); ImGui::SameLine(); }
            if (!p.note.empty()) ImGui::TextDisabled("%s", p.note.c_str());
            else if (p.tags.empty() && !p.trust && !p.isFriend && !you) ImGui::TextDisabled("-");
            else ImGui::NewLine();

            ImGui::PopID();
        }
    }
    ImGui::EndTable();
}

// Players who got a ban after you first met them.
static void DrawLaterBans(App& a) {
    if (a.laterBansNew > 0) {   // looking at the list is seeing them; the new ones stay marked for now
        for (const PlayerInfo& p : a.laterBans)
            if (p.laterBanNew) a.laterBansFresh.insert(p.steamId);
        a.db.MarkLaterBansSeen();
        a.laterBansNew = 0;
        for (PlayerInfo& p : a.laterBans) p.laterBanNew = false;
    }
    ImGui::TextDisabled(T("%d players banned after you met them"), (int)a.laterBans.size());
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled(T("Steam doesn't say which game a ban is from, so it can be another one than Left 4 Dead 2."));
    ImGui::PopTextWrapPos();
    if (a.cfg.apiKey.empty()) ImGui::TextColored(kYellow, T("Needs the Steam API key (Settings > Steam)."));
    else if (a.cfg.banCheckDays == 0) ImGui::TextColored(kYellow, T("The regular ban check is off (Settings > Steam)."));
    ImGui::Spacing();
    if (a.laterBans.empty()) return;

    const float rowH = S(28);
    ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
                            ImGuiTableFlags_Resizable;
    if (!ImGui::BeginTable("laterbans", 6, flags)) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn(T("Player"), ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn(T("Banned"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Last met"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Games"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Bans"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Tags / note"), ImGuiTableColumnFlags_WidthStretch, 0.7f);
    ImGui::TableHeadersRow();
    ImGuiListClipper clipper;
    clipper.Begin((int)a.laterBans.size(), rowH);
    uint64_t open = 0;   // after the loop: Select refreshes the list
    while (clipper.Step()) {
        for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
            const PlayerInfo& p = a.laterBans[row];
            ImGui::PushID((void*)(intptr_t)p.steamId);
            ImGui::TableNextRow(0, rowH);
            ImGui::TableNextColumn();
            ImVec2 cursor = ImGui::GetCursorPos();
            if (ImGui::Selectable("##row", a.selected == p.steamId,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap, ImVec2(0, rowH)))
                open = p.steamId;
            ImGui::SetCursorPos(cursor);
            DrawAvatar(a, p.steamId, p.avatarUrl, rowH);
            ImGui::SameLine();
            CenterTextInRow(rowH);
            float textY = ImGui::GetCursorPosY();
            ImGui::TextUnformatted(p.name.c_str());
            if (a.laterBansFresh.count(p.steamId)) {
                ImGui::SameLine();
                ImGui::SetCursorPosY(textY);
                ImGui::TextColored(kYellow, "%s", T("NEW"));
            }
            // A community ban has no date: then the day the tracker noticed it
            ImGui::TableNextColumn(); CenterTextInRow(rowH);
            int64_t when = p.banAt ? p.banAt : p.laterBan;
            ImGui::TextUnformatted(FormatDay(when).c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", FormatAgo(when).c_str());
            ImGui::TableNextColumn(); CenterTextInRow(rowH);
            ImGui::TextUnformatted(FormatDay(p.lastSeen).c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", FormatAgo(p.lastSeen).c_str());
            ImGui::TableNextColumn(); CenterTextInRow(rowH); ImGui::Text("%d", p.sessions);
            ImGui::TableNextColumn(); CenterTextInRow(rowH);
            ImGui::TextColored(kRed, T("%d VAC, %d game ban(s)%s"), p.vacBans, p.gameBans,
                               p.communityBanned ? T(", community ban") : "");
            ImGui::TableNextColumn(); CenterTextInRow(rowH);
            if (p.trust) { ImGui::TextColored(TrustColor(p.trust), "%s", TrustLabel(p.trust)); ImGui::SameLine(); }
            if (!p.tags.empty()) { ImGui::TextColored(kYellow, "%s", p.tags.c_str()); ImGui::SameLine(); }
            ImGui::TextDisabled("%s", p.note.empty() && p.tags.empty() && !p.trust ? "-" : p.note.c_str());
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
    if (open) Select(a, open);
}

// ---------------------------------------------------------------- Games tab

static void DrawGameList(App& a) {
    ImGui::TextDisabled(T("%d games"), (int)a.games.size());
    const float rowH = S(40);
    ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY |
                            ImGuiTableFlags_Resizable;
    if (!ImGui::BeginTable("games", 6, flags)) return;
    ImGui::TableSetupScrollFreeze(0, 1);
    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_NoResize, rowH * 2);
    ImGui::TableSetupColumn(T("Campaign"), ImGuiTableColumnFlags_WidthStretch);
    ImGui::TableSetupColumn(T("Server"), ImGuiTableColumnFlags_WidthStretch, 0.8f);
    ImGui::TableSetupColumn(T("When"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Length"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableSetupColumn(T("Players"), ImGuiTableColumnFlags_WidthFixed);
    ImGui::TableHeadersRow();

    ImGuiListClipper clipper;
    clipper.Begin((int)a.games.size(), rowH);
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const GameRow& g = a.games[i];
            bool live = g.id == a.lobby.gameId && a.lobby.inGame;
            ImGui::PushID((void*)(intptr_t)g.id);
            ImGui::TableNextRow(0, rowH);
            ImGui::TableNextColumn();
            ImVec2 cursor = ImGui::GetCursorPos();
            if (ImGui::Selectable("##g", a.selectedGame == g.id,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap, ImVec2(0, rowH)))
                SelectGame(a, a.selectedGame == g.id ? 0 : g.id);
            ImGui::SetCursorPos(cursor);
            DrawPicture(a, CampaignPictures(a, g.campaign, g.maps), ImVec2(rowH * 2, rowH));
            ImGui::TableNextColumn();
            DrawGameRowCampaign(a, g, S(7));
            ImGui::TableNextColumn();
            CenterTextInRow(rowH);
            ImGui::TextDisabled("%s", ServerName(g).c_str());
            ImGui::TableNextColumn();
            CenterTextInRow(rowH);
            if (live) ImGui::TextColored(kGreen, T("playing now"));
            else ImGui::TextUnformatted(FormatAgo(g.start).c_str());
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", FormatDate(g.start).c_str());
            ImGui::TableNextColumn();
            CenterTextInRow(rowH);
            ImGui::TextUnformatted(FormatDuration(g.end - g.start).c_str());
            ImGui::TableNextColumn();
            CenterTextInRow(rowH);
            ImGui::Text("%d", g.players);
            if (g.chats) {
                ImGui::SameLine();
                ImGui::TextDisabled(T("| %d msg"), g.chats);
            }
            ImGui::PopID();
        }
    }
    ImGui::EndTable();
}

static void DrawGameDetail(App& a) {
    if (!a.gameFound) {
        ImGui::TextDisabled(T("Select a game to see who played and what was said."));
        return;
    }
    const GameRow& g = a.game;
    const float h = S(84);
    DrawPicture(a, CampaignPictures(a, g.campaign, g.maps), ImVec2(h * 2, h));
    ImGui::SameLine(0, S(12));
    ImGui::BeginGroup();
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.35f);
    ImGui::TextUnformatted(CampaignTitle(a, g.campaign).c_str());
    ImGui::PopFont();
    int played, total;
    bool finale;
    ChapterProgress(a, g.campaign, g.maps, played, total, finale);
    if (DrawChapterBoxes(a, g.campaign, g.maps, "", S(12))) {
        ImGui::SameLine();
        if (finale) ImGui::TextColored(kGreen, T("%d/%d chapters, reached the finale"), played, total);
        else ImGui::TextDisabled(T("%d/%d chapters"), played, total);
    } else {
        ImGui::TextDisabled("%s", g.maps.c_str());
    }
    ImGui::TextDisabled("%s  |  %s  |  %s", ServerName(g).c_str(), FormatDate(g.start).c_str(),
                        FormatDuration(g.end - g.start).c_str());
    ImGui::EndGroup();
    ImGui::Spacing();

    float avail = ImGui::GetContentRegionAvail().x;
    ImGui::BeginChild("gplayers", ImVec2(avail * 0.48f, 0), ImGuiChildFlags_Borders);
    ImGui::TextDisabled(T("PLAYERS (%d)"), (int)a.gameMembers.size());
    const float rowH = S(28);
    if (ImGui::BeginTable("gp", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn(T("Player"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(T("Time"));
        ImGui::TableSetupColumn(T("Games"));
        for (const GameMember& m : a.gameMembers) {
            const PlayerInfo& p = m.info;
            ImGui::PushID((void*)(intptr_t)m.gp.steamId);
            ImGui::TableNextRow(0, rowH);
            ImGui::TableNextColumn();
            ImVec2 cursor = ImGui::GetCursorPos();
            if (ImGui::Selectable("##p", a.selected == m.gp.steamId && a.cfg.detailOpen,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap, ImVec2(0, rowH)))
                Select(a, m.gp.steamId);
            ImGui::SetCursorPos(cursor);
            DrawAvatar(a, m.gp.steamId, p.avatarUrl, rowH);
            ImGui::SameLine();
            CenterTextInRow(rowH);
            float textY = ImGui::GetCursorPosY();
            ImGui::TextColored(IsBanned(p) || p.trust == TrustAvoid ? kRed : ImGui::GetStyleColorVec4(ImGuiCol_Text),
                               "%s", m.gp.name.c_str());
            // SameLine would go back to the avatar's top; keep the badges on the name's line.
            auto badge = [&](const ImVec4& col, const char* text) {
                ImGui::SameLine();
                ImGui::SetCursorPosY(textY);
                ImGui::TextColored(col, "%s", text);
            };
            if (p.steamId == a.selfId) badge(kAccent, T("YOU"));
            if (p.isFriend) badge(kFriendColor, T("FRIEND"));
            if (p.trust) badge(TrustColor(p.trust), TrustLabel(p.trust));
            if (IsBanned(p)) badge(kRed, T("BAN"));
            ImGui::TableNextColumn();
            CenterTextInRow(rowH);
            ImGui::TextDisabled("%s", FormatDuration(m.gp.last - m.gp.first).c_str());
            ImGui::TableNextColumn();
            CenterTextInRow(rowH);
            ImGui::Text("%d", p.sessions);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip(T("Games played together in total"));
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("gchat", ImVec2(0, 0), ImGuiChildFlags_Borders);
    ImGui::TextDisabled(T("CHAT (%d)"), (int)a.gameChat.size());
    if (a.gameChat.empty()) ImGui::TextDisabled(T("No messages in this game."));
    for (const ChatEntry& c : a.gameChat) {
        time_t tt = (time_t)c.time;
        tm lt{};
        localtime_s(&lt, &tt);
        char clock[16];
        strftime(clock, sizeof(clock), "%H:%M", &lt);
        ImGui::TextDisabled("%s", clock);
        ImGui::SameLine();
        bool self = c.steamId == a.selfId;
        ImGui::TextColored(self ? kAccent : kBlue, "%s%s:", c.team ? (std::string(T("(team)")) + " ").c_str() : "", self ? T("You") : c.name.c_str());
        ImGui::SameLine();
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextUnformatted(c.message.c_str());
        ImGui::PopTextWrapPos();
    }
    ImGui::EndChild();
}

static void DrawGames(App& a) {
    if (!a.selectedGame) {
        DrawGameList(a);
        return;
    }
    float listH = ImGui::GetContentRegionAvail().y * 0.42f;
    ImGui::BeginChild("gamelist", ImVec2(0, listH));
    DrawGameList(a);
    ImGui::EndChild();
    ImGui::BeginChild("gamedetail", ImVec2(0, 0));
    DrawGameDetail(a);
    ImGui::EndChild();
}

static void ExportBackup(App& a) {
    time_t now = time(nullptr);
    tm lt{};
    localtime_s(&lt, &now);
    char name[64];
    strftime(name, sizeof(name), "backup-%Y%m%d-%H%M.json", &lt);
    std::string path = a.dataDir + "\\" + name;
    int count = 0;
    if (a.db.ExportBackup(path, count)) {
        Toast(a, Fmt(T("Backed up %d players: %s"), (int)count, name));
        ShellExecuteW(nullptr, L"open", L"explorer.exe", Widen("/select,\"" + path + "\"").c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        Toast(a, T("Couldn't write the backup."));
    }
}

static void ImportBackup(App& a) {
    wchar_t file[MAX_PATH] = {};
    std::wstring dir = Widen(a.dataDir);
    OPENFILENAMEW ofn{sizeof(ofn)};
    ofn.hwndOwner = g_hwnd;
    // "name\0pattern\0" pairs, with the names translated
    std::wstring filter = Widen(T("Tracker backup (*.json)"));
    filter.append(L"\0*.json\0", 8);
    filter += Widen(T("All files"));
    filter.append(L"\0*.*\0", 5);
    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrInitialDir = dir.c_str();
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    int count = 0;
    std::string error;
    if (a.db.ImportBackup(Narrow(file), count, error)) {
        RefreshData(a, true);
        if (a.selected) LoadDetail(a, true);
        Toast(a, Fmt(T("Restored notes for %d players."), (int)count));
    } else {
        Toast(a, error);
    }
}

// ---------------------------------------------------------------- Blocked servers

static void DrawBlockedServers(App& a) {
    ImGui::SeparatorText(T("Blocked servers"));
    if (ImGui::Checkbox(T("Leave blocked servers right away"), &a.cfg.autoLeaveBlocked)) SaveConfigSoon(a);
    if (a.firewallBusy > 0) ImGui::TextColored(kYellow, T("Waiting for Windows to allow the firewall change..."));
    if (a.blocked.empty()) {
        ImGui::TextDisabled(T("No blocked servers."));
    } else if (ImGui::BeginTable("blocked", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(T("Server"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn(T("IP"), ImGuiTableColumnFlags_WidthFixed, S(130));
        ImGui::TableSetupColumn(T("Added"), ImGuiTableColumnFlags_WidthFixed, S(130));
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, S(190));
        ImGui::TableHeadersRow();
        for (const BlockedServer& b : a.blocked) {
            ImGui::PushID((int)b.id);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(b.name.empty() ? "-" : b.name.c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(b.ip.empty() ? "-" : b.ip.c_str());
            if (b.firewall) {
                ImGui::SameLine();
                ImGui::TextColored(kGreen, T("FW"));
                if (ImGui::IsItemHovered()) ImGui::SetTooltip(T("Blocked in Windows Firewall"));
            }
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", FormatDate(b.added).c_str());
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(a.firewallBusy > 0);
            if (ImGui::SmallButton(T("Unblock"))) UnblockServer(a, b);
            if (!b.firewall && !b.ip.empty() && !IsPrivateIp(b.ip)) {
                ImGui::SameLine();
                if (ImGui::SmallButton(T("Add firewall rule"))) FirewallAsync(a, b.ip, true, 0);
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

// ---------------------------------------------------------------- Background video

static const int kMenuVideos = 5;   // media\l4d2_background01.bik ... 05.bik

// Plays what the settings ask for; decoding stops while the window can't be seen or you are in the game.
static void UpdateVideo(App& a, bool visible) {
    std::string path;
    if (a.cfg.bgVideo == 1 && GameDataReady(a))
        path = a.gameData.GameDir() + "\\left4dead2\\media\\l4d2_background0" + std::to_string(a.videoPick + 1) + ".bik";
    else if (a.cfg.bgVideo == 2 && !CurrentTheme().video.empty())
        path = a.dataDir + "\\themes\\" + CurrentTheme().video;
    a.video.Play(path);
    wchar_t cls[16] = L"";
    GetClassNameW(GetForegroundWindow(), cls, 16);   // Valve001: a Source game's window
    a.video.SetPaused(!visible || wcscmp(cls, L"Valve001") == 0);
}

// Draws the video behind everything, cropped to fill the window, under the theme's background colour.
// The windows and panels on top must then let it through: returns false when there is no picture.
static bool DrawVideo(App& a, const ImGuiViewport* vp) {
    ID3D11ShaderResourceView* frame = a.video.Frame(g_device, g_context);
    if (!frame) return false;
    ImVec2 size = vp->WorkSize, end(vp->WorkPos.x + size.x, vp->WorkPos.y + size.y);
    float scale = std::max(size.x / a.video.Width(), size.y / a.video.Height());
    ImVec2 cut((1 - size.x / (a.video.Width() * scale)) * 0.5f, (1 - size.y / (a.video.Height() * scale)) * 0.5f);
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    dl->AddImage((ImTextureID)(intptr_t)frame, vp->WorkPos, end, cut, ImVec2(1 - cut.x, 1 - cut.y));
    ImVec4 shade = CurrentTheme().bg;
    shade.w = a.cfg.videoDarkness / 100.0f;
    dl->AddRectFilled(vp->WorkPos, end, ImGui::ColorConvertFloat4ToU32(shade));
    return true;
}

// ---------------------------------------------------------------- Settings

enum SettingsPage { PageGame, PageSteam, PageAppearance, PageHud, PageHotkeys, PageFeatures, PagePlayers, PageData, PageAbout, PageCount };
static const char* kSettingsPages[PageCount] = {N_("Game & console"), N_("Steam"), N_("Appearance"), N_("Mini HUD"),
                                                N_("Hotkeys"), N_("Features"), N_("Players"), N_("Data"), N_("About")};

// Applies the fields edited in text boxes (API key, console connection).
static void SaveAndApply(App& a) {
    Config old = a.cfg;
    a.cfg.apiKey = Trim(a.keyBuf);
    a.cfg.netconPort = std::clamp(a.portEdit, 1, 65535);
    a.cfg.netconPassword = a.pwBuf;
    a.cfg.pollSeconds = std::clamp(a.pollEdit, 2, 60);
    SaveConfig(a.cfgPath, a.cfg);
    LoadEditBuffers(a);
    a.fetcher.SetKey(a.cfg.apiKey);
    if (a.netconStarted && (old.netconPort != a.cfg.netconPort || old.netconPassword != a.cfg.netconPassword ||
                            old.pollSeconds != a.cfg.pollSeconds))
        StartNetcon(a);
    Toast(a, T("Settings saved."));
}

static void PageTitle(const char* title) {
    ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.3f);
    ImGui::TextUnformatted(title);
    ImGui::PopFont();
    ImGui::Spacing();
}

static void UseTheme(App& a, int index) {
    SetTheme(index);
    a.cfg.theme = CurrentTheme().name;
    ApplyThemeColors(ImGui::GetStyle());
    UseThemeFont(g_fonts);
    SaveConfigSoon(a);
}

static void DrawSettingsGame(App& a) {
    PageTitle(T("Game & console"));
    ImGui::SeparatorText(T("Launch options"));
    std::string launch = "-netconport " + std::to_string(a.cfg.netconPort);
    if (!a.cfg.netconPassword.empty()) launch += " -netconpassword " + a.cfg.netconPassword;
    ImGui::TextColored(kYellow, "%s", launch.c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton(T("Copy"))) {
        ImGui::SetClipboardText(launch.c_str());
        Toast(a, T("Launch option copied."));
    }

    ImGui::SeparatorText(T("Console connection"));
    ImGui::SetNextItemWidth(S(140));
    ImGui::InputInt(T("Port"), &a.portEdit);
    ImGui::SetNextItemWidth(S(200));
    ImGui::InputText(T("Password (optional)"), a.pwBuf, sizeof(a.pwBuf), ImGuiInputTextFlags_Password);
    ImGui::SetNextItemWidth(S(140));
    ImGui::InputInt(T("Poll interval (s)"), &a.pollEdit);
    if (ImGui::Button(T("Save##console"), ImVec2(S(120), 0))) SaveAndApply(a);

    ImGui::SeparatorText(T("Game files"));
    if (!a.gameDataReady) {
        ImGui::TextDisabled(T("Reading the game files..."));
    } else if (a.gameData.Loaded()) {
        ImGui::TextColored(kGreen, T("%d campaigns found"), (int)a.gameData.CampaignCount());
        ImGui::SameLine();
        ImGui::TextDisabled(T("in %s"), a.gameData.GameDir().c_str());
    } else {
        ImGui::TextColored(kYellow, T("Left 4 Dead 2 not found."));
    }
    ImGui::SetNextItemWidth(S(420));
    ImGui::InputTextWithHint(T("Game folder"), T("empty = find it through Steam"), a.gameDirBuf, sizeof(a.gameDirBuf));
    ImGui::SameLine();
    if (ImGui::Button(T("Save##gamedir"))) {
        a.cfg.gameDir = Trim(a.gameDirBuf);
        SaveConfig(a.cfgPath, a.cfg);
        Toast(a, T("Saved. Restart the tracker to read the new folder."));
    }
    DrawBlockedServers(a);
}

static void DrawSettingsSteam(App& a) {
    PageTitle(T("Steam"));
    ImGui::SetNextItemWidth(S(360));
    ImGui::InputText(T("API key"), a.keyBuf, sizeof(a.keyBuf), a.showKey ? 0 : ImGuiInputTextFlags_Password);
    ImGui::SameLine();
    ImGui::Checkbox(T("Show"), &a.showKey);
    if (ImGui::Button(T("Save##key"), ImVec2(S(120), 0))) SaveAndApply(a);
    ImGui::SameLine();
    if (ImGui::Button(T("Get a key"))) OpenUrl("https://steamcommunity.com/dev/apikey");

    ImGui::SeparatorText(T("Friends"));
    ImGui::TextDisabled("%s", a.selfId == 0             ? T("Steam isn't running")
                              : a.cfg.apiKey.empty()      ? T("Needs the API key")
                              : a.friendsStatus.empty()   ? T("Loading...")
                                                          : a.friendsStatus.c_str());
    ImGui::SameLine();
    if (ImGui::SmallButton(T("Reload friends"))) {
        a.fetcher.RefreshFriendsSoon();
        Toast(a, T("Reloading the friends list..."));
    }

    ImGui::SeparatorText(T("Ban check"));
    static const int kDays[] = {0, 1, 3, 7, 30};
    static const char* kDayNames[] = {N_("Never"), N_("Every day"), N_("Every 3 days"), N_("Every week"), N_("Every month")};
    int sel = 0;   // a number typed into config.ini shows as the nearest shorter one
    for (int i = 0; i < IM_ARRAYSIZE(kDays); ++i)
        if (a.cfg.banCheckDays >= kDays[i]) sel = i;
    ImGui::SetNextItemWidth(S(200));
    if (ComboT("##bancheck", &sel, kDayNames, IM_ARRAYSIZE(kDays))) {
        a.cfg.banCheckDays = kDays[sel];
        a.fetcher.SetBanCheckDays(a.cfg.banCheckDays);
        SaveConfigSoon(a);
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(a.cfg.apiKey.empty());
    if (ImGui::Button(T("Check now"))) {
        a.fetcher.CheckBansNow();
        Toast(a, T("Asking Steam about everyone you met..."));
    }
    ImGui::EndDisabled();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled(T("Asks Steam again about the bans of everyone in your history while the tracker is open. Players banned "
                          "after you met them are listed in History > Banned since."));
    ImGui::PopTextWrapPos();
    if (a.cfg.apiKey.empty()) ImGui::TextColored(kYellow, "%s", T("Needs the API key"));
}

static void DrawSettingsAppearance(App& a) {
    PageTitle(T("Appearance"));
    ImGui::SeparatorText(T("Language"));
    const std::vector<LocaleInfo>& locales = Locales();
    std::string current = CurrentLocale();
    std::string preview;
    for (const LocaleInfo& l : locales)
        if (l.code == current) preview = l.name;
    ImGui::SetNextItemWidth(S(220));
    if (ImGui::BeginCombo("##language", preview.c_str())) {
        for (const LocaleInfo& l : locales) {
            std::string label = l.name + (l.code == "en" ? "" : "  (" + l.code + ")");
            if (ImGui::Selectable(label.c_str(), l.code == current) && l.code != current) {
                SetLocale(l.code);
                a.cfg.language = l.code;
                SaveConfigSoon(a);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Button(T("Reload languages"))) {
        a.localeProblems = LoadLocales(a.dataDir + "\\locales");
        SetLocale(a.cfg.language);
        Toast(a, Fmt(T("%d languages loaded."), (int)Locales().size()));
    }
    ImGui::SameLine();
    if (ImGui::Button(T("Open locales folder"))) {
        CreateDirectoryW(Widen(a.dataDir + "\\locales").c_str(), nullptr);
        OpenUrl(a.dataDir + "\\locales");
    }
    if (!a.localeProblems.empty()) ImGui::TextColored(kRed, "%s", a.localeProblems.c_str());

    ImGui::SeparatorText(T("Theme"));
    // One card per theme, side by side: a tiny window drawn in the theme's colours, its name below
    const float cw = S(150), previewH = S(78), gap = S(10);
    const float nameH = ImGui::GetTextLineHeightWithSpacing() + S(6);
    int perRow = std::max(1, (int)((ImGui::GetContentRegionAvail().x + gap) / (cw + gap)));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    for (int i = 0; i < ThemeCount(); ++i) {
        const Theme& t = GetTheme(i);
        bool selected = CurrentThemeIndex() == i;
        if (i % perRow) ImGui::SameLine(0, gap);
        ImGui::PushID(i);
        ImVec2 p = ImGui::GetCursorScreenPos();
        if (ImGui::InvisibleButton("theme", ImVec2(cw, previewH + nameH)) && !selected) UseTheme(a, i);
        bool hovered = ImGui::IsItemHovered();

        float r = S(4), pad = S(8);
        ImVec2 q(p.x + cw, p.y + previewH);
        dl->AddRectFilled(p, q, ThemeU32(t.bg), r);
        dl->AddRectFilled(p, ImVec2(q.x, p.y + S(12)), ThemeU32(t.titleBar), r, ImDrawFlags_RoundCornersTop);
        dl->AddRectFilled(ImVec2(p.x + S(10), p.y + S(4)), ImVec2(p.x + S(40), p.y + S(8)), ThemeU32(t.accent));
        // tabs
        dl->AddRectFilled(ImVec2(p.x + pad, p.y + S(17)), ImVec2(p.x + S(40), p.y + S(25)), ThemeU32(t.tabSelected));
        dl->AddRectFilled(ImVec2(p.x + S(43), p.y + S(17)), ImVec2(p.x + S(73), p.y + S(25)), ThemeU32(t.tab));
        // a panel with rows of text and a button
        ImVec2 pa(p.x + pad, p.y + S(29)), pb(q.x - pad, q.y - pad);
        dl->AddRectFilled(pa, pb, ThemeU32(t.panel));
        dl->AddRect(pa, pb, ThemeU32(t.border));
        dl->AddRectFilled(ImVec2(pa.x + S(1), pa.y + S(5)), ImVec2(pb.x - S(1), pa.y + S(13)), ThemeU32(t.select));
        dl->AddRectFilled(ImVec2(pa.x + S(6), pa.y + S(7)), ImVec2(pa.x + S(60), pa.y + S(11)), ThemeU32(t.text));
        dl->AddRectFilled(ImVec2(pa.x + S(6), pa.y + S(18)), ImVec2(pa.x + S(80), pa.y + S(22)), ThemeU32(t.textDim));
        dl->AddRectFilled(ImVec2(pa.x + S(6), pa.y + S(27)), ImVec2(pa.x + S(50), pa.y + S(31)), ThemeU32(t.textDim));
        dl->AddRectFilled(ImVec2(pb.x - S(38), pb.y - S(14)), ImVec2(pb.x - S(6), pb.y - S(5)), ThemeU32(t.button), S(2));
        // frame around the card: accent when it's the current theme
        ImU32 edge = selected ? ImGui::GetColorU32(kAccent) : ImGui::GetColorU32(hovered ? ImGuiCol_ButtonHovered : ImGuiCol_Border);
        dl->AddRect(p, ImVec2(q.x, q.y + nameH), edge, r, 0, selected ? S(2) : S(1));
        ImVec2 ts = ImGui::CalcTextSize(t.name.c_str());
        dl->AddText(ImVec2(p.x + (cw - ts.x) * 0.5f, q.y + (nameH - ts.y) * 0.5f),
                    ImGui::GetColorU32(selected ? ImGuiCol_Text : ImGuiCol_TextDisabled), t.name.c_str());
        ImGui::PopID();
    }
    ImGui::Spacing();
    if (ImGui::Button(T("Reload themes"))) {
        a.themeProblems = LoadThemes(a.dataDir + "\\themes");
        UseTheme(a, FindTheme(a.cfg.theme));
        a.video.Play("");   // a theme's video file may have changed too
        Toast(a, Fmt(T("%d themes loaded."), ThemeCount()));
    }
    ImGui::SameLine();
    if (ImGui::Button(T("Open themes folder"))) {
        CreateDirectoryW(Widen(a.dataDir + "\\themes").c_str(), nullptr);
        OpenUrl(a.dataDir + "\\themes");
    }
    if (!a.themeProblems.empty()) ImGui::TextColored(kRed, "%s", a.themeProblems.c_str());

    ImGui::SeparatorText(T("Background video"));
    static const char* kVideos[] = {N_("Off"), N_("Game menu"), N_("Theme's own")};
    const int choices = CurrentTheme().video.empty() ? 2 : 3;   // the last one only for a theme with a video
    int mode = a.cfg.bgVideo < choices ? a.cfg.bgVideo : 0;
    ImGui::SetNextItemWidth(S(220));
    if (ComboT("##video", &mode, kVideos, choices)) {
        a.cfg.bgVideo = mode;
        SaveConfigSoon(a);
    }
    if (mode == 1) {
        ImGui::SameLine();
        if (ImGui::Button(T("Next video"))) a.videoPick = (a.videoPick + 1) % kMenuVideos;
    }
    if (mode) {
        ImGui::SetNextItemWidth(S(220));
        if (ImGui::SliderInt(T("Video darkness"), &a.cfg.videoDarkness, 40, 95, "%d%%", ImGuiSliderFlags_AlwaysClamp))
            SaveConfigSoon(a);
        std::string why = a.video.Error();
        if (mode == 1 && a.gameDataReady && !a.gameData.Loaded()) ImGui::TextColored(kYellow, "%s", T("Left 4 Dead 2 not found."));
        else if (!why.empty()) ImGui::TextColored(kRed, T("Can't play the video: %s"), Tr(why).c_str());
    }

    ImGui::SeparatorText(T("Window"));
    if (ImGui::Checkbox(T("Always on top"), &a.cfg.alwaysOnTop)) {
        ApplyWindowOptions(a);
        SaveConfigSoon(a);
    }
}

static void DrawSettingsHud(App& a) {
    PageTitle(T("Mini HUD"));
    bool hudChanged = false;
    hudChanged |= ImGui::Checkbox(T("Show the mini HUD over the game"), &a.cfg.hudEnabled);
    const char* modes[] = {T("Always visible"), T("Pop up on events")};
    ImGui::SetNextItemWidth(S(200));
    hudChanged |= ImGui::Combo(T("Mode"), &a.cfg.hudMode, modes, 2);
    const char* corners[] = {T("Top left"), T("Top right"), T("Bottom left"), T("Bottom right")};
    ImGui::SetNextItemWidth(S(200));
    hudChanged |= ImGui::Combo(T("Corner"), &a.cfg.hudCorner, corners, 4);
    ImGui::SetNextItemWidth(S(200));
    hudChanged |= ImGui::SliderFloat(T("Background opacity"), &a.cfg.hudOpacity, 0.0f, 1.0f, "%.2f");
    ImGui::SetNextItemWidth(S(200));
    hudChanged |= ImGui::SliderInt(T("Event duration (s)"), &a.cfg.hudEventSeconds, 5, 120);
    ImGui::SetNextItemWidth(S(200));
    hudChanged |= ImGui::SliderInt(T("Max events"), &a.cfg.hudMaxEvents, 3, 20);
    hudChanged |= ImGui::Checkbox(T("Show the player list"), &a.cfg.hudShowPlayers);
    ImGui::SameLine();
    hudChanged |= ImGui::Checkbox(T("Show chat"), &a.cfg.hudShowChat);
    if (hudChanged) SaveConfigSoon(a);
}

static void DrawSettingsPlayers(App& a) {
    PageTitle(T("Players"));
    bool changed = ImGui::Checkbox(T("After a game, offer a quick verdict on the players in it"), &a.cfg.reviewPlayers);
    ImGui::TextDisabled("%s", T("Shown in the Current game tab. Nothing pops up over the game."));
    ImGui::Spacing();
    ImGui::SeparatorText(T("Warn me when someone in my game"));
    changed |= ImGui::Checkbox(T("is on my Avoid list"), &a.cfg.warnAvoid);
    changed |= ImGui::Checkbox(T("has a VAC or game ban on record"), &a.cfg.warnBanned);
    ImGui::TextDisabled("%s", T("A line in Activity and on the mini HUD, once per player and game. A ban may be from another game."));
    ImGui::Spacing();
    changed |= ImGui::Checkbox(T("Play a short sound too"), &a.cfg.warnSound);
    ImGui::SetNextItemWidth(S(200));
    changed |= ImGui::SliderInt(T("Volume"), &a.cfg.warnVolume, 0, 100, "%d%%", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SameLine();
    if (ImGui::Button(T("Test"))) PlayWarningSound(a.cfg.warnVolume);
    if (changed) SaveConfigSoon(a);
}

static void DrawSettingsHotkeys(App& a) {
    PageTitle(T("Hotkeys"));
    auto hotkeyRow = [&](int which, const char* label, bool& enabled, unsigned key, unsigned mods) {
        ImGui::PushID(which);
        if (ImGui::Checkbox("##on", &enabled)) {
            ApplyWindowOptions(a);
            SaveConfigSoon(a);
        }
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(label);
        ImGui::SameLine(S(230));
        bool capturing = a.capturingKey == which;
        std::string text = capturing ? std::string(T("Press a key...  (Esc cancels)")) : KeyName(key, mods);
        if (capturing) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        if (ImGui::Button((text + "###key").c_str(), ImVec2(S(240), 0)) && !capturing) StartKeyCapture(a, which);
        if (capturing) ImGui::PopStyleColor();
        if (a.hotkeyFailed[which] && enabled) {
            ImGui::SameLine();
            ImGui::TextColored(kRed, T("taken by another program, pick another key"));
        }
        ImGui::PopID();
    };
    hotkeyRow(0, T("Show / hide this window"), a.cfg.mainHotkey, a.cfg.mainKey, a.cfg.mainKeyMods);
    hotkeyRow(1, T("Show / hide the mini HUD"), a.cfg.hudHotkey, a.cfg.hudKey, a.cfg.hudKeyMods);
}

// What a package may do, as feature.ini or the package list says it
static void DrawPermissions(const std::vector<std::string>& network, bool servers, bool discord,
                            const std::vector<std::string>& programs) {
    ImGui::TextUnformatted(T("What it can do:"));
    ImGui::Indent();
    if (!network.empty()) {
        std::string hosts;
        for (const std::string& h : network) hosts += (hosts.empty() ? "" : ", ") + h;
        ImGui::BulletText(T("Connect to %s"), hosts.c_str());
    }
    if (servers) ImGui::BulletText("%s", T("Ask game servers about themselves and who is on them"));
    if (discord) ImGui::BulletText("%s", T("Show what you're playing on your Discord profile"));
    if (!programs.empty()) {
        std::string list;
        for (const std::string& p : programs) list += (list.empty() ? "" : ", ") + p;
        ImGui::Bullet();
        ImGui::TextColored(kYellow, T("Run programs: %s"), list.c_str());
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", T("Programs aren't limited like scripts. You allow them when you turn the feature on."));
    }
    if (network.empty() && !servers && !discord && programs.empty()) ImGui::BulletText("%s", T("Nothing outside the tracker"));
    ImGui::Unindent();
}

// The package store: what can be installed or updated from the repository's releases
static void DrawStore(App& a) {
    ImGuiTreeNodeFlags open = a.features.empty() ? ImGuiTreeNodeFlags_DefaultOpen : 0;
#ifdef UI_TEST
    if (GetEnvironmentVariableA("TRACKER_TEST_STORE", nullptr, 0)) open = ImGuiTreeNodeFlags_DefaultOpen;
#endif
    if (!ImGui::CollapsingHeader(T("Get packages###store"), open)) return;
    a.store.Opened(a);

    ImGui::BeginDisabled(a.store.Busy());
    if (ImGui::Button(T("Check again"))) a.store.Refresh(a);
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (a.store.fetching) ImGui::TextDisabled("%s", T("Reading the package list..."));
    else ImGui::TextDisabled("%s", T("From the Left4Tracker releases on GitHub."));
    ImGui::PushTextWrapPos(0);
    if (!a.store.listProblem.empty()) ImGui::TextColored(kYellow, "%s", a.store.listProblem.c_str());
    else if (a.store.fetched && a.store.list.empty()) ImGui::TextDisabled("%s", T("The list has no packages."));

    for (const Package& p : a.store.list) {
        // The list's own name and description, in the current language if it has them
        auto text = [&](const char* key) {
            auto it = p.values.find(std::string(key) + "." + ToLowerAscii(CurrentLocale()));
            if (it == p.values.end() || it->second.empty()) it = p.values.find(key);
            return it == p.values.end() ? std::string() : it->second;
        };
        std::string name = text("name");
        if (name.empty()) name = p.id;
        ImGui::PushID(p.id.c_str());
        ImGui::Separator();
        ImGui::TextUnformatted(name.c_str());
        ImGui::SameLine();
        ImGui::TextDisabled("%s", p.version.c_str());
        std::string about = text("description");
        if (!about.empty()) ImGui::TextDisabled("%s", about.c_str());
        DrawPermissions(p.network, p.servers, p.discord, p.programs);

        FeatureInfo* have = nullptr;
        for (FeatureInfo& f : a.features)
            if (f.id == p.id) have = &f;
        std::string version = have ? have->values["version"] : "";
        bool offered = !have || Offers(p.id, version, p.version);
        if (offered && !p.minTracker.empty() && CompareVersions(p.minTracker, TRACKER_VERSION) > 0) {
            ImGui::TextColored(kYellow, T("Needs Left4Tracker %s"), p.minTracker.c_str());
        } else if (offered) {
            ImGui::BeginDisabled(a.store.Busy());
            std::string label = have ? Fmt(T("Update to %s"), p.version.c_str()) : std::string(T("Install"));
            if (ImGui::Button((label + "###get").c_str())) a.store.Install(a, p);
            ImGui::EndDisabled();
            if (have && ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", T("Replaces the package; its settings stay. A folder you put there by hand goes to the Recycle Bin."));
        } else if (version.empty()) {
            ImGui::TextColored(kGreen, "%s", T("Installed"));
        } else {
            ImGui::TextColored(kGreen, T("Installed (%s)"), version.c_str());
        }
        if (a.store.working == p.id) {
            ImGui::SameLine();
            ImGui::ProgressBar(a.store.Progress(), ImVec2(S(220), 0));
        }
        auto problem = a.store.problems.find(p.id);
        if (problem != a.store.problems.end()) ImGui::TextColored(kRed, "%s", problem->second.c_str());
        ImGui::PopID();
    }
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
}

static void DrawSettingsFeatures(App& a) {
    PageTitle(T("Features"));
    if (ImGui::Button(T("Open features folder"))) {
        CreateDirectoryW(Widen(a.dataDir + "\\features").c_str(), nullptr);
        OpenUrl(a.dataDir + "\\features");
    }
    ImGui::SameLine();
    ImGui::TextDisabled(T("To add a feature, put its folder in there and restart the tracker."));
    if (!a.featureProblems.empty()) ImGui::TextColored(kRed, "%s", a.featureProblems.c_str());
    ImGui::Spacing();

    auto turnOn = [&](FeatureInfo& f) {
        f.on = true;
        a.cfg.SetBool(f.id + ".enabled", true);
        f.impl->Start(a);
        SaveConfigSoon(a);
    };

    // The list: one row per installed feature; the selected one's settings are below it
    a.featureSel = std::clamp(a.featureSel, 0, std::max(0, (int)a.features.size() - 1));
    if (ImGui::BeginTable("features", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersOuter | ImGuiTableFlags_BordersInnerH |
                                             ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn(T("On"), ImGuiTableColumnFlags_WidthFixed, S(40));
        ImGui::TableSetupColumn(T("Feature"), ImGuiTableColumnFlags_WidthFixed, S(180));
        ImGui::TableSetupColumn(T("Description"), ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableHeadersRow();
        // The tracker itself comes first. It is built in: the packages get the game's data from it
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::BeginDisabled();
        bool always = true;
        ImGui::Checkbox("##tracker", &always);
        ImGui::EndDisabled();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(T("Tracker"));
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", T("Built in: players, history, chat and bans."));
        for (int i = 0; i < (int)a.features.size(); ++i) {
            FeatureInfo& f = a.features[i];
            bool known = f.impl != nullptr;
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!known || a.store.working == f.id);
            bool on = f.on;
            if (ImGui::Checkbox("##on", &on)) {
                a.featureSel = i;
                if (!on) {
                    f.on = false;
                    f.impl->Stop(a);
                    a.cfg.SetBool(f.id + ".enabled", false);
                    SaveConfigSoon(a);
                } else {
                    // Its programs (as they are now) need your OK first
                    f.allowed = f.programs.empty() || a.cfg.Get(f.id + ".allowed") == f.ProgramsHash();
                    if (f.allowed) turnOn(f);
                    else a.featureAsk = i;
                }
            }
            ImGui::EndDisabled();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            if (ImGui::Selectable(f.Name().c_str(), a.featureSel == i,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
                a.featureSel = i;
            ImGui::TableNextColumn();
            if (!known) ImGui::TextColored(kYellow, "%s", f.problem.c_str());
            else if (f.on && !f.impl->Error().empty()) ImGui::TextColored(kRed, "%s", T("stopped: an error in its script"));
            else ImGui::TextDisabled("%s", f.Description().c_str());
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (a.features.empty()) {
        ImGui::TextDisabled(T("No other features installed."));
        DrawStore(a);
        return;
    }
    DrawStore(a);

    // Programs run outside the sandbox: say so, and turn the package on only after a yes
    if (a.featureAsk >= 0) ImGui::OpenPopup(T("Allow its programs?"));
    if (ImGui::BeginPopupModal(T("Allow its programs?"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        if (a.featureAsk < 0 || a.featureAsk >= (int)a.features.size()) {
            ImGui::CloseCurrentPopup();
        } else {
            FeatureInfo& f = a.features[a.featureAsk];
            ImGui::Text(T("%s runs these programs from its folder:"), f.Name().c_str());
            for (const std::string& p : f.programs) ImGui::BulletText("%s", p.c_str());
            ImGui::Spacing();
            ImGui::TextUnformatted(T("Scripts can only do what the tracker lets them, programs can do anything a\n"
                                     "program on your PC can. Allow them only if you trust whoever made this feature.\n"
                                     "If a program changes, the tracker asks you again."));
            ImGui::Spacing();
            if (ImGui::Button(T("Allow and turn on"))) {
                a.cfg.SetStr(f.id + ".allowed", f.ProgramsHash());
                f.allowed = true;
                turnOn(f);
                a.featureAsk = -1;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button(T("Cancel"))) {
                a.featureAsk = -1;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    if (!ImGui::IsPopupOpen(T("Allow its programs?"))) a.featureAsk = -1;

    // The selected feature: what it may do, its settings, its log
    FeatureInfo& sel = a.features[a.featureSel];
    ImGui::SeparatorText(sel.Name().c_str());
    ImGui::BeginDisabled(a.store.Busy());
    if (ImGui::Button(T("Remove..."))) ImGui::OpenPopup(T("Remove this package?"));
    ImGui::EndDisabled();
    if (!sel.values["version"].empty()) {
        ImGui::SameLine();
        ImGui::TextDisabled(T("Version %s"), sel.values["version"].c_str());
    }
    auto problem = a.store.problems.find(sel.id);
    if (problem != a.store.problems.end()) ImGui::TextColored(kRed, "%s", problem->second.c_str());
    if (ImGui::BeginPopupModal(T("Remove this package?"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text(T("%s: its folder goes to the Recycle Bin. Its settings stay."), sel.Name().c_str());
        ImGui::Spacing();
        if (ImGui::Button(T("Remove"))) {
            a.store.Remove(a, sel.id);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button(T("Cancel"))) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (!sel.impl || a.store.working == sel.id) return;
    DrawPermissions(sel.network, sel.servers, !sel.discord.empty(), sel.programs);
    ImGui::Spacing();
    if (!sel.on) {
        ImGui::TextDisabled(T("Turn it on to change its settings."));
        return;
    }
    std::string error = sel.impl->Error();
    if (!error.empty()) {
        ImGui::TextColored(kRed, "%s", T("This feature stopped because of an error in its script:"));
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted(error.c_str());
        ImGui::PopTextWrapPos();
        if (ImGui::Button(T("Start it again"))) {
            sel.impl->Stop(a);
            sel.impl->Start(a);
        }
    } else {
        ImGui::PushID(sel.id.c_str());
        sel.impl->DrawSettings(a);
        ImGui::PopID();
    }

    // What its script printed: for whoever writes or fixes it
    std::vector<std::string> log = sel.impl->Log();
    if (!log.empty()) {
        ImGui::Spacing();
        char header[128];
        snprintf(header, sizeof(header), "%s###featurelog", Fmt(T("Script log (%d)"), (int)log.size()).c_str());
        if (ImGui::CollapsingHeader(header)) {
            ImGui::BeginChild("featurelog", ImVec2(0, S(160)), ImGuiChildFlags_Borders);
            for (const std::string& line : log) {
                if (line.rfind("ERROR ", 0) == 0) ImGui::TextColored(kRed, "%s", line.c_str() + 6);
                else ImGui::TextUnformatted(line.c_str());
            }
            if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1.0f);
            ImGui::EndChild();
        }
    }
}

static void DrawSettingsData(App& a) {
    PageTitle(T("Data"));
    ImGui::TextDisabled(T("Database: %s"), a.dbPath.c_str());
    if (ImGui::Button(T("Open folder"))) OpenUrl(a.dataDir);
    ImGui::SameLine();
    if (ImGui::Button(T("Export CSV"))) ExportCsv(a);
    ImGui::SameLine();
    if (ImGui::Button(T("Back up notes (JSON)"))) ExportBackup(a);
    ImGui::SameLine();
    if (ImGui::Button(T("Restore backup..."))) ImportBackup(a);

    ImGui::SeparatorText(T("Avatars"));
    static int avatarCount = 0;
    static int64_t avatarBytes = 0;
    static double statsAt = 0;
    if (NowSec() > statsAt) {
        a.db.AvatarStats(avatarCount, avatarBytes);
        statsAt = NowSec() + 5.0;
    }
    ImGui::TextDisabled(T("%d avatars, %.1f MB"), avatarCount, avatarBytes / (1024.0 * 1024.0));
    static const int kDays[] = {30, 90, 180, 365, 0};
    static const char* kDayNames[] = {N_("30 days"), N_("90 days"), N_("180 days"), N_("1 year"), N_("Forever")};
    int sel = 2;
    for (int i = 0; i < IM_ARRAYSIZE(kDays); ++i)
        if (kDays[i] == a.cfg.avatarDays) sel = i;
    ImGui::SetNextItemWidth(S(140));
    if (ComboT(T("Keep avatars of players you haven't seen for"), &sel, kDayNames, IM_ARRAYSIZE(kDayNames))) {
        a.cfg.avatarDays = kDays[sel];
        SaveConfigSoon(a);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(T("Friends and players you marked keep theirs. Removed ones download again when needed."));
}

static void DrawSettingsAbout(App&) {
    PageTitle(T("Left4Tracker"));
    ImGui::TextDisabled(T("Version %s"), TRACKER_VERSION);
    ImGui::TextUnformatted(T("A player tracker for Left 4 Dead 2, with optional tools."));
    ImGui::TextDisabled(T("Free software under the GNU GPL v3, without any warranty. Not affiliated with or endorsed by Valve."));
    ImGui::Spacing();
    if (ImGui::Button("GitHub")) OpenUrl(kRepoUrl);
    ImGui::SameLine();
    ImGui::TextDisabled("%s", kRepoUrl);
}

static void DrawSettings(App& a) {
    ImGui::BeginChild("pages", ImVec2(S(170), 0), ImGuiChildFlags_Borders);
    for (int i = 0; i < PageCount; ++i) {
        if (i == PageCount - 1) ImGui::Separator();
        if (ImGui::Selectable(T(kSettingsPages[i]), a.settingsPage == i)) a.settingsPage = i;
    }
    ImGui::EndChild();
    ImGui::SameLine();
    ImGui::BeginChild("page", ImVec2(0, 0), ImGuiChildFlags_AlwaysUseWindowPadding);
    switch (a.settingsPage) {
        case PageGame: DrawSettingsGame(a); break;
        case PageSteam: DrawSettingsSteam(a); break;
        case PageAppearance: DrawSettingsAppearance(a); break;
        case PageHud: DrawSettingsHud(a); break;
        case PageHotkeys: DrawSettingsHotkeys(a); break;
        case PageFeatures: DrawSettingsFeatures(a); break;
        case PagePlayers: DrawSettingsPlayers(a); break;
        case PageData: DrawSettingsData(a); break;
        default: DrawSettingsAbout(a); break;
    }
    ImGui::EndChild();
}

static void DrawUi(App& a) {
    RefreshData(a);
#ifdef UI_TEST
    // Test builds only: pick a tab / game / player from the environment for screenshots.
    static bool testInit = false;
    if (!testInit) {
        testInit = true;
        char buf[64];
        if (GetEnvironmentVariableA("TRACKER_TEST_TAB", buf, sizeof(buf))) a.switchTab = atoi(buf);
        if (a.switchTab == 5) a.switchFeature = "lobbies";   // 5: the lobbies feature's tab
        if (GetEnvironmentVariableA("TRACKER_TEST_FEATURE", buf, sizeof(buf))) a.switchFeature = buf;
        if (GetEnvironmentVariableA("TRACKER_TEST_HISTORY", buf, sizeof(buf))) a.testHistory = atoi(buf);
        if (GetEnvironmentVariableA("TRACKER_TEST_PAGE", buf, sizeof(buf))) a.settingsPage = atoi(buf);
        if (GetEnvironmentVariableA("TRACKER_TEST_ASK", buf, sizeof(buf))) a.featureAsk = atoi(buf);   // "allow its programs?"
        if (GetEnvironmentVariableA("TRACKER_TEST_GAME", buf, sizeof(buf))) SelectGame(a, _atoi64(buf));
        if (GetEnvironmentVariableA("TRACKER_TEST_PLAYER", buf, sizeof(buf))) Select(a, _strtoui64(buf, nullptr, 10));
        if (GetEnvironmentVariableA("TRACKER_TEST_THEME", buf, sizeof(buf))) {
            a.cfg.theme = buf;
            SetTheme(FindTheme(a.cfg.theme));
            ApplyThemeColors(ImGui::GetStyle());
            UseThemeFont(g_fonts);
        }
    }
#endif

    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const bool video = DrawVideo(a, vp);
    if (video) {   // popups and tooltips keep their own background
        ImVec4 panel = CurrentTheme().panel;
        panel.w *= 0.25f;   // panels lie on each other, so a little goes a long way
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, panel);
    }
    ImGui::SetNextWindowPos(vp->WorkPos);
    ImGui::SetNextWindowSize(vp->WorkSize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus |
                                      ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::PopStyleVar(2);

    DrawTitleBar();

    // While the game is closed a strip at the bottom is kept for Start Game, so it covers nothing
    const float footer = GameRunning(a) ? 0.0f : S(64);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_WindowBg));
    ImGui::BeginChild("body", ImVec2(0, -footer), ImGuiChildFlags_AlwaysUseWindowPadding);
    ImGui::PopStyleColor();

    DrawStatusBar(a);
    ImGui::Separator();

    if (ImGui::BeginTabBar("tabs")) {
        // Leading button: show / hide the player panel on the left
        if (ImGui::TabItemButton(a.cfg.detailOpen ? T("<< Player###detail") : T(">> Player###detail"), ImGuiTabItemFlags_Leading)) {
            a.cfg.detailOpen = !a.cfg.detailOpen;
            SaveConfigSoon(a);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip(T("Show / hide the player panel"));
        std::string lobbyLabel = Fmt(T("Current game (%d)"), (int)a.lobbyRows.size());
        if (int n = ToRate(a)) lobbyLabel += " - " + Fmt(T("%d to rate"), n);
        lobbyLabel += "###lobby";
        bool lobbyTab = ImGui::BeginTabItem(lobbyLabel.c_str());
        if (lobbyTab) ImGui::EndTabItem();
        auto tabFlags = [&](int tab) { return a.switchTab == tab ? ImGuiTabItemFlags_SetSelected : 0; };
        // Games, players and the chat log are pages of History
        if (a.switchTab >= 1 && a.switchTab <= 3) a.historyPage = a.switchTab - 1;
#ifdef UI_TEST
        if (a.testHistory >= 0) a.historyPage = a.testHistory;
#endif
        std::string newBans = a.laterBansNew ? " (" + std::to_string(a.laterBansNew) + ")" : "";
        std::string historyLabel = T("History###history");
        historyLabel.insert(std::min(historyLabel.find("###"), historyLabel.size()), newBans);
        bool historyTab = ImGui::BeginTabItem(historyLabel.c_str(), nullptr,
                                              a.switchTab >= 1 && a.switchTab <= 3 ? ImGuiTabItemFlags_SetSelected : 0);
        if (historyTab) ImGui::EndTabItem();
        // Tabs of the features that are on
        FeatureInfo* featureTab = nullptr;
        for (FeatureInfo& f : a.features) {
            if (!f.on || !f.impl) continue;
            std::string title = f.impl->TabTitle();
            if (title.empty()) {
                if (f.impl->Error().empty()) continue;
                title = f.Name();   // stopped by an error: its tab stays, with the error
            }
            title += "###feature_" + f.id;
            if (ImGui::BeginTabItem(title.c_str(), nullptr, a.switchFeature == f.id ? ImGuiTabItemFlags_SetSelected : 0)) {
                featureTab = &f;
                ImGui::EndTabItem();
            }
        }
        bool settingsTab = ImGui::BeginTabItem(T("Settings###settings"), nullptr, tabFlags(4));
        if (settingsTab) ImGui::EndTabItem();
        ImGui::EndTabBar();
        a.switchTab = 0;
        a.switchFeature.clear();
        a.settingsTabOpen = settingsTab && a.settingsPage == PageHud;   // HUD preview

        if (settingsTab) {
            ImGui::BeginChild("settings");
            DrawSettings(a);
            ImGui::EndChild();
        } else if (featureTab) {
            ImGui::BeginChild(("feature_" + featureTab->id).c_str());
            featureTab->impl->DrawTab(a);
            ImGui::EndChild();
        } else {
            if (historyTab) {
                static const char* kHistoryPages[] = {N_("Games"), N_("Players"), N_("Chat log"), N_("Banned since")};
                ImGui::BeginChild("historypages", ImVec2(S(150), 0), ImGuiChildFlags_Borders);
                for (int i = 0; i < IM_ARRAYSIZE(kHistoryPages); ++i) {
                    std::string label = T(kHistoryPages[i]) + (i == 3 ? newBans : "") + "###page" + std::to_string(i);
                    if (ImGui::Selectable(label.c_str(), a.historyPage == i)) a.historyPage = i;
                }
                ImGui::EndChild();
                ImGui::SameLine();
            }
            if (a.cfg.detailOpen) {
                // Drag its right edge to resize.
                ImGui::BeginChild("detail", ImVec2(S(400), 0), ImGuiChildFlags_Borders | ImGuiChildFlags_ResizeX);
                DrawDetail(a);
                ImGui::EndChild();
                ImGui::SameLine();
            }
            ImGui::BeginChild("list", ImVec2(0, 0));
            if (lobbyTab) {
                DrawCurrentGameHeader(a);
                DrawReview(a);
                float activityH = ImGui::GetContentRegionAvail().y * 0.38f;
                ImGui::BeginChild("lobbytable", ImVec2(0, -activityH));
                DrawLobby(a);
                ImGui::EndChild();
                ImGui::SeparatorText(T("Activity"));
                ImGui::BeginChild("activity");
                DrawActivity(a);
                ImGui::EndChild();
            } else if (a.historyPage == 0) {
                DrawGames(a);
            } else if (a.historyPage == 2) {
                DrawChat(a);
            } else if (a.historyPage == 3) {
                DrawLaterBans(a);
            } else {
                DrawHistory(a);
            }
            ImGui::EndChild();
        }
    }
    ImGui::EndChild();
    if (footer > 0)
        DrawStartGame(a, ImVec2(vp->WorkPos.x, vp->WorkPos.y + vp->WorkSize.y - footer), ImVec2(vp->WorkSize.x, footer));

    // Thin outline so the borderless window stands out over the game
    ImGui::GetForegroundDrawList()->AddRect(vp->WorkPos, ImVec2(vp->WorkPos.x + vp->WorkSize.x, vp->WorkPos.y + vp->WorkSize.y),
                                            ThemeU32(CurrentTheme().border));

    if (!a.toast.empty() && NowSec() < a.toastUntil) {
        ImVec2 size = ImGui::CalcTextSize(a.toast.c_str());
        ImVec2 pos(vp->WorkPos.x + vp->WorkSize.x - size.x - S(30), vp->WorkPos.y + vp->WorkSize.y - footer - size.y - S(30));
        ImDrawList* dl = ImGui::GetForegroundDrawList();
        dl->AddRectFilled(ImVec2(pos.x - S(12), pos.y - S(8)), ImVec2(pos.x + size.x + S(12), pos.y + size.y + S(8)),
                          ThemeU32(CurrentTheme().panel, 0.96f));
        dl->AddText(pos, ThemeU32(CurrentTheme().text), a.toast.c_str());
    }
    ImGui::End();
    if (video) ImGui::PopStyleColor(2);
}

// ---------------------------------------------------------------- Window

static void ShowMainWindow() {
    ShowWindow(g_hwnd, IsIconic(g_hwnd) ? SW_RESTORE : SW_SHOW);
    if (g_app) ApplyWindowOptions(*g_app);
    SetForegroundWindow(g_hwnd);
}

static void ToggleWindow() {
    bool visible = IsWindowVisible(g_hwnd) && !IsIconic(g_hwnd);
    if (visible && GetForegroundWindow() == g_hwnd) {
        ShowWindow(g_hwnd, SW_HIDE);
        if (HWND game = FindWindowW(nullptr, kGameWindow)) SetForegroundWindow(game);
    } else {
        ShowMainWindow();
    }
}

// ---------------------------------------------------------------- Tray icon (always there, even while hidden)

static const UINT WM_TRAY = WM_APP + 1;
static UINT g_taskbarCreated = 0;
enum { kTrayShow = 1, kTrayHud, kTrayExit };

static void AddTrayIcon() {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    if (!nid.hIcon) nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);   // built without assets\icon.ico
    wcscpy_s(nid.szTip, L"Left4Tracker");
    Shell_NotifyIconW(NIM_ADD, &nid);
}

static void RemoveTrayIcon() {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = g_hwnd;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
}

static void ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, kTrayShow, Widen(T("Show window")).c_str());
    if (g_app)
        AppendMenuW(menu, MF_STRING | (g_app->cfg.hudEnabled ? MF_CHECKED : 0), kTrayHud, Widen(T("Mini HUD")).c_str());
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, kTrayExit, Widen(T("Exit")).c_str());
    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);   // so the menu closes when clicking elsewhere
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd == kTrayShow) ShowMainWindow();
    else if (cmd == kTrayHud && g_app) {
        g_app->cfg.hudEnabled = !g_app->cfg.hudEnabled;
        SaveConfigSoon(*g_app);
    } else if (cmd == kTrayExit) PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
}

static LRESULT HitTest(HWND hwnd, LPARAM lParam) {
    POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    ScreenToClient(hwnd, &pt);
    RECT rc;
    GetClientRect(hwnd, &rc);
    if (!IsZoomed(hwnd)) {
        const int b = (int)S(6);
        bool left = pt.x < b, right = pt.x >= rc.right - b, top = pt.y < b, bottom = pt.y >= rc.bottom - b;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
    }
    if (pt.y < g_titleBarHeight && pt.x < g_titleButtonsX) return HTCAPTION;
    return HTCLIENT;
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

static LRESULT WINAPI WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_NCCALCSIZE:
            // Remove the standard frame: the whole window is client area.
            if (wParam == TRUE) {
                if (IsZoomed(hwnd)) {   // a maximized window hangs over the screen edge by its frame size
                    UINT dpi = GetDpiForWindow(hwnd);
                    int fx = GetSystemMetricsForDpi(SM_CXFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                    int fy = GetSystemMetricsForDpi(SM_CYFRAME, dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
                    RECT& r = ((NCCALCSIZE_PARAMS*)lParam)->rgrc[0];
                    r.left += fx;
                    r.right -= fx;
                    r.top += fy;
                    r.bottom -= fy;
                }
                return 0;
            }
            break;
        case WM_NCHITTEST:
            return HitTest(hwnd, lParam);
    }

    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam)) return true;

    switch (msg) {
        case WM_SIZE:
            if (wParam == SIZE_MINIMIZED) return 0;
            g_resizeW = LOWORD(lParam);
            g_resizeH = HIWORD(lParam);
            return 0;
        case WM_GETMINMAXINFO: {
            auto* mm = (MINMAXINFO*)lParam;
            mm->ptMinTrackSize.x = (LONG)S(900);
            mm->ptMinTrackSize.y = (LONG)S(500);
            return 0;
        }
        case WM_HOTKEY:
            if (wParam == kHotkeyId) ToggleWindow();
            if (wParam == kHudHotkeyId && g_app) {
                g_app->cfg.hudEnabled = !g_app->cfg.hudEnabled;
                SaveConfigSoon(*g_app);
            }
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) return 0;
            break;
        case WM_TRAY:
            if (LOWORD(lParam) == WM_LBUTTONUP || LOWORD(lParam) == WM_LBUTTONDBLCLK) ShowMainWindow();
            else if (LOWORD(lParam) == WM_RBUTTONUP) ShowTrayMenu();
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    if (msg == g_taskbarCreated && g_taskbarCreated) {   // Explorer restarted: put the icon back
        AddTrayIcon();
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

#ifdef UI_TEST
#include <wincodec.h>
// Test builds only: writes the current back buffer to a PNG.
static void SaveBackBuffer(const char* path, IDXGISwapChain* chain) {
    ID3D11Texture2D* back = nullptr;
    chain->GetBuffer(0, IID_PPV_ARGS(&back));
    D3D11_TEXTURE2D_DESC d;
    back->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    ID3D11Texture2D* staging = nullptr;
    g_device->CreateTexture2D(&d, nullptr, &staging);
    g_context->CopyResource(staging, back);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(g_context->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        IWICImagingFactory* wic = nullptr;
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
        IWICStream* stream = nullptr;
        IWICBitmapEncoder* enc = nullptr;
        IWICBitmapFrameEncode* frame = nullptr;
        if (wic && SUCCEEDED(wic->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromFilename(Widen(path).c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) &&
            SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) &&
            SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr))) {
            frame->SetSize(d.Width, d.Height);
            // The PNG encoder takes BGRA; the back buffer is RGBA.
            std::vector<BYTE> px((size_t)m.RowPitch * d.Height);
            memcpy(px.data(), m.pData, px.size());
            for (UINT y = 0; y < d.Height; ++y)
                for (UINT x = 0; x < d.Width; ++x) {
                    BYTE* p = &px[(size_t)y * m.RowPitch + x * 4];
                    std::swap(p[0], p[2]);
                    p[3] = 255;
                }
            WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
            frame->SetPixelFormat(&fmt);
            frame->WritePixels(d.Height, m.RowPitch, (UINT)px.size(), px.data());
            frame->Commit();
            enc->Commit();
        }
        if (frame) frame->Release();
        if (enc) enc->Release();
        if (stream) stream->Release();
        if (wic) wic->Release();
        g_context->Unmap(staging, 0);
    }
    staging->Release();
    back->Release();
}
#endif

#ifdef UI_TEST
// Test builds: TRACKER_TEST_BANS="steamid@seconds,..." saves a VAC ban for them that long after the start,
// as if Steam had just answered.
static void TestLateBans(App& a) {
    static const double start = NowSec();
    static std::string done = ",";
    const char* list = getenv("TRACKER_TEST_BANS");
    for (const char* p = list; p && *p;) {
        char* end = nullptr;
        uint64_t sid = strtoull(p, &end, 10);
        if (!end || *end != '@') break;
        double after = strtod(end + 1, &end);
        std::string key = std::to_string(sid) + ",";
        if (NowSec() - start >= after && done.find("," + key) == std::string::npos) {
            ProfileData d;
            d.hasBans = true;
            d.vacBans = 1;
            d.daysSinceBan = 400;
            a.db.SaveProfile(sid, d, NowUnix());
            PlayerInfo check;
            if (a.db.GetPlayer(sid, check)) done += key;   // (not met yet: try again)
        }
        p = *end == ',' ? end + 1 : end;
    }
}
#endif

static void SetupStyle(float scale) {
    ImGuiStyle& s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 0;
    s.ChildRounding = 0;   // square look everywhere
    s.FrameRounding = 0;
    s.GrabRounding = 0;
    s.TabRounding = 0;
    s.PopupRounding = 0;
    s.ScrollbarRounding = 0;
    s.FramePadding = ImVec2(8, 5);
    s.ItemSpacing = ImVec2(8, 6);
    s.CellPadding = ImVec2(6, 3);
    s.WindowPadding = ImVec2(12, 10);
    ApplyThemeColors(s);
    s.ScaleAllSizes(scale);
    s.FontScaleDpi = scale;
}

int main() {
    // One tracker per data folder (two would write the same database).
    std::wstring mutexName = L"L4D2PlayerTracker_" + std::to_wstring(std::hash<std::string>{}(ToLowerAscii(ExeDir())));
    HANDLE mutex = CreateMutexW(nullptr, TRUE, mutexName.c_str());
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (HWND other = FindWindowW(L"L4D2PlayerTracker", nullptr)) {
            ShowWindow(other, SW_SHOW);
            SetForegroundWindow(other);
        }
        return 0;
    }

    auto app = std::make_unique<App>();
    App& a = *app;
    g_app = &a;
    a.dataDir = ExeDir();
    a.cfgPath = a.dataDir + "\\config.ini";
    a.dbPath = a.dataDir + "\\tracker.db";
    if (!LoadConfig(a.cfgPath, a.cfg)) SaveConfig(a.cfgPath, a.cfg);
    LoadEditBuffers(a);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    a.videoPick = (int)(now.QuadPart % kMenuVideos);

    if (!a.db.Open(a.dbPath)) {
        LoadLocales(a.dataDir + "\\locales");
        SetLocale(a.cfg.language);
        MessageBoxW(nullptr, Widen(T("Couldn't open the database (tracker.db).")).c_str(), L"Left4Tracker", MB_ICONERROR);
        return 1;
    }

    ImGui_ImplWin32_EnableDpiAwareness();
    g_scale = ImGui_ImplWin32_GetDpiScaleForMonitor(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY));
#ifdef UI_TEST
    if (const char* s = getenv("TRACKER_TEST_SCALE")) g_scale = (float)atof(s);
#endif

    WNDCLASSEXW wc = {sizeof(wc), CS_CLASSDC, WndProc, 0, 0, GetModuleHandleW(nullptr), nullptr,
                      LoadCursorW(nullptr, IDC_ARROW), nullptr, nullptr, L"L4D2PlayerTracker", nullptr};
    wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    wc.hIconSm = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                   GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);   // built without assets\icon.ico
    RegisterClassExW(&wc);
    // Caption/thick-frame styles keep snapping, minimize animation and the shadow;
    // WM_NCCALCSIZE removes the visible frame.
    DWORD style = WS_POPUP | WS_THICKFRAME | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
    int w = (int)S(1180), h = (int)S(720);
    RECT work;
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Left4Tracker", style,
                             work.left + (work.right - work.left - w) / 2, work.top + (work.bottom - work.top - h) / 2,
                             w, h, nullptr, nullptr, wc.hInstance, nullptr);
    MARGINS shadow = {0, 0, 0, 1};
    DwmExtendFrameIntoClientArea(g_hwnd, &shadow);
    DWM_WINDOW_CORNER_PREFERENCE corners = DWMWCP_DONOTROUND;   // Windows 11 rounds windows by default
    DwmSetWindowAttribute(g_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corners, sizeof(corners));
    SetWindowPos(g_hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);

    if (!CreateDeviceD3D(g_hwnd)) {
        CleanupDeviceD3D();
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 1;
    }
    ShowWindow(g_hwnd, SW_SHOWDEFAULT);
    UpdateWindow(g_hwnd);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    a.localeProblems = LoadLocales(a.dataDir + "\\locales");
    SetLocale(a.cfg.language);
    a.themeProblems = LoadThemes(a.dataDir + "\\themes");   // after the language: its problems are translated
    CleanupPackages(a.dataDir + "\\features");   // what an interrupted install left behind
    a.featureProblems = LoadFeatures(a.dataDir + "\\features", a.features);
#ifdef UI_TEST
    // Test builds: answer "allow its programs?" for one package and turn it on
    {
        char id[64];
        if (GetEnvironmentVariableA("TRACKER_TEST_ALLOW", id, sizeof(id)))
            for (FeatureInfo& f : a.features)
                if (f.id == id) {
                    a.cfg.SetStr(f.id + ".allowed", f.ProgramsHash());
                    a.cfg.SetBool(f.id + ".enabled", true);
                }
    }
#endif
    for (FeatureInfo& f : a.features) ActivateFeature(a, f);
    SetTheme(FindTheme(a.cfg.theme));   // unknown name: the default theme
    SetupStyle(g_scale);
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_device, g_context);
    g_fonts = LoadUiFonts(17.0f);
    UseThemeFont(g_fonts);
    g_logoSize = (int)(S(20) + 0.5f);
    g_logo = LoadIconTexture(g_logoSize);
    ImGuiContext* mainContext = ImGui::GetCurrentContext();

    a.selfId = GetSelfSteamId();
#ifdef UI_TEST
    // Test builds: never the SteamID of whoever runs them
    if (const char* s = getenv("TRACKER_TEST_SELF")) a.selfId = _strtoui64(s, nullptr, 10);
#endif
    a.db.SetSelf(a.selfId);
    a.fetcher.SetBanCheckDays(a.cfg.banCheckDays);
    a.fetcher.Start(&a.db, a.cfg.apiKey, a.selfId);
    // You're a player too: your row is there from the start, with your Steam profile
    if (a.selfId) {
        PlayerInfo me;
        if (a.db.EnsurePlayer(a.selfId, (int64_t)time(nullptr)) || !a.db.GetPlayer(a.selfId, me) ||
            (int64_t)time(nullptr) - me.fetchedAt > 24 * 3600)
            a.fetcher.Enqueue(a.selfId);
    }
    {
        int64_t now = (int64_t)time(nullptr);
        a.db.ImportAvatarFolder(a.dataDir + "\\avatars", now);   // folder of older versions
        if (a.cfg.avatarDays > 0) a.db.PruneAvatars(now - (int64_t)a.cfg.avatarDays * 86400);
    }
    a.avatars.Start(&a.db);
    a.tracker = std::make_unique<Tracker>(a.db, a.fetcher, &a.gameData, a.selfId);
    if (std::vector<int64_t> open = SplitIds(a.cfg.reviewOpen); !open.empty()) {
        GameRow g;
        if (a.db.GetGame(open.back(), g)) a.tracker->ResumeGame(open, g.server, g.campaign, g.end);
    }
    a.hud.Create(g_device, g_context, g_scale);
    // Campaign names come from the game files; the console connection starts once they are read
    // (well under a second), so the first game is already grouped by campaign.
    a.gameDataThread = std::thread([&a, dir = a.cfg.gameDir] {
        try {
            a.gameData.Load(dir);
        } catch (...) {
            // A broken addon file: go on without the game data (it stays not Loaded)
        }
        a.gameDataReady = true;
    });
    ApplyWindowOptions(a);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    AddTrayIcon();

    bool done = false;
    while (!done) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT) done = true;
        }
        if (done) break;
#ifdef UI_TEST
        TestLateBans(a);
#endif

        if (!a.netconStarted && a.gameDataReady) StartNetcon(a);
        RefreshData(a);
        PollKeyCapture(a);
        a.store.Poll(a);
        if (a.saveConfigAt > 0 && NowSec() >= a.saveConfigAt) {
            SaveConfig(a.cfgPath, a.cfg);
            a.saveConfigAt = 0;
        }

        // Main window: skipped while hidden (Insert), minimized or fully covered.
#ifdef UI_TEST
        static char shotPath[MAX_PATH] = {};
        static const bool shotMode = GetEnvironmentVariableA("TRACKER_TEST_SHOT", shotPath, MAX_PATH) > 0;
        static char delayBuf[16] = {};
        static const double shotAt =
            NowSec() + (GetEnvironmentVariableA("TRACKER_TEST_DELAY", delayBuf, sizeof(delayBuf)) ? atof(delayBuf) : 3.0);
        bool mainVisible = shotMode || (IsWindowVisible(g_hwnd) && !IsIconic(g_hwnd) &&
                           !(g_occluded && g_swapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED));
#else
        bool mainVisible = IsWindowVisible(g_hwnd) && !IsIconic(g_hwnd) &&
                           !(g_occluded && g_swapChain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED);
#endif
        UpdateVideo(a, mainVisible);
        if (mainVisible) {
            g_occluded = false;
            if (g_resizeW != 0 && g_resizeH != 0) {
                CleanupRenderTarget();
                g_swapChain->ResizeBuffers(0, g_resizeW, g_resizeH, DXGI_FORMAT_UNKNOWN, 0);
                g_resizeW = g_resizeH = 0;
                CreateRenderTarget();
            }

            a.avatars.Upload(g_device);
            a.pictureBudget = 4;   // map pictures decoded per frame, so a long list doesn't stall

            ImGui::SetCurrentContext(mainContext);
            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            DrawUi(a);
            ImGui::Render();

            const ImVec4& bg = CurrentTheme().bg;
            const float clear[4] = {bg.x, bg.y, bg.z, 1.0f};
            g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
            g_context->ClearRenderTargetView(g_rtv, clear);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
#ifdef UI_TEST
            if (shotMode && NowSec() >= shotAt) {   // hidden window: save the back buffer and quit
                SaveBackBuffer(shotPath, g_swapChain);
                if (const char* path = getenv("TRACKER_TEST_HUDSHOT"))
                    if (IDXGISwapChain* hud = a.hud.TestRender(a.cfg, a.hudFrame)) SaveBackBuffer(path, hud);
                PostQuitMessage(0);
            }
            if (shotMode) { g_swapChain->Present(0, 0); Sleep(15); } else
#endif
            g_occluded = g_swapChain->Present(1, 0) == DXGI_STATUS_OCCLUDED;
        }

        // Mini HUD: paces the loop with vsync when the main window isn't drawing.
        RefreshHudFrame(a);
        bool preview = a.settingsTabOpen && mainVisible && GetForegroundWindow() == g_hwnd;
        bool hudDrawn = a.hud.Update(a.cfg, a.hudFrame, g_hwnd, preview, !mainVisible);

        if (!mainVisible && !hudDrawn) MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
    }

#ifdef UI_TEST
    // Test builds: each package's error and log, for checking scripts without a window
    if (FILE* out = _wfopen(Widen(a.dataDir + "\\feature-log.txt").c_str(), L"w")) {
        for (FeatureInfo& f : a.features) {
            fprintf(out, "[%s] on=%d problem=%s error=%s\n", f.id.c_str(), f.on, f.problem.c_str(),
                    f.impl ? f.impl->Error().c_str() : "");
            if (f.impl)
                for (const std::string& line : f.impl->Log()) fprintf(out, "  %s\n", line.c_str());
        }
        for (const auto& [id, why] : a.store.problems) fprintf(out, "[store] %s: %s\n", id.c_str(), why.c_str());
        fprintf(out, "[store] list=%d %s\n", (int)a.store.list.size(), a.store.listProblem.c_str());
        fclose(out);
    }
#endif
    a.store.Stop();   // a download is cancelled; a half-made folder is cleared at the next start
    for (FeatureInfo& f : a.features)
        if (f.impl) f.impl->Stop(a);
    a.features.clear();   // closes the scripts while the window and ImGui are still there
    if (a.saveConfigAt > 0) SaveConfig(a.cfgPath, a.cfg);
    UnregisterHotKey(g_hwnd, kHotkeyId);
    UnregisterHotKey(g_hwnd, kHudHotkeyId);
    RemoveTrayIcon();
    a.netcon.Stop();
    a.fetcher.Stop();
    a.avatars.Stop();
    if (a.gameDataThread.joinable()) a.gameDataThread.join();
    a.hud.Destroy();
    // A firewall change may still be waiting for Windows' permission prompt. The window (closed), the tray icon
    // and the HUD are gone by now, so waiting here doesn't look like a hang.
    for (std::thread& t : a.firewallThreads) t.join();
    ImGui::SetCurrentContext(mainContext);
    g_app = nullptr;
    app.reset();   // releases avatar textures before the device goes away
    if (g_logo) { g_logo->Release(); g_logo = nullptr; }

    ImGui_ImplDX11_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    CleanupDeviceD3D();
    DestroyWindow(g_hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    ReleaseMutex(mutex);
    CloseHandle(mutex);
    return 0;
}
