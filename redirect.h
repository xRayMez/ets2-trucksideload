// Pairs the mod's "sounds[]" entries with the originals by slot name, then
// answers FMOD lookups of an original event with the mod's event.
struct Redirect { GUID to; std::shared_ptr<Source> source; std::string bank, what; };
std::map<std::string, Redirect> redirects;  // original event ID as text
std::set<std::pair<void*, std::string>> loaded;
std::mutex redirect_lock;

// A file from the mod (if given and present) or else from the game's archives.
std::string file_text(const fs::path& dir, Source* mod, const std::string& path) {
    std::string name = path.substr(path.find_first_not_of('/') == std::string::npos ? 0 : path.find_first_not_of('/'));
    if (!ascii(name) || name.find("..") != std::string::npos || name.find_first_of("\",:") != std::string::npos)
        return "";
    if (mod && std::find(mod->names.begin(), mod->names.end(), name) != mod->names.end()) {
        Bytes b = mod->read(name);
        return std::string(b.begin(), b.end());
    }
    fs::path original = dir / "originals" / fs::u8path(name);
    want(dir, name);  // fetched in one go after this pass
    Bytes b = read_file(original);
    return std::string(b.begin(), b.end());
}

// sounds[]: "slot|value"  ->  (slot and occurrence) -> value
std::map<std::string, std::string> slots(const std::string& text) {
    std::map<std::string, std::string> out;
    std::map<std::string, int> seen;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos || line.compare(start, 7, "sounds[") != 0) continue;
        size_t q = line.find('"'), bar = line.find('|'), end = line.rfind('"');
        if (q == std::string::npos || bar == std::string::npos || bar < q || end < bar) continue;
        std::string slot = line.substr(q + 1, bar - q - 1);
        out[slot + "#" + std::to_string(seen[slot]++)] = line.substr(bar + 1, end - bar - 1);
    }
    return out;
}

// Turns "x.bank#event" (possibly via a .soundref) into the bank and event ID.
bool resolve(const fs::path& dir, Source* mod, std::string value, std::string& bank, GUID& id) {
    if (value.size() > 9 && value.compare(value.size() - 9, 9, ".soundref") == 0) {
        std::string ref = file_text(dir, mod, value);
        size_t a = ref.find("source=\""), b = a == std::string::npos ? a : ref.find('"', a + 8);
        if (b == std::string::npos) return false;
        value = ref.substr(a + 8, b - a - 8);
    }
    size_t hash = value.find('#');
    if (hash == std::string::npos) return false;
    bank = value.substr(0, hash);
    std::string tail = "/" + value.substr(hash + 1);
    std::string stem = "/" + fs::u8path(bank).stem().u8string() + "/";
    std::istringstream in(file_text(dir, mod, bank + ".guids"));
    std::string line, best;
    int score = 0, ties = 0;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        size_t at = line.find(" event:/");
        if (at == std::string::npos || line.size() < tail.size() ||
            line.compare(line.size() - tail.size(), tail.size(), tail) != 0) continue;
        int s = line.find(stem) != std::string::npos ? 2 : 1;
        if (s > score) { score = s; ties = 1; best = line; }
        else if (s == score) ties++;
    }
    if (ties != 1) return false;
    unsigned v[11];
    if (std::sscanf(best.c_str(), "{%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x}", v, v + 1, v + 2, v + 3, v + 4,
                    v + 5, v + 6, v + 7, v + 8, v + 9, v + 10) != 11) return false;
    id.Data1 = v[0]; id.Data2 = uint16_t(v[1]); id.Data3 = uint16_t(v[2]);
    for (int i = 0; i < 8; i++) id.Data4[i] = uint8_t(v[3 + i]);
    return true;
}

// A collecting pass only notes which originals are missing.
void pair_sounds(const fs::path& dir, const std::shared_ptr<Source>& mod, bool collecting) {
    for (const std::string& name : mod->names) {
        std::string ext = fs::path(name.c_str()).extension().string();
        if (!ascii(name) || (ext != ".sui" && ext != ".sii")) continue;
        auto changed = slots(file_text(dir, mod.get(), name));
        if (changed.empty()) continue;
        auto original = slots(file_text(dir, nullptr, name));
        if (original.empty()) {
            if (!collecting) log("new sound file, nothing to pair with: " + name);
            continue;
        }
        for (auto& [slot, value] : changed) {
            auto was = original.find(slot);
            if (was == original.end() || was->second == value) continue;
            std::string old_bank, new_bank;
            GUID old_id{}, new_id{};
            bool old_ok = resolve(dir, nullptr, was->second, old_bank, old_id);
            bool new_ok = resolve(dir, mod.get(), value, new_bank, new_id);
            if (collecting) continue;
            if (!old_ok || !new_ok) {
                log("cannot pair " + slot + " in " + name + ": " + was->second + " -> " + value);
                continue;
            }
            if (redirects.emplace(guid_text(&old_id), Redirect{new_id, mod, new_bank, value}).second)
                log("paired " + slot + ": " + was->second + " -> " + value);
        }
    }
}

// Loads the mod's bank next to the game's on first use. False = leave as it was.
bool redirected(void* sys, const GUID* id, Redirect& r) {
    std::lock_guard<std::mutex> g(redirect_lock);
    auto it = redirects.find(guid_text(id));
    if (it == redirects.end()) return false;
    r = it->second;
    if (!loaded.insert({sys, r.bank}).second) return true;
    auto load = reinterpret_cast<LoadMemory>(
        GetProcAddress(GetModuleHandleW(L"fmodstudio.dll"), "FMOD_Studio_System_LoadBankMemory"));
    Bytes data = r.source->read(r.bank.substr(1));
    if (!load || data.empty()) { log("could not read " + r.bank); return false; }
    void* bank = nullptr;
    int result = load(sys, reinterpret_cast<const char*>(data.data()), int(data.size()), 0, 0, &bank);
    log("loaded " + r.bank + ", FMOD result " + std::to_string(result));
    return true;
}
