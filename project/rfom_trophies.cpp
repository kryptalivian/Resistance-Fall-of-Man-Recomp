// Resistance: Fall of Man PC port: trophy notifications, the same as the Resistance 2 / 3 ports.
//
// The retail game has no trophy support (it predates PS3 trophies: the ELFs don't import
// sceNpTrophy and the disc has no TROPDIR), so on an unmodified copy this never fires. It is
// here so a game or mod that does unlock trophies through the runtime's sceNpTrophy HLE gets
// the same behaviour as R2 / R3. The HLE records unlocks (gamedata\trophies\<comm id>.json);
// this hooks it (g_trophy_unlock_hook) to:
//   - name the trophy from TROPHY.TRP (gamefiles\PS3_GAME\TROPDIR\<comm id>_00\TROPHY.TRP),
//   - mirror the unlock list to %USERPROFILE%\Saved Games\Resistance Fall of Man\trophies.json,
//   - log "[trophy] unlocked #N <name>" and show a PS3-style pop-up (port_trophy_popup.h; drawn
//     inside the swap chain, rsx_osd.inc). PORT_TROPHY_STYLE=old (or RFOM_TROPHY_STYLE=old): the
//     older toast with the grade badge. RFOM_TROPHY_TOAST=0 turns the notification off,
//   - never announce a trophy that the Saved Games record already has,
//   - award the platinum once every trophy that counts towards it is unlocked.
//
// Fan-made achievements are awarded by live hooks in the lifted game routines. PROFILE.SAV is read
// once at startup only to establish a silent baseline; it is never polled as an unlock source.
// PORT_TROPHY_TEST=1: a few seconds after start-up, one sample pop-up per grade.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlobj.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include "rfom_trophy_data.h"
#include "rfom_achievements.h"
#include "port_trophy_popup.h"
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

extern "C" int (*volatile g_trophy_unlock_hook)(const char* comm_id, int trophy_id, const unsigned char* unlocked, unsigned count);
extern "C" const char* ppu_vfs_root;
extern "C" void rfpf_toast(const char* title, const char* text, char badge);
extern "C" void rfpf_trophy(const char* line1, const char* name, char grade);
extern "C" unsigned long long rfpf_trophy_ticket(const char* line1, const char* name, char grade);
extern "C" unsigned long long rfpf_toast_ticket(const char* title, const char* text, char badge);
extern "C" int rfpf_toast_shown(unsigned long long ticket);

namespace {

std::mutex s_mtx;
std::string s_loaded_comm;
std::vector<rft::Trophy> s_list;
std::string s_title;

struct PendingAchievement { std::string name; unsigned long long ticket; };
std::mutex s_achievement_mtx;
std::set<std::string> s_achievement_seen, s_achievement_pending;
std::vector<PendingAchievement> s_achievement_notices;
bool s_skill_flags[rfach::NUM_SKILL] = {};
bool s_chapter_flags[rfach::NUM_CHAPTERS] = {};
int s_skill_count = 0;
bool s_superhuman_done = false;
bool s_achievement_baseline_ready = false;

std::string saved_games_dir();
std::string profile_path();
unsigned long long announce_achievement(const rfach::Achievement&, bool);

std::string achievement_record_path()
{
    return saved_games_dir() + "\\achievements_announced.txt";
}

void save_achievement_record_locked()
{
    const std::string path = achievement_record_path();
    SHCreateDirectoryExA(nullptr, saved_games_dir().c_str(), nullptr);
    const std::string tmp = path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return;
    for (const auto& name : s_achievement_seen) fprintf(f, "%s\n", name.c_str());
    fclose(f);
    MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}

void achievement_baseline()
{
    if (FILE* f = fopen(achievement_record_path().c_str(), "rb")) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            std::string name = line;
            while (!name.empty() && (name.back() == '\n' || name.back() == '\r')) name.pop_back();
            if (!name.empty()) s_achievement_seen.insert(name);
        }
        fclose(f);
    }
    rfach::Profile p;
    if (rfach::load(profile_path().c_str(), p)) {
        for (int i = 0; i < rfach::NUM_SKILL; ++i) {
            s_skill_flags[i] = p.bit[i] && rfach::kSkillLevel[i] >= 0;
            s_skill_count += s_skill_flags[i] ? 1 : 0;
        }
        for (int i = 0; i < rfach::NUM_CHAPTERS; ++i)
            s_chapter_flags[i] = p.chapters[0][i] >= 0 || p.chapters[1][i] >= 0;
        s_superhuman_done = p.bit[rfach::BIT_SUPERHUMAN_DONE];
        fprintf(stderr, "[achievement] live tracker baseline loaded silently (%d skill points)\n", s_skill_count);
    } else {
        fprintf(stderr, "[achievement] live tracker starting from a new profile\n");
    }
}

std::vector<rfach::Achievement> achievement_definitions()
{
    rfach::Profile empty;
    for (int s = 0; s < 2; ++s)
        for (int c = 0; c < rfach::NUM_CHAPTERS; ++c) empty.chapters[s][c] = -1;
    return rfach::evaluate(empty);
}

void award_achievement_locked(size_t index)
{
    const auto defs = achievement_definitions();
    if (index >= defs.size()) return;
    const auto& a = defs[index];
    if (s_achievement_seen.count(a.name) || s_achievement_pending.count(a.name)) return;
    const char* toast_setting = getenv("RFOM_TROPHY_TOAST");
    if (toast_setting && *toast_setting == '0') {
        s_achievement_seen.insert(a.name);
        save_achievement_record_locked();
        fprintf(stderr, "[achievement] live trigger recorded silently: %s\n", a.name);
        return;
    }
    const unsigned long long ticket = announce_achievement(a, false);
    if (!ticket) return;
    s_achievement_pending.insert(a.name);
    s_achievement_seen.insert(a.name);
    save_achievement_record_locked();
    s_achievement_notices.push_back({a.name, ticket});
    fprintf(stderr, "[achievement] live trigger queued: %s\n", a.name);
}

void award_platinum_if_complete_locked()
{
    const auto defs = achievement_definitions();
    if (defs.size() != 19) return;
    for (size_t i = 0; i < 18; ++i)
        if (!s_achievement_seen.count(defs[i].name) && !s_achievement_pending.count(defs[i].name)) return;
    award_achievement_locked(18);
}

void live_achievement_skill(unsigned index)
{
    std::lock_guard<std::mutex> lock(s_achievement_mtx);
    if (index == rfach::BIT_SUPERHUMAN_DONE) {
        if (!s_superhuman_done) {
            s_superhuman_done = true;
            award_achievement_locked(17);
            award_platinum_if_complete_locked();
        }
        return;
    }
    if (index >= rfach::NUM_SKILL || rfach::kSkillLevel[index] < 0 || s_skill_flags[index]) return;
    const int before = s_skill_count;
    s_skill_flags[index] = true;
    const int after = ++s_skill_count;
    static const int thresholds[] = {1, 5, 10, 20, 30, 43};
    for (unsigned i = 0; i < sizeof(thresholds) / sizeof(thresholds[0]); ++i)
        if (before < thresholds[i] && after >= thresholds[i]) award_achievement_locked(11 + i);
    award_platinum_if_complete_locked();
}

void live_achievement_chapter(unsigned chapter)
{
    std::lock_guard<std::mutex> lock(s_achievement_mtx);
    if (chapter >= rfach::NUM_CHAPTERS || s_chapter_flags[chapter]) return;
    s_chapter_flags[chapter] = true;
    award_achievement_locked(chapter);
    award_platinum_if_complete_locked();
}

std::string saved_games_dir()
{
    PWSTR p = nullptr;
    std::string out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_SavedGames, 0, nullptr, &p)) && p) {
        char b[MAX_PATH * 3];
        if (WideCharToMultiByte(CP_UTF8, 0, p, -1, b, sizeof b, nullptr, nullptr) > 0) out = b;
    }
    if (p) CoTaskMemFree(p);
    if (out.empty()) { const char* u = getenv("USERPROFILE"); out = std::string(u ? u : ".") + "\\Saved Games"; }
    out += "\\Resistance Fall of Man";
    return out;
}

void load(const char* comm)
{
    if (s_loaded_comm == comm) return;
    s_loaded_comm = comm;
    const std::string root = ppu_vfs_root && *ppu_vfs_root ? ppu_vfs_root : "gamefiles";
    std::string trp = root + "/PS3_GAME/TROPDIR/" + comm + "_00/TROPHY.TRP";
    if (GetFileAttributesA(trp.c_str()) == INVALID_FILE_ATTRIBUTES)
        trp = std::string("gamefiles/PS3_GAME/TROPDIR/") + comm + "_00/TROPHY.TRP";
    if (rft::load_trp(trp.c_str(), s_list, &s_title))
        fprintf(stderr, "[trophy] %zu trophies (%s) from %s\n", s_list.size(), s_title.c_str(), trp.c_str());
    else
        fprintf(stderr, "[trophy] %s not readable: unlocks are recorded without names\n", trp.c_str());
    const std::string sg = saved_games_dir() + "\\trophies.json";
    rft::merge_json_times(sg.c_str(), s_list);
    // only the Saved Games record decides "already earned": the runtime's own record has just
    // been written with this unlock
}

int hook(const char* comm_id, int id, const unsigned char* unlocked, unsigned count)
{
    std::lock_guard<std::mutex> lk(s_mtx);
    load(comm_id ? comm_id : "");
    std::vector<int> toast;
    const int plat = rft::on_unlock(s_list, id, unlocked, count, (long long)time(nullptr), toast);

    const std::string dir = saved_games_dir();
    SHCreateDirectoryExA(nullptr, dir.c_str(), nullptr);
    rft::write_json((dir + "\\trophies.json").c_str(), s_title.empty() ? "Resistance: Fall of Man" : s_title.c_str(),
                    comm_id ? comm_id : "", s_list);

    const char* e = getenv("RFOM_TROPHY_TOAST");
    const bool show = !(e && *e == '0');
    if (toast.empty()) fprintf(stderr, "[trophy] #%d already earned (Saved Games record), not announced again\n", id);
    for (int tid : toast) {
        const rft::Trophy* tr = nullptr;
        for (auto& x : s_list) if (x.id == tid) tr = &x;
        char head[96];
        snprintf(head, sizeof head, "%s trophy unlocked", tr ? rft::grade_name(tr->grade) : "Trophy");
        std::string body = tr ? tr->name : "Trophy #" + std::to_string(tid);
        if (tr && !tr->detail.empty()) body += " \xE2\x80\x94 " + tr->detail;
        fprintf(stderr, "[trophy] unlocked #%d %s (%s)\n", tid, tr ? tr->name.c_str() : "",
                tr ? rft::grade_name(tr->grade) : "?");
        if (!show) continue;
        if (ptp::style_old("RFOM")) rfpf_toast(head, body.c_str(), tr ? tr->grade : 'B');
        else rfpf_trophy("You have earned a trophy.", tr ? tr->name.c_str() : body.c_str(), tr ? tr->grade : 'B');
    }
    return plat;
}

// ---- the fan-made achievements, in game ----
// The pop-up's ticket (rfpf_toast_shown), 0 = not queued (queue full).
unsigned long long announce_achievement(const rfach::Achievement& a, bool test)
{
    fprintf(stderr, "[achievement] %s%s (%s)\n", test ? "test: " : "earned ", a.name, rft::grade_name(a.grade));
    if (ptp::style_old("RFOM")) {
        char head[96];
        snprintf(head, sizeof head, "%s achievement unlocked", rft::grade_name(a.grade));
        return rfpf_toast_ticket(head, (std::string(a.name) + " \xE2\x80\x94 " + a.detail).c_str(), a.grade);
    }
    return rfpf_trophy_ticket("You have earned an achievement.", a.name, a.grade);
}

std::string profile_path()
{
    const char* gd = getenv("PS3_GAMEDATA_ROOT");   // set by the port at start-up
    return std::string(gd && *gd ? gd : "gamedata") + "\\dev_hdd0\\home\\00000001\\savedata\\BCUS98107_PROFILE\\PROFILE.SAV";
}

DWORD WINAPI achievement_thread(void*)
{
    Sleep(4000);
    if (ptp::test_on()) {   // PORT_TROPHY_TEST=1: one of each grade; test pops are not recorded
        for (char g : { 'B', 'S', 'G', 'P' })
            for (const auto& a : achievement_definitions())
                if (a.grade == g) { announce_achievement(a, true); break; }
    }
    const char* e = getenv("RFOM_TROPHY_TOAST");
    if (e && *e == '0') return 0;
    for (;;) {
        Sleep(250);
        std::lock_guard<std::mutex> lock(s_achievement_mtx);
        for (size_t i = 0; i < s_achievement_notices.size();) {
            const auto notice = s_achievement_notices[i];
            if (rfpf_toast_shown(notice.ticket)) {
                s_achievement_pending.erase(notice.name);
                s_achievement_notices.erase(s_achievement_notices.begin() + i);
            } else ++i;
        }
    }
}

struct TrophyInit {
    TrophyInit()
    {
        g_trophy_unlock_hook = hook;
        if (HANDLE h = CreateThread(nullptr, 0, achievement_thread, nullptr, 0, nullptr)) CloseHandle(h);
    }
} s_init;

} // namespace

extern "C" void rfom_live_achievement_baseline(void)
{
    std::lock_guard<std::mutex> lock(s_achievement_mtx);
    if (s_achievement_baseline_ready) return;
    achievement_baseline();
    s_achievement_baseline_ready = true;
}

extern "C" void rfom_live_achievement_skill(unsigned index) { live_achievement_skill(index); }
extern "C" void rfom_live_achievement_chapter(unsigned chapter) { live_achievement_chapter(chapter); }
