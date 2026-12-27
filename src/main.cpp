#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <cstdlib>
#include <functional>
#include <sstream>
#include <algorithm>
#include <map>
#include "audio.hpp"

using namespace geode::prelude;

class SpectrogramNode : public CCNode {
    // Used from level time `from` on. `spec` started at level time `time`, `start` seconds
    // into the song. A null spec means nothing is playing.
    struct Cue { float from; float time; float start; std::shared_ptr<Spectrogram> spec; };

    GJBaseGameLayer* m_game = nullptr;
    LevelEditorLayer* m_editor = nullptr;
    CCDrawNode* m_draw = nullptr;
    std::map<std::string, std::shared_ptr<Spectrogram>> m_cache;
    std::vector<Cue> m_cues;
    float m_timer = 1.f;

    std::shared_ptr<Spectrogram> loadSong(std::string const& name) {
        std::string path = CCFileUtils::get()->fullPathForFilename(name.c_str(), false);
        if (m_cache.contains(path)) return m_cache[path];
        unsigned long size = 0;
        auto bytes = CCFileUtils::get()->getFileData(path.c_str(), "rb", &size);
        if (!bytes || !size) { delete[] bytes; return nullptr; } // not downloaded, retry later
        auto spec = analyze(std::vector<uint8_t>(bytes, bytes + size));
        delete[] bytes;
        m_cache[path] = spec;
        return spec;
    }

    // Same calculation the song line / start positions use (speed portals, teleports)
    float timeAt(CCPoint pos) {
        if (m_editor)
            return m_editor->m_drawGridLayer->timeForPos(pos, 0, 0, false, false, false, 0);
        return static_cast<PlayLayer*>(m_game)->timeForPos(pos, 0, 0, false, 0);
    }

    struct Trigger {
        GameObject* object;
        std::vector<int> groups;
        int target = 0;          // group a spawn trigger activates
        float delay = 0.f;       // spawn delay in seconds
        bool spawned = false;    // only runs when spawned
    };

    Trigger readTrigger(GameObject* obj) {
        // Saved level data is "key,value,key,value,..."
        std::istringstream data(std::string(obj->getSaveString(m_game)));
        Trigger t{obj};
        std::string key, value;
        while (std::getline(data, key, ',') && std::getline(data, value, ',')) {
            if (key == "51") t.target = std::atoi(value.c_str());
            else if (key == "63") t.delay = std::atof(value.c_str());
            else if (key == "62") t.spawned = value == "1";
            else if (key == "57") {
                std::istringstream list(value);
                std::string group;
                while (std::getline(list, group, '.')) t.groups.push_back(std::atoi(group.c_str()));
            }
        }
        return t;
    }

    void rebuildCues() {
        std::vector<Trigger> all;
        for (auto obj : CCArrayExt<GameObject*>(m_game->m_objects)) {
            // song, edit song and spawn triggers
            int id = obj->m_objectID;
            if (id == 1934 || id == 3605 || id == 1268) all.push_back(readTrigger(obj));
        }

        std::vector<std::pair<float, SFXTriggerGameObject*>> triggers;
        int budget = 2000; // stops spawn loops
        std::function<void(Trigger const&, float, int)> activate =
            [&](Trigger const& t, float time, int depth) {
                if (depth > 32 || --budget < 0) return;
                if (t.object->m_objectID == 1268) {
                    for (auto const& child : all)
                        if (child.spawned && std::find(child.groups.begin(), child.groups.end(), t.target) != child.groups.end())
                            activate(child, time + std::max(0.f, t.delay), depth + 1);
                    return;
                }
                // only the main song channel
                if (auto song = typeinfo_cast<SongTriggerGameObject*>(t.object))
                    if (song->m_songChannel != 0 || song->m_prep) return;
                triggers.push_back({time, static_cast<SFXTriggerGameObject*>(t.object)});
            };

        // Start from triggers hit by position. Touch triggers are assumed to be touched.
        for (auto const& t : all)
            if (!t.spawned) activate(t, timeAt(t.object->getPosition()), 0);
        std::stable_sort(triggers.begin(), triggers.end(),
            [](auto const& a, auto const& b) { return a.first < b.first; });

        auto level = m_game->m_level;
        Cue playing = {
            0.f, 0.f, m_game->m_levelSettings->m_songOffset,
            loadSong(level->m_songID
                ? MusicDownloadManager::sharedState()->pathForSong(level->m_songID)
                : level->getAudioFileName())
        };
        bool muted = false;
        m_cues = {playing};

        for (auto [time, trigger] : triggers) {
            if (trigger->m_objectID == 1934) {
                playing = {
                    time, time, trigger->m_start / 1000.f,
                    loadSong(MusicDownloadManager::sharedState()->pathForSong(trigger->m_soundID))
                };
                muted = trigger->m_volume <= 0.f;
            }
            else if (trigger->m_stop) playing.spec = nullptr;
            else if (trigger->m_changeVolume) muted = trigger->m_volume <= 0.f;
            else continue;

            Cue cue = playing;
            cue.from = time;
            if (muted) cue.spec = nullptr;
            m_cues.push_back(cue);
        }
    }

    static ccColor4F color(float v, float alpha) {
        // black -> purple -> red -> yellow
        return {
            std::clamp(v * 2.f, 0.f, 1.f),
            std::clamp(v * 2.f - 1.f, 0.f, 1.f),
            std::clamp(v < 0.4f ? v * 2.f : 1.6f - v * 2.f, 0.f, 1.f),
            alpha
        };
    }

    void quad(float x0, float y0, float x1, float y1, ccColor4F c) {
        CCPoint p[4] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
        m_draw->drawPolygon(p, 4, c, 0.f, c);
    }

    void update(float dt) override {
        m_draw->clear();
        auto mod = Mod::get();
        setVisible(mod->getSettingValue<bool>("enabled"));
        if (!mod->getSettingValue<bool>("enabled")) return;

        m_timer += dt;
        if (m_timer >= 0.5f) {
            m_timer = 0.f;
            rebuildCues();
        }
        if (m_cues.empty()) return;

        // Sit above the build toolbar while editing, at the very bottom otherwise
        float bottom = 0.f;
        if (m_editor && m_editor->m_playbackMode == PlaybackMode::Not && m_editor->m_editorUI)
            bottom = m_editor->m_editorUI->m_toolbarHeight;

        float width = CCDirector::get()->getWinSize().width;
        float height = mod->getSettingValue<int64_t>("height");
        float alpha = mod->getSettingValue<int64_t>("opacity") / 100.f;
        auto layer = m_game->m_objectLayer;

        quad(0, bottom, width, bottom + height, {0.f, 0.f, 0.f, alpha * 0.6f});

        // Screen x -> level x (includes camera and zoom) -> level time
        auto levelTime = [&](float screenX) {
            float levelX = layer->convertToNodeSpace(this->convertToWorldSpace({screenX, bottom})).x;
            return timeAt({levelX, 0.f});
        };

        constexpr float step = 4.f;
        float next = levelTime(0.f);
        for (float x = 0.f; x < width; x += step) {
            float t = next;
            next = levelTime(x + step);

            Cue const* cue = &m_cues.front();
            for (auto const& c : m_cues)
                if (c.from <= t) cue = &c;
            if (!cue->spec || !cue->spec->ready) continue;
            auto const& data = cue->spec->data;

            long cols = data.size() / BANDS;
            long from = (long)((cue->start + t - cue->time) * COLS_PER_SEC);
            long length = std::max(1L, (long)(std::abs(next - t) * COLS_PER_SEC));
            long to = std::min(cols, from + length);
            if (from < 0 || from >= to) continue;

            int runStart = 0, runLevel = -1;
            for (int b = 0; b <= BANDS; b++) {
                int level = -1;
                if (b < BANDS) {
                    int peak = 0;
                    for (long c = from; c < to; c++)
                        peak = std::max<int>(peak, data[c * BANDS + b]);
                    level = peak >> 4; // 16 shades
                }
                if (level != runLevel) {
                    if (runLevel > 1)
                        quad(x, bottom + height * runStart / BANDS,
                             x + step, bottom + height * b / BANDS, color(runLevel / 15.f, alpha));
                    runStart = b;
                    runLevel = level;
                }
            }
        }
    }

public:
    static void attach(GJBaseGameLayer* game, LevelEditorLayer* editor, int z) {
        auto node = new SpectrogramNode();
        node->init();
        node->autorelease();
        node->m_game = game;
        node->m_editor = editor;
        node->m_draw = CCDrawNode::create();
        node->m_draw->setBlendFunc({GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA});
        node->addChild(node->m_draw);
        node->setID("spectrogram"_spr);
        game->addChild(node, z);
        node->scheduleUpdate();
    }
};

class $modify(PlayLayer) {
    bool init(GJGameLevel* level, bool dontCreateObjects) {
        if (!PlayLayer::init(level, dontCreateObjects)) return false;
        SpectrogramNode::attach(this, nullptr, 9);
        return true;
    }
};

class $modify(LevelEditorLayer) {
    bool init(GJGameLevel* level, bool noUI) {
        if (!LevelEditorLayer::init(level, noUI)) return false;
        SpectrogramNode::attach(this, this, 99);
        return true;
    }
};

static void addSpectrogramToggle(CCNode* menuLayer, CCNode* game, CCPoint position) {
    auto toggler = CCMenuItemExt::createTogglerWithStandardSprites(0.7f, [game](CCMenuItemToggler*) {
        bool enabled = !Mod::get()->getSettingValue<bool>("enabled");
        Mod::get()->setSettingValue<bool>("enabled", enabled);
        if (game)
            if (auto node = game->getChildByID("spectrogram"_spr)) node->setVisible(enabled);
    });
    toggler->toggle(Mod::get()->getSettingValue<bool>("enabled"));

    auto menu = CCMenu::create();
    menu->setPosition(position);
    menu->addChild(toggler);
    auto label = CCLabelBMFont::create("Spectrogram", "bigFont.fnt");
    label->setScale(0.3f);
    label->setPosition({0.f, -18.f});
    menu->addChild(label);
    menu->setID("spectrogram-toggle"_spr);
    menuLayer->addChild(menu, 10);
}

class $modify(PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        auto size = CCDirector::get()->getWinSize();
        addSpectrogramToggle(this, PlayLayer::get(), {35.f, size.height - 28.f});
    }
};

class $modify(EditorPauseLayer) {
    bool init(LevelEditorLayer* editor) {
        if (!EditorPauseLayer::init(editor)) return false;
        auto size = CCDirector::get()->getWinSize();
        addSpectrogramToggle(this, editor, {size.width / 2.f, size.height - 28.f});
        return true;
    }
};
