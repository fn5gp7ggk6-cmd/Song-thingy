#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <sstream>
#include <algorithm>
#include <map>
#include "audio.hpp"

using namespace geode::prelude;

class SpectrogramNode : public CCNode {
    // A song that started at level time `time`, `start` seconds into the file
    struct Layer { float time; float start; std::shared_ptr<Spectrogram> spec; };
    // Everything audible from level time `from` on (one layer per song channel)
    struct Cue { float from; std::vector<Layer> layers; };
    struct Channel { Layer song; bool muted = false; bool playing = false; };

    static constexpr int WIDTH = 512; // spectrogram texture columns

    GJBaseGameLayer* m_game = nullptr;
    LevelEditorLayer* m_editor = nullptr;
    CCSprite* m_sprite = nullptr;
    std::vector<uint8_t> m_pixels = std::vector<uint8_t>(WIDTH * BANDS * 4);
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
                if (auto song = typeinfo_cast<SongTriggerGameObject*>(t.object))
                    if (song->m_prep) return; // preload only
                triggers.push_back({time, static_cast<SFXTriggerGameObject*>(t.object)});
            };

        // Start from triggers hit by position. Touch triggers are assumed to be touched.
        for (auto const& t : all)
            if (!t.spawned) activate(t, timeAt(t.object->getPosition()), 0);
        // Triggers on the same spot: stops/edits run before new songs, so a stop
        // placed there to end the old song doesn't cancel the new one
        auto order = [](std::pair<float, SFXTriggerGameObject*> const& e) {
            return std::make_pair(std::lround(e.first * 20.f), e.second->m_objectID == 1934 ? 1 : 0);
        };
        std::stable_sort(triggers.begin(), triggers.end(),
            [&](auto const& a, auto const& b) { return order(a) < order(b); });

        auto level = m_game->m_level;
        std::map<int, Channel> channels;
        channels[0] = {{0.f, m_game->m_levelSettings->m_songOffset,
            loadSong(level->m_songID
                ? MusicDownloadManager::sharedState()->pathForSong(level->m_songID)
                : level->getAudioFileName())}, false, true};

        auto snapshot = [&](float from) {
            Cue cue{from, {}};
            for (auto const& [id, channel] : channels)
                if (channel.playing && !channel.muted) cue.layers.push_back(channel.song);
            m_cues.push_back(cue);
        };
        snapshot(0.f);

        for (auto [time, trigger] : triggers) {
            auto song = typeinfo_cast<SongTriggerGameObject*>(trigger);
            auto& channel = channels[song ? song->m_songChannel : 0];
            if (trigger->m_objectID == 1934) {
                channel.song = {
                    time, trigger->m_start / 1000.f,
                    loadSong(MusicDownloadManager::sharedState()->pathForSong(trigger->m_soundID))
                };
                channel.playing = true;
                channel.muted = trigger->m_volume <= 0.f;
            }
            else if (trigger->m_stop) channel.playing = false;
            else if (trigger->m_changeVolume) channel.muted = trigger->m_volume <= 0.f;
            else continue;
            snapshot(time);
        }
    }

    // Audacity's classic colours: grey, blue, magenta, red, white
    static void color(int value, uint8_t* out) {
        static constexpr int stops[5][3] = {
            {40, 40, 45}, {97, 150, 255}, {230, 25, 230}, {255, 0, 0}, {255, 255, 255}
        };
        float f = value / 255.f * 4.f;
        int i = std::min((int)f, 3);
        f -= i;
        for (int c = 0; c < 3; c++)
            out[c] = (uint8_t)(stops[i][c] + (stops[i + 1][c] - stops[i][c]) * f);
        out[3] = 255;
    }

    void update(float dt) override {
        auto mod = Mod::get();
        setVisible(mod->getSettingValue<bool>("enabled"));
        if (!isVisible()) return;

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
        auto layer = m_game->m_objectLayer;

        // Screen x -> level x (includes camera and zoom) -> level time
        auto levelTime = [&](float screenX) {
            float levelX = layer->convertToNodeSpace(this->convertToWorldSpace({screenX, bottom})).x;
            return timeAt({levelX, 0.f});
        };

        constexpr int SPAN = 4; // exact time every 4 columns, interpolated between
        float times[WIDTH + 1];
        for (int x = 0; x <= WIDTH; x += SPAN) times[x] = levelTime(width * x / WIDTH);
        for (int x = 0; x < WIDTH; x++)
            if (x % SPAN) {
                int a = x - x % SPAN;
                times[x] = times[a] + (times[a + SPAN] - times[a]) * (x % SPAN) / SPAN;
            }

        for (int x = 0; x < WIDTH; x++) {
            float t = times[x];
            Cue const* cue = &m_cues.front();
            for (auto const& c : m_cues)
                if (c.from <= t) cue = &c;

            uint8_t values[BANDS] = {};
            for (auto const& song : cue->layers) {
                if (!song.spec || !song.spec->ready) continue;
                auto const& data = song.spec->data;
                long cols = data.size() / BANDS;
                long from = (long)((song.start + t - song.time) * COLS_PER_SEC);
                long length = std::max(1L, (long)(std::abs(times[x + 1] - t) * COLS_PER_SEC));
                if (from < 0) continue;
                for (long c = from; c < std::min(cols, from + length); c++)
                    for (int b = 0; b < BANDS; b++)
                        values[b] = std::max(values[b], data[c * BANDS + b]);
            }
            for (int b = 0; b < BANDS; b++) // texture row 0 is the top
                color(values[b], &m_pixels[((BANDS - 1 - b) * WIDTH + x) * 4]);
        }

        auto texture = new CCTexture2D();
        texture->initWithData(m_pixels.data(), kCCTexture2DPixelFormat_RGBA8888,
            WIDTH, BANDS, CCSize(WIDTH, BANDS));
        if (!m_sprite) {
            m_sprite = CCSprite::createWithTexture(texture);
            m_sprite->setAnchorPoint({0.f, 0.f});
            addChild(m_sprite);
        }
        else m_sprite->setTexture(texture);
        texture->release();

        auto size = m_sprite->getContentSize();
        m_sprite->setPosition({0.f, bottom});
        m_sprite->setScaleX(width / size.width);
        m_sprite->setScaleY(height / size.height);
        m_sprite->setOpacity(mod->getSettingValue<int64_t>("opacity") * 255 / 100);
    }

public:
    static void attach(GJBaseGameLayer* game, LevelEditorLayer* editor, int z) {
        auto node = new SpectrogramNode();
        node->init();
        node->autorelease();
        node->m_game = game;
        node->m_editor = editor;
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
