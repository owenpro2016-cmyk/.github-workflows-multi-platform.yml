#include <geode/prelude.hpp>
#include <Geode/binding/PlayLayer.hpp>
#include <Geode/binding/GJBaseGameLayer.hpp>
#include <Geode/binding/PlayerObject.hpp>
#include <Geode/cocos/draw_nodes/CCDrawNode.h>
#include <Geode/cocos/label_nodes/CCLabelBMFont.h>
#include <Geode/utils/async.hpp>
#include <Geode/ui/Notification.hpp>
#include <cmath>
#include <vector>
#include <string>
#include <fstream>
#include <filesystem>
#include <atomic>
#include <mutex>
#include <algorithm>

using namespace geode::prelude;

// =============================================================================
// 1. CONSTANTES DE FISICA
// =============================================================================
namespace GDPhysics {
    constexpr float GRAVITY           = -0.958199f;
    constexpr float TERMINAL_VELOCITY = -15.6f;
    constexpr float BASE_SPEED_X      = 5.193f;
    constexpr double TARGET_FPS       = 60.0;
    constexpr double MS_PER_FRAME     = 1000.0 / TARGET_FPS;
}

// =============================================================================
// 2. CONFIGURACION GLOBAL
// =============================================================================
enum class CorrectionMode { Off, Lenient, Normal, Aggressive, FramePerfect };

static CorrectionMode g_mode = CorrectionMode::Normal;
static double g_correctionSensitivityMs = 50.0;
static bool   g_showCoach        = true;
static bool   g_showTrajectory   = true;
static bool   g_showTimeline     = true;
static bool   g_showStats        = true;
static bool   g_showFrame        = true;
static bool   g_toastCorrections = false;
static bool   g_exportClicks     = true;

static double modeToSensitivity(CorrectionMode m) {
    switch (m) {
        case CorrectionMode::Off:          return 0.0;
        case CorrectionMode::Lenient:      return g_correctionSensitivityMs * 1.5;
        case CorrectionMode::Normal:       return g_correctionSensitivityMs;
        case CorrectionMode::Aggressive:   return g_correctionSensitivityMs * 0.6;
        case CorrectionMode::FramePerfect: return 2.0;
    }
    return g_correctionSensitivityMs;
}

static CorrectionMode parseMode(std::string const& s) {
    if (s == "off")           return CorrectionMode::Off;
    if (s == "lenient")       return CorrectionMode::Lenient;
    if (s == "aggressive")    return CorrectionMode::Aggressive;
    if (s == "frame-perfect") return CorrectionMode::FramePerfect;
    return CorrectionMode::Normal;
}

$on_mod(Loaded) {
    g_mode                    = parseMode(Mod::get()->getSettingValue<std::string>("correction-mode"));
    g_correctionSensitivityMs = Mod::get()->getSettingValue<double>("correction-sensitivity");
    g_showCoach               = Mod::get()->getSettingValue<bool>("show-coach");
    g_showTrajectory          = Mod::get()->getSettingValue<bool>("show-trajectory");
    g_showTimeline            = Mod::get()->getSettingValue<bool>("show-timeline");
    g_showStats               = Mod::get()->getSettingValue<bool>("show-stats");
    g_showFrame               = Mod::get()->getSettingValue<bool>("show-frame");
    g_toastCorrections        = Mod::get()->getSettingValue<bool>("toast-corrections");
    g_exportClicks            = Mod::get()->getSettingValue<bool>("export-clicks");

    listenForSettingChanges<std::string>("correction-mode",         [](std::string s){ g_mode = parseMode(s); });
    listenForSettingChanges<double>     ("correction-sensitivity",  [](double v){ g_correctionSensitivityMs = v; });
    listenForSettingChanges<bool>       ("show-coach",              [](bool v){ g_showCoach = v; });
    listenForSettingChanges<bool>       ("show-trajectory",         [](bool v){ g_showTrajectory = v; });
    listenForSettingChanges<bool>       ("show-timeline",           [](bool v){ g_showTimeline = v; });
    listenForSettingChanges<bool>       ("show-stats",              [](bool v){ g_showStats = v; });
    listenForSettingChanges<bool>       ("show-frame",              [](bool v){ g_showFrame = v; });
    listenForSettingChanges<bool>       ("toast-corrections",       [](bool v){ g_toastCorrections = v; });
    listenForSettingChanges<bool>       ("export-clicks",           [](bool v){ g_exportClicks = v; });
}

// =============================================================================
// 3. REGISTRO DE CLICKS + ESTADISTICAS (Protegido con Mutex)
// =============================================================================
struct ClickEvent {
    int64_t frame;
    double  timeMs;
    bool    isDown;
    bool    isPlayer1;
    bool    wasCorrected;
};

static std::vector<ClickEvent> g_clickLog;
static std::mutex              g_logMutex; // Protege el vector contra accesos concurrentes
static std::atomic<bool>       g_injecting{false};

struct RunStats {
    int totalClicks        = 0;
    int correctedClicks    = 0;
    int totalAttempts      = 0;
    int successfulAttempts = 0;
};
static RunStats g_stats;

// =============================================================================
// 4. SIMULACION DE FISICA
// =============================================================================
struct SimPoint { CCPoint pos; float vy; bool valid; };

static std::vector<SimPoint> simulateTrajectory(PlayerObject* player, int frames) {
    std::vector<SimPoint> pts;
    if (!player) return pts;

    float gravity  = GDPhysics::GRAVITY;
    float terminal = GDPhysics::TERMINAL_VELOCITY;
    float speedX   = GDPhysics::BASE_SPEED_X;

    if (player->m_isUpsideDown) {
        gravity  = -gravity;
        terminal = -terminal;
    }

    CCPoint pos   = player->getPosition();
    float   vy    = player->m_yVelocity;
    bool onGround = player->m_isOnGround;

    for (int i = 0; i < frames; ++i) {
        if (!onGround) {
            vy += gravity;
            if (gravity < 0 && vy < terminal) vy = terminal;
            if (gravity > 0 && vy > terminal) vy = terminal;
            pos.y += vy;
        }
        pos.x += speedX;
        pts.push_back({pos, vy, true});
    }
    return pts;
}

// =============================================================================
// 5. HOOK handleButton (Thread-safe)
// =============================================================================
class $modify(ClickRecorder, GJBaseGameLayer) {
    void handleButton(bool down, int button, bool isPlayer1) {
        auto pl = PlayLayer::get();
        if (pl) {
            double  tMs = pl->getCurrentTime() * 1000.0;
            int64_t fr  = static_cast<int64_t>(tMs / GDPhysics::MS_PER_FRAME);
            bool corrected = g_injecting.load();
            
            // Bloqueo de mutex para evitar corrupción del vector
            {
                std::lock_guard<std::mutex> lock(g_logMutex);
                g_clickLog.push_back({ fr, tMs, down, isPlayer1, corrected });
            }
            
            if (down) {
                g_stats.totalClicks++;
                if (corrected) g_stats.correctedClicks++;
            }
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }
};

// =============================================================================
// 6. INTERCEPTOR DE INPUT CORREGIDO
// =============================================================================
class $modify(PerfectTimingAssist, CCTouchDispatcher) {
    void touches(CCSet* touches, CCEvent* event, unsigned int index) {
        auto pl = PlayLayer::get();
        
        // Fix: Verificar que el juego esté activo y no en pausa o muerte
        if (!pl || g_mode == CorrectionMode::Off || !pl->m_player1 || pl->m_player1->m_isDead || pl->m_isPaused) {
            CCTouchDispatcher::touches(touches, event, index);
            return;
        }

        double  currentTimeMs = pl->getCurrentTime() * 1000.0;
        int64_t currentFrame  = static_cast<int64_t>(currentTimeMs / GDPhysics::MS_PER_FRAME);
        double  threshold     = modeToSensitivity(g_mode);
        bool    isTooEarly    = false;

        auto p1 = pl->m_player1;
        if (p1->m_isOnGround) {
            double timeToNextFrame = GDPhysics::MS_PER_FRAME -
                                     std::fmod(currentTimeMs, GDPhysics::MS_PER_FRAME);
            if (timeToNextFrame > threshold) isTooEarly = true;
        }

        if (isTooEarly) {
            log::debug("[PTA] Input corregido (frame {}).", currentFrame);
            
            double delayMs = (g_mode == CorrectionMode::FramePerfect)
                             ? GDPhysics::MS_PER_FRAME
                             : GDPhysics::MS_PER_FRAME * 1.5;

            if (g_toastCorrections) {
                Notification::create("Click corregido", NotificationIcon::Info, 0.5f)->show();
            }

            // Fix CRÍTICO: Capturamos una referencia segura (Ref) para evitar crash si el nivel termina.
            Ref<PlayLayer> safePl = pl;
            
            async::spawn([safePl, delayMs]() -> arc::Future<> {
                co_await async::sleep(asp::Duration::fromMillis(static_cast<int64_t>(delayMs)));
                
                // Verificamos que el PlayLayer siga vivo y el jugador no esté muerto
                if (!safePl || safePl->m_player1->m_isDead) co_return;

                g_injecting = true;
                safePl->handleButton(true, 1, true);
                co_await async::sleep(asp::Duration::fromMillis(5));
                safePl->handleButton(false, 1, true);
                g_injecting = false;
            });
            return;
        }

        CCTouchDispatcher::touches(touches, event, index);
    }
};

// =============================================================================
// 7. OVERLAY VISUAL (Optimizado para evitar lag)
// =============================================================================
class $modify(PTAOverlay, PlayLayer) {
    CCDrawNode*    m_coachNode      = nullptr;
    CCDrawNode*    m_trajectoryNode = nullptr;
    CCDrawNode*    m_timelineNode   = nullptr;
    CCLabelBMFont* m_frameLabel     = nullptr;
    CCLabelBMFont* m_stateLabel     = nullptr;
    CCLabelBMFont* m_statsLabel     = nullptr;
    CCLabelBMFont* m_modeLabel      = nullptr;

    bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
        if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;

        {
            std::lock_guard<std::mutex> lock(g_logMutex);
            g_clickLog.clear();
        }
        g_stats.totalClicks     = 0;
        g_stats.correctedClicks = 0;
        g_stats.totalAttempts++;

        CCSize win = CCDirector::get()->getWinSize();

        m_coachNode = CCDrawNode::create(); m_coachNode->setZOrder(200); this->addChild(m_coachNode);
        m_trajectoryNode = CCDrawNode::create(); m_trajectoryNode->setZOrder(199); this->addChild(m_trajectoryNode);
        m_timelineNode = CCDrawNode::create(); m_timelineNode->setZOrder(200); this->addChild(m_timelineNode);

        if (g_showFrame) {
            m_frameLabel = CCLabelBMFont::create("Frame: 0", "chatFont.fnt");
            m_frameLabel->setPosition(ccp(140, win.height - 15));
            m_frameLabel->setScale(0.35f);
            m_frameLabel->setZOrder(201);
            this->addChild(m_frameLabel);
        }

        if (g_showStats) {
            m_statsLabel = CCLabelBMFont::create("", "chatFont.fnt");
            m_statsLabel->setPosition(ccp(win.width - 160, win.height - 15));
            m_statsLabel->setScale(0.35f);
            m_statsLabel->setZOrder(201);
            this->addChild(m_statsLabel);
        }

        m_modeLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_modeLabel->setPosition(ccp(win.width / 2, win.height - 15));
        m_modeLabel->setScale(0.35f);
        m_modeLabel->setZOrder(201);
        this->addChild(m_modeLabel);

        m_stateLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_stateLabel->setPosition(ccp(win.width / 2, 130));
        m_stateLabel->setScale(0.55f);
        m_stateLabel->setZOrder(201);
        this->addChild(m_stateLabel);

        return true;
    }

    void draw() {
        PlayLayer::draw();
        if (!m_player1) return;

        double  currentTimeMs = this->getCurrentTime() * 1000.0;
        int64_t currentFrame  = static_cast<int64_t>(currentTimeMs / GDPhysics::MS_PER_FRAME);

        // Actualizar textos solo si están activos para ahorrar CPU
        if (m_frameLabel) m_frameLabel->setString(fmt::format("Frame: {} | {:.0f}ms", currentFrame, currentTimeMs).c_str());
        if (m_statsLabel) m_statsLabel->setString(fmt::format("Correcciones: {} / {}", g_stats.correctedClicks, g_stats.totalClicks).c_str());
        
        if (m_modeLabel) {
            const char* modeName = "Normal";
            switch (g_mode) {
                case CorrectionMode::Off:          modeName = "Off"; break;
                case CorrectionMode::Lenient:      modeName = "Lenient"; break;
                case CorrectionMode::Aggressive:   modeName = "Aggressive"; break;
                case CorrectionMode::FramePerfect: modeName = "Frame Perfect"; break;
                default:                            modeName = "Normal"; break;
            }
            m_modeLabel->setString(fmt::format("[{}]", modeName).c_str());
        }

        if (g_showTrajectory && m_trajectoryNode) {
            m_trajectoryNode->clear();
            auto pts = simulateTrajectory(m_player1, 30);
            CCPoint prev = m_player1->getPosition();
            for (size_t i = 0; i < pts.size(); ++i) {
                if (!pts[i].valid) continue;
                float alpha = 0.5f * (1.0f - float(i) / float(pts.size()));
                m_trajectoryNode->drawSegment(prev, pts[i].pos, 1.5f, ccc4f(0.0f, 1.0f, 1.0f, alpha));
                if (i % 5 == 4) m_trajectoryNode->drawDot(pts[i].pos, 2.5f, ccc4f(0.0f, 1.0f, 1.0f, alpha));
                prev = pts[i].pos;
            }
        }

        if (g_showCoach && m_coachNode) {
            m_coachNode->clear();
            CCPoint p = m_player1->getPosition();
            if (m_player1->m_isOnGround) {
                float pulse = 20.0f + 6.0f * std::sin(currentTimeMs / 80.0f);
                m_coachNode->drawDot(p, pulse,        ccc4f(0.0f, 1.0f, 0.4f, 0.30f));
                m_coachNode->drawDot(p, pulse - 6.0f, ccc4f(0.0f, 1.0f, 0.4f, 0.60f));
                if (m_stateLabel) {
                    m_stateLabel->setString("CLICK AHORA");
                    m_stateLabel->setColor(ccc3(0, 255, 102));
                }
            } else {
                m_coachNode->drawDot(p, 16.0f, ccc4f(0.0f, 1.0f, 1.0f, 0.15f));
                if (m_stateLabel) m_stateLabel->setString("");
            }
        }

        if (g_showTimeline && m_timelineNode) {
            m_timelineNode->clear();
            CCSize win = CCDirector::get()->getWinSize();
            float barY = 40.0f, barX0 = 30.0f, barX1 = win.width - 30.0f;
            float barLen = barX1 - barX0;

            const int64_t WINDOW = 300;
            int64_t startFrame = std::max<int64_t>(0, currentFrame - WINDOW / 2);
            int64_t endFrame   = startFrame + WINDOW;

            m_timelineNode->drawSegment(ccp(barX0, barY), ccp(barX1, barY), 2.0f, ccc4f(1,1,1,0.25f));

            auto frameToX = [&](int64_t f) -> float {
                float t = float(f - startFrame) / float(endFrame - startFrame);
                return barX0 + t * barLen;
            };

            // Copia segura del log para evitar crash si otro hilo lo modifica
            std::vector<ClickEvent> localLog;
            {
                std::lock_guard<std::mutex> lock(g_logMutex);
                localLog = g_clickLog;
            }

            for (size_t i = 0; i < localLog.size(); ++i) {
                const auto& ev = localLog[i];
                if (!ev.isDown || ev.frame < startFrame || ev.frame > endFrame) continue;

                float x = frameToX(ev.frame);
                int64_t endClickFrame = ev.frame + 2;
                for (size_t j = i + 1; j < localLog.size(); ++j) {
                    if (!localLog[j].isDown) { endClickFrame = localLog[j].frame; break; }
                }
                float w = std::max(2.0f, frameToX(endClickFrame) - x);
                ccColor4F col = ev.wasCorrected ? ccc4f(1.0f, 0.6f, 0.0f, 0.75f) : ccc4f(0.0f, 1.0f, 1.0f, 0.7f);

                m_timelineNode->drawSegment(ccp(x, barY + 10), ccp(x + w, barY + 10), 8.0f, col);
                m_timelineNode->drawSegment(ccp(x, barY - 4),  ccp(x, barY + 22),      1.5f, ccc4f(1,1,1,0.9f));
            }

            float cx = frameToX(currentFrame);
            m_timelineNode->drawSegment(ccp(cx, barY - 8), ccp(cx, barY + 26), 2.0f, ccc4f(1.0f, 0.3f, 0.3f, 0.9f));
        }
    }

    void levelComplete() {
        PlayLayer::levelComplete();
        g_stats.successfulAttempts++;
        if (g_exportClicks) exportClicksCsv();
    }

    void exportClicksCsv() {
        std::filesystem::path dir = Mod::get()->getSaveDir();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::filesystem::path file = dir / "clicks.csv";

        std::ofstream out(file);
        if (!out) { log::warn("[PTA] No se pudo crear el CSV"); return; }

        // Bloqueo al exportar
        std::lock_guard<std::mutex> lock(g_logMutex);
        
        out << "index,frame,time_ms,is_down,is_player1,was_corrected\n";
        for (size_t i = 0; i < g_clickLog.size(); ++i) {
            const auto& ev = g_clickLog[i];
            out << i << "," << ev.frame << "," << ev.timeMs << ","
                << (ev.isDown ? 1 : 0) << ","
                << (ev.isPlayer1 ? 1 : 0) << ","
                << (ev.wasCorrected ? 1 : 0) << "\n";
        }
        log::info("[PTA] Clicks exportados a {}", file.string());
    }
};
