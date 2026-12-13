#define WLR_USE_UNSTABLE

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <lua.hpp>
#include <sstream>
#include <string>
#include <vector>

#include <hyprland/src/includes.hpp>

#define private public
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/config/ConfigManager.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/shared/animation/AnimationTree.hpp>
#include <hyprland/src/config/values/types/BoolValue.hpp>
#include <hyprland/src/config/values/types/FloatValue.hpp>
#include <hyprland/src/config/values/types/IntValue.hpp>
#include <hyprland/src/config/values/types/StringValue.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/helpers/AnimatedVariable.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/managers/eventLoop/EventLoopManager.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/render/Renderer.hpp>
#undef private

#include "globals.hpp"

#include <hyprutils/string/VarList.hpp>

using namespace Hyprutils::String;
using namespace Hyprutils::Animation;

namespace {

    struct SConfigValues {
        SP<Config::Values::CBoolValue>   enable;
        SP<Config::Values::CBoolValue>   touchEdge;
        SP<Config::Values::CFloatValue>  edgeHeight;
        SP<Config::Values::CFloatValue>  minScale;
        SP<Config::Values::CFloatValue>  homeScale;
        SP<Config::Values::CFloatValue>  followX;
        SP<Config::Values::CFloatValue>  followY;
        SP<Config::Values::CIntValue>    cardRounding;
        SP<Config::Values::CIntValue>    cardHoldMs;
        SP<Config::Values::CStringValue> homeDispatch;
        SP<Config::Values::CStringValue> cardDispatch;
    } g_cfg;

    struct SMorphState {
        PHLWINDOWREF window;
        CBox         origBox;
        float        origAlpha  = 1.F;
        bool         active     = false;
        bool         settling   = false;
        bool         holding    = false;
        double       progress   = 0.0;
        double       dx         = 0.0;
        double       dy         = 0.0;
        uint64_t     generation = 0;
    } g_morph;

    struct STouchGesture {
        bool     tracking  = false;
        int32_t  touchID   = -1;
        Vector2D startPos;
        Vector2D lastPos;
        uint32_t startMs   = 0;
        uint32_t lastMs    = 0;
        double   vy        = 0.0; // px/s upward positive
        bool     morphing  = false;
    } g_touch;

    std::vector<CHyprSignalListener> g_listeners;
    SP<IPC::Socket1::SCommand>       g_ctlCmd;

    PHLWINDOW findWindowByArg(const std::string& arg) {
        if (arg.empty())
            return Desktop::focusState()->window();

        if (arg.starts_with("address:")) {
            const auto addrStr = arg.substr(8);
            try {
                const auto addr = std::stoull(addrStr, nullptr, 16);
                for (const auto& w : Desktop::windowState()->windows()) {
                    if (Desktop::View::validMapped(w) && reinterpret_cast<uintptr_t>(w.get()) == addr)
                        return w;
                }
            } catch (...) {
                return nullptr;
            }
            return nullptr;
        }

        return Desktop::focusState()->window();
    }

    void restoreWindowImmediate(PHLWINDOW w, const CBox& origBox, float origAlpha) {
        if (!Desktop::View::validMapped(w))
            return;

        w->positionAnimation()->setCallbackOnEnd(nullptr);
        w->sizeAnimation()->setCallbackOnEnd(nullptr);
        w->alpha()[Desktop::View::WINDOW_ALPHA_FADE]->setCallbackOnEnd(nullptr);

        if (w->m_ruleApplicator)
            w->m_ruleApplicator->rounding().unset(Desktop::Types::PRIORITY_SET_PROP);

        w->alpha()[Desktop::View::WINDOW_ALPHA_FADE]->setValueAndWarp(origAlpha);

        if (w->isFloating() || Fullscreen::controller()->isFullscreen(w)) {
            w->positionAnimation()->setValueAndWarp(origBox.pos());
            w->sizeAnimation()->setValueAndWarp(origBox.size());
        } else {
            w->positionAnimation()->setValueAndWarp(origBox.pos());
            w->sizeAnimation()->setValueAndWarp(origBox.size());
            if (auto target = w->layoutTarget())
                target->recalc();
        }

        if (auto mon = w->m_monitor.lock())
            g_pHyprRenderer->damageMonitor(mon);
    }

    void resetMorphImmediate() {
        g_morph.generation++;
        if (auto w = g_morph.window.lock())
            restoreWindowImmediate(w, g_morph.origBox, g_morph.origAlpha);
        g_morph.window.reset();
        g_morph.active   = false;
        g_morph.settling = false;
        g_morph.holding  = false;
        g_morph.progress = 0.0;
        g_morph.dx       = 0.0;
        g_morph.dy       = 0.0;
    }

    double rubberBandProgress(double p) {
        if (p <= 0.0)
            return 0.0;
        if (p <= 1.0)
            return p;
        const double extra = p - 1.0;
        return 1.0 + extra / (1.0 + extra * 2.0);
    }

    CBox computeMorphBox(const CBox& orig, double progress, double dx, double dy) {
        const double eff      = rubberBandProgress(progress);
        const double minScale = std::clamp<double>(g_cfg.minScale->value(), 0.2, 0.98);
        const double scale    = std::clamp(1.0 - (1.0 - minScale) * eff, 0.22, 1.05);
        const double w        = orig.w * scale;
        const double h        = orig.h * scale;
        const double fx       = std::clamp<double>(g_cfg.followX->value(), 0.0, 1.5);
        const double fy       = std::clamp<double>(g_cfg.followY->value(), 0.0, 1.5);
        const double x        = orig.x + (orig.w - w) * 0.5 + dx * fx;
        const double yRaw     = orig.y + (orig.h - h) * 0.5 - dy * fy;
        const double yMin     = orig.y - orig.h * 0.18;
        const double yMax     = orig.y + orig.h * 0.35;
        const double y        = std::clamp(yRaw, yMin, yMax);
        return CBox{x, y, w, h};
    }

    void applyRounding(PHLWINDOW w, double factor) {
        if (!w || !w->m_ruleApplicator)
            return;
        const int targetRound = std::max<int>(0, g_cfg.cardRounding->value());
        if (targetRound <= 0)
            return;
        const int r = static_cast<int>(std::lround(targetRound * std::clamp(factor, 0.0, 1.0)));
        if (r > 0)
            w->m_ruleApplicator->rounding().set(static_cast<Config::INTEGER>(r), Desktop::Types::PRIORITY_SET_PROP);
        else
            w->m_ruleApplicator->rounding().unset(Desktop::Types::PRIORITY_SET_PROP);
    }

    bool beginMorph(PHLWINDOW w) {
        if (!g_cfg.enable->value() || !Desktop::View::validMapped(w))
            return false;

        // Mid-flight interruptibility: if already morphing or settling the SAME window,
        // preserve its canonical origBox and cancel any pending settle callback.
        if (auto cur = g_morph.window.lock(); cur && cur == w) {
            g_morph.generation++;
            cur->positionAnimation()->setCallbackOnEnd(nullptr);
            cur->sizeAnimation()->setCallbackOnEnd(nullptr);
            cur->alpha()[Desktop::View::WINDOW_ALPHA_FADE]->setCallbackOnEnd(nullptr);
            cur->alpha()[Desktop::View::WINDOW_ALPHA_FADE]->setValueAndWarp(g_morph.origAlpha);
            g_morph.active   = true;
            g_morph.settling = false;
            g_morph.holding  = false;
            return true;
        }

        // Another window was being morphed/held: restore it cleanly first.
        if (!g_morph.window.expired())
            resetMorphImmediate();

        g_morph.generation++;
        g_morph.window    = w;
        g_morph.origBox   = CBox{w->positionAnimation()->goal(), w->sizeAnimation()->goal()};
        g_morph.origAlpha = w->alpha()[Desktop::View::WINDOW_ALPHA_FADE]->goal();
        g_morph.active    = true;
        g_morph.settling  = false;
        g_morph.holding   = false;
        g_morph.progress  = 0.0;
        g_morph.dx        = 0.0;
        g_morph.dy        = 0.0;
        return true;
    }

    void updateMorph(double progress, double dx, double dy) {
        auto w = g_morph.window.lock();
        if (!g_morph.active || !Desktop::View::validMapped(w))
            return;

        g_morph.progress = progress;
        g_morph.dx       = dx;
        g_morph.dy       = dy;

        const auto box = computeMorphBox(g_morph.origBox, progress, dx, dy);
        applyRounding(w, progress * 1.4);

        w->positionAnimation()->setValueAndWarp(box.pos());
        w->sizeAnimation()->setValueAndWarp(box.size());

        if (auto mon = w->m_monitor.lock())
            g_pHyprRenderer->damageMonitor(mon);
    }

    void endMorphCancel() {
        auto w = g_morph.window.lock();
        if (!Desktop::View::validMapped(w)) {
            resetMorphImmediate();
            return;
        }

        const uint64_t gen     = ++g_morph.generation;
        const CBox     origBox = g_morph.origBox;
        const float    origA   = g_morph.origAlpha;
        g_morph.active         = false;
        g_morph.settling       = true;
        g_morph.holding        = false;

        const auto pSettle = Config::animationTree()->getAnimationPropertyConfig("hyprmorphSettle");
        w->positionAnimation()->setConfig(pSettle);
        w->sizeAnimation()->setConfig(pSettle);
        *w->positionAnimation() = origBox.pos();
        *w->sizeAnimation()     = origBox.size();
        w->alpha()[Desktop::View::WINDOW_ALPHA_FADE]->setConfig(pSettle);
        *w->alpha()[Desktop::View::WINDOW_ALPHA_FADE] = origA;

        w->sizeAnimation()->setCallbackOnEnd([wRef = PHLWINDOWREF{w}, gen, origBox, origA](WP<CBaseAnimatedVariable>) {
            if (g_morph.generation != gen)
                return;
            if (auto win = wRef.lock(); Desktop::View::validMapped(win)) {
                win->sizeAnimation()->setCallbackOnEnd(nullptr);
                if (win->m_ruleApplicator)
                    win->m_ruleApplicator->rounding().unset(Desktop::Types::PRIORITY_SET_PROP);
                if (!win->isFloating() && !Fullscreen::controller()->isFullscreen(win)) {
                    if (auto target = win->layoutTarget())
                        target->recalc();
                }
            }
            g_morph.window.reset();
            g_morph.settling = false;
        });

        if (auto mon = w->m_monitor.lock())
            g_pHyprRenderer->damageMonitor(mon);
    }

    void endMorphHome(bool runHomeDispatch) {
        auto w = g_morph.window.lock();
        if (!Desktop::View::validMapped(w)) {
            resetMorphImmediate();
            return;
        }

        const uint64_t gen     = ++g_morph.generation;
        const CBox     origBox = g_morph.origBox;
        const float    origA   = g_morph.origAlpha;
        g_morph.active         = false;
        g_morph.settling       = true;
        g_morph.holding        = false;

        const double hScale = std::clamp<double>(g_cfg.homeScale->value(), 0.15, 0.75);
        const double tw     = origBox.w * hScale;
        const double th     = origBox.h * hScale;
        const double tx     = origBox.x + (origBox.w - tw) * 0.5;
        const double ty     = origBox.y + origBox.h * 0.50 - th * 0.5;

        applyRounding(w, 1.0);

        const auto pHome = Config::animationTree()->getAnimationPropertyConfig("hyprmorphHome");
        w->positionAnimation()->setConfig(pHome);
        w->sizeAnimation()->setConfig(pHome);
        w->alpha()[Desktop::View::WINDOW_ALPHA_FADE]->setConfig(pHome);

        *w->positionAnimation()                       = Vector2D{tx, ty};
        *w->sizeAnimation()                           = Vector2D{tw, th};
        *w->alpha()[Desktop::View::WINDOW_ALPHA_FADE] = 0.F;

        w->sizeAnimation()->setCallbackOnEnd([wRef = PHLWINDOWREF{w}, gen, origBox, origA, runHomeDispatch](WP<CBaseAnimatedVariable>) {
            if (g_morph.generation != gen)
                return;
            g_pEventLoopManager->doLater([wRef, gen, origBox, origA, runHomeDispatch] {
                if (g_morph.generation != gen)
                    return;
                if (runHomeDispatch) {
                    const auto cmd = g_cfg.homeDispatch->value();
                    if (!cmd.empty())
                        HyprlandAPI::invokeHyprctlCommand("dispatch", cmd);
                }
                if (auto win = wRef.lock())
                    restoreWindowImmediate(win, origBox, origA);
                g_morph.window.reset();
                g_morph.settling = false;
            });
        });

        if (auto mon = w->m_monitor.lock())
            g_pHyprRenderer->damageMonitor(mon);
    }

    void endMorphCard(std::optional<CBox> targetOpt, bool runCardDispatch) {
        auto w = g_morph.window.lock();
        if (!Desktop::View::validMapped(w)) {
            resetMorphImmediate();
            return;
        }

        const uint64_t gen     = ++g_morph.generation;
        const CBox     origBox = g_morph.origBox;
        const float    origA   = g_morph.origAlpha;
        g_morph.active         = false;
        g_morph.settling       = true;
        g_morph.holding        = true;

        CBox cardBox;
        if (targetOpt.has_value() && targetOpt->w > 10 && targetOpt->h > 10) {
            cardBox = *targetOpt;
        } else {
            const double minScale = std::clamp<double>(g_cfg.minScale->value(), 0.2, 0.95);
            cardBox               = origBox.copy().scaleFromCenter(minScale);
            cardBox.y -= origBox.h * 0.03;
        }

        applyRounding(w, 1.0);

        const auto pSettle = Config::animationTree()->getAnimationPropertyConfig("hyprmorphSettle");
        w->positionAnimation()->setConfig(pSettle);
        w->sizeAnimation()->setConfig(pSettle);
        *w->positionAnimation() = cardBox.pos();
        *w->sizeAnimation()     = cardBox.size();

        if (runCardDispatch) {
            const auto cmd = g_cfg.cardDispatch->value();
            if (!cmd.empty())
                g_pEventLoopManager->doLater([cmd] { HyprlandAPI::invokeHyprctlCommand("dispatch", cmd); });
        }

        w->sizeAnimation()->setCallbackOnEnd([wRef = PHLWINDOWREF{w}, gen, origBox, origA](WP<CBaseAnimatedVariable>) {
            if (g_morph.generation != gen)
                return;
            g_morph.settling = false;
            // Restore geometry cleanly once the shell's switcher overlay has taken over.
            const int holdMs = std::clamp<int>(g_cfg.cardHoldMs->value(), 0, 2000);
            if (holdMs <= 0) {
                g_pEventLoopManager->doLater([wRef, gen, origBox, origA] {
                    if (g_morph.generation != gen)
                        return;
                    if (auto win = wRef.lock())
                        restoreWindowImmediate(win, origBox, origA);
                    g_morph.window.reset();
                    g_morph.holding = false;
                });
            }
        });

        if (auto mon = w->m_monitor.lock())
            g_pHyprRenderer->damageMonitor(mon);
    }

    // ------------------------------------------------------------------ Dispatchers

    SDispatchResult dispatchBegin(std::string arg) {
        if (!g_cfg.enable->value())
            return {.success = false, .error = "hyprmorph disabled"};

        auto w = findWindowByArg(arg);
        if (!beginMorph(w))
            return {.success = false, .error = "no active mapped window"};
        return {};
    }

    SDispatchResult dispatchUpdate(std::string arg) {
        if (!g_morph.active) {
            if (!beginMorph(Desktop::focusState()->window()))
                return {.success = false, .error = "no active morph"};
        }

        std::istringstream iss(arg);
        double             progress = 0.0, dx = 0.0, dy = 0.0;
        if (!(iss >> progress))
            return {.success = false, .error = "usage: hyprmorph:update <progress> [dx] [dy]"};
        iss >> dx;
        iss >> dy;
        updateMorph(progress, dx, dy);
        return {};
    }

    SDispatchResult dispatchEnd(std::string arg) {
        std::istringstream iss(arg);
        std::string        mode;
        iss >> mode;
        if (mode.empty() || mode == "cancel") {
            endMorphCancel();
            return {};
        }
        if (mode == "home" || mode == "home-only") {
            endMorphHome(mode == "home");
            return {};
        }
        if (mode == "card" || mode == "card-only") {
            double              x = 0, y = 0, w = 0, h = 0;
            std::optional<CBox> box;
            if (iss >> x >> y >> w >> h)
                box = CBox{x, y, w, h};
            endMorphCard(box, mode == "card");
            return {};
        }
        return {.success = false, .error = "unknown mode: " + mode + " (expected cancel|home|home-only|card|card-only)"};
    }

    SDispatchResult dispatchReset(std::string) {
        resetMorphImmediate();
        return {};
    }

    IPC::Socket1::SResponse handleHyprctl(const IPC::Socket1::SRequest& req) {
        std::istringstream iss(req.command);
        std::string        cmd, sub;
        iss >> cmd >> sub; // "hyprmorph" <sub>
        std::string rest;
        std::getline(iss, rest);
        if (!rest.empty() && rest[0] == ' ')
            rest.erase(0, 1);

        SDispatchResult res;
        if (sub == "begin")
            res = dispatchBegin(rest);
        else if (sub == "update")
            res = dispatchUpdate(rest);
        else if (sub == "end")
            res = dispatchEnd(rest);
        else if (sub == "reset")
            res = dispatchReset(rest);
        else
            return IPC::Socket1::SResponse{"usage: hyprctl hyprmorph <begin|update|end|reset> [args]\n"};

        if (!res.success && !res.error.empty())
            return IPC::Socket1::SResponse{"error: " + res.error + "\n"};
        return IPC::Socket1::SResponse{"ok\n"};
    }

    int luaBegin(lua_State* L) {
        const std::string arg = (lua_gettop(L) >= 1 && lua_isstring(L, 1)) ? lua_tostring(L, 1) : "";
        const auto        res = dispatchBegin(arg);
        lua_pushboolean(L, res.success ? 1 : 0);
        return 1;
    }

    int luaUpdate(lua_State* L) {
        const double progress = lua_gettop(L) >= 1 ? lua_tonumber(L, 1) : 0.0;
        const double dx       = lua_gettop(L) >= 2 ? lua_tonumber(L, 2) : 0.0;
        const double dy       = lua_gettop(L) >= 3 ? lua_tonumber(L, 3) : 0.0;
        if (!g_morph.active && !beginMorph(Desktop::focusState()->window())) {
            lua_pushboolean(L, 0);
            return 1;
        }
        updateMorph(progress, dx, dy);
        lua_pushboolean(L, 1);
        return 1;
    }

    int luaFinish(lua_State* L) {
        const std::string mode = (lua_gettop(L) >= 1 && lua_isstring(L, 1)) ? lua_tostring(L, 1) : "cancel";
        if (mode == "home" || mode == "home-only") {
            endMorphHome(mode == "home");
        } else if (mode == "card" || mode == "card-only") {
            std::optional<CBox> box;
            if (lua_gettop(L) >= 5)
                box = CBox{lua_tonumber(L, 2), lua_tonumber(L, 3), lua_tonumber(L, 4), lua_tonumber(L, 5)};
            endMorphCard(box, mode == "card");
        } else {
            endMorphCancel();
        }
        lua_pushboolean(L, 1);
        return 1;
    }

    int luaReset(lua_State* L) {
        resetMorphImmediate();
        lua_pushboolean(L, 1);
        return 1;
    }

    // --------------------------------------------------------- Optional Native Touch Edge

    void onTouchDown(ITouch::SDownEvent e, Event::SCallbackInfo& info) {
        if (!g_cfg.enable->value() || !g_cfg.touchEdge->value())
            return;
        if (g_touch.tracking)
            return;

        auto mon = Desktop::focusState()->monitor();
        auto win = Desktop::focusState()->window();
        if (!mon || !Desktop::View::validMapped(win))
            return;

        const double edgeH  = std::clamp<double>(g_cfg.edgeHeight->value(), 16.0, 96.0);
        const double localY = e.pos.y * mon->m_size.y;
        const double localX = e.pos.x * mon->m_size.x;
        if (localY < mon->m_size.y - edgeH)
            return;

        g_touch.tracking = true;
        g_touch.touchID  = e.touchID;
        g_touch.startPos = Vector2D{localX, localY};
        g_touch.lastPos  = g_touch.startPos;
        g_touch.startMs  = e.timeMs;
        g_touch.lastMs   = e.timeMs;
        g_touch.vy       = 0.0;
        g_touch.morphing = false;
    }

    void onTouchMotion(ITouch::SMotionEvent e, Event::SCallbackInfo& info) {
        if (!g_touch.tracking || e.touchID != g_touch.touchID)
            return;

        auto mon = Desktop::focusState()->monitor();
        if (!mon)
            return;

        const Vector2D cur{e.pos.x * mon->m_size.x, e.pos.y * mon->m_size.y};
        const double   dx = cur.x - g_touch.startPos.x;
        const double   dy = g_touch.startPos.y - cur.y; // upward positive

        if (e.timeMs > g_touch.lastMs)
            g_touch.vy = (g_touch.lastPos.y - cur.y) * 1000.0 / static_cast<double>(e.timeMs - g_touch.lastMs);
        g_touch.lastPos = cur;
        g_touch.lastMs  = e.timeMs;

        if (!g_touch.morphing) {
            if (dy > 14.0 && dy > std::abs(dx) * 0.85) {
                auto win = Desktop::focusState()->window();
                if (beginMorph(win))
                    g_touch.morphing = true;
            }
        }

        if (g_touch.morphing) {
            info.cancelled   = true;
            const double span = std::max(220.0, mon->m_size.y * 0.34);
            updateMorph(std::max(0.0, dy) / span, dx, dy);
        }
    }

    void finishTouchGesture(bool cancelled) {
        if (!g_touch.tracking)
            return;
        const bool   wasMorphing = g_touch.morphing;
        const double dy          = g_touch.startPos.y - g_touch.lastPos.y;
        const double vy          = g_touch.vy;
        const double p           = g_morph.progress;

        g_touch.tracking = false;
        g_touch.morphing = false;
        g_touch.touchID  = -1;

        if (!wasMorphing)
            return;

        if (cancelled) {
            endMorphCancel();
            return;
        }

        const double projected = p + (vy / 1000.0) * 0.14;
        if (vy > 420.0 && dy > 44.0) {
            endMorphHome(true);
        } else if (projected >= 0.30 && std::abs(vy) < 220.0) {
            endMorphCard(std::nullopt, true);
        } else if (projected >= 0.38) {
            endMorphHome(true);
        } else {
            endMorphCancel();
        }
    }

} // namespace

APICALL EXPORT std::string PLUGIN_API_VERSION() {
    return HYPRLAND_API_VERSION;
}

APICALL EXPORT PLUGIN_DESCRIPTION_INFO PLUGIN_INIT(HANDLE handle) {
    PHANDLE = handle;

    const std::string HASH        = __hyprland_api_get_hash();
    const std::string CLIENT_HASH = __hyprland_api_get_client_hash();

    if (HASH != CLIENT_HASH) {
        HyprlandAPI::addNotification(PHANDLE, "[hyprmorph] Version mismatch (headers ver != running Hyprland ver)", CHyprColor{1.0, 0.2, 0.2, 1.0}, 5000);
        throw std::runtime_error("[hyprmorph] Version mismatch");
    }

    g_cfg.enable       = makeShared<Config::Values::CBoolValue>("plugin:hyprmorph:enable", "enable or disable hyprmorph", true);
    g_cfg.touchEdge    = makeShared<Config::Values::CBoolValue>("plugin:hyprmorph:touch_edge", "handle bottom-edge touch morphing directly in Hyprland", false);
    g_cfg.edgeHeight   = makeShared<Config::Values::CFloatValue>("plugin:hyprmorph:edge_height", "bottom edge trigger height in logical px", 34.F,
                                                               Config::Values::SFloatValueOptions{.min = 16.F, .max = 96.F});
    g_cfg.minScale     = makeShared<Config::Values::CFloatValue>("plugin:hyprmorph:min_scale", "window scale at progress 1.0", 0.72F,
                                                               Config::Values::SFloatValueOptions{.min = 0.2F, .max = 0.98F});
    g_cfg.homeScale    = makeShared<Config::Values::CFloatValue>("plugin:hyprmorph:home_scale", "target scale for home morph-out animation", 0.35F,
                                                               Config::Values::SFloatValueOptions{.min = 0.15F, .max = 0.75F});
    g_cfg.followX      = makeShared<Config::Values::CFloatValue>("plugin:hyprmorph:follow_x", "horizontal finger follow multiplier", 0.55F,
                                                               Config::Values::SFloatValueOptions{.min = 0.F, .max = 1.5F});
    g_cfg.followY      = makeShared<Config::Values::CFloatValue>("plugin:hyprmorph:follow_y", "vertical finger follow multiplier", 0.35F,
                                                               Config::Values::SFloatValueOptions{.min = 0.F, .max = 1.5F});
    g_cfg.cardRounding = makeShared<Config::Values::CIntValue>("plugin:hyprmorph:card_rounding", "corner radius in px when morphed to card", 24,
                                                               Config::Values::SIntValueOptions{.min = 0, .max = 96});
    g_cfg.cardHoldMs   = makeShared<Config::Values::CIntValue>("plugin:hyprmorph:card_hold_ms", "ms to hold card geometry (0 = immediate restore after settle)", 0,
                                                               Config::Values::SIntValueOptions{.min = 0, .max = 2000});
    g_cfg.homeDispatch = makeShared<Config::Values::CStringValue>("plugin:hyprmorph:home_dispatch", "dispatcher invoked on home morph completion",
                                                                  "hl.dsp.focus({ workspace = \"empty\" })");
    g_cfg.cardDispatch = makeShared<Config::Values::CStringValue>("plugin:hyprmorph:card_dispatch", "dispatcher invoked on card morph handoff", "");

    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfg.enable);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfg.touchEdge);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfg.edgeHeight);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfg.minScale);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfg.homeScale);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfg.followX);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfg.followY);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfg.cardRounding);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfg.cardHoldMs);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfg.homeDispatch);
    HyprlandAPI::addConfigValueV2(PHANDLE, g_cfg.cardDispatch);

    Config::animationTree()->m_animationTree.createNode("hyprmorphSettle", "windowsMove");
    Config::animationTree()->m_animationTree.createNode("hyprmorphHome", "windowsOut");

    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprmorph:begin", dispatchBegin);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprmorph:update", dispatchUpdate);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprmorph:end", dispatchEnd);
    HyprlandAPI::addDispatcherV2(PHANDLE, "hyprmorph:reset", dispatchReset);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprmorph", "begin", luaBegin);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprmorph", "update", luaUpdate);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprmorph", "finish", luaFinish);
    HyprlandAPI::addLuaFunction(PHANDLE, "hyprmorph", "reset", luaReset);
    g_ctlCmd = HyprlandAPI::registerHyprCtlCommand(PHANDLE, IPC::Socket1::SCommand{
                                                                .name    = "hyprmorph",
                                                                .match   = IPC::Socket1::COMMAND_MATCH_PREFIX,
                                                                .handler = handleHyprctl,
                                                            });

    g_listeners.clear();
    g_listeners.push_back(Event::bus()->m_events.window.close.listen([](PHLWINDOW w) {
        if (auto cur = g_morph.window.lock(); cur && cur == w)
            resetMorphImmediate();
    }));
    g_listeners.push_back(Event::bus()->m_events.window.destroy.listen([](PHLWINDOWREF wRef) {
        if (g_morph.window == wRef) {
            g_morph.generation++;
            g_morph.window.reset();
            g_morph.active   = false;
            g_morph.settling = false;
            g_morph.holding  = false;
        }
    }));
    g_listeners.push_back(Event::bus()->m_events.workspace.active.listen([](PHLWORKSPACE) {
        if (g_morph.holding && !g_morph.active)
            resetMorphImmediate();
    }));
    g_listeners.push_back(Event::bus()->m_events.input.touch.down.listen([](ITouch::SDownEvent e, Event::SCallbackInfo& info) { onTouchDown(e, info); }));
    g_listeners.push_back(Event::bus()->m_events.input.touch.motion.listen([](ITouch::SMotionEvent e, Event::SCallbackInfo& info) { onTouchMotion(e, info); }));
    g_listeners.push_back(Event::bus()->m_events.input.touch.up.listen([](ITouch::SUpEvent e, Event::SCallbackInfo&) {
        if (g_touch.tracking && e.touchID == g_touch.touchID)
            finishTouchGesture(false);
    }));
    g_listeners.push_back(Event::bus()->m_events.input.touch.cancel.listen([](ITouch::SCancelEvent e, Event::SCallbackInfo&) {
        if (g_touch.tracking && e.touchID == g_touch.touchID)
            finishTouchGesture(true);
    }));

    return {"hyprmorph", "Interactive 1:1 live window morphing into Home or card geometry", "Frantisek Balazsy", "0.1"};
}

APICALL EXPORT void PLUGIN_EXIT() {
    g_listeners.clear();
    resetMorphImmediate();

    if (g_ctlCmd) {
        HyprlandAPI::unregisterHyprCtlCommand(PHANDLE, g_ctlCmd);
        g_ctlCmd.reset();
    }
    HyprlandAPI::removeDispatcher(PHANDLE, "hyprmorph:begin");
    HyprlandAPI::removeDispatcher(PHANDLE, "hyprmorph:update");
    HyprlandAPI::removeDispatcher(PHANDLE, "hyprmorph:end");
    HyprlandAPI::removeDispatcher(PHANDLE, "hyprmorph:reset");
}
