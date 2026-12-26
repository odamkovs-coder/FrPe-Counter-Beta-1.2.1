#include <Geode/Geode.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/binding/CCMenuItemSpriteExtra.hpp>
#include <Geode/binding/CCMenuItemToggler.hpp>
#include <Geode/binding/FLAlertLayer.hpp>
#include <Geode/binding/FMODAudioEngine.hpp>
#include <Geode/binding/GJGameLevel.hpp>
#include <Geode/binding/PlayerObject.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/ui/TextInput.hpp>
#include <Geode/utils/file.hpp>
#include <Geode/utils/string.hpp>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <vector>
#include <string>
#include <algorithm>
#include <cmath>

using namespace geode::prelude;

namespace {
    constexpr int CAP = 15;          // windows of 15+ are grouped together
    constexpr int HORIZON = 120;     // ticks to survive after the NEXT input
    constexpr int STEPS_PER_FRAME = 40; // analysis speed

    struct Input { int tick; bool down; int button; bool p1; };

    // lo..hi = every tick on which this input still works
    struct ClickResult { int number; int tick; bool down; int window; int lo; int hi; int button; bool p1; };
    int g_early = 0;

    std::vector<Input> g_current, g_saved;
    std::vector<ClickResult> g_results;
    int g_tick = 0;
    int g_savedEnd = 0;
    bool g_runOver = false;
    bool g_injecting = false;

    bool g_analyzing = false;
    bool g_baseline = false;
    bool g_dead = false;
    bool g_passed = false;
    size_t g_index = 0;
    int g_dir = -1, g_offset = 1, g_passCount = 0, g_goal = 0;

    CCLabelBMFont* g_label = nullptr;

    void setLabel(std::string const& text) {
        if (g_label) g_label->setString(text.c_str());
    }

    int tps() {
        return static_cast<int>(Mod::get()->getSettingValue<int64_t>("tps"));
    }

    // Frames happen at k/hz seconds from the attempt start and apply on the next tick.
    // True if at least one of them lands on a tick in lo..hi.
    bool reachable(int lo, int hi, int hz) {
        if (lo <= 0) return true;
        int64_t rate = tps();
        return static_cast<int64_t>(hi) * hz / rate > static_cast<int64_t>(lo - 1) * hz / rate;
    }

    int minHz(ClickResult const& r) {
        for (int hz = 1; hz < tps(); hz++) {
            if (reachable(r.lo, r.hi, hz)) return hz;
        }
        return tps();
    }

    // Lowest rate at which every input of the run is reachable at once
    int minHzForRun() {
        for (int hz = 1; hz < tps(); hz++) {
            if (std::all_of(g_results.begin(), g_results.end(),
                [hz](ClickResult const& r) { return reachable(r.lo, r.hi, hz); })) return hz;
        }
        return tps();
    }

    std::string describe(ClickResult const& r) {
        return fmt::format("#{} {} {:.2f}s: {}{} f, min {} Hz",
            r.number, r.down ? "press" : "release", r.tick / static_cast<double>(tps()),
            r.window, r.window >= CAP ? "+" : "", minHz(r));
    }

    std::string g_levelKey;
    std::set<int> g_hit; // frame perfects hit in this attempt

    std::filesystem::path resultsFile() {
        return Mod::get()->getSaveDir() / fmt::format("level-{}.txt", g_levelKey);
    }

    void saveResults() {
        std::ofstream out(resultsFile());
        for (auto const& r : g_results) {
            out << r.number << ' ' << r.tick << ' ' << r.down << ' ' << r.window << ' '
                << r.lo << ' ' << r.hi << ' ' << r.button << ' ' << r.p1 << '\n';
        }
    }

    void loadResults() {
        g_results.clear();
        std::ifstream in(resultsFile());
        ClickResult r{};
        while (in >> r.number >> r.tick >> r.down >> r.window >> r.lo >> r.hi >> r.button >> r.p1) {
            g_results.push_back(r);
        }
    }

    void updateCounter() {
        auto total = std::count_if(g_results.begin(), g_results.end(),
            [](ClickResult const& r) { return r.window == 1; });
        setLabel(g_results.empty() ? "" : fmt::format("FP {}/{}", g_hit.size(), total));
    }

    // 10+ frames blue, 5 yellow, 1 red, blended in between
    ccColor3B windowColor(int window) {
        ccColor3B const blue{ 0, 200, 255 }, yellow{ 255, 230, 0 }, red{ 255, 40, 40 };
        auto mix = [](ccColor3B a, ccColor3B b, float t) {
            auto ch = [t](int x, int y) { return static_cast<GLubyte>(x + (y - x) * t); };
            return ccColor3B{ ch(a.r, b.r), ch(a.g, b.g), ch(a.b, b.b) };
        };
        if (window >= 10) return blue;
        if (window >= 5) return mix(yellow, blue, (window - 5) / 5.f);
        return mix(red, yellow, (std::max(window, 1) - 1) / 4.f);
    }

    // Seven user-editable groups: 0-1, 2, 3, 4, 5, 6, 7+
    constexpr int GROUPS = 7;

    int groupDefault(int i, bool upper) {
        if (i == 0) return upper ? 1 : 0;
        if (i == GROUPS - 1) return upper ? 999 : 7;
        return i + 1;
    }

    std::string groupKey(int i, char const* what) {
        return fmt::format("group{}-{}", i, what);
    }

    int groupBound(int i, bool upper) {
        return static_cast<int>(Mod::get()->getSavedValue<int64_t>(
            groupKey(i, upper ? "to" : "from"), groupDefault(i, upper)));
    }

    bool groupFlag(int i, char const* what) {
        return Mod::get()->getSavedValue<bool>(groupKey(i, what), true);
    }

    int groupOf(int window) {
        for (int i = 0; i < GROUPS; i++) {
            if (window >= groupBound(i, false) && window <= groupBound(i, true)) return i;
        }
        return -1;
    }

    // Plays 1.mp3 / 1.ogg ... 7.mp3 / 7.ogg from the mod's config folder
    void playGroupSound(int i) {
        for (auto ext : { "mp3", "ogg" }) {
            auto path = Mod::get()->getConfigDir() / fmt::format("{}.{}", i + 1, ext);
            if (std::filesystem::exists(path)) {
                FMODAudioEngine::sharedEngine()->playEffect(utils::string::pathToString(path));
                return;
            }
        }
    }

    // Popup for the analyzed input closest to the one just made
    void showClick(CCNode* parent, int tick, bool down, int button, bool p1) {
        ClickResult const* best = nullptr;
        for (auto const& r : g_results) {
            if (r.down != down || r.button != button || r.p1 != p1) continue;
            int dist = std::abs(r.tick - tick);
            if (dist <= CAP && (!best || dist < std::abs(best->tick - tick))) best = &r;
        }
        if (!best) return;
        if (best->window == 1 && tick == best->lo) {
            g_hit.insert(best->number);
            updateCounter();
        }

        int group = groupOf(best->window);
        if (group < 0) return;
        if (groupFlag(group, "sound")) playGroupSound(group);
        if (!groupFlag(group, "show")) return;

        auto text = fmt::format("{}{}f  {} Hz",
            best->window, best->window >= CAP ? "+" : "", minHz(*best));
        auto size = CCDirector::get()->getWinSize();
        auto label = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
        label->setColor(windowColor(best->window));
        label->setPosition({ size.width / 2.f, size.height * 0.75f });
        label->setScale(0.6f);
        parent->addChild(label, 1001);
        label->runAction(CCSequence::create(
            CCDelayTime::create(0.35f), CCFadeOut::create(0.25f), CCRemoveSelf::create(), nullptr));
    }

    void clearAll() {
        g_results.clear();
        g_current.clear();
        g_saved.clear();
        g_savedEnd = 0;
        g_analyzing = false;
        g_runOver = false;
        g_tick = 0;
    }

    void saveRun() {
        if (g_tick > g_savedEnd && !g_current.empty()) {
            g_saved = g_current;
            g_savedEnd = g_tick;
        }
    }

    // Tick of input i in the current trial
    int trialTick(size_t i) {
        int t = g_saved[i].tick;
        if (!g_baseline && i == g_index) t += g_dir * g_offset;
        return t;
    }

    // The shifted input must not jump over another input of the same button
    bool shiftAllowed() {
        auto const& in = g_saved[g_index];
        int t = in.tick + g_dir * g_offset;
        if (t < 0 || t >= g_goal) return false;
        for (size_t i = 0; i < g_saved.size(); i++) {
            auto const& o = g_saved[i];
            if (i == g_index || o.button != in.button || o.p1 != in.p1) continue;
            if (i < g_index && t <= o.tick) return false;
            if (i > g_index && t >= o.tick) return false;
        }
        return true;
    }

    void computeGoal() {
        int next = g_index + 1 < g_saved.size() ? g_saved[g_index + 1].tick : g_savedEnd;
        g_goal = std::min(next + HORIZON, g_savedEnd - 2);
    }

    void restartTrial(PlayLayer* pl) {
        g_dead = false;
        g_passed = false;
        pl->resetLevel();
    }

    void showResults(PlayLayer* pl) {
        g_analyzing = false;
        auto hardest = g_results;
        std::stable_sort(hardest.begin(), hardest.end(),
            [](ClickResult const& a, ClickResult const& b) { return a.window < b.window; });

        int fps = 0;
        for (auto const& r : g_results) {
            if (r.window == 1) fps++;
            log::info("{}", describe(r));
        }
        std::string text = fmt::format("TPS: {}\nInputs: {}\nFrame perfects: {}\nWhole run: min {} Hz\n",
            tps(), g_results.size(), fps, minHzForRun());
        for (size_t i = 0; i < hardest.size() && i < 6; i++) {
            text += describe(hardest[i]) + "\n";
        }
        saveResults();
        pl->resetLevel();
        FLAlertLayer::create("Frame windows", text, "OK")->show();
    }

    // Move to the next input that can be tested, or finish
    void nextInput(PlayLayer* pl) {
        while (g_index < g_saved.size()) {
            computeGoal();
            if (g_saved[g_index].tick + 30 < g_goal) break;
            g_index++; // too close to the end of the run to judge
        }
        if (g_index >= g_saved.size()) return showResults(pl);
        g_dir = -1;
        g_offset = 1;
        g_passCount = 0;
        g_early = 0;
        setLabel(fmt::format("Analyzing {}/{}", g_index + 1, g_saved.size()));
    }

    void finishTrial(PlayLayer* pl) {
        bool ok = g_passed && !g_dead && (g_baseline || shiftAllowed());

        if (g_baseline) {
            if (!ok) {
                g_analyzing = false;
                setLabel("FP: replay failed");
                pl->resetLevel();
                FLAlertLayer::create("Frame windows",
                    "The replay did not match your run, so no numbers were produced.", "OK")->show();
                return;
            }
            g_baseline = false;
            g_index = 0;
            nextInput(pl);
        }
        else {
            bool more = ok;
            if (ok) {
                g_passCount++;
                g_offset++;
                more = g_offset < CAP;
            }
            // Try further in this direction, otherwise switch or finish this input
            while (!more || !shiftAllowed()) {
                if (g_dir == -1) {
                    g_early = g_passCount;
                    g_dir = 1;
                    g_offset = 1;
                    more = true;
                }
                else {
                    g_results.push_back({ static_cast<int>(g_index) + 1, g_saved[g_index].tick,
                        g_saved[g_index].down, std::min(1 + g_passCount, CAP),
                        g_saved[g_index].tick - g_early,
                        g_saved[g_index].tick + g_passCount - g_early,
                        g_saved[g_index].button, g_saved[g_index].p1 });
                    g_index++;
                    nextInput(pl);
                    break;
                }
            }
        }
        if (g_analyzing) restartTrial(pl);
    }

    void startAnalysis(PlayLayer* pl) {
        g_analyzing = true;
        g_baseline = true;
        g_results.clear();
        g_goal = g_savedEnd - 2;
        setLabel("Checking replay...");
        restartTrial(pl);
    }
}

class $modify(FPBaseLayer, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        auto pl = PlayLayer::get();
        if (pl && static_cast<GJBaseGameLayer*>(pl) == this) {
            if (g_analyzing && !g_injecting) return; // ignore the keyboard during replay
            if (!g_analyzing && !g_injecting && !g_runOver) {
                g_current.push_back({ g_tick, down, button, isPlayer1 });
                if (!pl->m_isPracticeMode && !pl->m_isTestMode) {
                    showClick(pl, g_tick, down, button, isPlayer1);
                }
            }
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processQueuedButtons(float dt, bool clearInputQueue) {
        GJBaseGameLayer::processQueuedButtons(dt, clearInputQueue);

        auto pl = PlayLayer::get();
        if (!pl || static_cast<GJBaseGameLayer*>(pl) != this) return;

        if (g_analyzing && !g_dead && !g_passed) {
            g_injecting = true;
            for (size_t i = 0; i < g_saved.size(); i++) {
                if (trialTick(i) != g_tick) continue;
                auto const& in = g_saved[i];
                this->handleButton(in.down, in.button, in.p1);
            }
            g_injecting = false;
            if (g_tick >= g_goal) g_passed = true;
        }
        g_tick++;
    }

    void update(float dt) {
        auto pl = PlayLayer::get();
        if (!g_analyzing || !pl || static_cast<GJBaseGameLayer*>(pl) != this) {
            return GJBaseGameLayer::update(dt);
        }
        for (int step = 0; step < STEPS_PER_FRAME && g_analyzing; step++) {
            GJBaseGameLayer::update(1.f / 60.f);
            if (g_dead || g_passed) finishTrial(pl);
        }
    }
};

class $modify(FPPlayLayer, PlayLayer) {
    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        clearAll();
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;

        auto size = CCDirector::get()->getWinSize();
        g_label = CCLabelBMFont::create("", "bigFont.fnt");
        g_label->setAnchorPoint({ 0.f, 1.f });
        g_label->setPosition({ 8.f, size.height - 8.f });
        g_label->setScale(0.4f);
        this->addChild(g_label, 1000);

        g_levelKey = fmt::format("{}-{}", m_level->m_levelID.value(),
            std::hash<std::string>{}(std::string(m_level->m_levelName)));
        g_hit.clear();
        loadResults();
        updateCounter();
        return true;
    }

    void resetLevel() {
        g_injecting = true; // the game may release buttons while resetting
        PlayLayer::resetLevel();
        g_injecting = false;
        g_current.clear();
        g_tick = 0;
        g_runOver = false;
        g_hit.clear();
        if (!g_analyzing) {
            if (m_isPracticeMode || m_isTestMode) setLabel("");
            else updateCounter();
        }
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (object == m_anticheatSpike) return PlayLayer::destroyPlayer(player, object);
        if (g_analyzing) {
            // No real death during analysis, so nothing is written to your stats
            if (!g_passed) g_dead = true;
            return;
        }
        if (!g_runOver && !m_isPracticeMode && !m_isTestMode) {
            saveRun();
            g_runOver = true;
        }
        PlayLayer::destroyPlayer(player, object);
    }

    void levelComplete() {
        if (g_analyzing) {
            if (!g_dead) g_passed = true;
            return;
        }
        if (!g_runOver && !m_isPracticeMode && !m_isTestMode) {
            saveRun();
            g_runOver = true;
        }
        PlayLayer::levelComplete();
    }

    void onQuit() {
        clearAll();
        g_label = nullptr;
        PlayLayer::onQuit();
    }
};

class FPPopup : public geode::Popup {
    PauseLayer* m_pause = nullptr;

    bool initFP(PauseLayer* pause) {
        if (!Popup::init(380.f, 290.f)) return false;
        m_pause = pause;
        this->setTitle("FP Counter BETA v1.2 for 2.2081", "goldFont.fnt", .6f);

        this->addText("From", 110.f, 250.f);
        this->addText("To", 170.f, 250.f);
        this->addText("Show", 245.f, 250.f);
        this->addText("Sound", 310.f, 250.f);

        for (int i = 0; i < GROUPS; i++) {
            float y = 228.f - i * 25.f;
            static char const* names[GROUPS] = { "0-1", "2", "3", "4", "5", "6", "7+" };
            this->addText(names[i], 45.f, y);
            this->addInput(i, false, 110.f, y);
            this->addInput(i, true, 170.f, y);
            this->addToggle(i * 2, groupFlag(i, "show"), 245.f, y);
            this->addToggle(i * 2 + 1, groupFlag(i, "sound"), 310.f, y);
        }

        this->addButton(g_analyzing ? "Stop" : "Analyze",
            menu_selector(FPPopup::onAnalyze), 120.f);
        this->addButton("Sounds folder", menu_selector(FPPopup::onFolder), 260.f);
        return true;
    }

    void addText(char const* text, float x, float y) {
        auto label = CCLabelBMFont::create(text, "bigFont.fnt");
        label->setScale(0.4f);
        label->setPosition({ x, y });
        m_mainLayer->addChild(label);
    }

    void addInput(int group, bool upper, float x, float y) {
        auto input = TextInput::create(50.f, "0");
        input->setCommonFilter(CommonFilter::Uint);
        input->setMaxCharCount(3);
        input->setString(fmt::format("{}", groupBound(group, upper)));
        input->setCallback([group, upper](std::string const& text) {
            if (text.empty()) return;
            int64_t value = 0;
            for (char c : text) {
                if (c < '0' || c > '9') return;
                value = value * 10 + (c - '0');
            }
            Mod::get()->setSavedValue<int64_t>(groupKey(group, upper ? "to" : "from"), value);
        });
        input->setScale(0.75f);
        input->setPosition({ x, y });
        m_mainLayer->addChild(input);
    }

    void addToggle(int tag, bool on, float x, float y) {
        auto toggle = CCMenuItemToggler::createWithStandardSprites(
            this, menu_selector(FPPopup::onToggle), 0.55f);
        toggle->toggle(on);
        toggle->setTag(tag);
        toggle->setPosition({ x, y });
        m_buttonMenu->addChild(toggle);
    }

    void addButton(char const* text, SEL_MenuHandler callback, float x) {
        auto sprite = ButtonSprite::create(text);
        sprite->setScale(0.7f);
        auto button = CCMenuItemSpriteExtra::create(sprite, this, callback);
        button->setPosition({ x, 30.f });
        m_buttonMenu->addChild(button);
    }

    void onToggle(CCObject* sender) {
        auto toggle = static_cast<CCMenuItemToggler*>(sender);
        int tag = toggle->getTag();
        // isToggled() still holds the old state inside the callback
        Mod::get()->setSavedValue<bool>(
            groupKey(tag / 2, tag % 2 ? "sound" : "show"), !toggle->isToggled());
    }

    void onFolder(CCObject*) {
        utils::file::openFolder(Mod::get()->getConfigDir());
    }

    void onAnalyze(CCObject*) {
        auto pl = PlayLayer::get();
        if (!pl) return;
        bool stop = g_analyzing;
        if (!stop && (pl->m_isPracticeMode || pl->m_isTestMode || pl->m_isPlatformer || g_saved.empty())) {
            FLAlertLayer::create("Frame windows",
                "First play a classic level from 0% in normal mode, then try again.", "OK")->show();
            return;
        }
        auto pause = m_pause;
        this->onClose(nullptr);
        pause->onResume(nullptr);
        if (stop) {
            g_analyzing = false;
            loadResults();
            pl->resetLevel();
        }
        else {
            startAnalysis(pl);
        }
    }

public:
    static FPPopup* create(PauseLayer* pause) {
        auto popup = new FPPopup();
        if (popup->initFP(pause)) {
            popup->autorelease();
            return popup;
        }
        delete popup;
        return nullptr;
    }
};

class $modify(FPPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto button = CCMenuItemSpriteExtra::create(
            CCSprite::create("fp-button.png"_spr),
            this, menu_selector(FPPauseLayer::onFramePerfect)
        );

        // Right column of the pause menu, under the other round buttons
        if (auto column = this->getChildByID("right-button-menu")) {
            column->addChild(button);
            column->updateLayout();
            return;
        }
        auto size = CCDirector::get()->getWinSize();
        auto menu = CCMenu::create();
        menu->addChild(button);
        menu->setPosition({ size.width - 30.f, size.height * 0.42f });
        this->addChild(menu, 10);
    }

    void onFramePerfect(CCObject*) {
        FPPopup::create(this)->show();
    }
};
