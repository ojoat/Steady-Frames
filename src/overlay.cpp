/*
 * Performance overlay: shows where each frame's time goes while you play.
 * It also switches the speed fixes on and off. Those should change only the
 * speed, never what happens in the level.
 *
 * How it works: there is one "current bucket". Entering a timed function
 * switches the bucket, leaving it switches back. Every moment of the frame is
 * therefore charged to exactly one bucket, and the buckets add up to the frame.
 *
 * This is the main file. Everything that connects the mod to the game is here,
 * in the "Hooks" part at the end. The other files each do one job:
 *
 *   move_objects.hpp   fast moves (F4): the game's move loop, with less waiting for memory
 *   parallel_move.hpp  fast moves (F4): the same loop, split across CPU cores
 *   workers.hpp        the helper threads that parallel_move and fast_search use
 *   fast_search.hpp    fast search (F5): skips objects that are off screen
 *   delay.hpp          delayed update (F6): spreads the work over two frames
 *   fast_color.hpp     fast colors (F7): passes colors on to sprites
 *   waste.hpp          only measures: counts work that could be skipped
 *   sampler.hpp/.cpp   only measures: finds slow spots, off unless DEEP_PROFILE is true
 *
 * Some words that are used everywhere:
 *   physics step  one update of the level's movement. A frame can have none, one or more.
 *   layer         the game's object for the level being played (GJBaseGameLayer).
 *                 PlayLayer is the more specific version for normal play.
 *   visibility    the game's work of finding and updating the objects on screen
 *   section       the level is divided into a grid, and each square is a section.
 *                 Every section has a list of the objects in it.
 */
#include "delay.hpp"
#include "fast_color.hpp"
#include "fast_search.hpp"
#include "parallel_move.hpp"
#include "sampler.hpp"
#include "waste.hpp"

#include <Geode/Geode.hpp>
#include <Geode/modify/CCDisplayLinkDirector.hpp>
#include <Geode/modify/CCEGLView.hpp>
#include <Geode/modify/CCTextureAtlas.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GJEffectManager.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Geode/ui/OverlayManager.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <unordered_map>
#include <vector>

using namespace geode::prelude;

// An unnamed namespace is C++'s version of marking everything `static` in a .c file.
namespace {

// Frames that take longer than these are counted in the overlay and the log.
constexpr double GOAL_MS = 1000.0 / 480.0;    // slower than 480 FPS
constexpr double MINIMUM_MS = 1000.0 / 240.0; // slower than 240 FPS

// Finds hot spots and wasted work. Slows the game a little, so it's off unless
// something new needs investigating.
constexpr bool DEEP_PROFILE = false;

// The move trigger fix: several CPU cores and prefetching. F4 switches it.
bool g_fastMoves = true;
long long g_fastObjects = 0; // moved while it was on

// The faster search for on-screen objects. F5 switches it. In check mode (in the
// mod's settings) the game does everything itself, and we only look for
// mistakes ours would make.
enum SearchMode : int { SEARCH_OFF, SEARCH_CHECK, SEARCH_ON };
bool g_fastSearch = true;
bool g_checkSearch = false;

// F4 turns off this one too, so it always goes back to the game's own code.
SearchMode searchMode() {
    if (!g_fastMoves || !g_fastSearch) return SEARCH_OFF;
    return g_checkSearch ? SEARCH_CHECK : SEARCH_ON;
}

// The parts a frame's time is divided into. BUCKET_COUNT comes last, so its value
// is the number of buckets.
enum Bucket : int {
    LOGIC,       // the rest of the game update, not covered below
    PLAYER,      // player movement
    COLLISION,   // checking what the player touches
    TRIGGERS,    // the trigger step itself, not covered below
    MOVES,       // working out what move triggers should do
    MOVE_LOOP,   // moving the objects: the part fast moves (F4) speeds up
    ROTATIONS,   // rotate, scale and follow triggers
    AREA,        // area triggers
    EFFECTS,     // timers behind pulses, alpha, counters...
    COLORS,      // working out color channels
    CAMERA,
    PARTICLES,
    SHADERS,     // preparing shader triggers
    POST_UPDATE, // the level's end-of-update step
    VIS_BEFORE,  // preparing visibility
    VISIBILITY,  // choosing and updating on-screen objects
    DRAW_PREP,   // walking the scene and working out sprite corners
    DRAW_SUBMIT, // handing the sprites to OpenGL
    OTHER,       // the rest of the game loop
    PRESENT,     // showing the frame: waiting for the GPU or V-Sync
    IDLE,        // outside the game loop: mostly the FPS limiter
    BUCKET_COUNT
};

// The names in the overlay and the log, in the same order as above.
constexpr std::array<char const*, BUCKET_COUNT> BUCKET_NAMES = {
    "Logic: rest", "Logic: player", "Collisions", "Trigger step", "Move: setup", "Move: objects",
    "Rotate/scale", "Area triggers", "Effect timers", "Colors", "Camera", "Particles",
    "Shader setup", "Post update", "Visibility: prep", "Visibility: main",
    "Draw: prepare", "Draw: submit", "Other", "Present/GPU wait", "Idle/FPS cap",
};

// ---------------------------------------------------------------- CPU timing

using Clock = std::chrono::steady_clock;
using Times = std::array<double, BUCKET_COUNT>; // like double[BUCKET_COUNT]

Bucket g_current = IDLE;
Clock::time_point g_lastMark = Clock::now();
Times g_frame{};
int g_frameDrawCalls = 0;
int g_frameSteps = 0;    // physics steps run in this frame
int g_frameVisCalls = 0; // times visibility ran in this frame
int g_frameMoved = 0;    // objects moved by triggers in this frame

// Charge the time since the last call to the current bucket, then switch.
void switchTo(Bucket next) {
    auto now = Clock::now();
    g_frame[g_current] += std::chrono::duration<double, std::milli>(now - g_lastMark).count();
    g_lastMark = now;
    g_current = next;
}

// C has no equivalent of this. The constructor runs where the variable is
// declared, and the destructor (~) runs automatically when the function ends,
// whichever `return` is taken. So the bucket is always restored.
//
// Example: `Timed timer(COLORS);` at the top of a function charges the whole
// function to COLORS. If it calls another timed function, that one's time goes to
// its own bucket instead, and COLORS continues when it returns.
struct Timed {
    Bucket previous;
    explicit Timed(Bucket bucket) : previous(g_current) { switchTo(bucket); }
    ~Timed() { switchTo(previous); }
};

// ---------------------------------------------------------------- CPU speed

// Always the same amount of work, a few microseconds long. If it takes longer
// than usual, the CPU itself was running slower at that moment.
double measureCpuSpeed() {
    static volatile unsigned sink = 1; // volatile: the compiler must not skip it
    auto start = Clock::now();
    unsigned x = sink;
    for (int i = 0; i < 4000; i++) x = x * 1664525u + 1013904223u;
    sink = x;
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

// Some CPUs mix fast and power-saving cores. Marks which ones are not the fastest.
std::array<bool, 256> findSlowCores() {
    std::array<bool, 256> slow{};
    ULONG size = 0;
    GetSystemCpuSetInformation(nullptr, 0, &size, GetCurrentProcess(), 0);
    std::vector<unsigned char> buffer(size);
    if (size == 0 || !GetSystemCpuSetInformation(
            reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()),
            size, &size, GetCurrentProcess(), 0)) {
        return slow;
    }
    int fastest = 0;
    for (int pass = 0; pass < 2; pass++) { // first find the fastest, then compare
        for (ULONG at = 0; at < size;) {
            auto info = reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data() + at);
            int speed = info->CpuSet.EfficiencyClass;
            if (pass == 0) fastest = std::max(fastest, speed);
            else if (info->CpuSet.Group == 0) {
                slow[info->CpuSet.LogicalProcessorIndex] = speed < fastest;
            }
            at += info->Size;
        }
    }
    return slow;
}

bool onSlowCore() {
    static auto const slow = findSlowCores(); // runs only the first time
    return slow[GetCurrentProcessorNumber() % slow.size()];
}

// ---------------------------------------------------------------- Statistics

// Everything measured about one frame.
struct Frame {
    Times buckets{};
    double totalMs = 0.0;
    int drawCalls = 0;
    double speedTestUs = 0.0;
    bool slowCore = false;
    int steps = 0;
    int visCalls = 0;
    int moved = 0;
};

// Totals for a group of frames.
struct Sums {
    Times buckets{};
    double totalMs = 0.0;
    double drawCalls = 0.0;
    double speedTestUs = 0.0;
    double slowCore = 0.0;
    double steps = 0.0;
    double visCalls = 0.0;
    double moved = 0.0;
    double frames = 0.0;

    void add(Frame const& frame) {
        for (int i = 0; i < BUCKET_COUNT; i++) buckets[i] += frame.buckets[i];
        totalMs += frame.totalMs;
        drawCalls += frame.drawCalls;
        speedTestUs += frame.speedTestUs;
        slowCore += frame.slowCore;
        steps += frame.steps;
        visCalls += frame.visCalls;
        moved += frame.moved;
        frames += 1.0;
    }
    // Add a fraction of another group: 1.0 adds all of it.
    void addPart(Sums const& other, double part) {
        for (int i = 0; i < BUCKET_COUNT; i++) buckets[i] += other.buckets[i] * part;
        totalMs += other.totalMs * part;
        drawCalls += other.drawCalls * part;
        speedTestUs += other.speedTestUs * part;
        slowCore += other.slowCore * part;
        steps += other.steps * part;
        visCalls += other.visCalls * part;
        moved += other.moved * part;
        frames += other.frames * part;
    }
    double average(double sum) const { return frames > 0.0 ? sum / frames : 0.0; }
    // Fair even if one run moved more objects than another.
    double nsPerMovedObject() const {
        return moved > 0.0 ? buckets[MOVE_LOOP] * 1e6 / moved : 0.0;
    }
};

// Groups frames by duration in 0.01 ms steps, so finding the slowest 1% never
// needs to store or sort every frame.
struct Histogram {
    static constexpr int BINS = 5000; // the last one holds everything over 50 ms
    // std::vector is an array that calls malloc and free for you. This is too
    // big to be copied through the stack.
    std::vector<Sums> bins = std::vector<Sums>(BINS);
    double frames = 0.0;

    void add(double sortByMs, Frame const& frame) {
        int bin = std::clamp(static_cast<int>(sortByMs * 100.0), 0, BINS - 1);
        bins[bin].add(frame);
        frames += 1.0;
    }

    // Everything about the slowest 1% of frames, added together.
    Sums slowestOnePercent() const {
        Sums result;
        double left = std::max(1.0, frames / 100.0);
        for (int i = BINS - 1; i >= 0 && left > 0.0; i--) {
            if (bins[i].frames == 0.0) continue;
            double take = std::min(bins[i].frames, left);
            result.addPart(bins[i], take / bins[i].frames);
            left -= take;
        }
        return result;
    }
};

// Everything measured with one combination of switches, since the level opened.
struct Session {
    Histogram byTotal; // sorted by full frame time, including waiting
    Histogram byCpu;   // sorted by only the time the game was working
    Sums all;
    int overGoal = 0, overMinimum = 0;       // full frame too slow for 480 / 240
    int cpuOverGoal = 0, cpuOverMinimum = 0; // CPU work alone too slow
    double gpuMs = 0.0;
    long long gpuSamples = 0;
};

// Passing detail colors on to sprites faster. F7 switches it. Off by default:
// it was faster in tests, but made no clear difference in the game.
bool g_fastColors = false;
Patch* g_colorPatch = nullptr; // null if it can't be used
bool fastColors() { return g_colorPatch && g_colorPatch->isEnabled(); }

// Separate statistics for every combination of fixes, so a run can be compared with
// another one in the same level. The index is worked out like this:
//   0       fast moves off (then search and colors are off too)
//   1 to 3  fast moves on, colors off, search off / check / on
//   4 to 6  fast moves on, colors on, search off / check / on
//   7 to 13 the same again, with the delayed update on
constexpr int FIX_COUNT = 7; // moves off, or 3 search modes x colors off/on
constexpr int SESSION_COUNT = FIX_COUNT * 2; // each with the delay off or on
std::string sessionName(int index) {
    if (index >= FIX_COUNT) return sessionName(index - FIX_COUNT) + ", DELAY ON";
    if (index == 0) return "fast moves OFF";
    constexpr char const* SEARCH[3] = {"OFF", "CHECK (slower, don't compare)", "ON"};
    return fmt::format("fast moves ON, search {}, colors {}",
        SEARCH[(index - 1) % 3], index > 3 ? "ON" : "OFF");
}
Session g_sessions[SESSION_COUNT];
Session& session() {
    int fixes = g_fastMoves ? 1 + searchMode() + 3 * fastColors() : 0;
    return g_sessions[fixes + (delay::g_on ? FIX_COUNT : 0)];
}
Sums g_recent; // since the overlay text last changed
double g_recentGpuMs = 0.0;
int g_recentGpuSamples = 0;

PlayLayer* g_layer = nullptr; // the level being played, or null outside a level
// Copied when the level opens, so the summary never touches a deleted level.
std::string g_levelName;
int g_objectCount = 0;
bool g_levelReady = false;    // all objects have been created
Clock::time_point g_readyAt;  // when that happened
int g_skipFrames = 0;         // leave this many frames out of the statistics

// CPU work is everything except the two kinds of waiting.
double cpuTime(Sums const& sums) {
    return sums.totalMs - sums.buckets[PRESENT] - sums.buckets[IDLE];
}

double toFps(double ms) { return ms > 0.0 ? 1000.0 / ms : 0.0; }

// ---------------------------------------------------------------- Wasted work

// The counters are in waste.hpp. This part needs the game's own types.
//
// The other files read the game's data by offset: a number of bytes from the start
// of an object. These lines compare those numbers with Geode's definitions while
// compiling. If one is wrong, the mod doesn't build, instead of crashing the game.
static_assert(offsetof(GJBaseGameLayer, m_activeObjects) == 0x3380);
static_assert(offsetof(GJBaseGameLayer, m_activeObjectsCount) == 0x3398);
static_assert(offsetof(GJBaseGameLayer, m_leftSectionIndex) == 0x316c);
static_assert(offsetof(GJBaseGameLayer, m_topSectionIndex) == 0x3178);
static_assert(offsetof(GJBaseGameLayer, m_sectionSizes) == 0x3740);
static_assert(offsetof(GJBaseGameLayer, m_sections) == 0x3698);
static_assert(offsetof(GJBaseGameLayer, m_sectionXFactor) == 0x37a0);
static_assert(offsetof(GJBaseGameLayer, m_isEditor) == 0x317c);
static_assert(offsetof(GJBaseGameLayer, m_levelEndAnimationStarted) == 0x3670);
static_assert(offsetof(GameObject, m_linkVisibleIndex) == 0x374);
static_assert(offsetof(GameObject, m_colorSprite) == 0x380);
static_assert(offsetof(GameObject, m_childColorType) == 0x37a);
static_assert(offsetof(GameObject, m_skipVisibilityCulling) == 0x388);
static_assert(offsetof(GameObject, m_isGroupDisabled) == 0x28e);
static_assert(offsetof(GameObject, m_isActivated) == 0x305);
static_assert(sizeof(GameObject) >= waste::OBJECT_BYTES);

// What an object looks like: everything visibility could have changed on screen.
struct Look {
    bool on = false;
    ccColor3B colors[3]{}; // object, detail, glow
    GLubyte opacities[3]{};
    CCPoint position;
    float rotationX = 0.f, rotationY = 0.f, scaleX = 0.f, scaleY = 0.f;
};
std::vector<Look> g_looks; // how each object looked before visibility ran
bool g_comparing = false;

Look lookOf(GameObject* object) {
    Look look;
    look.on = object->m_isActivated;
    CCSprite* sprites[3] = {object, object->m_colorSprite, object->m_glowSprite};
    for (int i = 0; i < 3; i++) {
        if (!sprites[i]) continue;
        look.colors[i] = sprites[i]->getColor();
        look.opacities[i] = sprites[i]->getOpacity();
    }
    // CCSprite:: means "this exact function": GameObject's own versions can
    // update things, and counting must not change anything.
    look.position = object->CCNode::getPosition();
    look.rotationX = object->CCNode::getRotationX();
    look.rotationY = object->CCNode::getRotationY();
    look.scaleX = object->CCNode::getScaleX();
    look.scaleY = object->CCNode::getScaleY();
    return look;
}

// How many objects the game listed to update. Clamped, so that a wrong number could
// never make us read past the end of the list.
int handledCount(GJBaseGameLayer* layer) {
    return std::clamp(layer->m_activeObjectsCount, 0, static_cast<int>(layer->m_activeObjects.size()));
}

// After the game listed the objects to update, but before it updates them.
void beforeVisibility(GJBaseGameLayer* layer) {
    int count = handledCount(layer);
    g_looks.clear();
    for (int i = 0; i < count; i++) g_looks.push_back(lookOf(layer->m_activeObjects[i]));
    waste::copyObjects(reinterpret_cast<void**>(layer->m_activeObjects.data()), count);
    waste::g_visibility.checked += waste::objectsInSections(layer);
    g_comparing = true;
}

// After the game updated them: how many look exactly the same as before?
void afterVisibility(GJBaseGameLayer* layer) {
    g_comparing = false;
    waste::g_look = false;
    auto& total = waste::g_visibility;
    int count = handledCount(layer);
    if (count != static_cast<int>(g_looks.size())) return; // the list changed: can't compare
    total.steps++;
    for (int i = 0; i < count; i++) {
        auto object = layer->m_activeObjects[i];
        Look const a = g_looks[i], b = lookOf(object);
        bool color = true, opacity = true;
        for (int k = 0; k < 3; k++) {
            color &= a.colors[k] == b.colors[k];
            opacity &= a.opacities[k] == b.opacities[k];
        }
        bool place = a.position.x == b.position.x && a.position.y == b.position.y
            && a.rotationX == b.rotationX && a.rotationY == b.rotationY
            && a.scaleX == b.scaleX && a.scaleY == b.scaleY;
        total.handled++;
        total.turnedOn += !a.on && b.on;
        total.sameColor += color;
        total.sameOpacity += opacity;
        total.samePlace += place;
        total.sameLook += color && opacity && place && a.on == b.on;
        total.sameBytes += waste::sameBytes(object, i);
    }
}

// ---------------------------------------------------------------- Fast colors

// Puts a jump to our function at the start of the game's setChildColor. A normal
// hook adds a little work to every call, and this runs 3000 times per step.
void setUpFastColors() {
    static bool done = false;
    if (done) return;
    done = true;
    // Where Windows loaded the game and its cocos2d library. Adding an offset gives
    // the address of one function. isNormal() below checks that it's the right one.
    auto game = reinterpret_cast<char*>(GetModuleHandleW(nullptr));
    auto cocos = reinterpret_cast<char*>(GetModuleHandleW(L"libcocos2d.dll"));
    if (!cocos) return;
    fast_color::g_toSprite = [](void* child) -> void* {
        return dynamic_cast<CCSprite*>(static_cast<CCObject*>(child));
    };
    fast_color::g_setColor = reinterpret_cast<fast_color::SetColor>(cocos + 0x8f5a0);
    fast_color::g_setChildColor = reinterpret_cast<fast_color::SetChildColor>(cocos + 0x8f440);
    char* target = game + 0x29dd20;
    if (!fast_color::isNormal(target)) {
        log::warn("Fast colors: the game's functions were changed, so this stays off");
        return;
    }
    ByteVector jump = {0xff, 0x25, 0, 0, 0, 0}; // jmp to the address in the next 8 bytes
    auto address = reinterpret_cast<uint64_t>(&fast_color::setChildColor);
    for (int i = 0; i < 8; i++) jump.push_back(static_cast<uint8_t>(address >> (8 * i)));
    // Only prepared here. updateFastColors() puts it in the game and takes it out.
    auto patch = Patch::create(target, jump);
    patch->setAutoEnable(false);
    auto result = Mod::get()->claimPatch(patch);
    if (result.isOk()) g_colorPatch = result.unwrap();
    else log::warn("Fast colors: {}", result.unwrapErr());
}

// F4 turns off this one too, so the game's own code goes back in then.
void updateFastColors() {
    bool wanted = g_fastMoves && g_fastColors;
    if (!g_colorPatch || g_colorPatch->isEnabled() == wanted) return;
    auto result = g_colorPatch->toggle(wanted);
    if (result.isErr()) log::warn("Fast colors: {}", result.unwrapErr());
}

// ---------------------------------------------------------------- Search check

// Our search would have hidden this object, but the game did something with it.
void reportDifference(void* pointer) {
    if (fast_search::g_differences > 20) return; // enough to investigate
    auto object = static_cast<GameObject*>(pointer);
    auto const& rect = *fast_search::rectFunction(object)(object);
    log::warn("Search difference in step {}: object id {} at ({:.1f}, {:.1f}), size {:.1f} x {:.1f}, on {}, toggled off {} | camera ({:.1f}, {:.1f}), zoom {:.3f}, angle {:.2f}",
        fast_search::g_checkedSteps, object->m_objectID, rect.x, rect.y, rect.width, rect.height,
        object->m_isActivated, object->m_isGroupDisabled,
        fast_move::at<float>(g_layer, 0x50c), fast_move::at<float>(g_layer, 0x510),
        fast_move::at<float>(g_layer, 0x1a8), fast_move::at<float>(g_layer, 0x324));
}

// Check mode: the game just did its own full search, so compare ours with it.
void checkSearch(GJBaseGameLayer* layer) {
    // Interface objects are listed separately, from this array.
    auto interface_ = fast_move::at<CCArray*>(layer, 0x3648);
    fast_search::compare(
        reinterpret_cast<void**>(layer->m_activeObjects.data()), handledCount(layer),
        interface_ ? reinterpret_cast<void**>(interface_->data->arr) : nullptr,
        interface_ ? interface_->data->num : 0, reportDifference);
}

// ---------------------------------------------------------------- GPU timing

// The GPU runs behind the CPU, so results are collected a few frames later.
// Asking for them immediately would stall the game. A query is OpenGL's word for one
// measurement. Six of them take turns, so there is always time to get an answer.
constexpr int QUERY_COUNT = 6;
std::array<GLuint, QUERY_COUNT> g_queries{};
std::array<bool, QUERY_COUNT> g_queryPending{};
int g_queryIndex = 0;
bool g_queriesCreated = false;
bool g_queryRunning = false;

void endGpuTimer() {
    if (!g_queryRunning) return;
    glEndQuery(GL_TIME_ELAPSED);
    g_queryRunning = false;
    g_queryPending[g_queryIndex] = true;
    g_queryIndex = (g_queryIndex + 1) % QUERY_COUNT;
}

void resetGpuTimer() {
    if (!glGenQueries || !glDeleteQueries || !glBeginQuery || !glEndQuery ||
        !glGetQueryObjectuiv || !glGetQueryObjectui64v) {
        return; // not supported: the overlay shows "n/a"
    }
    endGpuTimer();
    if (g_queriesCreated) glDeleteQueries(QUERY_COUNT, g_queries.data());
    glGenQueries(QUERY_COUNT, g_queries.data());
    g_queryPending.fill(false);
    g_queryIndex = 0;
    g_queriesCreated = true;
}

void collectGpuResults(bool record) {
    if (!g_queriesCreated) return;
    for (int i = 0; i < QUERY_COUNT; i++) {
        if (!g_queryPending[i]) continue;
        GLuint ready = 0;
        glGetQueryObjectuiv(g_queries[i], GL_QUERY_RESULT_AVAILABLE, &ready);
        if (!ready) continue;
        GLuint64 nanoseconds = 0;
        glGetQueryObjectui64v(g_queries[i], GL_QUERY_RESULT, &nanoseconds);
        g_queryPending[i] = false;
        if (record) {
            double ms = nanoseconds / 1e6;
            g_recentGpuMs += ms;
            g_recentGpuSamples++;
            session().gpuMs += ms;
            session().gpuSamples++;
        }
    }
}

void beginGpuTimer() {
    if (!g_queriesCreated || g_queryRunning || g_queryPending[g_queryIndex]) return;
    glBeginQuery(GL_TIME_ELAPSED, g_queries[g_queryIndex]);
    g_queryRunning = true;
}

// ---------------------------------------------------------------- Display

bool g_visible = false; // F8 shows it
bool g_logs = false;    // write a summary when a level ends. F9 switches it.
CCNode* g_panel = nullptr;
CCLayerColor* g_background = nullptr;
CCLabelBMFont* g_columns[3] = {}; // names, average, slowest 1%
Clock::time_point g_lastText;

void createPanel() {
    // Rebuilt for every level, so it survives the game reloading its textures.
    if (g_panel) g_panel->removeFromParent();

    g_panel = CCNode::create();
    g_panel->setID("perf-overlay"_spr);
    g_background = CCLayerColor::create({0, 0, 0, 150});
    g_panel->addChild(g_background);

    float const x[3] = {4.f, 88.f, 122.f};
    for (int i = 0; i < 3; i++) {
        g_columns[i] = CCLabelBMFont::create("", "chatFont.fnt");
        g_columns[i]->setAnchorPoint({0.f, 1.f});
        g_columns[i]->setScale(0.4f);
        g_columns[i]->setPosition({x[i], -3.f});
        g_panel->addChild(g_columns[i]);
    }
    g_panel->setPosition({2.f, CCDirector::get()->getWinSize().height - 2.f});
    g_panel->setVisible(false);
    OverlayManager::get()->addChild(g_panel);
}

// Fills the three columns of the overlay. Each column is one long text with a line
// per row, so all three need the same number of line breaks to stay lined up.
void updateText() {
    Sums const slow = session().byTotal.slowestOnePercent();
    Sums const slowCpu = session().byCpu.slowestOnePercent();

    std::string search = "OFF";
    if (searchMode() == SEARCH_ON) search = "ON";
    if (searchMode() == SEARCH_CHECK) search = fmt::format("CHECK: {} wrong", fast_search::g_differences);

    std::string names = "Fast moves (F4)\nFast search (F5)\nDelayed update (F6)\nFast colors (F7)\nMove ns/object\n\nFPS\n1% low\n1% low (CPU only)\n\nms per frame\n";
    std::string now = fmt::format("{}\n{}\n{}\n{}\n{:.1f}\n\n{:.0f}\n{:.0f}\n{:.0f}\n\navg\n",
        g_fastMoves ? "ON" : "OFF", search, delay::g_on ? "ON" : "OFF",
        fastColors() ? "ON" : "OFF", session().all.nsPerMovedObject(),
        toFps(g_recent.average(g_recent.totalMs)),
        toFps(slow.average(slow.totalMs)),
        toFps(slowCpu.average(cpuTime(slowCpu))));
    std::string slowest = "\n\n\n\n\n\n\n\n\n\nslow 1%\n";

    for (int i = 0; i < BUCKET_COUNT; i++) {
        names += fmt::format("{}\n", BUCKET_NAMES[i]);
        now += fmt::format("{:.2f}\n", g_recent.average(g_recent.buckets[i]));
        slowest += fmt::format("{:.2f}\n", slow.average(slow.buckets[i]));
    }

    names += "GPU work\n\nCPU speed test (us)\nOn slow core\nDraw calls\nUnder 480 FPS\nUnder 240 FPS";
    now += g_recentGpuSamples
        ? fmt::format("{:.2f}", g_recentGpuMs / g_recentGpuSamples) : std::string("n/a");
    now += fmt::format("\n\n{:.2f}\n{:.0f}%\n{:.0f}\n{:.1f}%\n{:.1f}%",
        g_recent.average(g_recent.speedTestUs), 100.0 * g_recent.average(g_recent.slowCore),
        g_recent.average(g_recent.drawCalls),
        100.0 * session().all.average(session().overGoal),
        100.0 * session().all.average(session().overMinimum));

    slowest += fmt::format("\n\n{:.2f}\n{:.0f}%",
        slow.average(slow.speedTestUs), 100.0 * slow.average(slow.slowCore));

    g_columns[0]->setString(names.c_str());
    g_columns[1]->setString(now.c_str());
    g_columns[2]->setString(slowest.c_str());

    float height = g_columns[0]->getScaledContentSize().height + 6.f;
    g_background->setContentSize({160.f, height});
    g_background->setPosition({0.f, -height});

    g_recent = {};
    g_recentGpuMs = 0.0;
    g_recentGpuSamples = 0;
}

// Written to the newest file in the game's geode\logs folder.
void logSession(Session const& s, char const* name) {
    if (s.all.frames == 0.0) return;
    Sums const slow = s.byTotal.slowestOnePercent();
    Sums const slowCpu = s.byCpu.slowestOnePercent();
    auto gm = GameManager::get();

    log::info("=== Performance: {} ({} objects, {:.0f} frames) | {} ===",
        g_levelName, g_objectCount, s.all.frames, name);
    log::info("Moving objects: {:.1f} ns each | {:.0f} moved per physics step",
        s.all.nsPerMovedObject(), s.all.steps > 0.0 ? s.all.moved / s.all.steps : 0.0);
    log::info("Settings: FPS target {:.0f} | frame interval {:.3f} ms | V-Sync {}",
        gm->m_customFPSTarget, CCDirector::get()->getAnimationInterval() * 1000.0,
        gm->m_vsyncEnabled ? "on" : "off");
    log::info("FPS avg {:.0f} | 1% low {:.0f} | 1% low CPU only {:.0f}",
        toFps(s.all.average(s.all.totalMs)),
        toFps(slow.average(slow.totalMs)), toFps(slowCpu.average(cpuTime(slowCpu))));
    log::info("Frames under 480 FPS: {} (CPU alone {}) | under 240 FPS: {} (CPU alone {})",
        s.overGoal, s.cpuOverGoal, s.overMinimum, s.cpuOverMinimum);
    log::info("Draw calls {:.0f} | GPU {:.2f} ms ({} samples)",
        s.all.average(s.all.drawCalls),
        s.gpuSamples ? s.gpuMs / s.gpuSamples : 0.0, s.gpuSamples);
    log::info("CPU speed test: avg {:.2f} us | slowest 1% {:.2f} us | slowest 1% by CPU {:.2f} us",
        s.all.average(s.all.speedTestUs), slow.average(slow.speedTestUs),
        slowCpu.average(slowCpu.speedTestUs));
    log::info("On a slow core: avg {:.1f}% | slowest 1% {:.1f}% | slowest 1% by CPU {:.1f}%",
        100.0 * s.all.average(s.all.slowCore), 100.0 * slow.average(slow.slowCore),
        100.0 * slowCpu.average(slowCpu.slowCore));
    log::info("Physics steps per frame: avg {:.2f} | slowest 1% {:.2f} | slowest 1% by CPU {:.2f}",
        s.all.average(s.all.steps), slow.average(slow.steps), slowCpu.average(slowCpu.steps));
    log::info("Visibility runs per frame: avg {:.2f} | slowest 1% {:.2f} | slowest 1% by CPU {:.2f}",
        s.all.average(s.all.visCalls), slow.average(slow.visCalls), slowCpu.average(slowCpu.visCalls));
    for (int i = 0; i < BUCKET_COUNT; i++) {
        log::info("{:<17} avg {:.3f} ms | slowest 1% {:.3f} ms | slowest 1% by CPU {:.3f} ms",
            BUCKET_NAMES[i], s.all.average(s.all.buckets[i]),
            slow.average(slow.buckets[i]), slowCpu.average(slowCpu.buckets[i]));
    }
}

// Called when a level closes. Writes one block for each combination that was used.
void logSummary() {
    if (!g_logs && !DEEP_PROFILE) return;
    for (int i = 0; i < SESSION_COUNT; i++) logSession(g_sessions[i], sessionName(i).c_str());
    if (fast_search::g_checkedSteps > 0) {
        log::info("Search check: {} differences | {} steps, {} hidden objects compared",
            fast_search::g_differences, fast_search::g_checkedSteps, fast_search::g_checkedObjects);
    }
    if (fast_search::g_hidden > 0) {
        log::info("Fast search: hid {:.1f}% of {} objects from the game's search",
            100.0 * fast_search::g_hidden / fast_search::g_searched, fast_search::g_searched);
    }
    if (g_fastObjects > 0) {
        log::info("Fast moves: {:.1f}% of moves split across cores | {} helper threads",
            100.0 * parallel_move::g_splitObjects / g_fastObjects, workers::g_helpers);
    }
    if (delay::g_delayed > 0) {
        log::info("Delayed update: {} updates ran one frame later | {:.1f}% shared that frame with a physics step",
            delay::g_delayed, 100.0 * delay::g_sameFrameAsStep / delay::g_delayed);
    }
    if (auto const& v = waste::g_visibility; v.handled > 0) {
        double percent = 100.0 / v.handled;
        log::info("Visibility per step: {} checked | {} handled | {:.1f} just came on screen ({} steps looked at)",
            v.checked / v.steps, v.handled / v.steps, double(v.turnedOn) / v.steps, v.steps);
        log::info("Handled but unchanged: color {:.1f}% | opacity {:.1f}% | place {:.1f}% | whole look {:.1f}% | every byte {:.1f}%",
            v.sameColor * percent, v.sameOpacity * percent, v.samePlace * percent,
            v.sameLook * percent, v.sameBytes * percent);
    }
    if (auto const& m = waste::g_moves; m.objects > 0) {
        double percent = 100.0 / m.objects;
        log::info("Moved objects: {} per step | decoration {:.1f}% | toggled off {:.1f}% | off screen {:.1f}% | far off screen {:.1f}%",
            m.objects / m.steps, m.decoration * percent, m.decorationOff * percent,
            m.decorationOut * percent, m.decorationFar * percent);
        log::info("Moves that could wait: {:.1f}% | in groups that could wait completely {:.1f}% ({} steps looked at)",
            m.canWait * percent, m.inWaitingGroups * percent, m.steps);
    }
    auto path = sampler::stopAndSave(g_levelName, {BUCKET_NAMES.begin(), BUCKET_NAMES.end()});
    if (!path.empty()) log::info("Hot spots saved to: {}", path);
}

void clearSessions() {
    waste::g_visibility = {};
    waste::g_moves = {};
    waste::g_look = false;
    g_fastObjects = 0;
    delay::g_delayed = delay::g_sameFrameAsStep = 0;
    parallel_move::g_splitObjects = 0;
    fast_search::g_searched = fast_search::g_hidden = 0;
    fast_search::g_checkedSteps = fast_search::g_checkedObjects = fast_search::g_differences = 0;
    for (auto& s : g_sessions) s = {}; // the & means "this one", not a copy
    g_recent = {};
    g_recentGpuMs = 0.0;
    g_recentGpuSamples = 0;
}

// ---------------------------------------------------------------- Delayed update

// The rules are in delay.hpp. This part connects them to the game.
bool g_updating = false;      // the game's update function is running
bool g_ranWaiting = false;    // a delayed update ran in this frame
bool g_runningWaiting = false; // ... and is running right now

// Runs the object update that is still waiting, if there is one.
void runWaiting() {
    if (!g_layer) return;
    delay::runWaiting([](float dt) {
        g_runningWaiting = g_ranWaiting = true;
        g_layer->PlayLayer::updateVisibility(dt); // all hooks, so other mods' too
        g_layer->updateLevelColors();             // background colors, normally right after it
        g_runningWaiting = false;
    });
}

// If the game drew a picture and then didn't update, don't stay late.
void beforeDrawing() {
    if (delay::g_waiting && delay::g_drawn) runWaiting();
    delay::g_drawn = true;
}

// Only normal play is delayed: not practice mode, and not the updates the game does
// outside its normal loop, such as when a level opens or restarts.
bool canDelay(PlayLayer* layer) {
    using fast_move::at;
    return delay::g_on && g_updating && !g_runningWaiting && layer == g_layer && g_levelReady
        && g_frameSteps > 0 && !layer->m_isPracticeMode
        // While the screen flips, the game clears a flag right after the update.
        && at<uint16_t>(layer, 0x420) == 0;
}

// Remembers where the player is now, for the path check in delay.hpp.
void addToPath(GJBaseGameLayer* layer) {
    auto player = layer->m_player1;
    if (!player) return;
    auto place = player->CCNode::getPosition();
    delay::addStep({place.x, place.y, player->m_yVelocity});
}

// Attempts are compared across visits to the same level.
std::string g_pathLevel;

void endPathAttempt() {
    auto r = delay::endAttempt();
    if (!r.valid || !g_logs) return;
    log::info("Path check: {} vs first attempt ({}): {} of {} steps the same{}",
        delay::modeName(r.mode), delay::modeName(r.firstMode), r.same, r.compared,
        r.same == r.compared ? std::string() : fmt::format(" | first difference at step {}", r.firstDifference));
}

// Runs once per frame, right after the picture is shown. Adds up the frame that just
// ended, then sets everything back to zero for the next one.
void finishFrame() {
    switchTo(g_current); // charge the time up to this moment

    double totalMs = 0.0;
    for (double ms : g_frame) totalMs += ms;
    double cpuMs = totalMs - g_frame[PRESENT] - g_frame[IDLE];

    auto now = Clock::now();
    bool playing = g_layer && g_levelReady && !g_layer->m_isPaused
        && g_layer->m_player1 && !g_layer->m_player1->m_isDead // dying isn't gameplay
        && !g_layer->m_levelEndAnimationStarted // neither is the ending: nothing to press
        && now - g_readyAt > std::chrono::seconds(1);
    if (!playing) g_skipFrames = 2; // also skip the first frames after a pause or death

    bool record = playing && g_skipFrames == 0;
    if (g_skipFrames > 0) g_skipFrames--;

    if (record) {
        Frame frame{g_frame, totalMs, g_frameDrawCalls, measureCpuSpeed(), onSlowCore(),
            g_frameSteps, g_frameVisCalls, g_frameMoved};
        session().byTotal.add(totalMs, frame);
        session().byCpu.add(cpuMs, frame);
        session().all.add(frame);
        g_recent.add(frame);
        session().overGoal += totalMs > GOAL_MS; // true counts as 1, as in C
        session().overMinimum += totalMs > MINIMUM_MS;
        session().cpuOverGoal += cpuMs > GOAL_MS;
        session().cpuOverMinimum += cpuMs > MINIMUM_MS;
    }
    collectGpuResults(record);
    sampler::endFrame(!record ? sampler::IGNORE_FRAME : cpuMs > 3.0 ? 2 : cpuMs > GOAL_MS ? 1 : 0);

    g_frame.fill(0.0);
    g_frameDrawCalls = 0;
    if (g_ranWaiting && g_frameSteps > 0) delay::g_sameFrameAsStep++;
    g_ranWaiting = false;
    g_frameSteps = 0;
    g_frameVisCalls = 0;
    g_frameMoved = 0;

    if (g_panel) {
        g_panel->setVisible(g_visible && g_layer && g_levelReady);
        if (record && g_visible && now - g_lastText > std::chrono::milliseconds(500)) {
            g_lastText = now;
            updateText();
            g_skipFrames = 1; // don't let the overlay's own update count as lag
        }
    }
}

} // namespace

// ---------------------------------------------------------------- Hooks

// A hook makes the game call our function instead of its own. In a $modify class,
// each function with the same name as one of the game's replaces it. Calling the
// original, like GJBaseGameLayer::update(dt), then runs the game's version (and any
// hooks from other mods).
//
// Most hooks here only measure: they start a Timed and call the original. The ones
// that change something are moveObjects (F4), preUpdateVisibility (F5 and F7), and
// updateVisibility (F6, together with the runWaiting calls).

class $modify(CCDisplayLinkDirector) {
    void mainLoop() {
        Timed timer(OTHER);
        CCDisplayLinkDirector::mainLoop();
    }
};

class $modify(CCEGLView) {
    // Shows the finished picture. So this is where one frame ends and the next begins.
    void swapBuffers() {
        endGpuTimer();
        {
            Timed timer(PRESENT);
            CCEGLView::swapBuffers();
        }
        finishFrame();
        beginGpuTimer();
    }
};

class $modify(CCTextureAtlas) {
    void drawNumberOfQuads(unsigned int count, unsigned int start) {
        g_frameDrawCalls++;
        Timed timer(DRAW_SUBMIT);
        CCTextureAtlas::drawNumberOfQuads(count, start);
    }
};

class $modify(GJBaseGameLayer) {
    // Run before other mods' hooks, so they also see everything in the normal order.
    static void onModify(auto& self) {
        (void)self.setHookPriorityPre("GJBaseGameLayer::update", Priority::First);
        (void)self.setHookPriorityPre("GJBaseGameLayer::visit", Priority::First);
    }
    void update(float dt) {
        bool ours = g_layer == static_cast<GJBaseGameLayer*>(this);
        if (ours) runWaiting(); // always before the next physics step
        bool before = g_updating;
        g_updating = ours;
        {
            Timed timer(LOGIC);
            GJBaseGameLayer::update(dt);
        }
        g_updating = before;
    }
    int checkCollisions(PlayerObject* player, float dt, bool ignoreDamage) {
        Timed timer(COLLISION);
        return GJBaseGameLayer::checkCollisions(player, dt, ignoreDamage);
    }
    // Runs once in every physics step, so it's also where steps are counted.
    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        g_frameSteps++;
        if (waste::startStep(g_logs && g_levelReady && g_layer == static_cast<GJBaseGameLayer*>(this))) {
            waste::g_moves.steps++;
            // With the delay, part of the counting happens in the next frame.
            g_skipFrames = std::max(g_skipFrames, delay::g_on ? 2 : 1);
        }
        if (g_levelReady && g_layer == static_cast<GJBaseGameLayer*>(this) && !m_isPracticeMode
            && !m_levelEndAnimationStarted) addToPath(this); // the end animation follows the frame rate
        Timed timer(TRIGGERS);
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
    }
    void processMoveActionsStep(float dt, bool visibleFrame) {
        Timed timer(MOVES);
        GJBaseGameLayer::processMoveActionsStep(dt, visibleFrame);
    }
    // Moves one group of objects by (dx, dy). F4 chooses our version or the game's.
    void moveObjects(CCArray* objects, double dx, double dy, bool lockPlayerY) {
        Timed timer(MOVE_LOOP);
        if (objects) g_frameMoved += objects->count();
        if (waste::g_look && objects && objects->count() > 0) {
            waste::countMove(this, reinterpret_cast<void**>(objects->data->arr), objects->count(), [](void* object) {
                return static_cast<GameObject*>(object)->m_objectType == GameObjectType::Decoration;
            });
        }
        if (g_fastMoves && g_layer == static_cast<GJBaseGameLayer*>(this)) {
            if (objects) g_fastObjects += objects->count();
            parallel_move::moveObjects(this, objects, dx, dy);
        }
        else GJBaseGameLayer::moveObjects(objects, dx, dy, lockPlayerY);
    }
    void processRotationActions() {
        Timed timer(ROTATIONS);
        GJBaseGameLayer::processRotationActions();
    }
    void processTransformActions(bool visibleFrame) {
        Timed timer(ROTATIONS);
        GJBaseGameLayer::processTransformActions(visibleFrame);
    }
    void processFollowActions() {
        Timed timer(ROTATIONS);
        GJBaseGameLayer::processFollowActions();
    }
    void processAreaActions(float dt, bool visibleFrame) {
        Timed timer(AREA);
        GJBaseGameLayer::processAreaActions(dt, visibleFrame);
    }
    void updateLevelColors() {
        Timed timer(COLORS);
        GJBaseGameLayer::updateLevelColors();
    }
    void updateCamera(float dt) {
        Timed timer(CAMERA);
        GJBaseGameLayer::updateCamera(dt);
    }
    void updateParticles(float dt) {
        Timed timer(PARTICLES);
        GJBaseGameLayer::updateParticles(dt);
    }
    void updateShaderLayer(float dt) {
        Timed timer(SHADERS);
        GJBaseGameLayer::updateShaderLayer(dt);
    }
    // Makes the list of objects on screen. With F5, off-screen objects are hidden from
    // the game just before its search, and put back right after.
    void preUpdateVisibility(float dt) {
        Timed timer(VIS_BEFORE);
        auto mode = g_levelReady && g_layer == static_cast<GJBaseGameLayer*>(this) ? searchMode() : SEARCH_OFF;
        auto window = CCDirector::get()->getWinSize();
        bool found = mode != SEARCH_OFF
            && fast_search::find(this, window.width, window.height, mode == SEARCH_CHECK);
        if (found && mode == SEARCH_ON) fast_search::hide();
        GJBaseGameLayer::preUpdateVisibility(dt); // the game's own search
        if (found && mode == SEARCH_ON) fast_search::unhide();
        if (found && mode == SEARCH_CHECK) checkSearch(this);
        if (waste::g_look && g_layer == static_cast<GJBaseGameLayer*>(this)) beforeVisibility(this);
        if (fastColors() && g_layer == static_cast<GJBaseGameLayer*>(this)) {
            fast_color::startList(reinterpret_cast<void**>(m_activeObjects.data()), handledCount(this));
        }
    }
    // Draws the level.
    void visit() {
        if (g_layer == static_cast<GJBaseGameLayer*>(this)) beforeDrawing();
        Timed timer(DRAW_PREP);
        GJBaseGameLayer::visit();
    }
};

class $modify(GJEffectManager) {
    void updateEffects(float dt) {
        Timed timer(EFFECTS);
        GJEffectManager::updateEffects(dt);
    }
    void prepareMoveActions(float dt, bool intermediate) {
        Timed timer(MOVES);
        GJEffectManager::prepareMoveActions(dt, intermediate);
    }
    void processColors() {
        Timed timer(COLORS);
        GJEffectManager::processColors();
    }
    void calculateBaseActiveColors() {
        Timed timer(COLORS);
        GJEffectManager::calculateBaseActiveColors();
    }
};

class $modify(PlayerObject) {
    void update(float dt) {
        Timed timer(PLAYER);
        PlayerObject::update(dt);
    }
};

class $modify(PlayLayer) {
    static void onModify(auto& self) {
        for (auto name : {"PlayLayer::updateVisibility", "PlayLayer::resetLevel", "PlayLayer::pauseGame", "PlayLayer::onQuit"}) {
            (void)self.setHookPriorityPre(name, Priority::First);
        }
    }
    // Anything that interrupts normal play first finishes the update that is waiting.
    void pauseGame(bool unfocused) {
        if (g_layer == this) runWaiting();
        PlayLayer::pauseGame(unfocused);
    }
    void postUpdate(float dt) {
        Timed timer(POST_UPDATE);
        PlayLayer::postUpdate(dt);
    }
    // Opens a level. Everything that belonged to the previous one is cleared here.
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        logSummary(); // only does something if the last level didn't exit normally
        delay::g_waiting = false; // it belonged to the last level
        g_layer = nullptr;
        g_levelReady = false;
        if (!PlayLayer::init(level, dontCreateObjects)) return false;

        clearSessions();
        g_layer = this;
        g_levelName = std::string(level->m_levelName);
        g_comparing = false;
        parallel_move::g_checked.clear(); // groups of the previous level
        auto pathLevel = fmt::format("{} {}", level->m_levelID.value(), g_levelName);
        if (pathLevel != g_pathLevel) {
            g_pathLevel = pathLevel;
            delay::newLevel();
        }
        workers::start();
        setUpFastColors();
        updateFastColors();
        g_checkSearch = Mod::get()->getSettingValue<bool>("check-search");
        if (DEEP_PROFILE) sampler::start(reinterpret_cast<int const*>(&g_current));
        resetGpuTimer();
        createPanel();
        return true;
    }
    // The game may create the objects over several frames. This runs when it's done.
    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();
        g_objectCount = m_objects ? m_objects->count() : 0;
        g_levelReady = true;
        g_readyAt = Clock::now();
    }
    // Updates the objects on screen. With F6 it only notes that this still has to
    // happen, and runWaiting() calls this function again later.
    void updateVisibility(float dt) {
        if (canDelay(this)) return delay::wait(dt);
        g_frameVisCalls++;
        {
            Timed timer(VISIBILITY);
            PlayLayer::updateVisibility(dt);
            fast_color::startList(nullptr, 0); // don't keep pointers that may be deleted
        }
        if (g_comparing) afterVisibility(this);
    }
    void resetLevel() {
        if (g_layer == this) {
            runWaiting();
            endPathAttempt();
        }
        PlayLayer::resetLevel();
        g_skipFrames = 2; // respawning is a one-off hitch, not gameplay lag
    }
    void onQuit() {
        if (g_layer == this) {
            runWaiting();
            endPathAttempt();
        }
        logSummary();
        clearSessions(); // already logged
        g_layer = nullptr;
        g_levelReady = false;
        PlayLayer::onQuit();
    }
};

// A short message, because the overlay is usually hidden.
void showSwitch(char const* name, bool on, bool needsFastMoves = false) {
    auto text = fmt::format("{} {}{}", name, on ? "ON" : "OFF",
        on && needsFastMoves && !g_fastMoves ? " (needs fast moves, F4)" : "");
    Notification::create(text, NotificationIcon::None, 0.8f)->show();
    g_skipFrames = 2; // don't count the frame where it switches
}

// Runs once when the mod is loaded. Connects each key from mod.json to a small unnamed
// function (a lambda), which the game calls when the key goes down or up. `repeat` is
// true for the extra presses you get by holding a key.
$execute {
    listenForKeybindSettingPresses("toggle-logs",
        [](Keybind const&, bool down, bool repeat, double) {
            if (down && !repeat) {
                g_logs = !g_logs; // what counts is its state when you leave the level
                showSwitch("Performance logs", g_logs);
            }
            return false;
        });
    listenForKeybindSettingPresses("toggle-overlay",
        [](Keybind const&, bool down, bool repeat, double) {
            if (down && !repeat) {
                g_visible = !g_visible;
                g_skipFrames = 2;
            }
            return false; // let the game see the key too
        });
    listenForKeybindSettingPresses("toggle-moves",
        [](Keybind const&, bool down, bool repeat, double) {
            if (down && !repeat) {
                g_fastMoves = !g_fastMoves;
                updateFastColors();
                showSwitch("Fast moves", g_fastMoves);
                g_recent = {};
            }
            return false;
        });
    listenForKeybindSettingPresses("toggle-delay",
        [](Keybind const&, bool down, bool repeat, double) {
            if (down && !repeat) {
                delay::g_on = !delay::g_on; // an update that is waiting still runs normally
                showSwitch("Delayed update", delay::g_on);
                g_recent = {};
            }
            return false;
        });
    listenForKeybindSettingPresses("toggle-colors",
        [](Keybind const&, bool down, bool repeat, double) {
            if (down && !repeat) {
                g_fastColors = !g_fastColors;
                updateFastColors();
                showSwitch("Fast colors", g_fastColors, true);
                g_recent = {};
            }
            return false;
        });
    listenForKeybindSettingPresses("toggle-search",
        [](Keybind const&, bool down, bool repeat, double) {
            if (down && !repeat) {
                g_fastSearch = !g_fastSearch;
                showSwitch("Fast search", g_fastSearch, true);
                g_recent = {};
            }
            return false;
        });
}
