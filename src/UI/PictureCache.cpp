#include "PictureCache.hpp"

#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>

#include <imgui.h>

#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "Core/GameInfo.hpp"
#include "Core/Hooks.hpp"
#include "Core/Log.hpp"

namespace ME3Coop {
namespace PictureCache {

namespace {
// WIC's ids, spelled out (MinGW's wincodec.h declares them without definitions)
const GUID kClsidWicFactory = { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } };
const GUID kIidWicFactory = { 0xec5ec8a9, 0xc395, 0x4314, { 0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70 } };
const GUID kFormatRgba32 = { 0xf5c7ad2d, 0x6a8d, 0x43dd, { 0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9 } };   // GUID_WICPixelFormat32bppRGBA
constexpr int kLoadsPerFrame = 3;
constexpr int kMissLogs = 20;

struct Picture {
    std::wstring file;
    int w = 0, h = 0;
    ID3D11ShaderResourceView* srv = nullptr;
    bool tried = false;
};

std::mutex g_mu;                                   // Release may come from another thread
bool g_read = false;
std::string g_status = "not read yet";
std::unordered_map<std::string, Picture> g_pics;   // lower-case path -> picture
int g_missLogs = 0;
int g_frameLoads = 0;
unsigned long long g_frame = 0;
IWICImagingFactory* g_wic = nullptr;

void HereMarker() {}

std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string Narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s += static_cast<char>(c < 128 ? c : '?');
    return s;
}

void ReadIndex() {
    g_read = true;
    const std::wstring dir = Folder();
    FILE* in = _wfopen((dir + L"\\index.txt").c_str(), L"rb");   // MinGW's ifstream takes no wide path
    if (!in) {
        g_status = "no cache yet (the button below makes it)";
        Log("PictureCache: no picture cache at " + Narrow(dir) + " (the squad menu draws tiles; Settings -> HUD and interface -> Build the picture cache)");
        return;
    }
    char buf[1024];
    while (fgets(buf, sizeof(buf), in)) {
        std::string line(buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        std::istringstream f(line);
        std::string path, file, w, h;
        if (!std::getline(f, path, '\t') || !std::getline(f, file, '\t') || !std::getline(f, w, '\t') || !std::getline(f, h, '\t')) continue;
        if (file.find("..") != std::string::npos || file.find_first_of("\\/:") != std::string::npos) continue;   // a plain name in the folder
        Picture p;
        p.file = dir + L"\\" + std::wstring(file.begin(), file.end());
        p.w = atoi(w.c_str());
        p.h = atoi(h.c_str());
        g_pics[Lower(path)] = p;
    }
    fclose(in);
    g_status = std::to_string(g_pics.size()) + " pictures";
    Log("PictureCache: " + std::to_string(g_pics.size()) + " pictures listed in " + Narrow(dir) + "\\index.txt");
}

bool Decode(Picture& p, std::string& why) {
    if (!g_wic) {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);   // RPC_E_CHANGED_MODE: the thread has COM already
        (void)co;
        if (FAILED(CoCreateInstance(kClsidWicFactory, nullptr, CLSCTX_INPROC_SERVER, kIidWicFactory, reinterpret_cast<void**>(&g_wic))) || !g_wic) {
            why = "WIC isn't available";
            return false;
        }
    }
    ID3D11Device* dev = Hooks::Device();
    if (!dev) { why = "no D3D11 device yet"; return false; }
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    bool ok = false;
    UINT w = 0, h = 0;
    std::vector<uint8_t> px;
    if (FAILED(g_wic->CreateDecoderFromFilename(p.file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec))) why = "can't open the file";
    else if (FAILED(dec->GetFrame(0, &frame))) why = "no image in it";
    else if (FAILED(g_wic->CreateFormatConverter(&conv)) ||
             FAILED(conv->Initialize(frame, kFormatRgba32, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) why = "can't convert it";
    else if (FAILED(conv->GetSize(&w, &h)) || w == 0 || h == 0 || w > 4096 || h > 4096) why = "bad size";
    else {
        px.resize(static_cast<size_t>(w) * h * 4);
        if (FAILED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(px.size()), px.data()))) why = "can't read its pixels";
        else ok = true;
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    if (!ok) return false;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{ px.data(), w * 4, 0 };
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(dev->CreateTexture2D(&td, &sd, &tex)) || !tex) { why = "CreateTexture2D failed"; return false; }
    const HRESULT hr = dev->CreateShaderResourceView(tex, nullptr, &p.srv);
    tex->Release();   // the view keeps it
    if (FAILED(hr) || !p.srv) { p.srv = nullptr; why = "CreateShaderResourceView failed"; return false; }
    p.w = static_cast<int>(w);
    p.h = static_cast<int>(h);
    return true;
}
std::wstring AsiFolder() {
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&HereMarker), &self);
    wchar_t path[MAX_PATH] = {0};
    GetModuleFileNameW(self, path, MAX_PATH);
    std::wstring p(path);
    const size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring(L".") : p.substr(0, slash);
}
} // namespace

std::wstring Folder() { return AsiFolder() + L"\\" + GameInfo::kModNameW + L"_cache"; }

bool StartTool(std::string& message) {
    const std::wstring tool = std::wstring(GameInfo::kModNameW) + L"_TextureCache";
    // Tier 2 rename: picture tool 2.1.0 is ExtranetCoop_TextureCache.exe in every game; older tools are <Mod>_TextureCache.exe
    std::wstring exe = AsiFolder() + L"\\" + tool + L"\\ExtranetCoop_TextureCache.exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) exe = AsiFolder() + L"\\" + tool + L"\\" + tool + L".exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        message = "The picture cache tool isn't installed: copy the zip's ASI\\" + Narrow(tool) + " folder next to the ASI (INSTALL.txt).";
        Log("PictureCache: " + Narrow(exe) + " not found");
        return false;
    }
    wchar_t game[MAX_PATH] = {0};                  // <ME3>\Binaries\Win64\MassEffect3.exe -> <ME3>
    GetModuleFileNameW(nullptr, game, MAX_PATH);
    std::wstring me3(game);
    for (int up = 0; up < 3; ++up) { const size_t s = me3.find_last_of(L"\\/"); if (s != std::wstring::npos) me3.resize(s); }
    std::wstring cmd = L"\"" + exe + L"\" --wait --game \"" + me3 + L"\" --out \"" + Folder() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, nullptr, &si, &pi)) {
        const DWORD err = GetLastError();
        message = "Couldn't start the picture cache tool (error " + std::to_string(err) + ").";
        Log("PictureCache: starting " + Narrow(cmd) + " FAILED (" + std::to_string(err) + ")");
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    message = "The picture cache tool is waiting in its own window: quit the game, let it finish (about two minutes), then start the game again.";
    Log("PictureCache: started " + Narrow(cmd));
    return true;
}

unsigned long long Find(const std::string& path, int& w, int& h, bool quiet) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_read) ReadIndex();
    if (path.empty() || g_pics.empty()) return 0;
    auto it = g_pics.find(Lower(path));
    if (it == g_pics.end()) {
        if (!quiet && g_missLogs < kMissLogs) { ++g_missLogs; Log("PictureCache: no picture for " + path + " in the cache (a tile instead)"); }
        g_pics[Lower(path)].tried = true;   // remember the miss (no file: never loads)
        return 0;
    }
    Picture& p = it->second;
    if (!p.srv && !p.tried) {
        const unsigned long long frame = static_cast<unsigned long long>(ImGui::GetFrameCount());
        if (frame != g_frame) { g_frame = frame; g_frameLoads = 0; }
        if (g_frameLoads >= kLoadsPerFrame) return 0;   // next frame
        ++g_frameLoads;
        p.tried = true;
        std::string why;
        if (Decode(p, why)) Log("PictureCache: " + path + " loaded (" + std::to_string(p.w) + "x" + std::to_string(p.h) + ")");
        else Log("PictureCache: " + path + " from " + Narrow(p.file) + " FAILED (" + why + "); a tile instead");
    }
    if (!p.srv) return 0;
    w = p.w;
    h = p.h;
    return reinterpret_cast<unsigned long long>(p.srv);
}

std::string Status() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_read) ReadIndex();
    return g_status;
}

void Release() {
    std::lock_guard<std::mutex> lk(g_mu);
    for (auto& [k, p] : g_pics) if (p.srv) { p.srv->Release(); p.srv = nullptr; }
    g_pics.clear();
    g_read = false;
    g_missLogs = 0;
}

} // namespace PictureCache
} // namespace ME3Coop
