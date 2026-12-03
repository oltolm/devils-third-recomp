// Shader tour (DT_SHADER_TOUR=1, in development): plays through the story's levels by itself, so the renderer records
// (and later precompiles) the pipelines they use. For each chapter it starts the chapter as the title menu would, then
// walks its rooms: a room is the set of Kismet-streamed sublevels <map>_rNNN_<part> (cinema, effect, event, lights,
// props, terrain). Each room is loaded and shown on its own, and the player, invulnerable and held in place (no
// physics), is put at up to a few navigation points of the room, looking around. Between rooms the last one is unloaded
// and collected (the guest heap holds only a few rooms). Cutscenes play for a moment and are skipped. Shaders compile
// in the frame that needs them, and frames are not paced. When the last chapter is done the game exits.
#include "shader_tour.h"

#include "game_patches.h"
#include "game_ui.h"
#include "guest.h"
#include "log.h"
#include "settings.h"
#include "ue3.h"
#include "assets/coalesced.h"
#include "host/input.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace shader_tour
{
namespace
{
constexpr uint32_t LevelActors = 0x40;  // ULevel::Actors (TArray<AActor*>)
// Shaders compile in the frame that needs them during the tour (graphics.async_shaders off), so a view is complete
// after a few frames (occlusion queries hide some draws for a frame or two).
constexpr int SpotsPerRoom = 6, Directions = 4, TicksPerDirection = 6;
constexpr int CutsceneTicks = 60;  // a cutscene plays this long before the tour skips it

struct Vec
{
    float x = 0, y = 0, z = 0;
};

struct Room
{
    std::string name;                   // s_01gtm_r100
    std::vector<uint32_t> streaming;    // its LevelStreamingKismet objects
};

enum class Phase { Off, WaitFrontEnd, Starting, Rooms, Done };

struct Tour
{
    Phase phase = Phase::Off;
    std::vector<std::string> chapters;  // ChapterN sections of the game's chapter list
    size_t chapter = 0;
    uint32_t world = 0;                 // the WorldInfo the rooms belong to
    uint32_t previousWorld = 0;         // the one the chapter was started from (until it is gone)
    std::vector<Room> rooms;
    std::vector<uint32_t> others;       // the map's other Kismet-streamed levels (sound, extras: left to the game)
    size_t room = 0;
    int roomTicks = 0;                  // since the room finished loading
    uint64_t roomAsked = 0;             // when the room was asked for (SDL_GetTicks)
    bool clearing = false;              // the last room is being unloaded and collected before the next is loaded
    int clearTicks = 0;
    std::vector<Vec> spots;
    size_t spot = 0;
    int spotTicks = 0;
    int waitTicks = 0;
    int cutsceneTicks = 0;
    uint64_t startedAt = 0;
    uint64_t chapterAsked = 0;          // when the chapter was started (SDL_GetTicks)
    bool chapterRetried = false;        // it did not start in time and was started again
} gTour;

uint32_t Engine_World(uint32_t engine) { return ue3::Call(engine, "GetCurrentWorldInfo").value_or(0); }

uint32_t PlayerController(uint32_t world) { return world ? ue3::Call(world, "GetALocalPlayerController").value_or(0) : 0; }

std::vector<uint32_t> StreamingLevels(uint32_t world)
{
    std::vector<uint32_t> out;
    const auto p = ue3::FindProperty(world, "StreamingLevels");
    if (!p)
        return out;
    const uint32_t data = guest::Read32(p->address), count = guest::Read32(p->address + 4);
    for (uint32_t i = 0; i < count && i < 4096; i++)
        if (const uint32_t s = guest::Read32(data + i * 4))
            out.push_back(s);
    return out;
}

void Show(uint32_t streaming, bool on)
{
    ue3::SetBool(streaming, "bShouldBeLoaded", on);
    ue3::SetBool(streaming, "bShouldBeVisible", on);
}

// The rooms of the current map, from the package names of its Kismet-streamed levels (s_01gtm_r100_event -> room
// s_01gtm_r100).
void FindRooms(Tour& t)
{
    t.rooms.clear(), t.others.clear();
    std::map<std::string, size_t> byName;
    for (uint32_t s : StreamingLevels(t.world))
    {
        if (!ue3::IsA(s, "LevelStreamingKismet"))
            continue;
        const auto package = ue3::FindProperty(s, "PackageName");
        const std::string name = package ? ue3::NameString(guest::Read32(package->address), guest::Read32(package->address + 4)) : "";
        const size_t r = name.rfind("_r");
        const size_t part = r == std::string::npos ? std::string::npos : name.find('_', r + 2);
        if (part == std::string::npos)
        {
            t.others.push_back(s);
            continue;
        }
        const std::string room = name.substr(0, part);
        auto [it, added] = byName.emplace(room, t.rooms.size());
        if (added)
            t.rooms.push_back({ room, {} });
        t.rooms[it->second].streaming.push_back(s);
    }
    // Levels shared by rooms (s_05hsp_r100r200_props) are shown with each of the rooms they name that the map has.
    const auto tag = [](const std::string& room) { return room.substr(room.rfind('_') + 1); };  // r100r200
    std::vector<bool> merged(t.rooms.size());
    for (size_t i = 0; i < t.rooms.size(); i++)
    {
        const std::string rs = tag(t.rooms[i].name);
        if (rs.size() <= 4 || rs.size() % 4 != 0)
            continue;
        for (size_t j = 0; j < t.rooms.size(); j++)
            if (const std::string b = tag(t.rooms[j].name); b.size() == 4)
                for (size_t k = 0; k < rs.size(); k += 4)
                    if (rs.compare(k, 4, b) == 0)
                    {
                        t.rooms[j].streaming.insert(t.rooms[j].streaming.end(), t.rooms[i].streaming.begin(), t.rooms[i].streaming.end());
                        merged[i] = true;
                    }
    }
    for (size_t i = t.rooms.size(); i-- > 0;)
        if (merged[i])
            t.rooms.erase(t.rooms.begin() + i);
    std::string list;
    for (const Room& r : t.rooms)
        list += " " + r.name.substr(r.name.rfind('_') + 1) + "(" + std::to_string(r.streaming.size()) + ")";
    dtlog::Important("[tour] %s: %zu rooms:%s; %zu other streamed levels\n", t.chapters[t.chapter].c_str(), t.rooms.size(),
        list.c_str(), t.others.size());
}

Vec Location(uint32_t actor)
{
    Vec v;
    if (const auto p = ue3::FindProperty(actor, "Location"))
    {
        v.x = std::bit_cast<float>(guest::Read32(p->address));
        v.y = std::bit_cast<float>(guest::Read32(p->address + 4));
        v.z = std::bit_cast<float>(guest::Read32(p->address + 8));
    }
    return v;
}

// Where to stand in a room: its navigation points (paths, cover, spawn points), spread out (each next one the farthest
// from those taken).
// A room without any (some keep their paths elsewhere) is seen from its other actors: lights, meshes, triggers.
std::vector<Vec> Spots(const Room& room)
{
    std::vector<Vec> all, others;
    for (uint32_t s : room.streaming)
    {
        const uint32_t level = ue3::GetObject(s, "LoadedLevel").value_or(0);
        if (!level)
            continue;
        const uint32_t actors = guest::Read32(level + LevelActors), count = guest::Read32(level + LevelActors + 4);
        for (uint32_t i = 0; i < count && i < 100000; i++)
            if (const uint32_t a = guest::Read32(actors + i * 4))
            {
                const Vec v = Location(a);
                (ue3::IsA(a, "NavigationPoint") ? all : others).push_back(v);
            }
    }
    if (all.empty())
        std::erase_if(others, [](const Vec& v) { return v.x == 0 && v.y == 0 && v.z == 0; }), all = std::move(others);
    std::vector<Vec> out;
    if (all.empty())
        return out;
    out.push_back(all[0]);
    std::vector<float> nearest(all.size(), 1e30f);
    while (int(out.size()) < SpotsPerRoom)
    {
        size_t best = 0;
        for (size_t i = 0; i < all.size(); i++)
        {
            const Vec& o = out.back();
            const float d = std::hypot(all[i].x - o.x, all[i].y - o.y, all[i].z - o.z);
            nearest[i] = std::min(nearest[i], d);
            if (nearest[i] > nearest[best])
                best = i;
        }
        if (nearest[best] < 200)  // (2 m: the rest are close to those taken)
            break;
        out.push_back(all[best]);
    }
    return out;
}

void Place(uint32_t world, const Vec& at, int direction)
{
    const uint32_t pc = PlayerController(world);
    const uint32_t pawn = pc ? ue3::GetObject(pc, "Pawn").value_or(0) : 0;
    if (!pawn)
        return;
    ue3::SetBool(pc, "bGodMode", true);
    ue3::Call(pawn, "SetPhysics", { int32_t(0) });  // PHYS_None: no falling while rooms come and go
    const Vec v{ at.x, at.y, at.z + 100 };
    const auto r = ue3::Call(pawn, "SetLocation", { ue3::Arg::MakeVector(v.x, v.y, v.z) });
    if (!r || !*r)
        if (const auto loc = ue3::FindProperty(pawn, "Location"))
        {
            guest::Write32(loc->address, std::bit_cast<uint32_t>(v.x));
            guest::Write32(loc->address + 4, std::bit_cast<uint32_t>(v.y));
            guest::Write32(loc->address + 8, std::bit_cast<uint32_t>(v.z));
        }
    if (const auto rot = ue3::FindProperty(pc, "Rotation"))
    {
        guest::Write32(rot->address, uint32_t(-2048));  // pitch: a little down (65536 = a turn)
        guest::Write32(rot->address + 4, uint32_t(direction * 65536 / Directions));
    }
}

bool StartChapter(Tour& t, uint32_t world)
{
    const std::string& name = t.chapters[t.chapter];
    const std::string map = assets::coalesced::Value("", name + " DevilsThirdUIDataProvider_SpChapter", "MapName");
    const size_t q = map.find('?');
    const std::string command = "start SP_GAME_P?ChapterMap=" + map.substr(0, q) + (q == std::string::npos ? "" : map.substr(q)) +
                                "?game=DevilsThirdGame.D3GameInfoSingle?ChapterName=" + name;
    const uint32_t pc = PlayerController(world);
    if (!pc || !ue3::Call(pc, "ConsoleCommand", { ue3::Arg::MakeString(command) }))
        return false;
    dtlog::Important("[tour] %s: %s\n", name.c_str(), map.c_str());
    t.previousWorld = world, t.world = 0, t.rooms.clear(), t.room = 0, t.waitTicks = 0, t.clearing = false;
    t.chapterAsked = SDL_GetTicks();
    t.phase = Phase::Starting;
    return true;
}

void NextChapter(Tour& t, uint32_t world)
{
    if (++t.chapter >= t.chapters.size())
    {
        dtlog::Important("[tour] done in %.0f s\n", double(SDL_GetTicks() - t.startedAt) / 1000.0);
        t.phase = Phase::Done;
        SDL_Event e{};
        e.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&e);
        return;
    }
    if (!StartChapter(t, world))  // (no player controller: the watchdog moves on to the next chapter)
        dtlog::Important("[tour] %s could not be started\n", t.chapters[t.chapter].c_str()), t.chapterAsked = SDL_GetTicks(),
            t.phase = Phase::Starting, t.previousWorld = world;
}
} // namespace

void Tick(uint32_t engine)
{
    Tour& t = gTour;
    if (t.phase == Phase::Off)
    {
        static bool checked = false;
        if (std::exchange(checked, true) || !getenv("DT_SHADER_TOUR"))
            return;
        for (int n = 1; n <= 20; n++)
            if (!assets::coalesced::Value("", "Chapter" + std::to_string(n) + " DevilsThirdUIDataProvider_SpChapter", "MapName").empty())
                t.chapters.push_back("Chapter" + std::to_string(n));
        if (const char* only = getenv("DT_SHADER_TOUR_CHAPTER"))
            t.chapters = { std::string("Chapter") + only };
        settings::Override("gameplay.skip_any_cutscene", "1");
        settings::Override("graphics.async_shaders", "off");  // a view is complete in the frame it is first drawn
        settings::Override("display.vsync", "immediate");
        settings::Override("display.fps_cap", "0");
        game_patches::SetFrameRateCap(0);
        t.startedAt = SDL_GetTicks();
        t.phase = Phase::WaitFrontEnd;
        dtlog::Important("[tour] %zu chapters\n", t.chapters.size());
    }
    if (t.phase == Phase::Done)
        return;
    const uint32_t world = Engine_World(engine);
    const game_ui::State ui = game_ui::Current();
    if (t.phase == Phase::Starting && game_ui::CutsceneOrMovie())
        t.chapterAsked = SDL_GetTicks();  // (an opening movie or cutscene can run past the limit: not counted)
    if (t.phase == Phase::Starting && SDL_GetTicks() - t.chapterAsked > 60000)  // (60 s: give up on the chapter)
    {
        dtlog::Important("[tour] %s did not start: %s, %s, world %s\n", t.chapters[t.chapter].c_str(), game_ui::Name(ui),
            game_ui::CutsceneOrMovie() ? "cutscene or movie" : "no cutscene", world == t.previousWorld ? "unchanged" : "new");
        if (std::exchange(t.chapterRetried, true))
            t.chapterRetried = false, NextChapter(t, world);
        else if (!StartChapter(t, world))
            t.chapterAsked = SDL_GetTicks();
        return;
    }

    // Cutscenes and movies: a moment of each (their pipelines), then skipped. Other prompts: A now and then.
    if (game_ui::CutsceneOrMovie())
    {
        if (++t.cutsceneTicks > CutsceneTicks && t.cutsceneTicks % 30 == 0)
            host::input::Inject(host::input::VpadA, 4);
        return;
    }
    t.cutsceneTicks = 0;
    if (ui == game_ui::State::Busy)
    {
        if (++t.waitTicks % 60 == 0)
            host::input::Inject(host::input::VpadA, 4);
        return;
    }

    switch (t.phase)
    {
    case Phase::WaitFrontEnd:
        if (ui == game_ui::State::FrontEnd && ++t.waitTicks > 120)
            StartChapter(t, world);
        break;
    case Phase::Starting:
        // The new map is up once the world has changed and play has run a moment.
        if (ui != game_ui::State::Gameplay || world == t.previousWorld || ++t.waitTicks < 60)
            break;
        t.world = world, t.chapterRetried = false;
        FindRooms(t);
        t.room = 0, t.roomTicks = 0, t.roomAsked = 0, t.spots.clear();
        t.phase = t.rooms.empty() ? (NextChapter(t, world), t.phase) : Phase::Rooms;
        break;
    case Phase::Rooms:
    {
        if (ui != game_ui::State::Gameplay || world != t.world)
            break;
        // Only this room's levels (and the map's own) are loaded; the game's Kismet may ask for others meanwhile.
        // (a level shared by several rooms is listed in each: shown if the current room has it)
        const Room* current = t.clearing || t.room >= t.rooms.size() ? nullptr : &t.rooms[t.room];
        for (const Room& r : t.rooms)
            for (uint32_t s : r.streaming)
                Show(s, current && std::find(current->streaming.begin(), current->streaming.end(), s) != current->streaming.end());
        // Between rooms: none loaded, then a full garbage collection, which frees the unloaded levels.
        if (t.clearing)
        {
            const bool any = std::any_of(t.rooms.begin(), t.rooms.end(), [](const Room& r) {
                return std::any_of(r.streaming.begin(), r.streaming.end(),
                    [](uint32_t s) { return ue3::GetObject(s, "LoadedLevel").value_or(0) != 0; });
            });
            if (any && ++t.clearTicks < 600)
                break;
            if (t.clearTicks >= 0)
                ue3::Call(world, "ForceGarbageCollection", { true }), t.clearTicks = -10;
            else if (++t.clearTicks == 0)
                t.clearing = false;
            break;
        }
        const Room& room = t.rooms[t.room];
        if (t.spots.empty())
        {
            const bool loaded = std::all_of(room.streaming.begin(), room.streaming.end(),
                [](uint32_t s) { return ue3::GetObject(s, "LoadedLevel").value_or(0) != 0; });
            if (!t.roomAsked)
                t.roomAsked = SDL_GetTicks();
            if (!loaded)
            {
                if (SDL_GetTicks() - t.roomAsked > 20000)  // (20 s: give up on the room)
                {
                    std::string missing;
                    for (uint32_t s : room.streaming)
                        if (!ue3::GetObject(s, "LoadedLevel").value_or(0))
                            if (const auto p = ue3::FindProperty(s, "PackageName"))
                                missing += " " + ue3::NameString(guest::Read32(p->address), guest::Read32(p->address + 4));
                    dtlog::Important("[tour] %s did not load:%s\n", room.name.c_str(), missing.c_str());
                    t.roomTicks = 0, t.roomAsked = 0, t.room++, t.clearing = true, t.clearTicks = 0;
                }
                break;
            }
            if (++t.roomTicks < 30)  // (loaded: a moment for it to settle)
                break;
            t.spots = Spots(room), t.spot = 0, t.spotTicks = 0;
            dtlog::Important("[tour] %s: %zu spots\n", room.name.c_str(), t.spots.size());
            if (t.spots.empty())
                t.spots.push_back({});  // (nothing to stand at: the room is still drawn from where the player is)
        }
        const int direction = t.spotTicks / TicksPerDirection;
        if (direction < Directions)
        {
            if (t.spotTicks % TicksPerDirection == 0)
                Place(world, t.spots[t.spot], direction);
            t.spotTicks++;
            break;
        }
        t.spotTicks = 0;
        if (++t.spot < t.spots.size())
            break;
        t.spots.clear(), t.roomTicks = 0, t.roomAsked = 0, t.clearing = true, t.clearTicks = 0;
        if (++t.room >= t.rooms.size())
            NextChapter(t, world);
        break;
    }
    default:
        break;
    }
    if (t.room >= t.rooms.size() && t.phase == Phase::Rooms)
        NextChapter(t, world);
}
} // namespace shader_tour
