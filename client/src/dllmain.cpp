// AC2AP.asi - Archipelago client for Assassin's Creed II (v0)
// - watches 1.save, parses the completion records (records.hpp)
// - maps check ID -> AP location via AC2AP_map.txt
// - sends the LocationChecks to the server via apclientpp
// Zero in-game hooks for v0: purely file-based detection (see docs/re/mission-records.md).
#include <windows.h>

#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <algorithm>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "records.hpp"
#include "game.hpp"
#include "overlay.hpp"
#include "inventory.hpp"

#ifdef AC2AP_WITH_AP
#include <apclient.hpp>
#include <apuuid.hpp>
#endif

// apworld item IDs (apworld/ac2/Items.py)
namespace item_ids {
constexpr int64_t PROGRESSIVE_SEQUENCE = 20240012000;
constexpr int64_t CODEX_PAGE = 20240012001;
constexpr int64_t ASSASSIN_SEAL = 20240012002;
constexpr int64_t PROGRESSIVE_HIDDEN_BLADE = 20240012003;
constexpr int64_t FLORINS_100 = 20240012004;
constexpr int64_t FLORINS_500 = 20240012005;
constexpr int64_t FLORINS_1000 = 20240012006;
constexpr int64_t PROGRESSIVE_TEMPLAR_GRIP = 20240012007;  // -25% notoriety floor each
constexpr int64_t SMOKE_BOMBS = 20240012008;   // +consumable (RAM add)
constexpr int64_t MEDICINE    = 20240012009;
constexpr int64_t POISON_VIALS= 20240012010;
constexpr int64_t GUN_AMMO    = 20240012011;
// Shop equipment (weapons/armor/dyes/paintings/pouches) starts here - Items.py SHOP_ITEM_BASE.
// Granted through the engine's own inventory routine, see grant_equipment / inventory.hpp.
constexpr int64_t SHOP_ITEM_BASE = 20240012200;
// Traps (reserved in Items.py on the apworld side; provisional ids)
constexpr int64_t TRAP_TEMPLAR_TAX = 20240012100;   // -25% florins
constexpr int64_t TRAP_BAD_MEDICINE = 20240012101;  // health -> 1
constexpr int64_t TRAP_DEATH = 20240012102;         // kills Ezio
constexpr int64_t TRAP_WANTED = 20240012103;        // notoriety -> max (guards hunt you)
constexpr int64_t TRAP_DISARM = 20240012104;        // weapons taken for DISARM_SECONDS
}

namespace {

// Printed at startup: support reports are unreadable without knowing the build.
#define AC2AP_VERSION "v0.1.11.1-alpha"

std::string g_dir;          // folder of the .asi
bool g_hmon = false;        // dev: health/death monitor (toggled by the `hmon` cmd)
FILE* g_log = nullptr;
std::string g_save_path;
std::string g_server, g_slot, g_password;
bool g_ap_enabled = false;
bool g_death_link_allowed = true;   // ini: lets a player refuse DeathLink whatever the seed says

void logf(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(g_log, "[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fprintf(g_log, "\n");
    fflush(g_log);
}

std::string module_dir(HMODULE mod) {
    char buf[MAX_PATH];
    GetModuleFileNameA(mod, buf, MAX_PATH);
    std::string p(buf);
    return p.substr(0, p.find_last_of("\\/"));
}

std::string ini_get(const std::string& ini, const char* key, const char* def) {
    char buf[512];
    GetPrivateProfileStringA("ac2ap", key, def, buf, sizeof(buf), ini.c_str());
    return buf;
}

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    // read/write share: the game may be writing at the same time, we'll retry next tick
    HANDLE h = CreateFileA(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD size = GetFileSize(h, nullptr);
    out.resize(size);
    DWORD got = 0;
    BOOL ok = ReadFile(h, out.data(), size, &got, nullptr);
    CloseHandle(h);
    return ok && got == size;
}

// Finds the save the game is actually writing, inside a "<account>\4" folder.
// The FILE NAME is not a reliable clue: players are frequently on save slot 2 or 3, and some
// installs name them "save1" instead of "1.save". Picking "1.save" by name was the single most
// common support case - the client connects and receives items but never sends a check, because
// it watches a slot the player does not play on. So we take the MOST RECENTLY MODIFIED save
// file: that is the one the game just wrote. The 999 file is options/profile, never a save.
std::string find_save_file(const std::string& dir4) {
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((dir4 + "\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return "";
    std::string best;
    FILETIME best_time{};
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string nm = fd.cFileName;
        if (nm.find("999") != std::string::npos) continue;   // 999 = profile/options
        bool save = (nm.size() >= 5 && nm.compare(nm.size() - 5, 5, ".save") == 0)
                    || nm.compare(0, 4, "save") == 0;
        if (!save) continue;
        if (best.empty() || CompareFileTime(&fd.ftLastWriteTime, &best_time) > 0) {
            best_time = fd.ftLastWriteTime;
            best = dir4 + "\\" + nm;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return best;
}

// A real AC2 save is tens of KB; a freshly created/empty slot is only a couple of KB and holds
// no records, so watching it silently reports nothing. Used to warn instead of failing quietly.
constexpr DWORD SAVE_MIN_PLAUSIBLE = 15000;
DWORD save_file_size(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fad)) return 0;
    return fad.nFileSizeLow;
}

// Auto-detect the Ubisoft Connect save. The launcher stores saves under:
//   <base>\savegames\<accountId>\4\<slot>.save          (4 = AC2 game id)
// with <base> = Program Files (x86)\Ubisoft\Ubisoft Game Launcher (typical) or %LOCALAPPDATA%.
// The <accountId> folder is per account, so we enumerate it. Returns "" if none is found.
std::string find_ubisoft_save() {
    std::vector<std::string> bases;
    // The Uplay wrapper often keeps saves INSIDE the game folder (<game>\savegames\<uid>\4\),
    // not under Program Files - seen live on a Steam copy whose saves landed there while the
    // client was still watching a months-old file elsewhere and therefore never sent a check.
    {
        char exe[MAX_PATH] = {0};
        if (GetModuleFileNameA(nullptr, exe, MAX_PATH)) {
            std::string p(exe);
            size_t slash = p.find_last_of('\\');
            if (slash != std::string::npos) bases.push_back(p.substr(0, slash) + "\\savegames");
        }
    }
    if (const char* pf = std::getenv("ProgramFiles(x86)"))
        bases.push_back(std::string(pf) + "\\Ubisoft\\Ubisoft Game Launcher\\savegames");
    if (const char* pf = std::getenv("ProgramFiles"))
        bases.push_back(std::string(pf) + "\\Ubisoft\\Ubisoft Game Launcher\\savegames");
    if (const char* loc = std::getenv("LOCALAPPDATA"))
        bases.push_back(std::string(loc) + "\\Ubisoft Game Launcher\\savegames");
    for (const auto& base : bases) {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((base + "\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        std::string found;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == '.') continue;
            found = find_save_file(base + "\\" + fd.cFileName + "\\4");
            if (!found.empty()) break;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
        if (!found.empty()) return found;
    }
    return "";
}

// --- persistent state: set of (type,id) already reported (fix BUG-001) -------
std::string seen_path() { return g_dir + "\\AC2AP_seen.txt"; }

ac2ap::RecordSet load_seen() {
    ac2ap::RecordSet s;
    std::ifstream f(seen_path());
    uint64_t t;
    uint32_t id;
    while (f >> std::hex >> t >> id)
        s.insert({t, id});
    return s;
}

void save_seen(const ac2ap::RecordSet& s) {
    std::ofstream f(seen_path(), std::ios::trunc);
    for (const auto& k : s)
        f << std::hex << k.type << " " << k.id << "\n";
}

// --- persisted send queue: checks detected but not yet accepted by the server
//     (fix BUG-002: survives closing the game while the server is down) --------
std::string pending_path() { return g_dir + "\\AC2AP_pending.txt"; }

std::vector<int64_t> load_pending() {
    std::vector<int64_t> v;
    std::ifstream f(pending_path());
    int64_t x;
    while (f >> x) v.push_back(x);
    return v;
}

void save_pending(const std::vector<int64_t>& v) {
    std::ofstream f(pending_path(), std::ios::trunc);
    for (auto x : v) f << x << "\n";
}

// --- received items: index of the last applied one (persisted, anti-replay) -
std::string items_path() { return g_dir + "\\AC2AP_items.txt"; }

int load_applied_index() {
    std::ifstream f(items_path());
    int idx = -1;
    f >> idx;
    return idx;
}

void save_applied_index(int idx) {
    std::ofstream f(items_path(), std::ios::trunc);
    f << idx << "\n";
}

// --- shop equipment: AP item id -> forge id ("$<forge_id_hex> <ap_item_id>" in the map) ----
// A received weapon / armour piece / pouch is put into Ezio's inventory by the engine's own
// AddItem routine (inventory.hpp). The forge id is what names the item to the engine.
std::map<int64_t, uint32_t> g_item_forge;

void load_item_forge() {
    g_item_forge.clear();
    std::ifstream f(g_dir + "\\AC2AP_map.txt");
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] != '$') continue;
        std::istringstream ss(line.substr(1));  // strip '$'
        uint32_t forge;
        int64_t item;
        if (ss >> std::hex >> forge >> std::dec >> item) g_item_forge[item] = forge;
    }
}

// Grants a piece of equipment. false = no inventory right now (menu, loading), retry.
// Anything else is final: an item the game cannot take must not block the ones behind it.
// --- Disarm Trap ---------------------------------------------------------------------------
// Takes Ezio's weapons the way a mission disarms him (the give handler in "take" mode - verified
// live: the sword leaves his hand) and gives them back after DISARM_SECONDS. Each weapon is
// written to AC2AP_disarm.txt BEFORE it is taken, so a crash or a quit in the middle can never
// cost the player a weapon: the next launch gives everything back once Ezio is in game.
constexpr long long DISARM_SECONDS = 300;
struct Disarm { long long until = 0; std::vector<uint32_t> forges; };
Disarm g_disarm;

std::string disarm_path() { return g_dir + "\\AC2AP_disarm.txt"; }

void save_disarm() {
    if (g_disarm.forges.empty()) { DeleteFileA(disarm_path().c_str()); return; }
    std::ofstream f(disarm_path(), std::ios::trunc);
    f << g_disarm.until << "\n";
    for (uint32_t x : g_disarm.forges) f << std::hex << x << std::dec << "\n";
}

void load_disarm() {
    g_disarm = {};
    std::ifstream f(disarm_path());
    if (!(f >> g_disarm.until)) return;
    uint32_t x;
    while (f >> std::hex >> x) g_disarm.forges.push_back(x);
}

bool disarmed(uint32_t forge) {
    for (uint32_t x : g_disarm.forges) if (x == forge) return true;
    return false;
}

// false = not in game yet, the item is retried (weapons already taken stay recorded).
bool disarm_start() {
    uint32_t w[16];
    int n = ac2ap::inv::owned_forges(ac2ap::inv::CAT_WEAPON, w, 16);
    if (n < 0) return false;
    // Every weapon still in the list is NOT taken, recorded or not. A retry used to skip the
    // recorded ones: the first attempt came while the game was in the background, recorded
    // the sword, got "not rendering" - and the retry then saw it recorded and left it in
    // Ezio's hand, so a trap received while alt-tabbed did nothing (caught by the live test).
    int taken = 0;
    for (int i = 0; i < n; i++) {
        const bool fresh = !disarmed(w[i]);
        if (fresh) {
            g_disarm.forges.push_back(w[i]);      // recorded before it is taken: block comment
            // Clock set at once: if a later weapon has to wait for a frame, the timer must not
            // read as expired meanwhile, or the tick would hand the first one straight back.
            const long long now = (long long)time(nullptr);
            if (g_disarm.until <= now) g_disarm.until = now + DISARM_SECONDS;
            save_disarm();
        }
        char note[200];
        int r = ac2ap::inv::take(w[i], 1, note, sizeof(note));
        if (r == ac2ap::inv::NOT_IN_GAME) return false;   // stays recorded; the retry takes it
        if (r != ac2ap::inv::GRANTED) {
            if (fresh) {
                g_disarm.forges.pop_back();
                save_disarm();
            }
            logf("Disarm Trap: could not take %08X: %s %s", w[i], ac2ap::inv::result_name(r), note);
            continue;
        }
        taken++;
    }
    // The clock starts once the weapons are actually gone; a second trap while still
    // disarmed restarts it instead of stacking.
    if (!g_disarm.forges.empty()) {
        g_disarm.until = (long long)time(nullptr) + DISARM_SECONDS;
        save_disarm();
    }
    logf("Disarm Trap: %d weapon(s) taken, %zu held, back in %lld s", taken,
         g_disarm.forges.size(), DISARM_SECONDS);
    ac2ap::overlay::toast(taken ? "Disarm Trap! Your weapons are gone for 5 minutes"
                        : g_disarm.forges.empty() ? "Disarm Trap - Ezio has no weapon to take"
                        : "Disarm Trap - still disarmed, timer restarted",
                          IM_COL32(240, 120, 120, 255), 6000);
    return true;
}

// Gives the weapons back once the time is up. Rate-limited by the caller.
void disarm_tick() {
    if (g_disarm.forges.empty() || (long long)time(nullptr) < g_disarm.until) return;
    while (!g_disarm.forges.empty()) {
        uint32_t f = g_disarm.forges.back();
        char note[200];
        int r = ac2ap::inv::grant(f, note, sizeof(note));
        // Transient: no inventory yet, item pool not loaded, or the call could not run now.
        if (r == ac2ap::inv::NOT_IN_GAME || r == ac2ap::inv::UNKNOWN_ITEM ||
            r == ac2ap::inv::CALL_FAILED) return;
        if (r != ac2ap::inv::GRANTED && r != ac2ap::inv::ALREADY_OWNED)
            logf("Disarm Trap: could NOT give %08X back: %s %s", f, ac2ap::inv::result_name(r), note);
        g_disarm.forges.pop_back();
        save_disarm();
    }
    logf("Disarm Trap over: weapons given back");
    ac2ap::overlay::toast("Your weapons are back", IM_COL32(160, 220, 160, 255), 5000);
}

bool grant_equipment(int64_t item, uint32_t forge) {
    char note[200];
    bool in_frame = false;
    int r = ac2ap::inv::grant(forge, note, sizeof(note), &in_frame);
    if (r == ac2ap::inv::NOT_IN_GAME) return false;
    logf("item %lld = forge %08X: %s%s%s%s", (long long)item, forge, ac2ap::inv::result_name(r),
         note[0] ? " - " : "", note,
         (r == ac2ap::inv::GRANTED && !in_frame) ? " [run on the worker thread: no frame hook]" : "");
    return true;
}

// Applies an item in-game. false = not possible right now (loading...), retry.
bool apply_item(int64_t item) {
    switch (item) {
    case item_ids::FLORINS_100:  return ac2ap::game::add_money(100);
    case item_ids::FLORINS_500:  return ac2ap::game::add_money(500);
    case item_ids::FLORINS_1000: return ac2ap::game::add_money(1000);
    case item_ids::SMOKE_BOMBS:  return ac2ap::game::add_consumable(ac2ap::game::consumable::SMOKE, 3);
    case item_ids::MEDICINE:     return ac2ap::game::add_consumable(ac2ap::game::consumable::MEDICINE, 2);
    case item_ids::POISON_VIALS: return ac2ap::game::add_consumable(ac2ap::game::consumable::POISON, 2);
    case item_ids::GUN_AMMO:     return ac2ap::game::add_consumable(ac2ap::game::consumable::BULLETS, 6);
    case item_ids::TRAP_TEMPLAR_TAX:  return ac2ap::game::tax_money(25);
    case item_ids::TRAP_BAD_MEDICINE: return ac2ap::game::cripple_health();
    case item_ids::TRAP_DEATH:        return ac2ap::game::kill_player();
    case item_ids::TRAP_WANTED:       return ac2ap::game::set_notoriety(1.0f);
    case item_ids::TRAP_DISARM:       return disarm_start();
    case item_ids::PROGRESSIVE_TEMPLAR_GRIP:
        return true;  // passive: the notoriety floor is recomputed from grip_indexes each tick
    default:
        if (auto it = g_item_forge.find(item); it != g_item_forge.end())
            return grant_equipment(item, it->second);
        // logical progression (Sequence/Codex/Seal/Blade): no in-game effect in v1,
        // the gating happens on the AP logic side. Counted as applied.
        logf("item %lld: no in-game effect (v1), marked applied", (long long)item);
        return true;
    }
}

static int g_oa_n = 0;   // arrays reported by the objarr probe

// --- game ID -> AP location mapping: AC2AP_map.txt "IDHEX AP_LOCATION_ID" ----
std::map<uint32_t, int64_t> load_map() {
    std::map<uint32_t, int64_t> m;
    std::ifstream f(g_dir + "\\AC2AP_map.txt");
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream ss(line);
        uint32_t gid;
        int64_t loc;
        if (ss >> std::hex >> gid >> std::dec >> loc) m[gid] = loc;
    }
    return m;
}

// --- victory: "!GOAL <game_id_hex>" = mission record whose presence means the seed is won ----
uint32_t load_goal_id() {
    std::ifstream f(g_dir + "\\AC2AP_map.txt");
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("!GOAL", 0) != 0) continue;
        std::istringstream ss(line.substr(5));
        uint32_t id = 0;
        if (ss >> std::hex >> id) return id;
    }
    return 0;
}

// --- collectibles by PRESENCE: "~<forge_id_hex> <ap_id>" ---------------------
// A collectible ID appears in the save ONLY if it has been collected
// (proven: feathers-present == feathers record-based, identical). For "loot" collectibles
// (chests/statues) that have no individual 0x0B record (fragile packed list, magic 0x0116),
// we detect by simple PRESENCE of the ID in the save buffer. Robust, no list parsing.
// Dedup via the usual seen set with a sentinel type.
constexpr uint64_t REC_PRESENCE = 0x50524553454E4345ull;  // "PRESENCE"
// Glyph puzzles are never written to the save, so they are polled from RAM instead; this
// sentinel type lets them share the same `seen` dedup set as everything else (id = glyph index).
constexpr uint64_t REC_GLYPH = 0x474C595048505A4Cull;     // "GLYPHPZL"
// Codex pages come from a boolean array in the save, not from records: same sentinel trick.
constexpr uint64_t REC_CODEX = 0x434F444558504745ull;      // "CODEXPGE"

inline bool buf_has_u32(const std::vector<uint8_t>& buf, uint32_t id) {
    if (buf.size() < 4) return false;
    const uint8_t le[4] = {(uint8_t)id, (uint8_t)(id >> 8), (uint8_t)(id >> 16), (uint8_t)(id >> 24)};
    for (size_t i = 0; i + 4 <= buf.size(); i++)
        if (buf[i] == le[0] && buf[i + 1] == le[1] && buf[i + 2] == le[2] && buf[i + 3] == le[3])
            return true;
    return false;
}

std::map<uint32_t, int64_t> load_presence() {
    std::map<uint32_t, int64_t> m;
    std::ifstream f(g_dir + "\\AC2AP_map.txt");
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] != '~') continue;
        std::istringstream ss(line.substr(1));  // strip '~'
        uint32_t id;
        int64_t loc;
        if (ss >> std::hex >> id >> std::dec >> loc) m[id] = loc;
    }
    return m;
}

// --- "by count" collectibles: @CAT idx apid in AC2AP_map.txt -----------------
std::map<std::string, std::vector<int64_t>> load_counted() {
    std::map<std::string, std::vector<int64_t>> c;
    std::ifstream f(g_dir + "\\AC2AP_map.txt");
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] != '@') continue;
        std::istringstream ss(line);
        std::string cat;
        int idx;
        int64_t apid;
        if (!(ss >> cat >> idx >> apid)) continue;
        cat = cat.substr(1);  // strip '@'
        auto& v = c[cat];
        if ((int)v.size() <= idx) v.resize(idx + 1, 0);
        v[idx] = apid;
    }
    return c;
}

// max index already sent per category (persistent, anti-replay)
std::string counted_state_path() { return g_dir + "\\AC2AP_counted.txt"; }

std::map<std::string, int> load_counted_state() {
    std::map<std::string, int> m;
    std::ifstream f(counted_state_path());
    std::string cat;
    int n;
    while (f >> cat >> n) m[cat] = n;
    return m;
}

void save_counted_state(const std::map<std::string, int>& m) {
    std::ofstream f(counted_state_path(), std::ios::trunc);
    for (const auto& [k, v] : m) f << k << " " << v << "\n";
}

// --- which seed the persisted state above belongs to ---------------------------------------
// All of it (seen records, applied item index, counted high-water marks) is keyed to ONE seed.
// Carried into a different seed it silently suppresses checks, so it is wiped on seed change.
std::string seed_id_path() { return g_dir + "\\AC2AP_seed.txt"; }

std::string load_seed_id() {
    std::ifstream f(seed_id_path());
    std::string s;
    std::getline(f, s);
    return s;
}

void save_seed_id(const std::string& s) {
    std::ofstream f(seed_id_path(), std::ios::trunc);
    f << s << "\n";
}

const char* type_name(uint64_t t) {
    if (t == ac2ap::REC_MISSION) return "MISSION";
    if (t == ac2ap::REC_VIEWPOINT) return "MISSIONSTEP";  // crc32("MissionStep")/crc32("Step")
    if (t == ac2ap::REC_LOOT) return "LOOT";
    return "?";
}

// --- F9 breakdown: AP location id -> category. Ranges from worlds/ac2/Locations.py -----------
constexpr int64_t AP_BASE = 20240002000LL;
enum { CAT_MISSION, CAT_VIEWPOINT, CAT_FEATHER, CAT_GLYPH, CAT_SECONDARY,
       CAT_TOMB, CAT_SHOP, CAT_VILLA, CAT_STATUE, CAT_CODEX, CAT_CHEST, CAT_DLC, CAT_N };
static const char* CAT_NAMES[CAT_N] = {
    "Missions", "Viewpoints", "Feathers", "Glyphs", "Secondary",
    "Tombs", "Shop", "Villa", "Statues", "Codex", "Chests", "DLC districts" };
inline int cat_of(int64_t apid) {
    int64_t off = apid - AP_BASE;
    if (off < 0)     return -1;
    if (off < 1000)  return CAT_MISSION;
    if (off < 2000)  return CAT_VIEWPOINT;
    if (off < 3000)  return CAT_FEATHER;
    if (off < 4000)  return CAT_GLYPH;
    if (off < 5000)  return CAT_SECONDARY;
    if (off < 6000)  return CAT_TOMB;
    if (off < 7000)  return CAT_SHOP;
    if (off < 8000)  return CAT_VILLA;
    if (off < 8300)  return CAT_STATUE;    // 8200 statues (8000/8100 district bundles unused)
    if (off < 8400)  return CAT_CODEX;
    // 8400 = the two Bonfire of the Vanities district liberations. They used to be shown
    // under "Secondary", which reads as the secondary-missions category: a player with
    // secondary_missions off still saw "Secondary 0/2" and reported two missing checks.
    if (off < 9000)  return CAT_DLC;
    return CAT_CHEST;
}

DWORD WINAPI worker(LPVOID) {
    std::string ini = g_dir + "\\AC2AP.ini";
    // Save to watch. Priority: explicit save_path in the ini > Ubisoft Connect auto-detect >
    // Skidrow default (%LOCALAPPDATA%\storage\SKIDROW\4\1.save).
    bool save_from_ini = false;
    g_save_path = ini_get(ini, "save_path", "");
    if (!g_save_path.empty()) save_from_ini = true;
    if (g_save_path.empty()) g_save_path = find_ubisoft_save();
    if (g_save_path.empty()) {   // Skidrow layout: same "pick the newest save" rule
        const char* local = std::getenv("LOCALAPPDATA");
        std::string dir4 = std::string(local ? local : "") + "\\storage\\SKIDROW\\4";
        g_save_path = find_save_file(dir4);
        if (g_save_path.empty()) g_save_path = dir4 + "\\1.save";   // for the "not found" message
    }
    // Save-found feedback: the file must exist for detection to work. Toast it (queued until the
    // overlay is up) so the player knows immediately whether their save was located.
    bool save_found = GetFileAttributesA(g_save_path.c_str()) != INVALID_FILE_ATTRIBUTES;
    g_death_link_allowed = ini_get(ini, "death_link", "1") != "0";
    DWORD save_size = save_found ? save_file_size(g_save_path) : 0;
    logf("save path: %s  [%s, %s, %lu bytes]", g_save_path.c_str(),
         save_from_ini ? "from ini" : "auto-detected", save_found ? "FOUND" : "NOT FOUND", save_size);
    if (!save_found)
        ac2ap::overlay::toast("SAVE NOT FOUND - set save_path in AC2AP.ini",
                              IM_COL32(240, 120, 120, 255), 12000);
    else if (save_size < SAVE_MIN_PLAUSIBLE) {
        // Found, but far too small to be a played game: almost certainly an empty slot, so no
        // check would ever be sent. Say so loudly rather than looking like everything is fine.
        logf("WARNING: save is only %lu bytes - looks EMPTY (a played save is tens of KB). "
             "Wrong slot? Set save_path to the save you actually play on.", save_size);
        ac2ap::overlay::toast("Save looks EMPTY (" + std::to_string(save_size / 1024) +
                              " KB) - wrong slot? checks may never send",
                              IM_COL32(240, 180, 100, 255), 12000);
    } else {
        ac2ap::overlay::toast("Save found (" + std::to_string(save_size / 1024) + " KB)",
                              IM_COL32(140, 230, 140, 255), 5000);
    }
    g_server = ini_get(ini, "server", "");
    g_slot = ini_get(ini, "slot", "");
    g_password = ini_get(ini, "password", "");
    // Auto-connect only with real values: older shipped inis pre-filled placeholder
    // server/slot, which made the client dial a non-existent room at launch and pop a
    // cryptic "End of file" socket error before the player ever pressed F8.
    g_ap_enabled = !g_server.empty() && !g_slot.empty() && g_slot != "YourSlotName";
    ac2ap::game::g_health_hook_enabled = ini_get(ini, "enable_health_hook", "0") == "1";

    logf("AC2AP %s started. save=%s server=%s slot=%s ap=%d", AC2AP_VERSION,
         g_save_path.c_str(), g_server.c_str(), g_slot.c_str(), (int)g_ap_enabled);

    // In-game overlay (D3D9 + ImGui): opt-in, off by default. Installed lazily in the loop
    // (the game's D3D device / fullscreen state may not be ready at startup). Failure = off.
    bool overlay_on = ini_get(ini, "enable_overlay", "0") == "1";
    bool overlay_installed = false;
    int overlay_tries = 0;
    if (overlay_on) ac2ap::overlay::set_defaults(g_server, g_slot, g_password);  // prefill the menu
    ac2ap::overlay::set_corners(atoi(ini_get(ini, "toast_corner", "1").c_str()),
                                atoi(ini_get(ini, "status_corner", "2").c_str()));
    // Pre-fill the in-game connection form with the ini values.
    strncpy(ac2ap::overlay::g_conn.server, g_server.c_str(), sizeof(ac2ap::overlay::g_conn.server) - 1);
    strncpy(ac2ap::overlay::g_conn.slot, g_slot.c_str(), sizeof(ac2ap::overlay::g_conn.slot) - 1);
    strncpy(ac2ap::overlay::g_conn.password, g_password.c_str(), sizeof(ac2ap::overlay::g_conn.password) - 1);

    auto seen = load_seen();
    auto id_map = load_map();
    auto presence = load_presence();
    load_item_forge();
    ac2ap::overlay::g_frame_cb = &ac2ap::inv::frame_tick;   // native inventory calls ride the frame
    auto counted = load_counted();
    auto counted_state = load_counted_state();
    uint32_t goal_id = load_goal_id();               // 0 = no goal line in the map
    bool goal_sent = false;                          // report ClientStatus::GOAL once per session
    logf("state loaded: %zu (type,id) known, map: %zu missions, %zu counted categories, goal=%08X",
         seen.size(), id_map.size(), counted.size(), goal_id);

    // Per-category totals/done for the F9 breakdown. Filled on connect from the server's location
    // set for our slot (missing + checked) so it reflects the YAML (only enabled categories show).
    int cat_total[CAT_N] = {0}, cat_done[CAT_N] = {0};

    int stat_checks = 0, stat_items = 0;             // overlay status-line counters (this session)
    std::vector<int64_t> pending = load_pending();   // checks to send to the server
    if (!pending.empty()) logf("%zu checks pending send (previous session)", pending.size());
    std::vector<std::pair<int, int64_t>> item_queue;  // received items to apply (index, item)
    int applied_index = load_applied_index();
    bool first_pass = true;
    bool resync_pending = false;   // set on connect: re-send every check already done in the save
    bool seed_checked = false;     // the seed guard must run BEFORE anything is sent
    std::set<int64_t> seed_locs;   // locations this slot actually has (from the server, on connect)
    // Locations already counted in the F9 breakdown. Without this the counter double-counts:
    // the resync counts everything the SERVER says is checked (including locations a friend
    // released or collected for you), and then every local detection added one more on top -
    // a category showed 11/8. Counting a set, not events, is the only thing that stays honest.
    std::set<int64_t> done_locs;
    auto mark_done = [&](int64_t loc) {
        if (!done_locs.insert(loc).second) return;      // already counted, do not count twice
        int c = cat_of(loc);
        if (c >= 0 && cat_total[c] > 0) { cat_done[c]++; stat_checks++; }
    };
    logf("items already applied: index <= %d", applied_index);
    // Equipment received in an earlier session, to re-check once Ezio is in game (see
    // ac2ap::inv::reconcile). Collected from the server's replay of every item on connect.
    std::set<uint32_t> reconcile_todo;
    bool reconcile_prefetched = false;
    ULONGLONG next_inv_tick = 0;
    load_disarm();
    if (!g_disarm.forges.empty())
        logf("Disarm Trap pending from a previous session: %zu weapon(s) to give back",
             g_disarm.forges.size());

#ifdef AC2AP_WITH_AP
    std::unique_ptr<APClient> ap;
    bool ap_authenticated = false;
    bool death_link = false;         // enabled via slot_data
    bool death_pending = false;      // a remote death to apply in-game
    bool prev_desync = false;        // "armed": Ezio is at 0 HP (one hit from a real desync/death)
    ULONGLONG dl_applied_at = 0;     // when we last applied a received death (echo suppression)
    // Templar Grip (reverse notoriety): floor = start - 25% per grip item received.
    // Grip items are counted by INDEX in the items_received handler (index-set = robust
    // against resync replays), not in apply_item (skipped indexes would be lost on restart).
    bool grip_enabled = false;
    float grip_start = 0.0f;         // starting floor 0..1 (slot_data, percent/100)
    // "Laying Low" (Sequence 2) is the notoriety tutorial: Paola makes Ezio go from notorious
    // to incognito by tearing posters, and the mission only ends once the meter is down. With
    // the grip floor re-pinned every tick, every poster is undone at once and the mission
    // cannot be finished - a softlock. So the floor stays off until that mission is completed
    // in the save. Unknown counts as "not done": suspending the grip is the safe mistake.
    constexpr uint32_t MISSION_LAYING_LOW = 0x39E0A28A;
    bool laying_low_done = false;
    std::set<int> grip_indexes;      // indexes of received Progressive Templar Grip items
    // (Re)connects the AP client with new params. Callable at startup AND from the in-game
    // connection menu (runtime reconnect). Updates the globals the handlers read.
    auto connect_ap = [&](const std::string& server, const std::string& slot, const std::string& pw) {
        g_server = server; g_slot = slot; g_password = pw;
        ap_authenticated = false;
        std::string uuid = ap_get_uuid(g_dir + "\\AC2AP_uuid.txt");
        ap.reset(new APClient(uuid, "Assassin's Creed II", g_server));
        // Locations are only marked checked once the SERVER acknowledges them (instead of
        // apclientpp echoing them locally): that ack is what lets us retry checks the server
        // never received - see the pending-resend loop below.
        ap->set_receive_own_locations(true);
        logf("AP: connecting to %s slot '%s'", g_server.c_str(), g_slot.c_str());
        ac2ap::overlay::toast("Connecting to " + g_server + " ...", IM_COL32(230, 220, 130, 255), 3000);
        ap->set_room_info_handler([&]() {
            logf("AP: room info, connecting slot '%s'", g_slot.c_str());
            ap->ConnectSlot(g_slot, g_password, 0b111, {}, {0, 6, 7});
        });
        ap->set_slot_connected_handler([&](const nlohmann::json& slot_data) {
            logf("AP: slot connected!");
            ap_authenticated = true;
            resync_pending = true;   // re-send all past checks + make the counter retroactive
            ac2ap::overlay::toast("Connected as " + g_slot + "!",
                                  IM_COL32(120, 230, 120, 255), 6000);
            ac2ap::overlay::g_menu_open = false;   // close the connection menu on success
            bool seed_wants_dl = slot_data.contains("death_link") && slot_data["death_link"].get<bool>();
            if (seed_wants_dl && !g_death_link_allowed)
                logf("AP: seed has DeathLink on, but death_link=0 in AC2AP.ini - staying out of it");
            if (seed_wants_dl && g_death_link_allowed) {
                death_link = true;
                ap->ConnectUpdate(false, 0, true, {"DeathLink"});
                logf("AP: DeathLink ACTIVE");
            }
            if (slot_data.contains("templar_grip") && slot_data["templar_grip"].get<int>() != 0) {
                grip_enabled = true;
                int pct = slot_data.contains("templar_grip_start")
                          ? slot_data["templar_grip_start"].get<int>() : 100;
                grip_start = (float)pct / 100.0f;
                logf("AP: Templar Grip ACTIVE, starting floor %d%%", pct);
            }
        });
        ap->set_bounced_handler([&](const nlohmann::json& cmd) {
            if (!death_link) return;
            bool is_dl = cmd.contains("tags") && std::find(cmd["tags"].begin(),
                         cmd["tags"].end(), "DeathLink") != cmd["tags"].end();
            if (!is_dl) return;
            std::string src = cmd.contains("data") && cmd["data"].contains("source")
                              ? cmd["data"]["source"].get<std::string>() : "?";
            if (src == g_slot) return;   // not our own death
            death_pending = true;
            logf("AP: DeathLink received from '%s'", src.c_str());
        });
        ap->set_slot_refused_handler([&](const std::list<std::string>& errs) {
            std::string why;
            for (auto& e : errs) { logf("AP: connection refused: %s", e.c_str()); if (why.empty()) why = e; }
            ac2ap::overlay::toast("Connection refused: " + why, IM_COL32(240, 120, 120, 255), 6000);
        });
        ap->set_items_received_handler([&](const std::list<APClient::NetworkItem>& items) {
            for (auto& it : items) {
                logf("AP: item received index=%d item=%lld", it.index, (long long)it.item);
                item_queue.push_back({it.index, it.item});
                if (it.item == item_ids::PROGRESSIVE_TEMPLAR_GRIP)
                    grip_indexes.insert(it.index);
                if (it.index > applied_index) {          // don't toast resync replays
                    stat_items++;
                    std::string name = ap->get_item_name(it.item, ap->get_game());
                    std::string from = it.player > 0 ? ap->get_player_alias(it.player) : "";
                    // Category tag + color (ASCII text stands in for a per-item icon; the AP data
                    // package ships no item art, so classification is the meaningful marker).
                    const char* tag; ImU32 col;
                    if (it.flags & 4)      { tag = "[Trap] ";        col = IM_COL32(240, 120, 120, 255); }
                    else if (it.flags & 1) { tag = "[Progression] "; col = IM_COL32(255, 215, 90, 255); }
                    else if (it.flags & 2) { tag = "[Useful] ";      col = IM_COL32(150, 200, 255, 255); }
                    else                   { tag = "";               col = IM_COL32(160, 220, 160, 255); }
                    std::string msg = std::string(tag) + "Received: " + name;
                    if (!from.empty() && it.player != ap->get_player_number())
                        msg += "  (from " + from + ")";
                    ac2ap::overlay::toast(msg, col, 7000);
                }
            }
        });
        // "Sent X -> Player": the server broadcasts an ItemSend for every check. Toast the ones
        // we found that go to someone else (our own items are already toasted on receipt).
        ap->set_print_json_handler([&](const APClient::PrintJSONArgs& args) {
            if (args.type != "ItemSend" || !args.item || !args.receiving) return;
            int me = ap->get_player_number();
            if (args.item->player != me) return;          // only items WE found
            int recv = *args.receiving;
            if (recv == me) return;                        // our own -> handled by items_received
            std::string name = ap->get_item_name(args.item->item, ap->get_player_game(recv));
            std::string who = ap->get_player_alias(recv);
            ac2ap::overlay::toast("Sent " + name + " -> " + who, IM_COL32(180, 200, 255, 255), 5000);
        });
        ap->set_socket_disconnected_handler([&]() {
            logf("AP: socket disconnected");
            if (ap_authenticated)
                ac2ap::overlay::toast("Disconnected from server", IM_COL32(240, 160, 120, 255), 5000);
            ap_authenticated = false;
        });
        ap->set_socket_error_handler([&](const std::string& msg) {
            static ULONGLONG last = 0;   // debounce: the socket retries every second
            logf("AP: socket error: %s", msg.c_str());
            // apclientpp tries wss:// first, then falls back to ws://. On a plain-ws server
            // (localhost, or a non-TLS room) the wss attempt fails with a TLS/handshake error
            // right before ws:// succeeds - that's normal, not a real failure, so don't alarm
            // the player with a red toast for it (the connection completes a moment later).
            if (msg.find("handshake") != std::string::npos || msg.find("TLS") != std::string::npos ||
                msg.find("SSL") != std::string::npos || msg.find("sslv3") != std::string::npos)
                return;
            ULONGLONG now = GetTickCount64();
            if (now - last > 6000) {
                last = now;
                // Never put the raw socket error on screen: for connection failures that string
                // comes from Windows and is in the system language, so players got a French (or
                // German, or ...) sentence in the middle of an English overlay - and it told them
                // nothing they could act on anyway. Our own wording, always; the raw message
                // stays in the log above for diagnosis.
                const char* hint = "check the address, and that the room is still running";
                if (msg.find("End of file") != std::string::npos)   // asio's own text, not localized
                    hint = "the server closed the connection - wrong port, or room not running?";
                ac2ap::overlay::toast(std::string("Can't reach server: ") + hint + " (F8 to edit)",
                                      IM_COL32(240, 120, 120, 255), 6000);
            }
        });
    };
    if (g_ap_enabled) connect_ap(g_server, g_slot, g_password);
#endif

    FILETIME last_mtime{};
    for (;;) {
        Sleep(250);

        // 0-) lazy overlay install: retry until the game's graphics are up (~30 tries = ~30s)
        if (overlay_on && !overlay_installed && overlay_tries < 30) {
            overlay_tries++;
            if (ac2ap::overlay::install(true)) {
                overlay_installed = true;
                logf("overlay: installed (D3D9 hook active, try %d)", overlay_tries);
                ac2ap::overlay::toast("AC2AP overlay ready", IM_COL32(120, 200, 255, 255), 4000);
            } else if (overlay_tries == 30) {
                logf("overlay: gave up after %d tries (last fail: %s)",
                     overlay_tries, ac2ap::overlay::g_fail);
            }
            Sleep(1000);   // space out the retries
        }

        // 0-bis) connection request from the in-game menu (INSERT -> form -> Connect)
#ifdef AC2AP_WITH_AP
        if (ac2ap::overlay::g_conn.requested) {
            ac2ap::overlay::g_conn.requested = false;
            connect_ap(ac2ap::overlay::g_conn.server, ac2ap::overlay::g_conn.slot,
                       ac2ap::overlay::g_conn.password);
            g_ap_enabled = true;
            // Flush Windows' ini cache first. WritePrivateProfileString rewrites the whole file
            // from a cached copy, so a save_path the player edited by hand WHILE the game was
            // running got silently reverted the moment they connected - they set 1.save, the
            // client wrote server/slot, and 2.save came back. NULL,NULL,NULL is the documented
            // way to drop that cache.
            WritePrivateProfileStringA(nullptr, nullptr, nullptr, ini.c_str());
            WritePrivateProfileStringA("ac2ap", "server", g_server.c_str(), ini.c_str());
            WritePrivateProfileStringA("ac2ap", "slot", g_slot.c_str(), ini.c_str());
            WritePrivateProfileStringA("ac2ap", "password", g_password.c_str(), ini.c_str());
        }
        if (ac2ap::overlay::g_skip_requested) {   // U pressed in-game
            ac2ap::overlay::g_skip_requested = false;
            logf("SKIPCINE (U) -> %s", ac2ap::game::skip_cinematic() ? "dispatched" : "no cinematic");
        }
        ac2ap::overlay::g_conn.connected = ap_authenticated;
        if (ac2ap::overlay::g_layout_dirty) {   // menu changed the corners -> persist
            ac2ap::overlay::g_layout_dirty = false;
            char b[8];
            _itoa(ac2ap::overlay::g_toast_corner, b, 10);
            WritePrivateProfileStringA("ac2ap", "toast_corner", b, ini.c_str());
            _itoa(ac2ap::overlay::g_status_corner, b, 10);
            WritePrivateProfileStringA("ac2ap", "status_corner", b, ini.c_str());
        }
        ac2ap::overlay::set_stats(stat_checks, stat_items);
        {   // push only the non-empty categories to the F9 breakdown
            const char* names[CAT_N]; int done[CAT_N], total[CAT_N]; int n = 0;
            for (int i = 0; i < CAT_N; i++)
                if (cat_total[i] > 0) { names[n] = CAT_NAMES[i]; done[n] = cat_done[i]; total[n] = cat_total[i]; n++; }
            ac2ap::overlay::set_cats(n, names, done, total);
        }
#endif

        // 0) health diagnostic: logs once the hook has captured the object
        {
            static bool logged = false;
            if (!logged) {
                uint32_t cur, mx;
                if (ac2ap::game::get_health(cur, mx)) {
                    logf("HEALTH captured by hook: cur=%u max=%u", cur, mx);
                    logged = true;
                }
            }
        }

        // 0a2) death-signal monitor (dev): with `hmon on`, log health cur/max/desync + a few
        //      bytes each time they change, to find the true natural-death signal (RE for #2).
        if (g_hmon) {
            uint32_t cur = 0, mx = 0;
            bool ok = ac2ap::game::get_health(cur, mx);
            uint8_t dz = ac2ap::game::is_desynced() ? 1 : 0;
            static uint32_t p_cur = 0xFFFFFFFF, p_mx = 0xFFFFFFFF; static uint8_t p_dz = 0xFF;
            if (ok && (cur != p_cur || mx != p_mx || dz != p_dz)) {
                logf("HMON cur=%u max=%u desync=%u", cur, mx, dz);
                p_cur = cur; p_mx = mx; p_dz = dz;
            }
        }

        // 0a3) give-handler hook: installed once the code is decrypted, then its records drained
        {
            static bool announced = false;
            if (!announced && ac2ap::inv::install_give_hook()) {
                logf("give-handler hook installed (handler @%08X)", (unsigned)ac2ap::inv::g_give_fn);
                announced = true;
            }
            // Warm the player-entity cache here: without a mission call to name it, finding it
            // is a ~2.6 s memory scan that would otherwise freeze the frame of the first weapon
            // or dye grant. Cheap once cached (one class + field check).
            // ponytail: rescans every 5 s while in game and unresolved; a load-event trigger if that ever costs.
            static DWORD warmed = 0;
            if (announced && GetTickCount() - warmed > 5000) {
                warmed = GetTickCount();
                ac2ap::inv::player_entity();
            }
        }
        {
            static LONG logged = 0;
            LONG n = ac2ap::inv::g_give_n;
            if (n - logged > 32) logged = n - 32;
            for (; logged < n; logged++) {
                const auto& r = ac2ap::inv::g_give_rec[logged % 32];
                logf("GIVE #%ld this=%08X(crc %08X) char=%08X(crc %08X) mode=%u count=%u extra=%u "
                     "slot=%08X forge=%08X cat=%d %s flag=%u ret=%u", (long)logged, (unsigned)r.self,
                     r.self_crc, (unsigned)r.character, r.character_crc, r.mode, r.count, r.extra,
                     r.slot, r.forge, (int)r.category, ac2ap::inv::category_name(r.category),
                     r.flag, r.ret);
            }
        }

        // 0b) file-based test trigger: scripts/AC2AP_cmd.txt holds a command
        //     ("sethp N", "tax N", "money N"), executed then the file is deleted.
        //     Dev tool to test traps/DeathLink without rebuilding.
        {
            std::string cmdfile = g_dir + "\\AC2AP_cmd.txt";
            std::ifstream cf(cmdfile);
            if (cf) {
                std::string op, s1, s2, s3;
                cf >> op >> s1 >> s2 >> s3;   // args via strtoul base 0: decimal or 0xHEX
                cf.close();
                unsigned long arg  = s1.empty() ? 0 : strtoul(s1.c_str(), nullptr, 0);
                unsigned long arg2 = s2.empty() ? 0 : strtoul(s2.c_str(), nullptr, 0);
                unsigned long arg3 = s3.empty() ? 0 : strtoul(s3.c_str(), nullptr, 0);
                auto dump40 = [&](uintptr_t addr) {
                    uint8_t buf[0x40] = {0};
                    if (!addr || !ac2ap::game::safe_read(addr, buf, sizeof(buf))) return false;
                    char hex[0x40 * 3 + 1]; int p = 0;
                    for (int i = 0; i < 0x40; i++) p += sprintf(hex + p, "%02X ", buf[i]);
                    logf("DUMPA %p : %s", (void*)addr, hex);
                    return true;
                };
                bool done = true;
                if (op == "sethp") done = ac2ap::game::set_health((uint32_t)arg);
                else if (op == "tax") done = ac2ap::game::tax_money((int)arg);
                else if (op == "money") done = ac2ap::game::add_money((int)arg);
                else if (op == "kill") done = ac2ap::game::kill_player();
                else if (op == "glyphs") {     // read-only: dump glyph puzzle solved state
                    logf("GLYPHS mgr=%08X", (unsigned)ac2ap::game::glyph_mgr());
                    int n = ac2ap::game::glyph_count();
                    char buf[64 * 8]; int p = 0; buf[0] = 0;
                    for (int i = 0; i < n && p < (int)sizeof(buf) - 8; i++)
                        p += sprintf(buf + p, "%d", ac2ap::game::glyph_solved(i) ? 1 : 0);
                    logf("GLYPHS count=%d solved=[%s]", n, buf);
                    done = n > 0;
                }
                else if (op == "objarr") {     // read-only: arrays of same-class objects
                    g_oa_n = 0;
                    ac2ap::game::scan_object_arrays([](uintptr_t a, size_t run, uint32_t vt) {
                        if (g_oa_n < 60) logf("OBJARR @%08X len=%zu vtable=%08X",
                                              (unsigned)a, run, vt);
                        g_oa_n++;
                    }, 8);
                    logf("OBJARR total=%d", g_oa_n);
                    done = true;
                }
                else if (op == "cine") {       // read-only: inspect the current cinematic
                    uintptr_t mgr = ac2ap::game::cine_mgr(), c = ac2ap::game::cine_current();
                    logf("CINE mgr=%08X current=%08X", (unsigned)mgr, (unsigned)c);
                    if (c) {
                        uint32_t vt = 0; ac2ap::game::rd32(c, vt);
                        logf("CINE vtable=%08X (rva %08X)", vt,
                             (unsigned)(vt - (uintptr_t)GetModuleHandleA(nullptr)));
                        dump40(c);
                        dump40(c + 0x40);
                    }
                    done = mgr != 0;
                }
                else if (op == "skipcine") {   // roadmap B: skip the current cinematic
                    done = ac2ap::game::skip_cinematic();
                    logf("SKIPCINE -> %s", done ? "dispatched" : "failed (not in a cinematic, or wrong build)");
                }
                else if (op == "haddr") {   // logs the health object -> HWBP target for the death-writer hunt
                    uintptr_t hp = ac2ap::game::resolve_health_addr();
                    logf("HADDR curHP@%08X (hwbp this addr)  obj@%08X",
                         (unsigned)hp, (unsigned)(hp ? hp - 0x58 : 0));
                    done = (hp != 0);
                }
                else if (op == "hmon") { g_hmon = (arg != 0) || s1.empty(); done = true;
                    logf("HMON %s", g_hmon ? "on" : "off"); }
                else if (op == "dlrecv") {   // simulate receiving a DeathLink (test buffering + focus-gating)
#ifdef AC2AP_WITH_AP
                    death_pending = true;
#endif
                    done = true;
                }
                else if (op == "noto") done = ac2ap::game::set_notoriety((float)arg / 100.0f);
                else if (op == "nnoto") done = ac2ap::game::call_set_notoriety((float)arg / 100.0f);  // native SetNotoriety
                else if (op == "smoke")  done = ac2ap::game::set_consumable(ac2ap::game::consumable::SMOKE, (uint32_t)arg);
                else if (op == "med")    done = ac2ap::game::set_consumable(ac2ap::game::consumable::MEDICINE, (uint32_t)arg);
                else if (op == "poison") done = ac2ap::game::set_consumable(ac2ap::game::consumable::POISON, (uint32_t)arg);
                else if (op == "bullet") done = ac2ap::game::set_consumable(ac2ap::game::consumable::BULLETS, (uint32_t)arg);
                else if (op == "poke")   // poke <slot> <offset> <val>: probes the unlock/capacity field
                    done = ac2ap::game::poke_consumable((uint32_t)arg, (uint32_t)arg2, (uint32_t)arg3);
                else if (op == "dump")   // read-only: dump 0x40 of the consumable container for slot 'arg'
                    done = dump40(ac2ap::game::resolve_consumable_container((uint32_t)arg));
                else if (op == "dumpa")  // read-only: dump 0x40 at an absolute address (0xHEX)
                    done = dump40((uintptr_t)arg);
                else if (op == "pokea")  // pokea <addr_hex> <val_hex>: absolute u32 write (weapon grant)
                    done = ac2ap::game::poke_abs((uintptr_t)arg, (uint32_t)arg2);
                else if (op == "sinit") {   // sinit <Mcand> [lo_hex] [hi_hex]: snapshot (bounded if lo/hi)
                    size_t cap = (size_t)(arg ? arg : 20) * 1000000u;
                    uintptr_t lo = arg2 ? (uintptr_t)arg2 : 0x10000;
                    uintptr_t hi = arg3 ? (uintptr_t)arg3 : 0xFFFF0000;
                    size_t n = ac2ap::game::scan_init(cap, lo, hi);
                    logf("SCAN init: %zu candidates (cap %zu, [%p,%p))", n, cap, (void*)lo, (void*)hi);
                }
                else if (op == "sfilter") { // sfilter <mode> [val]: 0=chg 1=unchg 2=inc 3=dec 4=eq(val)
                    size_t n = ac2ap::game::scan_filter((int)arg, (uint32_t)arg2);
                    const char* nm[] = {"changed","unchanged","increased","decreased","equals"};
                    logf("SCAN filter %s%s: %zu remaining",
                         (arg <= 4 ? nm[arg] : "?"), (arg == 4 ? "" : ""), n);
                }
                else if (op == "sdump") {   // logs the first 'arg' candidates (default 20)
                    size_t lim = arg ? arg : 20;
                    if (lim > ac2ap::game::g_scan_count) lim = ac2ap::game::g_scan_count;
                    char buf[64 * 22]; int p = 0;
                    for (size_t i = 0; i < lim && p < (int)sizeof(buf) - 24; i++)
                        p += sprintf(buf + p, "%08X=%u ", (unsigned)ac2ap::game::g_scan_addrs[i],
                                     ac2ap::game::g_scan_vals[i]);
                    logf("SCAN dump (%zu/%zu): %s", lim, ac2ap::game::g_scan_count, buf);
                }
                else if (op == "sfree") { ac2ap::game::scan_free(); logf("SCAN freed"); }
                else if (op == "modbase") {  // Animus Lock: module base + RVA of the active-mission slot
                    uintptr_t base = (uintptr_t)GetModuleHandleA(nullptr);
                    uint32_t mid = 0; ac2ap::game::rd32(0x02214B64, mid);
                    logf("MODBASE base=%p slot@0x02214B64 rva=0x%llX mission_active=0x%08X",
                         (void*)base, (unsigned long long)(0x02214B64 - base), mid);
                }
                else if (op == "find") {  // find <value_hex>: scan heap, log the addresses
                    uintptr_t hits[24];
                    int nh = ac2ap::game::scan_u32((uint32_t)arg, hits, 24);
                    char buf[24 * 11 + 1]; int p = 0;
                    for (int i = 0; i < nh; i++) p += sprintf(buf + p, "%08X ", (unsigned)hits[i]);
                    logf("FIND 0x%08lX : %d hits : %s", arg, nh, buf);
                }
                else if (op == "villa") {   // lists the villa buildings (building-ID + level)
                    uintptr_t v = ac2ap::game::resolve_villa_array();
                    if (!v) { logf("VILLA: array not found"); }
                    else {
                        char buf[64 * 20]; int p = 0;
                        for (int k = 0; k < 20 && ac2ap::game::villa_is_building(v + (uintptr_t)k * 0x18); k++) {
                            uint32_t lvl = 0, id = 0;
                            ac2ap::game::rd32(v + k * 0x18, lvl);
                            ac2ap::game::rd32(v + k * 0x18 + 0x14, id);
                            p += sprintf(buf + p, "%08X=L%u ", id, lvl);
                        }
                        logf("VILLA @%p : %s", (void*)v, buf);
                    }
                }
                else if (op == "hwbp") {   // hwbp <addr_hex>: hardware watchpoint on write (find writer EIPs)
                    done = ac2ap::game::hwbp_arm((uintptr_t)arg);
                    logf("HWBP arm @%08lX -> %s", arg, done ? "armed" : "failed");
                }
                else if (op == "hwbpdump") {  // logs distinct writer EIPs collected so far (+ RVA)
                    uintptr_t base = (uintptr_t)GetModuleHandleA(nullptr);
                    LONG n = ac2ap::game::g_hwbp_neips;
                    char buf[64 * 24]; int p = 0; buf[0] = 0;
                    for (LONG i = 0; i < n && p < (int)sizeof(buf) - 32; i++)
                        p += sprintf(buf + p, "%08X(rva %llX) ", (unsigned)ac2ap::game::g_hwbp_eips[i],
                                     (unsigned long long)(ac2ap::game::g_hwbp_eips[i] - base));
                    logf("HWBP writers (%ld): %s", n, buf);
                }
                else if (op == "hwbpoff") { ac2ap::game::hwbp_disarm(); logf("HWBP disarmed"); }
                else if (op == "notoobj") { // dumps the captured NotorietyManager (renegade-flag hunt)
                    uintptr_t o = (uintptr_t)ac2ap::game::g_noto_obj;
                    logf("NOTOOBJ = %p", (void*)o);
                    done = o ? dump40(o) : false;
                }
                else if (op == "villaall") {  // lists ALL villa-array copies (find the live one = the one that changes on renovate)
                    int nc = ac2ap::game::villa_list_all();
                    logf("VILLAALL: %d copies", nc);
                    for (int c = 0; c < nc; c++) {
                        auto& v = ac2ap::game::g_villa_copies[c];
                        char b[200]; int p = 0;
                        p += sprintf(b, "@%08X id0=%08X n=%d lvls=", (unsigned)v.base, v.first_id, v.n);
                        for (int k = 0; k < v.n && k < 32 && p < 180; k++) p += sprintf(b + p, "%u", v.lvl[k]);
                        logf("  %s", b);
                    }
                }
                else if (op == "bases") { // logs the inventory bases (weapon probe)
                    uintptr_t inv = 0, pdi = 0, m1 = 0;
                    uintptr_t bhv = ac2ap::game::resolve_inv_bases(&inv, &pdi, &m1);
                    if (!bhv) done = false;
                    else logf("BASES bhv=%p pInventory=%p PlayerDataItem=%p m1=%p",
                              (void*)bhv, (void*)inv, (void*)pdi, (void*)m1);
                }
                else if (op == "invlist") {   // read-only: the player's containers and items
                    uintptr_t cs[32];
                    int nc = ac2ap::inv::containers(cs, 32);
                    logf("INV logical=%08X containers=%d", (unsigned)ac2ap::inv::logical(), nc);
                    for (int i = 0; i < nc; i++) {
                        uint32_t cat = 0, lvl = 0, cur = 0;
                        ac2ap::game::rd32(cs[i] + 0x08, cat);
                        ac2ap::game::rd32(cs[i] + 0x0C, lvl);
                        ac2ap::game::rd32(cs[i] + 0x10, cur);
                        ac2ap::inv::Item its[96];
                        int ni = ac2ap::inv::items(cs[i], its, 96);
                        logf("INV [%2d] %08X cat=%u %s level=%u count=%u list=%d", i, (unsigned)cs[i],
                             cat, ac2ap::inv::category_name(cat), lvl, cur, ni);
                        for (int k = 0; k < ni; k++)
                            logf("INV        forge=%08X sub=%u price=%u settings=%08X",
                                 its[k].forge, its[k].sub, its[k].price, (unsigned)its[k].settings);
                    }
                    done = true;   // read-only: report and consume, even out of game
                }
                else if (op == "invfind") {   // invfind <forge_hex>: resolve an item, owned or not
                    uintptr_t slot = ac2ap::inv::find_slot((uint32_t)arg);
                    ac2ap::inv::Item it{};
                    if (slot && ac2ap::inv::read_item(slot, it)) {
                        uintptr_t c = ac2ap::inv::container_for(it.category);
                        logf("INVFIND %08lX: slot=%08X settings=%08X cat=%u %s sub=%u price=%u owned=%d",
                             arg, (unsigned)slot, (unsigned)it.settings, it.category,
                             ac2ap::inv::category_name(it.category), it.sub, it.price,
                             c ? (int)ac2ap::inv::owns(c, it.settings) : -1);
                    } else logf("INVFIND %08lX: no InventoryItemSettings with that id is loaded", arg);
                }
                else if (op == "invgive") {   // invgive <forge_hex> [flag]: the game's own give handler
                    char note[200];
                    bool in_frame = false;
                    int r = ac2ap::inv::give((uint32_t)arg, (uint8_t)arg2, note, sizeof(note), &in_frame);
                    logf("INVGIVE %08lX -> %s%s%s (%s)", arg, ac2ap::inv::result_name(r),
                         note[0] ? " - " : "", note, in_frame ? "in frame" : "worker thread");
                    done = r != ac2ap::inv::NOT_IN_GAME;
                }
                else if (op == "trapdisarm") {   // trapdisarm [seconds]: fire the Disarm Trap (test)
                    done = disarm_start();
                    if (done && arg && !g_disarm.forges.empty()) {   // shorter timer for a test
                        g_disarm.until = (long long)time(nullptr) + (long long)arg;
                        save_disarm();
                    }
                    logf("TRAPDISARM -> %zu weapon(s) held, back at +%llds", g_disarm.forges.size(),
                         g_disarm.forges.empty() ? 0LL : g_disarm.until - (long long)time(nullptr));
                }
                else if (op == "reconcile") {    // reconcile <forge_hex>: the on-connect re-check
                    char note[200];
                    int r = ac2ap::inv::reconcile((uint32_t)arg, note, sizeof(note));
                    logf("RECONCILE %08lX -> %s%s%s", arg, ac2ap::inv::result_name(r),
                         note[0] ? " - " : "", note);
                    done = r != ac2ap::inv::NOT_IN_GAME;
                }
                else if (op == "invtake") {   // invtake <forge_hex> [flag]: give handler, mode 1 (take)
                    char note[200];
                    bool in_frame = false;
                    int r = ac2ap::inv::take((uint32_t)arg, (uint8_t)(s2.empty() ? 1 : arg2), note,
                                             sizeof(note), &in_frame);
                    logf("INVTAKE %08lX -> %s%s%s (%s)", arg, ac2ap::inv::result_name(r),
                         note[0] ? " - " : "", note, in_frame ? "in frame" : "worker thread");
                    done = r != ac2ap::inv::NOT_IN_GAME;
                }
                else if (op == "invhook") {   // give-handler hook status + player entity; "invhook 1" forces the memory scan
                    ac2ap::inv::install_give_hook();
                    logf("INVHOOK handler=%08X hooked=%d calls=%ld last_this=%08X entity=%08X%s",
                         (unsigned)ac2ap::inv::g_give_fn, ac2ap::inv::g_give_orig != nullptr,
                         (long)ac2ap::inv::g_give_n, (unsigned)ac2ap::inv::g_give_this,
                         (unsigned)ac2ap::inv::player_entity(arg != 0), arg ? " (scan)" : "");
                }
                else if (op == "invgrant" || op == "invdrop") {   // <forge_hex>: native add / remove
                    char note[200];
                    bool in_frame = false;
                    int r = op == "invgrant"
                        ? ac2ap::inv::grant((uint32_t)arg, note, sizeof(note), &in_frame)
                        : ac2ap::inv::drop((uint32_t)arg, note, sizeof(note), &in_frame);
                    logf("%s %08lX -> %s%s%s (%s)", op == "invgrant" ? "INVGRANT" : "INVDROP", arg,
                         ac2ap::inv::result_name(r), note[0] ? " - " : "", note,
                         in_frame ? "in frame" : "worker thread");
                    done = r != ac2ap::inv::NOT_IN_GAME;
                }
                else logf("unknown cmd: %s", op.c_str());
                logf("cmd '%s %lu' -> %s", op.c_str(), arg, done ? "OK" : "out-of-game, retry");
                if (done) DeleteFileA(cmdfile.c_str());
            }
        }

        // 1) AP network
#ifdef AC2AP_WITH_AP
        if (ap) {
            ap->poll();
            // Keep checks in `pending` until the SERVER acknowledges them, and retry otherwise.
            // A websocket can die silently (a hosted room dropped by NAT/idle timeout - which a
            // LAN server never shows): LocationChecks then vanishes with no error, and apclientpp
            // only queues while it *knows* it is disconnected. Clearing `pending` right after the
            // send therefore lost those checks until the next reconnect resync - players reported
            // "checks only register when I reconnect".
            if (ap_authenticated && !pending.empty()) {
                static size_t last_sent = 0;
                static ULONGLONG last_send_at = 0;
                static ULONGLONG retry_in = 10000;   // grows while nothing gets acked
                std::set<int64_t> acked = ap->get_checked_locations();
                size_t before = pending.size();
                // Drop anything this slot cannot have. AC2AP_map.txt lists every category, but a
                // seed only contains the ones the player enabled, so detection can queue locations
                // that simply do not exist for them. The server ignores those, they are never
                // acknowledged, and the retry below would then re-send them every 10 s forever
                // (seen in a report: 586 checks resent endlessly against a 351-location seed).
                pending.erase(std::remove_if(pending.begin(), pending.end(),
                                             [&](int64_t id) {
                                                 return acked.count(id) != 0 ||
                                                        (!seed_locs.empty() && !seed_locs.count(id));
                                             }),
                              pending.end());
                if (pending.size() != before) {
                    save_pending(pending);
                    if (pending.size() < last_sent) last_sent = pending.size();
                    retry_in = 10000;                // acks flowing again -> back to fast retry
                    logf("AP: %zu checks acked by server, %zu still pending",
                         before - pending.size(), pending.size());
                }
                // The stale-state wipe has to happen before a single check leaves. In v0.1.9 it
                // lived in the resync block further down, which runs later in the same pass, so a
                // queue left over from a previous seed was flushed to the new room FIRST and
                // cleared afterwards: connecting to a fresh room instantly sent 32 checks from a
                // previous playthrough. Order matters more than the wipe itself.
                // Only decided once the seed is actually known; an empty one is retried.
                const std::string seed_now = ap_authenticated ? ap->get_seed() : std::string();
                if (!seed_checked && !seed_now.empty()) {
                    seed_checked = true;
                    const std::string prev = load_seed_id();
                    if (seed_now != prev) {
                        // v0.1.8 and older never wrote AC2AP_seed.txt, and updating mid-seed is
                        // what the equipment release invites. No seed on record but items
                        // already applied is therefore the SAME seed far more often than not:
                        // keep the applied index, or everything received so far is applied
                        // again (florins twice, every trap fired a second time). Equipment is
                        // re-checked on connect anyway, so nothing is lost if it was a new one.
                        const bool first_record = prev.empty() && applied_index >= 0;
                        logf("AP: %s -> clearing %zu queued checks and the seen set%s",
                             first_record ? "first seed on record" : "seed changed", pending.size(),
                             first_record ? ", keeping the applied items" : "");
                        seen.clear();          save_seen(seen);
                        pending.clear();       save_pending(pending);
                        last_sent = 0;
                        if (!first_record) { applied_index = -1; save_applied_index(applied_index); }
                        counted_state.clear(); save_counted_state(counted_state);
                        save_seed_id(seed_now);
                        if (!first_record)
                            ac2ap::overlay::toast("New seed - previous progress state cleared",
                                                  IM_COL32(230, 220, 130, 255), 4000);
                    }
                }
                ULONGLONG now = GetTickCount64();
                bool fresh = pending.size() > last_sent;      // new checks -> send at once
                if (fresh) retry_in = 10000;
                // Never flush the queue while the save we watch is missing. A queue is evidence
                // of progress in ONE playthrough; with no save to check it against, the client is
                // blind, and that is exactly how a player who deliberately switched save ended up
                // sending 32 checks from a previous game into a brand-new room. The checks are
                // kept, not dropped: they go out once a save is found again.
                bool save_alive = GetFileAttributesA(g_save_path.c_str()) != INVALID_FILE_ATTRIBUTES;
                if (!save_alive && !pending.empty() && now - last_send_at > 30000) {
                    last_send_at = now;
                    logf("AP: holding %zu queued checks - save not found at %s",
                         pending.size(), g_save_path.c_str());
                }
                if (save_alive && !pending.empty() && (fresh || now - last_send_at > retry_in)) {
                    last_send_at = now;
                    last_sent = pending.size();
                    std::list<int64_t> l(pending.begin(), pending.end());
                    ap->LocationChecks(l);
                    logf("AP: %zu LocationChecks sent (awaiting ack)", pending.size());
                    // Back off to at most one retry per minute. The server only broadcasts
                    // locations it did NOT already have, so a lost ack for a check it already
                    // registered would otherwise retry forever; a reconnect settles it, since
                    // the Connected packet carries the full checked list.
                    if (!fresh && retry_in < 60000) retry_in *= 2;
                }
            }
        }
#endif

        // 1a) DeathLink: death detection (send) + applying a received death
#ifdef AC2AP_WITH_AP
        if (ap && ap_authenticated && death_link) {
            static ULONGLONG last_emit = 0;      // shared debounce, hook + fallback (BUG-006)
            auto emit_death = [&](const char* how) {
                ULONGLONG now = GetTickCount64();
                if (now - last_emit <= 15000) return;
                if (dl_applied_at && now - dl_applied_at <= 10000) return;  // echo of an applied death
                last_emit = now;
                ap->Bounce({{"time", ap->get_server_time()},
                            {"cause", "Ezio has desynchronized"},
                            {"source", g_slot}}, {}, {}, {"DeathLink"});
                logf("AP: DeathLink emitted (Ezio died, %s)", how);
            };
            // PRIMARY: SetHealth hook (HWBP + Ghidra, 19/07). A real death calls
            // SetHealth(hp < 0) - catches every death, including instant falls the
            // 250 ms poll misses. Filtered to Ezio's health object in the detour.
            static bool sh_logged = false;
            if (ac2ap::game::install_sethealth_hook() && !sh_logged) {
                logf("SetHealth hook installed (death detection)");
                sh_logged = true;
            }
            if (InterlockedExchange(&ac2ap::game::g_death_hook_flag, 0)) {
                if (!death_pending) emit_death("SetHealth hook");
            }
            {   // DIAG: does SetHealth(hp<0) fire for OTHER entities (guard kills)?
                static LONG prev_any = 0;
                LONG a = ac2ap::game::g_death_hook_any;
                if (a != prev_any) { logf("DIAG SetHealth hp<0 call #%ld (any entity)", a); prev_any = a; }
            }
            // FALLBACK (kept in case the hook could not install - wrong build/prologue):
            // Ezio at low HP, then the health object gets INVALIDATED (max leaves the
            // plausible range) = real death, not the survivable 0-HP warning (issue #2).
            uint32_t cur = 0, max = 0;
            bool valid = ac2ap::game::get_health(cur, max) && max >= 1 && max <= 200;
            if (valid) {
                prev_desync = (cur <= 4);
            } else if (prev_desync && !death_pending) {
                prev_desync = false;
                emit_death("object invalidated");
            }
        } else {
            // death_link off/disconnected: drop any stale hook flag so it can't fire later
            InterlockedExchange(&ac2ap::game::g_death_hook_flag, 0);
        }
        // Apply a received/pending death only while the game is FOCUSED (outside the death_link
        // gate so the `dlrecv` debug cmd can drive it): unfocused = paused, and the desync byte
        // written then is wiped on resume, so the death was lost (friend's unfocused report).
        // Buffered in death_pending until the player refocuses.
        if (death_pending && ac2ap::game::is_game_focused()) {
            if (ac2ap::game::kill_player()) {
                logf("DeathLink applied: Ezio killed (focused)");
                death_pending = false;
                dl_applied_at = GetTickCount64(); // suppress the echo (the engine may route the
                                                  // applied death through SetHealth(hp<0) too)
                prev_desync = false;                // not "armed" -> don't emit our own applied death
            }
        }
#endif

        // 1a-bis) Templar Grip: clamp notoriety to the current floor. Vanilla lowering
        // (posters/heralds/officials) still works above the floor; below it, the value
        // snaps back next tick. No-op while out of game (resolve fails cleanly).
#ifdef AC2AP_WITH_AP
        if (ap && ap_authenticated && grip_enabled && laying_low_done) {
            float floor = grip_start - 0.25f * (float)grip_indexes.size();
            // Never clamp up to the renegade-trigger level (meter 1.0). Capping below it means
            // the clamp stays INERT while the player is actually renegade (cur == 1.0 > cap),
            // instead of re-pinning 1.0 every tick and re-firing the renegade animation
            // (the buggy behavior at floor 1.0). The forced-renegade tier isn't achievable via
            // the meter anyway - see docs/design-notoriety.md (state is guard-AI driven).
            const float GRIP_CAP = 0.90f;
            if (floor > GRIP_CAP) floor = GRIP_CAP;
            if (floor > 0.001f) {
                float cur;
                if (ac2ap::game::get_notoriety(cur) && cur < floor) {
                    ac2ap::game::set_notoriety(floor);
                    static bool logged_grip = false;
                    if (!logged_grip) {
                        logf("Templar Grip: notoriety clamped to floor %.2f (%zu grip items)",
                             floor, grip_indexes.size());
                        logged_grip = true;
                    }
                }
            }
        }
#endif

        // 1a-ter) Disarm Trap timer, and equipment the save lost. Every 2 s is plenty, and
        // both stay off the hot path of check detection.
        if (GetTickCount64() >= next_inv_tick) {
            next_inv_tick = GetTickCount64() + 2000;
            disarm_tick();
            // The on-connect equipment re-check shipped in v0.1.11 is OFF. Its premise was
            // wrong: the weapon and armour containers hold what Ezio CARRIES, not everything
            // he was ever given - a sword replaced by a newer one leaves the list, as with a
            // purchase. So every launch it found the same items "missing" (26 for one player,
            // 11 of them weapons) and gave them all back at once through the give handler,
            // which equips each one: eleven weapon swaps within a second at load, then the game
            // crashed - every launch, a crash loop. reconcile_todo is never filled now; the
            // `reconcile` debug command keeps the function reachable for further study.
            if (!reconcile_todo.empty() && ac2ap::inv::logical()) {
                if (!reconcile_prefetched) {
                    std::vector<uint32_t> v(reconcile_todo.begin(), reconcile_todo.end());
                    ac2ap::inv::prefetch_slots(v.data(), (int)v.size());
                    reconcile_prefetched = true;
                }
                for (auto it = reconcile_todo.begin(); it != reconcile_todo.end();) {
                    uint32_t f = *it;
                    if (disarmed(f)) { it = reconcile_todo.erase(it); continue; }  // the trap returns it
                    char note[200];
                    int r = ac2ap::inv::reconcile(f, note, sizeof(note));
                    if (r == ac2ap::inv::NOT_IN_GAME) { ++it; continue; }       // later
                    if (r == ac2ap::inv::GRANTED)
                        logf("Equipment %08X was missing from the inventory - given back (%s)", f, note);
                    it = reconcile_todo.erase(it);
                }
            }
        }

        // 1b) apply received items, in order, with resume
        while (!item_queue.empty()) {
            auto [idx, item] = item_queue.front();
            if (idx <= applied_index) {           // already applied (resync/reconnect)
                // No re-check of these on connect any more (v0.1.11 did one, see below).
                item_queue.erase(item_queue.begin());
                continue;
            }
            if (!apply_item(item)) break;         // player not in-game -> retry next tick
#ifdef AC2AP_WITH_AP
            // Receiving a grip item is felt immediately: notoriety drops to the new floor.
            // (Otherwise the player would stay at the old level until tearing posters.)
            if (grip_enabled && laying_low_done && item == item_ids::PROGRESSIVE_TEMPLAR_GRIP) {
                float nf = grip_start - 0.25f * (float)grip_indexes.size();
                if (nf < 0.0f) nf = 0.0f;
                ac2ap::game::set_notoriety(nf);
                logf("Templar Grip: floor lowered to %.2f, notoriety set to it", nf);
            }
#endif
            logf("item %lld applied (index %d)", (long long)item, idx);
            applied_index = idx;
            save_applied_index(applied_index);
            item_queue.erase(item_queue.begin());
        }

        // 1c) glyph puzzles: RAM-only (they leave no trace in the save), so poll them here
        //     rather than in the save-change path. Solved state comes from the same place the
        //     Animus Database reads it; dedup goes through `seen` like every other check.
        {
            auto git = counted.find("GLYPH");
            if (git != counted.end()) {
                int gn = ac2ap::game::glyph_count();
                if (gn > (int)git->second.size()) gn = (int)git->second.size();
                for (int i = 0; i < gn; i++) {
                    int64_t loc = git->second[i];
                    if (!loc) continue;
                    ac2ap::RecordKey gk{REC_GLYPH, (uint32_t)i};
                    if (seen.count(gk) || !ac2ap::game::glyph_solved(i)) continue;
                    // Glyphs are read from RAM, so they are detected whether or not the seed
                    // has them. Announcing "Checked: Glyph #n" to a player whose YAML has
                    // glyphs OFF is pure confusion - one reported it as the glyph handing out
                    // codex checks. Mark it seen so it is not re-evaluated, and stay quiet.
                    if (!seed_locs.empty() && !seed_locs.count(loc)) { seen.insert(gk); continue; }
                    seen.insert(gk);
                    save_seen(seen);
                    pending.push_back(loc);
                    mark_done(loc);
                    logf("CHECK GLYPH #%d -> location AP %lld", i + 1, (long long)loc);
#ifdef AC2AP_WITH_AP
                    if (ap && ap_authenticated)
                        ac2ap::overlay::toast("Checked: " + ap->get_location_name(loc, ap->get_game()),
                                              IM_COL32(210, 210, 210, 255), 4000);
#endif
                }
            }
        }

        // 2) has the save changed?
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExA(g_save_path.c_str(), GetFileExInfoStandard, &fad))
            continue;
        if (CompareFileTime(&fad.ftLastWriteTime, &last_mtime) == 0 && !first_pass && !resync_pending)
            continue;
        Sleep(300);  // let the game finish writing

        std::vector<uint8_t> buf;
        if (!read_file(g_save_path, buf)) continue;
        last_mtime = fad.ftLastWriteTime;

        auto counts = ac2ap::parse_records(buf.data(), buf.size());
        if (!laying_low_done && counts.count({ac2ap::REC_MISSION, MISSION_LAYING_LOW})) {
            laying_low_done = true;
            logf("Laying Low completed - Templar Grip floor can apply from now on");
        }
        auto fresh = ac2ap::unseen_keys(seen, counts);

        // Victory: if the goal mission record is present in the save, tell the server the seed
        // is won. Checked on every scan (incl. baseline) so it fires even if the goal was
        // completed before connecting. Sent once per session; harmless if the server already knows.
#ifdef AC2AP_WITH_AP
        if (ap && ap_authenticated && goal_id && !goal_sent) {
            for (const auto& [k, n] : counts) {
                if (k.id == goal_id) {
                    ap->StatusUpdate(APClient::ClientStatus::GOAL);
                    logf("AP: GOAL reached (goal mission %08X) -> StatusUpdate sent", goal_id);
                    ac2ap::overlay::toast("Goal complete! In Bocca al Lupo",
                                          IM_COL32(255, 215, 90, 255), 10000);
                    goal_sent = true;
                    break;
                }
            }
        }
#endif

        // current counts of the "by count" collectibles
        int cur_vp = ac2ap::count_distinct_of_type(counts, ac2ap::REC_VIEWPOINT);
        int cur_codex = ac2ap::count_codex(counts);
        int cur_feather = (int)ac2ap::read_type_counter(
            buf.data(), buf.size(), ac2ap::REC_FEATHER_COUNTER, 0x52);

        if (first_pass) {
            // baseline: existing state considered already processed (records AND counters)
            // size helps diagnose support cases: a real save is tens of KB; a near-empty
            // one (a few KB, records ~1) means the wrong slot/file is being watched.
            logf("baseline: %zu (type,id), viewpoints=%d feathers=%d, save size=%zu bytes",
                 counts.size(), cur_vp, cur_feather, buf.size());
            for (const auto& k : fresh) seen.insert(k);
            // presence baseline: already-collected collectibles = already processed (no flood)
            for (const auto& [id, apid] : presence)
                if (buf_has_u32(buf, id)) seen.insert({REC_PRESENCE, id});
            save_seen(seen);
            if (counted_state.find("VIEWPOINT") == counted_state.end())
                counted_state["VIEWPOINT"] = cur_vp;
            if (counted_state.find("CODEX") == counted_state.end())
                counted_state["CODEX"] = cur_codex;
            if (counted_state.find("FEATHER") == counted_state.end())
                counted_state["FEATHER"] = cur_feather;
            save_counted_state(counted_state);
            first_pass = false;
            continue;
        }

#ifdef AC2AP_WITH_AP
        // Resync on connect: (re)send every check already done in this save, so the counter is
        // retroactive and the server receives all past checks (needed on a fresh seed / after a
        // server state loss). Idempotent: the server ignores locations it already has, and seen.txt
        // still suppresses re-toasting. Runs once per connect.
        if (resync_pending && ap && ap_authenticated) {
            resync_pending = false;

            // Locations this save proves done (all categories, before the seed filter).
            std::set<int64_t> locs;
            for (const auto& [k, cnt] : counts) {
                auto it = id_map.find(k.id);
                if (it != id_map.end()) locs.insert(it->second);
            }
            for (const auto& [id, apid] : presence)
                if (buf_has_u32(buf, id)) locs.insert(apid);
            auto resync_counted = [&](const char* cat, int count) {
                auto it = counted.find(cat);
                if (it == counted.end()) return;
                for (int i = 0; i < count && i < (int)it->second.size(); i++)
                    if (it->second[i]) locs.insert(it->second[i]);
            };
            resync_counted("VIEWPOINT", cur_vp);
            resync_counted("FEATHER", cur_feather);

            // The server tells us every location for our slot: missing + checked = the seed's
            // locations (respects the YAML). Totals/done are computed against THAT, so disabled
            // categories don't appear. done = server-checked + our save-detected ones in the seed
            // (covers a fresh seed the server hasn't recorded yet).
            std::set<int64_t> checked = ap->get_checked_locations();
            std::set<int64_t> seed = ap->get_missing_locations();
            seed.insert(checked.begin(), checked.end());
            std::set<int64_t> done = checked;
            for (auto id : locs) if (seed.count(id)) done.insert(id);

            seed_locs = seed;          // used to drop checks this slot cannot have
            for (int i = 0; i < CAT_N; i++) { cat_total[i] = 0; cat_done[i] = 0; }
            for (auto id : seed) { int c = cat_of(id); if (c >= 0) cat_total[c]++; }
            done_locs.clear();
            for (auto id : done) if (done_locs.insert(id).second) { int c = cat_of(id); if (c >= 0) cat_done[c]++; }
            stat_checks = (int)done.size();

            for (auto id : locs) pending.push_back(id);   // re-send (idempotent) to sync the server
            logf("AP: resync -> seed=%zu locs, done=%zu, %zu (re)sent",
                 seed.size(), done.size(), locs.size());
        }
#endif

        bool queued = false;
        for (const auto& k : fresh) {
            logf("CHECK %s type=%016llX id=%08X", type_name(k.type),
                 (unsigned long long)k.type, k.id);
            seen.insert(k);
            auto it = id_map.find(k.id);
            if (it != id_map.end()) {
                pending.push_back(it->second);
                queued = true;
                mark_done(it->second);
                logf("  -> location AP %lld queued", (long long)it->second);
#ifdef AC2AP_WITH_AP
                if (ap && ap_authenticated) {
                    std::string loc = ap->get_location_name(it->second, ap->get_game());
                    ac2ap::overlay::toast("Checked: " + loc, IM_COL32(210, 210, 210, 255), 4000);
                }
#endif
            }
        }
        // PRESENCE detection (chests/statues): ID present in the save = collected
        for (const auto& [id, apid] : presence) {
            ac2ap::RecordKey pk{REC_PRESENCE, id};
            if (seen.count(pk)) continue;
            if (!buf_has_u32(buf, id)) continue;
            seen.insert(pk);
            pending.push_back(apid);
            queued = true;
            mark_done(apid);
            logf("CHECK PRESENCE id=%08X -> location AP %lld", id, (long long)apid);
        }
        save_seen(seen);

        // "by count" detection: send the locations from the 1st to the Nth collected
        auto send_counted = [&](const char* cat, int count) {
            auto it = counted.find(cat);
            if (it == counted.end()) return;
            int& sent = counted_state[cat];
            for (int i = sent; i < count && i < (int)it->second.size(); i++) {
                if (it->second[i]) {
                    pending.push_back(it->second[i]);
                    queued = true;
                    mark_done(it->second[i]);
                    logf("CHECK %s #%d -> location AP %lld", cat, i + 1,
                         (long long)it->second[i]);
                }
            }
            if (count > sent) sent = count;
        };
        // VIEWPOINT STILL DISABLED (BUG-005 still open): type 0xB3195056E38B5102
        // is NOT viewpoint-exclusive. Analysis: 40 ids over 18 prefixes, incl. 0x4549D89E
        // (TOMB range) -> generic "discovery/completion" type (tombs/missions/events).
        // The counter explodes (2 real syncs -> +13 false). Over-counting. Re-identify the real
        // viewpoint discriminant (DataBlocks ADB_Viewpoint extraction?) before re-enabling.
        (void)cur_vp;
        // CODEX by count: ranges 0x4658D3xx/0x45B9E6xx = codex-ONLY (verified against catalog),
        // bounded and reliable (7 collected ids, no contamination). Nth page = "Codex Page #N".
        // Codex: per-page flags from the save (see read_codex_flags). Replaces the old
        // count-based send, which silently stopped firing once the transient record count
        // dipped below its previous maximum.
        {
            auto cit = counted.find("CODEX");
            uint8_t cflags[ac2ap::CODEX_PAGES];
            if (cit != counted.end() && ac2ap::read_codex_flags(buf.data(), buf.size(), cflags)) {
                for (int i = 0; i < ac2ap::CODEX_PAGES && i < (int)cit->second.size(); i++) {
                    int64_t loc = cit->second[i];
                    if (!cflags[i] || !loc) continue;
                    ac2ap::RecordKey ck{REC_CODEX, (uint32_t)i};
                    if (seen.count(ck)) continue;
                    seen.insert(ck);
                    save_seen(seen);
                    pending.push_back(loc);
                    queued = true;
                    mark_done(loc);
                    logf("CHECK CODEX #%d -> location AP %lld", i + 1, (long long)loc);
                }
            }
        }
        // FEATHER disabled: the feather counter is not reliably identified
        // (record 5B6A6F41/25620DBE unchanged between 4 and 5 feathers; in-place change
        // buried in the noise). Re-enable after a clean isolated lab (LIM-002). cur_feather
        // kept for diagnostics but NOT sent (avoids false positives).
        (void)cur_feather;
        save_counted_state(counted_state);

        if (queued) save_pending(pending);
    }
    return 0;
}

} // namespace

// The ASI loader also runs inside the launcher and the Uplay helper processes that live next to
// the game (UbisoftGameLauncher, UplayWebCore, ...), and each of those would spin up a full second
// client: measured 17 startups in a single launch, all fighting over the same state files, the
// same command file and the same server connection - which is also why debug reads came back as
// zeroes, since whichever process grabbed the command first had no game memory in it.
// Only the game process should run the client.
inline bool host_is_game() {
    char path[MAX_PATH] = {0};
    if (!GetModuleFileNameA(nullptr, path, MAX_PATH)) return false;
    const char* exe = strrchr(path, '\\');
    exe = exe ? exe + 1 : path;
    return _stricmp(exe, "AssassinsCreedIIGame.exe") == 0;
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        if (!host_is_game()) return TRUE;   // loaded into a launcher/helper: stay out of the way
        g_dir = module_dir(inst);
        g_log = fopen((g_dir + "\\AC2AP.log").c_str(), "a");
        HANDLE t = CreateThread(nullptr, 0, worker, nullptr, 0, nullptr);
        if (t) CloseHandle(t);
    }
    return TRUE;
}
