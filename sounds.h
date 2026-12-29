// Swaps FMOD .bank files that the game loads from memory.
// Included by texmount.cpp; uses its log(), run(), hook() and Source.
struct Sound { std::shared_ptr<Source> source; std::string name; };
std::map<std::pair<size_t, uint64_t>, Sound> sounds;  // original (size, hash) -> mod file
std::list<Bytes> kept;  // FMOD may keep pointing at these, so they are never moved
std::mutex sound_lock;

uint64_t hash_bytes(const void* p, size_t n) {
    uint64_t x = 14695981039346656037ull;
    for (const uint8_t* b = static_cast<const uint8_t*>(p); n--; b++) x = (x ^ *b) * 1099511628211ull;
    return x;
}

using LoadMemory = int (*)(void*, const char*, int, int, unsigned, void**);
using LoadFile = int (*)(void*, const char*, unsigned, void**);
template <int N> LoadMemory real_memory = nullptr;
template <int N> LoadFile real_file = nullptr;

template <int N>
int hooked_memory(void* sys, const char* data, int length, int mode, unsigned flags, void** bank) {
    std::string what = "bank from memory, " + std::to_string(length) + " bytes, mode " + std::to_string(mode);
    if (data && length > 0) {
        std::lock_guard<std::mutex> g(sound_lock);
        auto it = sounds.find({size_t(length), hash_bytes(data, length)});
        if (it != sounds.end()) {
            try {
                Bytes mod = it->second.source->read(it->second.name);
                if (!mod.empty()) {
                    // mode 1 (LOAD_MEMORY_POINT) needs a 32-byte aligned buffer that stays alive
                    kept.emplace_back(mod.size() + 32);
                    uint8_t* at = kept.back().data();
                    at += (32 - reinterpret_cast<uintptr_t>(at) % 32) % 32;
                    std::memcpy(at, mod.data(), mod.size());
                    int result = real_memory<N>(sys, reinterpret_cast<char*>(at), int(mod.size()), mode, flags, bank);
                    log(what + ": replaced with " + it->second.name + ", FMOD result " + std::to_string(result));
                    if (mode == 0) kept.pop_back();  // FMOD made its own copy
                    if (result == 0) return 0;
                }
            } catch (const std::exception& e) { log(it->second.name + ": " + e.what()); }
        }
    }
    log(what + ": original");
    return real_memory<N>(sys, data, length, mode, flags, bank);
}

// Logged only, to show whether the game loads banks this way.
template <int N>
int hooked_file(void* sys, const char* path, unsigned flags, void** bank) {
    log(std::string("bank from file: ") + (path ? path : "?"));
    return real_file<N>(sys, path, flags, bank);
}

// Hooks every export whose name contains the text (C and C++ versions).
template <class F>
void hook_exports(HMODULE module, const char* text, F first, F* real1, F second, F* real2) {
    auto base = reinterpret_cast<const uint8_t*>(module);
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    auto exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    auto names_at = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    int found = 0;
    for (DWORD i = 0; i < exports->NumberOfNames && found < 2; i++) {
        const char* name = reinterpret_cast<const char*>(base + names_at[i]);
        if (!std::strstr(name, text)) continue;
        void* at = reinterpret_cast<void*>(GetProcAddress(module, name));
        bool ok = found ? hook(at, second, real2) : hook(at, first, real1);
        log(std::string(ok ? "hooked " : "could not hook ") + name);
        found++;
    }
    if (!found) log(std::string("no FMOD export containing ") + text);
}

// ---- logging of event lookups, to compare with the mods' .guids files ----
std::set<std::string> seen_events;
std::mutex event_lock;

// Same layout and text form as the IDs in .guids files.
std::string guid_text(const GUID* g) {
    char b[40];
    std::snprintf(b, sizeof b, "{%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
        unsigned(g->Data1), g->Data2, g->Data3, g->Data4[0], g->Data4[1], g->Data4[2],
        g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
    return b;
}

void note_event(const std::string& what, int result) {
    std::lock_guard<std::mutex> g(event_lock);
    std::string line = what + " -> result " + std::to_string(result);
    if (seen_events.size() < 1000 && seen_events.insert(line).second) log(line);
}

using ByPath = int (*)(void*, const char*, void*);
using ById = int (*)(void*, const GUID*, void*);
template <int N> ByPath real_get = nullptr;
template <int N> ById real_get_id = nullptr;
template <int N> ByPath real_lookup = nullptr;

#include "redirect.h"

template <int N> int hooked_get(void* sys, const char* path, void* out) {
    int r = real_get<N>(sys, path, out);
    note_event(std::string("getEvent ") + (path ? path : "?"), r);
    return r;
}
template <int N> int hooked_get_id(void* sys, const GUID* id, void* out) {
    Redirect to;
    try {
        if (id && redirected(sys, id, to)) {
            int r = real_get_id<N>(sys, &to.to, out);
            note_event("redirected to " + to.what, r);
            if (r == 0) return r;
        }
    } catch (const std::exception& e) { log(e.what()); }
    int r = real_get_id<N>(sys, id, out);
    note_event("getEventByID " + (id ? guid_text(id) : std::string("?")), r);
    return r;
}
template <int N> int hooked_lookup(void* sys, const char* path, void* out) {
    int r = real_lookup<N>(sys, path, out);
    note_event(std::string("lookupID ") + (path ? path : "?"), r);
    return r;
}

// Exact functions only: the C export, and the C++ method (decorated name).
template <class F>
void hook_pair(HMODULE module, const char* c_name, const std::string& method, F a, F* real_a, F b, F* real_b) {
    void* c = reinterpret_cast<void*>(GetProcAddress(module, c_name));
    if (c) log(std::string(hook(c, a, real_a) ? "hooked " : "could not hook ") + c_name);
    auto base = reinterpret_cast<const uint8_t*>(module);
    auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    auto dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    auto exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    auto names_at = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    std::string prefix = "?" + method + "@System@Studio@FMOD@@";
    for (DWORD i = 0; i < exports->NumberOfNames; i++) {
        const char* name = reinterpret_cast<const char*>(base + names_at[i]);
        if (std::strncmp(name, prefix.c_str(), prefix.size()) != 0) continue;
        void* at = reinterpret_cast<void*>(GetProcAddress(module, name));
        log(std::string(hook(at, b, real_b) ? "hooked " : "could not hook ") + name);
        break;
    }
}

void sounds_init(const fs::path& dir) {
    std::ifstream list(dir / "mods.txt");
    std::vector<std::shared_ptr<Source>> mods;
    std::string line;
    while (std::getline(list, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        try { mods.push_back(std::make_shared<Source>(dir, fs::u8path(line))); }
        catch (const std::exception& e) { log(line + ": " + e.what()); }
    }
    auto is_bank = [](const std::string& name) {
        return ascii(name) && name.find("..") == std::string::npos &&
               name.find_first_of("\",:") == std::string::npos && name.size() > 5 &&
               name.compare(name.size() - 5, 5, ".bank") == 0 && name[0] != '/';
    };
    try {
        // Each pass reaches one step further: .sui, then .soundref, then .guids.
        for (int pass = 0; pass < 4; pass++) {
            for (auto& mod : mods) {
                pair_sounds(dir, mod, true);
                if (pass == 0)
                    for (const std::string& name : mod->names)
                        if (is_bank(name)) want(dir, name);
            }
            if (wanted_files.empty() || !fs::exists(dir / "extractor.exe")) break;
            fetch(dir);
        }
        wanted_files.clear();
        std::set<std::string> taken;
        for (auto& mod : mods) {
            pair_sounds(dir, mod, false);
            for (const std::string& name : mod->names) {
                if (!is_bank(name) || taken.count(name)) continue;
                Bytes data = read_file(dir / "originals" / fs::u8path(name));
                if (data.empty()) continue;  // a new bank, loaded by the redirect if used
                sounds.emplace(std::make_pair(data.size(), hash_bytes(data.data(), data.size())),
                               Sound{mod, name});
                taken.insert(name);
            }
        }
    } catch (const std::exception& e) { log(std::string("sound setup: ") + e.what()); }
    wanted_files.clear();
    log(std::to_string(sounds.size()) + " sound banks ready, " +
        std::to_string(redirects.size()) + " events paired");

    HMODULE fmod = GetModuleHandleW(L"fmodstudio.dll");
    if (!fmod) { log("fmodstudio.dll is not loaded, sounds unchanged"); return; }
    hook_exports<LoadMemory>(fmod, "oadBankMemory", hooked_memory<0>, &real_memory<0>,
                             hooked_memory<1>, &real_memory<1>);
    hook_exports<LoadFile>(fmod, "oadBankFile", hooked_file<0>, &real_file<0>, hooked_file<1>, &real_file<1>);
    hook_pair<ByPath>(fmod, "FMOD_Studio_System_GetEvent", "getEvent",
                      hooked_get<0>, &real_get<0>, hooked_get<1>, &real_get<1>);
    hook_pair<ById>(fmod, "FMOD_Studio_System_GetEventByID", "getEventByID",
                    hooked_get_id<0>, &real_get_id<0>, hooked_get_id<1>, &real_get_id<1>);
    hook_pair<ByPath>(fmod, "FMOD_Studio_System_LookupID", "lookupID",
                      hooked_lookup<0>, &real_lookup<0>, hooked_lookup<1>, &real_lookup<1>);
}
