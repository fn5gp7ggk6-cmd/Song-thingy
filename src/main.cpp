#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <algorithm>
#include <map>
#include "audio.hpp"

using namespace geode::prelude;

class SpectrogramNode : public CCNode {
    // From level time `time` on, `spec` plays starting at `start` seconds into the song
    struct Cue { float time; float start; std::shared_ptr<Spectrogram> spec; };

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

    void rebuildCues() {
        m_cues.clear();
        m_cues.push_back({
            0.f, m_game->m_levelSettings->m_songOffset,
                        loadSong(m_game->m_level->m_songID
                ? MusicDownloadManager::sharedState()->pathForSong(m_game->m_level->m_songID)
                : m_game->m_level->getAudioFileName())
        });
        for (auto obj : CCArrayExt<GameObject*>(m_game->m_objects)) {
            if (obj->m_objectID != 1934) continue; // song trigger
            auto song = static_cast<SongTriggerGameObject*>(obj);
            // skip preload-only, other channels, and triggers not activated by x position
            if (song->m_prep || song->m_songChannel != 0) continue;
            if (song->m_isTouchTriggered || song->m_isSpawnTriggered) continue;
            m_cues.push_back({
                timeAt(song->getPosition()), song->m_start / 1000.f,
                loadSong(MusicDownloadManager::sharedState()->pathForSong(song->m_soundID))
            });
        }
        std::stable_sort(m_cues.begin() + 1, m_cues.end(),
            [](Cue const& a, Cue const& b) { return a.time < b.time; });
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
                if (c.time <= t) cue = &c;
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

class $modify(PlayLayer) {    bool init(GJGameLevel* level, bool dontCreateObjects) {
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
