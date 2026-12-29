// ETS2 plugin: swaps textures from ZIP-based .scs mods in through D3D11.
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include "minhook/include/MinHook.h"
#include <array>
#include <list>
#include <memory>
#include <set>
#include <sstream>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include "core.h"

using namespace tm_;
extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace {
struct Match { size_t tex; uint32_t level; };
struct Source;
struct Entry_ { std::shared_ptr<Source> source; std::string name; };
std::vector<Entry_> textures;
std::vector<std::string> names;
std::unordered_map<uint64_t, Match> matches;
std::shared_mutex data_lock;
std::mutex log_lock;
std::ofstream logfile;
HANDLE console = INVALID_HANDLE_VALUE;
bool own_console = false;
long calls = 0, seen = 0, empty = 0, swapped = 0;

using CreateTex = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*,
    const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
CreateTex original = nullptr;
long maps = 0, updates = 0, partial = 0, uploads_swapped = 0;
void* target = nullptr;

using MapFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
using UnmapFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using UpdateFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
using Update1Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT, UINT);
using CopyRegionFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT, UINT, ID3D11Resource*, UINT, const D3D11_BOX*);
template <int N> Update1Fn real_update1 = nullptr;
template <int N> CopyRegionFn real_copy = nullptr;
long copies = 0;
// every call, before any filtering: [context kind][function]
long raw[2][6] = {};
enum { MAP, UNMAP, UPDATE, UPDATE1, REGION, RESOURCE };
const char* fn_name[6] = {"Map", "Unmap", "UpdateSubresource", "UpdateSubresource1",
                          "CopySubresourceRegion", "CopyResource"};
// format, usage, bind flags, CPU access, array size, has data -> count
std::map<std::array<UINT, 6>, long> kinds;
std::mutex kinds_lock;
template <int N> void (STDMETHODCALLTYPE* real_resource)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*) = nullptr;
std::once_flag context_once;
void hook_context(ID3D11Device* dev);
void report();
template <int N> MapFn real_map = nullptr;
template <int N> UnmapFn real_unmap = nullptr;
template <int N> UpdateFn real_update = nullptr;
std::map<std::pair<ID3D11Resource*, UINT>, D3D11_MAPPED_SUBRESOURCE> mapped;
std::mutex map_lock;

void log(const std::string& s);
void identify(ID3D11Resource* r, UINT sub, uint32_t fam, uint32_t w, uint32_t h, const void* p, UINT pitch);

void open_console() {
    own_console = AllocConsole() != 0;
    console = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_WRITE,
                          nullptr, OPEN_EXISTING, 0, nullptr);
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleTitleW(L"texmount (closing this window closes the game)");
    // Grey out the close button, because closing the console would kill the game.
    if (own_console)
        DeleteMenu(GetSystemMenu(GetConsoleWindow(), FALSE), SC_CLOSE, MF_BYCOMMAND);
}

void log(const std::string& s) {
    std::lock_guard<std::mutex> g(log_lock);
    logfile << s << std::endl;
    if (console != INVALID_HANDLE_VALUE) {
        std::string line = s + "\r\n";
        DWORD n;
        WriteConsoleA(console, line.data(), DWORD(line.size()), &n, nullptr);
    }
}

HRESULT STDMETHODCALLTYPE hooked(ID3D11Device* dev, const D3D11_TEXTURE2D_DESC* desc,
    const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) {
    if (InterlockedIncrement(&calls) == 1) log("hook is receiving textures");
    std::call_once(context_once, hook_context, dev);
    if (desc) {
        std::lock_guard<std::mutex> g(kinds_lock);
        kinds[{UINT(desc->Format), UINT(desc->Usage), desc->BindFlags, desc->CPUAccessFlags,
               desc->ArraySize, init ? 1u : 0u}]++;
    }
    if (calls % 500 == 0) report();
    if (desc && out && desc->ArraySize == 1 && desc->SampleDesc.Count == 1) {
        uint32_t fam = family(desc->Format);
        if (fam && !init) InterlockedIncrement(&empty);
        if (fam && init && init->pSysMem && desc->Width >= 64 && desc->Height >= 64) {
            InterlockedIncrement(&seen);
            HRESULT hr = original(dev, desc, init, out);
            if (SUCCEEDED(hr) && *out) identify(*out, 0, fam, desc->Width, desc->Height, init->pSysMem, init->SysMemPitch);
            return hr;
        }
    }
    return original(dev, desc, init, out);
}

// Size and format family of one mip of a 2D texture; false if not of interest.
bool describe(ID3D11Resource* r, UINT sub, uint32_t& fam, uint32_t& w, uint32_t& h) {
    D3D11_RESOURCE_DIMENSION dim;
    r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return false;
    D3D11_TEXTURE2D_DESC d;
    static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
    uint32_t mip = sub % d.MipLevels;
    fam = family(d.Format);
    w = std::max(1u, d.Width >> mip);
    h = std::max(1u, d.Height >> mip);
    return fam && w >= 64 && h >= 64;
}

// The replacement view is attached to the game's texture as private data,
// so it lives and dies with that texture.
const GUID swap_id = {0x5a0c1e77, 0x2b41, 0x4c0e, {0x9d, 0x13, 0x71, 0x6d, 0x6d, 0x6f, 0x75, 0x6e}};
std::map<std::pair<size_t, bool>, ID3D11ShaderResourceView*> views;
std::mutex view_lock;
bool pink = false;  // set when texmount\pink.txt exists

bool load_mod_texture(const Entry_& e, Dds& out);

// Builds (once) the mod's texture at its own size and format.
ID3D11ShaderResourceView* view_for(ID3D11Device* dev, size_t index, bool srgb) {
    std::lock_guard<std::mutex> g(view_lock);
    auto found = views.find({index, srgb});
    if (found != views.end()) return found->second;
    Dds t;
    if (!load_mod_texture(textures[index], t)) {
        log("cannot use the mod's version of " + textures[index].name);
        return views[{index, srgb}] = nullptr;
    }
    UINT fmt = t.fam;
    if (is_bc(t.fam)) fmt = t.fam + 1 + (srgb && (t.fam <= 76 || t.fam == 97) ? 1 : 0);
    else if (t.fam == 27) fmt = srgb ? 29 : 28;
    else fmt = t.fam == 90 ? (srgb ? 91 : 87) : (srgb ? 93 : 88);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = t.mips[0].w; d.Height = t.mips[0].h;
    d.MipLevels = UINT(t.mips.size()); d.ArraySize = 1;
    d.Format = DXGI_FORMAT(fmt); d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_IMMUTABLE; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<D3D11_SUBRESOURCE_DATA> data;
    for (const Mip& m : t.mips) data.push_back({t.data.data() + m.offset, m.pitch, 0});
    static const uint32_t magenta = 0xffff00ff;  // one opaque pink pixel
    if (pink) {
        d.Width = d.Height = d.MipLevels = 1;
        d.Format = DXGI_FORMAT(28);
        data.assign(1, {&magenta, 4, 0});
    }
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* view = nullptr;
    if (SUCCEEDED(original(dev, &d, data.data(), &tex))) {
        dev->CreateShaderResourceView(tex, nullptr, &view);
        tex->Release();
    }
    if (!view) log("could not create a " + std::to_string(d.Width) + "x" + std::to_string(d.Height) +
                   " replacement, format " + std::to_string(fmt));
    views[{index, srgb}] = view;
    return view;
}

// Called with the pixels the game uploads. The upload itself is left alone.
void identify(ID3D11Resource* r, UINT sub, uint32_t fam, uint32_t w, uint32_t h, const void* p, UINT pitch) {
    std::shared_lock<std::shared_mutex> g(data_lock);
    auto it = matches.find(fingerprint(fam, w, h, static_cast<const uint8_t*>(p), pitch));
    if (it == matches.end()) {
        // A reused texture that got new content must lose its old replacement.
        if (sub == 0) r->SetPrivateDataInterface(swap_id, nullptr);
        return;
    }
    D3D11_TEXTURE2D_DESC d;
    static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
    if (d.ArraySize != 1) return;
    UINT f = d.Format;
    bool srgb = f == 29 || f == 72 || f == 75 || f == 78 || f == 91 || f == 93 || f == 99;
    ID3D11Device* dev = nullptr;
    r->GetDevice(&dev);
    if (ID3D11ShaderResourceView* view = view_for(dev, it->second.tex, srgb)) {
        r->SetPrivateDataInterface(swap_id, view);
        if (InterlockedIncrement(&uploads_swapped) <= 50)
            log("recognised " + names[it->second.tex]);
    }
    dev->Release();
}

template <int N> void (STDMETHODCALLTYPE* real_bind)(ID3D11DeviceContext*, UINT, UINT, ID3D11ShaderResourceView* const*) = nullptr;

// Draw time: hand the shader the mod's view in place of the recognised original.
template <int N>
void STDMETHODCALLTYPE hooked_bind(ID3D11DeviceContext* c, UINT start, UINT count, ID3D11ShaderResourceView* const* in) {
    if (!in || count > 128) { real_bind<N>(c, start, count, in); return; }
    ID3D11ShaderResourceView* out[128];
    ID3D11ShaderResourceView* held[128];
    UINT n = 0;
    for (UINT i = 0; i < count; i++) {
        out[i] = in[i];
        if (!in[i]) continue;
        ID3D11Resource* res = nullptr;
        in[i]->GetResource(&res);
        ID3D11ShaderResourceView* view = nullptr;
        UINT size = sizeof(view);
        if (SUCCEEDED(res->GetPrivateData(swap_id, &size, &view)) && view) {
            out[i] = held[n++] = view;
            InterlockedIncrement(&swapped);
        }
        res->Release();
    }
    real_bind<N>(c, start, count, out);
    while (n) held[--n]->Release();
}

template <int N>
void STDMETHODCALLTYPE hooked_update(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub,
    const D3D11_BOX* box, const void* data, UINT pitch, UINT depth) {
    InterlockedIncrement(&raw[N][UPDATE]);
    uint32_t fam, w, h;
    if (r && data && describe(r, sub, fam, w, h)) {
        InterlockedIncrement(&updates);
        if (box && (box->left || box->top || box->right < w || box->bottom < h)) {
            InterlockedIncrement(&partial);
        } else {
            identify(r, sub, fam, w, h, data, pitch);
        }
    }
    real_update<N>(c, r, sub, box, data, pitch, depth);
}

template <int N>
HRESULT STDMETHODCALLTYPE hooked_map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub,
    D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* out) {
    InterlockedIncrement(&raw[N][MAP]);
    HRESULT hr = real_map<N>(c, r, sub, type, flags, out);
    uint32_t fam, w, h;
    if (SUCCEEDED(hr) && out && out->pData && type != D3D11_MAP_READ && describe(r, sub, fam, w, h)) {
        InterlockedIncrement(&maps);
        std::lock_guard<std::mutex> g(map_lock);
        mapped[{r, sub}] = *out;
    }
    return hr;
}

// The game has finished writing by now, so check and overwrite before unmapping.
template <int N>
void STDMETHODCALLTYPE hooked_unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    InterlockedIncrement(&raw[N][UNMAP]);
    D3D11_MAPPED_SUBRESOURCE where{};
    {
        std::lock_guard<std::mutex> g(map_lock);
        auto it = mapped.find({r, sub});
        if (it != mapped.end()) { where = it->second; mapped.erase(it); }
    }
    uint32_t fam, w, h;
    if (where.pData && describe(r, sub, fam, w, h)) identify(r, sub, fam, w, h, where.pData, where.RowPitch);
    real_unmap<N>(c, r, sub);
}

template <class F> bool hook(void* at, F detour, F* real) {
    return MH_CreateHook(at, reinterpret_cast<void*>(detour), reinterpret_cast<void**>(real)) == MH_OK &&
           MH_EnableHook(at) == MH_OK;
}

template <int N>
void STDMETHODCALLTYPE hooked_update1(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub,
    const D3D11_BOX* box, const void* data, UINT pitch, UINT depth, UINT flags) {
    InterlockedIncrement(&raw[N][UPDATE1]);
    uint32_t fam, w, h;
    if (r && data && describe(r, sub, fam, w, h)) {
        InterlockedIncrement(&updates);
        // A box that covers the whole mip is the same as no box.
        bool whole = !box || (!box->left && !box->top && box->right >= w && box->bottom >= h);
        if (!whole && InterlockedIncrement(&partial) <= 20)
            log("partial upload: box " + std::to_string(box->left) + "," + std::to_string(box->top) + "-" +
                std::to_string(box->right) + "," + std::to_string(box->bottom) + " of " +
                std::to_string(w) + "x" + std::to_string(h));
        if (whole) identify(r, sub, fam, w, h, data, pitch);
    }
    real_update1<N>(c, r, sub, box, data, pitch, depth, flags);
}

// Counted only, to show whether textures arrive by copying.
template <int N>
void STDMETHODCALLTYPE hooked_copy(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dsub,
    UINT x, UINT y, UINT z, ID3D11Resource* src, UINT ssub, const D3D11_BOX* box) {
    InterlockedIncrement(&raw[N][REGION]);
    uint32_t fam, w, h;
    if (dst && describe(dst, dsub, fam, w, h)) InterlockedIncrement(&copies);
    real_copy<N>(c, dst, dsub, x, y, z, src, ssub, box);
}

template <int N>
void STDMETHODCALLTYPE hooked_resource(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) {
    InterlockedIncrement(&raw[N][RESOURCE]);
    real_resource<N>(c, dst, src);
}

void report() {
    for (int n = 0; n < 2; n++) {
        std::string line = n ? "deferred:" : "immediate:";
        for (int i = 0; i < 6; i++) line += std::string(" ") + fn_name[i] + "=" + std::to_string(raw[n][i]);
        log(line);
    }
}

// Hooks one context, skipping functions that 'other' shares and that are already hooked.
template <int N> void hook_one(ID3D11DeviceContext* ctx, ID3D11DeviceContext* other) {
    static const GUID iid1 = {0xbb2c6faa, 0xb5fb, 0x4082, {0x8e, 0x6b, 0x38, 0x8b, 0x8c, 0xfa, 0x90, 0xe1}};
    auto attach = [&](ID3D11DeviceContext* c, ID3D11DeviceContext* o, int slot, auto detour, auto* real) {
        void* at = (*reinterpret_cast<void***>(c))[slot];
        std::string what = std::string(N ? "deferred" : "immediate") + " slot " + std::to_string(slot);
        if (o && at == (*reinterpret_cast<void***>(o))[slot]) log(what + ": shared with immediate");
        else log(what + (hook(at, detour, real) ? ": hooked" : ": HOOK FAILED"));
    };
    attach(ctx, other, 8, hooked_bind<N>, &real_bind<N>);
    attach(ctx, other, 14, hooked_map<N>, &real_map<N>);
    attach(ctx, other, 15, hooked_unmap<N>, &real_unmap<N>);
    attach(ctx, other, 46, hooked_copy<N>, &real_copy<N>);
    attach(ctx, other, 47, hooked_resource<N>, &real_resource<N>);
    attach(ctx, other, 48, hooked_update<N>, &real_update<N>);
    ID3D11DeviceContext *c1 = nullptr, *o1 = nullptr;
    if (other) other->QueryInterface(iid1, reinterpret_cast<void**>(&o1));
    if (SUCCEEDED(ctx->QueryInterface(iid1, reinterpret_cast<void**>(&c1)))) {
        attach(c1, o1, 116, hooked_update1<N>, &real_update1<N>);
        c1->Release();
    }
    if (o1) o1->Release();
}

void hook_context(ID3D11Device* dev) {
    log("device flags: " + std::to_string(dev->GetCreationFlags()) +
        ", feature level: " + std::to_string(dev->GetFeatureLevel()));
    ID3D11DeviceContext *now = nullptr, *later = nullptr;
    dev->GetImmediateContext(&now);
    hook_one<0>(now, nullptr);
    if (SUCCEEDED(dev->CreateDeferredContext(0, &later))) {
        hook_one<1>(later, now);
        later->Release();
    } else log("could not create a deferred context");
    now->Release();
}

Bytes read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

// Runs extractor.exe (github.com/sk-zk/Extractor) to pull the originals that
// the listed mods replace out of the game's own archives.
bool run(std::wstring cmd) {
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, nullptr, &si, &pi)) {
        log("could not start extractor.exe"); return false;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1; GetExitCodeProcess(pi.hProcess, &code);
    if (code) log("extractor.exe exit code " + std::to_string(code));
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    return code == 0;
}

// Game paths are plain ASCII; other names (often not valid UTF-8) are skipped.
bool ascii(const std::string& s) {
    for (unsigned char c : s) if (c > 127) return false;
    return true;
}

// Originals are requested with want() and extracted together by fetch().
// What has been asked for once is remembered, including files that don't exist.
std::set<std::string> wanted_files, tried_files;

void load_tried(const fs::path& dir) {
    tried_files.clear();
    std::ifstream f(dir / "originals" / "tried.txt");
    for (std::string line; std::getline(f, line);) tried_files.insert(line);
}

void want(const fs::path& dir, const std::string& name) {  // e.g. "def/x/y.sui"
    if (!tried_files.count(name) && !fs::exists(dir / "originals" / fs::u8path(name)))
        wanted_files.insert(name);
}

void fetch(const fs::path& dir) {
    fs::path exe = dir / "extractor.exe";
    fs::path game = dir.parent_path().parent_path().parent_path().parent_path();
    if (wanted_files.empty() || !fs::exists(exe)) { wanted_files.clear(); return; }
    log("extracting " + std::to_string(wanted_files.size()) + " files from the game");
    fs::create_directories(dir / "originals");
    std::wstring list;
    std::vector<std::string> batch;
    auto go = [&] {
        if (batch.empty()) return;
        if (run(L"\"" + exe.wstring() + L"\" \"" + game.wstring() + L"\" --all --skip-existing \"--dest=" +
                (dir / "originals").wstring() + L"\" \"--partial=" + list + L"\"")) {
            std::ofstream f(dir / "originals" / "tried.txt", std::ios::app);
            for (auto& n : batch) { f << n << "\n"; tried_files.insert(n); }
        }
        list.clear(); batch.clear();
    };
    for (const std::string& name : wanted_files) {
        if (!list.empty()) list += L",";
        list += L"/" + fs::u8path(name).generic_wstring();
        batch.push_back(name);
        if (list.size() > 20000) go();  // Windows command line limit
    }
    go();
    wanted_files.clear();
}

// A mod's files: read straight from a ZIP, or from an unpacked copy of a
// HashFS archive in texmount\cache.
struct Source {
    std::unique_ptr<Zip> zip;
    fs::path folder;
    std::vector<std::string> names;

    Source(const fs::path& dir, const fs::path& mod) {
        char magic[4] = {};
        std::ifstream(mod, std::ios::binary).read(magic, 4);
        if (std::memcmp(magic, "SCS#", 4) != 0) {
            zip = std::make_unique<Zip>(mod);
            for (auto& item : zip->files) names.push_back(item.first);
            return;
        }
        // The size is part of the name, so an updated mod is unpacked again.
        folder = dir / "cache" / (mod.stem().wstring() + L"_" + std::to_wstring(fs::file_size(mod)));
        fs::path done = folder / "complete.flag";
        if (!fs::exists(done)) {
            fs::path exe = dir / "extractor.exe";
            if (!fs::exists(exe)) throw std::runtime_error("hashed mod: extractor.exe is needed");
            log("unpacking a hashed mod, this can take a while");
            fs::create_directories(folder);
            if (!run(L"\"" + exe.wstring() + L"\" \"" + mod.wstring() + L"\" --deep \"--dest=" +
                     folder.wstring() + L"\""))
                throw std::runtime_error("could not unpack the hashed mod");
            std::ofstream(done) << "ok";
        }
        for (auto& e : fs::recursive_directory_iterator(folder))
            if (e.is_regular_file()) names.push_back(e.path().lexically_relative(folder).generic_u8string());
    }

    Bytes read(const std::string& name) {
        if (zip) return zip->read(zip->files.at(name));
        std::ifstream f(folder / fs::u8path(name), std::ios::binary);
        return Bytes(std::istreambuf_iterator<char>(f), {});
    }
};

bool load_mod_texture(const Entry_& e, Dds& out) {
    try { return parse_dds(e.source->read(e.name), out); }
    catch (const std::exception& x) { log(e.name + ": " + x.what()); return false; }
}

void extract_originals(const fs::path& dir) {
    std::ifstream list(dir / "mods.txt");
    std::string line;
    while (std::getline(list, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        try {
            Source source(dir, fs::u8path(line));
            for (const std::string& name : source.names) {
                if (!ascii(name) || name.find_first_of("\",") != std::string::npos ||
                    name.find("..") != std::string::npos) continue;
                fs::path rel = fs::u8path(name);
                if (rel.extension() != ".dds" || rel.is_absolute() || fs::exists(dir / "originals" / rel)) continue;
                std::string base = rel.replace_extension().generic_u8string();
                want(dir, base + ".tobj");
                want(dir, base + ".dds");
            }
        } catch (const std::exception& e) { log(line + ": " + e.what()); }
    }
    fetch(dir);
}

void load(const fs::path& dir) {
    std::ifstream list(dir / "mods.txt");
    std::map<std::string, bool> taken;
    std::string line;
    while (std::getline(list, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        try {
            auto source = std::make_shared<Source>(dir, fs::u8path(line));
            size_t used = 0, unmatched = 0;
            for (const std::string& name : source->names) {
                if (!ascii(name)) { log("skipped a file with a non-ASCII name"); continue; }
                fs::path rel = fs::u8path(name);
                if (rel.extension() != ".dds" || taken.count(name)) continue;
                if (rel.is_absolute() || name.find("..") != std::string::npos) continue;
                Dds orig;
                if (!parse_dds(read_file(dir / "originals" / rel), orig)) {
                    if (unmatched++ < 5)
                        log((fs::exists(dir / "originals" / rel) ? "unreadable original: " : "no original: ") + name);
                    continue;
                }
                size_t index = textures.size();
                for (uint32_t i = 0; i < orig.mips.size(); i++) {
                    const Mip& m = orig.mips[i];
                    if (m.w < 64 || m.h < 64) break;
                    matches.emplace(fingerprint(orig.fam, m.w, m.h, orig.data.data() + m.offset, m.pitch),
                                    Match{index, i});
                }
                textures.push_back({source, name});
                names.push_back(name);
                taken[name] = true; used++;
            }
            log(line + ": " + std::to_string(used) + " textures ready, " +
                std::to_string(unmatched) + " without a usable original");
        } catch (const std::exception& e) { log(line + ": " + e.what()); }
    }
}

#include "sounds.h"

bool install() {
    ID3D11Device* dev = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, &dev, nullptr, nullptr))) return false;
    target = (*reinterpret_cast<void***>(dev))[5];  // ID3D11Device::CreateTexture2D
    // Patch the function's code, so every device using it is caught.
    bool ok = MH_Initialize() == MH_OK &&
        MH_CreateHook(target, reinterpret_cast<void*>(&hooked),
                      reinterpret_cast<void**>(&original)) == MH_OK &&
        MH_EnableHook(target) == MH_OK;
    dev->Release();
    return ok;
}
}

// Exports expected by the game; no SDK headers needed for this much.
extern "C" int scs_telemetry_init(unsigned, const void*) {
    try {
        wchar_t buf[MAX_PATH];
        GetModuleFileNameW(reinterpret_cast<HMODULE>(&__ImageBase), buf, MAX_PATH);
        fs::path dir = fs::path(buf).parent_path() / "texmount";
        std::unique_lock<std::shared_mutex> g(data_lock);
        logfile.open(dir / "texmount.log");
        open_console();
        pink = fs::exists(dir / "pink.txt");
        if (pink) log("PINK TEST: recognised textures are drawn solid pink");
        load_tried(dir);
        extract_originals(dir);
        load(dir);
        log(install() ? "hook installed" : "hook failed");
        sounds_init(dir);
        return 0;  // SCS_RESULT_ok
    } catch (...) { return -1; }
}

extern "C" void scs_telemetry_shutdown() {
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    report();
    for (auto& k : kinds)
        log("textures: format=" + std::to_string(k.first[0]) + " usage=" + std::to_string(k.first[1]) +
            " bind=" + std::to_string(k.first[2]) + " cpu=" + std::to_string(k.first[3]) +
            " array=" + std::to_string(k.first[4]) + " data=" + std::to_string(k.first[5]) +
            " count=" + std::to_string(k.second));
    std::unique_lock<std::shared_mutex> g(data_lock);
    log("calls: " + std::to_string(calls) + ", with data: " + std::to_string(seen) + ", created empty: " + std::to_string(empty) +
        ", binds swapped: " + std::to_string(swapped));
    log("maps: " + std::to_string(maps) + ", updates: " + std::to_string(updates) +
        ", partial updates: " + std::to_string(partial) +
        ", textures recognised: " + std::to_string(uploads_swapped) +
        ", copies: " + std::to_string(copies));
    for (auto& v : views) if (v.second) v.second->Release();
    views.clear(); sounds.clear(); redirects.clear(); loaded.clear(); matches.clear(); textures.clear(); names.clear(); logfile.close();
    if (console != INVALID_HANDLE_VALUE) CloseHandle(console);
    console = INVALID_HANDLE_VALUE;
    if (own_console) FreeConsole();
}
