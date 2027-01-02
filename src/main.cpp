#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <Geode/modify/EditorPauseLayer.hpp>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <sstream>
#include <tuple>
#include <algorithm>
#include <array>
#include <map>
#include "audio.hpp"

using namespace geode::prelude;

class SpectrogramNode : public CCNode {
    // A song that started at level time `time`, `start` seconds into the file
    struct Layer {
        float time; float start; std::shared_ptr<Spectrogram> spec;
        int id = 0;          // song ID
        int channel = 0;
        float volume = 1.f;
        int speed = 0;       // trigger speed, -12 to 12
        bool hidden = false; // replaced by a newer song: listed, not drawn
        float rate() const { return std::pow(2.f, speed / 12.f); }
    };
    // Everything audible from level time `from` on (one layer per song channel)
    struct Cue { float from; std::vector<Layer> layers; };
    struct Channel { Layer song; bool muted = false; bool playing = false; };

    static constexpr int TILE = 1024;   // song columns per texture
    static constexpr int SEGMENTS = 48; // screen slices with exact timing

    GJBaseGameLayer* m_game = nullptr;
    LevelEditorLayer* m_editor = nullptr;
    CCLayerColor* m_back = nullptr;
    std::vector<CCSprite*> m_sprites;
    std::map<std::pair<Spectrogram*, int>, Ref<CCTexture2D>> m_tiles;
    unsigned int m_objectCount = 0;
    CCLayerColor* m_line = nullptr; // player position
    CCLabelBMFont* m_info = nullptr;
    std::string m_text;
    static constexpr float STEP = 15.f; // level units between timing samples
    std::vector<float> m_table;         // levels only: time at every STEP of x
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
        // In a level, use the timing saved when it loaded, so restarting or
        // changing start position can't move the song
        if (!m_table.empty()) {
            float f = std::max(0.f, pos.x) / STEP;
            size_t i = std::min((size_t)f, m_table.size() - 2);
            return m_table[i] + (m_table[i + 1] - m_table[i]) * (f - i);
        }
        if (m_editor)
            return m_editor->m_drawGridLayer->timeForPos(pos, 0, 0, false, false, false, 0);
        return static_cast<PlayLayer*>(m_game)->timeForPos(pos, 0, 0, false, 0);
    }

    struct Trigger {
        GameObject* object;
        std::vector<int> groups;
        int target = 0;          // group this trigger activates
        int channel = 0;         // song channel
        bool activate = false;   // "Activate Group" on count/collision triggers
        float delay = 0.f;       // spawn delay in seconds
        bool spawned = false;    // only runs when spawned
        int song = 0;            // song ID (0 = use the preloaded one)
        int start = 0;           // song start offset in milliseconds
        bool prep = false;       // only preloads a song
    };

    Trigger readTrigger(GameObject* obj) {
        // Saved level data is "key,value,key,value,..."
        std::istringstream data(std::string(obj->getSaveString(m_game)));
        Trigger t{obj};
        std::string key, value;
        while (std::getline(data, key, ',') && std::getline(data, value, ',')) {
            if (key == "51") t.target = std::atoi(value.c_str());
            else if (key == "63") t.delay = std::atof(value.c_str());
            else if (key == "432") t.channel = std::atoi(value.c_str());
            else if (key == "56") t.activate = value == "1";
            else if (key == "392") t.song = std::atoi(value.c_str());
            else if (key == "408") t.start = std::atoi(value.c_str());
            else if (key == "399") t.prep = value == "1";
            else if (key == "62") t.spawned = value == "1";
            else if (key == "57") {
                std::istringstream list(value);
                std::string group;
                while (std::getline(list, group, '.')) t.groups.push_back(std::atoi(group.c_str()));
            }
        }
        return t;
    }

    // Sample the game's timing over the whole level, once
    void buildTable() {
        float end = 0.f;
        for (auto obj : CCArrayExt<GameObject*>(m_game->m_objects))
            end = std::max(end, obj->getPositionX());
        std::vector<float> table;
        for (float x = 0.f; x <= end + 3000.f; x += STEP)
            table.push_back(timeAt({x, 0.f}));
        m_table = std::move(table);
    }

    // A "load prep" trigger takes its song and start offset from the
    // preload trigger on the same channel
    Trigger resolveSong(GameObject* obj) {
        Trigger t = readTrigger(obj);
        Trigger best{};
        float bestX = 0.f;
        for (auto other : CCArrayExt<GameObject*>(m_game->m_objects)) {
            if (other->m_objectID != 1934 || other == obj) continue;
            Trigger p = readTrigger(other);
            if (!p.prep || p.channel != t.channel || (t.song && p.song != t.song)) continue;
            float x = other->getPositionX();
            // the closest preload before this trigger
            if (!best.object || (x <= obj->getPositionX() && x >= bestX)) {
                best = p;
                bestX = x;
            }
        }
        if (best.object) {
            if (!t.song) t.song = best.song;
            if (!t.start) t.start = best.start;
        }
        return t;
    }

    void rebuildCues() {
        std::vector<Trigger> all;
        for (auto obj : CCArrayExt<GameObject*>(m_game->m_objects)) {
            switch (obj->m_objectID) {
                // song, edit song, then spawn / count / instant count / collision / item compare
                case 1934: case 3605: case 1268: case 1611: case 1811: case 1815: case 3620:
                    all.push_back(readTrigger(obj));
            }
        }

        struct Event { float time; SFXTriggerGameObject* trigger; int channel; };
        std::vector<Event> triggers;
        int budget = 2000; // stops spawn loops
        std::function<void(Trigger const&, float, int)> activate =
            [&](Trigger const& t, float time, int depth) {
                if (depth > 32 || --budget < 0) return;
                int id = t.object->m_objectID;
                if (id != 1934 && id != 3605) {
                    // Conditions can't be predicted, so they are assumed to be met
                    if (id != 1268 && id != 3620 && !t.activate) return;
                    for (auto const& child : all)
                        if (child.spawned && std::find(child.groups.begin(), child.groups.end(), t.target) != child.groups.end())
                            activate(child, time + std::max(0.f, t.delay), depth + 1);
                    return;
                }
                if (t.prep) return; // preload only
                triggers.push_back({time, static_cast<SFXTriggerGameObject*>(t.object), t.channel});
            };

        // Start from triggers hit by position. Touch triggers are assumed to be touched.
        for (auto const& t : all)
            if (!t.spawned) activate(t, timeAt(t.object->getPosition()), 0);
        // Triggers on the same spot: stops/edits run before new songs, so a stop
        // placed there to end the old song doesn't cancel the new one
        auto order = [](Event const& e) {
            return std::make_tuple(std::lround(e.time * 20.f),
                e.trigger->m_objectID == 1934 ? 1 : 0, e.channel);
        };
        std::stable_sort(triggers.begin(), triggers.end(),
            [&](auto const& a, auto const& b) { return order(a) < order(b); });

        auto level = m_game->m_level;
        std::map<int, Channel> channels;
        channels[0] = {{0.f, m_game->m_levelSettings->m_songOffset,
            loadSong(level->m_songID
                ? MusicDownloadManager::sharedState()->pathForSong(level->m_songID)
                : level->getAudioFileName())}, false, true};
        channels[0].song.id = level->m_songID;

        auto snapshot = [&](float from) {
            Cue cue{from, {}};
            for (auto const& [id, channel] : channels)
                if (channel.playing) {
                    Layer layer = channel.song;
                    layer.channel = id;
                    if (channel.muted) layer.volume = 0.f;
                    cue.layers.push_back(layer);
                }
            m_cues.push_back(cue);
        };
        snapshot(0.f);

        for (auto [time, trigger, id] : triggers) {
            auto& channel = channels[id];
            if (trigger->m_objectID == 1934) {
                if (trigger->m_volume > 0.f)
                    for (auto& [other, state] : channels) state.song.hidden = true;
                auto resolved = resolveSong(trigger);
                channel.song = {
                    time, resolved.start / 1000.f,
                    loadSong(MusicDownloadManager::sharedState()->pathForSong(resolved.song))
                };
                channel.song.id = resolved.song;
                channel.song.volume = trigger->m_volume;
                channel.song.speed = trigger->m_speed;
                channel.playing = true;
                channel.muted = trigger->m_volume <= 0.f;
            }
            else if (trigger->m_stop) channel.playing = false;
            else if (trigger->m_changeVolume || trigger->m_changeSpeed) {
                if (trigger->m_changeVolume) {
                    channel.muted = trigger->m_volume <= 0.f;
                    channel.song.volume = trigger->m_volume;
                }
                if (trigger->m_changeSpeed) {
                    // carry on from the current position at the new speed
                    channel.song.start += (time - channel.song.time) * channel.song.rate();
                    channel.song.time = time;
                    channel.song.speed = trigger->m_speed;
                }
            }
            else continue;
            snapshot(time);
        }
    }

    // Spek's palette: black, blue, purple, red, orange, yellow, white (as RGB565)
    static uint16_t color(int value) {
        static constexpr int stops[7][3] = {
            {0, 0, 0}, {10, 10, 110}, {120, 0, 150}, {215, 20, 40},
            {255, 130, 0}, {255, 235, 40}, {255, 255, 255}
        };
        float f = value / 255.f * 6.f;
        int i = std::min((int)f, 5);
        f -= i;
        int c[3];
        for (int k = 0; k < 3; k++) c[k] = stops[i][k] + (stops[i + 1][k] - stops[i][k]) * f;
        return (uint16_t)(((c[0] >> 3) << 11) | ((c[1] >> 2) << 5) | (c[2] >> 3));
    }

    // Each piece of a song is turned into a texture once, then only moved and scaled
    CCTexture2D* tile(Spectrogram* spec, int index) {
        auto key = std::make_pair(spec, index);
        if (m_tiles.contains(key)) return m_tiles[key];
        if (m_tiles.size() >= 64) m_tiles.clear(); // about 64 MB

        static const auto palette = [] {
            std::array<uint16_t, 256> table;
            for (int v = 0; v < 256; v++) table[v] = color(v);
            return table;
        }();
        std::vector<uint16_t> pixels(TILE * BANDS, 0);
        long cols = spec->data.size() / BANDS;
        for (long x = 0; x < TILE && index * TILE + x < cols; x++) {
            auto column = &spec->data[(index * TILE + x) * BANDS];
            for (int b = 0; b < BANDS; b++) // texture row 0 is the top
                pixels[(BANDS - 1 - b) * TILE + x] = palette[column[b]];
        }
        auto texture = new CCTexture2D();
        texture->initWithData(pixels.data(), kCCTexture2DPixelFormat_RGB565,
            TILE, BANDS, CCSize(TILE, BANDS));
        m_tiles[key] = texture;
        texture->release();
        return texture;
    }

    // Levels and editor playtests only
    void updateLine() {
        bool playing = !m_editor || m_editor->m_playbackMode != PlaybackMode::Not;
        m_line->setVisible(playing && m_game->m_player1 &&
            Mod::get()->getSettingValue<bool>("player-line"));
        if (!m_line->isVisible()) return;
        auto world = m_game->m_objectLayer->convertToWorldSpace(m_game->m_player1->getPosition());
        m_line->setPositionX(m_game->convertToNodeSpace(world).x - 0.5f);
    }

    // Text for every channel playing at level time t
    void updateInfo(float t, float y, bool live) {
        m_info->setVisible(Mod::get()->getSettingValue<bool>("song-info"));
        if (!m_info->isVisible()) return;
        Cue const* cue = &m_cues.front();
        for (auto const& c : m_cues)
            if (c.from <= t) cue = &c;
        std::string text;
        for (auto const& song : cue->layers) {
            int ms = (int)((song.start + (t - song.time) * song.rate()) * 1000.f);
            // while playing, ask the game where the song really is
            if (live) ms = (int)FMODAudioEngine::sharedEngine()->getMusicTimeMS(song.channel);
            text += fmt::format("CH{}  ID {}  {} ms  speed {}  vol {:.0f}%\n",
                song.channel, song.id, ms, song.speed, song.volume * 100.f);
        }
        if (text != m_text) {
            m_text = text;
            m_info->setString(text.c_str());
        }
        m_info->setPosition({4.f, y});
    }

    void update(float dt) override {
        updateLine(); // works even with the spectrogram turned off
        auto mod = Mod::get();
        setVisible(mod->getSettingValue<bool>("enabled"));
        if (!isVisible()) return;

        // Rebuild the song timeline only when it can have changed
        bool playtesting = m_editor && m_editor->m_playbackMode != PlaybackMode::Not;
        unsigned int count = m_game->m_objects->count();
        m_timer += dt;
        // Levels build it once; the editor refreshes it while you edit
        if (m_cues.empty() || (m_editor && !playtesting && m_timer >= 0.5f &&
                (count != m_objectCount || m_timer >= 1.f))) {
            m_timer = 0.f;
            m_objectCount = count;
            if (!m_editor) buildTable();
            rebuildCues();
        }

        // Sit above the build toolbar while editing, at the very bottom otherwise
        float bottom = 0.f;
        if (m_editor && !playtesting && m_editor->m_editorUI)
            bottom = m_editor->m_editorUI->m_toolbarHeight;

        float width = CCDirector::get()->getWinSize().width;
        float height = mod->getSettingValue<int64_t>("height");
        auto opacity = (GLubyte)(mod->getSettingValue<int64_t>("opacity") * 255 / 100);
        float scale = CCDirector::get()->getContentScaleFactor();
        auto layer = m_game->m_objectLayer;

        m_back->setContentSize({width, height});
        m_back->setPosition({0.f, bottom});
        m_back->setOpacity(opacity);

        // Screen x -> level x (includes camera and zoom) -> level time
        auto levelTime = [&](float screenX) {
            float levelX = layer->convertToNodeSpace(this->convertToWorldSpace({screenX, bottom})).x;
            return timeAt({levelX, 0.f});
        };
        // at the player while playing, at the middle of the screen while editing
        bool playing = !m_editor || playtesting;
        updateInfo(playing && m_game->m_player1
            ? timeAt({m_game->m_player1->getPositionX(), 0.f})
            : levelTime(width / 2.f), bottom + height + 2.f, playing);

        size_t used = 0;
        float t1 = levelTime(0.f);
        for (int i = 0; i < SEGMENTS; i++) {
            float x0 = width * i / SEGMENTS, segment = width / SEGMENTS;
            float t0 = t1;
            t1 = levelTime(x0 + segment);
            if (t1 <= t0) continue;
            float perSecond = segment / (t1 - t0);

            for (float a = t0; a < t1;) {
                Cue const* cue = &m_cues.front();
                float b = t1; // where the next song change cuts this slice
                for (auto const& c : m_cues) {
                    if (c.from <= a) cue = &c;
                    else { b = std::min(b, c.from); break; }
                }

                bool first = true;
                for (auto const& song : cue->layers) {
                    if (song.hidden || song.volume <= 0.f) continue;
                    if (!song.spec || !song.spec->ready || song.spec->data.empty()) continue;
                    double speed = song.rate() * COLS_PER_SEC; // columns per level second
                    double cols = song.spec->data.size() / BANDS;
                    double start = (song.start + (a - song.time) * song.rate()) * COLS_PER_SEC;
                    double from = std::max(0.0, start);
                    double to = std::min(cols, start + (b - a) * speed);

                    while (to - from > 0.001) {
                        int index = (int)(from / TILE);
                        double end = std::min(to, (index + 1.0) * TILE);
                        auto texture = tile(song.spec.get(), index);
                        if (used == m_sprites.size()) {
                            auto sprite = CCSprite::createWithTexture(texture);
                            sprite->setAnchorPoint({0.f, 0.f});
                            addChild(sprite);
                            m_sprites.push_back(sprite);
                        }
                        auto sprite = m_sprites[used++];
                        sprite->setTexture(texture);
                        sprite->setTextureRect({
                            (float)(from - index * TILE) / scale, 0.f,
                            (float)(end - from) / scale, BANDS / scale
                        });
                        float left = x0 + (a - t0 + (from - start) / speed) * perSecond;
                        float wide = (end - from) / speed * perSecond;
                        sprite->setPosition({left, bottom});
                        sprite->setScaleX(wide / ((end - from) / scale));
                        sprite->setScaleY(height / (BANDS / scale));
                        sprite->setOpacity(opacity);
                        // other song channels are added on top
                        sprite->setBlendFunc({GL_SRC_ALPHA, (GLenum)(first ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE)});
                        sprite->setVisible(true);
                        from = end;
                    }
                    first = false;
                }
                a = b;
            }
        }
        for (; used < m_sprites.size(); used++) m_sprites[used]->setVisible(false);
    }

public:

    static void attach(GJBaseGameLayer* game, LevelEditorLayer* editor, int z) {
        auto node = new SpectrogramNode();
        node->init();
        node->autorelease();
        node->m_game = game;
        node->m_editor = editor;
        node->m_back = CCLayerColor::create(ccc4(0, 0, 0, 255));
        node->addChild(node->m_back, -1);
        node->m_line = CCLayerColor::create(ccc4(0, 255, 0, 255));
        node->m_line->setContentSize({1.f, CCDirector::get()->getWinSize().height});
        node->m_line->setVisible(false);
        game->addChild(node->m_line, z); // separate from the spectrogram's visibility
        node->m_info = CCLabelBMFont::create("", "chatFont.fnt");
        node->m_info->setAnchorPoint({0.f, 0.f});
        node->m_info->setScale(0.45f);
        node->addChild(node->m_info, 1);
        node->setID("spectrogram"_spr);
        game->addChild(node, z - 1);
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
