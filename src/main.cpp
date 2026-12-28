// Predictive Input Buffer (Sodernos) - v1.5.0 pour Geode (GD 2.2081)
//
// Quand tu cliques (ou relaches en wave / robot), un joueur "fantome" invisible
// simule ton clic en avance. Si cliquer maintenant te tuerait mais qu'un clic
// 1..N ticks plus tard survit, ton clic est retarde d'autant : la console affiche
// SAVED avec le nombre de ticks. 1 tick = 1/240 s = 0.25 frame a 60 fps.
//
// - Touche (F4 par defaut, reglable) : fenetre max 1, 2, 4, 8, 16 ticks, puis OFF.
// - Repetition : si tu maintiens le clic, il est re-declenche sur chaque nouvel orbe.
// - Apres une mort / un restart, le clic est toujours relache : plus de clic
//   "tenu tout seul" sur la tentative suivante.
// - Panneau : la touche (F4 par defaut, reglable dans les settings du mod) ouvre
//   une fenetre avec le delai actuel, le dernier SAVED et un bouton Next.
//   Les evenements vont dans le journal Geode (geode/logs).
//
// Le moteur de prediction (fantome) reprend celui de Predictive Input Buffer v2.
//
// v1.4 (precision) :
// - le fantome recoit l'etat exact du joueur via les checkpoints de GD
//   (saveToCheckpoint / loadFromCheckpoint), comme en practice mode ;
// - un retard n'est accepte que s'il SURVIT entierement (plus de "survit un peu
//   plus longtemps") et la prediction regarde 2x plus loin ;
// - la decision est prise au debut d'un tick (meme instant que le clic retarde),
//   donc plus de decalage avec Click Between Frames.

#include <Geode/Geode.hpp>
#include <Geode/binding/ButtonSprite.hpp>
#include <Geode/ui/Popup.hpp>
#include <Geode/modify/EffectGameObject.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/GameObject.hpp>
#include <Geode/modify/HardStreak.hpp>
#include <Geode/modify/LevelEditorLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PlayerObject.hpp>
#include <Windows.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>
#include <unordered_set>
#include <vector>

using namespace geode::prelude;

namespace {
    constexpr int HOOK_PRIORITY = -1000000;
    constexpr float TICK = 0.25f;

    constexpr uint64_t typeBit(GameObjectType type) {
        return 1ull << static_cast<int>(type);
    }

    // Objects the ghost always collides with.
    constexpr uint64_t COLLIDING_TYPES = typeBit(GameObjectType::Solid) | typeBit(GameObjectType::Hazard) | typeBit(GameObjectType::Slope) |
                                         typeBit(GameObjectType::CollisionObject) | typeBit(GameObjectType::AnimatedHazard);

    // Objects the ghost may also interact with when smart prediction is on.
    constexpr uint64_t INTERACT_TYPES =
        typeBit(GameObjectType::YellowJumpPad) | typeBit(GameObjectType::PinkJumpPad) | typeBit(GameObjectType::RedJumpPad) |
        typeBit(GameObjectType::GravityPad) | typeBit(GameObjectType::SpiderPad) | typeBit(GameObjectType::YellowJumpRing) |
        typeBit(GameObjectType::PinkJumpRing) | typeBit(GameObjectType::RedJumpRing) | typeBit(GameObjectType::GravityRing) |
        typeBit(GameObjectType::GreenRing) | typeBit(GameObjectType::DropRing) | typeBit(GameObjectType::CustomRing) |
        typeBit(GameObjectType::DashRing) | typeBit(GameObjectType::GravityDashRing) | typeBit(GameObjectType::SpiderOrb) |
        typeBit(GameObjectType::InverseGravityPortal) | typeBit(GameObjectType::NormalGravityPortal) |
        typeBit(GameObjectType::GravityTogglePortal);

    // Portals that change too much state to simulate: reaching one ends prediction as "safe".
    constexpr uint64_t STOP_TYPES =
        typeBit(GameObjectType::ShipPortal) | typeBit(GameObjectType::CubePortal) | typeBit(GameObjectType::BallPortal) |
        typeBit(GameObjectType::UfoPortal) | typeBit(GameObjectType::WavePortal) | typeBit(GameObjectType::RobotPortal) |
        typeBit(GameObjectType::SpiderPortal) | typeBit(GameObjectType::SwingPortal) | typeBit(GameObjectType::DualPortal) |
        typeBit(GameObjectType::SoloPortal) | typeBit(GameObjectType::RegularSizePortal) | typeBit(GameObjectType::MiniSizePortal) |
        typeBit(GameObjectType::InverseMirrorPortal) | typeBit(GameObjectType::NormalMirrorPortal) |
        typeBit(GameObjectType::TeleportPortal) | typeBit(GameObjectType::TeleportOrb);

    float speedPortalValue(int id) {
        switch (id) {
            case 200: return 0.7f;   // slow
            case 201: return 0.9f;   // normal
            case 202: return 1.1f;   // fast
            case 203: return 1.3f;   // faster
            case 1334: return 1.6f;  // fastest
            default: return 0.f;
        }
    }

    struct QueuedInput {
        int ticksLeft;
        bool down;
    };

    struct ObjSnapshot {
        GameObject* object;
        bool isActivated;
        EffectGameObject* effect;
        bool activated;
        bool byP1;
        bool byP2;
    };

    struct Buffer {
        PlayerObject* ghost1 = nullptr;
        PlayerObject* ghost2 = nullptr;
        CCLayer* ghostLayer = nullptr;

        bool simulating = false;
        bool injecting = false;
        bool ghostDied = false;
        bool ghostHitPortal = false;
        bool realInput = false;     // what your finger is doing right now
        bool appliedInput = false;  // what the game has been told
        bool isPlayer1 = true;

        bool enabled = true;
        int window = 8;
        int ticksAll = 8;
        int ticksWave = 8;
        bool repeat = true;
        bool custom = false;  // F4 stage CUSTOM: window comes from "custom-ticks"

        bool exact = true;              // copy the player through GD's checkpoint data
        PlayerCheckpoint* checkpoint = nullptr;
        bool decide = false;            // an unsafe input waits for the next tick boundary
        bool decideDown = false;
        int decideRelease = -1;
        int lastSavedTick = -100000;
        int lastSavedDelay = 0;

        int cpsLimit = 0;       // 0 = never pause
        bool cpsPaused = false;  // clicking faster than cpsLimit: buffer off
        std::deque<std::chrono::steady_clock::time_point> pressTimes;

        std::deque<QueuedInput> queue;
        int shift = 0;  // delay applied to inputs while the queue is active

        float tickLength = TICK;
        int sinceInput = 999;
        int rapid = 0;

        bool smart = true;
        double budgetMs = 4.0;

        bool wasRing1 = false;
        bool wasRing2 = false;

        int clicks = 0;        // diagnostic: clicks seen by the handleButton hook
        int intercepts = 0;    // diagnostic: calls to intercept()
        int ghostsReady = 0;   // diagnostic: ghost players created
        std::unordered_set<GameObject*> simUsed;
        std::vector<ObjSnapshot> snapshots;
    } buf;

    // ------------------------------------------------------------ logging

    std::string lastEvent = "";  // last SAVED / WINDOW line, shown in the panel

    // WINDOW and SAVED: Geode log + the panel's "last event" line.
    template <class... Args>
    void say(fmt::format_string<Args...> f, Args&&... args) {
        auto msg = fmt::format(f, std::forward<Args>(args)...);
        log::info("{}", msg);
        lastEvent = msg;
    }

    // Geode log only.
    template <class... Args>
    void note(fmt::format_string<Args...> f, Args&&... args) {
        log::info("{}", fmt::format(f, std::forward<Args>(args)...));
    }

    // --------------------------------------------------------------- settings

    void readSettings() {
        auto* mod = Mod::get();
        buf.smart = mod->getSettingValue<bool>("smart-prediction");
        buf.budgetMs = mod->getSettingValue<double>("budget-ms");
        buf.exact = mod->getSettingValue<bool>("checkpoint-copy");
        buf.repeat = mod->getSettingValue<bool>("repeat-held");
        buf.enabled = mod->getSettingValue<bool>("enabled");
        buf.custom = mod->getSavedValue<bool>("custom-stage", false);
        auto key = buf.custom ? "custom-ticks" : "window-ticks";
        buf.window = std::clamp(static_cast<int>(mod->getSettingValue<int64_t>(key)), 1, 64);
        buf.ticksAll = buf.window;
        buf.cpsLimit = static_cast<int>(mod->getSettingValue<int64_t>("cps-limit"));
        buf.ticksWave = buf.window > 8 ? buf.window / 2 : buf.window;
    }

    std::string windowText() {
        if (!buf.enabled) {
            return "OFF (no buffering)";
        }
        return fmt::format("{}{} tick{} ({:.1f} ms)", buf.custom ? "CUSTOM " : "", buf.window, buf.window > 1 ? "s" : "",
            buf.window * 1000.0 / 240.0);
    }

    // Counts your real presses over the last second. At or above the CPS limit
    // the buffer steps aside (inputs go straight to the game) until you slow down.
    bool overCps(bool down) {
        auto now = std::chrono::steady_clock::now();
        if (down) {
            buf.pressTimes.push_back(now);
        }
        while (!buf.pressTimes.empty() && now - buf.pressTimes.front() > std::chrono::seconds(1)) {
            buf.pressTimes.pop_front();
        }
        int cps = static_cast<int>(buf.pressTimes.size());
        bool over = buf.cpsLimit > 0 && cps >= buf.cpsLimit;
        if (over != buf.cpsPaused) {
            buf.cpsPaused = over;
            if (over) {
                say("CPS       {} cps >= limit {}: buffer paused", cps, buf.cpsLimit);
            }
            else {
                say("CPS       {} cps, under limit {}: buffer back on", cps, buf.cpsLimit);
            }
        }
        return over;
    }

    // ------------------------------------------------------------------ ghost

    bool isGhost(PlayerObject* p) {
        return p && (p == buf.ghost1 || p == buf.ghost2);
    }

    void resetPending() {
        buf.queue.clear();
        buf.shift = 0;
        buf.decide = false;
    }

    void dropGhosts() {
        for (auto** g : { &buf.ghost1, &buf.ghost2 }) {
            if (*g) {
                (*g)->removeFromParentAndCleanup(true);
                (*g)->release();
                *g = nullptr;
            }
        }
        if (buf.ghostLayer) {
            buf.ghostLayer->removeAllChildrenWithCleanup(true);
            buf.ghostLayer->release();
            buf.ghostLayer = nullptr;
        }
        if (buf.checkpoint) {
            buf.checkpoint->release();
            buf.checkpoint = nullptr;
        }
        buf.decide = false;
        buf.simulating = false;
        buf.injecting = false;
        buf.rapid = 0;
        resetPending();
    }

    // Ghosts live in a detached layer that is never added to the scene, so their
    // particles / streaks are never drawn or updated between clicks.
    PlayerObject* makeGhost(PlayLayer* layer) {
        if (!buf.ghostLayer) {
            buf.ghostLayer = CCLayer::create();
            buf.ghostLayer->retain();
        }
        auto* ghost = PlayerObject::create(1, 1, layer, buf.ghostLayer, true);
        ghost->retain();
        ++buf.ghostsReady;
        ghost->setPosition(CCPoint(0.f, 105.f));
        ghost->setVisible(false);
        buf.ghostLayer->addChild(ghost);
        return ghost;
    }

    void sendButton(PlayLayer* layer, bool down) {
        buf.injecting = true;
        buf.appliedInput = down;
        layer->handleButton(down, 1, buf.isPlayer1);
        buf.injecting = false;
    }

    void pressGhost(PlayerObject* ghost, bool down) {
        if (down) {
            ghost->pushButton(PlayerButton::Jump);
        }
        else {
            ghost->releaseButton(PlayerButton::Jump);
        }
    }

    void copyState(PlayerObject* ghost, PlayerObject* real) {
        ghost->setVisible(false);
        ghost->resetTouchedRings(true);
        ghost->copyAttributes(real);
        // GD's own practice-mode snapshot: position, velocity, slopes, dash, last
        // collisions, snapped objects... exactly what GD needs to resume the player.
        if (buf.exact) {
            if (!buf.checkpoint) {
                buf.checkpoint = PlayerCheckpoint::create();
                buf.checkpoint->retain();
            }
            real->saveToCheckpoint(buf.checkpoint);
            ghost->loadFromCheckpoint(buf.checkpoint);
        }
        ghost->setScale(real->getScale());
        ghost->setContentSize(real->getContentSize());
        ghost->m_width = real->m_width;
        ghost->m_height = real->m_height;
        ghost->m_gravityMod = real->m_gravityMod;
        ghost->m_isOnGround = real->m_isOnGround;
        ghost->m_isUpsideDown = real->m_isUpsideDown;
        ghost->m_vehicleSize = real->m_vehicleSize;
        ghost->m_playerSpeed = real->m_playerSpeed;
        ghost->m_isDashing = real->m_isDashing;
        ghost->m_lastActivatedPortal = real->m_lastActivatedPortal;

        // Button / jump-buffer state, so the ghost starts exactly like the real player.
        ghost->m_holdingButtons = real->m_holdingButtons;
        ghost->m_jumpBuffered = real->m_jumpBuffered;
        ghost->m_wasJumpBuffered = real->m_wasJumpBuffered;
        ghost->m_stateJumpBuffered = real->m_stateJumpBuffered;
        ghost->m_stateRingJump = real->m_stateRingJump;
        ghost->m_stateRingJump2 = real->m_stateRingJump2;
        ghost->m_wasRobotJump = real->m_wasRobotJump;
        ghost->m_touchedRing = real->m_touchedRing;
        ghost->m_touchedPad = real->m_touchedPad;
        ghost->m_touchedGravityPortal = real->m_touchedGravityPortal;
    }

    // How long the player usually holds a click, so cube/ball/ufo/spider/swing
    // predictions model a tap instead of an infinite hold (holding auto-re-jumps).
    constexpr int HOLD_SAMPLES = 8;
    int holdSamples[HOLD_SAMPLES] = {};
    int holdCount = 0;
    int holdIndex = 0;
    int tickCount = 0;
    int pressTick = -1;

    void recordRealInput(bool down) {
        if (down) {
            pressTick = tickCount;
            return;
        }
        if (pressTick < 0) {
            return;
        }
        int held = std::clamp(tickCount - pressTick, 1, 240);
        pressTick = -1;
        holdSamples[holdIndex] = held;
        holdIndex = (holdIndex + 1) % HOLD_SAMPLES;
        holdCount = std::min(holdCount + 1, HOLD_SAMPLES);
    }

    int holdEstimate() {
        if (holdCount == 0) {
            return 12;  // ~50 ms, a typical tap
        }
        int tmp[HOLD_SAMPLES];
        std::copy(holdSamples, holdSamples + holdCount, tmp);
        std::nth_element(tmp, tmp + holdCount / 2, tmp + holdCount);
        return tmp[holdCount / 2];
    }

    void snapshotObject(GameObject* object) {
        if (!object || buf.simUsed.contains(object)) {
            return;
        }
        buf.simUsed.insert(object);
        ObjSnapshot s { object, object->m_isActivated, nullptr, false, false, false };
        if (auto* effect = typeinfo_cast<EffectGameObject*>(object)) {
            s.effect = effect;
            s.activated = effect->m_activated;
            s.byP1 = effect->m_activatedByPlayer1;
            s.byP2 = effect->m_activatedByPlayer2;
        }
        buf.snapshots.push_back(s);
    }

    void restoreObjects() {
        for (auto const& s : buf.snapshots) {
            s.object->m_isActivated = s.isActivated;
            if (s.effect) {
                s.effect->m_activated = s.activated;
                s.effect->m_activatedByPlayer1 = s.byP1;
                s.effect->m_activatedByPlayer2 = s.byP2;
            }
        }
        buf.snapshots.clear();
        buf.simUsed.clear();
    }

    void advanceGhost(PlayerObject* ghost, float dt) {
        ghost->update(dt);
        ghost->updateRotation(dt);
    }

    void checkGhost(PlayLayer* layer, PlayerObject* ghost, float dt) {
        ghost->m_collisionLogTop->removeAllObjects();
        ghost->m_collisionLogBottom->removeAllObjects();
        ghost->m_collisionLogLeft->removeAllObjects();
        ghost->m_collisionLogRight->removeAllObjects();
        layer->checkCollisions(ghost, dt, false);
    }

    bool isFlying(PlayerObject* player) {
        return player->m_isDart || player->m_isBird || player->m_isSwing;
    }

    enum class SimEnd { Ok, StopSearch };

    // Returns ticks survived after the input (horizon = fully safe).
    // releaseAfter: ticks after the press at which the ghost lets go (-1 = hold).
    // stopAt: stop as soon as this many ticks were survived.
    int simulate(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, int delay, bool down, int horizon, int releaseAfter,
        int stopAt, SimEnd* end) {
        *end = SimEnd::Ok;
        if (!buf.ghost1) {
            return horizon;
        }
        buf.simulating = true;
        buf.ghostDied = false;
        buf.ghostHitPortal = false;

        bool second = dual && buf.ghost2 && p2;
        copyState(buf.ghost1, p1);
        if (second) {
            copyState(buf.ghost2, p2);
        }

        float dt = buf.tickLength;
        if (!(dt > 0.001f && dt < 2.0f)) {
            dt = TICK;
        }

        bool flying = isFlying(p1) || (dual && p2 && isFlying(p2));
        int total = delay + horizon;
        int survived = 0;
        int airTicks = 0;
        int groundTicks = 0;
        int tick = 0;
        bool died = false;
        bool safe = false;

        for (; tick < total; ++tick) {
            if (tick == delay) {
                pressGhost(buf.ghost1, down);
                if (second) {
                    pressGhost(buf.ghost2, down);
                }
            }
            if (releaseAfter >= 0 && tick == delay + releaseAfter) {
                pressGhost(buf.ghost1, false);
                if (second) {
                    pressGhost(buf.ghost2, false);
                }
            }

            advanceGhost(buf.ghost1, dt);
            if (second) {
                advanceGhost(buf.ghost2, dt);
            }
            if (buf.ghostDied) {
                died = true;
                break;
            }

            checkGhost(layer, buf.ghost1, dt);
            if (!buf.ghostDied && second) {
                checkGhost(layer, buf.ghost2, dt);
            }
            if (buf.ghostDied) {
                died = true;
                break;
            }
            if (buf.ghostHitPortal) {
                safe = tick >= delay;
                break;
            }

            if (tick < delay) {
                continue;
            }
            ++survived;
            if (survived >= stopAt) {
                break;
            }
            if (flying) {
                continue;
            }

            bool grounded = buf.ghost1->m_isOnGround && (!second || buf.ghost2->m_isOnGround);
            if (!grounded) {
                ++airTicks;
                groundTicks = 0;
                continue;
            }
            if (airTicks < 6) {
                continue;
            }
            if (groundTicks > 2) {
                safe = true;
                break;
            }
            ++groundTicks;
        }

        // Died or hit an unsimulated portal before the delayed input even fired:
        // longer delays can't do better, stop searching.
        if ((died || buf.ghostHitPortal) && tick < delay) {
            *end = SimEnd::StopSearch;
        }
        restoreObjects();
        buf.simulating = false;
        return safe ? horizon : survived;
    }

    // How far ahead to predict (ticks). Twice as far as before: a click that is
    // only "safe for 0.2 s" was accepted even if it died just after.
    int horizonFor(PlayerObject* p1, PlayerObject* p2) {
        bool flying = isFlying(p1) || (p2 && isFlying(p2));
        bool miniWave = (p1->m_isDart && p1->m_vehicleSize < 1.f) || (p2 && p2->m_isDart && p2->m_vehicleSize < 1.f);
        return miniWave ? 40 : (flying ? 56 : 64);
    }

    // Find the smallest delay that fully survives. 0 = don't buffer.
    int searchDelay(PlayLayer* layer, PlayerObject* p1, PlayerObject* p2, bool dual, bool down, bool anyWave, int horizon, int maxDelay,
        int releaseAfter, int base, int* landed) {
        using clock = std::chrono::steady_clock;
        auto start = clock::now();
        auto overBudget = [&] {
            return std::chrono::duration<double, std::milli>(clock::now() - start).count() > buf.budgetMs;
        };

        // Only a delay that survives the WHOLE prediction counts. "Survives a bit
        // longer" used to be accepted too, which is how a SAVED click could still die.
        for (int k = 1; k <= maxDelay; ++k) {
            SimEnd end;
            int ret = simulate(layer, p1, p2, dual, k, down, horizon, releaseAfter, horizon, &end);
            if (end == SimEnd::StopSearch) {
                return 0;
            }
            // Survives the whole prediction, or clearly gets past the obstacle that
            // killed the click-now run (a "bit longer" used to count, and then died).
            bool good = ret >= horizon || ret >= base + (anyWave ? 16 : 24);
            if (good) {
                *landed = ret;
                return k;
            }
            if (overBudget()) {
                note("prediction budget hit at +{} ticks", k);
                return 0;
            }
        }
        return 0;
    }

    void queueInput(int ticks, bool down) {
        buf.queue.push_back({ ticks, down });
    }

    // Real input from the player. Returns true if it is held back (delayed).
    bool intercept(GJBaseGameLayer* self, bool down, bool isPlayer1) {
        ++buf.intercepts;
        auto* layer = GameManager::get()->m_playLayer;
        if (!layer) {
            return false;
        }

        bool dual = layer->m_gameState.m_isDualMode && layer->m_player2;
        auto* level = layer->m_level;
        if (level && !isPlayer1 && level->m_twoPlayerMode) {
            return false;
        }

        readSettings();
        buf.isPlayer1 = isPlayer1;
        // Create the ghost players on demand: the PlayLayer::init hook may not run on
        // this GD version, and without ghosts every click passes unchecked.
        if (!buf.ghost1 || !buf.ghost2) {
            dropGhosts();
            buf.ghost1 = makeGhost(layer);
            buf.ghost2 = makeGhost(layer);
        }
        buf.realInput = down;
        bool cpsPause = overCps(down);
        if (!buf.enabled) {
            buf.appliedInput = down;
            return false;
        }

        auto* p1 = self->m_player1;
        auto* p2 = dual ? layer->m_player2 : nullptr;
        if (!p1 || p1->m_isDead || p1->m_isShip || (p2 && p2->m_isShip)) {
            resetPending();
            buf.appliedInput = down;
            return false;
        }

        // A delay is in progress: shift this input by the same amount so your
        // rhythm (tap length, hold length, follow-up clicks) is preserved.
        if (!buf.queue.empty()) {
            int after = buf.queue.back().ticksLeft;
            queueInput(std::max(buf.shift, after), down);
            buf.sinceInput = 0;
            return true;
        }

        if (cpsPause) {
            buf.appliedInput = down;
            return false;
        }

        bool p1Wave = p1->m_isDart;
        bool anyWave = p1Wave || (p2 && p2->m_isDart);

        // Wave spam: don't fight fast inputs.
        if (buf.sinceInput < 8) {
            int before = buf.rapid++;
            buf.sinceInput = 0;
            if (before >= 2 && anyWave) {
                buf.appliedInput = down;
                return false;
            }
        }
        else {
            buf.sinceInput = 0;
            buf.rapid = 0;
        }

        // Releases only matter for wave and robot.
        if (!p1Wave) {
            bool robot = p1->m_isRobot;
            bool wave2 = false;
            if (p2 && !robot) {
                wave2 = p2->m_isDart;
                if (!wave2) {
                    robot = p2->m_isRobot;
                }
            }
            if (!wave2 && !down && !robot) {
                buf.appliedInput = false;
                return false;
            }
        }

        int horizon = horizonFor(p1, p2);
        int maxDelay = anyWave ? buf.ticksWave : buf.ticksAll;
        if (maxDelay <= 0) {
            buf.appliedInput = down;
            return false;
        }

        // Wave and robot releases are predicted separately, so hold there; everything
        // else (cube, ball, ufo, spider, swing) re-triggers while held, so model a tap.
        bool anyRobot = p1->m_isRobot || (p2 && p2->m_isRobot);
        int releaseAfter = (down && !anyWave && !anyRobot) ? holdEstimate() : -1;

        // Quick check right now: safe -> the click goes through untouched (keeps
        // Click Between Frames' sub-tick timing).
        SimEnd end;
        int base = simulate(layer, p1, p2, dual, 0, down, horizon, releaseAfter, horizon, &end);
        if (base >= horizon) {
            note("{} safe now (no delay needed)", down ? "click" : "release");
            buf.appliedInput = down;
            return false;
        }

        // Unsafe: hold the input until the start of the next tick and decide there.
        // Delayed inputs are always replayed at the start of a tick, so deciding
        // from that exact state makes the prediction match what really happens.
        buf.decide = true;
        buf.decideDown = down;
        buf.decideRelease = releaseAfter;
        queueInput(0, down);
        return true;
    }

    // Runs at the start of a tick, before physics, for an input held by intercept().
    void decideNow(PlayLayer* layer, PlayerObject* p1) {
        buf.decide = false;
        bool dual = layer->m_gameState.m_isDualMode && layer->m_player2;
        auto* p2 = dual ? layer->m_player2 : nullptr;
        bool down = buf.decideDown;
        if (!p1 || p1->m_isDead) {
            return;  // fires as is
        }
        bool anyWave = p1->m_isDart || (p2 && p2->m_isDart);
        int horizon = horizonFor(p1, p2);
        int maxDelay = anyWave ? buf.ticksWave : buf.ticksAll;

        SimEnd end;
        int base = simulate(layer, p1, p2, dual, 0, down, horizon, buf.decideRelease, horizon, &end);
        if (base >= horizon) {
            note("{} safe at tick start (no delay needed)", down ? "click" : "release");
            return;  // fires this tick
        }

        int landed = 0;
        int saved = searchDelay(layer, p1, p2, dual, down, anyWave, horizon, maxDelay, buf.decideRelease, base, &landed);
        if (saved <= 0) {
            note("{} now dies in {} ticks, no delay up to {} survives", down ? "click" : "release", base, maxDelay);
            return;  // fires this tick
        }

        say("SAVED     {} delayed by {} tick{} ({:.1f} ms)", down ? "click" : "release", saved, saved > 1 ? "s" : "",
            saved * 1000.0 / 240.0);
        for (auto& q : buf.queue) {
            q.ticksLeft += saved;
        }
        buf.shift = saved;
        buf.lastSavedTick = tickCount + saved;
        buf.lastSavedDelay = saved;
    }

    // F4: OFF -> 1 -> 2 -> 4 -> 8 -> 16 -> CUSTOM -> OFF -> ...
    void cycleWindow() {
        static int const steps[] = { 1, 2, 4, 8, 16 };
        auto* mod = Mod::get();
        readSettings();
        if (!buf.enabled) {
            mod->setSettingValue<bool>("enabled", true);
            mod->setSavedValue<bool>("custom-stage", false);
            mod->setSettingValue<int64_t>("window-ticks", steps[0]);
        }
        else if (buf.custom) {
            mod->setSavedValue<bool>("custom-stage", false);
            mod->setSettingValue<bool>("enabled", false);
        }
        else {
            int next = -1;
            for (int s : steps) {
                if (s > buf.window) {
                    next = s;
                    break;
                }
            }
            if (next < 0) {
                mod->setSavedValue<bool>("custom-stage", true);
            }
            else {
                mod->setSettingValue<int64_t>("window-ticks", next);
            }
        }
        readSettings();
        resetPending();
        say("WINDOW    -> {}", windowText());
    }

    void deliverPending(PlayLayer* layer, PlayerObject* player) {
        if (buf.sinceInput <= 998) {
            ++buf.sinceInput;
        }

        bool dual = layer->m_gameState.m_isDualMode && layer->m_player2;
        if (player->m_isShip || (dual && layer->m_player2->m_isShip)) {
            resetPending();
            if (buf.appliedInput != buf.realInput) {
                sendButton(layer, buf.realInput);
            }
            return;
        }

        if (buf.queue.empty()) {
            buf.decide = false;
            if (buf.appliedInput != buf.realInput) {
                sendButton(layer, buf.realInput);
            }
            return;
        }

        if (buf.decide) {
            decideNow(layer, player);
        }

        // An input queued with N ticks fires right before physics step N,
        // which is exactly what simulate(delay = N) tested.
        while (!buf.queue.empty() && buf.queue.front().ticksLeft <= 0) {
            bool down = buf.queue.front().down;
            buf.queue.pop_front();
            if (down != buf.appliedInput) {
                sendButton(layer, down);
            }
        }
        for (auto& q : buf.queue) {
            --q.ticksLeft;
        }
        if (buf.queue.empty()) {
            buf.shift = 0;
        }
    }

    // ----------------------------------------------------------------- repeat

    bool repeatMode(PlayerObject* p) {
        return !(p->m_isShip || p->m_isBird || p->m_isDart || p->m_isSwing);
    }

    bool touchingRing(PlayerObject* p) {
        return p->m_touchingRings && p->m_touchingRings->count() > 0;
    }

    // While the click is held, touching a NEW orb re-fires the click so the orb is used.
    void checkRepeat(PlayLayer* layer, PlayerObject* p, bool& wasRing) {
        bool ring = !p->m_isDead && repeatMode(p) && touchingRing(p);
        bool rising = ring && !wasRing;
        wasRing = ring;
        if (!rising || !buf.repeat || !buf.enabled || buf.cpsPaused) {
            return;
        }
        if (!buf.realInput || !buf.appliedInput || !buf.queue.empty()) {
            return;
        }
        sendButton(layer, false);
        sendButton(layer, true);
        note("REPEAT    held click re-fired on a new orb");
    }

    // ------------------------------------------------------------ death reset

    // 1 = jump held, 0 = not held, -1 = unknown.
    template <class M>
    int jumpHeldState(M const& holding) {
        if constexpr (requires { holding.find(1) != holding.end(); holding.find(1)->second; }) {
            auto it = holding.find(1);
            return (it != holding.end() && it->second) ? 1 : 0;
        }
        else {
            return -1;
        }
    }

    // New attempt: forget everything about the click and make sure the game itself
    // doesn't still think it is held (a release lost during the death animation
    // used to make the next attempt "hold" on its own until you clicked).
    void releaseAfterReset(PlayLayer* layer) {
        resetPending();
        buf.realInput = false;
        buf.appliedInput = false;
        buf.sinceInput = 999;
        buf.rapid = 0;
        buf.wasRing1 = false;
        buf.wasRing2 = false;
        pressTick = -1;

        int released = 0;
        for (auto* p : { layer->m_player1, layer->m_player2 }) {
            if (p && jumpHeldState(p->m_holdingButtons) != 0) {
                buf.injecting = true;
                p->releaseButton(PlayerButton::Jump);
                buf.injecting = false;
                ++released;
            }
        }
        note("RESET     new attempt, click state cleared ({} release(s) sent)", released);
    }
}

// ----------------------------------------------------------- panel (popup)

// Panel opened by the "cycle-key" keybind (F4 by default). It shows the max
// delay, the last SAVED and a Next button that cycles the delay.
class BufferPanel : public Popup {
public:
    static inline BufferPanel* s_open = nullptr;

    CCLabelBMFont* m_delayLabel = nullptr;
    CCLabelBMFont* m_lastLabel = nullptr;
    CCLabelBMFont* m_eventLabel = nullptr;
    CCLabelBMFont* m_diagLabel = nullptr;

    static BufferPanel* create() {
        auto ret = new BufferPanel();
        if (ret->init()) {
            ret->autorelease();
            return ret;
        }
        delete ret;
        return nullptr;
    }

    bool init() {
        if (!Popup::init(340.f, 230.f)) {
            return false;
        }
        this->setTitle("Predictive Input Buffer");

        m_delayLabel = CCLabelBMFont::create("", "bigFont.fnt");
        m_delayLabel->setScale(.5f);
        m_mainLayer->addChildAtPosition(m_delayLabel, Anchor::Center, ccp(0, 62));

        m_lastLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_lastLabel->setScale(.85f);
        m_mainLayer->addChildAtPosition(m_lastLabel, Anchor::Center, ccp(0, 30));

        m_eventLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_eventLabel->setScale(.7f);
        m_eventLabel->setColor({ 255, 220, 120 });
        m_mainLayer->addChildAtPosition(m_eventLabel, Anchor::Center, ccp(0, 2));

        m_diagLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_diagLabel->setScale(.6f);
        m_diagLabel->setColor({ 150, 220, 255 });
        m_mainLayer->addChildAtPosition(m_diagLabel, Anchor::Center, ccp(0, -44));

        auto hint = CCLabelBMFont::create("Press the panel key again to close", "chatFont.fnt");
        hint->setScale(.6f);
        hint->setOpacity(160);
        m_mainLayer->addChildAtPosition(hint, Anchor::Center, ccp(0, -28));

        auto nextSpr = ButtonSprite::create("Next", "goldFont.fnt", "GJ_button_01.png", .8f);
        nextSpr->setScale(.85f);
        auto nextBtn = CCMenuItemSpriteExtra::create(nextSpr, this, menu_selector(BufferPanel::onNext));
        m_buttonMenu->addChildAtPosition(nextBtn, Anchor::Bottom, ccp(-52, 28));

        auto closeSpr = ButtonSprite::create("Close", "goldFont.fnt", "GJ_button_01.png", .8f);
        closeSpr->setScale(.85f);
        auto closeBtn = CCMenuItemSpriteExtra::create(closeSpr, this, menu_selector(BufferPanel::onClose));
        m_buttonMenu->addChildAtPosition(closeBtn, Anchor::Bottom, ccp(42, 28));

        this->schedule(schedule_selector(BufferPanel::refresh), 0.2f);
        refresh(0.f);
        return true;
    }

    void refresh(float) {
        m_delayLabel->setString(fmt::format("Max delay: {}", windowText()).c_str());
        if (buf.lastSavedDelay > 0) {
            long long ago = std::max<long long>(0, static_cast<long long>(tickCount) - buf.lastSavedTick);
            m_lastLabel->setString(fmt::format("Last SAVED: {} tick(s), {} tick(s) ago", buf.lastSavedDelay, ago).c_str());
        }
        else {
            m_lastLabel->setString("No SAVED yet");
        }
        m_eventLabel->setString(lastEvent.substr(0, 70).c_str());
        m_diagLabel->setString(fmt::format("diag: clicks {}  intercepts {}  ghosts {}", buf.clicks, buf.intercepts, buf.ghostsReady).c_str());
    }

    void onNext(CCObject*) {
        cycleWindow();
        refresh(0.f);
    }

    void onClose(CCObject* sender) override {
        this->unschedule(schedule_selector(BufferPanel::refresh));
        if (s_open == this) {
            s_open = nullptr;
        }
        Popup::onClose(sender);
    }
};

// Opens the panel, or closes it when it is already open.
void togglePanel() {
    if (BufferPanel::s_open) {
        BufferPanel::s_open->onClose(nullptr);
        return;
    }
    auto* panel = BufferPanel::create();
    if (!panel) {
        return;
    }
    BufferPanel::s_open = panel;
    panel->show();
}

$on_mod(Loaded) {
    readSettings();
    log::info("Mod made by Sodernos");
    note("loaded v1.5.0, window {}", windowText());
}

// Panel key (setting "cycle-key", F4 by default).
$execute {
    listenForKeybindSettingPresses("cycle-key", [](Keybind const&, bool down, bool repeat, double) {
        if (down && !repeat) {
            togglePanel();
        }
    });
}

class $modify(BufPlayLayer, PlayLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("PlayLayer::destroyPlayer", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayLayer::playEndAnimationToPos", HOOK_PRIORITY);
    }

    void destroyPlayer(PlayerObject* player, GameObject* object) {
        if (buf.simulating && isGhost(player)) {
            buf.ghostDied = true;
            return;
        }
        if ((player == m_player1 || player == m_player2) && tickCount - buf.lastSavedTick < 240 && tickCount >= buf.lastSavedTick) {
            note("DIED      {} ticks after a SAVED click (delayed {} ticks)", tickCount - buf.lastSavedTick, buf.lastSavedDelay);
        }
        // The attempt is over: drop delayed inputs. The click state itself is
        // cleared on the next reset (see releaseAfterReset).
        resetPending();
        PlayLayer::destroyPlayer(player, object);
    }

    bool init(GJGameLevel* level, bool useReplay, bool ) {
        if (!PlayLayer::init(level, useReplay)) {
            return false;
        }
        dropGhosts();
        readSettings();
        buf.ghost1 = makeGhost(this);
        buf.ghost2 = makeGhost(this);
        buf.realInput = false;
        buf.appliedInput = false;
        buf.isPlayer1 = true;
        buf.sinceInput = 999;
        buf.rapid = 0;
        buf.wasRing1 = false;
        buf.wasRing2 = false;
        return true;
    }

    void onQuit() {
        dropGhosts();
        PlayLayer::onQuit();
    }

    void resetLevel() {
        resetPending();
        PlayLayer::resetLevel();
        releaseAfterReset(this);
    }

    void playEndAnimationToPos(CCPoint position) {
        if (buf.simulating) {
            return;
        }
        PlayLayer::playEndAnimationToPos(position);
    }
};

class $modify(BufEditorLayer, LevelEditorLayer) {
    bool init(GJGameLevel* level, bool noUI) {
        bool ok = LevelEditorLayer::init(level, noUI);
        dropGhosts();
        return ok;
    }
};

class $modify(BufHardStreak, HardStreak) {
    void addPoint(CCPoint point) {
        if (buf.simulating) {
            return;
        }
        HardStreak::addPoint(point);
    }
};

class $modify(BufEffectGameObject, EffectGameObject) {
    void triggerObject(GJBaseGameLayer* layer, int uniqueID, std::vector<int> const* remapKeys) {
        if (buf.simulating) {
            return;
        }
        EffectGameObject::triggerObject(layer, uniqueID, remapKeys);
    }
};

class $modify(BufGameObject, GameObject) {
    void playShineEffect() {
        if (buf.simulating) {
            return;
        }
        GameObject::playShineEffect();
    }
};

class $modify(BufPlayerObject, PlayerObject) {
    static void onModify(auto& self) {
        // Outermost update hook: runs once per physics step even when
        // Click Between Frames splits the step into sub-steps.
        (void)self.setHookPriority("PlayerObject::update", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayerObject::playSpiderDashEffect", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayerObject::incrementJumps", HOOK_PRIORITY);
        (void)self.setHookPriority("PlayerObject::ringJump", HOOK_PRIORITY);
    }

    // Runs 240x/sec per player. Ghost steps (during a simulation) go straight to the original.
    void update(float dt) {
        if (buf.simulating) {
            PlayerObject::update(dt);
            return;
        }
        auto* layer = GameManager::get()->m_playLayer;
        bool isP1 = layer && this == layer->m_player1;
        bool isP2 = layer && this == layer->m_player2;
        if (isP1) {
            ++tickCount;
            if (buf.enabled) {
                deliverPending(layer, this);
            }
            checkRepeat(layer, this, buf.wasRing1);
        }
        else if (isP2 && layer->m_gameState.m_isDualMode) {
            checkRepeat(layer, this, buf.wasRing2);
        }

        PlayerObject::update(dt);

        // The ghost must step with exactly the dt the real player gets.
        if (isP1 && dt > 0.f) {
            buf.tickLength = dt;
        }
    }

    void incrementJumps() {
        if (buf.simulating) {
            return;
        }
        PlayerObject::incrementJumps();
    }

    void playSpiderDashEffect(CCPoint from, CCPoint to) {
        if (buf.simulating) {
            return;
        }
        PlayerObject::playSpiderDashEffect(from, to);
    }

    void ringJump(RingObject* ring, bool skipCheck) {
        if (buf.simulating) {
            if (!buf.smart || !isGhost(this)) {
                return;
            }
            snapshotObject(ring);
        }
        PlayerObject::ringJump(ring, skipCheck);
    }
};

class $modify(BufBaseGameLayer, GJBaseGameLayer) {
    static void onModify(auto& self) {
        (void)self.setHookPriority("GJBaseGameLayer::canBeActivatedByPlayer", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::handleButton", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::collisionCheckObjects", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::playerTouchedRing", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::flipGravity", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::gameEventTriggered", HOOK_PRIORITY);
        (void)self.setHookPriority("GJBaseGameLayer::playerWillSwitchMode", HOOK_PRIORITY);
    }

    // During a simulation the ghost may use each object once; the real activation
    // state is snapshotted and restored afterwards so the real player is unaffected.
    bool canBeActivatedByPlayer(PlayerObject* player, EffectGameObject* object) {
        if (buf.simulating) {
            if (!buf.smart || !isGhost(player) || !object || buf.simUsed.contains(object)) {
                return false;
            }
            snapshotObject(object);
            return true;
        }
        return GJBaseGameLayer::canBeActivatedByPlayer(player, object);
    }

    void collisionCheckObjects(PlayerObject* player, std::vector<GameObject*>* objects, int objectCount, float dt) {
        if (!buf.simulating) {
            GJBaseGameLayer::collisionCheckObjects(player, objects, objectCount, dt);
            return;
        }
        static std::vector<GameObject*> relevant;
        relevant.clear();
        if (static_cast<int>(relevant.capacity()) < objectCount) {
            relevant.reserve(objectCount);
        }

        uint64_t keep = buf.smart ? (COLLIDING_TYPES | INTERACT_TYPES) : COLLIDING_TYPES;
        bool haveRect = false;
        CCRect ghostRect;
        auto& list = *objects;
        for (int i = 0; i < objectCount; ++i) {
            auto* object = list[i];
            if (!object) {
                continue;
            }
            auto type = static_cast<unsigned>(object->m_objectType);
            uint64_t bit = type < 64 ? (1ull << type) : 0;
            if (keep & bit) {
                relevant.push_back(object);
                continue;
            }
            if (!buf.smart) {
                continue;
            }
            bool stop = (STOP_TYPES & bit) != 0;
            float speed = stop ? 0.f : speedPortalValue(object->m_objectID);
            if (!stop && speed <= 0.f) {
                continue;
            }
            if (!haveRect) {
                ghostRect = player->getObjectRect();
                haveRect = true;
            }
            if (ghostRect.intersectsRect(object->getObjectRect())) {
                if (stop) {
                    buf.ghostHitPortal = true;
                }
                else {
                    player->m_playerSpeed = speed;
                }
            }
        }
        GJBaseGameLayer::collisionCheckObjects(player, &relevant, static_cast<int>(relevant.size()), dt);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        if (!buf.simulating && button == 1 && !buf.injecting) {
            if (down) {
                ++buf.clicks;
            }
            recordRealInput(down);
            if (intercept(this, down, isPlayer1)) {
                return;
            }
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void playerTouchedRing(PlayerObject* player, RingObject* ring) {
        if (buf.simulating) {
            if (!buf.smart || !isGhost(player)) {
                return;
            }
            snapshotObject(ring);
        }
        GJBaseGameLayer::playerTouchedRing(player, ring);
    }

    // Gravity portals / blue pads / blue orbs: flip only the ghost, no layer effects.
    void flipGravity(PlayerObject* player, bool flip, bool noEffects) {
        if (buf.simulating) {
            if (buf.smart && isGhost(player)) {
                player->flipGravity(flip, true);
            }
            return;
        }
        GJBaseGameLayer::flipGravity(player, flip, noEffects);
    }

    // Never let ghost activity fire event triggers in the real level.
    void gameEventTriggered(GJGameEvent event, int material, int playerID) {
        if (buf.simulating) {
            return;
        }
        GJBaseGameLayer::gameEventTriggered(event, material, playerID);
    }

    // Safety net in case a mode portal slips through: end prediction, change nothing.
    void playerWillSwitchMode(PlayerObject* player, GameObject* object) {
        if (buf.simulating) {
            buf.ghostHitPortal = true;
            return;
        }
        GJBaseGameLayer::playerWillSwitchMode(player, object);
    }
};
